# AGENTS.md

Guidance for AI coding agents working in this repository.

## What this project is

Firmware and tooling for an ESP32-S3 that acts as a test device for a Raspberry Pi Zero W (the
"rpi-basic" project is the Pi side). The S3 is a composite USB device on its USB-C (OTG) port with:

- a HID keyboard and a HID mouse
- a read-only mass-storage disk, served from a test image held in PSRAM

The S3 has its own power supply, not the Pi's. The Pi boots from the S3 disk, and the test image
can be changed between runs over a UART.

## Layout

- `usbdev/usbdev.ino`: the firmware (Arduino sketch, arduino-esp32 4.0.0).
- `usbdev/partitions.csv`: flash layout (nvs + app only; no data partition).
- `deploy.py`: build, flash, identify and monitor. Reads `boards.toml`.
- `boards.toml`: one table per physical board (MAC, chip, role).
- `docs/PLAN.md`: goals, status, and open questions.
- `docs/I2C_PROTOCOL.md`: the debug-link contract with the Pi. Source of truth is rpi-basic's
  `kernel/dbg.h`. Keep this file in step with that header.

## Build and flash

- Needs Python 3.11+, pyserial, and arduino-cli with the esp32 4.0.0 core (`deploy.py update`).
- `python3 deploy.py build device` builds the sketch into `dist/` (git-ignored).
- The board must be in download mode to flash: hold BOOT, press RESET, then
  `python3 deploy.py flash usbdev1`. It appears as `/dev/ttyACM*` only in that mode.
- `deploy.py identify` resets the board when it finishes. Expect the firmware to restart.
- `PSRAM=enabled` and `ARDUINO_USB_MODE=0` are set by `deploy.py`. The sketch refuses to compile
  without them. Don't remove the `#error` checks.

## Constraints to keep in mind

- In the running firmware the USB-C port is the keyboard/mouse/disk device. It has no serial port.
  Serial output in the running firmware is on UART0 (GPIO43/44) and needs a separate adapter.
- The control UART is UART1, on GPIO4 (RX) and GPIO5 (TX), at 921600 baud. Pins are a first
  choice, not confirmed against the board. Keep clear of 19/20 (USB), 43/44 (UART0), the strapping
  pins 0/3/45/46, and the flash/PSRAM pins.
- The test image lives only in PSRAM. An S3 reset clears it, so the tester must upload again.
  The `load` command checks a CRC-32 (zlib polynomial) before accepting the image.
- Mass storage is read-only. Writing from the Pi is out of scope for now.
- No flash partition is used for the image. Don't add one without discussing flash wear.
- The I2C debug link has no authentication. It is for bench use only.

## Conventions

- Only commit when asked. Never commit build output or secrets.
- Don't add a model name to commit messages, PR text, or code comments.
- Update `docs/PLAN.md` when the status of a feature changes. It records what is verified on the
  board and what is not. Don't mark something verified unless the board confirmed it.
- Keep the sketch's control protocol described in its header comment in step with the code.
- Don't flash the board, or put it into download mode, without the user asking for it.

## Verified so far

- Composite enumeration on Linux: keyboard, mouse, and a mass-storage disk (verified with dmesg).
- Flash via download mode and `deploy.py flash`.
- The PSRAM build compiles. It has not been flashed or tested on the board.

## Not verified

- The mouse on the Pi's host.
- The control UART on GPIO4/5.
- A FAT32 image in place of the test data.
- Upload at 921600 baud.
