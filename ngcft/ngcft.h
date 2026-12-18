/*
 * ngcft.h - send files to one peer in a Tox NGC group, in pure C.
 *
 * The protocol is described in docs/ngcft_spec.md (version 2).
 *
 * ---------------------------------------------------------------------
 * HOW TO USE IT
 * ---------------------------------------------------------------------
 * 1. ft = ngcft_new(), then set your callbacks with ngcft_set_on_...().
 * 2. Give every custom private packet to ngcft_feed().
 * 3. Call ngcft_iterate() every 10 to 50 ms, right after tox_iterate().
 * 4. ngcft_offer() sends a file, ngcft_request() asks for one.
 *
 * A transfer has no number. It is identified by 4 IDs of 32 bytes. Every
 * function takes them and every callback gives them, in this order:
 *
 *   group_id      the chat id of the group    tox_group_get_chat_id()
 *   sender_key    the peer that HAS the file  public key in this group
 *   receiver_key  the peer that GETS the file public key in this group
 *   file_id       32 bytes that you make. Two different files must never
 *                 have the same file_id. ngcft can not check this.
 *
 * Your own key is tox_group_self_get_public_key(), the key of the other
 * peer is tox_group_peer_get_public_key().
 *
 * ---------------------------------------------------------------------
 * THREADS
 * ---------------------------------------------------------------------
 * - ngcft has no threads. It only does something when you call
 *   ngcft_iterate(): all packets are sent there, all received packets are
 *   handled there, and all callbacks are called there, one after the other.
 * - All other functions only write down what you want, and return at once.
 *   They do not use Tox. Only ngcft_feed() asks Tox who sent the packet.
 * - You can call every function from any thread, at the same time and in any
 *   order. If two threads call ngcft_iterate() at the same time, the second
 *   one returns at once.
 * - ngcft_iterate() and ngcft_feed() use Tox. If your Tox is not thread-safe
 *   (option experimental_thread_safety), call these two from the thread that
 *   calls tox_iterate().
 * - Inside of a callback you can call every function. Only ngcft_kill() and
 *   ngcft_iterate() do nothing there.
 * - The internal lock is never held while Tox or your callback runs, so it
 *   can not cause a deadlock with your own locks.
 * - ngcft_kill() waits until all other threads have left ngcft. If a thread
 *   calls a function with this pointer later, the function does nothing.
 */

#ifndef NGCFT_H
#define NGCFT_H

/* Where is tox.h? There are three possible places:
 * - amalgamation: tox.h is already above this file, nothing to include
 * - in the source tree: "../toxcore/tox.h"
 * - installed as <tox/ngcft.h>: use the installed <tox/tox.h>
 * NGCFT_STANDALONE always uses the installed header. */
#if defined(NGCFT_STANDALONE)
#include <tox/tox.h>
#elif defined(C_TOXCORE_TOXCORE_TOX_H)
/* amalgamation: tox.h is already part of this file */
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

/* The most file bytes in one DATA packet. ngcft_on_read_cb and
 * ngcft_on_write_cb never get more than this at once. */
#define NGCFT_CHUNK_SIZE 1336

typedef struct NGCFT NGCFT;

/* Why a transfer has ended.
 * The values go over the network. Never change them, only add new ones. */
typedef enum NGCFT_End_Reason
{
    NGCFT_END_REASON_COMPLETE = 0,           /* the receiver has all bytes */
    NGCFT_END_REASON_STOPPED = 1,            /* you or the peer stopped it */
    NGCFT_END_REASON_NOT_WANTED = 2,         /* the receiver does not want it */
    NGCFT_END_REASON_NO_FILE = 3,            /* the sender does not have it or can not read it */
    NGCFT_END_REASON_FILE_CHANGED = 4,       /* not the same file as before */
    NGCFT_END_REASON_TIMEOUT = 5,            /* no progress for 5 minutes */
    NGCFT_END_REASON_UNKNOWN_TRANSFER = 6,   /* the other client was restarted */
    NGCFT_END_REASON_WRONG_VERSION = 7,      /* one of the two clients is too old */

    /* These two are only for your own app. They are never sent to the peer. */
    NGCFT_END_REASON_NOT_IN_GROUP = 8,       /* you are not in this group with this key */
    NGCFT_END_REASON_OBSERVER = 9,           /* you or the peer are an observer in the group */

    /* 10 to 127 are reserved: they are reported as NGCFT_END_REASON_STOPPED */

    NGCFT_END_REASON_APP_FIRST = 128,        /* 128 to 255 are free for other clients */
    NGCFT_END_REASON_APP_LAST = 255
} NGCFT_End_Reason;

/* Create a context. Returns NULL if there is no memory. */
NGCFT *ngcft_new(void);

/* Free everything. Your callbacks are not called and the peers are not told.
 * Call ngcft_stop() and then ngcft_iterate() before, if you want that.
 * It waits until other threads have left ngcft. Inside of a callback it does
 * nothing, because it would wait for itself. */
void ngcft_kill(NGCFT *ft);

/* ------------------------------------------------------------------ */
/* Functions for you to call                                            */
/* ------------------------------------------------------------------ */

/* Offer a file. sender_key must be your own key in this group.
 * The peer gets ngcft_on_offer_cb. If the peer is away, ngcft waits for it.
 * The offer ends after 5 minutes.
 *
 * filename is UTF-8 without a path, at most TOX_MAX_FILENAME_LENGTH bytes.
 * Use NULL and 0 for no name. If it contains a null byte, the name ends there.
 *
 * Returns false if
 * - a parameter is wrong, or there is no memory
 * - this transfer is running, or ngcft_on_ended_cb has not returned for it yet.
 *   Inside of ngcft_on_ended_cb you can start it again
 * - there are already 64 transfers with this peer
 * All other problems come later, with ngcft_on_ended_cb. */
bool ngcft_offer(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                 const uint8_t *receiver_key, const uint8_t *file_id,
                 uint32_t kind, uint64_t file_size, const uint8_t *filename,
                 size_t filename_length);

/* Ask for a file. receiver_key must be your own key in this group. The peer
 * gets ngcft_on_request_cb. If it has the file, you get ngcft_on_offer_cb.
 * Returns false for the same reasons as ngcft_offer(). */
bool ngcft_request(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                   const uint8_t *receiver_key, const uint8_t *file_id);

/* Answer an offer, now or later (for example after asking the user).
 * Returns false if there is no such offer, or it was answered already. */
bool ngcft_answer(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                  const uint8_t *receiver_key, const uint8_t *file_id, bool accept);

/* Stop a transfer, in any direction. It also works while the peer is away.
 * Returns false if there is no such transfer, or it has already ended. */
bool ngcft_stop(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                const uint8_t *receiver_key, const uint8_t *file_id);

/* Does all the work. Call it every 10 to 50 ms, right after tox_iterate(). */
void ngcft_iterate(NGCFT *ft, Tox *tox);

/* Give every custom private packet to this function. It only keeps a copy for the
 * next ngcft_iterate(), and ignores packets of others. It has exactly the type
 * of tox_group_custom_private_packet_cb, and user_data must be your NGCFT.
 *
 * Tox gives you the user_data of tox_iterate(). So there are two ways:
 *
 * A) You call tox_iterate(tox, ft). Then you can use ngcft_feed directly:
 *
 *      tox_callback_group_custom_private_packet(tox, ngcft_feed);
 *
 * B) You call tox_iterate(tox, app) with your own struct. Then you need:
 *
 *      static void my_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id,
 *                               const uint8_t *data, size_t length, void *user_data)
 *      {
 *          MyApp *app = (MyApp *)user_data;
 *          // packets with a first byte other than 0xC0 to 0xC7 are yours
 *          ngcft_feed(tox, group_number, peer_id, data, length, app->ft);
 *      }
 */
void ngcft_feed(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
                size_t length, void *user_data);

/* ------------------------------------------------------------------ */
/* Functions that ngcft calls                                           */
/*                                                                      */
/* All pointers are only valid until your function returns. Copy the    */
/* bytes if you need them later.                                        */
/* ------------------------------------------------------------------ */

/* A peer offers you a file. Call ngcft_answer(), now or later.
 * You also get this for a file that you requested.
 *
 * filename always ends with a null byte that is not counted in
 * filename_length. It is always valid UTF-8. filename_length is 0 if there
 * is no name.
 * SECURITY: the peer picked this name. Before you save a file with it,
 * remove slashes, backslashes, ".." and control characters. The peer also
 * picked file_size. It can be any number, so check it before you allocate
 * memory or disk space. */
typedef void ngcft_on_offer_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                               const uint8_t *receiver_key, const uint8_t *file_id,
                               uint32_t kind, uint64_t file_size, const uint8_t *filename,
                               size_t filename_length, void *user_data);

/* A peer asks for a file. If you want to send it, call ngcft_offer() with the
 * same 4 IDs and return true. Return false if you do not have the file.
 * If you need time, return true and call ngcft_offer() later. The peer
 * repeats its request, so you can get this again. */
typedef bool ngcft_on_request_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                                 const uint8_t *receiver_key, const uint8_t *file_id,
                                 void *user_data);

/* Fill data with exactly length bytes of the file, from position. You can be
 * asked for the same position again, if a packet was lost.
 * Return false if you can not read the file. Then the transfer ends. */
typedef bool ngcft_on_read_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                              const uint8_t *receiver_key, const uint8_t *file_id,
                              uint64_t position, uint8_t *data, size_t length, void *user_data);

/* Write these bytes into the file at position. The positions come in order,
 * without gaps. But it can start again at 0: then overwrite the old bytes.
 * Return false if you can not write the file. Then the transfer ends. */
typedef bool ngcft_on_write_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                               const uint8_t *receiver_key, const uint8_t *file_id,
                               uint64_t position, const uint8_t *data, size_t length,
                               void *user_data);

/* The transfer has ended. This is called exactly once for each transfer that
 * you offered or requested, or that you got ngcft_on_offer_cb for. After this
 * call no other callback comes for this transfer. */
typedef void ngcft_on_ended_cb(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                               const uint8_t *receiver_key, const uint8_t *file_id,
                               NGCFT_End_Reason reason, void *user_data);

/* Set your callbacks. NULL removes a callback. user_data is given back to you. */
void ngcft_set_on_offer_cb(NGCFT *ft, ngcft_on_offer_cb *callback, void *user_data);
void ngcft_set_on_request_cb(NGCFT *ft, ngcft_on_request_cb *callback, void *user_data);
void ngcft_set_on_read_cb(NGCFT *ft, ngcft_on_read_cb *callback, void *user_data);
void ngcft_set_on_write_cb(NGCFT *ft, ngcft_on_write_cb *callback, void *user_data);
void ngcft_set_on_ended_cb(NGCFT *ft, ngcft_on_ended_cb *callback, void *user_data);

#ifdef __cplusplus
}
#endif

#endif /* NGCFT_H */
