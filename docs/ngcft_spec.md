# ngcft wire protocol

Send a file from one peer to **one** other peer in a Tox NGC group.

This page is all you need to write a compatible client. The reference code is
[`ngcft/ngcft.c`](../ngcft/ngcft.c).
(`ngc_filetransfer.md` describes an older, different format.)

```text
   SENDER                                        RECEIVER
     |                                               |
     |<------------- REQUEST (optional) -------------|  "please send me file X"
     |                                               |
     |-------------- INIT -------------------------->|  "I offer you file X"
     |<------------- INIT_ACK -----------------------|  "yes"  (or INIT_DENY: "no")
     |                                               |
     |-------------- DATA seq 0 -------------------->|
     |-------------- DATA seq 1 -------------------->|
     |<------------- DATA_ACK 0 ---------------------|
     |<------------- DATA_ACK 0,1 -------------------|
     |-------------- DATA seq 2 (last) ------------->|
     |<------------- DATA_ACK 0,1,2 -----------------|
     |                                               |
   done: all chunks acked                  done: all bytes received

   Either side can send STOP at any time to cancel.
```

## 1. Basics

* Send every packet with `tox_group_send_custom_private_packet()`.
  Receive them with `tox_callback_group_custom_private_packet()`.
* **Byte 0 is the packet id.** It tells you how to read the rest.
* **All numbers are little-endian** (lowest byte first):
  `1000` = `0x3E8` as u32 is `E8 03 00 00`.
* `u8`, `u16`, `u32`, `u64` are unsigned numbers of 1, 2, 4, 8 bytes.
* *Lossless* packets always arrive, in order. *Lossy* packets can get lost,
  arrive twice or in the wrong order. Section 5 deals with that.

| constant | value | meaning |
|---|---|---|
| `CHUNK_SIZE` | 496 | file bytes in one DATA packet |
| `FILE_ID_SIZE` | 32 | every `file_id` has exactly this size |
| `FILENAME_SIZE` | 255 | the filename field always has exactly this size |
| `MAX_WINDOW` | 32 | most chunks on the way at once |
| `MAX_FILE_SIZE` | 32505856 | 65536 chunks * 496 bytes (31 MiB) |

## 2. All packets

| id | name | sent by | channel | total bytes |
|---|---|---|---|---|
| `0x88` | REQUEST | receiver | lossless | 37 |
| `0xB2` | INIT | sender | lossless | 301 |
| `0x8A` | INIT_ACK | receiver | lossless | 2 |
| `0x8B` | DATA | sender | **lossy** | 5 to 500 |
| `0x8C` | DATA_ACK | receiver | **lossy** | 4, 6 or 8 |
| `0xB0` | STOP | both | lossless | 3 |
| `0xB1` | INIT_DENY | receiver | lossless | 2 |

The fields:

| field | type | meaning |
|---|---|---|
| `kind` | u32 | type of file. Your app picks the numbers. |
| `file_id` | 32 bytes | which file, for example a SHA-256 hash. Always 32 bytes. |
| `filename` | 255 bytes | UTF-8 text without a path, filled up with null bytes (`00`). See [the filename field](#the-filename-field). |
| `file_size` | u64 | size in bytes, 1 to `MAX_FILE_SIZE` |
| `tf` | u8 | transfer id. The sender picks it in INIT. All later packets use it. |
| `seq` | u16 | chunk number: 0, 1, 2, ... |
| `reason` | u8 | why you stopped. Your app picks the numbers. |

## 3. Packets byte by byte

The examples are real packets: a file of 1000 bytes (byte number *i* has the
value `i & 0xFF`), `kind` = 1, `tf` = 5,
filename `cat.jpg`. The `file_id` is `DE AD BE EF` and then 28 zero bytes.

### `0x88` REQUEST: "please send me this file"

```text
 byte  0      1              5
      +------+--------------+---------------------+
      |  88  | kind (u32)   | file_id (32 bytes)  |
      +------+--------------+---------------------+
 hex    88     01 00 00 00    DE AD BE EF 00 ... 00
```

If you have the file, answer with INIT. If not, do nothing. The other side must
use its own timeout, because there is no "not found" answer.

### `0xB2` INIT: "I offer you this file"

```text
 byte  0      1              5                         13
      +------+--------------+-------------------------+------+
      |  B2  | kind (u32)   | file_size (u64)         |  tf  |  ...
      +------+--------------+-------------------------+------+
 hex    B2     01 00 00 00    E8 03 00 00 00 00 00 00   05

 byte  14                       46
      +------------------------+---------------------------------+
 ...  | file_id (32 bytes)     | filename (255 bytes)            |
      +------------------------+---------------------------------+
 hex    DE AD BE EF 00 ... 00    63 61 74 2E 6A 70 67 00 ... 00
                                 c  a  t  .  j  p  g  then 248 null bytes
```

INIT is **always 301 bytes** long.

#### The filename field

The field always has 255 bytes. The name ends at the **first null byte**. If
there is no null byte, the name is all 255 bytes.

```text
 normal name      | c  a  t  .  j  p  g  00 00 00 ... 00 00 |  "cat.jpg"
 no name          | 00 00 00 00 00 00 00 00 00 00 ... 00 00 |  only null bytes
 longest name     | x  x  x  x  x  x  x  x  x  x  ... x  x  |  255 bytes, NO null byte!
 null byte inside | a  00 b  c  00 00 00 00 00 00 ... 00 00 |  "a", ignore the rest
```

* **Careful with the longest name:** it has no null byte at the end. Never use
  `strlen()`, `strcpy()` or `printf("%s")` on the field. Copy it into a buffer of
  **256** bytes first and put a null byte at the end (see section 6).
* **No name** is allowed. Show something like "unnamed file" and pick your own name.
* **Broken UTF-8:** replace every broken byte with `_` (`5F`). Do this when you
  receive a name, and also before you send one. The length does not change.

A UTF-8 character is *broken* if one of these is true. Then replace its first byte
with `_` and continue with the next byte:

| problem | example | becomes |
|---|---|---|
| no character starts with this byte | `61 FF` | `61 5F` |
| a following byte is not `80` to `BF` | `C3 2E` | `5F 2E` |
| the name ends in the middle of a character | `61 E2 82` | `61 5F 5F` |
| written with more bytes than needed | `C0 AF` | `5F 5F` |
| surrogate, U+D800 to U+DFFF | `ED A0 80` | `5F 5F 5F` |
| bigger than U+10FFFF | `F4 90 80 80` | `5F 5F 5F 5F` |

### `0x8A` INIT_ACK: "yes, send it" and `0xB1` INIT_DENY: "no"

```text
 byte  0      1                        byte  0      1
      +------+------+                       +------+------+
      |  8A  |  tf  |                       |  B1  |  tf  |
      +------+------+                       +------+------+
 hex    8A     05                      hex    B1     05
```

INIT_ACK may be longer (other clients add fields). Ignore the extra bytes.

### `0x8B` DATA: one chunk of the file

```text
 byte  0      1      2           4
      +------+------+-----------+--------------------------------+
      |  8B  |  tf  | seq (u16) | file bytes (1..496)            |
      +------+------+-----------+--------------------------------+
 hex    8B     05     00 00       00 01 02 03 ... EF       seq 0, 496 bytes
 hex    8B     05     01 00       F0 F1 F2 F3 ... DF       seq 1, 496 bytes
 hex    8B     05     02 00       E0 E1 E2 E3 E4 E5 E6 E7  seq 2,   8 bytes
```

How a file is cut into chunks:

```text
 file (1000 bytes)
 +-------------------------+-------------------------+-----+
 | seq 0: bytes 0..495     | seq 1: bytes 496..991   |seq 2| bytes 992..999
 +-------------------------+-------------------------+-----+

 number of chunks = (file_size + 495) / 496          (integer division)
 position in file = seq * 496
 size of a chunk  = 496, only the last one can be smaller
```

### `0x8C` DATA_ACK: "I got these chunks"

```text
 byte  0      1      2           4           6
      +------+------+-----------+-----------+-----------+
      |  8C  |  tf  | seq (u16) | seq (u16) | seq (u16) |
      +------+------+-----------+-----------+-----------+
 hex    8C     05     00 00                                first ack
 hex    8C     05     00 00       01 00                    second ack
 hex    8C     05     00 00       01 00       02 00        third ack
 hex    8C     05     01 00       02 00       03 00        fourth ack (if there was a seq 3)
```

Send one DATA_ACK for **every** DATA packet you accept. It lists the last 3
`seq` numbers you got, oldest first (fewer at the start). So if one ack is lost,
the next one repeats the information. Accept up to 32 numbers when you read one.

### `0xB0` STOP: "cancel this transfer"

```text
 byte  0      1      2
      +------+------+--------+
      |  B0  |  tf  | reason |
      +------+------+--------+
 hex    B0     05     01
```

There is no answer. Both sides forget the transfer at once.

## 4. Life of a transfer

```text
 SENDER                                     RECEIVER

  send INIT                                  got INIT
      |                                          |
      v                                          v
 +---------+  INIT_DENY                     +----------+  app says no
 | OFFERED |-------------> end: denied      | DECIDING |-----------> send INIT_DENY, end
 +---------+                                +----------+
      | INIT_ACK                                 | app says yes: send INIT_ACK
      v                                          v
 +---------+  every chunk acked             +-----------+
 | SENDING |-------------> end: complete    | RECEIVING |
 +---------+                                +-----------+
                                                 | all bytes received: complete
                                                 v
                                            +------+  30 s of silence
                                            | DONE |-----------> forget it
                                            +------+

 Both: STOP sent or received ---> end: stopped
       no answer too long    ---> end: timeout (see section 5, no packet is sent)
       peer or group is gone ---> end: peer lost
```

**Why DONE?** Your last DATA_ACK can get lost. Then the sender repeats its DATA.
In DONE you only answer with DATA_ACK and ignore the bytes, so it can finish too.

**Got INIT, but you already know this `tf` from this peer?**

| your state | do this |
|---|---|
| DECIDING | ignore it |
| RECEIVING | send INIT_ACK again |
| DONE | forget the old transfer, treat this as a new offer |

## 5. Rules

### Sender

Keep for each transfer: `next_seq` = 0, `window` = 2, `rto` = 1.0 s, and a list
of chunks that were sent but not acked (`seq`, bytes, time sent).

Do this every 10 to 50 ms:

```text
 if OFFERED:
     10 s since the last INIT?
         fewer than 3 INITs sent  -> send the same INIT again
         already 3 INITs sent     -> end: timeout

 if SENDING:
     30 s without a DATA_ACK (or INIT_ACK)?  -> end: timeout

     for each un-acked chunk older than rto:
         send it again, remember the new time
         window = max(window / 2, 2)

     while chunks are left
       and number of un-acked chunks    < window
       and next_seq - oldest un-acked   < 32:
         send chunk next_seq, then next_seq = next_seq + 1
```

When a DATA_ACK arrives, for each `seq` in it that is in your un-acked list:

```text
 1. rtt  = now - time sent, limited to 0.001 .. 2.0 s
 2. srtt = rtt                         (first time)
    srtt = 0.875 * srtt + 0.125 * rtt  (later)
 3. rto  = 2.5 * srtt, limited to 0.25 .. 7.5 s
 4. remove the chunk from the list
 5. after every `window` acked chunks: window = min(window + 1, 32)

 No chunks left and the list is empty?  -> end: complete
```

The second window rule (`next_seq - oldest un-acked < 32`) is **required**. It
makes sure the receiver never needs more than 32 buffers:

```text
 acked   acked   LOST   acked   acked          not sent yet
 +-----+ +-----+ +----+ +-----+ +-----+ ...  + - - +
 |  0  | |  1  | | 2  | |  3  | |  4  |      | 34  |
 +-----+ +-----+ +----+ +-----+ +-----+ ...  + - - +
                   ^                           ^
                   oldest un-acked = 2         34 - 2 = 32: wait until 2 is acked
```

### Receiver

Keep for each transfer: `next_seq` = 0, and 32 buffers for chunks that come too
early. Chunk `seq` goes into buffer `seq % 32`.

```text
 got DATA:
   unknown tf, or still DECIDING         -> ignore
   DONE                                  -> send DATA_ACK, stop here
   seq <  next_seq                       -> had it already: send DATA_ACK, stop here
   seq >= next_seq + 32                  -> ignore
   seq >= number of chunks               -> ignore
   size is not the size of that chunk    -> ignore   (see section 3)

   put it into buffer seq % 32 (if it is not there yet)
   send DATA_ACK

   while buffer next_seq % 32 is filled:
       give the bytes to the app, position = next_seq * 496
       empty the buffer, then next_seq = next_seq + 1

   all chunks given to the app?          -> complete, go to DONE

 30 s without DATA while RECEIVING       -> end: timeout
```

Use a `uint32_t` for `next_seq` on both sides. With the largest file it reaches
65536, which does not fit into a `uint16_t`.

### Picking a `tf`

Transfer ids are counted per peer. Use 0, 1, 2, ... 255, then 0 again, and skip
ids that are still used with this peer **in either direction**.

It can still happen that both peers pick the same `tf` at the same moment. This is
fine for all packets except STOP, because only STOP does not say which direction
it means. On STOP: look for a transfer you **send** with this `tf` first, then for
one you **receive**. End only the first match.

### Never trust the other side

* Check the length **before** you read a field. Too short: ignore the packet.
* REQUEST is not 37 bytes, or INIT is not 301 bytes: ignore the packet.
* The other side picked the **filename**. Before you save a file with it, remove
  `/`, `\`, `..` and control characters (bytes below 32, and 127). If nothing is
  left, use a name of your own.
* `file_size` is 0 or bigger than `MAX_FILE_SIZE`: send INIT_DENY.
* Never write more than `file_size` bytes.
* Tox reuses group numbers and peer ids. Remember the group's **chat id** and the
  peer's **public key** for each transfer. If one of them changes, end the
  transfer. Otherwise a stranger could get the rest of the file.

## 6. Code to start with

Read and write little-endian numbers:

```c
static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* Write the lowest "count" bytes of v. Use count 4 for u32, 8 for u64. */
static void put_number(uint8_t *p, uint64_t v, int count)
{
    for (int i = 0; i < count; i++)
    {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint64_t get_number(const uint8_t *p, int count)
{
    uint64_t v = 0;

    for (int i = 0; i < count; i++)
    {
        v = v | ((uint64_t)p[i] << (8 * i));
    }

    return v;
}
```

Build an INIT packet. `out` needs room for 301 bytes, `file_id` must have 32 bytes.
Use `""` for no name. Returns the packet length, or 0 if the filename is too long:

```c
static size_t build_init(uint8_t *out, uint32_t kind, uint64_t file_size, uint8_t tf,
                         const uint8_t *file_id, const char *filename)
{
    size_t filename_size = strlen(filename);

    if (filename_size > 255)
    {
        return 0;
    }

    out[0] = 0xB2;
    put_number(out + 1, kind, 4);
    put_number(out + 5, file_size, 8);
    out[13] = tf;
    memcpy(out + 14, file_id, 32);
    memset(out + 46, 0, 255);                    /* fill the field with null bytes */
    memcpy(out + 46, filename, filename_size);   /* then write the name over them */
    return 301;
}
```

Read the filename field of an INIT packet. `field` is byte 46 of the packet, `name`
needs room for 256 bytes. Returns the length of the name, 0 means no name:

```c
/* Size of the UTF-8 character at p (1 to 4 bytes), or 0 if it is broken.
 * bytes_left says how many bytes may be read. */
static size_t utf8_char_size(const uint8_t *p, size_t bytes_left)
{
    uint8_t first = p[0];
    size_t size;
    uint32_t code;        /* the unicode number of the character */
    uint32_t min_code;    /* smaller numbers must use fewer bytes */

    if (first < 0x80)
    {
        return 1;         /* plain ASCII */
    }
    else if ((first & 0xE0) == 0xC0)
    {
        size = 2;
        code = first & 0x1F;
        min_code = 0x80;
    }
    else if ((first & 0xF0) == 0xE0)
    {
        size = 3;
        code = first & 0x0F;
        min_code = 0x800;
    }
    else if ((first & 0xF8) == 0xF0)
    {
        size = 4;
        code = first & 0x07;
        min_code = 0x10000;
    }
    else
    {
        return 0;         /* no character can start with this byte */
    }

    if (size > bytes_left)
    {
        return 0;         /* the name ends in the middle of a character */
    }

    for (size_t i = 1; i < size; i++)
    {
        if ((p[i] & 0xC0) != 0x80)
        {
            return 0;     /* not a continuation byte */
        }

        code = (code << 6) | (p[i] & 0x3F);
    }

    bool is_surrogate = code >= 0xD800 && code <= 0xDFFF;

    if (code < min_code || code > 0x10FFFF || is_surrogate)
    {
        return 0;         /* these numbers are not allowed in UTF-8 */
    }

    return size;
}

/* Replace every broken UTF-8 byte with '_'. The length stays the same. */
static void fix_utf8(uint8_t *text, size_t length)
{
    size_t pos = 0;

    while (pos < length)
    {
        size_t char_size = utf8_char_size(text + pos, length - pos);

        if (char_size == 0)
        {
            text[pos] = '_';
            char_size = 1;
        }

        pos += char_size;
    }
}

static size_t read_filename(const uint8_t *field, uint8_t *name)
{
    size_t length = 0;

    while (length < 255 && field[length] != 0)
    {
        name[length] = field[length];
        length++;
    }

    name[length] = 0;   /* works for 255 bytes too, because name has 256 */
    fix_utf8(name, length);
    return length;
}
```

Find out what kind of packet you got:

```c
static void on_packet(const uint8_t *data, size_t length)
{
    if (length < 2)
    {
        return;   /* every packet has at least 2 bytes */
    }

    switch (data[0])
    {
        case 0x88:
        {
            /* REQUEST: needs length 37 */
            break;
        }

        case 0xB2:
        {
            /* INIT: needs length 301 */
            break;
        }

        /* ... 0x8A, 0x8B, 0x8C, 0xB0, 0xB1 in the same way ... */

        default:
        {
            break;   /* not our packet */
        }
    }
}
```

**Test your code:** send the 1000 byte file from section 3 and compare your
packets with the hex lines there. Then drop, repeat and shuffle some lossy
packets on purpose. The file must still arrive correctly.

## 7. Other clients

Ids `0x88` and `0x8A` to `0x8C` come from
[tox_ngc_ft1](https://github.com/Green-Sky/tox_ngc_ft1). `0xB0` to `0xB2` exist
only in ngcft.

`0x89` was the INIT of tox_ngc_ft1, without a filename. Do not send it and ignore
it. Because of this, ngcft cannot exchange files with tox_ngc_ft1 clients.

Do not use `0x8D` to `0x91`, `0xA0` or `0xA6` for new packets.
[solanaceae_ngc_ft1](https://github.com/Green-Sky/solanaceae_ngc_ft1) uses them
for other things.
