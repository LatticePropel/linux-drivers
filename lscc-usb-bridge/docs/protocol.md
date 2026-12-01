# Lattice USB I/O Bridge — USB Protocol

This document describes the wire protocol between the Linux drivers in this
repository and the bridge firmware.

## USB interface

| Item | Value |
|---|---|
| Vendor ID / Product ID | `0x2AC1` / `0xFD00` |
| Bulk OUT | `0x02` — commands, host → firmware (512 bytes, high speed) |
| Bulk IN | `0x82` — responses, firmware → host (512 bytes, high speed) |
| Interrupt IN | `0x83` — UART RX data, firmware → host (64 bytes, `bInterval` 1) |

The driver selects the first alternate setting that has a bulk IN/OUT pair
and finds the endpoints from the descriptors, so the numbers above are
informational.

Every command is one bulk OUT packet followed by exactly one bulk IN
response. Commands are serialised by the host driver; the firmware never
sends an unsolicited bulk IN packet.

## Packet format (bulk endpoints)

All multi-byte fields are big-endian.

| Byte | Field | Description |
|---|---|---|
| 0 | `sop` | Start of packet, always `0xA5` |
| 1 | `dev_type` | `0x01` I2C, `0x02` GPIO, `0x03` UART |
| 2 | `dev_num` | Controller instance (currently always `0x00`) |
| 3 | `cmd` | Command code (see below) |
| 4–5 | `len` | `6 + N`, where N is the payload length |
| 6–7 | `io_info` | Peripheral-specific (see below) |
| 8–9 | `aux_info` | Peripheral-specific (see below) |
| 10–11 | `cmd_param` | Command-specific (see below) |
| 12 … 11+N | payload | Present only when N > 0 |
| 12+N … 13+N | CRC | CRC-16; currently always `0x0000` and not checked |

A packet without payload is 14 bytes. The largest payload in one packet is
498 bytes (512 − 12 − 2).

### Status codes

STATUS responses carry the result in `cmd_param`.

| Code | Meaning |
|---|---|
| `0x0000` | OK |
| `0x00F5` | I2C NAK |
| `0x00FD` | Invalid parameter |
| `0x00FE` | Unsupported command |
| `0x00FF` | Generic error (includes I2C bus timeout) |

In STATUS responses the firmware sets `dev_num`, `io_info` and `aux_info` to
zero.

## I2C (`dev_type` = 0x01)

| Field | Use |
|---|---|
| `io_info` | bits [9:0] slave address; bit 15 = `aux_info` holds a register address; bit 14 = register address is 2 bytes |
| `aux_info` | register address (only when `io_info` bit 15 is set) |

| cmd | Name | Direction | `cmd_param` | Payload | Response |
|---|---|---|---|---|---|
| `0x10` | CONFIG | host → fw | speed: `0x01` 100 kHz, `0x02` 400 kHz, `0x03` 1 MHz (`0x04` also accepted as 400 kHz) | — | STATUS |
| `0x11` | WRITE | host → fw | N | N data bytes | STATUS |
| `0x12` | READ | host → fw | number of bytes to read | — | SLAVE_DATA or STATUS on error |
| `0x13` | SLAVE_DATA | fw → host | bytes returned | read data | — |
| `0x14` | STATUS | fw → host | status code | — | — |

## GPIO (`dev_type` = 0x02)

| Field | Use |
|---|---|
| `io_info` | pin offset within the bank |
| `aux_info` | bits [7:0] bank number |

| cmd | Name | Direction | `cmd_param` | Payload | Response |
|---|---|---|---|---|---|
| `0x20` | SET_DIR | host → fw | `0x00` input, `0x01` output | — | STATUS |
| `0x21` | SET_PIN | host → fw | 1 | 1 byte: level 0/1 | STATUS (INVALID_PARAM if the pin is an input) |
| `0x22` | GET_DIR | host → fw | 1 | — | GET_DIR_RESP |
| `0x23` | GET_PIN | host → fw | 1 | — | GET_PIN_RESP |
| `0x24` | STATUS | fw → host | status code | — | — |
| `0x25` | GET_DIR_RESP | fw → host | 1 | 1 byte: `0x00` input, `0x01` output | — |
| `0x26` | GET_PIN_RESP | fw → host | 1 | 1 byte: level 0/1 | — |

## UART (`dev_type` = 0x03)

| Field | Use |
|---|---|
| `io_info` | `0x0000` |
| `aux_info` | bits [7:0] channel number |

| cmd | Name | Direction | `cmd_param` | Payload | Response |
|---|---|---|---|---|---|
| `0x30` | CONFIG | host → fw | `(baud_code << 8) \| cfg_byte` | — | STATUS |
| `0x31` | WRITE | host → fw | N | N bytes to transmit | STATUS |
| `0x32` | READ | — | deprecated; answered with UNSUPPORTED | — | STATUS |
| `0x33` | STATUS | fw → host | status code | — | — |
| `0x34` | READ_RESP | — | deprecated; no longer sent | — | — |
| `0x35` | GET_ERR | host → fw | 0 | — | ERR_RESP |
| `0x36` | ERR_RESP | fw → host | error mask | 16 bytes, see below | — |
| `0x37` | SET_RXMARK | host → fw | 1 = on, 0 = off | — | STATUS |

WRITE returns OK as soon as the bytes are queued in the firmware TX buffer,
not after they have been transmitted.

### CONFIG `cmd_param`

| Bits | Meaning |
|---|---|
| [15:8] | baud code: `0x01` 9600, `0x02` 19200, `0x03` 38400, `0x04` 57600, `0x05` 115200 |
| [7:6] | data bits: `00` 5, `01` 6, `10` 7, `11` 8 |
| [5:4] | parity: `00` none, `01` odd, `10` even |
| [3] | stop bits: `0` one, `1` two |
| [1] | XON/XOFF flow control |
| [0] | RTS/CTS flow control |

### ERR_RESP

`cmd_param` is a mask of the error types seen since the last GET_ERR
(`0x0000` = none): bit 0 break, bit 1 framing, bit 2 parity, bit 3 overrun.
The payload holds four 32-bit big-endian counters in this order: break,
framing, parity, overrun. Reading them clears them.

## UART receive stream (interrupt IN endpoint)

Received UART data is pushed by the firmware on the interrupt IN endpoint,
up to 64 bytes per transfer. These transfers carry **no** header, length
or CRC.

- **Marking off** (default, and after every USB reset): raw data bytes.
  Bytes received with a break, framing or parity error are dropped.
- **Marking on** (`SET_RXMARK` = 1, sent by the driver when the tty is
  opened): `0xFF` is an escape byte. A sequence can be split across two
  transfers, so the receiver keeps its parse state between them.

| Sequence | Meaning |
|---|---|
| `FF FF` | data byte `0xFF` |
| `FF 01 xx` | byte `xx` received with a framing error |
| `FF 02 xx` | byte `xx` received with a parity error |
| `FF 03` | break |
| `FF 04` | receiver overrun (bytes were lost) |
| any other byte | normal data |

Switching the marking mode discards received bytes that have not been sent
yet.
