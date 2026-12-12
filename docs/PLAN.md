# Plan: rpi-testrig

The rig tests the Raspberry Pi Zero W. Its first part is the ESP32-S3 USB test device. Later parts
can test the Pi's I2C, SPI, UART and GPIO. None of those is built yet.

## Goal

One ESP32-S3 as a composite USB device on the Raspberry Pi Zero W's OTG port. It is the
only device on that port, so no powered hub is needed. Interfaces:

1. HID keyboard
2. HID mouse
3. Mass storage (bulk-only transport) serving a FAT32 image

All three run as interfaces of one USB device under TinyUSB. The ESP32-S3 is flashed and
reset over its own USB or UART, so the test loop needs no person.

## Decisions

- **No WiFi or BLE on the device.** Considered for loading images, rejected as too bulky
  for a test device. Images are uploaded over a serial link instead.
- **Two-chip rig.** A second chip acts as a bridge: it presents a CDC serial port to the PC
  and forwards to the device S3 over SPI. CDC is plain serial and needs no host driver.
  Speed is about 0.5–1 MB/s, versus about 90 KB/s on a UART at 921600 baud (estimates, not measured).
  The bridge is an ESP32-C3 or an S3, not yet chosen.
- **Image in PSRAM, kept in flash.** The image is served from PSRAM. Each accepted upload is also saved
  to a `disk` data partition in flash, and reloaded at boot, so it survives an S3 reset. Flash wear is
  small: a save erases about 200 sectors, and it is skipped when the flash already holds the image.
- **Device S3 has its own supply,** not the Pi's, so it stays up while the Pi power-cycles.

## Why it matters

The Pi boots from USB in the preferred test. A small SD card holds only `bootcode.bin`.
`start.elf`, `fixup.dat`, `config.txt` and `kernel.img` come from a USB mass-storage device
on the OTG port. Success means the ESP32-S3 replaces the SD card as the normal boot medium.
Keyboard and mouse input on the Pi is also needed.

Verified on the board: the Pi booted `KERNEL.IMG` from the S3's disk over its OTG port, through a
FAT32 image (211492 bytes, read in 624 ms). The kernel then started and reached the BASIC prompt. The S3
enumerated as keyboard and mass storage on the Pi's host.

## Host side (Pi, rpi-basic; untested on the board)

- The Pi's DWC2 host already handles HID keyboard and mass storage, but not a composite
  device with several interfaces, and not a mouse.
- Parsing multiple interfaces per device is the main host-side work.
- Fallback if composite fails on the host: a Teensy 4 running the PJRC keyboard/mouse
  example for HID, plus a separate storage path. Not preferred.

## ESP32-S3 TODO

1. TinyUSB composite device: HID keyboard, HID mouse, mass storage (bulk-only transport;
   SCSI INQUIRY, READ CAPACITY, READ(10), WRITE(10)).
2. Mass storage serves a FAT32 image from flash or PSRAM. Use the image format from
   rpi-basic `tools/mkfat32.py` (boot files and long names).
3. Keyboard and mouse reports driven by commands from the I2C master.
4. Firmware update over the board's USB-serial port (`/dev/ttyACM*`), so `kernel.img` and
   the test image can change without touching the device. Done by `deploy.py`.
5. Optional, later: power-reset relay on the Pi's supply (planned, not decided).

## I2C debug link

The Pi is the I2C slave; the ESP32-S3 is the master. The Pi answers at 7-bit address
`0x42` on BSC pins 18 (SDA) and 19 (SCL). The wire format is in
[I2C_PROTOCOL.md](I2C_PROTOCOL.md). That file is the contract between the two projects.
When the Pi side changes, update it here and say so in the change.

The Pi side is currently at BIOS version 19.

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

## Unverified on the board

- BSC slave pins (18/19) and the FIFO depth. The datasheet does not give the FIFO depth.
- The mouse on the Pi's host (the keyboard is verified: text and F5 through the bridge ran a BASIC program).

## Next steps

1. Firmware is an Arduino sketch (`usbdev/usbdev.ino`, arduino-esp32 4.0.0, esp32s3). The core
   supports a composite device (HID keyboard, HID mouse and device-side MSC), so the sketch builds
   for it. The composite firmware runs on the USB-C (OTG) port, so flashing goes through the ROM
   download mode on the same port (hold BOOT, press RESET).
   Verified on Linux (dmesg): VID 303a PID 1001, product "ESP32S3_DEV", serial `9C139EF05078`
   (the MAC without colons). Interfaces: HID keyboard (`hid-generic`, input16), HID mouse
   (input17), mass storage (`usb-storage`, 64 MB "usbdev test disk", write-protected, zeros).
   Verified on a Pi host: keyboard and mass storage enumerate, and the Pi boots `KERNEL.IMG` from the
   S3's FAT32 disk. Not yet verified: the mouse on a Pi host, and the control UART.
2. The test image is uploaded into PSRAM (`load <len> <crc32>` over the control UART, or IMG_BEGIN
   over SPI from the bridge) and saved to the `disk` flash partition. The S3 has its own power supply,
   so the image survives Pi power cycles. It is reloaded from flash after an S3 reset. Verified on the
   board: after a RESET tap the S3 reports `ok image 790016 crc 60b6b05e` with no re-upload. Host
   sees `sdb` (test disk) with partition `sdb1` of 525272 sectors. On the host, `sdb1` mounts read-only
   as FAT32, and `KERNEL.IMG` is byte-identical to `kernel-usb.img` (`cmp` on the host, exit 0). The
   whole path is verified: upload over SPI, flash save, reload after reset, and the host mount.
   The SD card holds the fixed loader kernel.
3. Control UART (UART1, GPIO4/RX, GPIO5/TX) carries a line protocol for the keyboard, mouse and upload.
   Command set is a first proposal in the sketch header. Pins to confirm against the board.
4. Get the composite device enumerating on a host PC before touching the Pi.
5. Implement the I2C slave-protocol client on the ESP32-S3 against the Pi's `dbg.h`.
