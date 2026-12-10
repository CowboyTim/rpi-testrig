// usbdev: ESP32-S3 composite USB test device (Arduino, TinyUSB on the USB-C/OTG port).
//
// One USB device with three interfaces, seen by the host (the Pi):
//   - HID keyboard
//   - HID mouse
//   - mass storage: one read-only LUN, served from a test image held in PSRAM
//
// The test image is uploaded over the control UART (UART1, below) into PSRAM. PSRAM is lost
// on an S3 reset, so the tester uploads again after any S3 reset. Flash is not used for the image.
//
// Control line (text, one command per line; replies end with a newline):
//   ping                      -> ok pong
//   info                      -> ok image <len> crc <crc32 hex>   or   ok image none
//   load <len> <crc32 hex>    -> then exactly <len> raw bytes. Reply: ok <len>, or err <reason>
//   text <string>             types the string on the keyboard
//   move <dx> <dy>            relative mouse move (steps of at most 127)
//   click l|r|m               mouse button click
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

static uint8_t *image = NULL;       // PSRAM buffer, allocated in setup()
static uint32_t image_len = 0;      // 0 = no image loaded: the LUN reads as all zeros
static uint32_t image_crc = 0;

USBHIDKeyboard Keyboard;
USBHIDMouse Mouse;
USBMSC MSC;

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
  // Capacity is fixed at the buffer size. Reads past the loaded image return zeros.
  if (image) {
    MSC.begin(IMAGE_MAX / MSC_BLOCK, MSC_BLOCK);
  }

  Keyboard.begin();
  Mouse.begin();
  USB.begin();                   // starts TinyUSB with the interfaces enabled above

  Serial.println("usbdev: composite HID kbd + mouse + MSC up; control on UART1, image in PSRAM");
}

void loop() {
  poll_control();
}
