# ngcft wire protocol, version 2

> **Status: implemented** in `ngcft/ngcft.c`. Version 1 is described in the older versions of
> this file in git. It can not talk to version 2.

Send a file from one peer to **one** other peer in a Tox NGC group. If one of them
goes away and comes back within 5 minutes, the transfer **continues where it stopped**.
Nothing is saved on disk: when the Tox client restarts, all its transfers are gone.

This page is all you need to write a compatible client.

```text
   SENDER (has the file)                         RECEIVER (gets the file)
     |                                               |
     |<------------- REQUEST (optional) -------------|  "please send me this file"
     |                                               |
     |-------------- INIT -------------------------->|  "I offer you this file"
     |<------------- INIT_ACK position 0 ------------|  "yes, start at byte 0"
     |                                               |  (or END: "no")
     |-------------- DATA position 0 --------------->|
     |-------------- DATA position 1336 ------------>|
     |<------------- DATA_ACK -----------------------|
     |                                               |
     |      X  one side leaves, and comes back  X    |
     |                                               |
     |-------------- RESUME ------------------------>|  "do you still know this transfer?"
     |<------------- INIT_ACK position 2672 ---------|  "go on at byte 2672"
     |-------------- DATA position 2672 ------------>|
     |                     ...                       |
     |<------------- END(COMPLETE) ------------------|  "I have all bytes"
     |-------------- END_ACK ----------------------->|  "ok, I know"

   Either side can send END at any time to cancel.
```

## 1. The transfer key

There are **no transfer numbers**. A transfer is identified by these 4 values, 128
bytes together. Both sides store them, and they are in every packet. Only DATA and DATA_ACK
contain a short fingerprint of them instead.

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
| `file_id` | 32 bytes that **your app** gives to ngcft. See below. |

* `sender_key` is always the peer that **has the file**, in all packets and in both
  directions. It does not mean "who sent this packet". So both peers store exactly
  the same 128 bytes, and the direction is always clear.
* Two transfers are the same only if **all 128 bytes** are equal (`memcmp`).
* **Never store or send** group numbers or peer ids. Tox gives them to somebody else
  later. Look them up from the keys each time, right before you call Tox
  (see section 8).

### The file_id

`file_id` is a unique 32 byte value for a file. The app that uses ngcft (the caller) must make
it. **ngcft only copies and compares it.** It does not calculate it, and it does not check if
it fits to the file.

The app can make it in any way it likes. It does not have to read the whole file. For example:

```text
 32 random bytes, and remember them together with the file
 or a hash of: file path + file size + time of the last change
```

Rules for the app:

* Two different files must never have the same `file_id`.
* If the content of a file changes, it needs a new `file_id`.
* Do not change a file while you send it.
* To send a REQUEST, the receiver must already know the `file_id`, for example from an earlier
  offer that it did not accept in time.

ngcft cannot notice if the app breaks these rules, and the other side could get a wrong file.

### The fingerprint

DATA and DATA_ACK are sent very often, so the 128 bytes would be a lot of overhead. These two
packets contain a **fingerprint** of 16 bytes instead:

```text
 128 bytes: group_id | sender_key | receiver_key | file_id      (always in this order)
                |
                v
        SHA-256, with tox_hash()  ---->  32 bytes  ---->  use only the first 16 bytes
```

* If a single bit in one of the 4 IDs is different, the fingerprint is different.
* Both sides calculate it themselves, once for each transfer, and keep it in memory.
* It is a hash of the 128 bytes, **not** of the file. That costs almost no CPU.

**The fingerprint alone is not enough.** Other members of the group could calculate it too. So
the receiver of a DATA or DATA_ACK packet must **always do both checks**:

| check | it stops |
|---|---|
| the group, the peer and your own key, as **Tox** reports them, are the ones in the stored transfer key | wrong group, wrong peer, forged packets |
| the **fingerprint** is the one of the stored transfer key | wrong file, and packets that were sent to the wrong place |

`find_data_transfer()` in section 8 does both in one function, so nobody can forget one.

**The app never sees the fingerprint.** ngcft calculates it, sends it and checks it. The app
only gives full IDs to ngcft, and only gets full IDs back. See section 12.

## 2. Basics

* Send every packet with `tox_group_send_custom_private_packet()`.
  Receive them with `tox_callback_group_custom_private_packet()`.
* **Byte 0 is the packet id.** It tells you how to read the rest.
* **All numbers are little-endian** (lowest byte first):
  `1000` = `0x3E8` as u32 is `E8 03 00 00`.
* `u8`, `u32`, `u64` are unsigned numbers of 1, 4, 8 bytes.
* *Lossless* packets arrive, in order, while the connection lasts. *Lossy* packets can
  get lost, arrive twice or in the wrong order.
* `position` is always a **byte position in the file**. It is a multiple of 1336, or it
  is the file size.

| constant | value | meaning |
|---|---|---|
| `HEADER_SIZE` | 129 | packet id + transfer key |
| `DATA_HEADER_SIZE` | 17 | packet id + fingerprint, only in DATA and DATA_ACK |
| `CHUNK_SIZE` | 1336 | file bytes in one DATA packet |
| `MAX_WINDOW` | 32 | most chunks on the way at once |
| `FILENAME_SIZE` | 255 | the filename field always has exactly this size |
| `MAX_TRANSFERS` | 64 | transfers with one peer, also the ended ones that you still remember. More offers: send END(NOT_WANTED). More requests: END(NO_FILE). |
| `PROTOCOL_VERSION` | 2 | the newest version that you speak |
| `PROTOCOL_VERSION_MIN` | 2 | the oldest version that you speak |
| `TIME_LIMIT` | 5 minutes | no progress for this time: the transfer ends |
| `KEEP_ENDED` | 6 minutes | how long you remember an ended transfer at most |

Why 1336:

```text
   1372   MAX_GC_PACKET_CHUNK_SIZE, the biggest lossy packet Tox can send
 -   17   packet id and fingerprint
 -    8   position
 -   11   safety
 = 1336   file bytes
```

## 3. All packets

| id | name | sent by | channel | total bytes | after the header |
|---|---|---|---|---|---|
| `0xC0` | REQUEST | receiver | lossless | 130 (*) | `version` u8 |
| `0xC1` | INIT | sender | lossless | 397 (*) | `version` u8, `kind` u32, `file_size` u64, `filename` 255 |
| `0xC2` | INIT_ACK | receiver | lossless | 138 (*) | `version` u8, `position` u64 |
| `0xC3` | DATA | sender | **lossy** | 26 to 1361 | `position` u64, 1 to 1336 file bytes |
| `0xC4` | DATA_ACK | receiver | **lossy** | 29 | `position` u64, `chunk_bits` u32 |
| `0xC5` | END_ACK | both | lossless | 129 | nothing |
| `0xC6` | END | both | lossless | 130 | `reason` u8 |
| `0xC7` | RESUME | both | lossless | 129 | nothing |

(*) These 3 packets can be longer, if a newer version has added something at the end. Accept up to
1372 bytes, and ignore the bytes that you do not know. All other packets have exactly this size.

**Every** transfer ends with END, also when it was successful. The other side always answers
with END_ACK. `END(TIMEOUT)` in this text means: an END packet with `reason` =
`END_REASON_TIMEOUT`. The names are in the enum `End_Reason` below.

Section 13 has a table for each packet with every single byte.

`kind` is the type of file, for example 0 = file, 1 = avatar. It is only a hint for the
app. It never identifies a transfer.

### The header

```text
 byte  0      1                33                65                97               129
      +------+----------------+-----------------+-----------------+----------------+
      |  id  | group_id (32)  | sender_key (32) | receiver_key(32)| file_id (32)   | ...
      +------+----------------+-----------------+-----------------+----------------+
```

END_ACK and RESUME are only this header. DATA and DATA_ACK have a shorter one:

```text
 byte  0      1                  17
      +------+------------------+
      |  id  | fingerprint (16) | ...
      +------+------------------+
```

### What follows after the header

The example is a file of 5000 bytes with the name `cat.jpg`.

```text
 REQUEST      129       130
             +---------+
             | version |
             +---------+
 hex           02

 INIT         129       130              134                       142                  397
             +---------+----------------+-------------------------+----------------------+
             | version | kind (u32)     | file_size (u64)         | filename (255 bytes) |
             +---------+----------------+-------------------------+----------------------+
 hex           02        00 00 00 00      88 13 00 00 00 00 00 00   63 61 74 2E 6A 70 67 00 ...

 INIT_ACK     129       130                       138
             +---------+-------------------------+
             | version | position (u64)          |   "I have all bytes before this position"
             +---------+-------------------------+
 hex           02        70 0A 00 00 00 00 00 00     start at byte 2672

 DATA         17                        25
             +-------------------------+-------------------------------+
             | position (u64)          | file bytes (1..1336)          |
             +-------------------------+-------------------------------+
 hex           70 0A 00 00 00 00 00 00   ... 1336 bytes, file bytes 2672 to 4007

 DATA_ACK     17                        25               29
             +-------------------------+----------------+
             | position (u64)          | chunk_bits(u32)|
             +-------------------------+----------------+
 hex           38 05 00 00 00 00 00 00   02 00 00 00      see below

 END          129      130
             +--------+
             | reason |
             +--------+
```

How a file is cut into chunks:

```text
 file (5000 bytes)
 +---------------+---------------+---------------+-----------+
 | 0..1335       | 1336..2671    | 2672..4007    | 4008..4999|
 +---------------+---------------+---------------+-----------+
   position 0      1336            2672            4008

 size of a chunk = 1336, only the last one can be smaller (here 992)
```

How to read a DATA_ACK. `position` says: I have **everything before** it. Bit `i` of
`chunk_bits` says: I **also** have the chunk at `position + i * 1336`:

```text
 position = 1336, chunk_bits = 2 (binary ...010)

 chunk at   0      1336   2672   4008
           have    LOST   have   not here yet
                   bit 0  bit 1  bit 2
                     0      1      0
```

Every DATA_ACK tells the whole situation, so it does not matter if some get lost. Bit 0
is always 0, because the chunk at `position` is the first one that is missing.

The `reason` byte of END. Always use the names, never the numbers:

```c
/* The values go over the network. Never change them, only add new ones. */
typedef enum End_Reason
{
    END_REASON_COMPLETE = 0,           /* I have all bytes. Only the receiver may say this. */
    END_REASON_STOPPED = 1,            /* the user stopped it */
    END_REASON_NOT_WANTED = 2,         /* the user does not want this file */
    END_REASON_NO_FILE = 3,            /* I do not have this file, or can not read it any more */
    END_REASON_FILE_CHANGED = 4,       /* not the same file as before (other size or filename) */
    END_REASON_TIMEOUT = 5,            /* no progress for 5 minutes */
    END_REASON_UNKNOWN_TRANSFER = 6,   /* I do not know it (my client was restarted) */
    END_REASON_WRONG_VERSION = 7,      /* we have no common protocol version */

    /* 8 to 127 are reserved: treat them like END_REASON_STOPPED.
     * ngcft uses 8 (NOT_IN_GROUP) and 9 (OBSERVER) only for its own app, and
     * sends END_REASON_STOPPED instead. */

    END_REASON_APP_FIRST = 128,        /* 128 to 255 are free for your app */
    END_REASON_APP_LAST = 255
} End_Reason;
```

### The version

Both sides agree on a version once, when the transfer starts:

```text
 SENDER                                              RECEIVER
   |--- INIT      "I speak up to version 4" ----------->|   speaks up to version 2
   |<-- INIT_ACK  "then we use version 2" --------------|   takes the lower one
   |--- DATA in the format of version 2 --------------->|
```

| packet | `version` is |
|---|---|
| REQUEST, INIT | the **newest** version that you speak (`PROTOCOL_VERSION`) |
| INIT_ACK | the version that **both** use for this transfer |

```text
 INIT arrives:      version = the lower one of: version in the packet, PROTOCOL_VERSION
                    version < PROTOCOL_VERSION_MIN?    -> END(WRONG_VERSION), do not ask the user
                    otherwise                          -> remember it, put it into every INIT_ACK

 INIT_ACK arrives:  version < PROTOCOL_VERSION_MIN, or
                    version > PROTOCOL_VERSION?        -> END(WRONG_VERSION)
                    otherwise                          -> use it for this transfer

 REQUEST arrives:   version < PROTOCOL_VERSION_MIN?    -> END(WRONG_VERSION)
```

Today there is only version 2. So if both speak it, `version` is always 2. But do these checks
from the beginning. A client that does not have them can never work together with newer ones.

**Rules for all future versions.** They make sure that old and new clients always understand
each other well enough to start or to end a transfer:

* The packet id and the transfer key (bytes 0 to 128) never change.
* A client must speak **every** version from `PROTOCOL_VERSION_MIN` to `PROTOCOL_VERSION`, without
  a gap.
* In REQUEST, INIT and INIT_ACK, the version is always byte 129. The fields that exist today stay
  where they are. New fields are only added at the end.
* END, END_ACK and RESUME never change.
* DATA and DATA_ACK can change. They are only sent after both sides have agreed on a version.
* The app does not see the version. It only gets `END_REASON_WRONG_VERSION`, so it can tell the
  user that one of the two clients is too old.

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
 1. The length is right for this packet id (see the table in section 3).
 2. group_id is the id of the group in which the packet arrived.
 3. One of sender_key / receiver_key is your own key in this group, and
    the other one is the key of the peer that sent this packet. Ask Tox for both.
 4. The peer has the right role:
       REQUEST, INIT_ACK, DATA_ACK    must come from receiver_key
       INIT, DATA                     must come from sender_key
       END, END_ACK, RESUME           from any of the two
 5. You know this transfer key. If not:
       REQUEST, INIT                  can start a new transfer
       RESUME, INIT_ACK               answer with END(UNKNOWN_TRANSFER)
       END                            answer with END_ACK
       DATA, DATA_ACK, END_ACK        ignore

 DATA and DATA_ACK do not contain the transfer key. Look for a transfer in your memory for
 which the checks 2, 3 and 4 are true, AND which has the fingerprint of the packet.
 There is none?  -> ignore the packet
```

Check 3 makes it impossible for another group member to disturb a transfer: Tox has
already proven which peer sent the packet, and it must be one of the two in the key.

Other things to check:

* INIT_ACK and DATA_ACK: `position` is not bigger than `file_size`, and it is a multiple
  of 1336 or equal to `file_size`. If not, ignore the packet.
* The other side picked the **filename**. Before you save a file with it, remove
  `/`, `\`, `..` and control characters (bytes below 32, and 127).

## 5. The sender

```text
   send INIT
       |
       v
 +-----------+  INIT_ACK position  +-----------+   peer is away, or     +-----------+
 |  OFFERED  |-------------------->|  SENDING  |----------------------->|  PAUSED   |
 +-----------+                     +-----------+  30 s without progress +-----------+
                                         ^                                    |
                                         |     INIT_ACK position              |
                                         +------------------------------------+
                                                                     (send RESUME)
 In all states:
   got END                         ---> end, the reason tells why
   the user stops it               ---> end with END(STOPPED)
   the file can not be read        ---> end with END(NO_FILE)
   5 minutes without progress      ---> end with END(TIMEOUT)

 How to end a transfer: see section 7.
```

**INIT** means "I offer you a file", and the receiver asks its user. **RESUME** means "let us
go on". It never asks the user. Use INIT only until the first INIT_ACK came, and RESUME
after that. **INIT always starts at byte 0. Only RESUME continues in the middle.**

**INIT_ACK arrives:** check the version (see section 3). Then go to SENDING and start at its `position`:
`acked` = `next` = `position`, empty the list of un-acked chunks, `window` = 2,
`rto` = 1000 ms, no `srtt`. Do this in SENDING too. If `position` is not valid (see section
4), ignore it. If the position is already `file_size`,
you have nothing to send: wait for END.

**RESUME arrives:** go to PAUSED and send RESUME back. The receiver answers with INIT_ACK. In
OFFERED ignore it.

**REQUEST arrives:** check the version (see section 3). Then:

| your state | do this |
|---|---|
| OFFERED | send INIT again |
| ENDED | send END again, see section 7 |
| SENDING or PAUSED | the receiver was restarted and wants the file again. Tell your app that the old transfer has ended, and go on like with an unknown one. |
| unknown transfer key, you have the file and want to send it | start a new transfer: OFFERED, send INIT |
| unknown transfer key, anything else | send END(NO_FILE) |

**DATA_ACK arrives** (only in SENDING). If `position` is smaller than `acked`, or more than
32 * 1336 bigger than `acked`, ignore it. Otherwise:

```text
 0. if position > next: next = position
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
     SENDING becomes PAUSED, send nothing

 OFFERED:  send INIT,   and repeat it (see "Repeat" in section 7)
 PAUSED:   send RESUME, and repeat it

 SENDING:
     30 s without progress?  -> state = PAUSED

     is any un-acked chunk older than rto?
         send all these chunks again, remember the new time
         window = max(window / 2, 2)          (only once, not for each chunk)

     while next < file_size
       and number of un-acked chunks < window
       and next - acked < 32 * 1336:
         send the chunk at next, add it to the list, next = next + size of the chunk
```

**Why can `position` be bigger than `next`?** Both sides can send RESUME at the same time. Then
INIT_ACK comes twice, and the second one sets you back. But the receiver already has some
chunks from before. Without step 0 you would ignore all its answers for 30 seconds.

Progress means that `acked` got bigger. For the 5 minute limit it must get bigger than it
**ever** was. Otherwise a bad peer could start from 0 again and again, forever.

The transfer is complete only when you get **END(COMPLETE)**.

## 6. The receiver

```text
   got INIT                      want a file: send REQUEST
      |                                     |
      v                                     v
 +----------+       got INIT            +-----------+
 | DECIDING |<--------------------------| REQUESTED |
 +----------+                           +-----------+
      |  |
      |  |  app: yes, send INIT_ACK     +-----------+  all bytes are here
      |  +----------------------------->| RECEIVING |---------------------> end with
      | app: no                         +-----------+                       END(COMPLETE)
      v
 end with END(NOT_WANTED)
 In all states:
   got END                     ---> end, the reason tells why
   the user stops it           ---> end with END(STOPPED)
   5 minutes without progress  ---> end with END(TIMEOUT)

 How to end a transfer: see section 7.
```

The app does not have to answer at once, so you can ask the user. But the offer ends after
5 minutes. Then close your dialog. If the user wants the file later, the app can send
REQUEST.

**Progress** means that your `position` got bigger. Nothing else counts, also not the "yes" of
the user. The 5 minutes start when the transfer starts.

**INIT arrives:** check the version (see section 3). Then:

| your state | do this |
|---|---|
| unknown transfer key | DECIDING, ask the app |
| DECIDING | ignore it |
| REQUESTED | DECIDING, ask the app. Now it knows the size and the name, and can still say no. |
| RECEIVING | **start again at 0**: `position` = 0, empty all buffers, send INIT_ACK with `position` 0 |
| ENDED | send END again, see section 7 |

Why start again at 0 in RECEIVING? The sender sends INIT only before it got your INIT_ACK. So
either the transfer has just started, and you lose almost nothing. Or the client of the
sender was restarted, and you can not be sure that it is still the same content. If you went on in the
middle, you could get one file made of two.

If you know the transfer but `file_size` or `filename` is different from before, end it with
END(FILE_CHANGED).

**RESUME arrives:**

| your state | do this |
|---|---|
| RECEIVING | send INIT_ACK with your `position`. **This is the resume.** |
| DECIDING or REQUESTED | ignore it |
| ENDED | send END again |
| unknown transfer key | your client was restarted: send END(UNKNOWN_TRANSFER). **Do not ask the user.** |

**DATA arrives:**

```text
 not RECEIVING                            -> ignore
 position is not a multiple of 1336       -> ignore
 position >= file_size                    -> ignore
 size is not min(1336, file_size - position)  -> ignore
 position >= my position + 32 * 1336      -> ignore

 position >= my position, and not there yet?
     keep the chunk
     while the chunk at my position is here:
         write it into the file
         my position = my position + size of the chunk

 remember: a DATA_ACK is needed

 my position == file_size?
     end with END(COMPLETE)
```

You need at most 32 buffers: the chunk goes into buffer `(position / 1336) % 32`.

* **Empty file** (`file_size` = 0): after "app: yes" end it with END(COMPLETE) at once, no DATA comes.
* **You already have this file?** If the app knows this `file_id`, it can say yes and end it
  with END(COMPLETE) at once. Nothing is sent twice.
* There is no check of the content at the end. Tox encrypts and checks every packet, so the
  bytes are exactly what the sender has sent.

**One DATA_ACK for many chunks.** Do not send a DATA_ACK for each DATA packet. Only remember
that one is needed, and send **one** in each round of your loop. It always describes the whole
situation, so nothing is lost, and it saves a lot of data. A chunk that you already have also
needs a DATA_ACK, because the last one could be lost.

**Every 10 to 50 ms:**

```text
 a DATA_ACK is needed?                   send one, with my position and the bits
 REQUESTED:                              send REQUEST, and repeat it
 RECEIVING, 30 s without progress:       send RESUME,  and repeat it
```

The RESUME finds out if the sender still knows the transfer. If its client was restarted, it
answers with END(UNKNOWN_TRANSFER), and you do not wait for nothing. For "repeat" see section 7.

## 7. Going away and coming back

A peer is **there** if all of these are true. Check it every time, it costs nothing:

```text
 tox_group_by_chat_id(group_id)                 finds the group
 tox_group_self_get_public_key()                is your own key from the transfer key
 tox_group_peer_by_public_key()                 finds the other key
 tox_group_peer_get_connection_status()         is not TOX_CONNECTION_NONE
```

Otherwise the peer is **away**. It does not matter who left, or why. A transfer does
**not** end at once because of this. Both sides keep it in memory for up to 5 minutes, and 3
steps start it again:

```text
 1. the sender sees the peer again     -> sends RESUME
 2. the receiver knows the transfer    -> answers INIT_ACK with its position
 3. the sender continues from there
```

**Tox can be wrong about this, above all with phones.** When a phone loses its network, or
the system freezes the app, the peer still looks like it is *there* for about 50 to 60
seconds. A frozen app does not notice anything at all. Packets that you send in this time
can be lost, also lossless ones, and Tox does not tell you. So the rule for everything in
this protocol is: **it is not done until the other side has answered.**

### Repeat

INIT, REQUEST, RESUME and END wait for an answer. Send them again until it comes:

```text
 send it now, then after 5 s, 10 s, 20 s, 30 s, 30 s, 30 s, ...
 peer is away: do not send

 start again with "now" and 5 s when:
     the peer was away and is there again
     your own loop did not run for more than 5 s      (your phone was asleep)
```

| you send | the answer is |
|---|---|
| INIT | INIT_ACK or END |
| REQUEST | INIT or END |
| RESUME | from the sender: INIT_ACK or END. From the receiver: RESUME or END |
| END | END_ACK |

While the user thinks about a "yes", INIT gets no answer. This is normal.

If Tox says that it could not send a packet, try it again in the next round.

### Which way of leaving can resume?

The keys must be the same as before:

| what happened | own key after coming back | resume? |
|---|---|---|
| connection lost, or phone asleep, less than 5 minutes | same | **yes** |
| `tox_group_disconnect()`, then `tox_group_reconnect()`, less than 5 minutes | same | **yes** |
| away for more than 5 minutes | same | **no**, both sides end it |
| the Tox client was restarted | same | **no**, its transfers are gone |
| `tox_group_leave()`, then joined again | **new** (Tox deletes the old one) | **no** |
| another group, or another peer | different | no |

After `tox_group_leave()` the peer is a stranger for Tox and for you. End all transfers
of this group yourself when your app calls it, and send END(STOPPED) before. If the group or your
own key from the transfer key does not exist any more, end the transfer: it can never
come back.

### When a client restarts

All transfers are only in memory, so a restarted client knows nothing. That is fine. The
other side finds out in one of these ways:

```text
 the restarted client comes back soon:
     the other side sends RESUME (after 30 s without progress at the latest)
     the restarted client does not know it     -> END(UNKNOWN_TRANSFER), the transfer ends

 the restarted client does not come back:
     5 minutes without progress                -> the transfer ends
```

Delete unfinished files of the last run when your client starts.

The user can send or request the same file again at any time. It starts again at byte 0.

### Ending a transfer

It does not matter why it ends: complete, stopped, not wanted, or an error. It is always the
same:

```text
 YOU end it                                  THE OTHER SIDE

 1. state = ENDED, with the reason
 2. send END, and repeat it       ------->   1. tell the app, forget the transfer
    until END_ACK comes           <-------   2. send END_ACK
 3. got END_ACK: forget it
```

* **Keep an ended transfer until END_ACK comes, or for 6 minutes.** Otherwise it would start
  again when the peer comes back: a stopped file would be sent anyway, or a finished file a
  second time.
* Why 6 minutes? The other side ends the transfer by itself after 5 minutes without
  progress. After 6 minutes nobody knows it any more, so nothing can start again. **Do not
  make this time shorter than the 5 minutes.**
* In ENDED, answer INIT, REQUEST and RESUME with END. Ignore everything else, except END and
  END_ACK.
* END for a transfer that you do not know: just answer with END_ACK. Your last END_ACK was
  lost.
* Both sides end it at the same time? Nothing special: both get END, both answer END_ACK.
* END(COMPLETE) that comes from the sender is wrong. Treat it like END(STOPPED).
* If your **own** app sends or requests the same file again, this replaces ENDED.
* The receiver has the complete file, but goes away before its END(COMPLETE) arrives, and does not
  come back in time: then the sender ends with "too old", although the file has arrived.
  This can not be avoided.

### The 5 minute limit

```text
 no progress for 5 minutes?   -> end with END(TIMEOUT)
```

It is the same on both sides, and it counts in **every** state, also when the peer is away.
So every transfer ends, whatever happens.

**The clock must also count while the phone sleeps.** Check the limit first when your app
wakes up, before you send anything:

| system | clock |
|---|---|
| Linux, Android | `clock_gettime(CLOCK_BOOTTIME)`. Not `CLOCK_MONOTONIC`, it stops while the phone sleeps. |
| iOS, macOS | `mach_continuous_time()` |
| Windows | `GetTickCount64()` |

## 8. Code to start with

`Transfer_Key` and all code in this section are for use **inside** of ngcft. The app never sees
them, see section 12.

```c
typedef struct Transfer_Key
{
    uint8_t group_id[32];
    uint8_t sender_key[32];     /* has the file */
    uint8_t receiver_key[32];   /* gets the file */
    uint8_t file_id[32];        /* made by the app */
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

/* The first 16 bytes of the SHA-256 of all 4 IDs. Only for use inside of ngcft. */
static void make_fingerprint(const Transfer_Key *key, uint8_t *fingerprint)
{
    uint8_t ids[128];
    memcpy(ids, key->group_id, 32);
    memcpy(ids + 32, key->sender_key, 32);
    memcpy(ids + 64, key->receiver_key, 32);
    memcpy(ids + 96, key->file_id, 32);

    uint8_t hash[TOX_HASH_LENGTH];
    tox_hash(hash, ids, sizeof(ids));
    memcpy(fingerprint, hash, 16);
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
        {
            return length >= 130 && length <= 1372;   /* can be longer in newer versions */
        }

        case 0xC1:                  /* INIT */
        {
            return length >= 397 && length <= 1372;   /* can be longer in newer versions */
        }

        case 0xC2:                  /* INIT_ACK */
        {
            return length >= 138 && length <= 1372;   /* can be longer in newer versions */
        }

        case 0xC5:                  /* END_ACK */
        case 0xC7:                  /* RESUME */
        {
            return length == 129;
        }

        case 0xC3:                  /* DATA */
        {
            return length >= 26 && length <= 1361;
        }

        case 0xC4:                  /* DATA_ACK */
        {
            return length == 29;
        }

        case 0xC6:                  /* END */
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

Agree on a version. The receiver calls `choose_version()` with the version in INIT, the sender
calls `version_is_ok()` with the version in INIT_ACK:

```c
#define PROTOCOL_VERSION      2   /* the newest version that I speak */
#define PROTOCOL_VERSION_MIN  2   /* the oldest version that I speak */

static bool version_is_ok(uint8_t version)
{
    return version >= PROTOCOL_VERSION_MIN && version <= PROTOCOL_VERSION;
}

/* Returns the version for this transfer, or 0 if there is no common version. */
static uint8_t choose_version(uint8_t peer_version)
{
    uint8_t version = PROTOCOL_VERSION;

    if (peer_version < version)
    {
        version = peer_version;
    }

    if (!version_is_ok(version))
    {
        return 0;
    }

    return version;
}
```

Send and read the `reason` byte of END. It comes directly after the header, at byte 129:

```c
/* Returns the packet length. "out" needs room for 130 bytes. */
static size_t build_end(uint8_t *out, const Transfer_Key *key, End_Reason reason)
{
    write_header(out, 0xC6, key);
    out[129] = (uint8_t)reason;
    return 130;
}

/* "from_sender" is true if the END came from the peer that has the file. */
static End_Reason read_end_reason(uint8_t reason_byte, bool from_sender)
{
    if (reason_byte > END_REASON_WRONG_VERSION && reason_byte < END_REASON_APP_FIRST)
    {
        return END_REASON_STOPPED;   /* reserved, maybe from a newer version */
    }

    if (reason_byte == END_REASON_COMPLETE && from_sender)
    {
        return END_REASON_STOPPED;   /* only the receiver can know that it is complete */
    }

    return (End_Reason)reason_byte;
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

    if (packet_id >= 0xC5)                          /* END_ACK, END, RESUME: from both */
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

Test your `make_fingerprint()`: if `group_id` is 32 times `01`, `sender_key` 32 times `02`,
`receiver_key` 32 times `03` and `file_id` 32 times `04`, the fingerprint is
`FE FE 0B 60 76 0D 09 AD 6B C1 AD D6 3E DF B2 7B`.

Find the transfer for a DATA or DATA_ACK packet. This is the place where **both checks** are
done. Never look for the fingerprint alone:

```c
typedef struct Transfer
{
    Transfer_Key key;           /* the full IDs */
    uint8_t fingerprint[16];    /* calculated once, when the transfer starts */
    struct Transfer *next;
    /* ... position, state, buffers and so on ... */
} Transfer;

/* Returns NULL if the packet does not belong to any transfer: ignore it then. */
static Transfer *find_data_transfer(Transfer *first, const uint8_t *packet,
                                    const uint8_t *from_group_id, const uint8_t *from_key,
                                    const uint8_t *own_key)
{
    uint8_t packet_id = packet[0];
    const uint8_t *packet_fingerprint = packet + 1;

    for (Transfer *t = first; t != NULL; t = t->next)
    {
        bool ids_ok = key_is_ok(packet_id, &t->key, from_group_id, from_key, own_key);
        bool fingerprint_ok = memcmp(t->fingerprint, packet_fingerprint, 16) == 0;

        if (ids_ok && fingerprint_ok)
        {
            return t;
        }
    }

    return NULL;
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

Read the filename field of an INIT packet. `field` is byte 142 of the packet, `name` needs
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

**Use whole milliseconds** (`uint64_t`) for all times, from the clock in section 7. A `float`
gets too coarse after some days, and then your timers stop. Do not use the date and time of
the phone, it can jump.

## 9. Why nothing can get mixed up

| what could go wrong | why it can not happen |
|---|---|
| both peers send each other the same file | `sender_key` and `receiver_key` are swapped: two different transfer keys |
| an old packet arrives late | it names its transfer and its position, so the bytes are still right |
| a group number or peer id is used by somebody else now | they are never stored or sent |
| another group member sends packets for your transfer | check 3: the peer is not in the key |
| a packet is sent to the wrong peer or the wrong group | the Tox check **and** the fingerprint both stop it |
| the sender restarts and sends other content with the same `file_id` | it must use INIT, and INIT starts at byte 0 |
| the peer sends more than `file_size` | such a DATA packet is ignored |
| a transfer never ends | 5 minutes without progress end it |
| a client restarts and forgets everything | RESUME gets the answer END(UNKNOWN_TRANSFER), or the 5 minutes are over |
| a stopped or finished transfer starts again | ENDED is kept until END_ACK comes, or until the other side has given up |
| the two clients have different versions | they agree on one in INIT and INIT_ACK, or end with END(WRONG_VERSION) |
| a phone sleeps, and nobody notices it | everything is repeated until there is an answer |

## 10. Limits and other clients

* **Observers** in a group cannot send private packets. They can neither send nor receive
  files. Check the role before you start.
* Each transfer goes to one peer. For 10 peers, start 10 transfers.
* Both peers must be online **at the same time** to make progress. Nobody stores the file in
  between. Two phones that are never awake together will never finish.
* Some phone systems stop all apps in the background after some seconds. The transfer waits
  then, and goes on when the app is open again within 5 minutes.
* Every transfer has its own window. Many transfers at the same time can fill a slow phone
  connection. Send only 2 or 3 files to one peer at once, and let the others wait in OFFERED.
* `file_size` can be any u64. Set a limit in your app, and check the free space on your
  disk before you say yes.
* The bigger chunks need a toxcore with `MAX_GC_PACKET_CHUNK_SIZE` 1372. Other versions of
  toxcore can have 500.
* Version 1 of ngcft used the ids `0x88`, `0x8A` to `0x8C` and `0xB0` to `0xB2`. It cannot
  exchange files with version 2. Both ignore the packets of the other one.
* Do not use `0x88` to `0x91`, `0xA0` or `0xA6` for new packets. They belong to
  [tox_ngc_ft1](https://github.com/Green-Sky/tox_ngc_ft1) and
  [solanaceae_ngc_ft1](https://github.com/Green-Sky/solanaceae_ngc_ft1).

## 11. Overhead

How much data goes over the network to send a file of **100 KB** (100000 bytes, 82 chunks)?
This counts everything in both directions, also the Tox encryption and IP/UDP. 1 KB = 1000
bytes.

| lost packets | chunks sent | sender sends | receiver sends | total | overhead |
|---|---|---|---|---|---|
| 0% | 75 | 111 KB | 2 KB | **113 KB** | **+13%** |
| 1% | 76 | 112 KB | 2 KB | **115 KB** | +15% |
| 5% | 81 | 119 KB | 4 KB | **123 KB** | +23% |
| 20% | 105 | 154 KB | 7 KB | **161 KB** | +61% |

The 13 KB without any loss are:

| part | size |
|---|---|
| Tox encryption and IP/UDP of the DATA packets | 7.9 KB |
| fingerprint, packet id and `position` in the DATA packets | 1.9 KB |
| INIT, INIT_ACK, END, END_ACK | 1.7 KB |
| DATA_ACK packets, one in each round of the loop (10) | 1.4 KB |

With the full 128 bytes in each packet and one DATA_ACK for each chunk it would be 42 KB.

The size of one packet on the network:

```text
   ngcft packet                  for example 1361 (DATA) or 29 (DATA_ACK)
 + 0 to 7                        Tox fills up: (1372 - ngcft packet) % 8
 + 74                            Tox encryption and header (82 if lossless)
 + 28                            IPv4 and UDP (48 with IPv6)
 = 1466 (full DATA), 138 (DATA_ACK)
```

The values come from a simulation of this protocol with a ping time of 50 ms, a loop of 20 ms
and the same loss in both directions. Other ping times change them only a little. Over a TCP
relay the numbers are different.

## 12. What the app sees

ngcft is a black box. The app works with the **full IDs only**, in both directions:

```text
        THE APP                                    ngcft
 +------------------+    group_id, sender_key,    +-----------------------------+
 |                  |    receiver_key, file_id    |  Transfer_Key, fingerprint  |
 | full IDs only    |---------------------------->|  group numbers, peer ids    |---> Tox
 |                  |<----------------------------|  chunks, acks, repeating    |
 +------------------+    the same 4 full IDs      +-----------------------------+
```

* Every function takes the 4 full IDs as **separate values**, in the style of the Tox API. Every
  callback gives the 4 full IDs as separate values.
* `Transfer_Key`, the fingerprint, packet ids, group numbers and peer ids are **internal**. They
  never appear in the API, in a callback or in an error message.

| parameter | size in bytes |
|---|---|
| `group_id` | `TOX_GROUP_CHAT_ID_SIZE` (32) |
| `sender_key` | `TOX_GROUP_PEER_PUBLIC_KEY_SIZE` (32) |
| `receiver_key` | `TOX_GROUP_PEER_PUBLIC_KEY_SIZE` (32) |
| `file_id` | `TOX_FILE_ID_LENGTH` (32) |

* The order is always the same: `group_id`, `sender_key`, `receiver_key`, `file_id`.
* The 4 IDs look alike for the compiler, so it can not warn if you mix them up. ngcft checks them:

| function | returns `false` if |
|---|---|
| `ngcft_offer()`, `ngcft_request()` | this transfer is already running, or there are too many |
| `ngcft_answer()`, `ngcft_stop()` | ngcft has no such transfer. They also work while the peer is away. |

* These functions do not ask Tox, so you can call them from any thread. ngcft checks the group and
  your own key in the next `ngcft_iterate()`. If they are wrong, the transfer ends with
  `NGCFT_END_REASON_NOT_IN_GROUP`. If the peer is away, ngcft waits for it.
* ngcft has no threads. It sends packets and calls the callbacks only in `ngcft_iterate()`.

* ngcft can not notice a wrong `file_id` in a new transfer.
* ngcft copies the IDs. In a callback, the pointers are only valid until the callback returns.
  Copy the bytes if you need them later.

The functions and callbacks. `ngcft/ngcft.h` has more details:

```c
typedef struct NGCFT NGCFT;

/* ---- the app calls these ---- */

/* Offer a file. sender_key must be your own key. */
bool ngcft_offer(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                 const uint8_t *receiver_key, const uint8_t *file_id,
                 uint32_t kind, uint64_t file_size, const uint8_t *filename,
                 size_t filename_length);

/* Ask for a file. receiver_key must be your own key. */
bool ngcft_request(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                   const uint8_t *receiver_key, const uint8_t *file_id);

/* Answer an offer. You can do this later, for example after asking the user. */
bool ngcft_answer(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                  const uint8_t *receiver_key, const uint8_t *file_id, bool accept);

/* Stop a transfer, in any direction. */
bool ngcft_stop(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                const uint8_t *receiver_key, const uint8_t *file_id);

/* Does all the work. Call it every 10 to 50 ms. */
void ngcft_iterate(NGCFT *ft, Tox *tox);

/* Give every custom private packet to this function. */
void ngcft_feed(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
                size_t length, void *user_data);

/* ---- ngcft calls these, in ngcft_iterate() ---- */

/* A peer offers you a file. Call ngcft_answer(), now or later. You also get this for a file
 * that you have requested. */
typedef void ngcft_on_offer_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                               const uint8_t *receiver_key, const uint8_t *file_id,
                               uint32_t kind, uint64_t file_size, const uint8_t *filename,
                               size_t filename_length, void *user_data);

/* A peer asks for a file. Call ngcft_offer() if you want to send it, and return true. */
typedef bool ngcft_on_request_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                                 const uint8_t *receiver_key, const uint8_t *file_id,
                                 void *user_data);

/* Fill "data" with "length" bytes of the file, from "position". Return false if you can not.
 * Then ngcft ends the transfer with NGCFT_END_REASON_NO_FILE. */
typedef bool ngcft_on_read_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                              const uint8_t *receiver_key, const uint8_t *file_id,
                              uint64_t position, uint8_t *data, size_t length, void *user_data);

/* Write these bytes into the file at "position". It can start at 0 again, see section 6.
 * Return false if you can not write, for example because the disk is full. Then ngcft ends
 * the transfer with NGCFT_END_REASON_STOPPED. */
typedef bool ngcft_on_write_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                               const uint8_t *receiver_key, const uint8_t *file_id,
                               uint64_t position, const uint8_t *data, size_t length,
                               void *user_data);

/* The transfer has ended. This is called exactly once for each transfer. */
typedef void ngcft_on_ended_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                               const uint8_t *receiver_key, const uint8_t *file_id,
                               NGCFT_End_Reason reason, void *user_data);
```

## 13. Packet reference

Every packet with every byte. *Byte* counts from 0. All numbers are little-endian. The examples
use the same transfer everywhere: `group_id` = 32 times `01`, `sender_key` = 32 times `02`,
`receiver_key` = 32 times `03`, `file_id` = 32 times `04`.

### `0xC0` REQUEST

| | |
|---|---|
| meaning | "please send me this file" |
| direction | receiver to sender |
| channel | lossless |
| total size | **130 bytes**, or more in newer versions |
| on the network | 242 bytes (IPv4) |
| answer | INIT or END |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C0` |
| 1 to 32 | 32 | bytes | `group_id` | full group id (chat id) |
| 33 to 64 | 32 | bytes | `sender_key` | public key of the peer that **has** the file |
| 65 to 96 | 32 | bytes | `receiver_key` | public key of the peer that **gets** the file |
| 97 to 128 | 32 | bytes | `file_id` | made by the app |
| 129 | 1 | u8 | `version` | the newest version that this client speaks |

```text
 C0 | 01 x32 | 02 x32 | 03 x32 | 04 x32 | 02
```

### `0xC1` INIT

| | |
|---|---|
| meaning | "I offer you this file", always from byte 0 |
| direction | sender to receiver |
| channel | lossless |
| total size | **397 bytes**, or more in newer versions |
| on the network | 514 bytes (IPv4) |
| answer | INIT_ACK or END |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C1` |
| 1 to 32 | 32 | bytes | `group_id` | full group id (chat id) |
| 33 to 64 | 32 | bytes | `sender_key` | public key of the peer that **has** the file |
| 65 to 96 | 32 | bytes | `receiver_key` | public key of the peer that **gets** the file |
| 97 to 128 | 32 | bytes | `file_id` | made by the app |
| 129 | 1 | u8 | `version` | the newest version that this client speaks |
| 130 to 133 | 4 | u32 | `kind` | type of file, only a hint for the app |
| 134 to 141 | 8 | u64 | `file_size` | size of the file in bytes, can be 0 |
| 142 to 396 | 255 | bytes | `filename` | UTF-8, filled up with `00`. A name of 255 bytes has no `00` at the end. |

```text
 C1 | 01 x32 | 02 x32 | 03 x32 | 04 x32 | 02 | 00 00 00 00 | 88 13 00 00 00 00 00 00 | 63 61 74 2E 6A 70 67, then 00 x248
```

### `0xC2` INIT_ACK

| | |
|---|---|
| meaning | "yes, send from this position" |
| direction | receiver to sender |
| channel | lossless |
| total size | **138 bytes**, or more in newer versions |
| on the network | 250 bytes (IPv4) |
| answer | DATA |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C2` |
| 1 to 32 | 32 | bytes | `group_id` | full group id (chat id) |
| 33 to 64 | 32 | bytes | `sender_key` | public key of the peer that **has** the file |
| 65 to 96 | 32 | bytes | `receiver_key` | public key of the peer that **gets** the file |
| 97 to 128 | 32 | bytes | `file_id` | made by the app |
| 129 | 1 | u8 | `version` | the version that both use for this transfer |
| 130 to 137 | 8 | u64 | `position` | the receiver has all bytes before it. Multiple of 1336, or `file_size` |

```text
 C2 | 01 x32 | 02 x32 | 03 x32 | 04 x32 | 02 | 70 0A 00 00 00 00 00 00
```

### `0xC3` DATA

| | |
|---|---|
| meaning | a piece of the file |
| direction | sender to receiver |
| channel | **lossy** |
| total size | **26 to 1361 bytes** |
| on the network | 1466 bytes for a full chunk (IPv4) |
| answer | DATA_ACK, or END(COMPLETE) after the last one |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C3` |
| 1 to 16 | 16 | bytes | `fingerprint` | first 16 bytes of the SHA-256 of all 4 IDs |
| 17 to 24 | 8 | u64 | `position` | where these bytes belong in the file. Multiple of 1336, smaller than `file_size` |
| 25 to the end (1360 at most) | 1 to 1336 | bytes | file bytes | 1336 bytes, only the last chunk can be smaller |

```text
 C3 | FE FE 0B 60 76 0D 09 AD 6B C1 AD D6 3E DF B2 7B | 70 0A 00 00 00 00 00 00 | ... 1336 bytes of the file ...
```

### `0xC4` DATA_ACK

| | |
|---|---|
| meaning | "this is what I have" |
| direction | receiver to sender |
| channel | **lossy** |
| total size | **29 bytes** |
| on the network | 138 bytes (IPv4) |
| answer | none |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C4` |
| 1 to 16 | 16 | bytes | `fingerprint` | first 16 bytes of the SHA-256 of all 4 IDs |
| 17 to 24 | 8 | u64 | `position` | the receiver has all bytes before it. Multiple of 1336, or `file_size` |
| 25 to 28 | 4 | u32 | `chunk_bits` | bit `i` = 1: the chunk at `position + i * 1336` is also there. Bit 0 is always 0. |

```text
 C4 | FE FE 0B 60 76 0D 09 AD 6B C1 AD D6 3E DF B2 7B | 38 05 00 00 00 00 00 00 | 02 00 00 00
```

### `0xC5` END_ACK

| | |
|---|---|
| meaning | "I know that it has ended" |
| direction | both directions |
| channel | lossless |
| total size | **129 bytes** |
| on the network | 242 bytes (IPv4) |
| answer | none |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C5` |
| 1 to 32 | 32 | bytes | `group_id` | full group id (chat id) |
| 33 to 64 | 32 | bytes | `sender_key` | public key of the peer that **has** the file |
| 65 to 96 | 32 | bytes | `receiver_key` | public key of the peer that **gets** the file |
| 97 to 128 | 32 | bytes | `file_id` | made by the app |

```text
 C5 | 01 x32 | 02 x32 | 03 x32 | 04 x32
```

### `0xC6` END

| | |
|---|---|
| meaning | "this transfer has ended" |
| direction | both directions |
| channel | lossless |
| total size | **130 bytes** |
| on the network | 242 bytes (IPv4) |
| answer | END_ACK |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C6` |
| 1 to 32 | 32 | bytes | `group_id` | full group id (chat id) |
| 33 to 64 | 32 | bytes | `sender_key` | public key of the peer that **has** the file |
| 65 to 96 | 32 | bytes | `receiver_key` | public key of the peer that **gets** the file |
| 97 to 128 | 32 | bytes | `file_id` | made by the app |
| 129 | 1 | u8 | `reason` | a value of `End_Reason`, see section 3 |

```text
 C6 | 01 x32 | 02 x32 | 03 x32 | 04 x32 | 05
```

### `0xC7` RESUME

| | |
|---|---|
| meaning | "let us go on", or "do you still know this transfer?" |
| direction | both directions |
| channel | lossless |
| total size | **129 bytes** |
| on the network | 242 bytes (IPv4) |
| answer | from the sender: INIT_ACK or END. From the receiver: RESUME or END |

| byte | size | type | field | content |
|---|---|---|---|---|
| 0 | 1 | u8 | packet id | `C7` |
| 1 to 32 | 32 | bytes | `group_id` | full group id (chat id) |
| 33 to 64 | 32 | bytes | `sender_key` | public key of the peer that **has** the file |
| 65 to 96 | 32 | bytes | `receiver_key` | public key of the peer that **gets** the file |
| 97 to 128 | 32 | bytes | `file_id` | made by the app |

```text
 C7 | 01 x32 | 02 x32 | 03 x32 | 04 x32
```
