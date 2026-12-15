/*
 * ngcft.c - file transfers over Tox NGC group custom packets, in pure C.
 *
 * Read ngcft.h first (especially the THREAD SAFETY CONTRACT).
 *
 * How this file is organized (top to bottom):
 *   1. constants, logging, small helpers
 *   2. internal structs (slots, transfers, peers, events, context)
 *   3. the lock / event-queue / dispatcher machinery  <-- the heart
 *   4. little-endian wire helpers and packet senders
 *   5. lookup / alloc / free helpers for peers and transfers
 *   6. incoming packet handlers (run WITH the lock held)
 *   7. ngcft_iterate logic (runs WITH the lock held)
 *   8. callback firing + "pull" completions (run WITHOUT the lock)
 *   9. public API wrappers (thin: ngcft_enter, lock, work, unlock, dispatch)
 *
 * The golden rules used everywhere:
 *   - Internal state is only touched while ft->lock is held.
 *   - User callbacks are only called while ft->lock is NOT held.
 *   - Events carry COPIES of all data, never pointers into state,
 *     so a transfer can be freed while its events are still queued.
 *   - Every malloc is checked. Every wire read is bounds-checked.
 *   - No assert(), no abort(): bad input is logged and ignored.
 */

/* Feature-test macros must precede every system header so that
 * clock_gettime() and CLOCK_MONOTONIC are visible in strict C99 mode.
 * Skip the define when the build already chose its own feature set. */
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && !defined(_XOPEN_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ngcft.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

/* Monotonic millisecond counter: never goes backwards and is not
 * affected by wall-clock changes (NTP, user setting the date, ...).
 * POSIX: CLOCK_MONOTONIC (Linux, BSD, macOS 10.12+).
 * Windows: GetTickCount64 (Vista+). */
static uint64_t ngcft_current_time_monotonic(void)
{
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timespec clock_mono;
    clock_gettime(CLOCK_MONOTONIC, &clock_mono);
    return 1000ULL * (uint64_t)clock_mono.tv_sec
           + (uint64_t)(clock_mono.tv_nsec / 1000000L);
#endif
}

/* ================================================================== */
/* 1. constants, logging, helpers                                      */
/* ================================================================== */

/* Wire packet ids (first byte of every custom packet). 0x88..0x8C are
 * compatible with Green-Sky/tox_ngc_ft1. 0xB0..0xB2 are new here.
 * 0x89 was the INIT of tox_ngc_ft1. ngcft ignores it and uses 0xB2.
 * Do NOT use 0x8D..0x91, 0xA0 or 0xA6 for new packets: solanaceae_ngc_ft1
 * already uses them (0x8D = FT1_MESSAGE, 0x8E = FT1_HAVE, ...). */
#define NGCFT_PKT_REQUEST    0x88
#define NGCFT_PKT_INIT_ACK   0x8A
#define NGCFT_PKT_DATA       0x8B
#define NGCFT_PKT_DATA_ACK   0x8C
#define NGCFT_PKT_STOP       0xB0
#define NGCFT_PKT_INIT_DENY  0xB1
#define NGCFT_PKT_INIT       0xB2

/* Public Tox custom packet size cap (from tox.h of the fork). */
#define NGCFT_MAX_PACKET 1373

/* How many received sequence ids we bundle into one DATA_ACK. */
#define NGCFT_ACK_BUNDLE 3

/* Default option values. */
#define NGCFT_DEFAULT_INIT_RETRY 10.0f
#define NGCFT_DEFAULT_GIVE_UP    30.0f
#define NGCFT_DEFAULT_WINDOW     32

/* Define NGCFT_DEBUG at compile time to get chatty logs on stderr. */
#if defined(NGCFT_DEBUG)
#define NGCFT_LOG(...) fprintf(stderr, "ngcft: " __VA_ARGS__)
#else
#define NGCFT_LOG(...) ((void)0)
#endif

/* ================================================================== */
/* 2. internal structs                                                 */
/* ================================================================== */

/* One chunk on the sending side. It lives in a fixed array inside the
 * transfer, so no per-chunk allocation is needed. */
typedef enum ngcft_slot_state
{
    NGCFT_SLOT_FREE = 0,   /* empty, usable for a new chunk */
    NGCFT_SLOT_FILLING,    /* app callback is filling it right now (queued) */
    NGCFT_SLOT_SENT        /* on the wire, waiting for an ack */
} ngcft_slot_state;

typedef struct ngcft_send_slot
{
    ngcft_slot_state state;
    uint16_t seq_id;
    size_t data_size;
    float sent_at;                    /* ft->now when last (re)sent */
    uint8_t data[NGCFT_CHUNK_SIZE];
} ngcft_send_slot;

typedef enum ngcft_send_state
{
    NGCFT_SEND_INIT_SENT = 0,  /* offer sent, waiting for INIT_ACK */
    NGCFT_SEND_SENDING,        /* accepted, pulling + sending chunks */
    NGCFT_SEND_FINISHING       /* all bytes pulled, waiting for last acks */
} ngcft_send_state;

typedef struct ngcft_send_transfer
{
    struct ngcft_send_transfer *next;
    uint8_t transfer_id;
    uint32_t generation;      /* guards against transfer_id reuse */
    uint32_t file_kind;
    uint8_t file_id[NGCFT_FILE_ID_SIZE];
    uint8_t filename[NGCFT_MAX_FILENAME];   /* filled up with null bytes */
    uint64_t file_size;
    uint64_t pulled_bytes;    /* bytes already requested from the app */
    ngcft_send_state state;
    uint32_t inits_sent;
    float last_activity;      /* ft->now of last ack / state change */
    uint16_t next_seq_id;
    uint32_t window;          /* allowed chunks in flight (2..max) */
    uint32_t acks_since_grow;
    float srtt;               /* smoothed round trip time, 0 = unknown */
    ngcft_send_slot slots[NGCFT_MAX_WINDOW];
} ngcft_send_transfer;

/* One chunk on the receiving side, held until it can be delivered
 * in order. Indexed by (seq_id % NGCFT_MAX_WINDOW). */
typedef struct ngcft_recv_slot
{
    bool used;
    uint16_t seq_id;
    size_t data_size;
    uint8_t data[NGCFT_CHUNK_SIZE];
} ngcft_recv_slot;

typedef enum ngcft_recv_state
{
    NGCFT_RECV_PENDING_ACCEPT = 0,  /* app callback decision is queued */
    NGCFT_RECV_RECEIVING,           /* accepted, data may flow */
    NGCFT_RECV_DONE                 /* complete; linger to re-ack retransmits */
} ngcft_recv_state;

typedef struct ngcft_recv_transfer
{
    struct ngcft_recv_transfer *next;
    uint8_t transfer_id;
    uint32_t generation;
    uint32_t file_kind;
    uint8_t file_id[NGCFT_FILE_ID_SIZE];
    uint64_t file_size;
    uint64_t received_bytes;  /* bytes already delivered to the app */
    ngcft_recv_state state;
    float last_activity;
    uint16_t next_seq_id;     /* next seq we must deliver */
    uint16_t ack_ids[NGCFT_ACK_BUNDLE];
    size_t ack_count;
    ngcft_recv_slot ring[NGCFT_MAX_WINDOW];
} ngcft_recv_transfer;

typedef struct ngcft_peer
{
    struct ngcft_peer *next;
    uint32_t group_number;      /* routing slot (REUSABLE, not an identity) */
    uint32_t peer_id;           /* routing slot (REUSABLE, not an identity) */
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];   /* stable group identity */
    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];   /* stable peer identity */
    ngcft_send_transfer *sends;
    ngcft_recv_transfer *recvs;
    uint8_t next_transfer_id;  /* rotation hint for id allocation */
} ngcft_peer;

/* A queued callback. Everything the callback needs is COPIED here,
 * including the callback pointer itself (captured at enqueue time).
 * That is what makes it safe to free transfers while events wait. */
typedef enum ngcft_event_kind
{
    NGCFT_EV_RECV_REQUEST = 0,
    NGCFT_EV_RECV_INIT,       /* "pull": needs the app's bool answer */
    NGCFT_EV_SEND_DATA,       /* "pull": needs the app to fill data[] */
    NGCFT_EV_RECV_DATA,
    NGCFT_EV_ENDED,
    NGCFT_EV_CUSTOM_PACKET
} ngcft_event_kind;

typedef union ngcft_event_callback
{
    ngcft_recv_request_cb *recv_request;
    ngcft_recv_init_cb *recv_init;
    ngcft_send_data_cb *send_data;
    ngcft_recv_data_cb *recv_data;
    ngcft_ended_cb *ended;
    ngcft_packet_cb *custom;
} ngcft_event_callback;

typedef struct ngcft_event
{
    struct ngcft_event *next;
    ngcft_event_kind kind;
    Tox *tox;
    ngcft_event_callback cb;
    void *user_data;
    uint32_t group_number;
    uint32_t peer_id;
    uint32_t file_kind;
    uint8_t transfer_id;
    uint32_t generation;
    uint16_t seq_id;
    uint64_t offset;        /* data offset; file_size for NGCFT_EV_RECV_INIT */
    size_t data_size;
    NGCFT_End_Reason reason;
    uint8_t packet_id;      /* NGCFT_EV_CUSTOM_PACKET */
    uint8_t file_id[NGCFT_FILE_ID_SIZE];
    uint8_t filename[NGCFT_MAX_FILENAME + 1];   /* +1: always zero terminated */
    size_t filename_size;
    uint8_t data[NGCFT_MAX_PACKET];
} ngcft_event;

struct NGCFT
{
    pthread_mutex_t lock;       /* PLAIN mutex, never recursive */
    pthread_cond_t idle_cond;   /* signaled when the context goes idle */
    bool dying;                 /* set by kill: refuse new work */
    uint32_t active_calls;      /* public calls in flight (incl. dispatch) */
    bool dispatching;           /* one dispatcher at a time */
    bool in_callback;           /* true while user code runs */
    pthread_t callback_thread;  /* who is running user code right now */

    float now;                  /* virtual clock, seconds (iterate only) */
    uint64_t last_clock_ms;     /* last monotonic reading, milliseconds */
    NGCFT_Options options;
    uint32_t next_generation;

    ngcft_peer *peers;
    ngcft_event *queue_head;
    ngcft_event *queue_tail;

    ngcft_recv_request_cb *cb_recv_request;
    ngcft_recv_init_cb *cb_recv_init;
    ngcft_send_data_cb *cb_send_data;
    ngcft_recv_data_cb *cb_recv_data;
    ngcft_ended_cb *cb_ended;
    void *ud_recv_request;
    void *ud_recv_init;
    void *ud_send_data;
    void *ud_recv_data;
    void *ud_ended;

    ngcft_packet_cb *packet_handlers[256];
    void *packet_ud[256];
};

/* ================================================================== */
/* 3. lock / event queue / dispatcher machinery                        */
/* ================================================================== */

/* Enter a public API call. Returns false if the context is dying.
 * The count keeps kill() from freeing memory under our feet. */
static bool ngcft_enter(NGCFT *ft)
{
    if (ft == NULL)
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);

    if (ft->dying)
    {
        pthread_mutex_unlock(&ft->lock);
        return false;
    }

    ft->active_calls++;
    pthread_mutex_unlock(&ft->lock);
    return true;
}

/* Leave a public API call (after its dispatch step). */
static void ngcft_leave(NGCFT *ft)
{
    pthread_mutex_lock(&ft->lock);
    ft->active_calls--;

    if (ft->active_calls == 0)
    {
        pthread_cond_broadcast(&ft->idle_cond);
    }

    pthread_mutex_unlock(&ft->lock);
}

/* Allocate a zeroed event. Zeroing matters: the data buffer goes over
 * the network, so it must never contain leftover heap bytes. */
static ngcft_event *ngcft_new_event(ngcft_event_kind kind)
{
    ngcft_event *ev = (ngcft_event *)calloc(1, sizeof(ngcft_event));

    if (ev != NULL)
    {
        ev->kind = kind;
    }

    return ev;
}

/* Append an event. Called WITH the lock held. Takes ownership of ev. */
static void ngcft_enqueue_event(NGCFT *ft, ngcft_event *ev)
{
    ev->next = NULL;

    if (ft->queue_tail == NULL)
    {
        ft->queue_head = ev;
        ft->queue_tail = ev;
    }
    else
    {
        ft->queue_tail->next = ev;
        ft->queue_tail = ev;
    }
}

/* Forward declarations for the dispatcher (defined in section 8). */
static void ngcft_fire_event(NGCFT *ft, ngcft_event *ev);

/* Fire queued callbacks WITHOUT the lock. Only one thread dispatches
 * at a time (the dispatching flag). If a callback calls back into the
 * API, that nested call sees the flag and leaves its events for us,
 * so ordering stays FIFO and no lock is ever held recursively. */
static void ngcft_dispatch_events(NGCFT *ft)
{
    pthread_mutex_lock(&ft->lock);

    if (ft->dispatching || ft->dying)
    {
        pthread_mutex_unlock(&ft->lock);
        return;
    }

    ft->dispatching = true;
    pthread_mutex_unlock(&ft->lock);

    for (;;)
    {
        pthread_mutex_lock(&ft->lock);
        ngcft_event *ev = ft->queue_head;

        if (ev != NULL)
        {
            ft->queue_head = ev->next;

            if (ft->queue_head == NULL)
            {
                ft->queue_tail = NULL;
            }
        }

        pthread_mutex_unlock(&ft->lock);

        if (ev == NULL)
        {
            break;
        }

        ngcft_fire_event(ft, ev);   /* user code runs here, NO lock held */
        free(ev);
    }

    pthread_mutex_lock(&ft->lock);
    ft->dispatching = false;
    pthread_cond_broadcast(&ft->idle_cond);
    pthread_mutex_unlock(&ft->lock);
}

/* ================================================================== */
/* 4. wire helpers and packet senders (all called WITH the lock)       */
/* ================================================================== */

static void ngcft_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void ngcft_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void ngcft_put_u64(uint8_t *p, uint64_t v)
{
    ngcft_put_u32(p, (uint32_t)(v & 0xffffffffu));
    ngcft_put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t ngcft_get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t ngcft_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t ngcft_get_u64(const uint8_t *p)
{
    return (uint64_t)ngcft_get_u32(p) | ((uint64_t)ngcft_get_u32(p + 4) << 32);
}

/* One place where we talk to Tox. Failures are logged, never fatal:
 * the retry logic in iterate() covers lost control packets. */
static bool ngcft_send_raw(Tox *tox, uint32_t group_number, uint32_t peer_id,
                     bool lossless, const uint8_t *data, size_t length)
{
    Tox_Err_Group_Send_Custom_Private_Packet err;
    bool ok = tox_group_send_custom_private_packet(
                  tox, group_number, peer_id, lossless, data, length, &err);

    if (!ok)
    {
        NGCFT_LOG("send failed (err=%d, lossless=%d, len=%zu)\n",
                   (int)err, (int)lossless, length);
    }

    return ok;
}

/* Length of a filename: it ends at the first null byte, or at the end of
 * the field if there is no null byte. */
static size_t ngcft_filename_length(const uint8_t *filename, size_t max_length)
{
    size_t length = 0;

    while (length < max_length && filename[length] != 0)
    {
        length++;
    }

    return length;
}

/* Size of the UTF-8 character at p (1 to 4 bytes), or 0 if it is broken.
 * bytes_left says how many bytes may be read. */
static size_t ngcft_utf8_char_size(const uint8_t *p, size_t bytes_left)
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
static void ngcft_fix_utf8(uint8_t *text, size_t length)
{
    size_t pos = 0;

    while (pos < length)
    {
        size_t char_size = ngcft_utf8_char_size(text + pos, length - pos);

        if (char_size == 0)
        {
            text[pos] = '_';
            char_size = 1;
        }

        pos += char_size;
    }
}

static void ngcft_send_request_pkt(Tox *tox, uint32_t g, uint32_t p,
                             uint32_t kind, const uint8_t *id)
{
    uint8_t buf[1 + 4 + NGCFT_FILE_ID_SIZE];
    size_t len = 0;
    buf[len++] = NGCFT_PKT_REQUEST;
    ngcft_put_u32(buf + len, kind);
    len += 4;
    memcpy(buf + len, id, NGCFT_FILE_ID_SIZE);
    len += NGCFT_FILE_ID_SIZE;
    ngcft_send_raw(tox, g, p, true, buf, len);   /* control: lossless */
}

static void ngcft_send_init_pkt(Tox *tox, uint32_t g, uint32_t p,
                          const ngcft_send_transfer *t)
{
    uint8_t buf[1 + 4 + 8 + 1 + NGCFT_FILE_ID_SIZE + NGCFT_MAX_FILENAME];
    size_t len = 0;
    buf[len++] = NGCFT_PKT_INIT;
    ngcft_put_u32(buf + len, t->file_kind);
    len += 4;
    ngcft_put_u64(buf + len, t->file_size);
    len += 8;
    buf[len++] = t->transfer_id;
    memcpy(buf + len, t->file_id, NGCFT_FILE_ID_SIZE);
    len += NGCFT_FILE_ID_SIZE;
    memcpy(buf + len, t->filename, NGCFT_MAX_FILENAME);
    len += NGCFT_MAX_FILENAME;
    ngcft_send_raw(tox, g, p, true, buf, len);   /* control: lossless */
}

static void ngcft_send_init_ack_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf)
{
    uint8_t buf[2];
    buf[0] = NGCFT_PKT_INIT_ACK;
    buf[1] = tf;
    ngcft_send_raw(tox, g, p, true, buf, sizeof(buf));
}

static void ngcft_send_init_deny_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf)
{
    uint8_t buf[2];
    buf[0] = NGCFT_PKT_INIT_DENY;
    buf[1] = tf;
    ngcft_send_raw(tox, g, p, true, buf, sizeof(buf));
}

static void ngcft_send_data_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                          uint16_t seq, const uint8_t *data, size_t data_size)
{
    uint8_t buf[1 + 1 + 2 + NGCFT_CHUNK_SIZE];
    size_t len = 0;
    buf[len++] = NGCFT_PKT_DATA;
    buf[len++] = tf;
    ngcft_put_u16(buf + len, seq);
    len += 2;
    memcpy(buf + len, data, data_size);
    len += data_size;
    ngcft_send_raw(tox, g, p, false, buf, len);  /* data: lossy on purpose */
}

static void ngcft_send_data_ack_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                              const uint16_t *seqs, size_t count)
{
    uint8_t buf[1 + 1 + 2 * NGCFT_ACK_BUNDLE];
    size_t len = 0;
    buf[len++] = NGCFT_PKT_DATA_ACK;
    buf[len++] = tf;

    /* never bundle more acks than fit into the packet buffer */
    if (count > NGCFT_ACK_BUNDLE)
    {
        count = NGCFT_ACK_BUNDLE;
    }

    for (size_t i = 0; i < count; i++)
    {
        ngcft_put_u16(buf + len, seqs[i]);
        len += 2;
    }

    ngcft_send_raw(tox, g, p, false, buf, len);  /* acks: lossy, they repeat */
}

static void ngcft_send_stop_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                          uint8_t reason)
{
    uint8_t buf[3];
    buf[0] = NGCFT_PKT_STOP;
    buf[1] = tf;
    buf[2] = reason;
    ngcft_send_raw(tox, g, p, true, buf, sizeof(buf));
}

/* ================================================================== */
/* 5. lookup / alloc / free helpers (WITH the lock)                    */
/* ================================================================== */

/* Resolve the STABLE identity behind a (group, peer) slot pair: the
 * group chat id and the peer's public key. Group numbers and peer ids
 * are reusable slots - after a group is deleted or a peer leaves, the
 * same numbers can belong to somebody completely different. Returns
 * false when the group or the peer does not exist (any more). */
static bool ngcft_resolve_identity(Tox *tox, uint32_t g, uint32_t p,
                                   uint8_t *chat_id, uint8_t *public_key)
{
    Tox_Err_Group_State_Queries cerr;

    if (!tox_group_get_chat_id(tox, g, chat_id, &cerr))
    {
        return false;
    }

    Tox_Err_Group_Peer_Query perr;

    if (!tox_group_peer_get_public_key(tox, g, p, public_key, &perr))
    {
        return false;
    }

    return true;
}

/* Find the peer for a slot pair ONLY if the slot still belongs to the
 * identity the peer was bound to. A reused slot never matches. */
static ngcft_peer *ngcft_find_peer(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p)
{
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];
    bool resolved = ngcft_resolve_identity(tox, g, p, chat_id, public_key);

    for (ngcft_peer *it = ft->peers; it != NULL; it = it->next)
    {
        if (it->group_number == g && it->peer_id == p)
        {
            if (!resolved)
            {
                return NULL;    /* the slot is dead */
            }

            if (memcmp(it->chat_id, chat_id, TOX_GROUP_CHAT_ID_SIZE) == 0
                && memcmp(it->public_key, public_key, TOX_PUBLIC_KEY_SIZE) == 0)
            {
                return it;
            }

            /* slot reused by a DIFFERENT group or peer: not ours */
        }
    }

    return NULL;
}

/* Look a peer up by its STABLE identity, or create it. If the same
 * identity reconnects through a new slot pair, only the routing is
 * updated - the transfers legitimately belong to the same peer. */
static ngcft_peer *ngcft_get_peer(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p)
{
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];

    if (!ngcft_resolve_identity(tox, g, p, chat_id, public_key))
    {
        NGCFT_LOG("get_peer: group or peer does not exist\n");
        return NULL;
    }

    for (ngcft_peer *it = ft->peers; it != NULL; it = it->next)
    {
        if (memcmp(it->chat_id, chat_id, TOX_GROUP_CHAT_ID_SIZE) == 0
            && memcmp(it->public_key, public_key, TOX_PUBLIC_KEY_SIZE) == 0)
        {
            it->group_number = g;
            it->peer_id = p;
            return it;
        }
    }

    ngcft_peer *peer = (ngcft_peer *)calloc(1, sizeof(ngcft_peer));

    if (peer == NULL)
    {
        NGCFT_LOG("out of memory allocating peer\n");
        return NULL;
    }

    peer->group_number = g;
    peer->peer_id = p;
    memcpy(peer->chat_id, chat_id, TOX_GROUP_CHAT_ID_SIZE);
    memcpy(peer->public_key, public_key, TOX_PUBLIC_KEY_SIZE);
    peer->next = ft->peers;
    ft->peers = peer;
    return peer;
}

static ngcft_send_transfer *ngcft_find_send(ngcft_peer *peer, uint8_t tf)
{
    for (ngcft_send_transfer *it = peer->sends; it != NULL; it = it->next)
    {
        if (it->transfer_id == tf)
        {
            return it;
        }
    }

    return NULL;
}

static ngcft_recv_transfer *ngcft_find_recv(ngcft_peer *peer, uint8_t tf)
{
    for (ngcft_recv_transfer *it = peer->recvs; it != NULL; it = it->next)
    {
        if (it->transfer_id == tf)
        {
            return it;
        }
    }

    return NULL;
}

/* Pick a free transfer id. We check BOTH directions so a local
 * ngcft_stop(id) is unambiguous whenever we can make it so. */
static bool ngcft_alloc_transfer_id(ngcft_peer *peer, uint8_t *out)
{
    for (uint32_t i = 0; i < 256; i++)
    {
        uint8_t id = (uint8_t)((peer->next_transfer_id + i) % 256);

        if (ngcft_find_send(peer, id) == NULL && ngcft_find_recv(peer, id) == NULL)
        {
            peer->next_transfer_id = (uint8_t)((id + 1) % 256);
            *out = id;
            return true;
        }
    }

    return false;
}

static void ngcft_free_send(ngcft_peer *peer, ngcft_send_transfer *t)
{
    ngcft_send_transfer **link = &peer->sends;

    while (*link != NULL)
    {
        if (*link == t)
        {
            *link = t->next;
            free(t);
            return;
        }

        link = &(*link)->next;
    }
}

static void ngcft_free_recv(ngcft_peer *peer, ngcft_recv_transfer *t)
{
    ngcft_recv_transfer **link = &peer->recvs;

    while (*link != NULL)
    {
        if (*link == t)
        {
            *link = t->next;
            free(t);
            return;
        }

        link = &(*link)->next;
    }
}

static size_t ngcft_count_inflight(const ngcft_send_transfer *t)
{
    size_t n = 0;

    for (size_t i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        if (t->slots[i].state != NGCFT_SLOT_FREE)
        {
            n++;
        }
    }

    return n;
}

/* Queue an "ended" notification. The event copies everything, so the
 * caller may free the transfer right afterwards. */
static void ngcft_enqueue_ended(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                          uint8_t tf, NGCFT_End_Reason reason)
{
    if (ft->cb_ended == NULL)
    {
        return;   /* nobody listening */
    }

    ngcft_event *ev = ngcft_new_event(NGCFT_EV_ENDED);

    if (ev == NULL)
    {
        NGCFT_LOG("out of memory: ended event dropped\n");
        return;
    }

    ev->tox = tox;
    ev->cb.ended = ft->cb_ended;
    ev->user_data = ft->ud_ended;
    ev->group_number = g;
    ev->peer_id = p;
    ev->transfer_id = tf;
    ev->reason = reason;
    ngcft_enqueue_event(ft, ev);
}

/* ================================================================== */
/* 6. incoming packet handlers (WITH the lock)                         */
/* ================================================================== */

/* Every handler gets the payload AFTER the leading id byte. Every
 * read is bounds-checked with the "if (len - pos < need)" pattern. */

static void ngcft_handle_request(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                           const uint8_t *data, size_t len)
{
    size_t pos = 0;

    if (len - pos < 4)
    {
        return;
    }

    uint32_t kind = ngcft_get_u32(data + pos);
    pos += 4;

    if (len - pos != NGCFT_FILE_ID_SIZE)
    {
        NGCFT_LOG("request: file_id is not 32 bytes, dropped\n");
        return;
    }

    if (ft->cb_recv_request == NULL)
    {
        NGCFT_LOG("request: no callback registered\n");
        return;
    }

    ngcft_event *ev = ngcft_new_event(NGCFT_EV_RECV_REQUEST);

    if (ev == NULL)
    {
        NGCFT_LOG("out of memory: request event dropped\n");
        return;
    }

    ev->tox = tox;
    ev->cb.recv_request = ft->cb_recv_request;
    ev->user_data = ft->ud_recv_request;
    ev->group_number = g;
    ev->peer_id = p;
    ev->file_kind = kind;
    memcpy(ev->file_id, data + pos, NGCFT_FILE_ID_SIZE);
    ngcft_enqueue_event(ft, ev);
}

static void ngcft_handle_init(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                        const uint8_t *data, size_t len)
{
    size_t pos = 0;

    if (len - pos < 4)
    {
        return;
    }

    uint32_t kind = ngcft_get_u32(data + pos);
    pos += 4;

    if (len - pos < 8)
    {
        return;
    }

    uint64_t size = ngcft_get_u64(data + pos);
    pos += 8;

    if (len - pos < 1)
    {
        return;
    }

    uint8_t tf = data[pos];
    pos += 1;

    if (len - pos != NGCFT_FILE_ID_SIZE + NGCFT_MAX_FILENAME)
    {
        NGCFT_LOG("init: wrong packet length, dropped\n");
        return;
    }

    const uint8_t *file_id = data + pos;
    pos += NGCFT_FILE_ID_SIZE;

    /* 0 if the field has only null bytes: the peer sent no name */
    const uint8_t *filename = data + pos;
    size_t filename_size = ngcft_filename_length(filename, NGCFT_MAX_FILENAME);

    if (size == 0 || size > NGCFT_MAX_FILE_SIZE)
    {
        NGCFT_LOG("init: bad file size, denying\n");
        ngcft_send_init_deny_pkt(tox, g, p, tf);
        return;
    }

    ngcft_peer *peer = ngcft_get_peer(ft, tox, g, p);

    if (peer == NULL)
    {
        return;
    }

    ngcft_recv_transfer *existing = ngcft_find_recv(peer, tf);

    if (existing != NULL)
    {
        if (existing->state == NGCFT_RECV_RECEIVING)
        {
            /* Duplicate INIT (our ack was lost): ack again, do not
             * ask the app a second time. */
            existing->last_activity = ft->now;
            ngcft_send_init_ack_pkt(tox, g, p, tf);
            return;
        }

        if (existing->state == NGCFT_RECV_PENDING_ACCEPT)
        {
            /* The app decision is already queued. */
            return;
        }

        /* NGCFT_RECV_DONE: the old transfer finished; this is a new one
         * reusing the id. Drop the old leftover and start fresh. */
        ngcft_free_recv(peer, existing);
    }

    if (ft->cb_recv_init == NULL)
    {
        NGCFT_LOG("init: no callback registered, denying\n");
        ngcft_send_init_deny_pkt(tox, g, p, tf);
        return;
    }

    ngcft_recv_transfer *t = (ngcft_recv_transfer *)calloc(1, sizeof(ngcft_recv_transfer));

    if (t == NULL)
    {
        NGCFT_LOG("out of memory allocating recv transfer\n");
        return;   /* sender will retry INIT */
    }

    t->transfer_id = tf;
    t->generation = ft->next_generation++;
    t->file_kind = kind;
    memcpy(t->file_id, file_id, NGCFT_FILE_ID_SIZE);
    t->file_size = size;
    t->state = NGCFT_RECV_PENDING_ACCEPT;
    t->last_activity = ft->now;
    t->next = peer->recvs;
    peer->recvs = t;

    ngcft_event *ev = ngcft_new_event(NGCFT_EV_RECV_INIT);

    if (ev == NULL)
    {
        NGCFT_LOG("out of memory: init event dropped\n");
        ngcft_free_recv(peer, t);   /* sender will retry INIT */
        return;
    }

    ev->tox = tox;
    ev->cb.recv_init = ft->cb_recv_init;
    ev->user_data = ft->ud_recv_init;
    ev->group_number = g;
    ev->peer_id = p;
    ev->file_kind = kind;
    ev->transfer_id = tf;
    ev->generation = t->generation;
    ev->offset = size;   /* file_size travels in the offset field */
    memcpy(ev->file_id, file_id, NGCFT_FILE_ID_SIZE);
    memcpy(ev->filename, filename, filename_size);
    ngcft_fix_utf8(ev->filename, filename_size);   /* never trust the peer */
    ev->filename_size = filename_size;
    ngcft_enqueue_event(ft, ev);
}

static void ngcft_handle_init_ack(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                            const uint8_t *data, size_t len)
{
    (void)tox;

    if (len < 1)
    {
        return;
    }

    ngcft_peer *peer = ngcft_find_peer(ft, tox, g, p);

    if (peer == NULL)
    {
        return;
    }

    ngcft_send_transfer *t = ngcft_find_send(peer, data[0]);

    if (t == NULL || t->state != NGCFT_SEND_INIT_SENT)
    {
        return;
    }

    t->state = NGCFT_SEND_SENDING;
    t->last_activity = ft->now;
    /* iterate() will now start pulling chunks from the app. */
}

static void ngcft_handle_init_deny(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                             const uint8_t *data, size_t len)
{
    if (len < 1)
    {
        return;
    }

    ngcft_peer *peer = ngcft_find_peer(ft, tox, g, p);

    if (peer == NULL)
    {
        return;
    }

    ngcft_send_transfer *t = ngcft_find_send(peer, data[0]);

    if (t == NULL || t->state != NGCFT_SEND_INIT_SENT)
    {
        return;
    }

    ngcft_enqueue_ended(ft, tox, g, p, t->transfer_id, NGCFT_END_DENIED);
    ngcft_free_send(peer, t);
}

/* Deliver every chunk that is contiguous starting at next_seq_id.
 * On completion the transfer moves to NGCFT_RECV_DONE (it lingers to re-ack
 * retransmits in case our final ack was lost). */
static void ngcft_deliver_recv(NGCFT *ft, Tox *tox, ngcft_peer *peer, ngcft_recv_transfer *t)
{
    for (;;)
    {
        ngcft_recv_slot *slot = &t->ring[t->next_seq_id % NGCFT_MAX_WINDOW];

        if (!slot->used || slot->seq_id != t->next_seq_id)
        {
            return;   /* hole: wait for the missing chunk */
        }

        if (ft->cb_recv_data != NULL)
        {
            ngcft_event *ev = ngcft_new_event(NGCFT_EV_RECV_DATA);

            if (ev == NULL)
            {
                /* Out of memory: ngcft_leave the chunk in the ring and try
                 * again on the next iterate. Nothing is lost. */
                NGCFT_LOG("out of memory: delivery postponed\n");
                return;
            }

            ev->tox = tox;
            ev->cb.recv_data = ft->cb_recv_data;
            ev->user_data = ft->ud_recv_data;
            ev->group_number = peer->group_number;
            ev->peer_id = peer->peer_id;
            ev->transfer_id = t->transfer_id;
            ev->offset = t->received_bytes;
            ev->data_size = slot->data_size;
            memcpy(ev->data, slot->data, slot->data_size);
            ngcft_enqueue_event(ft, ev);
        }

        slot->used = false;
        t->received_bytes += slot->data_size;
        t->next_seq_id++;
        t->last_activity = ft->now;

        if (t->received_bytes == t->file_size)
        {
            ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                          t->transfer_id, NGCFT_END_COMPLETED);
            t->state = NGCFT_RECV_DONE;
            return;
        }
    }
}

/* Remember a received seq id and send a bundled ack for the last few.
 * Called for new chunks AND for duplicates, so the sender always gets
 * fresh acks and stops retransmitting. */
static void ngcft_ack_received(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                         ngcft_recv_transfer *t, uint16_t seq)
{
    if (t->ack_count < NGCFT_ACK_BUNDLE)
    {
        t->ack_ids[t->ack_count] = seq;
        t->ack_count++;
    }
    else
    {
        for (size_t i = 0; i + 1 < NGCFT_ACK_BUNDLE; i++)
        {
            t->ack_ids[i] = t->ack_ids[i + 1];
        }

        t->ack_ids[NGCFT_ACK_BUNDLE - 1] = seq;
    }

    ngcft_send_data_ack_pkt(tox, g, p, t->transfer_id, t->ack_ids, t->ack_count);
    t->last_activity = ft->now;
}

static void ngcft_handle_data(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                        const uint8_t *data, size_t len)
{
    size_t pos = 0;

    if (len - pos < 1)
    {
        return;
    }

    uint8_t tf = data[pos];
    pos += 1;

    if (len - pos < 2)
    {
        return;
    }

    uint16_t seq = ngcft_get_u16(data + pos);
    pos += 2;
    size_t payload = len - pos;

    if (payload == 0 || payload > NGCFT_CHUNK_SIZE)
    {
        return;
    }

    ngcft_peer *peer = ngcft_find_peer(ft, tox, g, p);

    if (peer == NULL)
    {
        return;
    }

    ngcft_recv_transfer *t = ngcft_find_recv(peer, tf);

    if (t == NULL)
    {
        return;   /* unknown transfer */
    }

    if (t->state == NGCFT_RECV_DONE)
    {
        /* Retransmit after completion (our final ack was lost):
         * re-ack so the sender can finish too. */
        ngcft_ack_received(ft, tox, g, p, t, seq);
        return;
    }

    if (t->state != NGCFT_RECV_RECEIVING)
    {
        return;   /* accept still pending */
    }

    /* A retransmit of a chunk we already delivered: just ack again.
     * Storing it would occupy a ring slot forever (seq numbers do not
     * wrap inside one transfer, so a plain comparison is safe). */
    if (seq < t->next_seq_id)
    {
        ngcft_ack_received(ft, tox, g, p, t, seq);
        return;
    }

    ngcft_recv_slot *slot = &t->ring[seq % NGCFT_MAX_WINDOW];

    if (slot->used)
    {
        if (slot->seq_id != seq)
        {
            /* Ring collision: should not happen with a well-behaved
             * sender (window <= ring size). Drop safely. */
            NGCFT_LOG("data: ring collision, dropped\n");
            return;
        }

        /* Duplicate (retransmit we already have): just ack again. */
    }
    else
    {
        slot->used = true;
        slot->seq_id = seq;
        slot->data_size = payload;
        memcpy(slot->data, data + pos, payload);
    }

    ngcft_ack_received(ft, tox, g, p, t, seq);
    ngcft_deliver_recv(ft, tox, peer, t);
}

static void ngcft_handle_data_ack(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                            const uint8_t *data, size_t len)
{
    size_t pos = 0;

    if (len - pos < 1)
    {
        return;
    }

    uint8_t tf = data[pos];
    pos += 1;
    size_t seq_bytes = len - pos;

    if (seq_bytes == 0 || (seq_bytes % 2) != 0
        || (seq_bytes / 2) > NGCFT_MAX_WINDOW)
    {
        return;
    }

    ngcft_peer *peer = ngcft_find_peer(ft, tox, g, p);

    if (peer == NULL)
    {
        return;
    }

    ngcft_send_transfer *t = ngcft_find_send(peer, tf);

    if (t == NULL
        || (t->state != NGCFT_SEND_SENDING && t->state != NGCFT_SEND_FINISHING))
    {
        return;
    }

    t->last_activity = ft->now;

    while (pos < len)
    {
        uint16_t seq = ngcft_get_u16(data + pos);
        pos += 2;

        for (size_t i = 0; i < NGCFT_MAX_WINDOW; i++)
        {
            ngcft_send_slot *slot = &t->slots[i];

            if (slot->state != NGCFT_SLOT_SENT || slot->seq_id != seq)
            {
                continue;
            }

            /* Round trip sample -> smoothed RTT (like TCP).
             * The virtual clock only moves in iterate(), so on fast
             * links an ack can land in the same tick: clamp to a tiny
             * positive value, otherwise srtt would stay 0 forever and
             * retransmission (which needs srtt > 0) would never run. */
            float rtt = ft->now - slot->sent_at;

            if (rtt < 0.001f)
            {
                rtt = 0.001f;
            }

            /* Clamp huge samples: they are scheduling noise (slow
             * dispatch, debugger pauses), not real path delay, and
             * would inflate the retransmit timeout for a long time. */
            if (rtt > 2.0f)
            {
                rtt = 2.0f;
            }

            if (t->srtt == 0.0f)
            {
                t->srtt = rtt;
            }
            else
            {
                t->srtt = 0.875f * t->srtt + 0.125f * rtt;
            }

            slot->state = NGCFT_SLOT_FREE;

            /* Gentle additive increase: one full window of acks
             * earns one more chunk of window. */
            t->acks_since_grow++;

            if (t->acks_since_grow >= t->window
                && t->window < ft->options.max_window_chunks)
            {
                t->window++;
                t->acks_since_grow = 0;
            }

            break;
        }
    }

    if (t->pulled_bytes == t->file_size && ngcft_count_inflight(t) == 0)
    {
        ngcft_enqueue_ended(ft, tox, g, p, t->transfer_id, NGCFT_END_COMPLETED);
        ngcft_free_send(peer, t);
    }
}

static void ngcft_handle_stop(NGCFT *ft, Tox *tox, uint32_t g, uint32_t p,
                        const uint8_t *data, size_t len)
{
    if (len < 1)
    {
        return;
    }

    uint8_t tf = data[0];
    ngcft_peer *peer = ngcft_find_peer(ft, tox, g, p);

    if (peer == NULL)
    {
        return;
    }

    ngcft_send_transfer *st = ngcft_find_send(peer, tf);

    if (st != NULL)
    {
        ngcft_enqueue_ended(ft, tox, g, p, tf, NGCFT_END_STOPPED_REMOTE);
        ngcft_free_send(peer, st);
        return;
    }

    ngcft_recv_transfer *rt = ngcft_find_recv(peer, tf);

    if (rt != NULL)
    {
        /* A leftover NGCFT_RECV_DONE transfer already sent its ended event. */
        if (rt->state != NGCFT_RECV_DONE)
        {
            ngcft_enqueue_ended(ft, tox, g, p, tf, NGCFT_END_STOPPED_REMOTE);
        }

        ngcft_free_recv(peer, rt);
    }
}

/* ================================================================== */
/* 7. iterate (WITH the lock)                                          */
/* ================================================================== */

static float ngcft_retransmit_timeout(const ngcft_send_transfer *t, float give_up_timeout)
{
    float rto = 2.5f * t->srtt;

    if (rto < 0.25f)
    {
        rto = 0.25f;
    }

    /* Never retransmit slower than we give up: cap well below the
     * give-up timeout so at least a few attempts always happen. */
    float cap = give_up_timeout / 4.0f;

    if (rto > cap)
    {
        rto = cap;
    }

    return rto;
}

static void ngcft_iterate_send_transfer(NGCFT *ft, Tox *tox, ngcft_peer *peer,
                                  ngcft_send_transfer *t)
{
    if (t->state == NGCFT_SEND_INIT_SENT)
    {
        if (ft->now - t->last_activity >= ft->options.init_retry_timeout)
        {
            if (t->inits_sent >= 3)
            {
                ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                              t->transfer_id, NGCFT_END_TIMEOUT);
                ngcft_free_send(peer, t);
                return;
            }

            ngcft_send_init_pkt(tox, peer->group_number, peer->peer_id, t);
            t->inits_sent++;
            t->last_activity = ft->now;
        }

        return;
    }

    /* SENDING or FINISHING */
    if (ft->now - t->last_activity >= ft->options.give_up_timeout)
    {
        ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                      t->transfer_id, NGCFT_END_TIMEOUT);
        ngcft_free_send(peer, t);
        return;
    }

    /* Retransmit chunks whose ack is overdue. Before the first ack
     * there is no RTT estimate: use a conservative 1 second initial
     * timeout (like TCP), so a transfer whose very first chunks were
     * all lost still recovers instead of waiting for give_up. */
    float rto = 1.0f;

    if (t->srtt > 0.0f)
    {
        rto = ngcft_retransmit_timeout(t, ft->options.give_up_timeout);
    }

    for (size_t i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        ngcft_send_slot *slot = &t->slots[i];

        if (slot->state == NGCFT_SLOT_SENT && ft->now - slot->sent_at > rto)
        {
            ngcft_send_data_pkt(tox, peer->group_number, peer->peer_id,
                          t->transfer_id, slot->seq_id,
                          slot->data, slot->data_size);
            slot->sent_at = ft->now;

            /* Loss signal: multiplicative decrease. */
            t->window = t->window / 2;

            if (t->window < 2)
            {
                t->window = 2;
            }

            t->acks_since_grow = 0;
        }
    }

    /* Pull new chunks from the app while the window has room.
     *
     * IMPORTANT: we limit the SPAN of outstanding sequence numbers,
     * not just their count. The receiver buffers out-of-order chunks
     * in a ring of NGCFT_MAX_WINDOW slots indexed by (seq % ring).
     * If one early chunk stays lost while later ones are acked, a
     * count-only window would keep pulling new seqs forever and the
     * receiver's ring would overflow (collisions -> deadlock).
     * Every seq below the oldest unacked one is acked, hence received,
     * hence already delivered in order - so the receiver's undelivered
     * span is always within [oldest_unacked, next_seq_id). */
    if (t->state == NGCFT_SEND_SENDING && ft->cb_send_data != NULL)
    {
        uint16_t min_unacked = t->next_seq_id;

        for (size_t i = 0; i < NGCFT_MAX_WINDOW; i++)
        {
            if (t->slots[i].state != NGCFT_SLOT_FREE && t->slots[i].seq_id < min_unacked)
            {
                min_unacked = t->slots[i].seq_id;
            }
        }

        while (ngcft_count_inflight(t) < t->window
               && (uint16_t)(t->next_seq_id - min_unacked) < NGCFT_MAX_WINDOW
               && t->pulled_bytes < t->file_size)
        {
            ngcft_send_slot *slot = NULL;

            for (size_t i = 0; i < NGCFT_MAX_WINDOW; i++)
            {
                if (t->slots[i].state == NGCFT_SLOT_FREE)
                {
                    slot = &t->slots[i];
                    break;
                }
            }

            if (slot == NULL)
            {
                break;
            }

            uint64_t left = t->file_size - t->pulled_bytes;
            size_t chunk = NGCFT_CHUNK_SIZE;

            if (left < chunk)
            {
                chunk = (size_t)left;
            }

            ngcft_event *ev = ngcft_new_event(NGCFT_EV_SEND_DATA);

            if (ev == NULL)
            {
                NGCFT_LOG("out of memory: pull postponed\n");
                break;   /* retry next iterate */
            }

            ev->tox = tox;
            ev->cb.send_data = ft->cb_send_data;
            ev->user_data = ft->ud_send_data;
            ev->group_number = peer->group_number;
            ev->peer_id = peer->peer_id;
            ev->transfer_id = t->transfer_id;
            ev->generation = t->generation;
            ev->seq_id = t->next_seq_id;
            ev->offset = t->pulled_bytes;
            ev->data_size = chunk;
            /* ev->data stays zeroed until the app fills it. */
            ngcft_enqueue_event(ft, ev);

            slot->state = NGCFT_SLOT_FILLING;
            slot->seq_id = t->next_seq_id;
            slot->data_size = chunk;
            t->next_seq_id++;
            t->pulled_bytes += chunk;
        }

        if (t->pulled_bytes == t->file_size)
        {
            t->state = NGCFT_SEND_FINISHING;
        }
    }

    if (t->state == NGCFT_SEND_FINISHING && ngcft_count_inflight(t) == 0)
    {
        ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                      t->transfer_id, NGCFT_END_COMPLETED);
        ngcft_free_send(peer, t);
    }
}

/* End every transfer of a peer whose identity was lost: the group
 * was deleted, the peer left, or the slot pair was reused by a
 * different identity. Then unlink and free the peer. */
static void ngcft_kill_peer(NGCFT *ft, Tox *tox, ngcft_peer *peer)
{
    while (peer->sends != NULL)
    {
        ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                            peer->sends->transfer_id, NGCFT_END_PEER_LOST);
        ngcft_free_send(peer, peer->sends);
    }

    while (peer->recvs != NULL)
    {
        ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                            peer->recvs->transfer_id, NGCFT_END_PEER_LOST);
        ngcft_free_recv(peer, peer->recvs);
    }

    ngcft_peer **link = &ft->peers;

    while (*link != peer)
    {
        link = &(*link)->next;
    }

    *link = peer->next;
    free(peer);
}

static void ngcft_iterate_locked(NGCFT *ft, Tox *tox)
{
    if (tox == NULL)
    {
        return;
    }

    /* Measure the elapsed time ourselves from a monotonic millisecond
     * clock, so callers never have to do clock bookkeeping.
     *
     * Rollover safety: unsigned subtraction would stay correct even
     * across a counter wrap (now - last then gives the small true
     * difference). We still guard the backwards case explicitly: if a
     * reading is ever lower than the previous one (wrap instant, or a
     * platform clock that steps backwards), treat it as "no time
     * passed" and resync, so timers never see a huge bogus delta. */
    uint64_t now_ms = ngcft_current_time_monotonic();
    uint64_t elapsed_ms = 0;

    if (now_ms >= ft->last_clock_ms)
    {
        elapsed_ms = now_ms - ft->last_clock_ms;
    }

    ft->last_clock_ms = now_ms;

    float time_delta = (float)elapsed_ms / 1000.0f;

    /* Cap one step (e.g. after a debugger pause or system suspend) so
     * timers expire gradually instead of killing every transfer at
     * once. The next iterate continues from where we left off. */
    if (time_delta > 1.0f)
    {
        time_delta = 1.0f;
    }

    ft->now += time_delta;

    ngcft_peer *peer = ft->peers;

    while (peer != NULL)
    {
        /* Capture next BEFORE the body: the body may free the node. */
        ngcft_peer *next_peer = peer->next;

        /* SECURITY: revalidate that this slot pair still belongs to
         * the identity the transfers were bound to. If the group or
         * peer is gone, or the slots were reused by someone else, end
         * every transfer here - never send to or accept data for a
         * different identity. */
        uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
        uint8_t public_key[TOX_PUBLIC_KEY_SIZE];
        bool identity_ok =
            ngcft_resolve_identity(tox, peer->group_number, peer->peer_id,
                                   chat_id, public_key);

        if (identity_ok)
        {
            identity_ok =
                memcmp(peer->chat_id, chat_id, TOX_GROUP_CHAT_ID_SIZE) == 0
                && memcmp(peer->public_key, public_key, TOX_PUBLIC_KEY_SIZE) == 0;
        }

        if (!identity_ok)
        {
            ngcft_kill_peer(ft, tox, peer);
            peer = next_peer;
            continue;
        }

        ngcft_send_transfer *st = peer->sends;

        while (st != NULL)
        {
            ngcft_send_transfer *next = st->next;
            ngcft_iterate_send_transfer(ft, tox, peer, st);
            st = next;
        }

        ngcft_recv_transfer *rt = peer->recvs;

        while (rt != NULL)
        {
            ngcft_recv_transfer *next = rt->next;

            if (rt->state == NGCFT_RECV_PENDING_ACCEPT)
            {
                /* The app never answered (or events were lost). */
                if (ft->now - rt->last_activity >= ft->options.give_up_timeout)
                {
                    ngcft_free_recv(peer, rt);
                }
            }
            else if (rt->state == NGCFT_RECV_RECEIVING)
            {
                /* Retry deliveries postponed by OOM, then check age. */
                ngcft_deliver_recv(ft, tox, peer, rt);

                if (rt->state == NGCFT_RECV_RECEIVING
                    && ft->now - rt->last_activity >= ft->options.give_up_timeout)
                {
                    ngcft_enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                                  rt->transfer_id, NGCFT_END_TIMEOUT);
                    ngcft_free_recv(peer, rt);
                }
            }
            else
            {
                /* NGCFT_RECV_DONE: linger finished, clean up the leftover. */
                if (ft->now - rt->last_activity >= ft->options.give_up_timeout)
                {
                    ngcft_free_recv(peer, rt);
                }
            }

            rt = next;
        }

        peer = next_peer;
    }
}

/* ================================================================== */
/* 8. callback firing + pull completions (NO lock during user code)    */
/* ================================================================== */

/* After recv_init_cb returned: apply the accept/deny decision.
 * Re-validate everything: the transfer may be gone (stopped, timed
 * out) or the id may have been reused (generation check). */
static void ngcft_complete_recv_init(NGCFT *ft, const ngcft_event *ev, bool accept)
{
    pthread_mutex_lock(&ft->lock);
    ngcft_peer *peer = ngcft_find_peer(ft, ev->tox, ev->group_number, ev->peer_id);

    if (peer != NULL)
    {
        ngcft_recv_transfer *t = ngcft_find_recv(peer, ev->transfer_id);

        if (t != NULL && t->generation == ev->generation
            && t->state == NGCFT_RECV_PENDING_ACCEPT)
        {
            if (accept)
            {
                t->state = NGCFT_RECV_RECEIVING;
                t->last_activity = ft->now;
                ngcft_send_init_ack_pkt(ev->tox, ev->group_number, ev->peer_id,
                                  ev->transfer_id);
            }
            else
            {
                ngcft_send_init_deny_pkt(ev->tox, ev->group_number, ev->peer_id,
                                   ev->transfer_id);
                ngcft_free_recv(peer, t);
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
}

/* After send_data_cb filled the buffer: put the bytes into the slot
 * and send them. Same re-validation as above. */
static void ngcft_complete_send_data(NGCFT *ft, const ngcft_event *ev)
{
    pthread_mutex_lock(&ft->lock);
    ngcft_peer *peer = ngcft_find_peer(ft, ev->tox, ev->group_number, ev->peer_id);

    if (peer != NULL)
    {
        ngcft_send_transfer *t = ngcft_find_send(peer, ev->transfer_id);

        if (t != NULL && t->generation == ev->generation)
        {
            for (size_t i = 0; i < NGCFT_MAX_WINDOW; i++)
            {
                ngcft_send_slot *slot = &t->slots[i];

                if (slot->state == NGCFT_SLOT_FILLING && slot->seq_id == ev->seq_id)
                {
                    memcpy(slot->data, ev->data, slot->data_size);
                    slot->state = NGCFT_SLOT_SENT;
                    slot->sent_at = ft->now;
                    ngcft_send_data_pkt(ev->tox, ev->group_number, ev->peer_id,
                                  ev->transfer_id, slot->seq_id,
                                  slot->data, slot->data_size);
                    break;
                }
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
}

/* Fire one event. The lock is NOT held while user code runs; we only
 * take it briefly to mark "in callback" (so kill() can detect and
 * refuse a kill-from-callback instead of deadlocking). */
static void ngcft_fire_event(NGCFT *ft, ngcft_event *ev)
{
    pthread_mutex_lock(&ft->lock);
    ft->in_callback = true;
    ft->callback_thread = pthread_self();
    pthread_mutex_unlock(&ft->lock);

    switch (ev->kind)
    {
        case NGCFT_EV_RECV_REQUEST:
        {
            if (ev->cb.recv_request != NULL)
            {
                ev->cb.recv_request(ev->tox, ev->group_number, ev->peer_id,
                                    ev->file_kind, ev->file_id,
                                    NGCFT_FILE_ID_SIZE, ev->user_data);
            }

            break;
        }

        case NGCFT_EV_RECV_INIT:
        {
            bool accept = false;

            if (ev->cb.recv_init != NULL)
            {
                accept = ev->cb.recv_init(ev->tox, ev->group_number,
                                          ev->peer_id, ev->file_kind,
                                          ev->file_id, NGCFT_FILE_ID_SIZE,
                                          ev->transfer_id, ev->offset,
                                          ev->filename, ev->filename_size,
                                          ev->user_data);
            }

            ngcft_complete_recv_init(ft, ev, accept);
            break;
        }

        case NGCFT_EV_SEND_DATA:
        {
            if (ev->cb.send_data != NULL)
            {
                ev->cb.send_data(ev->tox, ev->group_number, ev->peer_id,
                                 ev->transfer_id, ev->offset, ev->data,
                                 ev->data_size, ev->user_data);
            }

            ngcft_complete_send_data(ft, ev);
            break;
        }

        case NGCFT_EV_RECV_DATA:
        {
            if (ev->cb.recv_data != NULL)
            {
                ev->cb.recv_data(ev->tox, ev->group_number, ev->peer_id,
                                 ev->transfer_id, ev->offset, ev->data,
                                 ev->data_size, ev->user_data);
            }

            break;
        }

        case NGCFT_EV_ENDED:
        {
            if (ev->cb.ended != NULL)
            {
                ev->cb.ended(ev->tox, ev->group_number, ev->peer_id,
                             ev->transfer_id, ev->reason, ev->user_data);
            }

            break;
        }

        case NGCFT_EV_CUSTOM_PACKET:
        {
            if (ev->cb.custom != NULL)
            {
                ev->cb.custom(ev->tox, ev->group_number, ev->peer_id,
                              ev->packet_id, ev->data, ev->data_size,
                              ev->user_data);
            }

            break;
        }

        default:
        {
            NGCFT_LOG("unknown event kind %d\n", (int)ev->kind);
            break;
        }
    }

    pthread_mutex_lock(&ft->lock);
    ft->in_callback = false;
    pthread_mutex_unlock(&ft->lock);
}

/* ================================================================== */
/* 9. public API                                                       */
/* ================================================================== */

NGCFT *ngcft_new(const NGCFT_Options *options)
{
    NGCFT *ft = (NGCFT *)calloc(1, sizeof(NGCFT));

    if (ft == NULL)
    {
        return NULL;
    }

    ft->options.init_retry_timeout = NGCFT_DEFAULT_INIT_RETRY;
    ft->options.give_up_timeout = NGCFT_DEFAULT_GIVE_UP;
    ft->options.max_window_chunks = NGCFT_DEFAULT_WINDOW;

    if (options != NULL)
    {
        if (options->init_retry_timeout > 0.0f)
        {
            ft->options.init_retry_timeout = options->init_retry_timeout;
        }

        if (options->give_up_timeout > 0.0f)
        {
            ft->options.give_up_timeout = options->give_up_timeout;
        }

        if (options->max_window_chunks >= 2)
        {
            ft->options.max_window_chunks = options->max_window_chunks;
        }
    }

    if (ft->options.max_window_chunks > NGCFT_MAX_WINDOW)
    {
        ft->options.max_window_chunks = NGCFT_MAX_WINDOW;
    }

    ft->next_generation = 1;
    ft->last_clock_ms = ngcft_current_time_monotonic();

    if (pthread_mutex_init(&ft->lock, NULL) != 0)
    {
        free(ft);
        return NULL;
    }

    if (pthread_cond_init(&ft->idle_cond, NULL) != 0)
    {
        pthread_mutex_destroy(&ft->lock);
        free(ft);
        return NULL;
    }

    return ft;
}

void ngcft_kill(NGCFT *ft)
{
    if (ft == NULL)
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);

    /* Killing from inside a callback would wait for ourselves. */
    if (ft->in_callback && pthread_equal(ft->callback_thread, pthread_self()))
    {
        pthread_mutex_unlock(&ft->lock);
        NGCFT_LOG("kill() from inside a callback was refused\n");
        return;
    }

    ft->dying = true;

    while (ft->active_calls > 0 || ft->dispatching)
    {
        pthread_cond_wait(&ft->idle_cond, &ft->lock);
    }

    /* Nobody is inside the API anymore: free everything. */
    ngcft_peer *peer = ft->peers;

    while (peer != NULL)
    {
        ngcft_peer *next_peer = peer->next;

        while (peer->sends != NULL)
        {
            ngcft_send_transfer *t = peer->sends;
            peer->sends = t->next;
            free(t);
        }

        while (peer->recvs != NULL)
        {
            ngcft_recv_transfer *t = peer->recvs;
            peer->recvs = t->next;
            free(t);
        }

        free(peer);
        peer = next_peer;
    }

    ngcft_event *ev = ft->queue_head;

    while (ev != NULL)
    {
        ngcft_event *next_ev = ev->next;
        free(ev);
        ev = next_ev;
    }

    pthread_mutex_unlock(&ft->lock);
    pthread_cond_destroy(&ft->idle_cond);
    pthread_mutex_destroy(&ft->lock);
    free(ft);
}

/* The five setters share one pattern, so they are tiny. */
void ngcft_set_recv_request_cb(NGCFT *ft, ngcft_recv_request_cb *cb, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_recv_request = cb;
    ft->ud_recv_request = user_data;
    pthread_mutex_unlock(&ft->lock);
    ngcft_leave(ft);
}

void ngcft_set_recv_init_cb(NGCFT *ft, ngcft_recv_init_cb *cb, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_recv_init = cb;
    ft->ud_recv_init = user_data;
    pthread_mutex_unlock(&ft->lock);
    ngcft_leave(ft);
}

void ngcft_set_send_data_cb(NGCFT *ft, ngcft_send_data_cb *cb, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_send_data = cb;
    ft->ud_send_data = user_data;
    pthread_mutex_unlock(&ft->lock);
    ngcft_leave(ft);
}

void ngcft_set_recv_data_cb(NGCFT *ft, ngcft_recv_data_cb *cb, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_recv_data = cb;
    ft->ud_recv_data = user_data;
    pthread_mutex_unlock(&ft->lock);
    ngcft_leave(ft);
}

void ngcft_set_ended_cb(NGCFT *ft, ngcft_ended_cb *cb, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_ended = cb;
    ft->ud_ended = user_data;
    pthread_mutex_unlock(&ft->lock);
    ngcft_leave(ft);
}

bool ngcft_request(NGCFT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
                    uint32_t file_kind, const uint8_t *file_id, size_t file_id_size)
{
    if (!ngcft_enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    bool ok = false;

    if (tox != NULL && file_id != NULL && file_id_size == NGCFT_FILE_ID_SIZE)
    {
        /* same peer check as ngcft_start: a request to an unknown or
         * offline peer (e.g. a deleted group) must fail, not vanish */
        Tox_Err_Group_Peer_Query qerr;
        Tox_Connection conn =
            tox_group_peer_get_connection_status(tox, group_number, peer_id, &qerr);

        if (qerr == TOX_ERR_GROUP_PEER_QUERY_OK && conn != TOX_CONNECTION_NONE)
        {
            ngcft_send_request_pkt(tox, group_number, peer_id, file_kind, file_id);
            ok = true;
        }
        else
        {
            NGCFT_LOG("request: peer offline or unknown\n");
        }
    }

    pthread_mutex_unlock(&ft->lock);
    ngcft_dispatch_events(ft);
    ngcft_leave(ft);
    return ok;
}

bool ngcft_start(NGCFT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
                  uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
                  uint64_t file_size, const uint8_t *filename, size_t filename_size,
                  uint8_t *out_transfer_id)
{
    if (!ngcft_enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    bool ok = false;

    if (tox == NULL || file_id == NULL || file_id_size != NGCFT_FILE_ID_SIZE
        || filename_size > NGCFT_MAX_FILENAME
        || (filename == NULL && filename_size > 0)
        || file_size == 0 || file_size > NGCFT_MAX_FILE_SIZE)
    {
        pthread_mutex_unlock(&ft->lock);
        ngcft_dispatch_events(ft);
        ngcft_leave(ft);
        return false;
    }

    Tox_Err_Group_Peer_Query qerr;
    Tox_Connection conn =
        tox_group_peer_get_connection_status(tox, group_number, peer_id, &qerr);

    if (qerr != TOX_ERR_GROUP_PEER_QUERY_OK || conn == TOX_CONNECTION_NONE)
    {
        NGCFT_LOG("start: peer offline or unknown\n");
        pthread_mutex_unlock(&ft->lock);
        ngcft_dispatch_events(ft);
        ngcft_leave(ft);
        return false;
    }

    ngcft_peer *peer = ngcft_get_peer(ft, tox, group_number, peer_id);

    if (peer != NULL)
    {
        uint8_t tf = 0;

        if (ngcft_alloc_transfer_id(peer, &tf))
        {
            ngcft_send_transfer *t = (ngcft_send_transfer *)calloc(1, sizeof(ngcft_send_transfer));

            if (t != NULL)
            {
                t->transfer_id = tf;
                t->generation = ft->next_generation++;
                t->file_kind = file_kind;
                memcpy(t->file_id, file_id, NGCFT_FILE_ID_SIZE);

                /* calloc() already filled the rest of the field with null bytes */
                size_t name_length = ngcft_filename_length(filename, filename_size);

                if (name_length > 0)
                {
                    memcpy(t->filename, filename, name_length);
                    ngcft_fix_utf8(t->filename, name_length);
                }

                t->file_size = file_size;
                t->state = NGCFT_SEND_INIT_SENT;
                t->inits_sent = 1;
                t->last_activity = ft->now;
                t->window = 2;
                t->next = peer->sends;
                peer->sends = t;

                ngcft_send_init_pkt(tox, group_number, peer_id, t);

                if (out_transfer_id != NULL)
                {
                    *out_transfer_id = tf;
                }

                ok = true;
            }
            else
            {
                NGCFT_LOG("out of memory allocating send transfer\n");
            }
        }
        else
        {
            NGCFT_LOG("start: no free transfer id\n");
        }
    }

    pthread_mutex_unlock(&ft->lock);
    ngcft_dispatch_events(ft);
    ngcft_leave(ft);
    return ok;
}

bool ngcft_stop(NGCFT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
                 uint8_t transfer_id, uint8_t reason)
{
    if (!ngcft_enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    bool ok = false;

    if (tox != NULL)
    {
        ngcft_peer *peer = ngcft_find_peer(ft, tox, group_number, peer_id);

        if (peer != NULL)
        {
            /* Send direction first, then receive direction. */
            ngcft_send_transfer *st = ngcft_find_send(peer, transfer_id);

            if (st != NULL)
            {
                ngcft_send_stop_pkt(tox, group_number, peer_id, transfer_id, reason);
                ngcft_enqueue_ended(ft, tox, group_number, peer_id, transfer_id,
                              NGCFT_END_STOPPED_LOCAL);
                ngcft_free_send(peer, st);
                ok = true;
            }
            else
            {
                ngcft_recv_transfer *rt = ngcft_find_recv(peer, transfer_id);

                if (rt != NULL)
                {
                    ngcft_send_stop_pkt(tox, group_number, peer_id, transfer_id, reason);
                    ngcft_enqueue_ended(ft, tox, group_number, peer_id, transfer_id,
                                  NGCFT_END_STOPPED_LOCAL);
                    ngcft_free_recv(peer, rt);
                    ok = true;
                }
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
    ngcft_dispatch_events(ft);
    ngcft_leave(ft);
    return ok;
}

void ngcft_iterate(NGCFT *ft, Tox *tox)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ngcft_iterate_locked(ft, tox);
    pthread_mutex_unlock(&ft->lock);
    ngcft_dispatch_events(ft);
    ngcft_leave(ft);
}

void ngcft_feed(Tox *tox, uint32_t group_number, uint32_t peer_id,
                 const uint8_t *data, size_t length, void *user_data)
{
    NGCFT *ft = (NGCFT *)user_data;

    if (!ngcft_enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);

    if (tox != NULL && data != NULL && length >= 1)
    {
        uint8_t id = data[0];
        const uint8_t *payload = data + 1;
        size_t payload_len = length - 1;

        switch (id)
        {
            case NGCFT_PKT_REQUEST:
            {
                ngcft_handle_request(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case NGCFT_PKT_INIT:
            {
                ngcft_handle_init(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case NGCFT_PKT_INIT_ACK:
            {
                ngcft_handle_init_ack(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case NGCFT_PKT_DATA:
            {
                ngcft_handle_data(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case NGCFT_PKT_DATA_ACK:
            {
                ngcft_handle_data_ack(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case NGCFT_PKT_STOP:
            {
                ngcft_handle_stop(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case NGCFT_PKT_INIT_DENY:
            {
                ngcft_handle_init_deny(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            default:
            {
                /* The old tox_ngc_ext demux feature: hand unknown ids
                 * to a registered handler, as a queued event. */
                ngcft_packet_cb *cb = ft->packet_handlers[id];

                if (cb != NULL && payload_len <= NGCFT_MAX_PACKET)
                {
                    ngcft_event *ev = ngcft_new_event(NGCFT_EV_CUSTOM_PACKET);

                    if (ev != NULL)
                    {
                        ev->tox = tox;
                        ev->cb.custom = cb;
                        ev->user_data = ft->packet_ud[id];
                        ev->group_number = group_number;
                        ev->peer_id = peer_id;
                        ev->packet_id = id;
                        ev->data_size = payload_len;
                        memcpy(ev->data, payload, payload_len);
                        ngcft_enqueue_event(ft, ev);
                    }
                }

                break;
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
    ngcft_dispatch_events(ft);
    ngcft_leave(ft);
}

bool ngcft_set_packet_handler(NGCFT *ft, uint8_t packet_id,
                               ngcft_packet_cb *cb, void *user_data)
{
    /* ids shared with the original tox_ngc_ft1 (one continuous range) */
    bool is_ft1_id = packet_id >= NGCFT_PKT_REQUEST && packet_id <= NGCFT_PKT_DATA_ACK;

    /* ids that only exist in ngcft */
    bool is_ngcft_id = packet_id == NGCFT_PKT_STOP
                       || packet_id == NGCFT_PKT_INIT_DENY
                       || packet_id == NGCFT_PKT_INIT;

    if (packet_id == 0x00 || is_ft1_id || is_ngcft_id)
    {
        return false;   /* reserved for the transfer engine */
    }

    if (!ngcft_enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    ft->packet_handlers[packet_id] = cb;
    ft->packet_ud[packet_id] = user_data;
    pthread_mutex_unlock(&ft->lock);
    ngcft_leave(ft);
    return true;
}
