# rpi-esp32s3-usb

ESP32-S3 test device for a Raspberry Pi Zero W. Over its USB-C (OTG) port it presents a HID
keyboard, a HID mouse and a read-only mass-storage disk, as one composite USB device. The disk
holds a test image that a tester uploads over a UART.

- Plan and status: [docs/PLAN.md](docs/PLAN.md)
- I2C debug-link protocol: [docs/I2C_PROTOCOL.md](docs/I2C_PROTOCOL.md)
- Build, flash and conventions: [AGENTS.md](AGENTS.md)

Quick start:

    python3 deploy.py list
    python3 deploy.py build device

Licensed under the MIT License. See [LICENSE](LICENSE).
