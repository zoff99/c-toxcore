# ngcft wire protocol, version 2

> **Status: draft.** `ngcft.c` does not implement this version yet. It still speaks
> version 1, which is described in the older versions of this file in git.

Send a file from one peer to **one** other peer in a Tox NGC group. If one of them
goes away and comes back, the transfer **continues where it stopped**.

This page is all you need to write a compatible client.

```text
   SENDER (has the file)                         RECEIVER (gets the file)
     |                                               |
     |<------------- REQUEST (optional) -------------|  "please send me this file"
     |                                               |
     |-------------- INIT -------------------------->|  "I offer you this file"
     |<------------- INIT_ACK position 0 ------------|  "yes, start at byte 0"
     |                                               |  (or INIT_DENY: "no")
     |-------------- DATA position 0 --------------->|
     |-------------- DATA position 1224 ------------>|
     |<------------- DATA_ACK -----------------------|
     |                                               |
     |      X  one side leaves, and comes back  X    |
     |                                               |
     |-------------- INIT (the same again) --------->|
     |<------------- INIT_ACK position 2448 ---------|  "go on at byte 2448"
     |-------------- DATA position 2448 ------------>|
     |                     ...                       |
     |<------------- DATA_ACK position = file size --|  "I have it all, and it is correct"

   Either side can send STOP at any time to cancel.
```

## 1. The transfer key

There are **no transfer numbers**. A transfer is identified by these 4 values, 128
bytes together. Every packet contains them, and both sides store them:

```text
 +----------------------+----------------------+----------------------+----------------------+
 | group_id             | sender_key           | receiver_key         | file_id              |
 | 32 bytes             | 32 bytes             | 32 bytes             | 32 bytes             |
 +----------------------+----------------------+----------------------+----------------------+
   which group            who HAS the file       who GETS the file      which file
```

| field | where it comes from |
|---|---|
| `group_id` | `tox_group_get_chat_id()`, the full group id |
| `sender_key`, `receiver_key` | one is your own key: `tox_group_self_get_public_key()`, the other is the key of the peer: `tox_group_peer_get_public_key()` |
| `file_id` | the **SHA-256 hash of the whole file** |

* `sender_key` is always the peer that **has the file**, in all packets and in both
  directions. It does not mean "who sent this packet". So both peers store exactly
  the same 128 bytes, and the direction is always clear.
* Two transfers are the same only if **all 128 bytes** are equal (`memcmp`).
* The same file has the same `file_id`. Other content has another `file_id`. So bytes
  of two different files can never end up in one file.
* **Never store or send** group numbers or peer ids. Tox gives them to somebody else
  later. Look them up from the keys each time, right before you call Tox
  (see section 8).

## 2. Basics

* Send every packet with `tox_group_send_custom_private_packet()`.
  Receive them with `tox_callback_group_custom_private_packet()`.
* **Byte 0 is the packet id.** It tells you how to read the rest.
* **All numbers are little-endian** (lowest byte first):
  `1000` = `0x3E8` as u32 is `E8 03 00 00`.
* `u8`, `u32`, `u64` are unsigned numbers of 1, 4, 8 bytes.
* *Lossless* packets arrive, in order, while the connection lasts. *Lossy* packets can
  get lost, arrive twice or in the wrong order.
* `position` is always a **byte position in the file**. It is a multiple of 1224, or it
  is the file size.

| constant | value | meaning |
|---|---|---|
| `HEADER_SIZE` | 129 | packet id + transfer key |
| `CHUNK_SIZE` | 1224 | file bytes in one DATA packet |
| `MAX_WINDOW` | 32 | most chunks on the way at once |
| `FILENAME_SIZE` | 255 | the filename field always has exactly this size |
| `MAX_TRANSFERS` | 64 | open transfers with one peer. More offers: send INIT_DENY. |

Why 1224:

```text
   1372   MAX_GC_PACKET_CHUNK_SIZE, the biggest lossy packet Tox can send
 -  129   packet id and transfer key
 -    8   position
 -   11   safety
 = 1224   file bytes
```

## 3. All packets

| id | name | sent by | channel | total bytes | after the 129 byte header |
|---|---|---|---|---|---|
| `0xC0` | REQUEST | receiver | lossless | 129 | nothing |
| `0xC1` | INIT | sender | lossless | 396 | `kind` u32, `file_size` u64, `filename` 255 |
| `0xC2` | INIT_ACK | receiver | lossless | 137 | `position` u64 |
| `0xC3` | DATA | sender | **lossy** | 138 to 1361 | `position` u64, 1 to 1224 file bytes |
| `0xC4` | DATA_ACK | receiver | **lossy** (*) | 141 | `position` u64, `chunk_bits` u32 |
| `0xC5` | INIT_DENY | receiver | lossless | 129 | nothing |
| `0xC6` | STOP | both | lossless | 130 | `reason` u8 |

(*) The last DATA_ACK, with `position` = `file_size`, is sent **lossless**.

`kind` is the type of file, for example 0 = file, 1 = avatar. It is only a hint for the
app. It never identifies a transfer.

### The header (all packets)

```text
 byte  0      1                33                65                97               129
      +------+----------------+-----------------+-----------------+----------------+
      |  id  | group_id (32)  | sender_key (32) | receiver_key(32)| file_id (32)   | ...
      +------+----------------+-----------------+-----------------+----------------+
```

REQUEST and INIT_DENY are only this header.

### What follows after the header

The example is a file of 5000 bytes with the name `cat.jpg`.

```text
 INIT         129              133                       141                      396
             +----------------+-------------------------+------------------------+
             | kind (u32)     | file_size (u64)         | filename (255 bytes)   |
             +----------------+-------------------------+------------------------+
 hex           00 00 00 00      88 13 00 00 00 00 00 00   63 61 74 2E 6A 70 67 00 ... 00

 INIT_ACK     129                       137
             +-------------------------+
             | position (u64)          |   "I have all bytes before this position"
             +-------------------------+
 hex           90 09 00 00 00 00 00 00     start at byte 2448

 DATA         129                       137
             +-------------------------+-------------------------------+
             | position (u64)          | file bytes (1..1224)          |
             +-------------------------+-------------------------------+
 hex           90 09 00 00 00 00 00 00   ... 1224 bytes, file bytes 2448 to 3671

 DATA_ACK     129                       137              141
             +-------------------------+----------------+
             | position (u64)          | chunk_bits(u32)|
             +-------------------------+----------------+
 hex           90 09 00 00 00 00 00 00   02 00 00 00      see below

 STOP         129      130
             +--------+
             | reason |
             +--------+
```

How a file is cut into chunks:

```text
 file (5000 bytes)
 +---------------+---------------+---------------+---------------+-----+
 | 0..1223       | 1224..2447    | 2448..3671    | 3672..4895    | ... | 4896..4999
 +---------------+---------------+---------------+---------------+-----+
   position 0      1224            2448            3672            4896

 size of a chunk = 1224, only the last one can be smaller (here 104)
```

How to read a DATA_ACK. `position` says: I have **everything before** it. Bit `i` of
`chunk_bits` says: I **also** have the chunk at `position + i * 1224`:

```text
 position = 2448, chunk_bits = 2 (binary ...0010)

 chunk at   0     1224   2448   3672   4896
           have   have   LOST   have   not here yet
                         bit 0  bit 1  bit 2
                           0      1      0
```

Every DATA_ACK tells the whole situation, so it does not matter if some get lost. Bit 0
is always 0, because the chunk at `position` is the first one that is missing.

| STOP `reason` | meaning |
|---|---|
| 0 | the user stopped it |
| 1 | I do not have this file (answer to REQUEST) |
| 2 | the hash or the file size is wrong |
| 3 | too old, nothing happened for 7 days |
| 4 to 127 | reserved, treat like 0 |
| 128 to 255 | for your app |

### The filename field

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
  **256** bytes first and put a null byte at the end (see section 8).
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

## 4. When you get a packet

Do these checks first, in this order. If one fails, **ignore the packet**:

```text
 1. The length is exactly right for this packet id (see the table in section 3).
 2. group_id is the id of the group in which the packet arrived.
 3. One of sender_key / receiver_key is your own key in this group, and
    the other one is the key of the peer that sent this packet. Ask Tox for both.
 4. The peer has the right role:
       REQUEST, INIT_ACK, DATA_ACK, INIT_DENY  must come from receiver_key
       INIT, DATA                              must come from sender_key
       STOP                                    from any of the two
 5. You know this transfer key. Only REQUEST and INIT may have a new one.
```

Check 3 makes it impossible for another group member to disturb a transfer: Tox has
already proven which peer sent the packet, and it must be one of the two in the key.

Other things to check:

* INIT_ACK and DATA_ACK: `position` is not bigger than `file_size`, and it is a multiple
  of 1224 or equal to `file_size`. If not, ignore the packet.
* The other side picked the **filename**. Before you save a file with it, remove
  `/`, `\`, `..` and control characters (bytes below 32, and 127).

## 5. The sender

```text
            send INIT
                |
                v
          +-----------+   INIT_ACK position    +-----------+
          |  OFFERED  |----------------------->|  SENDING  |
          +-----------+                        +-----------+
                ^                                    |
                |     peer is away, or               |
                +------------------------------------+
                      30 s without progress

 In both states:
   INIT_ACK or DATA_ACK with position = file_size ---> end: complete
   INIT_DENY                                      ---> end: denied
   STOP sent or received                          ---> end: stopped
   7 days without progress                        ---> end: too old (send STOP 3)
```

"Away" is the same as "not started yet": the sender simply offers the file again, and the
receiver answers where to go on.

**INIT_ACK arrives** (not with `file_size`): go to SENDING and start at its `position`:
`acked` = `next` = `position`, empty the list of un-acked chunks, `window` = 2,
`rto` = 1000 ms, no `srtt`. Do this in SENDING too. The position may be smaller than
before, if the receiver has lost data.

**REQUEST arrives:**

| you know this transfer key? | do this |
|---|---|
| yes | go to OFFERED and send INIT |
| yes, but it is STOPPED | send STOP, see section 7 |
| no, but you have the file and want to send it | start a new transfer: OFFERED, send INIT |
| no | send STOP with reason 1 |

**DATA_ACK arrives** (only in SENDING). If `position` is smaller than `acked` or bigger
than `next`, ignore it. Otherwise:

```text
 1. remove from the list: all chunks before position, and all chunks with their bit set
 2. acked = position
 3. for each removed chunk that was sent only once:
        rtt  = now - time sent, limited to 1 .. 2000 ms
        srtt = rtt                         (first time)
        srtt = 0.875 * srtt + 0.125 * rtt  (later)
        rto  = 2.5 * srtt, limited to 250 .. 7500 ms
 4. after every `window` removed chunks: window = min(window + 1, 32)
```

**Every 10 to 50 ms**, for each transfer:

```text
 peer is away (see section 7)?
     state = OFFERED, send nothing

 OFFERED:
     the peer just came back, or 20 s since the last INIT?  -> send INIT

 SENDING:
     30 s without progress?  -> state = OFFERED, send INIT

     is any un-acked chunk older than rto?
         send all these chunks again, remember the new time
         window = max(window / 2, 2)          (only once, not for each chunk)

     while next < file_size
       and number of un-acked chunks < window
       and next - acked < 32 * 1224:
         send the chunk at next, add it to the list, next = next + size of the chunk
```

Progress means that `acked` got bigger. For the 7 day limit it must get bigger than it
**ever** was. Otherwise a bad peer could start from 0 again and again, forever.

## 6. The receiver

```text
   got INIT                      want a file: send REQUEST
      |                                     |
      v                                     v
 +----------+  app: yes, send INIT_ACK  +-----------+  got INIT,    +-----------+
 | DECIDING |-------------------+       | REQUESTED |-------------->| RECEIVING |
 +----------+                   |       +-----------+ send INIT_ACK +-----------+
      | app: no                 |                                         ^  |
      v                         +-----------------------------------------+  | all bytes
   send INIT_DENY                                                            | are here
   end: denied                                                               v
                                        +------+   hash correct        +----------+
              forget after 10 min <-----| DONE |<----------------------| CHECKING |
                                        +------+   send DATA_ACK       +----------+
                                                   position=file_size        | hash wrong
                                                                             v
 In all states before DONE:                                         delete the bytes,
   STOP sent or received    ---> end: stopped                       send STOP 2,
   7 days without progress  ---> end: too old (send STOP 3)         end: wrong file

 How to stop: see section 7.
```

The app may take **as long as it wants** to say yes or no, so you can ask the user.

**INIT arrives:**

| your state | do this |
|---|---|
| unknown transfer key | DECIDING, ask the app |
| DECIDING or CHECKING | ignore it |
| REQUESTED | the app wanted it: go to RECEIVING, send INIT_ACK (if it is not too big for you) |
| RECEIVING | send INIT_ACK with your `position`. **This is the resume.** |
| DONE | send INIT_ACK with `position` = `file_size` |
| STOPPED | send STOP, see section 7 |

If you know the transfer but the `file_size` is different, one of you has a broken file:
send STOP 2 and end it.

**DATA arrives:**

```text
 DONE                                     -> send DATA_ACK with file_size, stop here
 not RECEIVING                            -> ignore
 position is not a multiple of 1224       -> ignore
 position >= file_size                    -> ignore
 size is not min(1224, file_size - position)  -> ignore
 position >= my position + 32 * 1224      -> ignore

 position >= my position, and not there yet?
     keep the chunk
     while the chunk at my position is here:
         write it into the file, my position = my position + size of the chunk

 my position == file_size?
     yes -> CHECKING: compare the SHA-256 of the file with file_id
     no  -> send DATA_ACK with my position and the bits
```

You need at most 32 buffers: the chunk goes into buffer `(position / 1224) % 32`.

* **Empty file** (`file_size` = 0): go from "app: yes" directly to CHECKING, no DATA comes.
* **You already have this file?** The app can compare `file_id` with its files. Then say
  yes and answer INIT_ACK with `position` = `file_size`. Nothing is sent twice.

**Every 10 to 50 ms:** in REQUESTED, or in RECEIVING without progress, send REQUEST every
60 s while the peer is there. This repairs the case that the sender has forgotten the
transfer. It answers with INIT or with STOP, so you never wait for nothing.

## 7. Going away and coming back

A peer is **there** if all of these are true. Check it every time, it costs nothing:

```text
 tox_group_by_chat_id(group_id)                 finds the group
 tox_group_self_get_public_key()                is your own key from the transfer key
 tox_group_peer_by_public_key()                 finds the other key
 tox_group_peer_get_connection_status()         is not TOX_CONNECTION_NONE
```

Otherwise the peer is **away**. It does not matter who left, or why. A transfer does
**not** end because of this. Both sides keep it, and the same 3 steps start it again:

```text
 1. the sender sees the peer again     -> sends INIT
 2. the receiver knows the transfer    -> answers INIT_ACK with its position
 3. the sender continues from there
```

**Which way of leaving can resume?** The keys must be the same as before:

| what happened | own key after coming back | resume? |
|---|---|---|
| connection lost, timeout | same | **yes** |
| app closed and started again, with the Tox savedata | same | **yes**, if you saved the transfers |
| `tox_group_disconnect()`, then `tox_group_reconnect()` | same | **yes** |
| `tox_group_leave()`, then joined again | **new** (Tox deletes the old one) | **no** |
| another group, or another peer | different | no |

After `tox_group_leave()` the peer is a stranger for Tox and for you. End all transfers
of this group yourself when your app calls it, and send STOP before. If the group or your
own key from the transfer key does not exist any more, end the transfer: it can never
come back.

### Stopping

When your app stops a transfer, or the user says "no", do not forget it at once. Keep the
transfer key in the state STOPPED:

```text
 peer is there:   send STOP (or INIT_DENY for "no"), forget the transfer after 10 s
 peer is away:    wait until it is there, then send STOP, forget it after 10 s

 INIT or REQUEST arrives in STOPPED:   answer with STOP, start the 10 s again
 anything else arrives in STOPPED:     ignore it
```

Why the 10 s? Your STOP and an INIT from the other side can cross on the way. If you had
forgotten the transfer, this INIT would look like a new offer, and the user would be asked
again. When your **own** app sends or requests the same file again, this replaces STOPPED.

When you **receive** STOP or INIT_DENY, you can forget the transfer at once.

### Saving

Save this on disk for each transfer, so it survives a restart of the app:

| value | why |
|---|---|
| the 128 byte transfer key | finds the group, both peers and the file |
| `file_size`, `kind`, `filename` | the sender needs them for INIT |
| the state, and where the file is on your disk | |
| receiver: `position` | where to go on |
| time of the last progress (unix time) | for the 7 day limit |

* Receiver: write the file bytes to disk **first**, then save `position`. If the app
  crashes between, you only get some bytes again. The other order would leave a hole.
* Saving every few seconds is enough. After a start, SENDING becomes OFFERED and CHECKING
  is done again. DONE does not need to be saved.
* Sender: the file could have changed on your disk. Before you go on after a restart,
  check that size and change time are the same, or compute the hash again. If the file is
  different, send STOP 2.
* Receiver: use one unfinished file per transfer key. Rename it only in DONE.

## 8. Code to start with

```c
typedef struct Transfer_Key
{
    uint8_t group_id[32];
    uint8_t sender_key[32];     /* has the file */
    uint8_t receiver_key[32];   /* gets the file */
    uint8_t file_id[32];        /* SHA-256 of the file */
} Transfer_Key;

static bool same_transfer(const Transfer_Key *a, const Transfer_Key *b)
{
    return memcmp(a->group_id, b->group_id, 32) == 0
           && memcmp(a->sender_key, b->sender_key, 32) == 0
           && memcmp(a->receiver_key, b->receiver_key, 32) == 0
           && memcmp(a->file_id, b->file_id, 32) == 0;
}

/* Writes the 129 byte header that every packet starts with. */
static void write_header(uint8_t *out, uint8_t packet_id, const Transfer_Key *key)
{
    out[0] = packet_id;
    memcpy(out + 1, key->group_id, 32);
    memcpy(out + 33, key->sender_key, 32);
    memcpy(out + 65, key->receiver_key, 32);
    memcpy(out + 97, key->file_id, 32);
}

/* The other direction. Check first that the packet has at least 129 bytes. */
static void read_header(const uint8_t *data, Transfer_Key *key)
{
    memcpy(key->group_id, data + 1, 32);
    memcpy(key->sender_key, data + 33, 32);
    memcpy(key->receiver_key, data + 65, 32);
    memcpy(key->file_id, data + 97, 32);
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

Check 1 from section 4, the packet length:

```c
static bool length_is_ok(uint8_t packet_id, size_t length)
{
    switch (packet_id)
    {
        case 0xC0:                  /* REQUEST */
        case 0xC5:                  /* INIT_DENY */
        {
            return length == 129;
        }

        case 0xC1:                  /* INIT */
        {
            return length == 396;
        }

        case 0xC2:                  /* INIT_ACK */
        {
            return length == 137;
        }

        case 0xC3:                  /* DATA */
        {
            return length >= 138 && length <= 1361;
        }

        case 0xC4:                  /* DATA_ACK */
        {
            return length == 141;
        }

        case 0xC6:                  /* STOP */
        {
            return length == 130;
        }

        default:
        {
            return false;           /* not our packet */
        }
    }
}
```

Checks 2 to 4. `from_group_id` and `from_key` belong to the group and the peer from the Tox
callback, `own_key` is your key in this group. Get all three from Tox:

```c
static bool key_is_ok(uint8_t packet_id, const Transfer_Key *key, const uint8_t *from_group_id,
                      const uint8_t *from_key, const uint8_t *own_key)
{
    bool from_sender = memcmp(key->sender_key, from_key, 32) == 0
                       && memcmp(key->receiver_key, own_key, 32) == 0;
    bool from_receiver = memcmp(key->receiver_key, from_key, 32) == 0
                         && memcmp(key->sender_key, own_key, 32) == 0;

    if (memcmp(key->group_id, from_group_id, 32) != 0)
    {
        return false;
    }

    if (packet_id == 0xC6)                          /* STOP: both may send it */
    {
        return from_sender || from_receiver;
    }

    if (packet_id == 0xC1 || packet_id == 0xC3)     /* INIT, DATA */
    {
        return from_sender;
    }

    return from_receiver;
}
```

Find the peer for a transfer. Returns `false` if the peer is away. `other_key` is the key
in the transfer key that is not your own:

```c
static bool find_peer(const Tox *tox, const Transfer_Key *key, const uint8_t *own_key,
                      const uint8_t *other_key, uint32_t *group_number, uint32_t *peer_id)
{
    Tox_Err_Group_State_Queries group_error;
    *group_number = tox_group_by_chat_id(tox, key->group_id, &group_error);

    if (group_error != TOX_ERR_GROUP_STATE_QUERIES_OK)
    {
        return false;
    }

    uint8_t my_key[32];
    Tox_Err_Group_Self_Query self_error;

    if (!tox_group_self_get_public_key(tox, *group_number, my_key, &self_error)
        || memcmp(my_key, own_key, 32) != 0)
    {
        return false;
    }

    Tox_Err_Group_Peer_Query peer_error;
    *peer_id = tox_group_peer_by_public_key(tox, *group_number, other_key, &peer_error);

    if (peer_error != TOX_ERR_GROUP_PEER_QUERY_OK)
    {
        return false;
    }

    Tox_Connection connection =
        tox_group_peer_get_connection_status(tox, *group_number, *peer_id, &peer_error);

    return peer_error == TOX_ERR_GROUP_PEER_QUERY_OK && connection != TOX_CONNECTION_NONE;
}
```

Read the filename field of an INIT packet. `field` is byte 141 of the packet, `name` needs
room for 256 bytes. Returns the length of the name, 0 means no name:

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

**Hash of a big file:** use `crypto_hash_sha256_init()`, `_update()` and `_final()` from
libsodium, so you do not need the whole file in memory.

**Use whole milliseconds** (`uint64_t`, monotonic clock) for all short times. A `float`
gets too coarse after some days, and then your timers stop. Use unix time only for the
7 day limit.

## 9. Why nothing can get mixed up

| what could go wrong | why it can not happen |
|---|---|
| both peers send each other the same file | `sender_key` and `receiver_key` are swapped: two different transfer keys |
| an old packet arrives late | it names its file and its position, so the bytes are still right |
| a group number or peer id is used by somebody else now | they are never stored or sent |
| another group member sends packets for your transfer | check 3: the peer is not in the key |
| the sender comes back with other content | other content has another `file_id` |
| the peer sends more than `file_size` | such a DATA packet is ignored |
| the file is damaged, or the peer lies about the `file_id` | the hash at the end is wrong |
| a transfer never ends | 7 days without progress end it |

## 10. Limits and other clients

* **Observers** in a group cannot send private packets. They can neither send nor receive
  files. Check the role before you start.
* Each transfer goes to one peer. For 10 peers, start 10 transfers.
* `file_size` can be any u64. Set a limit in your app, and check the free space on your
  disk before you say yes.
* The transfer key costs 128 bytes in each packet, about 9 percent of the data.
* The bigger chunks need a toxcore with `MAX_GC_PACKET_CHUNK_SIZE` 1372. Other versions of
  toxcore can have 500.
* Version 1 of ngcft used the ids `0x88`, `0x8A` to `0x8C` and `0xB0` to `0xB2`. It cannot
  exchange files with version 2. Both ignore the packets of the other one.
* Do not use `0x88` to `0x91`, `0xA0` or `0xA6` for new packets. They belong to
  [tox_ngc_ft1](https://github.com/Green-Sky/tox_ngc_ft1) and
  [solanaceae_ngc_ft1](https://github.com/Green-Sky/solanaceae_ngc_ft1).
