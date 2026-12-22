// bridge: ESP32-C3 PC-to-device bridge (Arduino).
//
// The PC talks to this board over its USB-C port: CDC serial (the USB-Serial/JTAG peripheral,
// /dev/ttyACM*). This board is the SPI master to the device S3 (usbdev), and it switches the
// power of the Raspberry Pi through a MOSFET.
//
// Command set (text, one command per line; replies end with a newline):
//   ping                       -> ok pong bridge            (this board only)
//   ping device                -> ok pong device            (round trip over SPI)
//   info                       -> ok bridge spi <hz> ready <0|1>
//   text <string>              types the string on the Pi's keyboard
//   key down|up <usage>        HID keyboard usage held or released now, e.g. "key down 0x04" (a)
//   key tap <usage>            down and up at once, e.g. "key tap 0x28" (Enter)
//   key tap <usage> <hold> [j] down, wait <hold> ms +/- <j> ms, up. Hold 0 is as fast as SPI goes
//   wait <ms> [j]              pause the bridge <ms> +/- <j> ms (0 allowed), for timing between commands
//   usb unplug [ms]            the device is detached from the Pi's USB for <ms> (default 2000, max
//                              60000), then attached again. Reply after the re-attach
//   usb plug                   attach the device now (recovery, after a failed unplug)
//   move <dx> <dy>             relative mouse move
//   click l|r|m                mouse click
//   button down|up|click l|r|m mouse button, separately from click
//   wheel <n>                  mouse wheel, -127..127
//   power on|off               Pi power through the MOSFET on POWER_GATE
//   power                      -> ok power on|off
//   load <len> <crc32 hex>     then exactly <len> raw bytes: the Pi is powered off, the image is
//                              uploaded to the device over SPI, then the Pi is powered on
//   image                      -> ok image <len> crc <hex>, or ok image none
//   reset device               resets the device S3 (EN line); its image is lost
//   boot device                resets the device into download mode (GPIO0 low), for flashing
//   download device            over SPI: the device restarts into the ROM download mode (needs the
//                              device firmware that has cmd 0x40; no buttons, no reset lines)
//   uart                       relays the PC's bytes to the device's UART0 (ROM bootloader, for
//                              flashing over UART) and back, at 115200, until both directions have
//                              been silent for RELAY_IDLE_MS. No reply line: the PC runs esptool.
//   help                       lists the commands above, one "help ..." line each, then "ok help"
//   frame <hex>                diagnostic: raw SPI bytes to the device, two lines of hex back
//
// Replies: "ok ..." or "err <reason>". The exceptions are "help" (many lines, ends with "ok help")
// and "uart" (no reply). A client reads until a line that starts with "ok" or "err".
//
// SPI link (frames, layout in usbdev/usbdev.ino): 256 bytes, full duplex. The reply to a frame
// comes in the next frame, so every command is one frame plus one NOP frame to collect the reply.
// Before each frame the bridge waits for READY from the device.
//
// Pins are a first choice; confirm them against the board.

#include <SPI.h>
#include <esp_random.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// SPI master to the device
static const int SPI_SCK = 3;
static const int SPI_MOSI = 6;
static const int SPI_MISO = 5;
static const int SPI_CS = 0;
static const int DEVICE_READY = 7;     // input: high when the device accepts a frame
static const uint32_t SPI_HZ = 4000000;
static const uint32_t READY_TIMEOUT_MS = 500;   // the device checks the CRC on IMG_END (tens of ms)
static const int FRAME_TRIES = 3;

// Power for the Pi: N-channel MOSFET on this GPIO, high = Pi on (see the schematic)
static const int POWER_GATE = 4;

// Reset and boot-mode lines to the device S3: EN (reset) and GPIO0 (strapping). Open-drain: a
// high level releases the line, so the S3 board's own pull-ups hold it high, and the bridge only
// pulls it low while it resets the device.
static const int S3_EN = 1;
static const int S3_BOOT = 10;

// UART to the device S3's UART0 (GPIO43 TX, GPIO44 RX on the S3): the ROM bootloader's flashing
// path. UART1 of this board, on pins that are free when the USB port is the console.
static const int S3_UART_RX = 20;     // wired to the S3's GPIO43 (its TX)
static const int S3_UART_TX = 21;     // wired to the S3's GPIO44 (its RX)
static const uint32_t S3_UART_BAUD = 115200;
static const uint32_t RELAY_IDLE_MS = 5000;   // the relay ends after this much silence from the PC
HardwareSerial S3Uart(1);
static const uint32_t POWER_SETTLE_MS = 1000;     // Pi off time before an image load
static const uint32_t IMG_BYTE_TIMEOUT_MS = 2000; // per chunk, waiting for bytes from the PC
static const uint32_t IMG_MAX = 1024 * 1024;      // must match the device
static const uint8_t IMG_CHUNK = 240;             // image bytes per IMG_DATA frame

static const uint16_t FRAME_LEN = 256;
static const uint8_t FRAME_PAYLOAD_MAX = 251;     // FRAME_LEN - 4 header bytes - 1 sum byte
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

static uint8_t seq = 0;
static bool pi_on = false;
static char line[300];
static size_t line_len = 0;

static void reply(const char *s) {
  Serial.print(s);
  Serial.print('\n');
}

static uint8_t frame_sum(const uint8_t *f) {
  uint8_t s = 0;
  for (int i = 0; i < FRAME_LEN - 1; i++) {
    s += f[i];
  }
  return s;
}

static bool device_ready() {
  uint32_t t0 = millis();
  while (digitalRead(DEVICE_READY) == LOW) {
    if (millis() - t0 > READY_TIMEOUT_MS) {
      return false;
    }
  }
  // READY goes high a few microseconds before the device queues its next transaction.
  // Give it that long before the frame starts.
  delayMicroseconds(100);
  return true;
}

// One full-duplex SPI transaction of a whole frame. Returns false if the device was not ready.
static bool spi_frame(const uint8_t *tx, uint8_t *rx) {
  if (!device_ready()) {
    return false;
  }
  SPI.beginTransaction(SPISettings(SPI_HZ, MSBFIRST, SPI_MODE0));
  digitalWrite(SPI_CS, LOW);
  SPI.transferBytes(tx, rx, FRAME_LEN);
  digitalWrite(SPI_CS, HIGH);
  SPI.endTransaction();
  // The device lowers READY once its task has taken the frame. Wait for that (it may be
  // too quick to see), so the next frame never starts before the device has queued its reply.
  uint32_t t0 = micros();
  while (digitalRead(DEVICE_READY) == HIGH && micros() - t0 < 2000) {
  }
  return true;
}

// Sends one command and returns the device's reply in rep. The reply is collected in the next
// frame, so this sends the command, then a NOP frame. The device's status is in rep[4].
static bool spi_command(uint8_t cmd, const uint8_t *payload, uint8_t len, uint8_t *rep) {
  if (len > FRAME_PAYLOAD_MAX) {
    return false;
  }
  uint8_t req[FRAME_LEN], junk[FRAME_LEN], nop[FRAME_LEN];
  uint8_t my_seq = ++seq;
  memset(req, 0, FRAME_LEN);
  req[0] = REQ_MAGIC;
  req[1] = my_seq;
  req[2] = cmd;
  req[3] = len;
  if (len) {
    memcpy(req + 4, payload, len);
  }
  req[FRAME_LEN - 1] = frame_sum(req);
  if (!spi_frame(req, junk)) {
    return false;
  }
  for (int tries = 0; tries < FRAME_TRIES; tries++) {
    memset(nop, 0, FRAME_LEN);
    nop[0] = REQ_MAGIC;
    nop[1] = ++seq;
    nop[2] = CMD_NOP;
    nop[FRAME_LEN - 1] = frame_sum(nop);
    if (!spi_frame(nop, rep)) {
      continue;
    }
    if (rep[0] == REP_MAGIC && rep[1] == my_seq && rep[2] == cmd && frame_sum(rep) == rep[FRAME_LEN - 1]) {
      return true;
    }
  }
  return false;
}

// Sends a command with a payload and reports the device's status.
static void send_and_report(uint8_t cmd, const uint8_t *payload, uint8_t len, const char *ok_text) {
  uint8_t rep[FRAME_LEN];
  if (!spi_command(cmd, payload, len, rep)) {
    reply("err no reply from device (SPI)");
    return;
  }
  if (rep[4] != 0) {
    char out[48];
    snprintf(out, sizeof(out), "err device status %u", rep[4]);
    reply(out);
    return;
  }
  reply(ok_text);
}

static void cmd_text(const char *s) {
  size_t n = strlen(s);
  if (n == 0) {
    reply("err usage: text <string>");
    return;
  }
  for (size_t off = 0; off < n; off += FRAME_PAYLOAD_MAX) {
    size_t chunk = n - off < FRAME_PAYLOAD_MAX ? n - off : FRAME_PAYLOAD_MAX;
    uint8_t rep[FRAME_LEN];
    if (!spi_command(CMD_KBD_TEXT, (const uint8_t *)s + off, (uint8_t)chunk, rep) || rep[4] != 0) {
      reply("err text failed (SPI)");
      return;
    }
  }
  reply("ok");
}

// Timing helpers. Durations are in ms, 0..TIME_MAX_MS. Jitter is a uniform random offset in
// [-jitter, +jitter], taken from the C3's hardware RNG, and the result is never negative.
static const long TIME_MAX_MS = 60000;

static bool only_spaces(const char *p) {
  while (*p == ' ') p++;
  return *p == '\0';
}

static bool parse_ms(const char **p, long *out) {
  while (**p == ' ') (*p)++;
  char *end = NULL;
  long v = strtol(*p, &end, 0);
  if (end == *p || v < 0 || v > TIME_MAX_MS) {
    return false;
  }
  *p = end;
  *out = v;
  return true;
}

static uint32_t jittered_ms(long base, long jitter) {
  long v = base;
  if (jitter > 0) {
    v += (long)(esp_random() % (uint32_t)(2 * jitter + 1)) - jitter;
  }
  return v < 0 ? 0 : (uint32_t)v;
}

// One HID keyboard report change on the S3 (a = 0 down, 1 up). Reports the SPI result only.
static bool kbd_raw(uint8_t a, uint8_t usage) {
  uint8_t payload[2] = {a, usage};
  uint8_t rep[FRAME_LEN];
  return spi_command(CMD_KBD_RAW, payload, 2, rep) && rep[4] == 0;
}

// key down|up <usage>            the usage is held or released now
// key tap <usage>                down and up at once (no timing)
// key tap <usage> <hold> [jit]   down, wait hold +/- jit ms, up. hold 0 is down-up as fast as SPI goes.
static void cmd_key(const char *rest) {
  const char *usage_err = "err usage: key down|up <usage> | key tap <usage> [hold_ms [jitter_ms]]";
  char action[8] = {0};
  const char *p = rest;
  size_t i = 0;
  while (*p && *p != ' ' && i < sizeof(action) - 1) {
    action[i++] = *p++;
  }
  while (*p == ' ') p++;
  char *end = NULL;
  unsigned long u = strtoul(p, &end, 0);
  if (end == p || u > 255) {
    reply(usage_err);
    return;
  }
  uint8_t usage = (uint8_t)u;
  p = end;
  if (strcmp(action, "down") == 0 || strcmp(action, "up") == 0) {
    if (!only_spaces(p)) {
      reply(usage_err);
      return;
    }
    uint8_t payload[2] = {(uint8_t)(action[0] == 'd' ? 0 : 1), usage};
    send_and_report(CMD_KBD_RAW, payload, 2, "ok");
    return;
  }
  if (strcmp(action, "tap") != 0) {
    reply(usage_err);
    return;
  }
  if (only_spaces(p)) {
    uint8_t payload[2] = {2, usage};
    send_and_report(CMD_KBD_RAW, payload, 2, "ok");
    return;
  }
  long hold = 0, jitter = 0;
  if (!parse_ms(&p, &hold) || (!only_spaces(p) && (!parse_ms(&p, &jitter) || !only_spaces(p)))) {
    reply(usage_err);
    return;
  }
  if (!kbd_raw(0, usage)) {
    reply("err key down failed (SPI)");
    return;
  }
  delay(jittered_ms(hold, jitter));
  if (!kbd_raw(1, usage)) {
    reply("err key up failed (SPI): the key may still be down");
    return;
  }
  reply("ok");
}

// wait <ms> [jitter_ms]: a pause on the bridge, for timing between commands.
static void cmd_wait(const char *rest) {
  long ms = 0, jitter = 0;
  if (!parse_ms(&rest, &ms) || (!only_spaces(rest) && (!parse_ms(&rest, &jitter) || !only_spaces(rest)))) {
    reply("err usage: wait <ms> [jitter_ms]");
    return;
  }
  delay(jittered_ms(ms, jitter));
  reply("ok");
}

// Sets the device's USB link: 0 detached (host sees it unplugged), 1 attached.
static bool usb_link(uint8_t action) {
  uint8_t payload[1] = {action};
  uint8_t rep[FRAME_LEN];
  return spi_command(CMD_USB_LINK, payload, 1, rep) && rep[4] == 0;
}

// usb unplug [ms]: detach, wait ms (default 2000), attach. usb plug: attach now.
static void cmd_usb(const char *rest) {
  const char *usage_err = "err usage: usb unplug [ms] | usb plug";
  if (strncmp(rest, "plug", 4) == 0 && only_spaces(rest + 4)) {
    reply(usb_link(1) ? "ok" : "err usb plug failed (SPI)");
    return;
  }
  if (strncmp(rest, "unplug", 6) != 0) {
    reply(usage_err);
    return;
  }
  const char *p = rest + 6;
  long ms = 2000;
  if (!only_spaces(p) && (!parse_ms(&p, &ms) || !only_spaces(p))) {
    reply(usage_err);
    return;
  }
  if (!usb_link(0)) {
    reply("err usb unplug failed (SPI): the device may still be attached");
    return;
  }
  delay(ms);
  if (!usb_link(1)) {
    reply("err usb replug failed (SPI): the device is detached, send usb plug");
    return;
  }
  reply("ok");
}

static bool parse_button(char c, uint8_t *mask) {
  switch (c) {
    case 'l': *mask = 1; return true;
    case 'r': *mask = 2; return true;
    case 'm': *mask = 4; return true;
    default: return false;
  }
}

static void cmd_move(const char *rest) {
  long dx = 0, dy = 0;
  if (sscanf(rest, "%ld %ld", &dx, &dy) != 2 || dx < -32768 || dx > 32767 || dy < -32768 || dy > 32767) {
    reply("err usage: move <dx> <dy>");
    return;
  }
  uint8_t payload[4] = {(uint8_t)(dx & 0xFF), (uint8_t)((dx >> 8) & 0xFF),
                        (uint8_t)(dy & 0xFF), (uint8_t)((dy >> 8) & 0xFF)};
  send_and_report(CMD_MOUSE_MOVE, payload, 4, "ok");
}

static void cmd_button(uint8_t action, const char *rest) {
  uint8_t mask = 0;
  if (!parse_button(rest[0], &mask)) {
    reply("err usage: button down|up|click l|r|m");
    return;
  }
  uint8_t payload[2] = {action, mask};
  send_and_report(CMD_MOUSE_BUTTON, payload, 2, "ok");
}

static void set_pi(bool on) {
  digitalWrite(POWER_GATE, on ? HIGH : LOW);
  pi_on = on;
}

static void cmd_power(const char *rest) {
  if (strcmp(rest, "on") == 0) {
    set_pi(true);
  } else if (strcmp(rest, "off") == 0) {
    set_pi(false);
  } else if (strcmp(rest, "") == 0) {
    // status only
  } else {
    reply("err usage: power on|off");
    return;
  }
  reply(pi_on ? "ok power on" : "ok power off");
}

// Diagnostic: sends the given bytes as one frame (padded with zeros to 32), then a NOP frame,
// and prints the 32 bytes that came back for each. Shows whether the device answers, and what.
static void cmd_frame(const char *hex) {
  uint8_t tx[FRAME_LEN] = {0};
  size_t n = 0;
  size_t hl = strlen(hex);
  if (hl == 0 || hl % 2 != 0 || hl / 2 > FRAME_LEN) {
    reply("err usage: frame <hex, up to 256 bytes>");
    return;
  }
  for (size_t i = 0; i < hl; i += 2) {
    int hi = -1, lo = -1;
    char a = hex[i], b = hex[i + 1];
    hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
    lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
    if (hi < 0 || lo < 0) {
      reply("err frame: not hex");
      return;
    }
    tx[n++] = (uint8_t)(hi << 4 | lo);
  }
  char out[160];
  uint8_t rx[FRAME_LEN];
  for (int k = 0; k < 2; k++) {
    uint8_t *f = (k == 0) ? tx : nullptr;
    uint8_t nop[FRAME_LEN] = {0};
    if (k == 1) {
      nop[0] = REQ_MAGIC;
      nop[1] = ++seq;
      nop[2] = CMD_NOP;
      nop[FRAME_LEN - 1] = frame_sum(nop);
      f = nop;
    }
    if (!spi_frame(f, rx)) {
      snprintf(out, sizeof(out), "%s: READY timeout", k == 0 ? "sent" : "nop");
      reply(out);
      return;
    }
    char line_out[3 * FRAME_LEN + 24];
    size_t p = 0;
    p += snprintf(line_out + p, sizeof(line_out) - p, "%s rx:", k == 0 ? "sent" : "nop");
    for (int i = 0; i < FRAME_LEN; i++) {
      p += snprintf(line_out + p, sizeof(line_out) - p, " %02x", rx[i]);
    }
    reply(line_out);
  }
}

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = v & 0xFF;
  p[1] = (v >> 8) & 0xFF;
  p[2] = (v >> 16) & 0xFF;
  p[3] = (v >> 24) & 0xFF;
}

static uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// Power-cycles the Pi around an image upload: off, upload over SPI, on. The image bytes come
// from the PC on the same CDC port, right after the load line, and are streamed chunk by chunk.
// If anything fails the Pi stays off.
static void cmd_load(const char *rest) {
  unsigned long len = 0, crc = 0;
  if (sscanf(rest, "%lu %lx", &len, &crc) != 2 || len == 0 || len > IMG_MAX) {
    reply("err usage: load <len> <crc32 hex>, then <len> raw bytes");
    return;
  }
  set_pi(false);
  delay(POWER_SETTLE_MS);

  uint8_t rep[FRAME_LEN];
  uint8_t begin[8];
  put_u32(begin, (uint32_t)len);
  put_u32(begin + 4, (uint32_t)crc);
  if (!spi_command(CMD_IMG_BEGIN, begin, 8, rep) || rep[4] != 0) {
    reply("err load: device refused the upload (SPI); Pi stays off");
    return;
  }

  Serial.setTimeout(IMG_BYTE_TIMEOUT_MS);
  uint8_t pl[4 + IMG_CHUNK];
  for (uint32_t off = 0; off < len; off += IMG_CHUNK) {
    uint32_t n = (len - off < IMG_CHUNK) ? (len - off) : IMG_CHUNK;
    put_u32(pl, off);
    if (Serial.readBytes((char *)pl + 4, n) != n) {
      reply("err load: timeout reading image bytes; Pi stays off");
      return;
    }
    if (!spi_command(CMD_IMG_DATA, pl, (uint8_t)(4 + n), rep) || rep[4] != 0) {
      char out[80];
      snprintf(out, sizeof(out), "err load: device refused data at offset %lu; Pi stays off",
               (unsigned long)off);
      reply(out);
      return;
    }
  }

  if (!spi_command(CMD_IMG_END, NULL, 0, rep)) {
    reply("err load: no reply to IMG_END (SPI); Pi stays off");
    return;
  }
  if (rep[4] != 0) {
    char out[80];
    snprintf(out, sizeof(out), "err load: device status %u at IMG_END (4 = CRC mismatch); Pi stays off",
             rep[4]);
    reply(out);
    return;
  }
  set_pi(true);
  char out[64];
  snprintf(out, sizeof(out), "ok image %lu, Pi on", len);
  reply(out);
}

static void cmd_image() {
  uint8_t rep[FRAME_LEN];
  if (!spi_command(CMD_IMG_INFO, NULL, 0, rep) || rep[4] != 0) {
    reply("err no reply from device (SPI)");
    return;
  }
  uint32_t n = get_u32(rep + 5), crc = get_u32(rep + 9);
  char out[64];
  if (n == 0) {
    reply("ok image none");
  } else {
    snprintf(out, sizeof(out), "ok image %lu crc %08lx", (unsigned long)n, (unsigned long)crc);
    reply(out);
  }
}

// Resets the device S3 through its EN line. With download, GPIO0 is held low while EN is released,
// so the ROM bootloader starts (download mode) instead of the firmware.
static void s3_reset(bool download) {
  digitalWrite(S3_BOOT, download ? LOW : HIGH);
  digitalWrite(S3_EN, LOW);
  delay(10);
  digitalWrite(S3_EN, HIGH);
  if (download) {
    delay(100);                        // the ROM samples GPIO0 shortly after EN is released
    digitalWrite(S3_BOOT, HIGH);
  }
}

// Passes bytes both ways between the PC (this USB port) and the device's UART0, until both
// directions have been silent for RELAY_IDLE_MS. The PC's esptool talks through this.
static void relay_uart() {
  // The idle timer counts only the PC's silence. The device side can carry noise or boot output
  // that never stops, and counting it kept the relay running forever.
  uint32_t last = millis();
  while (millis() - last < RELAY_IDLE_MS) {
    // Read from the PC only while the UART has room. A blocking UART write here lets the USB receive
    // buffer overflow, and bytes of the PC's stream are lost.
    while (Serial.available() > 0 && S3Uart.availableForWrite() > 0) {
      S3Uart.write((uint8_t)Serial.read());
      last = millis();
    }
    while (S3Uart.available() > 0) {
      uint8_t b = (uint8_t)S3Uart.read();
      // Wait a little for room in the PC's USB buffer, but never forever: a blocking write with the
      // PC not reading wedges the bridge. The byte is dropped only if there is still no room.
      uint32_t t0 = millis();
      while (Serial.availableForWrite() <= 0 && millis() - t0 < 50) {
      }
      if (Serial.availableForWrite() > 0) {
        Serial.write(b);
      }
    }
  }
}

// The text of "help". Keep it in step with the command set in the header comment above.
static const char *const HELP_LINES[] = {
  "help ping                          bridge is alive",
  "help ping device                   round trip to the device over SPI",
  "help info                          SPI clock, device READY, Pi power",
  "help power                         report Pi power (on|off)",
  "help power on|off                  switch Pi power (MOSFET)",
  "help text <string>                 type the string on the Pi's keyboard",
  "help key down|up <usage>           hold or release one HID usage, e.g. key down 0x04",
  "help key tap <usage> [hold [jit]]  press and release; hold and jitter in ms",
  "help wait <ms> [jit]               pause the bridge, ms +/- jit (max 60000 each)",
  "help usb unplug [ms]               detach the device from the Pi's USB (default 2000, max 60000)",
  "help usb plug                      attach the device now (recovery)",
  "help move <dx> <dy>                relative mouse move, -32768..32767",
  "help click l|r|m                   mouse click",
  "help button down|up|click l|r|m    mouse button, separate from click",
  "help wheel <n>                     mouse wheel, -127..127",
  "help image                         what the device holds: ok image <len> crc <hex8>, or none",
  "help load <len> <crc32 hex>        then exactly <len> raw bytes: upload an image, Pi is power-cycled",
  "help download device               device enters ROM download mode, for flashing",
  "help reset device                  no effect on this board (EN not wired)",
  "help boot device                   no effect on this board (GPIO0 not wired)",
  "help uart                          flashing relay for esptool; no reply line",
  "help frame <hex>                   diagnostic: raw SPI bytes",
  "help help                          this list",
};

static void cmd_help() {
  for (size_t i = 0; i < sizeof(HELP_LINES) / sizeof(HELP_LINES[0]); i++) {
    Serial.print(HELP_LINES[i]);
    Serial.print('\n');
  }
  reply("ok help");
}

static void handle(char *cmd) {
  if (strcmp(cmd, "help") == 0) {
    cmd_help();
    return;
  }
  if (strcmp(cmd, "ping") == 0) {
    reply("ok pong bridge");
    return;
  }
  if (strcmp(cmd, "ping device") == 0) {
    send_and_report(CMD_PING, NULL, 0, "ok pong device");
    return;
  }
  if (strcmp(cmd, "info") == 0) {
    char out[80];
    snprintf(out, sizeof(out), "ok bridge spi %lu ready %d power %s", (unsigned long)SPI_HZ,
             digitalRead(DEVICE_READY), pi_on ? "on" : "off");
    reply(out);
    return;
  }
  if (strncmp(cmd, "load ", 5) == 0) {
    cmd_load(cmd + 5);
    return;
  }
  if (strcmp(cmd, "image") == 0) {
    cmd_image();
    return;
  }
  if (strcmp(cmd, "reset device") == 0) {
    s3_reset(false);
    reply("ok reset device");
    return;
  }
  if (strcmp(cmd, "uart") == 0) {
    relay_uart();                      // no reply: the bytes after this line are the PC's esptool
    return;
  }
  if (strcmp(cmd, "download device") == 0) {
    send_and_report(CMD_REBOOT_DOWNLOAD, NULL, 0, "ok download device: restarting into download mode");
    return;
  }
  if (strcmp(cmd, "boot device") == 0) {
    s3_reset(true);
    reply("ok boot device (download mode)");
    return;
  }
  if (strncmp(cmd, "frame ", 6) == 0) {
    cmd_frame(cmd + 6);
    return;
  }
  if (strncmp(cmd, "text ", 5) == 0) {
    cmd_text(cmd + 5);
    return;
  }
  if (strncmp(cmd, "key ", 4) == 0) {
    cmd_key(cmd + 4);
    return;
  }
  if (strncmp(cmd, "wait", 4) == 0 && (cmd[4] == '\0' || cmd[4] == ' ')) {
    cmd_wait(cmd + 4);
    return;
  }
  if (strncmp(cmd, "usb ", 4) == 0) {
    cmd_usb(cmd + 4);
    return;
  }
  if (strncmp(cmd, "move ", 5) == 0) {
    cmd_move(cmd + 5);
    return;
  }
  if (strncmp(cmd, "click ", 6) == 0) {
    uint8_t mask = 0;
    if (!parse_button(cmd[6], &mask)) {
      reply("err usage: click l|r|m");
      return;
    }
    uint8_t payload[2] = {2, mask};
    send_and_report(CMD_MOUSE_BUTTON, payload, 2, "ok");
    return;
  }
  if (strncmp(cmd, "button ", 7) == 0) {
    const char *rest = cmd + 7;
    uint8_t action;
    if (strncmp(rest, "down ", 5) == 0) action = 0;
    else if (strncmp(rest, "up ", 3) == 0) action = 1;
    else if (strncmp(rest, "click ", 6) == 0) action = 2;
    else {
      reply("err usage: button down|up|click l|r|m");
      return;
    }
    rest += (action == 0) ? 5 : (action == 1 ? 3 : 6);
    cmd_button(action, rest);
    return;
  }
  if (strncmp(cmd, "wheel ", 6) == 0) {
    long n = strtol(cmd + 6, NULL, 0);
    if (n < -127 || n > 127) {
      reply("err usage: wheel -127..127");
      return;
    }
    uint8_t payload[1] = {(uint8_t)(int8_t)n};
    send_and_report(CMD_MOUSE_WHEEL, payload, 1, "ok");
    return;
  }
  if (strncmp(cmd, "power", 5) == 0 && (cmd[5] == '\0' || cmd[5] == ' ')) {
    cmd_power(cmd[5] == ' ' ? cmd + 6 : "");
    return;
  }
  reply("err unknown command");
}

static void poll_host() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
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
      line_len = 0;
      reply("err line too long");
    }
  }
}

void setup() {
  Serial.begin(115200);                // CDC over USB-C: the baud rate is not used
  pinMode(SPI_CS, OUTPUT);
  digitalWrite(SPI_CS, HIGH);
  pinMode(DEVICE_READY, INPUT);
  pinMode(POWER_GATE, OUTPUT);
  digitalWrite(POWER_GATE, LOW);       // Pi off until asked
  pinMode(S3_EN, OUTPUT_OPEN_DRAIN);   // released (high) until a reset is asked for
  digitalWrite(S3_EN, HIGH);
  pinMode(S3_BOOT, OUTPUT_OPEN_DRAIN);
  digitalWrite(S3_BOOT, HIGH);
  S3Uart.begin(S3_UART_BAUD, SERIAL_8N1, S3_UART_RX, S3_UART_TX);
  SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, -1);   // CS is driven by hand, around each frame
  Serial.println("bridge: up, Pi off");
}

void loop() {
  poll_host();
}
