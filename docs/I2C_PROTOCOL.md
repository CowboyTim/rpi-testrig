# I2C debug link protocol

Contract between rpi-esp32s3-usb (I2C master, ESP32-S3) and rpi-basic (I2C slave, Pi).
Source of truth: rpi-basic `kernel/dbg.h`, BIOS version 19. The framing and command
layouts below were copied from that header by the Pi-side session. They are not yet
checked on the board, and this repo has no copy of `dbg.h` to diff against.

## Transport

- Pi slave address: 7-bit `0x42`.
- Pins: BSC SDA = GPIO 18, SCL = GPIO 19.
- Bench use only. No authentication.
- Request: at most 16 bytes. Reply: at most 18 bytes.
- The BSC FIFO depth is not in the datasheet and is unverified on the board.

## Request (master to Pi)

| Offset | Field      | Notes                                          |
|--------|------------|------------------------------------------------|
| 0      | magic      | `0xD5`                                         |
| 1      | cmd        | command code, see below                        |
| 2      | seq        | sequence number chosen by master               |
| 3      | len        | number of payload bytes                        |
| 4..    | payload[len] |                                              |
| 4+len  | sum        | sum of all bytes before it, mod 256            |

## Reply (Pi to master)

| Offset | Field      | Notes                                          |
|--------|------------|------------------------------------------------|
| 0      | magic      | `0xD6`                                         |
| 1      | cmd        | echo of request cmd                            |
| 2      | seq        | echo of request seq                            |
| 3      | status     | see below                                      |
| 4      | count      | number of data bytes                           |
| 5..    | data[count] |                                               |
| 5+count| sum        | sum of all bytes before it, mod 256            |

A reply that is not ready yet reads stale or empty bytes. The master must re-read until
the magic, seq and sum all match the request. Do not trust a reply without checking all three.

## Status

| Value | Meaning        |
|-------|----------------|
| 0     | ok             |
| 1     | bad request    |
| 2     | out of range   |
| 3     | log gap        |

## Constants

- Request magic `0xD5`, reply magic `0xD6`. Protocol version `1`.
- All multi-byte values are little endian.
- `DBG_MAX_PAYLOAD` 11 (INPUT bytes, or POKE address plus data)
- `DBG_MAX_PEEK` 8, `DBG_MAX_POKE` 7, `DBG_MAX_LOG` 8 bytes per reply
- `DBG_LOG_SIZE` 1024 (the Pi keeps the last 1 KB of console output)

## Commands

| Code | Name  | Payload | Data | Notes |
|------|-------|---------|------|-------|
| 0x01 | INFO  | none | 6 bytes: protocol (1 byte, value 1), BIOS version (1 byte, value 19), uptime ms (4 bytes, LE) | |
| 0x02 | PEEK  | addr (4, LE), n (1, must be 1..8) | n bytes read from addr | RANGE with 0 data bytes if refused |
| 0x03 | POKE  | addr (4, LE), then 1..7 bytes to write | none | RANGE if refused |
| 0x04 | LOG   | from (4, LE) | start (4, LE), then up to 8 bytes of console output beginning at `start` | GAP if `from` was dropped; then `start` is the oldest kept byte |
| 0x05 | INPUT | 1..11 bytes, typed into the Pi's console | none | |

### LOG offset handling

The master moves its offset to `start` plus the number of data bytes it received.

## Status

| Value | Name | Meaning |
|-------|------|---------|
| 0 | OK | Success. |
| 1 | BAD | Bad request or unknown command. |
| 2 | RANGE | Address out of range. |
| 3 | GAP | Log gap. Data is valid and starts at the oldest kept byte. |

## Memory limit

Addresses must be below `0x20000000`. A range is refused if `addr + n` goes past that.
Examples: `0x1FFFFFF8` with 8 bytes is allowed; `0x1FFFFFF9` with 8 bytes is refused.

## Framing rules

- Bad checksum: the Pi sends no reply.
- Junk before the magic byte is skipped.
- A request length over 11 is dropped with no reply.

## Limits (from the Pi's header)

- Request: at most 16 bytes total (header 4, payload up to 11, sum 1).
- Reply: at most 18 bytes total (header 5, data, sum 1). Maximum data per command: INFO 6, PEEK 8, LOG 12 (start 4 plus up to 8 bytes of console text). Full LOG reply = 5 + 12 + 1 = 18.

## Verification status

- Layouts were copied from rpi-basic `kernel/dbg.h` (header comment and `#define`s) by the Pi-side session.
- Not yet checked on the board. The BSC FIFO depth is unverified.
- The host test `tests/dbg.sh` in rpi-basic runs the real parser on the build host.

## Change log

- Initial spec from the planning summary, Pi side at BIOS 19.
- Replaced the placeholder command table with the layouts from `dbg.h`. Replaced the derived reply limit (12 bytes) with the per-command maxima: PEEK 8, LOG 12 (4-byte start plus 8 bytes of text), INFO 6.
