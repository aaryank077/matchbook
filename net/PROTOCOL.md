# matchbook order-entry protocol

A compact binary protocol over TCP, in the style of NASDAQ OUCH and SoupBinTCP.
Codec: [`proto.h`](proto.h) / [`proto.c`](proto.c). Incremental framing:
[`reader.h`](reader.h).

**Status.** Framing, every message layout and the field checks below are built and
tested (milestone A1). The session rules (sequence numbers, heartbeats, replay on
reconnect) are specified here and get built in A3. Sections not built yet are
marked *(A3)*.

## Conventions

- All integers are **big-endian** (network byte order).
- Prices are `i64` with **4 implied decimals**: `1502500` is $150.25.
- Symbols are 8 bytes of ASCII, left-aligned and space-padded: `"AAPL    "`.
  Legal characters are `A–Z`, `0–9` and `.`, and the symbol must have at least one.
- Strings are fixed-width with no terminator. `session_id` is 8 bytes and
  `secret` is 16 bytes, both compared byte for byte.

## Framing

```
+----------------+----------+---------------------------+
| length  u16 BE | type  u8 | body (fixed size per type) |
+----------------+----------+---------------------------+
  `length` counts the type byte and the body, not itself
```

- A whole frame, length field included, is at most **512 bytes**, so `length ≤ 510`.
- Every type has exactly one body size. A frame is a protocol error if:

  | Error | Detected after | Code |
  |---|---|---|
  | `length == 0` | 2 bytes | `NET_E_LEN_ZERO` |
  | `length > 510` | 2 bytes | `NET_E_LEN_MAX` |
  | unknown type byte | 3 bytes | `NET_E_TYPE` |
  | `length != 1 + body size for the type` | 3 bytes | `NET_E_BODY_LEN` |

  Errors are reported as soon as the header proves them, without waiting for the
  rest of the frame, so a client can't make the server hold a bogus frame open.
  After a protocol error the server sends `Reject(reason=PROTO)` and closes the
  connection. A bad length makes it impossible to find the next frame boundary, so
  nothing after the error is parsed.
- Frames may arrive split across TCP reads at any byte, and one read may contain
  many frames. The parser produces the same messages however the bytes are split
  (see Testing).

## Messages

`seq` is the session sequence number. Heartbeat and Logout carry none (see
Session layer).

| Type | Code | Direction | Body bytes | Frame bytes | Sequenced |
|---|---|---|---|---|---|
| Login | `L` (0x4c) | C→S | 28 | 31 | no |
| LoginAck | `A` (0x41) | S→C | 9 | 12 | no |
| NewOrder | `O` (0x4f) | C→S | 34 | 37 | yes |
| Cancel | `X` (0x58) | C→S | 12 | 15 | yes |
| Replace | `R` (0x52) | C→S | 32 | 35 | yes |
| OrderAck | `K` (0x4b) | S→C | 28 | 31 | yes |
| Reject | `J` (0x4a) | S→C | 13 | 16 | yes |
| Fill | `F` (0x46) | S→C | 36 | 39 | yes |
| CancelAck | `C` (0x43) | S→C | 12 | 15 | yes |
| Heartbeat | `H` (0x48) | both | 0 | 3 | no |
| Logout | `Q` (0x51) | both | 1 | 4 | no |

### Body layouts

Offsets are from the first byte after the type byte.

**Login (`L`)**

| Offset | Field | Type |
|---|---|---|
| 0 | session_id | char[8] |
| 8 | secret | u8[16] |
| 24 | next_expected_server_seq | u32 |

**LoginAck (`A`)**

| Offset | Field | Type |
|---|---|---|
| 0 | status | u8 (see LoginAck status) |
| 1 | next_expected_client_seq | u32 |
| 5 | server_seq | u32, seq of the server's next sequenced message |

**NewOrder (`O`)**

| Offset | Field | Type |
|---|---|---|
| 0 | seq | u32 |
| 4 | cl_ord_id | u64 |
| 12 | side | u8: `B` or `S` |
| 13 | symbol | char[8] |
| 21 | qty | u32 |
| 25 | price | i64 |
| 33 | tif | u8: `D` (day) or `I` (immediate or cancel) |

**Cancel (`X`)** and **CancelAck (`C`)**

| Offset | Field | Type |
|---|---|---|
| 0 | seq | u32 |
| 4 | cl_ord_id | u64 |

**Replace (`R`)**

| Offset | Field | Type |
|---|---|---|
| 0 | seq | u32 |
| 4 | cl_ord_id | u64, the live order |
| 12 | new_cl_ord_id | u64, the order's id from now on |
| 20 | qty | u32, new total open quantity |
| 24 | price | i64 |

**OrderAck (`K`)**

| Offset | Field | Type |
|---|---|---|
| 0 | seq | u32 |
| 4 | cl_ord_id | u64 |
| 12 | order_id | u64, assigned by the gateway |
| 20 | ts_ns | u64 |

**Reject (`J`)**

| Offset | Field | Type |
|---|---|---|
| 0 | seq | u32 |
| 4 | cl_ord_id | u64, or 0 if the reject isn't about an order |
| 12 | reason | u8 (see Reject reasons) |

**Fill (`F`)**

| Offset | Field | Type |
|---|---|---|
| 0 | seq | u32 |
| 4 | cl_ord_id | u64 |
| 12 | exec_qty | u32 |
| 16 | exec_price | i64, always the resting order's price |
| 24 | leaves_qty | u32, quantity still open after this fill |
| 28 | match_id | u64, the same for both sides of a trade |

**Logout (`Q`)**

| Offset | Field | Type |
|---|---|---|
| 0 | reason | u8 (see Logout reasons) |

### Codes

**Reject reasons**

| Value | Name | Meaning |
|---|---|---|
| 1 | `PROTO` | Malformed frame or field. The session is closed. |
| 2 | `SEQ_GAP` | Client seq skipped ahead. The session is closed. |
| 3 | `BAD_SYMBOL` | Malformed or unknown symbol |
| 4 | `BAD_QTY` | Zero, or above the gateway's limit |
| 5 | `BAD_PRICE` | Not positive, or off the symbol's tick grid |
| 6 | `UNKNOWN_ORDER` | Cancel or replace of an order that isn't live |
| 7 | `RATE_LIMIT` | Session token bucket empty |
| 8 | `BUSY` | Engine queue full (backpressure) |
| 9 | `INTERNAL` | Server fault |
| 10 | `DUP_ID` | `cl_ord_id` already used in this session |

**LoginAck status**

| Value | Name | Meaning |
|---|---|---|
| 0 | `OK` | |
| 1 | `BAD_CREDENTIALS` | |
| 2 | `ALREADY_LOGGED_IN` | The session is live on another connection |
| 3 | `GAP_TOO_OLD` | Missed server messages are no longer in the replay ring |
| 4 | `SEQ_AHEAD` | Client expects a server seq the server never sent |

**Logout reasons:** 0 `USER`, 1 `SHUTDOWN`, 2 `HEARTBEAT_TIMEOUT`, 3 `SLOW_CONSUMER`,
4 `PROTOCOL_ERROR`.

### Field checks

`net_validate` applies the checks that need no session or engine state:

| Check | Result |
|---|---|
| `side` not `B`/`S`, or `tif` not `D`/`I` | `PROTO` (the session is closed) |
| Symbol empty, lower case, has an embedded space, or has bytes after the padding | `BAD_SYMBOL` |
| `qty == 0` (NewOrder or Replace) | `BAD_QTY` |
| `price <= 0` (NewOrder or Replace) | `BAD_PRICE` |
| Replace with `new_cl_ord_id == cl_ord_id` | `DUP_ID` |

The gateway adds the stateful checks: unknown symbol, tick grid (the engine stores
integer cents, so a price must be a multiple of 100), quantity limit, duplicate
`cl_ord_id` and unknown order.

## Session layer *(A3)*

- **Login first.** The first frame on a connection must be `Login`. Anything else
  gets `Reject(PROTO)` with `seq = 0`, and the connection is closed.
- **Client sequence numbers** start at 1. The server expects `last + 1`:
  - `seq <= last` is a duplicate (e.g. resent after a reconnect). It is dropped
    and counted, with no reply.
  - `seq > last + 1` gets `Reject(SEQ_GAP)`, and the session is closed.
- **Server sequence numbers** start at 1 and count every sequenced server message.
  Responses for one session are sent in the order the server processed the
  requests.
- **Unsequenced messages.** `Login`, `LoginAck`, `Heartbeat` and `Logout` carry no
  seq, are never stored in the replay ring and are never replayed.
- **Heartbeats.** Each side sends a `Heartbeat` after 1 s without sending anything.
  3 s without receiving anything ends the session with
  `Logout(HEARTBEAT_TIMEOUT)`.
- **Reconnect.** `Login.next_expected_server_seq` says what the client last saw.
  The server replays every sequenced message from there on out of a bounded
  per-session ring, and returns `GAP_TOO_OLD` if the start has been overwritten.
  `LoginAck.next_expected_client_seq` tells the client where to resume sending.
- **`cl_ord_id`** must be unique within a session for the session's lifetime. That
  includes ids of orders that have already filled or been cancelled.

### Replace semantics *(A2, needs an engine change)*

Same price with a smaller quantity reduces the order in place and **keeps its time
priority**, through the engine's `mb_reduce`. Any other replace (a new price, or a
larger quantity) is a cancel plus a new order and **loses priority**. `qty` is the
new total open quantity. If fills have already brought the open quantity to or
below `qty`, the replace leaves the quantity alone. It will be journaled as one
record, so a crash can't apply half of it.

## Hex examples

These are the test fixtures in [`tests/test_net.c`](tests/test_net.c), generated
independently with Python's `struct` module. The encoder must produce them byte
for byte, and the decoder must read them back.

**NewOrder**, annotated: buy 100 AAPL at $150.25, day order, seq 1, cl_ord_id 42.

```
00 23                     length 35 (type + 34-byte body)
4f                        'O' NewOrder
00 00 00 01               seq 1
00 00 00 00 00 00 00 2a   cl_ord_id 42
42                        side 'B'
41 41 50 4c 20 20 20 20   symbol "AAPL    "
00 00 00 64               qty 100
00 00 00 00 00 16 ed 24   price 1502500 ($150.25)
44                        tif 'D'
```

**Login**: session `TRADER01`, secret `s3cretpassword!!`, next expected server seq 1.
```
00 1d 4c 54 52 41 44 45 52 30 31 73 33 63 72 65 74 70 61 73 73 77 6f 72 64 21 21 00 00 00 01
```

**LoginAck**: OK, next expected client seq 1, server seq 1.
```
00 0a 41 00 00 00 00 01 00 00 00 01
```

**Cancel**: seq 2, cl_ord_id 42.
```
00 0d 58 00 00 00 02 00 00 00 00 00 00 00 2a
```

**Replace**: seq 3, cl_ord_id 42 → 43, qty 50, price $150.20.
```
00 21 52 00 00 00 03 00 00 00 00 00 00 00 2a 00 00 00 00 00 00 00 2b 00 00 00 32 00 00 00 00 00 16 eb 30
```

**OrderAck**: seq 1, cl_ord_id 42, order_id 1001, ts 09:30:00.000000000 (34,200,000,000,000 ns since midnight).
```
00 1d 4b 00 00 00 01 00 00 00 00 00 00 00 2a 00 00 00 00 00 00 03 e9 00 00 1f 1a ce d9 f0 00
```

**Reject**: seq 2, cl_ord_id 7, reason `DUP_ID` (10).
```
00 0e 4a 00 00 00 02 00 00 00 00 00 00 00 07 0a
```

**Fill**: seq 3, cl_ord_id 42, 40 @ $150.25, 60 left, match_id 9001.
```
00 25 46 00 00 00 03 00 00 00 00 00 00 00 2a 00 00 00 28 00 00 00 00 00 16 ed 24 00 00 00 3c 00 00 00 00 00 00 23 29
```

**CancelAck**: seq 4, cl_ord_id 42.
```
00 0d 43 00 00 00 04 00 00 00 00 00 00 00 2a
```

**Heartbeat** and **Logout** (`USER`):
```
00 01 48
00 02 51 00
```

## Testing

| What | Where | Command |
|---|---|---|
| Fixtures above, encode and decode; every framing error, detected early; field checks; a stream split at every byte offset, read 1 byte at a time, and 270 KB through the 64 KB buffer | `tests/test_net.c` | `make net-test` |
| Coverage-guided fuzzing (libFuzzer, ASan + UBSan) | `fuzz/fuzz_reader.c` | `make net-fuzz FUZZ_SECONDS=600` (LLVM clang) |
| The same target with generated inputs (for Apple clang, which has no libFuzzer) | `fuzz/driver.c` | `make net-fuzz-smoke FUZZ_SECONDS=60` |

On every input, the fuzz target checks that:

1. a one-shot parse never reads out of bounds, and stops at the first error;
2. every decoded frame re-encodes to exactly the bytes it came from;
3. feeding the same bytes through the reader 1 byte at a time, and in random
   chunk sizes, gives the same frames and the same final result.

Planted bugs it catches within seconds: skipping the length-vs-type check,
reading one field at the wrong offset, and losing track of the buffer end when
compacting. Failing inputs are saved and can be replayed with
`build/net_fuzz_driver FILE`.
