# rpi-esp32s3-usb

ESP32-S3 firmware that acts as a composite USB device on the Raspberry Pi Zero W's
OTG port. It presents a HID keyboard, a HID mouse and a FAT32 mass-storage LUN, all
as interfaces of one device (TinyUSB). The Pi boots from it in the USB-boot test
setup, and it injects keyboard and mouse input into the Pi.

- Plan and status: [docs/PLAN.md](docs/PLAN.md)
- I2C debug link contract (single source of truth): [docs/I2C_PROTOCOL.md](docs/I2C_PROTOCOL.md)

## Build and flash

The firmware is an Arduino sketch in `usbdev/`, built by `deploy.py` (needs Python 3.11+,
pyserial, arduino-cli). Boards are listed in `boards.toml`.

    python3 deploy.py update                 install the esp32 core (4.0.0)
    python3 deploy.py list                   ports and the board on each
    python3 deploy.py identify /dev/ttyACMx  chip + MAC, to add a boards.toml entry
    python3 deploy.py build device

The sketch is a composite USB device on the USB-C (OTG) port: HID keyboard, HID mouse,
mass storage. It needs `ARDUINO_USB_MODE=0`, so the running firmware has no
`/dev/ttyACM*` port.

Flashing: hold BOOT, press RESET (download mode). The board then shows up as
`/dev/ttyACM*` on the same USB-C port, and `deploy.py deploy device` flashes it. Press
RESET again to run the firmware. Plain `monitor` needs the console, which is UART0
(GPIO43/44) and needs a separate adapter.

The control UART is UART1 on GPIO4 (RX) and GPIO5 (TX). Confirm these against the board.

The test image is not stored in flash. It is uploaded over the control UART into PSRAM
(`load <len> <crc32 hex>`, then the raw bytes), and the mass-storage disk serves it read-only.
PSRAM is lost on an S3 reset, so upload again after any reset. The firmware needs
`PSRAM=enabled`, which `deploy.py` sets.

Status: the composite sketch compiles for the ESP32-S3 with PSRAM. The PSRAM build has not
been flashed or tested on the board yet.
