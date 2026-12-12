#!/usr/bin/env python3
"""Build, flash and monitor the USB test device firmware (usbdev/usbdev.ino), ESP32-S3.

Boards are listed in boards.toml (MAC, chip, role, and optionally a port). Flashing goes
over the board's USB-serial port (/dev/ttyACM*). A board is found by its USB serial
number, which is its MAC when the port is the USB-Serial/JTAG one. A board without a MAC
in boards.toml uses its configured port. Opening the serial port can reset the board
(DTR/RTS), so monitoring restarts it; open_quiet() keeps both lines low to avoid that.

  python3 deploy.py list                         ports and the board on each
  python3 deploy.py identify /dev/ttyACM2        chip + MAC of a new board (boards.toml entry)
  python3 deploy.py update                       install the arduino core
  python3 deploy.py build   device|all
  python3 deploy.py flash   device               flash the last build (puts the device in download
                                                 mode through the bridge when one is connected)
  python3 deploy.py reset   device [--download]  reset the device through the bridge
                                                 (--download: into download mode, for flashing)
  python3 deploy.py deploy  device --monitor     build + flash, then serial output
  python3 deploy.py monitor device               serial output, prefixed with the board name

Needs Python 3.11+ (tomllib), pyserial, arduino-cli with the esp32 core (see 'update').
"""

import argparse
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
BOARDS_FILE = os.path.join(HERE, "boards.toml")
DIST = os.path.join(HERE, "dist")
BUILD_CACHE = os.path.join(HERE, ".build")
ROLES = ("DEVICE", "BRIDGE")   # add roles here and in each chip's "sketches"
FLASH_BAUD = 460800
MONITOR_BAUD = 115200    # the firmware's serial console
UART_BAUD = 115200       # the ROM bootloader over the bridge's UART relay (no baud change: the relay is fixed)
RELAY_IDLE_MS = 5000     # must match the bridge's RELAY_IDLE_MS

# The arduino cores, by the name arduino-cli uses for them. 'update' installs them.
# 4.0.0 is the version installed on the build host; pin the same one everywhere.
CORES = {
    "esp32:esp32": {"version": "4.0.0",
                    "index": "https://espressif.github.io/arduino-esp32/package_esp32_index.json"},
}
LIBRARIES = ()           # arduino libraries the sketches need, e.g. ("Name@1.2.3",)

# Per chip: the arduino-cli FQBN, the esptool (a path under the arduino packages directory),
# the --chip name, the compiler flags, the board options, the sketch folder per role and the
# flash layout ({sketch} is the sketch name). PartitionScheme=custom uses the sketch's own
# partitions.csv; there is no OTA partition, so no boot_app0.bin is written.
CHIPS = {
    "esp32s3": {
        "fqbn": "esp32:esp32:esp32s3",
        "esptool": "esp32/tools/esptool_py/*/esptool",
        "esptool_chip": "esp32s3",
        # TinyUSB on the USB-C (OTG) port: the firmware is the keyboard/mouse/disk device.
        # Flashing uses the ROM bootloader's USB-Serial/JTAG on the same port: hold BOOT,
        # press RESET, then flash (the board shows up as /dev/ttyACM*).
        "flags": "-DARDUINO_USB_MODE=0 -DARDUINO_USB_CDC_ON_BOOT=0 -DBOARD_HAS_PSRAM",
        # BOARD_HAS_PSRAM comes from PSRAM=enabled in the core's build.defines, which deploy.py's
        # build.extra_flags replaces, so it is set here too.
        "board_options": ("PartitionScheme=custom", "PSRAM=enabled"),   # usbdev/partitions.csv; 2 MB QSPI PSRAM
        "sketches": {"DEVICE": "usbdev"},
        "layout": (
            ("0x0", "{sketch}.ino.bootloader.bin"),
            ("0x8000", "{sketch}.ino.partitions.bin"),
            ("0x10000", "{sketch}.ino.bin"),
        ),
    },
    "esp32c3": {
        # The bridge: CDC serial to the PC over the USB-Serial/JTAG port, SPI master to the device.
        # No PSRAM on this chip, and no OTG port in use: the USB-C port is the PC link.
        "fqbn": "esp32:esp32:esp32c3",
        "esptool": "esp32/tools/esptool_py/*/esptool",
        "esptool_chip": "esp32c3",
        "flags": "-DARDUINO_USB_MODE=1 -DARDUINO_USB_CDC_ON_BOOT=1",
        "board_options": ("PartitionScheme=default",),
        "sketches": {"BRIDGE": "bridge"},
        "layout": (
            ("0x0", "{sketch}.ino.bootloader.bin"),
            ("0x8000", "{sketch}.ino.partitions.bin"),
            ("0x10000", "{sketch}.ino.bin"),
        ),
    },
}
DEFAULT_CHIP = "esp32s3"


def die(msg):
    sys.exit(f"deploy: {msg}")


def norm_mac(mac):
    """'48:31:B7:C2:18:A8', '48-31-...' or '4831b7c218a8' -> '48:31:b7:c2:18:a8' (None if not a MAC)."""
    h = re.sub(r"[^0-9a-fA-F]", "", mac or "")
    if len(h) != 12:
        return None
    return ":".join(h[i:i + 2] for i in range(0, 12, 2)).lower()


# ---- boards.toml ------------------------------------------------------------

def load_boards():
    with open(BOARDS_FILE, "rb") as f:
        cfg = tomllib.load(f)
    boards = {}
    for name, b in cfg.get("boards", {}).items():
        role = str(b.get("role", "")).upper()
        chip = str(b.get("chip", "")).lower()
        if role not in ROLES:
            die(f"boards.toml: [boards.{name}] role must be one of {', '.join(ROLES)}")
        if chip not in CHIPS:
            die(f"boards.toml: [boards.{name}] chip must be one of {', '.join(CHIPS)}")
        if role not in CHIPS[chip]["sketches"]:
            have = ", ".join(CHIPS[chip]["sketches"])
            die(f"boards.toml: [boards.{name}] role {role} has no sketch for {chip} (roles for {chip}: {have})")
        mac = b.get("mac", "")
        if mac and not norm_mac(mac):
            die(f"boards.toml: [boards.{name}] mac '{mac}' is not a MAC address")
        boards[name] = {"name": name, "role": role, "chip": chip,
                        "mac": norm_mac(mac), "port": b.get("port", "")}
    return boards


def select(boards, names):
    """Board names, the role (any case) or 'all' -> (boards in boards.toml order, strict).
    strict means a named board must be connected; 'all' skips the ones that are not."""
    if not names:
        die("name a board, the role or 'all' (see 'deploy.py list')")
    if "all" in names:
        return list(boards.values()), False
    picked = []
    for n in names:
        if n in boards:
            hits = [boards[n]]
        elif n.upper() in ROLES:
            hits = [b for b in boards.values() if b["role"] == n.upper()]
        else:
            die(f"no board or role '{n}' in boards.toml (have: {', '.join(boards)})")
        if not hits:
            die(f"no board in boards.toml for '{n}' (add an [boards.NAME] entry, see the comments there)")
        picked += [b for b in hits if b not in picked]
    return picked, True


# ---- ports ------------------------------------------------------------------

def list_ports():
    """[(device, serial number, description)] for the USB serial ports."""
    try:
        from serial.tools import list_ports as lp
    except ImportError:
        die("pyserial is missing: pip install pyserial (or apt install python3-serial)")
    return [(p.device, p.serial_number or "", p.description or "")
            for p in sorted(lp.comports(), key=lambda p: p.device) if p.vid is not None]


def stable_port(dev):
    """The /dev/serial/by-id/... name of a port, which survives replugging; the port itself otherwise."""
    for link in sorted(glob.glob("/dev/serial/by-id/*")):
        if os.path.realpath(link) == os.path.realpath(dev):
            return link
    return dev


def open_quiet(port):
    """Open a serial port with DTR and RTS low from the start, so the open does not add a reset."""
    import serial
    s = serial.Serial()
    s.port = port
    s.baudrate = MONITOR_BAUD
    s.timeout = 0.2
    s.dtr = False
    s.rts = False
    s.open()
    return s


def locate(board):
    """The port of a board: the USB port whose serial number is its MAC. A board without a MAC uses its
    configured port. None when it is not connected."""
    if board["mac"]:
        for dev, serial_no, _ in list_ports():
            if norm_mac(serial_no) == board["mac"]:
                return dev
        return None
    return board["port"] if board["port"] and os.path.exists(board["port"]) else None


def bridge_board(boards):
    """The bridge board (role BRIDGE) if it is connected, else None. Its reset lines serve the device S3."""
    for b in boards.values():
        if b["role"] == "BRIDGE" and locate(b):
            return b
    return None


def open_bridge(port):
    """Opens the bridge's port with DTR high. With DTR low the bridge resets on open, and then stops
    answering, so it must not be opened the quiet way."""
    import serial
    s = serial.Serial()
    s.port = port
    s.baudrate = MONITOR_BAUD
    s.timeout = 0.2
    s.dtr = True
    s.rts = False
    s.open()
    return s


def bridge_command(port, line, timeout=5.0):
    """Sends one command line to the bridge on its port and returns its 'ok'/'err' reply, or None."""
    s = open_bridge(port)
    try:
        s.reset_input_buffer()
        s.write((line + "\n").encode())
        s.flush()
        end = time.time() + timeout
        buf = b""
        while time.time() < end:
            buf += s.read(4096)
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                text = raw.decode("utf-8", "replace").strip()
                if text.startswith(("ok", "err")):
                    return text
        return None
    finally:
        s.close()


def bridge_send(port, line):
    """Sends one command line to the bridge without waiting for a reply."""
    s = open_bridge(port)
    try:
        s.write((line + "\n").encode())
        s.flush()
    finally:
        s.close()


def enter_download(boards, board):
    """Puts the device S3 in download mode through the bridge and waits for its port to come back.
    Returns the port. The device's image is lost by the reset, so it is uploaded again after flashing."""
    bridge = bridge_board(boards)
    if not bridge:
        die(f"{board['name']} is not in download mode and no bridge is connected to reset it")
    reply = bridge_command(locate(bridge), "boot device")
    if not reply or not reply.startswith("ok"):
        die(f"bridge did not confirm 'boot device' (reply: {reply!r})")
    print(f"== {board['name']}: bridge says {reply}", flush=True)
    deadline = time.time() + 15
    while time.time() < deadline:
        port = locate(board)
        if port:
            time.sleep(1.0)           # let the port finish enumerating
            return port
        time.sleep(0.3)
    die(f"{board['name']} did not come back as a serial port in download mode within 15 s "
        f"(is its USB-C cable on this PC?)")


def present(picked, strict, port, boards):
    """The selected boards that are connected now, each with 'found' set to its port.
    A device that is not in download mode still counts when a bridge is connected: flash resets it."""
    if port:
        if len(picked) != 1:
            die("--port works with one board only")
        picked[0]["found"] = port
        return picked
    out = []
    for b in picked:
        b["found"] = locate(b)
        if b["found"]:
            out.append(b)
        elif b["chip"] == "esp32s3" and bridge_board(boards):
            print(f"({b['name']} is not in download mode: the bridge will reset it)")
            out.append(b)
        elif strict:
            die(f"{b['name']} ({b['mac'] or b['port'] or '?'}) is not connected: put it in download mode "
                f"(hold BOOT, press RESET) and see 'deploy.py list'")
        else:
            print(f"(skipping {b['name']}: not connected)")
    if not out:
        die("none of the selected boards is connected (see 'deploy.py list')")
    return out


# ---- tools ------------------------------------------------------------------

def arduino_data_dir():
    """$ARDUINO_DIRECTORIES_DATA, else ./.arduino15 if it exists, else arduino-cli's own default."""
    d = os.environ.get("ARDUINO_DIRECTORIES_DATA")
    if not d and os.path.isdir(os.path.join(HERE, ".arduino15")):
        d = os.path.join(HERE, ".arduino15")
    if d:
        os.environ["ARDUINO_DIRECTORIES_DATA"] = d
        return d
    try:
        r = subprocess.run(["arduino-cli", "config", "get", "directories.data"],
                           capture_output=True, text=True, check=True)
        return r.stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return os.path.expanduser("~/.arduino15")


def version_key(path):
    return [int(x) if x.isdigit() else 0 for x in re.split(r"[.\-]", path)]


def core_file(pattern):
    """Newest match of a glob under the arduino packages directory."""
    found = glob.glob(os.path.join(arduino_data_dir(), "packages", pattern))
    return max(found, key=version_key) if found else None


def esptool_cmd(chip):
    """The esptool of the chip's core, else one on PATH, else 'python3 -m esptool'."""
    found = core_file(CHIPS[chip]["esptool"])
    if found:
        return [sys.executable, found] if found.endswith(".py") else [found]
    for name in ("esptool", "esptool.py"):
        if shutil.which(name):
            return [name]
    return [sys.executable, "-m", "esptool"]


def esptool_v5(cmd):
    """esptool 5 spells commands write-flash/chip-id, older ones write_flash/chip_id."""
    try:
        r = subprocess.run(cmd + ["version"], capture_output=True, text=True, timeout=30)
        m = re.search(r"(\d+)\.\d+", r.stdout + r.stderr)
        return bool(m) and int(m.group(1)) >= 5
    except (OSError, subprocess.TimeoutExpired):
        return True


V4_NAMES = {"write-flash": "write_flash", "chip-id": "chip_id",
            "--flash-mode": "--flash_mode", "--flash-freq": "--flash_freq", "--flash-size": "--flash_size"}


def esptool_argv(chip, args):
    """The command for the chip's esptool with args, spelled for its version."""
    cmd = esptool_cmd(chip)
    if not esptool_v5(cmd):
        args = [V4_NAMES.get(a, a) for a in args]
    return cmd + args


def run_esptool(chip, args):
    """Run the chip's esptool, echo its output, return (exit code, output)."""
    cmd = esptool_argv(chip, args)
    print("+ " + " ".join(cmd), flush=True)
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    except OSError as e:
        die(f"cannot run esptool: {e}")
    out = []
    for line in p.stdout:
        sys.stdout.write(line)
        out.append(line)
    return p.wait(), "".join(out)


CHIP_RE = r"(ESP32-[CHS]\d|ESP32|ESP8266)"


def parse_esptool(out):
    """Chip ('esp32s3', ...) and MAC from esptool output."""
    chip = re.search(r"Detecting chip type\.\.\. *" + CHIP_RE, out) or \
        re.search(r"Chip (?:is|type:) *" + CHIP_RE, out)
    mac = re.search(r"BASE MAC: *([0-9a-fA-F:]{17})", out) or re.search(r"MAC: *([0-9a-fA-F:]{17})", out)
    return (chip.group(1).replace("-", "").lower() if chip else None,
            norm_mac(mac.group(1)) if mac else None)


# ---- build ------------------------------------------------------------------

def sketch_name(board):
    return CHIPS[board["chip"]]["sketches"][board["role"]]


def out_name(board):
    """Output folder name: the sketch name (each role has its own sketch)."""
    return sketch_name(board)


def out_dir(board):
    return os.path.join(DIST, board["chip"], out_name(board))


def build_flags(board, args):
    """Compiler defines: the chip's, -DDEBUG with DEBUG=1, -DVERBOSE unless VERBOSE=0, then EXTRA_FLAGS and --flags."""
    flags = [CHIPS[board["chip"]]["flags"]]
    if os.environ.get("DEBUG") == "1":
        flags.append("-DDEBUG")
    if os.environ.get("VERBOSE", "1") == "1":
        flags.append("-DVERBOSE")
    flags += (os.environ.get("EXTRA_FLAGS", "") + " " + " ".join(args.flags or [])).split()
    return " ".join(flags)


def build_properties(flags):
    """The arduino-cli build properties of the firmware."""
    opt = f"{flags} -ffunction-sections -fdata-sections -fno-exceptions"
    return {
        "compiler.cpp.extra_flags": opt,
        "compiler.c.extra_flags": opt,
        "compiler.S.extra_flags": opt,
        "compiler.c.elf.extra_flags": "-O2 -Wl,--gc-sections",
        "compiler.ldflags.extra_flags": "-Wl,--gc-sections",
        "build.flags.lto": "false",
        "build.extra_flags": flags,
    }


def build(board, flags, args):
    chip = CHIPS[board["chip"]]
    sketch = sketch_name(board)
    dst = out_dir(board)
    os.makedirs(dst, exist_ok=True)
    print(f"== build {sketch} for {board['chip']} -> {os.path.relpath(dst, HERE)}")
    print(f"   flags: {flags}", flush=True)
    arduino_data_dir()
    cmd = ["arduino-cli", "compile", "-b", chip["fqbn"],
           "--output-dir", dst,
           "--build-path", os.path.join(BUILD_CACHE, f"{board['chip']}-{out_name(board)}"),
           "--jobs", "16"]
    for k, v in build_properties(flags).items():
        cmd += ["--build-property", f"{k}={v}"]
    for opt in chip["board_options"]:
        cmd += ["--board-options", opt]
    cmd.append(os.path.join(HERE, sketch))
    if args.verbose:
        cmd.insert(2, "-v")
    if subprocess.run(cmd).returncode:
        die(f"build of {sketch} for {board['chip']} failed")
    with open(os.path.join(dst, "build.json"), "w") as f:
        json.dump({"sketch": sketch, "role": board["role"], "chip": board["chip"], "flags": flags,
                   "built": time.strftime("%Y-%m-%d %H:%M:%S")}, f, indent=1)


def build_boards(picked, args):
    done = set()     # one build per chip + role, also for a second board of the same role
    for b in picked:
        key = (b["chip"], b["role"])
        if key not in done:
            build(b, build_flags(b, args), args)
            done.add(key)


# ---- flash and monitor ------------------------------------------------------

def flash(board, args, boards):
    chip = CHIPS[board["chip"]]
    src = out_dir(board)
    sketch = sketch_name(board)
    bins = [(addr, os.path.join(src, name.format(sketch=sketch))) for addr, name in chip["layout"]]
    if any(not os.path.exists(p) for _, p in bins):
        die(f"{board['name']}: no build in {os.path.relpath(src, HERE)}, run 'deploy.py build {board['name']}'")
    try:
        with open(os.path.join(src, "build.json")) as f:
            info = json.load(f)
    except (OSError, ValueError):
        info = {}
    newest_src = max(os.path.getmtime(p) for p in glob.glob(os.path.join(HERE, sketch, "*.*")))
    if os.path.getmtime(bins[-1][1]) < newest_src:
        print(f"WARNING: {board['name']}: the build is older than the sketch sources")
    if getattr(args, "uart", False):
        # Over the bridge's UART relay: the S3's own USB port is not used, and esptool runs here
        # against the bridge's port. The device is put in download mode, flashed, then restarted.
        bridge = bridge_board(boards)
        if not bridge:
            die("--uart needs the bridge connected (its USB port is the link)")
        bport = locate(bridge)
        # Download mode: asked of the running firmware over SPI ('download device'). Firmware that
        # predates that command, or a device that is not running, gets the BOOT+RESET prompt instead.
        reply = bridge_command(bport, "download device")
        if reply and reply.startswith("ok"):
            print(f"== {board['name']}: {reply}; waiting for it to restart", flush=True)
            time.sleep(3)
        else:
            input(f"== {board['name']}: no download over SPI ({reply or 'no reply'}). "
                  "Hold BOOT on the S3, tap RESET, release BOOT; then press Enter ")
        bridge_send(bport, "uart")
        time.sleep(0.5)
        port = bport
        link = ["--port", port, "--baud", str(UART_BAUD), "--before", "no-reset", "--after", "no-reset"]
    else:
        port = board["found"] or enter_download(boards, board)
        link = ["--port", port, "--baud", str(FLASH_BAUD), "--before", "default-reset", "--after", "hard-reset"]
    print(f"== flash {board['name']} ({board['role']}, {board['chip']}) on {port}"
          f"  built {info.get('built', '?')}  flags: {info.get('flags') or '(none)'}", flush=True)
    rc, out = run_esptool(
        board["chip"],
        ["--chip", chip["esptool_chip"]] + link
        + ["write-flash", "-z", "--flash-mode", "keep", "--flash-freq", "keep", "--flash-size", "keep"]
        + [x for addr, path in bins for x in (addr, path)])
    chip_found, mac = parse_esptool(out)
    if getattr(args, "uart", False):
        # The relay ends after RELAY_IDLE_MS of silence. Wait for that, then start the firmware.
        time.sleep(RELAY_IDLE_MS / 1000 + 1)
        if rc:
            die(f"flashing {board['name']} over UART failed (esptool exit {rc})")
        input(f"== {board['name']} flashed: tap RESET on the S3 to start the new firmware; then press Enter ")
    if rc:
        die(f"flashing {board['name']} on {port} failed (esptool exit {rc}); "
            f"is a monitor still open on {port}?")
    if board["mac"] and mac and mac != board["mac"]:
        die(f"{port} turned out to be {mac}, not {board['name']} ({board['mac']})")
    print(f"== {board['name']} flashed OK ({chip_found or '?'}, {mac or '?'})")


def cmd_flash(args, boards):
    picked, strict = select(boards, args.boards)
    for b in present(picked, strict, args.port, boards):
        flash(b, args, boards)


def cmd_reset(args, boards):
    picked, _ = select(boards, args.boards)
    bridge = bridge_board(boards)
    if not bridge:
        die("no bridge is connected: reset the device by hand (RESET, or BOOT+RESET for download mode)")
    for b in picked:
        if b["chip"] != "esp32s3":
            die(f"{b['name']}: reset goes through the bridge's lines to the device S3 only")
        reply = bridge_command(locate(bridge), "boot device" if args.download else "reset device")
        print(f"{b['name']}: {reply or 'no reply from the bridge'}")
        if not reply or not reply.startswith("ok"):
            sys.exit(1)


_say_lock = threading.Lock()


def say(line):
    """One whole line per write, so the lines of two boards never interleave."""
    with _say_lock:
        sys.stdout.write(line + "\n")
        sys.stdout.flush()


def monitor_one(board, port_override, prefix, stop):
    import serial
    tag = f"[{board['name']}] " if prefix else ""
    while not stop.is_set():
        port = port_override or locate(board)
        if not port:
            time.sleep(0.5)          # not plugged in (yet): wait for it to come back
            continue
        try:
            s = open_quiet(port)
        except (serial.SerialException, OSError):
            time.sleep(0.5)
            continue
        say(f"{tag}--- connected on {port} ---")
        buf = b""
        try:
            while not stop.is_set():
                buf += s.read(4096)
                *lines, buf = buf.split(b"\n")
                for line in lines:
                    say(tag + line.decode("utf-8", "replace").rstrip("\r"))
        except (serial.SerialException, OSError):
            say(f"{tag}--- disconnected ---")
        finally:
            s.close()


def cmd_monitor(args, boards):
    picked, _ = select(boards, args.boards)     # monitor does not require the boards: it waits for them
    if args.port and len(picked) > 1:
        die("--port works with one board only")
    stop = threading.Event()
    threads = [threading.Thread(target=monitor_one, args=(b, args.port, len(picked) > 1, stop), daemon=True)
               for b in picked]
    for t in threads:
        t.start()
    print("--- monitor: Ctrl-C to quit ---", flush=True)
    try:
        while True:
            time.sleep(1)
    except KeyboardInterrupt:
        stop.set()


# ---- commands ---------------------------------------------------------------

def cmd_list(args, boards):
    by_mac = {b["mac"]: b for b in boards.values() if b["mac"]}
    seen = set()
    print(f"{'PORT':24} {'BOARD':12} {'ROLE':12} {'CHIP':9} NOTE")
    for dev, serial_no, desc in list_ports():
        b = by_mac.get(norm_mac(serial_no))
        if b:
            seen.add(b["name"])
            print(f"{dev:24} {b['name']:12} {b['role']:12} {b['chip']:9}")
        else:
            print(f"{dev:24} {'-':12} {'-':12} {'-':9} unknown: deploy.py identify {dev}  ({desc})")
    for b in boards.values():
        if b["name"] not in seen:
            print(f"{b['port'] or '-':24} {b['name']:12} {b['role']:12} {b['chip']:9} (not connected)")


def cmd_identify(args, boards):
    rc, out = run_esptool(DEFAULT_CHIP, ["--port", args.port, "chip-id"])
    chip, mac = parse_esptool(out)
    if rc or not mac:
        die(f"esptool could not read {args.port} (is the board in download mode?)")
    known = [b for b in boards.values() if b["mac"] == mac]
    print()
    if known:
        b = known[0]
        print(f"{args.port}: {mac} is [boards.{b['name']}] ({b['role']}, {b['chip']})")
        if chip and chip != b["chip"]:
            print(f"WARNING: boards.toml says chip = \"{b['chip']}\", esptool found {chip}")
    else:
        print("New board, add to boards.toml (pick a name):\n")
        print(f"[boards.NAME]\nmac  = \"{mac}\"\nchip = \"{chip or DEFAULT_CHIP}\"\nrole = \"{ROLES[0]}\"\n"
              f"port = \"{stable_port(args.port)}\"")


def cmd_build(args, boards):
    picked, _ = select(boards, args.boards)
    build_boards(picked, args)


def cmd_deploy(args, boards):
    picked, strict = select(boards, args.boards)
    use = present(picked, strict, args.port, boards)   # fails before building when a named board is not there
    build_boards(use, args)
    for b in use:
        flash(b, args, boards)
    if args.monitor:
        cmd_monitor(args, boards)


def cmd_update(args, boards):
    """Install the core and libraries in CORES and LIBRARIES, so each chip in boards.toml can be built."""
    arduino_data_dir()
    urls = list(dict.fromkeys(c["index"] for c in CORES.values()))
    base = [x for u in urls for x in ("--additional-urls", u)]
    steps = [base + ["update"]]
    steps += [base + ["core", "install", f"{name}@{c['version']}"] for name, c in CORES.items()]
    if LIBRARIES:
        steps += [["lib", "update-index"], ["lib", "install", *LIBRARIES]]
    for step in steps:
        if subprocess.run(["arduino-cli"] + step).returncode:
            die("arduino-cli " + " ".join(step) + " failed")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("list", help="serial ports, and the board on each")
    p = sub.add_parser("identify", help="chip and MAC of the board on a port")
    p.add_argument("port")
    sub.add_parser("update", help="install the arduino core and libraries")
    p = sub.add_parser("reset", help="reset the device through the bridge")
    p.add_argument("boards", nargs="+", help="board name or the role (DEVICE)")
    p.add_argument("--download", action="store_true", help="reset into download mode (for flashing)")
    for name, hlp in (("build", "compile"), ("flash", "flash the last build"),
                      ("deploy", "build + flash"), ("monitor", "serial output")):
        p = sub.add_parser(name, help=hlp)
        p.add_argument("boards", nargs="+", help="board name, the role (DEVICE) or 'all'")
        p.add_argument("--port", help="use this port instead of finding the board (one board only)")
        if name in ("build", "deploy"):
            p.add_argument("--flags", action="append",
                           help="extra compiler flags, written as --flags='-DX -UY' (also $EXTRA_FLAGS)")
            p.add_argument("-v", "--verbose", action="store_true", help="verbose arduino-cli compile")
        if name in ("flash", "deploy"):
            p.add_argument("--uart", action="store_true",
                           help="flash over the bridge's UART relay (wired to the device's UART0), not its USB port")
        if name == "deploy":
            p.add_argument("--monitor", action="store_true", help="monitor the boards afterwards")
    args = ap.parse_args()
    boards = load_boards()
    {"list": cmd_list, "identify": cmd_identify, "update": cmd_update, "build": cmd_build,
     "flash": cmd_flash, "deploy": cmd_deploy, "monitor": cmd_monitor,
     "reset": cmd_reset}[args.cmd](args, boards)


if __name__ == "__main__":
    main()
