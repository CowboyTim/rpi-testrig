# rpi-testrig

Test rig for a Raspberry Pi Zero W. The first part is an ESP32-S3 (the device) plugs into the Pi's OTG port and
presents one composite USB device:

- a HID keyboard and a HID mouse, to type and move on the Pi
- a read-only mass-storage disk, a FAT32 partition holding `KERNEL.IMG`, served from PSRAM
- a second, writable mass-storage disk (LUN 1): a 512 KiB FAT12 volume in PSRAM, empty at every boot

An ESP32-C3 (the bridge) sits on the PC's USB. It sends commands and images to the device over SPI.
The device keeps a copy of the disk image in its flash, so the image survives a device reset.

```
PC --USB (CDC)--> ESP32-C3 bridge --SPI--> ESP32-S3 device --USB OTG--> Raspberry Pi
```

## Quick start

    python3 deploy.py list
    python3 deploy.py build device
    python3 deploy.py flash device          # over the bridge, when it is connected

Build a disk image from a kernel file:

    python3 tools/make_disk.py KERNEL.IMG disk.bin

Upload it through the bridge with its `load <len> <crc32>` command, then the raw bytes (see
AGENTS.md for the bridge commands). `image` on the bridge reports what the device holds.

`tools/make_disk.py` writes an MBR with one FAT32 partition (type 0x0C) holding `KERNEL.IMG`. It
needs no system tools.

## Documentation

- [AGENTS.md](AGENTS.md): layout, build and flash, the SPI and control protocols, constraints
- [docs/PLAN.md](docs/PLAN.md): goals, status, and what is verified on the board
- [docs/I2C_PROTOCOL.md](docs/I2C_PROTOCOL.md): the debug-link protocol with the Pi

## License

MIT. See [LICENSE](LICENSE).
