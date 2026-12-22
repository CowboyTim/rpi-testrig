# Handoff: controlling the rig over the bridge's serial port

For agents and scripts that drive the rig from the PC. Source of truth is `bridge/bridge.ino`
(the command set in its header comment) and `deploy.py`. If they disagree with this file, the code wins.

## What the port is

- `/dev/ttyACM*` on the PC is the **ESP32-C3 bridge** (`bridge1` in `boards.toml`, MAC
  `EC:DA:3B:BF:71:5C`). It is not the Pi's port and not the S3's. Find it with `python3 deploy.py list`
  (it shows the board on each port). Don't assume `ttyACM0`: the number changes with plug order.
- The S3 (`usbdev1`) is on the Pi's OTG port. The S3 has **no serial port** in the running firmware.
  Its only UART is UART0 on GPIO43/44, which needs a separate adapter and is not used for control.
- So all control goes through the bridge's CDC line, and the bridge talks to the S3 over SPI.

```
PC  --CDC line (/dev/ttyACM*)-->  bridge (C3)  --SPI-->  device (S3)  --USB OTG-->  Pi
                                  |--MOSFET--> Pi power
```

## Opening the port

- 115200 8N1. The baud rate is ignored on CDC, but keep the setting anyway.
- **Open with DTR high.** A DTR-low open resets the C3 and can wedge the bridge until it is replugged.
  `deploy.py` `open_bridge()` does this. Copy it rather than opening with a bare `serial.Serial(port)`,
  because a tool's default DTR state is not something this file can vouch for.
- Set `dtr` before `open()`, and keep RTS low, as the example below does.

## Line protocol

- One command per line, ended by `\n`. A `\r` is ignored. Lines over 299 characters get `err line too long`.
- Every command gets exactly one reply line, starting with `ok` or `err`, except `uart` (see below)
  and `help`, which sends one `help ...` line per command and then `ok help`. Read until a line that
  starts with `ok` or `err`.
- Commands are handled one at a time. Wait for the reply before you send the next.
- Some device commands take a few tens of milliseconds. `load` takes longer: a power cycle, then
  the upload, which is bounded by a 2 s wait per 240-byte chunk. Use a read timeout of at least 30 s for `load`.

## Commands

| Command | Reply | What it does |
|---|---|---|
| `help` | `help <usage> ...` line per command, then `ok help` | Lists every command with its usage. Use it to check the bridge's command set against this table. |
| `ping` | `ok pong bridge` | Bridge is alive. Send this first. |
| `ping device` | `ok pong device` | Round trip to the S3 over SPI. Checks the link. |
| `info` | `ok bridge spi <hz> ready <0\|1> power <on\|off>` | Link and Pi power state. |
| `power` | `ok power on` / `ok power off` | Reports Pi power. |
| `power on` / `power off` | same | Switches Pi power (MOSFET). |
| `text <string>` | `ok` | Types the string on the Pi's keyboard. Long strings are split into chunks. |
| `key down\|up <usage>` | `ok` | One HID keyboard usage, held or released now. `key down 0x04` is `a` held. Usage is 0..255. The key stays down until `up` or an S3 reset. Several keys can be held at once (up to 6 non-modifier keys plus the modifiers 0xE0..0xE7). `up` on a key that is not held sends the current report unchanged. The bridge does not track held keys, and the firmware has no timeout. Key repeat is not done by the S3 or the bridge; the Pi side must implement it. |
| `key tap <usage>` | `ok` | Down and up at once, with no hold time. `key tap 0x04` is `a`, `key tap 0x28` is Enter. |
| `key tap <usage> <hold_ms> [jitter_ms]` | `ok` / `err key up failed (SPI): the key may still be down` | Down, wait `hold_ms` plus or minus up to `jitter_ms` (random, never negative), then up. `hold 0` is down and up as fast as SPI allows. The bridge does the waiting, so the S3 stays responsive. |
| `wait <ms> [jitter_ms]` | `ok` | Pause the bridge for `ms` plus or minus up to `jitter_ms`. `0` is allowed. Use it for gaps between commands. While it waits, the bridge reads no serial input, so input sent during the wait is buffered until it finishes. Limit: 60000 ms per value. |
| `usb unplug [ms]` | `ok` / `err usb unplug failed (SPI): ...` / `err usb replug failed (SPI): ...` | Soft disconnect: the S3's USB port drops off the Pi's bus for `ms` (default 2000, max 60000), then is attached again, so the Pi sees an unplug and a replug. Reply comes after the re-attach. The bridge does the waiting. |
| `usb plug` | `ok` / `err usb plug failed (SPI)` | Attach the S3 now. For recovery after a failed `usb unplug`. |
| `move <dx> <dy>` | `ok` | Relative mouse move, each -32768..32767. |
| `click l\|r\|m` | `ok` | Mouse click: left, right or middle. |
| `button down\|up\|click l\|r\|m` | `ok` | Mouse button, separate from click. |
| `wheel <n>` | `ok` | Mouse wheel, -127..127. |
| `image` | `ok image <len> crc <hex8>` or `ok image none` | What the S3 currently holds. |
| `load <len> <crc32 hex>` | `ok image <len>, Pi on` | Upload a disk image. See below. |
| `download device` | `ok download device: restarting into download mode` | S3 goes into ROM download mode over SPI. For flashing. |
| `reset device` | `ok reset device` | **Has no effect.** EN is not wired. |
| `boot device` | `ok boot device (download mode)` | **Has no effect.** GPIO0 is not wired. |
| `uart` | none | Flashing relay. Not a control command. See below. |
| `frame <hex>` | two lines of hex | Diagnostic: sends raw SPI bytes. Not for normal use. |

Error replies look like `err usage: ...`, `err no reply from device (SPI)`, or
`err device status <n>` (the S3's status code; `4` is a CRC mismatch).

Keyboard commands return `ok` when the S3 accepted them. On the Pi, `text` and `key tap` were verified:
they typed a BASIC program, and `key tap 0x3E` (F5) ran it. Mouse effects are not verified. Don't treat
`ok` as proof that the Pi got the input.

## Loading a disk image (`load`)

1. Send the line `load <len> <crc32 hex>\n`. `len` is the byte count (1..1048576). The CRC is the
   zlib CRC-32 of the bytes, in hex, e.g. `60b6b05e`. In Python: `zlib.crc32(data) & 0xffffffff`.
2. Right after that line, send **exactly `len` raw bytes**. Don't send a newline after them.
3. The bridge powers the Pi off, waits about 1 s, uploads the bytes to the S3 in 240-byte chunks,
   checks the CRC on the S3, then powers the Pi on.
4. Reply: `ok image <len>, Pi on`. On any failure the reply is `err load: ...; Pi stays off`.

The S3 keeps the image in its `disk` flash partition, so it survives an S3 reset. Upload again only
when the image changes. Check with `image` first: it reports the length and CRC the S3 holds.

Mass storage on the Pi is read-only, and the image is a FAT32 disk. The S3 also exposes a second LUN,
a writable 512 KiB FAT12 volume in PSRAM. It is formatted at every boot and not saved to flash, so its
contents are gone after an S3 reset. The bridge has no command for it.

The FAT32 image is built by `tools/make_disk.py` from a kernel image: `python3 tools/make_disk.py KERNEL.IMG out.bin`.

## The `uart` command (not a control channel)

`uart` is a relay to the S3's UART0, so esptool can flash the S3 over the bridge. It sends **no reply
line**. After `uart`, the bytes on the port are esptool's, and the relay ends after 5 s of silence from the PC.
It is for flashing only. Don't use it to talk to the Pi.

UART flashing currently fails at the esptool stub upload (bit errors). USB flashing works: run
`download device` first, then `python3 deploy.py flash device`, then tap RESET on the S3 once.

## Example (pyserial)

```python
import serial, zlib

def open_bridge(port):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 30
    s.dtr = True          # DTR high: DTR low resets the bridge
    s.rts = False
    s.open()
    return s

def cmd(s, line):
    s.write((line + "\n").encode())
    return s.readline().decode(errors="replace").strip()

s = open_bridge("/dev/ttyACM0")   # find the right port with: python3 deploy.py list
print(cmd(s, "ping"))             # ok pong bridge
print(cmd(s, "ping device"))      # ok pong device
print(cmd(s, "image"))            # ok image ... or ok image none
data = open("out.bin", "rb").read()
s.write(f"load {len(data)} {zlib.crc32(data) & 0xffffffff:08x}\n".encode())
s.write(data)
print(s.readline().decode().strip())   # ok image N, Pi on
```

This example has not been run against the board. Check `ping` and `image` first.

## Things not to do

- Don't send `reset device` or `boot device` expecting an effect. They do nothing on this board.
- Don't open the port with DTR low.
- Don't send bytes after `uart` expecting a reply line.
- Don't run `git clean -fdx` in the repo (it deletes `kernel-usb.img`).
- Don't flash the S3, or put it into download mode, unless the user asked for it.
- Don't power the Pi on or off, or upload an image, unless the task needs it: it changes the Pi's state.

## Status

- Verified on the bench: `help` (24 lines, then `ok help`, flashed in `8ceac67`), `ping`, `ping device` (20 of 20 round trips), `image` and `load` with CRC
  check, `download device`, and flash persistence across an S3 reset.
- Verified on the Pi: keyboard input through `text` and `key tap` (typed a program, F5 ran it).
- `usb unplug` and `usb plug`: replies verified on the bench (`usb unplug 2000` ok in 2.01 s, then
  `ping device` ok). On the Pi (UART log): the port went empty about 1 s after the command, and the
  keyboard came back on re-enumeration with no errors. Mass storage re-enumeration is not verified,
  because the Pi's SD card took precedence.
- Not verified: mouse and `wheel` effects on the Pi; `load` at 921600 baud; UART flashing; the mass
  storage mount and remove path after `usb unplug`.
