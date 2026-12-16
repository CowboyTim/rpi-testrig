// usbdev: ESP32-S3 composite USB test device (Arduino, TinyUSB on the USB-C/OTG port).
//
// One USB device with three interfaces, seen by the host (the Pi):
//   - HID keyboard
//   - HID mouse
//   - mass storage, two LUNs:
//       LUN 0: read-only disk, served from a test image held in PSRAM
//       LUN 1: writable 512 KiB FAT12 volume (vfat on Linux) held in PSRAM. Formatted at every boot,
//              never saved to flash, so its contents are lost on an S3 reset
//
// The test image is uploaded into PSRAM over the SPI link from the bridge (the normal path, see
// below), or over the control UART (UART1, below). Each accepted image is also saved to the 'disk'
// data partition in flash (partitions.csv), and loaded back into PSRAM at boot. So the image
// survives an S3 reset; the bridge only needs to upload again when the image changes.
//
// Control line (text, one command per line; replies end with a newline):
//   ping                      -> ok pong
//   info                      -> ok image <len> crc <crc32 hex>   or   ok image none
//   load <len> <crc32 hex>    -> then exactly <len> raw bytes. Reply: ok <len>, or err <reason>
//   text <string>             types the string on the keyboard
//   move <dx> <dy>            relative mouse move (steps of at most 127)
//   click l|r|m               mouse button click
//
// SPI link from the bridge (ESP32-C3, role BRIDGE). The bridge is the SPI master; this board is
// the slave. Frames are 256 bytes, full duplex, MSB first, SPI mode 0. The reply to frame N is
// sent during frame N+1, so the bridge sends a NOP frame to collect it. READY is high while this
// board can accept the next frame.
//   request:  [0]=0xB1 [1]=seq [2]=cmd [3]=len [4..4+len)=payload [255]=sum of bytes 0..254
//   reply:    [0]=0xB2 [1]=seq [2]=cmd [3]=len [4]=status [5..4+len)=data [255]=sum
//   status: 0 ok, 1 bad frame, 2 unknown command, 3 address out of range, 4 CRC mismatch,
//           5 no upload in progress, 6 USB core not found (USB_LINK)
//   cmd 0x00 NOP (no action, idle reply)
//   cmd 0x01 PING                    -> data "pong"
//   cmd 0x10 KBD_TEXT  payload: ASCII to type (up to 251 bytes)
//   cmd 0x11 KBD_RAW   payload: action (0 down, 1 up, 2 tap), HID usage
//   cmd 0x20 MOUSE_MOVE  payload: dx int16 LE, dy int16 LE (split into steps of 127)
//   cmd 0x21 MOUSE_BUTTON payload: action (0 down, 1 up, 2 click), mask (1 left, 2 right, 4 middle)
//   cmd 0x22 MOUSE_WHEEL payload: wheel int8
//   cmd 0x30 IMG_BEGIN  payload: len u32 LE, crc32 u32 LE. Starts an upload and drops the old image
//                       (the disk reads as zeros until IMG_END)
//   cmd 0x31 IMG_DATA   payload: offset u32 LE, then up to 240 image bytes at that offset
//   cmd 0x32 IMG_END    checks the CRC-32 of the whole image; the image is kept only if it matches,
//                       then saved to flash (after the reply)
//   cmd 0x33 IMG_INFO   data: len u32 LE, crc32 u32 LE (both 0 when there is no image)
//   cmd 0x40 REBOOT_DOWNLOAD  reply ok, then the chip restarts into the ROM download mode (for
//                       flashing over the bridge's UART). The image is reloaded from flash at boot.
//   cmd 0x50 USB_LINK   payload: action (0 detach, 1 attach). Soft disconnect of the OTG port: the
//                       host sees the device unplugged (0), then enumerates it again (1). Status
//                       ST_USB if the USB core is not where expected (nothing is changed then).
//
// Needs ARDUINO_USB_MODE=0 (TinyUSB on OTG) and PSRAM=enabled. deploy.py sets both. The console
// is UART0 (GPIO43/44): the USB-Serial/JTAG port is off in this mode.

#if ARDUINO_USB_MODE != 0
#error "usbdev needs ARDUINO_USB_MODE=0 (TinyUSB on the OTG port); deploy.py sets it"
#endif
#if !defined(BOARD_HAS_PSRAM)
#error "usbdev needs PSRAM=enabled; deploy.py sets it"
#endif

#include "USB.h"
#include "USBHIDKeyboard.h"
#include "USBHIDMouse.h"
#include "USBMSC.h"
#include "driver/spi_slave.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_partition.h"
#include "soc/rtc_cntl_reg.h"
#include <stdio.h>
#include <string.h>

// Control UART (UART1). Not the console pins (43/44) and not the USB pins (19/20).
// Pins are a first choice; confirm them against the board's pinout.
static const int CTRL_RX = 4;
static const int CTRL_TX = 5;
static const uint32_t CTRL_BAUD = 921600;
static const uint32_t CTRL_BYTE_TIMEOUT_MS = 2000;

// Test image buffer in PSRAM. Largest image accepted, in bytes.
static const uint32_t IMAGE_MAX = 1024 * 1024;
static const uint32_t MSC_BLOCK = 512;
// Disk size in blocks: the full disk made by tools/make_disk.py (MBR + FAT32 partition). Must match
// that script's PART_START + part_sectors. Blocks past the stored image read as zeros.
static const uint32_t MSC_BLOCKS = 525335;

static uint8_t *image = NULL;       // PSRAM buffer, allocated in setup()
static uint32_t image_len = 0;      // 0 = no image loaded: the LUN reads as all zeros
static uint32_t image_crc = 0;
static bool uploading = false;      // an SPI upload is in progress (IMG_BEGIN .. IMG_END)
static uint32_t upload_len = 0;     // length and CRC announced by IMG_BEGIN
static uint32_t upload_crc = 0;
static volatile bool download_reboot_pending = false;   // set by REBOOT_DOWNLOAD, acted on in loop()

// Flash copy of the image, in the 'disk' data partition. Layout:
//   [0..8)   magic "USBDISK1"
//   [8..12)  image length, u32 LE
//   [12..16) image CRC-32, u32 LE
//   [16..)   image bytes
// The header is written last. A save interrupted before that leaves no valid header, and the
// CRC check at boot rejects a half-written image.
static const char FLASH_MAGIC[8] = {'U', 'S', 'B', 'D', 'I', 'S', 'K', '1'};
static const char *DISK_PARTITION = "disk";
static const uint32_t FLASH_HDR = 16;
static const esp_partition_t *disk_part = NULL;
static uint32_t flash_len = 0;                  // what the flash holds (0 = none valid)
static uint32_t flash_crc = 0;
static volatile bool save_pending = false;      // set after an image is accepted; saved in loop()

USBHIDKeyboard Keyboard;
USBHIDMouse Mouse;
USBMSC MSC;     // LUN 0: the test image disk (read-only)
USBMSC MSC2;    // LUN 1: the writable scratch disk. Same MSC interface, so no extra descriptor

// ---- CRC-32 (zlib polynomial, same result as zlib.crc32) ----------------------

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
  crc = ~crc;
  while (n--) {
    crc ^= *p++;
    for (int k = 0; k < 8; k++) {
      crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
    }
  }
  return ~crc;
}

// ---- mass storage (read-only, from PSRAM) -------------------------------------

static int32_t msc_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
  uint32_t addr = lba * MSC_BLOCK + offset;
  uint8_t *dst = (uint8_t *)buffer;
  // Bytes past the end of the image read as zero.
  if (addr >= image_len) {
    memset(dst, 0, bufsize);
  } else {
    uint32_t n = image_len - addr;
    if (n > bufsize) {
      n = bufsize;
    }
    memcpy(dst, image + addr, n);
    memset(dst + n, 0, bufsize - n);
  }
  return bufsize;
}

static int32_t msc_write(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
  (void)lba;
  (void)offset;
  (void)buffer;
  return bufsize;   // not writable: the host is told so, and the data is dropped
}

// ---- mass storage LUN 1: writable FAT12 volume in PSRAM ----------------------------

static const uint32_t RW_BLOCK = 512;
static const uint32_t RW_BLOCKS = 1024;             // 512 KiB (PSRAM is 2 MB; the image buffer takes 1 MiB)
static const uint32_t RW_SPC = 2;                   // sectors per cluster (492 clusters: FAT12)
static const uint32_t RW_RESERVED = 1;
static const uint32_t RW_FATS = 2;
static const uint32_t RW_ROOT_ENTRIES = 512;        // 32 sectors of 32-byte entries
static const uint32_t RW_FAT_SECTORS = 3;           // 1006 FAT12 entries = 1509 bytes
static const uint32_t RW_ROOT_SECTORS = RW_ROOT_ENTRIES * 32 / RW_BLOCK;
static uint8_t *rw_disk = NULL;                     // PSRAM buffer, allocated in setup()

static void le16_put(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

// Writes an empty FAT12 volume with a volume label, over the whole buffer.
static void rw_format(uint8_t *d) {
  memset(d, 0, RW_BLOCKS * RW_BLOCK);
  // Boot sector (BIOS parameter block)
  d[0] = 0xEB;
  d[1] = 0x3C;
  d[2] = 0x90;
  memcpy(d + 3, "MSDOS5.0", 8);
  le16_put(d + 11, RW_BLOCK);                 // bytes per sector
  d[13] = RW_SPC;
  le16_put(d + 14, RW_RESERVED);
  d[16] = RW_FATS;
  le16_put(d + 17, RW_ROOT_ENTRIES);
  le16_put(d + 19, RW_BLOCKS);                // total sectors (16-bit field)
  d[21] = 0xF8;                               // media: fixed disk
  le16_put(d + 22, RW_FAT_SECTORS);
  le16_put(d + 24, 32);                       // sectors per track (geometry only)
  le16_put(d + 26, 2);                        // heads
  d[36] = 0x80;                               // drive number
  d[38] = 0x29;                               // extended boot signature
  const uint32_t serial = 0x52570001u;        // volume serial, little endian
  for (int i = 0; i < 4; i++) {
    d[39 + i] = (uint8_t)(serial >> (8 * i));
  }
  memcpy(d + 43, "RWDISK     ", 11);          // volume label (11 bytes)
  memcpy(d + 54, "FAT12   ", 8);
  d[510] = 0x55;
  d[511] = 0xAA;
  // FAT copies: entry 0 = media byte, entry 1 = end-of-chain marker. Everything else is free.
  for (uint32_t f = 0; f < RW_FATS; f++) {
    uint8_t *fat = d + (RW_RESERVED + f * RW_FAT_SECTORS) * RW_BLOCK;
    fat[0] = 0xF8;
    fat[1] = 0xFF;
    fat[2] = 0xFF;
  }
  // Root directory: one volume label entry
  uint8_t *root = d + (RW_RESERVED + RW_FATS * RW_FAT_SECTORS) * RW_BLOCK;
  memcpy(root, "RWDISK     ", 11);
  root[11] = 0x08;                            // attribute: volume label
}

static int32_t rw_read(uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize) {
  const uint32_t size = RW_BLOCKS * RW_BLOCK;
  uint32_t addr = lba * RW_BLOCK + offset;
  uint8_t *dst = (uint8_t *)buffer;
  if (addr >= size) {
    memset(dst, 0, bufsize);
    return bufsize;
  }
  uint32_t n = size - addr;
  if (n > bufsize) {
    n = bufsize;
  }
  memcpy(dst, rw_disk + addr, n);
  memset(dst + n, 0, bufsize - n);
  return bufsize;
}

static int32_t rw_write(uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize) {
  const uint32_t size = RW_BLOCKS * RW_BLOCK;
  uint32_t addr = lba * RW_BLOCK + offset;
  if (addr < size) {
    uint32_t n = size - addr;
    if (n > bufsize) {
      n = bufsize;
    }
    memcpy(rw_disk + addr, buffer, n);
  }
  return bufsize;   // bytes past the end of the volume are dropped
}

// ---- control line -----------------------------------------------------------

static char line[96];
static size_t line_len = 0;

static void reply(const char *s) {
  Serial1.print(s);
  Serial1.print('\n');
}

static void mouse_move(int dx, int dy) {
  while (dx != 0 || dy != 0) {
    int8_t sx = (int8_t)(dx > 127 ? 127 : (dx < -127 ? -127 : dx));
    int8_t sy = (int8_t)(dy > 127 ? 127 : (dy < -127 ? -127 : dy));
    Mouse.move(sx, sy);
    dx -= sx;
    dy -= sy;
  }
}

static uint32_t le32_get(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void le32_put(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

// Boot: copies the flash image into PSRAM if its header and CRC are good.
static void flash_load() {
  disk_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, DISK_PARTITION);
  if (!disk_part) {
    Serial.println("usbdev: no 'disk' flash partition; the image is not kept across resets");
    return;
  }
  uint8_t hdr[FLASH_HDR];
  if (esp_partition_read(disk_part, 0, hdr, FLASH_HDR) != ESP_OK || memcmp(hdr, FLASH_MAGIC, 8) != 0) {
    Serial.println("usbdev: flash disk holds no image");
    return;
  }
  uint32_t len = le32_get(hdr + 8), crc = le32_get(hdr + 12);
  if (len == 0 || len > IMAGE_MAX || FLASH_HDR + len > disk_part->size) {
    Serial.printf("usbdev: flash image length %lu invalid, ignored\n", (unsigned long)len);
    return;
  }
  if (esp_partition_read(disk_part, FLASH_HDR, image, len) != ESP_OK) {
    Serial.println("usbdev: flash read failed, no image");
    return;
  }
  if (crc32_update(0, image, len) != crc) {
    Serial.println("usbdev: flash image CRC mismatch, ignored");
    return;
  }
  image_len = len;
  image_crc = crc;
  flash_len = len;
  flash_crc = crc;
  Serial.printf("usbdev: image %lu bytes loaded from flash\n", (unsigned long)len);
}

// Runs from loop(), never from the SPI task: erasing flash stalls the CPU for a while.
static void flash_save() {
  if (!disk_part || image_len == 0) return;
  uint32_t len = image_len, crc = image_crc;
  if (len == flash_len && crc == flash_crc) return;      // already stored: no erase, no wear
  uint32_t span = (FLASH_HDR + len + 4095) & ~4095u;    // erase whole sectors, header sector included
  if (span > disk_part->size) {
    Serial.println("usbdev: image does not fit the disk partition, not saved");
    return;
  }
  flash_len = 0;                                         // until the new header is written
  flash_crc = 0;
  if (esp_partition_erase_range(disk_part, 0, span) != ESP_OK ||
      esp_partition_write(disk_part, FLASH_HDR, image, len) != ESP_OK) {
    Serial.println("usbdev: flash save failed");
    return;
  }
  uint8_t hdr[FLASH_HDR] = {0};
  memcpy(hdr, FLASH_MAGIC, 8);
  le32_put(hdr + 8, len);
  le32_put(hdr + 12, crc);
  if (esp_partition_write(disk_part, 0, hdr, FLASH_HDR) != ESP_OK) {
    Serial.println("usbdev: flash header write failed");
    return;
  }
  flash_len = len;
  flash_crc = crc;
  Serial.printf("usbdev: image %lu bytes saved to flash\n", (unsigned long)len);
}

// Reads the image bytes that follow a "load" line, and checks them against the CRC.
static void do_load(uint32_t len, uint32_t want_crc) {
  char out[64];
  if (!image) {
    reply("err no PSRAM buffer");
    return;
  }
  if (len == 0 || len > IMAGE_MAX) {
    snprintf(out, sizeof(out), "err length %lu out of range 1..%lu", (unsigned long)len,
             (unsigned long)IMAGE_MAX);
    reply(out);
    return;
  }
  image_len = 0;                     // reads as zeros while the new image arrives
  Serial1.setTimeout(CTRL_BYTE_TIMEOUT_MS);
  size_t got = Serial1.readBytes(image, len);
  if (got != len) {
    snprintf(out, sizeof(out), "err timeout after %lu of %lu bytes", (unsigned long)got,
             (unsigned long)len);
    reply(out);
    return;
  }
  uint32_t crc = crc32_update(0, image, len);
  if (crc != want_crc) {
    snprintf(out, sizeof(out), "err crc %08lx, expected %08lx", (unsigned long)crc,
             (unsigned long)want_crc);
    reply(out);
    return;
  }
  image_len = len;
  image_crc = crc;
  save_pending = true;
  snprintf(out, sizeof(out), "ok %lu", (unsigned long)len);
  reply(out);
}

static void handle(char *cmd) {
  char out[64];
  if (strcmp(cmd, "ping") == 0) {
    reply("ok pong");
    return;
  }
  if (strcmp(cmd, "info") == 0) {
    if (image_len == 0) {
      reply("ok image none");
    } else {
      snprintf(out, sizeof(out), "ok image %lu crc %08lx", (unsigned long)image_len,
               (unsigned long)image_crc);
      reply(out);
    }
    return;
  }
  if (strncmp(cmd, "load ", 5) == 0) {
    unsigned long len = 0, crc = 0;
    if (sscanf(cmd + 5, "%lu %lx", &len, &crc) != 2) {
      reply("err usage: load <len> <crc32 hex>");
      return;
    }
    do_load((uint32_t)len, (uint32_t)crc);
    return;
  }
  if (strncmp(cmd, "text ", 5) == 0) {
    Keyboard.print(cmd + 5);
    reply("ok");
    return;
  }
  if (strncmp(cmd, "move ", 5) == 0) {
    int dx = 0, dy = 0;
    if (sscanf(cmd + 5, "%d %d", &dx, &dy) != 2) {
      reply("err usage: move <dx> <dy>");
      return;
    }
    mouse_move(dx, dy);
    reply("ok");
    return;
  }
  if (strncmp(cmd, "click ", 6) == 0) {
    uint8_t b = 0;
    switch (cmd[6]) {
      case 'l': b = MOUSE_LEFT; break;
      case 'r': b = MOUSE_RIGHT; break;
      case 'm': b = MOUSE_MIDDLE; break;
      default: reply("err usage: click l|r|m"); return;
    }
    Mouse.click(b);
    reply("ok");
    return;
  }
  reply("err unknown command");
}

static void poll_control() {
  while (Serial1.available() > 0) {
    char c = (char)Serial1.read();
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      line[line_len] = '\0';
      if (line_len > 0) {
        handle(line);
      }
      line_len = 0;
    } else if (line_len < sizeof(line) - 1) {
      line[line_len++] = c;
    } else {
      line_len = 0;              // too long: drop it
      reply("err line too long");
    }
  }
}

// ---- SPI link from the bridge ---------------------------------------------------

// SPI2 (FSPI) pins on the S3: the default FSPI pins, and clear of the USB, console,
// control UART and PSRAM pins. First choice; confirm against the board.
static const int SPI_CS = 10;
static const int SPI_SCLK = 12;
static const int SPI_MOSI = 11;
static const int SPI_MISO = 13;
static const int SPI_READY = 9;        // output: high while a frame can be accepted

static const uint16_t FRAME_LEN = 256;
static const uint8_t FRAME_PAYLOAD_MAX = 251;   // FRAME_LEN - 4 header bytes - 1 sum byte
static const uint8_t REQ_MAGIC = 0xB1;
static const uint8_t REP_MAGIC = 0xB2;

enum : uint8_t {
  CMD_NOP = 0x00,
  CMD_PING = 0x01,
  CMD_KBD_TEXT = 0x10,
  CMD_KBD_RAW = 0x11,
  CMD_MOUSE_MOVE = 0x20,
  CMD_MOUSE_BUTTON = 0x21,
  CMD_MOUSE_WHEEL = 0x22,
  CMD_IMG_BEGIN = 0x30,
  CMD_IMG_DATA = 0x31,
  CMD_IMG_END = 0x32,
  CMD_IMG_INFO = 0x33,
  CMD_REBOOT_DOWNLOAD = 0x40,
  CMD_USB_LINK = 0x50,
};
enum : uint8_t {
  ST_OK = 0,
  ST_BAD = 1,
  ST_UNKNOWN = 2,
  ST_RANGE = 3,
  ST_CRC = 4,
  ST_NO_UPLOAD = 5,
  ST_USB = 6,
};

// Soft disconnect of the OTG port. The DWC2 core's DCTL register has SFTDISCON (bit 1): set, the
// core tells the host the device is gone (D+ pull-up off); clear, the host enumerates it again.
// Base address is the S3 USB OTG core (0x6008_0000, as on the S2); the GSNPSID register at +0x40
// holds the Synopsys ID "OT" (0x4F54....), which is checked before DCTL is touched.
static const uint32_t USB_OTG_BASE = 0x60080000;
static const uint32_t USB_OTG_GSNPSID = USB_OTG_BASE + 0x40;
static const uint32_t USB_OTG_DCTL = USB_OTG_BASE + 0x804;
static const uint32_t USB_DCTL_SFTDISCON = 1u << 1;

static bool usb_link_set(bool attached) {
  volatile uint32_t *id = (volatile uint32_t *)USB_OTG_GSNPSID;
  if ((*id & 0xFFFF0000u) != 0x4F540000u) {
    return false;
  }
  volatile uint32_t *dctl = (volatile uint32_t *)USB_OTG_DCTL;
  if (attached) {
    *dctl &= ~USB_DCTL_SFTDISCON;
  } else {
    *dctl |= USB_DCTL_SFTDISCON;
  }
  return true;
}

static DMA_ATTR uint8_t spi_rx[FRAME_LEN];
static DMA_ATTR uint8_t spi_tx[2][FRAME_LEN];   // double buffer: one queued, one being built
static int spi_tx_cur = 0;

static uint8_t frame_sum(const uint8_t *f) {
  uint8_t s = 0;
  for (int i = 0; i < FRAME_LEN - 1; i++) {
    s += f[i];
  }
  return s;
}

static void build_reply(uint8_t *out, uint8_t seq, uint8_t cmd, uint8_t status,
                        const uint8_t *data, uint8_t n) {
  memset(out, 0, FRAME_LEN);
  out[0] = REP_MAGIC;
  out[1] = seq;
  out[2] = cmd;
  out[3] = (uint8_t)(1 + n);
  out[4] = status;
  if (n) {
    memcpy(out + 5, data, n);
  }
  out[FRAME_LEN - 1] = frame_sum(out);
}

static uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = v & 0xFF;
  p[1] = (v >> 8) & 0xFF;
  p[2] = (v >> 16) & 0xFF;
  p[3] = (v >> 24) & 0xFF;
}

// Runs one request and writes the reply frame to 'out'.
static void spi_execute(const uint8_t *req, uint8_t *out) {
  if (req[0] != REQ_MAGIC || frame_sum(req) != req[FRAME_LEN - 1] || req[3] > FRAME_PAYLOAD_MAX) {
    build_reply(out, 0, 0, ST_BAD, NULL, 0);
    return;
  }
  uint8_t seq = req[1], cmd = req[2], len = req[3];
  const uint8_t *p = req + 4;
  switch (cmd) {
    case CMD_NOP:
      build_reply(out, seq, cmd, ST_OK, NULL, 0);
      return;
    case CMD_PING:
      build_reply(out, seq, cmd, ST_OK, (const uint8_t *)"pong", 4);
      return;
    case CMD_KBD_TEXT:
      for (uint8_t i = 0; i < len; i++) {
        Keyboard.write(p[i]);
      }
      break;
    case CMD_KBD_RAW:
      if (len < 2) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      if (p[0] == 0 || p[0] == 2) {
        Keyboard.pressRaw(p[1]);
      }
      if (p[0] == 1 || p[0] == 2) {
        Keyboard.releaseRaw(p[1]);
      }
      break;
    case CMD_MOUSE_MOVE: {
      if (len < 4) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      int dx = (int16_t)(p[0] | (p[1] << 8));
      int dy = (int16_t)(p[2] | (p[3] << 8));
      mouse_move(dx, dy);
      break;
    }
    case CMD_MOUSE_BUTTON: {
      if (len < 2) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      uint8_t mask = p[1];
      if (p[0] == 0) {
        if (mask & 1) Mouse.press(MOUSE_LEFT);
        if (mask & 2) Mouse.press(MOUSE_RIGHT);
        if (mask & 4) Mouse.press(MOUSE_MIDDLE);
      } else if (p[0] == 1) {
        if (mask & 1) Mouse.release(MOUSE_LEFT);
        if (mask & 2) Mouse.release(MOUSE_RIGHT);
        if (mask & 4) Mouse.release(MOUSE_MIDDLE);
      } else {
        if (mask & 1) Mouse.click(MOUSE_LEFT);
        if (mask & 2) Mouse.click(MOUSE_RIGHT);
        if (mask & 4) Mouse.click(MOUSE_MIDDLE);
      }
      break;
    }
    case CMD_MOUSE_WHEEL:
      if (len < 1) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      Mouse.move(0, 0, (int8_t)p[0]);
      break;
    case CMD_IMG_BEGIN: {
      if (len < 8) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      uint32_t n = get_u32(p), crc = get_u32(p + 4);
      if (!image || n == 0 || n > IMAGE_MAX) {
        build_reply(out, seq, cmd, ST_RANGE, NULL, 0);
        return;
      }
      image_len = 0;                 // the disk reads as zeros until IMG_END
      upload_len = n;
      upload_crc = crc;
      uploading = true;
      break;
    }
    case CMD_IMG_DATA: {
      if (!uploading) {
        build_reply(out, seq, cmd, ST_NO_UPLOAD, NULL, 0);
        return;
      }
      if (len < 5) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      uint32_t off = get_u32(p);
      uint32_t n = (uint32_t)len - 4;
      if (off > upload_len || n > upload_len - off) {
        build_reply(out, seq, cmd, ST_RANGE, NULL, 0);
        return;
      }
      memcpy(image + off, p + 4, n);
      break;
    }
    case CMD_IMG_END: {
      if (!uploading) {
        build_reply(out, seq, cmd, ST_NO_UPLOAD, NULL, 0);
        return;
      }
      uploading = false;
      uint32_t crc = crc32_update(0, image, upload_len);
      if (crc != upload_crc) {
        build_reply(out, seq, cmd, ST_CRC, NULL, 0);
        return;
      }
      image_len = upload_len;
      image_crc = crc;
      save_pending = true;
      break;
    }
    case CMD_IMG_INFO: {
      uint8_t d[8];
      put_u32(d, image_len);
      put_u32(d + 4, image_len ? image_crc : 0);
      build_reply(out, seq, cmd, ST_OK, d, 8);
      return;
    }
    case CMD_REBOOT_DOWNLOAD:
      download_reboot_pending = true;     // the restart happens in loop(), after this reply is sent
      break;
    case CMD_USB_LINK:
      if (len < 1 || p[0] > 1) {
        build_reply(out, seq, cmd, ST_BAD, NULL, 0);
        return;
      }
      if (!usb_link_set(p[0] == 1)) {
        build_reply(out, seq, cmd, ST_USB, NULL, 0);
        return;
      }
      break;
    default:
      build_reply(out, seq, cmd, ST_UNKNOWN, NULL, 0);
      return;
  }
  build_reply(out, seq, cmd, ST_OK, NULL, 0);
}

// Keeps one SPI transaction queued at all times. READY is high while one is queued.
static void spi_task(void *arg) {
  (void)arg;
  spi_slave_transaction_t t;
  memset(&t, 0, sizeof(t));
  build_reply(spi_tx[0], 0, CMD_NOP, ST_OK, NULL, 0);   // idle reply until the first request
  spi_tx_cur = 0;
  t.length = FRAME_LEN * 8;
  t.tx_buffer = spi_tx[spi_tx_cur];
  t.rx_buffer = spi_rx;
  spi_slave_queue_trans(SPI2_HOST, &t, portMAX_DELAY);
  gpio_set_level((gpio_num_t)SPI_READY, 1);   // only after the transaction is queued
  for (;;) {
    spi_slave_transaction_t *done = NULL;
    spi_slave_get_trans_result(SPI2_HOST, &done, portMAX_DELAY);
    gpio_set_level((gpio_num_t)SPI_READY, 0);
    // The reply to this request is sent in the next transaction.
    uint8_t next = 1 - spi_tx_cur;
    spi_execute(spi_rx, spi_tx[next]);
    spi_tx_cur = next;
    t.tx_buffer = spi_tx[spi_tx_cur];
    t.rx_buffer = spi_rx;
    spi_slave_queue_trans(SPI2_HOST, &t, portMAX_DELAY);
    gpio_set_level((gpio_num_t)SPI_READY, 1);   // only after the transaction is queued
  }
}

static void spi_start() {
  spi_bus_config_t bus = {};
  bus.mosi_io_num = SPI_MOSI;
  bus.miso_io_num = SPI_MISO;
  bus.sclk_io_num = SPI_SCLK;
  bus.quadwp_io_num = -1;
  bus.quadhd_io_num = -1;
  bus.max_transfer_sz = FRAME_LEN;

  spi_slave_interface_config_t slv = {};
  slv.spics_io_num = SPI_CS;
  slv.flags = 0;
  slv.queue_size = 2;
  slv.mode = 0;

  gpio_config_t ready = {};
  ready.pin_bit_mask = 1ULL << SPI_READY;
  ready.mode = GPIO_MODE_OUTPUT;
  gpio_config(&ready);
  gpio_set_level((gpio_num_t)SPI_READY, 0);

  if (spi_slave_initialize(SPI2_HOST, &bus, &slv, SPI_DMA_CH_AUTO) != ESP_OK) {
    Serial.println("usbdev: SPI slave init failed, bridge link disabled");
    return;
  }
  xTaskCreatePinnedToCore(spi_task, "spi_slave", 4096, NULL, 5, NULL, 1);
}

void setup() {
  Serial.begin(115200);          // console on UART0 (GPIO43/44)
  Serial1.begin(CTRL_BAUD, SERIAL_8N1, CTRL_RX, CTRL_TX);

  image = (uint8_t *)ps_malloc(IMAGE_MAX);
  if (!image) {
    Serial.println("usbdev: PSRAM allocation failed, mass storage disabled");
  }

  MSC.vendorID("usbdev");
  MSC.productID("test disk");
  MSC.productRevision("0.2");
  MSC.isWritable(false);
  MSC.onRead(msc_read);
  MSC.onWrite(msc_write);
  // Capacity is the full disk. Reads past the loaded image return zeros.
  if (image) {
    flash_load();                      // before the LUN is up, so the first host read sees the image
    MSC.begin(MSC_BLOCKS, MSC_BLOCK);
    MSC.mediaPresent(true);            // begin() does not; without it the host sees no media (size 0)
  }

  // LUN 1: writable scratch disk, formatted here so the first host read sees an empty FAT12 volume.
  rw_disk = (uint8_t *)ps_malloc(RW_BLOCKS * RW_BLOCK);
  if (!rw_disk) {
    Serial.println("usbdev: PSRAM allocation failed, scratch disk disabled");
  }
  MSC2.vendorID("usbdev");
  MSC2.productID("scratch disk");
  MSC2.productRevision("0.1");
  MSC2.isWritable(true);
  MSC2.onRead(rw_read);
  MSC2.onWrite(rw_write);
  if (rw_disk) {
    rw_format(rw_disk);
    MSC2.begin(RW_BLOCKS, RW_BLOCK);
    MSC2.mediaPresent(true);
  }

  Keyboard.begin();
  Mouse.begin();
  USB.begin();                   // starts TinyUSB with the interfaces enabled above

  spi_start();
  Serial.println("usbdev: composite HID kbd + mouse + MSC up; control on UART1, SPI slave, image in PSRAM");
}

void loop() {
  poll_control();
  if (save_pending) {
    save_pending = false;
    flash_save();
  }
  if (download_reboot_pending) {
    // The reply to REBOOT_DOWNLOAD goes out in the bridge's next (NOP) frame. Wait for it.
    delay(300);
    // Ask the ROM for download mode on the next boot, then restart.
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
  }
}
