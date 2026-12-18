# ngcft: send files in a Tox NGC group

ngcft sends a file from one peer to **one** other peer in a group. It is one C file
without other dependencies than Tox and pthread.

* If a peer goes away and comes back within 5 minutes, the transfer **continues where it stopped**.
* Every transfer ends, at the latest 5 minutes after the last progress.
* The bytes never go to the wrong peer or the wrong group, also when Tox gives the same
  group number or peer id to somebody else.
* Nothing is saved on disk. If your app is restarted, its transfers are gone.

| file | what is in it |
|---|---|
| `ngcft.h` | all functions and callbacks, with explanations. **Read this first.** |
| `ngcft.c` | the code |
| `example_ngcft.c` | a small client that sends and receives files |
| `../docs/ngcft_spec.md` | the protocol, for people who write another client |
| `unit_test/` | tests with a fake Tox and a fake clock |
| `../custom_tests/04*` | tests with the real Tox |

## The 4 IDs

A transfer has no number. It is identified by 4 IDs with 32 bytes each. Every function and
every callback has them, always in this order:

| ID | what it is | where you get it |
|---|---|---|
| `group_id` | the group | `tox_group_get_chat_id()` |
| `sender_key` | the peer that **has** the file | public key in this group |
| `receiver_key` | the peer that **gets** the file | public key in this group |
| `file_id` | the file | you make it |

Your own key is `tox_group_self_get_public_key()`. The key of a peer is
`tox_group_peer_get_public_key()`.

Make a new `file_id` for each file, for example with random bytes. Two different files must
never have the same `file_id`.

## How to use it

**1. Start**

```c
NGCFT *ft = ngcft_new();
ngcft_set_on_offer_cb(ft, on_offer, app);       /* a peer offers you a file */
ngcft_set_on_request_cb(ft, on_request, app);   /* a peer wants a file from you */
ngcft_set_on_read_cb(ft, on_read, app);         /* read these bytes from the file */
ngcft_set_on_write_cb(ft, on_write, app);       /* write these bytes into the file */
ngcft_set_on_ended_cb(ft, on_ended, app);       /* the transfer has ended */
```

**2. Give all custom private packets to ngcft**

```c
static void on_private_packet(Tox *tox, uint32_t group_number, uint32_t peer_id,
                              const uint8_t *data, size_t length, void *user_data)
{
    App *app = (App *)user_data;      /* the pointer from tox_iterate() */
    ngcft_feed(tox, group_number, peer_id, data, length, app->ft);
}

tox_callback_group_custom_private_packet(tox, on_private_packet);
```

ngcft uses the packet ids `0xC0` to `0xC7` and ignores all others.

**3. Call `ngcft_iterate()` in your main loop**, every 10 to 50 ms

```c
tox_iterate(tox, app);
ngcft_iterate(ft, tox);
```

**4. Send a file, or ask for one**

```c
ngcft_offer(ft, group_id, my_key, peer_key, file_id, 0, file_size, (const uint8_t *)"cat.jpg", 7);

ngcft_request(ft, group_id, peer_key, my_key, file_id);
```

**5. Answer an offer**, in `on_offer` or later

```c
ngcft_answer(ft, group_id, sender_key, receiver_key, file_id, true);
```

**6. Stop a transfer**

```c
ngcft_stop(ft, group_id, sender_key, receiver_key, file_id);
```

`on_ended` is called exactly once for each transfer, also after `ngcft_stop()`. Close the file there.

## Threads

* **ngcft has no threads.** It only works while you call `ngcft_iterate()`. All callbacks come
  from there, one after the other.
* **You can call all functions from all threads, at the same time and in any order.** They only
  write down what you want. The work is done in the next `ngcft_iterate()`.
* Inside of a callback you can call all functions. Only `ngcft_iterate()` and `ngcft_kill()` do
  nothing there.
* Only `ngcft_iterate()` and `ngcft_feed()` use Tox. If your Tox is not thread-safe (option
  `experimental_thread_safety`), call these two from the thread of `tox_iterate()`.
* After `ngcft_kill()`, all functions do nothing if they get the old pointer.

## Things to check in your app

* The peer picks the **filename**. Remove slashes, backslashes, `..` and control characters before
  you use it.
* The peer picks the **file size**. Check it before you allocate memory or disk space.
* Always use `position` in `on_write`. It can start again at 0, then overwrite the old bytes.
* If your app was restarted, delete the unfinished files of the last run.

## Build

It is a part of the c-toxcore library, with CMake, autotools and in the amalgamation. Include
`<tox/ngcft.h>`.

To build it outside of the source tree:

```sh
cc -std=c99 -O2 -DNGCFT_STANDALONE -c ngcft.c
```

## Tests

```sh
cd ngcft/unit_test
make          # or: make asan, make ubsan, make tsan
```

This needs `libsodium`. The tests with the real Tox are `custom_tests/04*.c`.
