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
// SPI link from the bridge (ESP32-C3, role BRIDGE). The bridge is the SPI master; this board is
// the slave. Frames are 32 bytes, full duplex, MSB first, SPI mode 0. The reply to frame N is
// sent during frame N+1, so the bridge sends a NOP frame to collect it. READY is high while this
// board can accept the next frame.
//   request:  [0]=0xB1 [1]=seq [2]=cmd [3]=len [4..4+len)=payload [31]=sum of bytes 0..30
//   reply:    [0]=0xB2 [1]=seq [2]=cmd [3]=len [4]=status [5..4+len)=data [31]=sum
//   status: 0 ok, 1 bad frame, 2 unknown command
//   cmd 0x00 NOP (no action, idle reply)
//   cmd 0x01 PING                    -> data "pong"
//   cmd 0x10 KBD_TEXT  payload: ASCII to type (up to 27 bytes)
//   cmd 0x11 KBD_RAW   payload: action (0 down, 1 up, 2 tap), HID usage
//   cmd 0x20 MOUSE_MOVE  payload: dx int16 LE, dy int16 LE (split into steps of 127)
//   cmd 0x21 MOUSE_BUTTON payload: action (0 down, 1 up, 2 click), mask (1 left, 2 right, 4 middle)
//   cmd 0x22 MOUSE_WHEEL payload: wheel int8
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

// ---- SPI link from the bridge ---------------------------------------------------

// SPI2 (FSPI) pins on the S3: the default FSPI pins, and clear of the USB, console,
// control UART and PSRAM pins. First choice; confirm against the board.
static const int SPI_CS = 10;
static const int SPI_SCLK = 12;
static const int SPI_MOSI = 11;
static const int SPI_MISO = 13;
static const int SPI_READY = 9;        // output: high while a frame can be accepted

static const uint8_t FRAME_LEN = 32;
static const uint8_t FRAME_PAYLOAD_MAX = 27;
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
};
enum : uint8_t { ST_OK = 0, ST_BAD = 1, ST_UNKNOWN = 2 };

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
  // Capacity is fixed at the buffer size. Reads past the loaded image return zeros.
  if (image) {
    MSC.begin(IMAGE_MAX / MSC_BLOCK, MSC_BLOCK);
  }

  Keyboard.begin();
  Mouse.begin();
  USB.begin();                   // starts TinyUSB with the interfaces enabled above

  spi_start();
  Serial.println("usbdev: composite HID kbd + mouse + MSC up; control on UART1, SPI slave, image in PSRAM");
}

void loop() {
  poll_control();
}
