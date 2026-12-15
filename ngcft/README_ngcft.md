# ngcft — NGC group file transfers in one pure C file

A single-file merge of [tox_ngc_ext](https://github.com/Green-Sky/tox_ngc_ext)
(1-byte custom-packet demultiplexer) and
[tox_ngcft1](https://github.com/Green-Sky/tox_ngcft1) (file transfer engine),
rewritten in C99 for the **zoff99 c-toxcore fork** (`zoff99/zoxcore_local_fork`).

Files (in the `ngcft/` folder of the c-toxcore fork):

| file | purpose |
|---|---|
| `ngcft.h` | the whole public API + thread-safety contract |
| `ngcft.c` | the whole implementation (no other dependencies than pthread + tox) |
| `example_ngcft.c` | minimal client skeleton showing the hookup |
| `README_ngcft.md` | this guide |

Every function, type, macro and enum constant carries the `ngcft_` /
`NGCFT_` prefix, so the module can be concatenated into the toxcore
amalgamation (`.localrun/generate_amalgamation.sh`) without any naming
conflict. It is built as part of libtoxcore by both the CMake and the
autotools builds, and `ngcft.h` is installed as `<tox/ngcft.h>`.

## Build

In-tree (the normal case): nothing to do — CMake and autotools compile
`ngcft/ngcft.c` into libtoxcore automatically, and the amalgamation
generator includes it in both amalgamation variants.

Standalone (module outside the toxcore tree, against an installed fork):

```sh
cc -std=c99 -O2 -Wall -Wextra -DNGCFT_STANDALONE \
   -c ngcft/ngcft.c -o ngcft.o
# link into your client together with the fork's libtoxcore:
cc your_client.o ngcft.o -ltoxcore -lpthread -o your_client
```

`NGCFT_STANDALONE` switches the header from the in-tree
`"../toxcore/tox.h"` include to the installed `<tox/tox.h>`.

Debug logging: compile with `-DNGCFT_DEBUG=1` for chatty stderr logs.

## Hooking it into a simple tox client (5 steps)

**Step 1 — create the context** (once, at startup):

```c
NGCFT *ft = ngcft_new(NULL);   /* NULL = defaults: 10s retry, 30s give-up, window 32 */
```

**Step 2 — register the five callbacks** (before any traffic):

```c
ngcft_set_recv_request_cb(ft, on_recv_request, app);  /* peer wants a file from you */
ngcft_set_recv_init_cb(ft, on_recv_init, app);        /* peer offers you a file: return bool */
ngcft_set_send_data_cb(ft, on_send_data, app);        /* box asks: fill n bytes at offset */
ngcft_set_recv_data_cb(ft, on_recv_data, app);        /* box gives: in-order bytes, just take them */
ngcft_set_ended_cb(ft, on_ended, app);                /* transfer ended: reason enum */
```

**Step 3 — wire the Tox callback.** Fork-specific gotcha: the setter
`tox_callback_group_custom_private_packet(tox, cb)` has **no user_data
parameter**, and the callback receives the user_data you pass to
**`tox_iterate()`** (not the one from `tox_new`). Two styles:

```c
/* A) you pass the NGCFT* to tox_iterate: register ngcft_feed directly */
tox_callback_group_custom_private_packet(tox, ngcft_feed);
...
tox_iterate(tox, ft);

/* B) you pass your app struct to tox_iterate (typical): trampoline */
static void my_cb(Tox *t, uint32_t g, uint32_t p,
                  const uint8_t *d, size_t n, void *ud)
{
    MyApp *app = (MyApp *)ud;
    ngcft_feed(t, g, p, d, n, app->ft);
}
tox_callback_group_custom_private_packet(tox, my_cb);
...
tox_iterate(tox, app);
```

**Step 4 — start transfers** once peers are in a group:

```c
/* pull model: ask a peer for a file; they get on_recv_request */
ngcft_request(ft, tox, group_number, peer_id, kind, file_id, 32);

/* push model: offer a file; they get on_recv_init, data flows on accept */
uint8_t tf;
ngcft_start(ft, tox, group_number, peer_id, kind, file_id, 32, size,
            (const uint8_t *)"cat.jpg", 7, &tf);

/* cancel either direction at any time */
ngcft_stop(ft, tox, group_number, peer_id, tf, app_reason_byte);
```

**Step 5 — drive the clock** in your existing main loop:

```c
tox_iterate(tox, app);
ngcft_iterate(ft, tox);   /* measures time internally, 10-50ms cadence */
```

That's it. The library creates no threads and reads no clock itself; all
timing is measured internally from a monotonic millisecond clock.
See `example_ngcft.c` for a full skeleton.

## The ports (same mental model as the ft1 blueprint)

```text
 1 START   ngcft_request / ngcft_start          ---> box
           on_recv_request / on_recv_init(bool)   <--- box
 2 IN      on_send_data(tf, offset, buf, n)       <--- box asks, you MUST fill
 3 OUT     on_recv_data(tf, offset, buf, n)       <--- box gives, you MUST take
 4 STOP    ngcft_stop(tf, reason)                ---> box
           on_ended(tf, reason)                   <--- box (both sides, all outcomes)
 5 CLOCK   ngcft_iterate(ft, tox)                ---> box
```

Unlike the original ft1, port 4 really exists: every transfer ends with an
`on_ended` event — COMPLETED, STOPPED_LOCAL, STOPPED_REMOTE, TIMEOUT or DENIED.

## Thread-safety contract (the important part)

- One **plain, non-recursive** mutex per context protects all state.
  Every API function may be called from any thread in any order.
- **Callbacks never run under the lock.** Internal work queues self-contained
  events (all payloads copied); after unlocking, one dispatcher fires them.
  A callback may call any API function, even on its own transfer.
- Callbacks are serialized per context and fire in event order, on whichever
  thread happens to be dispatching. Don't assume a specific thread.
- Pull callbacks (`on_recv_init`, `on_send_data`) get a completion step after
  they return; it re-validates the transfer (id + generation), so stopping or
  freeing a transfer from inside a callback is safe.
- `ngcft_kill()` refuses new work, waits for in-flight calls/callbacks, then
  frees everything. Calling it from inside a callback is refused (logged).
  Stop your own threads before kill; using the pointer afterwards is a bug no
  C library can catch.
- OOM is handled gracefully everywhere: allocations are checked, deliveries
  and pulls are postponed to the next iterate, nothing crashes.

## Security: transfers are bound to identities, not slot numbers

NGC group numbers and peer ids are **reusable slots**: delete a group and
the next group gets the same number; a peer leaves and the next joiner
gets the same peer id. Keying transfers by those numbers alone would let
a brand new group or a brand new peer inherit a running transfer - resume
it, receive its data, or send it data. That is a cross-identity leak.

ngcft therefore binds every peer record (and thus every transfer) to the
**real identities** behind the slots:

- the group's **chat id** (`tox_group_get_chat_id`), and
- the peer's **public key** (`tox_group_peer_get_public_key`).

The `(group number, peer id)` pair is only a routing cache. On every
lookup the engine re-resolves the identities and compares:

- same identity, same or moved slot -> routing is refreshed, transfers
  continue;
- slot gone (group deleted, peer left) -> all its transfers end with
  `NGCFT_END_PEER_LOST` and the record is freed;
- slot reused by a **different** chat id or public key -> same:
  `NGCFT_END_PEER_LOST`, never a hand-over.

Receive paths drop any packet whose slot no longer resolves to the
stored identity, and `ngcft_iterate` revalidates every peer each turn,
so a running transfer dies promptly instead of migrating. A new transfer
to the new occupant works normally - it just starts from zero.

Proven by the custom tests `04040` (group deleted mid-FT), `04050`
(group number reused by a different group: old transfer frozen, zero
bytes cross), `04100` (a *different* peer inherits the peer id: it
receives nothing of the old file) and `04110` (leave + rejoin: the old
transfer stays dead even for the same public key, a new one works).

## Wire protocol

First byte = packet id (0x88..0x8C come from ft1; 0xB0..0xB2 are new):

| id | packet | payload | channel |
|---|---|---|---|
| 0x88 | REQUEST | kind u32 + file_id (32 bytes) | lossless |
| 0x8A | INIT_ACK | tf u8 | lossless |
| 0x8B | DATA | tf u8 + seq u16 + <=496 bytes | lossy |
| 0x8C | DATA_ACK | tf u8 + up to 3 seq u16 | lossy |
| 0xB0 | STOP | tf u8 + reason u8 | lossless |
| 0xB1 | INIT_DENY | tf u8 | lossless |
| 0xB2 | INIT | kind u32 + size u64 + tf u8 + file_id (32 bytes) + filename (255 bytes, filled up with null bytes) | lossless |

0x89 was the INIT of ft1. ngcft ignores it, so it cannot exchange files
with ft1 clients any more.

Do not use 0x8D..0x91, 0xA0 or 0xA6 for new packets: solanaceae_ngc_ft1
already uses them (0x8D = FT1_MESSAGE, 0x8E = FT1_HAVE, ...).

All integers little-endian. Data rides the **lossy** channel on purpose so
toxcore's own retransmission doesn't fight our congestion control; reliability
is built here: seq numbers, bundled acks, RTT-based retransmit, in-order
reassembly with duplicate suppression.

Unknown ids go to `ngcft_set_packet_handler(ft, id, cb, ud)` — the old
tox_ngc_ext demux feature, also dispatched lock-free.

## Differences from the original ft1 (deliberate)

- **Fixed 496-byte chunks** (last chunk smaller) instead of LEDBAT-sized
  variable segments. Congestion control is a simple, reviewable AIMD window
  (2..32 chunks): +1 per window-of-acks, halve on retransmit. The window limits
  the **span** of outstanding seqs so the receiver's 32-slot reassembly ring
  can never overflow.
- **Stop/deny/ended exist** (the original had none; failures were silent).
- **Receiver cleanup**: completed transfers linger briefly to re-ack lost
  final acks, then time out; the original never freed receive state.
- **One callback set per context** with `file_kind` passed through, instead of
  per-kind registration.
- **Max file size 65536 x 496 = ~31 MiB** per transfer (u16 seq, no wrap).
  Larger files: split them at the app layer.
- Retransmit timeout: `max(0.25s, 2.5 x srtt)`, capped at give_up/4, with a 1s
  initial timeout before the first ack (TCP-style cold start).

## Tuning

```c
NGCFT_Options opt = {0};
opt.init_retry_timeout = 10.0f;   /* seconds between INIT retries (3 tries) */
opt.give_up_timeout    = 30.0f;   /* seconds of silence before TIMEOUT */
opt.max_window_chunks  = 32;      /* 2..32 chunks in flight per transfer */
NGCFT *ft = ngcft_new(&opt);
```

## How it was verified

Tested with a mock of the fork's exact tox API (async delivery, configurable
loss/reorder/duplication): clean and request-driven transfers, 3 concurrent
transfers under 20% loss + 25% reorder + 5% duplicates, deny, stop from both
sides and from inside callbacks, timeout, kill-from-callback refusal, 20k
garbage packets, and a 6-thread fuzz (random API calls + re-entrant callbacks).
All green under AddressSanitizer + UndefinedBehaviorSanitizer (leak check on)
and ThreadSanitizer (zero races).

On real toxcore (LAN-only, three instances where needed), the twelve
standalone programs in `custom_tests/04000_...04110_` run the same
scenarios end to end with extensive logging: clean transfer, request
flow, deny + stop, three concurrent transfers, group delete mid-FT,
group-number reuse, garbage flood, peer silence timeout, kill mid-FT,
size extremes, peer-id reuse by a different peer, and leave + rejoin.
All pass under AddressSanitizer with leak detection on.

For fast, deterministic coverage without a real network, `ngcft/unit_test/`
follows the `ngc_ppeerlist/unit_test/` blueprint: a Makefile (`make`,
`make asan`, `make ubsan`, `make tsan`), a fork-isolated test framework,
weak mocks of the four tox calls ngcft uses, and seven test files (unit,
boundaries, adversarial, identity, limits, threading, mesh) - 43 tests in
all, green under Normal, ASan, UBSan and TSan. The mesh file brings its
own multi-peer group mock and crosses many files between several peers
in both directions at once (including a 24-transfer four-peer mesh and a
lossy variant), verifying every transfer byte-exact.
