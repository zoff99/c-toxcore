/*
 * ngcft.h - file transfers over Tox NGC group custom packets, in pure C.
 *
 * This is a single-file merge of the ideas from Green-Sky/tox_ngc_ext
 * (1-byte custom packet demultiplexer) and Green-Sky/tox_ngc_ft1
 * (file transfer engine), rewritten for the zoff99 c-toxcore fork API:
 *
 *   tox_group_send_custom_private_packet(tox, group, peer_id, lossless,
 *                                        data, length, &error)
 *   tox_callback_group_custom_private_packet(tox, callback)
 *
 * NOTE: in that fork the callback setter has NO user_data parameter.
 * The callback receives the user_data that you pass to tox_iterate()
 * on each loop turn. See ngcft_feed() below for the two wiring styles.
 *
 * ---------------------------------------------------------------------
 * THREAD SAFETY CONTRACT (please read)
 * ---------------------------------------------------------------------
 * - Every function here may be called from any thread, in any order.
 *   All internal state is protected by one plain (non-recursive) mutex.
 * - Your callbacks are ALWAYS fired WITHOUT the internal lock held,
 *   from a single "dispatcher" at a time. So a callback may freely call
 *   any ngcft_* function, even on the same transfer.
 * - Callbacks for one context are serialized: two callbacks never run
 *   at the same time, and they run in the order the events happened.
 * - Callbacks may run on ANY thread that called into the API (the thread
 *   that happened to start the dispatcher). Do not assume a thread.
 * - ngcft_kill() waits until all in-flight API calls and callbacks are
 *   done, then frees everything. Calling kill() from inside a callback
 *   is refused (it would deadlock); it logs and returns instead.
 * - After kill() returns, the pointer is dangling. Make sure no thread
 *   uses it anymore (that is the one thing no C library can guard).
 * - Time is measured internally from a monotonic millisecond clock;
 *   just call ngcft_iterate() regularly. No threads are created.
 * - SECURITY: every transfer is bound to the group's chat id and the
 *   peer's public key, never to the reusable (group number, peer id)
 *   slots alone. If a group is deleted and its number reused, or a
 *   peer leaves and another peer takes its peer id, the old transfers
 *   end with NGCFT_END_PEER_LOST. No byte of an old transfer can ever
 *   be sent to, or accepted from, a different identity.
 *
 * Requires: C99, POSIX threads (pthread), and the tox.h of the fork above.
 */

#ifndef NGCFT_H
#define NGCFT_H

/* Pick the tox API header for the three places this file can live:
 * - amalgamation: tox.h content was already concatenated above this
 *   file (its include guard is set), so there is nothing to include;
 *   the generator also strips quoted includes.
 * - in-tree: "../toxcore/tox.h" exists next to the ngcft/ folder.
 * - installed as <tox/ngcft.h>: the relative path does not exist, so
 *   fall back to the installed <tox/tox.h>.
 * NGCFT_STANDALONE forces the installed header explicitly. */
#if defined(NGCFT_STANDALONE)
#include <tox/tox.h>
#elif defined(C_TOXCORE_TOXCORE_TOX_H)
/* amalgamation: tox.h is already part of this translation unit */
#elif defined(__has_include)
#if __has_include("../toxcore/tox.h")
#include "../toxcore/tox.h"
#else
#include <tox/tox.h>
#endif
#else
#include "../toxcore/tox.h"
#endif

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Payload bytes per DATA packet. 496 + 4 header bytes = 500, which fits
 * the classic Tox lossy packet limit (and the fork's larger one too). */
#define NGCFT_CHUNK_SIZE 496

/* A file_id is always exactly this many bytes (like TOX_FILE_ID_LENGTH).
 * ngcft_request() and ngcft_start() return false for any other size. */
#define NGCFT_FILE_ID_SIZE 32

/* Size of the filename field in the INIT packet, and so also the longest
 * filename in bytes (like TOX_MAX_FILENAME_LENGTH). The field always has
 * this size. Shorter names are filled up with null bytes. A name with
 * exactly 255 bytes fills the whole field and has NO null byte. */
#define NGCFT_MAX_FILENAME 255

/* Maximum chunks in flight per transfer (send window cap). */
#define NGCFT_MAX_WINDOW 32

/* u16 sequence numbers never wrap inside one transfer, so a transfer
 * can carry at most 65536 chunks. */
#define NGCFT_MAX_FILE_SIZE ((uint64_t)65536 * (uint64_t)NGCFT_CHUNK_SIZE)

typedef struct NGCFT NGCFT;

/* Why a transfer ended. Delivered through ngcft_ended_cb. */
typedef enum NGCFT_End_Reason
{
    NGCFT_END_COMPLETED = 0,   /* all bytes sent/received and acked */
    NGCFT_END_STOPPED_LOCAL,   /* you called ngcft_stop() */
    NGCFT_END_STOPPED_REMOTE,  /* the peer sent a STOP packet */
    NGCFT_END_TIMEOUT,         /* retries or silence gave up */
    NGCFT_END_DENIED,          /* peer refused our INIT (offer) */
    NGCFT_END_PEER_LOST        /* group/peer gone, or slot reused by
                                * a different identity (security) */
} NGCFT_End_Reason;

/* Tuning. Pass NULL to ngcft_new() for the defaults in comments. */
typedef struct NGCFT_Options
{
    float init_retry_timeout;    /* seconds between INIT retries, 10.0 */
    float give_up_timeout;       /* seconds of silence before giving up, 30.0 */
    uint32_t max_window_chunks;  /* max chunks in flight, 32 (cap NGCFT_MAX_WINDOW) */
} NGCFT_Options;

/* Create / destroy. ngcft_new returns NULL only on bad input or OOM. */
NGCFT *ngcft_new(const NGCFT_Options *options);
void ngcft_kill(NGCFT *ft);

/* ------------------------------------------------------------------ */
/* Callbacks. All of them fire WITHOUT the internal lock held, so you  */
/* may call any ngcft_* function from inside them.                    */
/* ------------------------------------------------------------------ */

/* A peer asks you to send them a file (kind + id). Typical response:
 * look up the file, then call ngcft_start() to offer it. */
typedef void ngcft_recv_request_cb(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
    void *user_data);

/* A peer offers you a file. Return true to accept, false to deny.
 * The library sends INIT_ACK or INIT_DENY for you afterwards.
 *
 * filename is never NULL. The library always adds a null byte after the
 * name (also after a 255 byte name), so you can use it as a C string.
 * filename_size does not count that null byte.
 * filename_size is 0 if the peer sent no name (only null bytes).
 * filename is always valid UTF-8: broken bytes were replaced with '_'.
 * SECURITY: the peer picked this name. Before you use it as a path,
 * remove '/', '\', ".." and control characters. */
typedef bool ngcft_recv_init_cb(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
    uint8_t transfer_id, uint64_t file_size,
    const uint8_t *filename, size_t filename_size,
    void *user_data);

/* The box asks YOU for data: fill exactly data_size bytes at offset
 * into out_data. This is the "chunk in" port. data_size is at most
 * NGCFT_CHUNK_SIZE (smaller only for the last chunk of a file). */
typedef void ngcft_send_data_cb(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint8_t transfer_id, uint64_t offset, uint8_t *out_data, size_t data_size,
    void *user_data);

/* The box hands you data: in-order, reassembled, duplicates removed.
 * This is the "chunk out" port. Just take it (copy it somewhere). */
typedef void ngcft_recv_data_cb(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint8_t transfer_id, uint64_t offset, const uint8_t *data, size_t data_size,
    void *user_data);

/* A transfer ended (for any reason, on either side). After this fires,
 * the transfer_id is free again. */
typedef void ngcft_ended_cb(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint8_t transfer_id, NGCFT_End_Reason reason,
    void *user_data);

/* Register callbacks (NULL clears). Safe from any thread. */
void ngcft_set_recv_request_cb(NGCFT *ft, ngcft_recv_request_cb *cb, void *user_data);
void ngcft_set_recv_init_cb(NGCFT *ft, ngcft_recv_init_cb *cb, void *user_data);
void ngcft_set_send_data_cb(NGCFT *ft, ngcft_send_data_cb *cb, void *user_data);
void ngcft_set_recv_data_cb(NGCFT *ft, ngcft_recv_data_cb *cb, void *user_data);
void ngcft_set_ended_cb(NGCFT *ft, ngcft_ended_cb *cb, void *user_data);

/* ------------------------------------------------------------------ */
/* Actions (the "you call the box" ports)                              */
/* ------------------------------------------------------------------ */

/* Ask a peer to send you a file. They get recv_request_cb. */
bool ngcft_request(
    NGCFT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint32_t file_kind, const uint8_t *file_id, size_t file_id_size);

/* Offer a file to a peer (the "start" port). On success *out_transfer_id
 * receives the new id (may be NULL if you don't care). The peer gets
 * recv_init_cb; data starts flowing once they accept.
 * filename is UTF-8 without any path, at most NGCFT_MAX_FILENAME bytes.
 * If it contains a null byte, the name ends there. Broken UTF-8 bytes are
 * sent as '_'.
 * Use NULL and 0 to send no filename. */
bool ngcft_start(
    NGCFT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
    uint64_t file_size, const uint8_t *filename, size_t filename_size,
    uint8_t *out_transfer_id);

/* Stop a transfer (send or receive direction) and tell the peer why.
 * reason is one app-defined byte, passed through to the peer's STOP
 * handling. Your ended_cb fires with NGCFT_END_STOPPED_LOCAL. */
bool ngcft_stop(
    NGCFT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint8_t transfer_id, uint8_t reason);

/* The clock port. Call every 10-50 ms (e.g. right after tox_iterate).
 * Elapsed time is measured internally from a monotonic millisecond
 * clock. Drives retries, retransmits, timeouts and pulls new chunks
 * from your send_data_cb. */
void ngcft_iterate(NGCFT *ft, Tox *tox);

/* ------------------------------------------------------------------ */
/* The "feed" port. This function has EXACTLY the signature of         */
/* tox_group_custom_private_packet_cb. The fork delivers the           */
/* user_data argument of tox_iterate() to the callback, so:            */
/*                                                                     */
/* Wiring A - pass the NGCFT* straight to tox_iterate:                */
/*   tox_callback_group_custom_private_packet(tox, ngcft_feed);       */
/*   ...                                                               */
/*   tox_iterate(tox, ft);          // ft = your NGCFT*               */
/*                                                                     */
/* Wiring B - your app passes its own struct to tox_iterate (typical). */
/* Then register a 3-line trampoline that forwards to ngcft_feed:     */
/*                                                                     */
/*   static void my_cb(Tox *t, uint32_t g, uint32_t p,                 */
/*                     const uint8_t *d, size_t n, void *ud)           */
/*   {                                                               */
/*       MyApp *app = (MyApp *)ud;                                     */
/*       ngcft_feed(t, g, p, d, n, app->ft);                          */
/*   }                                                               */
/*   tox_callback_group_custom_private_packet(tox, my_cb);             */
/*   tox_iterate(tox, app);                                            */
/* ------------------------------------------------------------------ */
void ngcft_feed(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    const uint8_t *data, size_t length, void *user_data);

/* ------------------------------------------------------------------ */
/* Generic demultiplexer (the old tox_ngc_ext feature).                */
/* Custom packets whose first byte is NOT one of the file transfer ids */
/* (0x88..0x8C, 0xB0..0xB2) go to a handler you register per byte.     */
/* The handler gets the payload WITHOUT the leading id byte, fires     */
/* without the internal lock, and may call any ngcft_* function.      */
/* ------------------------------------------------------------------ */
typedef void ngcft_packet_cb(
    Tox *tox, uint32_t group_number, uint32_t peer_id,
    uint8_t packet_id, const uint8_t *payload, size_t payload_size,
    void *user_data);

/* Returns false for reserved ids (0x00, 0x88..0x8C, 0xB0..0xB2) or bad input. */
bool ngcft_set_packet_handler(NGCFT *ft, uint8_t packet_id, ngcft_packet_cb *cb, void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* NGCFT_H */
