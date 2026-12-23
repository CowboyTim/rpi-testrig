# Plan: rpi-testrig

The rig tests the Raspberry Pi Zero W. Its first part is the ESP32-S3 USB test device. Later parts
can test the Pi's I2C, SPI, UART and GPIO. None of those is built yet.

## Goal

One ESP32-S3 as a composite USB device on the Raspberry Pi Zero W's OTG port. It can sit directly on
that port or behind a USB hub (see "USB hub on the Pi's OTG port" below). Interfaces:

1. HID keyboard
2. HID mouse
3. Mass storage (bulk-only transport) serving a FAT32 image

All three run as interfaces of one USB device under TinyUSB. The S3 is flashed through the bridge
(`download device` over SPI, then `deploy.py flash device`), so the test loop needs no person.

## Decisions

- **No WiFi or BLE on the device.** Considered for loading images, rejected as too bulky
  for a test device. Images are uploaded over the bridge's serial line instead.
- **Two-chip rig.** The bridge is an ESP32-C3. It presents a CDC serial port to the PC
  and forwards to the device S3 over SPI. CDC is plain serial and needs no host driver.
  Speed is about 0.5–1 MB/s, versus about 90 KB/s on a UART at 921600 baud (estimates, not measured).
- **Image in PSRAM, kept in flash.** The image is served from PSRAM. Each accepted upload is also saved
  to a `disk` data partition in flash, and reloaded at boot, so it survives an S3 reset. Flash wear is
  small: a save erases about 200 sectors, and it is skipped when the flash already holds the image.
- **Device S3 has its own supply,** not the Pi's, so it stays up while the Pi power-cycles.
- **Timing lives in the bridge.** `key tap` hold and jitter, and `wait`, run on the C3, so the S3
  firmware and the SPI protocol stay unchanged.

## Why it matters

The Pi boots from USB in the preferred test. A small SD card holds only `bootcode.bin`.
`start.elf`, `fixup.dat`, `config.txt` and `kernel.img` come from a USB mass-storage device
on the OTG port. Success means the ESP32-S3 replaces the SD card as the normal boot medium.
Keyboard and mouse input on the Pi is also needed.

## Status

Verified on the board:

- Composite enumeration on Linux (dmesg): keyboard, mouse and mass storage.
- Composite enumeration on the Pi: keyboard and mass storage. The Pi boots `KERNEL.IMG` from the
  S3's FAT32 disk over its OTG port (211492 bytes, read in 624 ms) and reaches the BASIC prompt.
- Keyboard on the Pi: `text` and `key tap` through the bridge typed a BASIC program, and F5
  (`key tap 0x3E`) ran it.
- SPI link: 20 of 20 `ping device` round trips through the bridge.
- Image path: upload over SPI, flash save, reload after an S3 reset (`ok image 790016 crc 60b6b05e`
  with no re-upload), and on the host `sdb1` mounts read-only as FAT32 with `KERNEL.IMG` byte-identical
  to `kernel-usb.img`.
- Flashing: `download device` over SPI, then `deploy.py flash device`. The hash was verified, and one
  RESET tap on the S3 followed.
- `usb unplug` / `usb plug` on the Pi (rpi-basic): soft disconnect of the S3's OTG port (SFTDISCON in
  DCTL). `usb unplug` removes U0: and U1:, `DIR` shows NO DRIVE while unplugged, and both come back as
  FAT12 by themselves after `usb plug`. Earlier, the keyboard re-enumerated with no errors on the Pi.
- The bridge's power off/on does not reach the Pi on this rig.

Built and flashed, verified on the host only:

- A second mass-storage LUN (LUN 1): a writable 512 KiB FAT12 (vfat) volume in PSRAM, formatted at
  every boot and not saved to flash (`0d52247`). The 1 MiB build failed on the Pi (MEDIUM NOT PRESENT; likely
  the second PSRAM allocation did not fit), so the disk is now 512 KiB. The FAT12 layout was checked on
  the host (BPB, FAT copies, label). Flashed over USB-C, and on this PC the kernel attaches `sdc`:
  1024 blocks, 512 KiB, write protect off, media present, no partition table. Not yet verified on the
  Pi, and no write has been tested. The Pi's FAT driver mounts only FAT32, so it needs FAT12 support
  before it can read this disk. Open question: the Pi's boot ROM must still boot from LUN 0.

Not verified on the board:

- The mouse on the Pi (move, click, wheel). The mouse enumerates on Linux only.
- Key hold, jitter and `wait` on the Pi. The bridge with this timing is flashed (`36790d1`), and only
  its replies were checked.
- Key repeat on the Pi. The rig holds a key down until released. Repeat must be done by the Pi side.
- The control UART on GPIO4/5, and upload at 921600 baud.
- Six Pi upload-and-REBOOT runs of the FAT12 disk: no enumeration failure on any boot. Only the
  FAT12 disk on LUN 0 was tested, with no writes.

## Host side (Pi, rpi-basic)

- The Pi's DWC2 host handles the composite device for keyboard and mass storage. The mouse is not yet
  verified on the Pi.

## Remaining work

1. Test the mouse on the Pi: `move`, `click`, `button`, `wheel` through the bridge.
2. Key repeat on the Pi side (rpi-basic): a held key is repeated by the Pi's driver, not by the rig.
3. Decide whether the control UART (UART1, GPIO4/5) is still needed. The bridge uses SPI, and the
   UART path is untested.
4. Implement the I2C slave-protocol client on the S3 against the Pi's `dbg.h`. Not started: the
   firmware has no I2C code yet.
5. Optional, later: power-reset relay on the Pi's supply (planned, not decided).

## I2C debug link

The Pi is the I2C slave; the ESP32-S3 is the master. The Pi answers at 7-bit address
`0x42` on BSC pins 18 (SDA) and 19 (SCL). The wire format is in
[I2C_PROTOCOL.md](I2C_PROTOCOL.md). That file is the contract between the two projects.
When the Pi side changes, update it here and say so in the change.

The Pi side is currently at BIOS version 19. Still unverified: the BSC slave pins (18/19) and the
FIFO depth, which the datasheet does not give.

## USB hub on the Pi's OTG port

Partly verified. The S3 cannot fake a hub: its USB controller has one device address, and a hub's
downstream devices each need their own. So the hub is a real USB 2.0 hub board between the Pi's OTG
port and the rig devices.

- **Wiring:** Pi OTG to hub upstream port. The S3 (usbdev1) on one downstream port. Later, a
  second rig device or a stick on another port. The hub's own power is separate.
- **Verified on the board (reported by the owner):** the Pi's rpi-basic USB host handles the hub, and
  the S3 behind it works. Not yet recorded: which S3 interfaces were checked, and the
  `usb unplug` / `usb plug` re-enumeration test through the hub.
- **Open:** the hub board's power path and whether the Pi's OTG supply can take the extra load.
- **Planned, in rpi-basic (not this repo):** LEGO MINDSTORMS EV3 brick driver on a downstream port.
  The EV3 presents USB ID 0694:0005. The mindstorms session has used the brick as a HID device
  (1024-byte reports), so its endpoints may be interrupt, not bulk. Unconfirmed: nobody has dumped
  the descriptors yet. The direct-command format comes from LEGO's EV3 Communication Developer Kit,
  not from memory.

### Several S3s on one bridge

Yes, one bridge can serve several S3s, with changes:

- **SPI bus:** SCK, MOSI and MISO can be shared. Each S3 gets its own CS line, and its own
  READY line. Only one CS is low at a time. MISO must be released (not driven) on an unselected S3.
- **Per-device lines:** each S3 also needs EN and GPIO0 for reset and download mode, and optionally
  its own UART pair. The bridge pins used today are 0, 1, 3, 4, 5, 6, 7, 10, 20 and 21. The
  C3's free pins are few (2, 8 and 9 are the remaining candidates, but 2, 8 and 9 are strapping
  pins on the C3; check them against the datasheet). A second S3 needs at least CS and READY,
  which may fit, but EN, GPIO0 and UART for two devices will not. A second bridge or an I/O
  expander may be needed.
- **Protocol:** frames carry no device address. The bridge would select the device by CS, and
  commands like `ping device` and `download device` would need a device index (for example
  `ping device 2`). The header in `usbdev/usbdev.ino` and `bridge/bridge.ino` would change
  together.
- **Identity:** each S3 gets its own `boards.toml` entry (MAC, role). `deploy.py` would need to
  pick the S3 by MAC, and the bridge would need to know which port is which.
- **Not verified:** nothing above is built or tested.

## Planned: other Pi buses

Not started. Each needs a design before code:

- **I2C:** the debug link above (the Pi is the slave, the S3 the master).
- **SPI:** a bus test against the Pi's SPI pins, to check the link and the pin map.
- **UART:** the Pi's serial console (`/dev/ttyUSB0` on the Pi side) and the test path.
- **GPIO:** drive and read the Pi's GPIO lines, to test them and the wiring.

## Open items

- UART flashing fails at the esptool stub upload (bit errors on the wire). USB flashing works.
- EN (GPIO1) and GPIO0 (GPIO10) are not wired and will not be. `reset device` and `boot device`
  have no effect. Use `download device` over SPI, then one RESET tap on the S3.
- Whether `power off` cuts the Pi's supply is unverified. Back-power through the OTG cable is
  suspected. Check the Pi's 5 V path before relying on a power cycle.
