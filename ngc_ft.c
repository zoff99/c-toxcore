/*
 * ngc_ft.c - file transfers over Tox NGC group custom packets, in pure C.
 *
 * Read ngc_ft.h first (especially the THREAD SAFETY CONTRACT).
 *
 * How this file is organized (top to bottom):
 *   1. constants, logging, small helpers
 *   2. internal structs (slots, transfers, peers, events, context)
 *   3. the lock / event-queue / dispatcher machinery  <-- the heart
 *   4. little-endian wire helpers and packet senders
 *   5. lookup / alloc / free helpers for peers and transfers
 *   6. incoming packet handlers (run WITH the lock held)
 *   7. ngc_ft_iterate logic (runs WITH the lock held)
 *   8. callback firing + "pull" completions (run WITHOUT the lock)
 *   9. public API wrappers (thin: enter, lock, work, unlock, dispatch)
 *
 * The golden rules used everywhere:
 *   - Internal state is only touched while ft->lock is held.
 *   - User callbacks are only called while ft->lock is NOT held.
 *   - Events carry COPIES of all data, never pointers into state,
 *     so a transfer can be freed while its events are still queued.
 *   - Every malloc is checked. Every wire read is bounds-checked.
 *   - No assert(), no abort(): bad input is logged and ignored.
 */

#include "ngc_ft.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================== */
/* 1. constants, logging, helpers                                      */
/* ================================================================== */

/* Wire packet ids (first byte of every custom packet). 0x88..0x8C are
 * compatible with Green-Sky/tox_ngc_ft1. 0x8D/0x8E are new here. */
#define PKT_REQUEST    0x88
#define PKT_INIT       0x89
#define PKT_INIT_ACK   0x8A
#define PKT_DATA       0x8B
#define PKT_DATA_ACK   0x8C
#define PKT_STOP       0x8D
#define PKT_INIT_DENY  0x8E

/* Public Tox custom packet size cap (from tox.h of the fork). */
#define NGC_FT_MAX_PACKET 1373

/* How many received sequence ids we bundle into one DATA_ACK. */
#define ACK_BUNDLE 3

/* Default option values. */
#define DEFAULT_INIT_RETRY 10.0f
#define DEFAULT_GIVE_UP    30.0f
#define DEFAULT_WINDOW     32

/* Define NGC_FT_DEBUG at compile time to get chatty logs on stderr. */
#if defined(NGC_FT_DEBUG)
#define NGC_FT_LOG(...) fprintf(stderr, "ngc_ft: " __VA_ARGS__)
#else
#define NGC_FT_LOG(...) ((void)0)
#endif

/* ================================================================== */
/* 2. internal structs                                                 */
/* ================================================================== */

/* One chunk on the sending side. It lives in a fixed array inside the
 * transfer, so no per-chunk allocation is needed. */
typedef enum Slot_State
{
    SLOT_FREE = 0,   /* empty, usable for a new chunk */
    SLOT_FILLING,    /* app callback is filling it right now (queued) */
    SLOT_SENT        /* on the wire, waiting for an ack */
} Slot_State;

typedef struct Send_Slot
{
    Slot_State state;
    uint16_t seq_id;
    size_t data_size;
    float sent_at;                    /* ft->now when last (re)sent */
    uint8_t data[NGC_FT_CHUNK_SIZE];
} Send_Slot;

typedef enum Send_State
{
    SEND_INIT_SENT = 0,  /* offer sent, waiting for INIT_ACK */
    SEND_SENDING,        /* accepted, pulling + sending chunks */
    SEND_FINISHING       /* all bytes pulled, waiting for last acks */
} Send_State;

typedef struct Send_Transfer
{
    struct Send_Transfer *next;
    uint8_t transfer_id;
    uint32_t generation;      /* guards against transfer_id reuse */
    uint32_t file_kind;
    uint8_t file_id[NGC_FT_MAX_FILE_ID];
    size_t file_id_size;
    uint64_t file_size;
    uint64_t pulled_bytes;    /* bytes already requested from the app */
    Send_State state;
    uint32_t inits_sent;
    float last_activity;      /* ft->now of last ack / state change */
    uint16_t next_seq_id;
    uint32_t window;          /* allowed chunks in flight (2..max) */
    uint32_t acks_since_grow;
    float srtt;               /* smoothed round trip time, 0 = unknown */
    Send_Slot slots[NGC_FT_MAX_WINDOW];
} Send_Transfer;

/* One chunk on the receiving side, held until it can be delivered
 * in order. Indexed by (seq_id % NGC_FT_MAX_WINDOW). */
typedef struct Recv_Slot
{
    bool used;
    uint16_t seq_id;
    size_t data_size;
    uint8_t data[NGC_FT_CHUNK_SIZE];
} Recv_Slot;

typedef enum Recv_State
{
    RECV_PENDING_ACCEPT = 0,  /* app callback decision is queued */
    RECV_RECEIVING,           /* accepted, data may flow */
    RECV_DONE                 /* complete; linger to re-ack retransmits */
} Recv_State;

typedef struct Recv_Transfer
{
    struct Recv_Transfer *next;
    uint8_t transfer_id;
    uint32_t generation;
    uint32_t file_kind;
    uint8_t file_id[NGC_FT_MAX_FILE_ID];
    size_t file_id_size;
    uint64_t file_size;
    uint64_t received_bytes;  /* bytes already delivered to the app */
    Recv_State state;
    float last_activity;
    uint16_t next_seq_id;     /* next seq we must deliver */
    uint16_t ack_ids[ACK_BUNDLE];
    size_t ack_count;
    Recv_Slot ring[NGC_FT_MAX_WINDOW];
} Recv_Transfer;

typedef struct Peer
{
    struct Peer *next;
    uint32_t group_number;
    uint32_t peer_id;
    Send_Transfer *sends;
    Recv_Transfer *recvs;
    uint8_t next_transfer_id;  /* rotation hint for id allocation */
} Peer;

/* A queued callback. Everything the callback needs is COPIED here,
 * including the callback pointer itself (captured at enqueue time).
 * That is what makes it safe to free transfers while events wait. */
typedef enum Event_Kind
{
    EV_RECV_REQUEST = 0,
    EV_RECV_INIT,       /* "pull": needs the app's bool answer */
    EV_SEND_DATA,       /* "pull": needs the app to fill data[] */
    EV_RECV_DATA,
    EV_ENDED,
    EV_CUSTOM_PACKET
} Event_Kind;

typedef union Event_Callback
{
    ngc_ft_recv_request_cb *recv_request;
    ngc_ft_recv_init_cb *recv_init;
    ngc_ft_send_data_cb *send_data;
    ngc_ft_recv_data_cb *recv_data;
    ngc_ft_ended_cb *ended;
    ngc_ft_packet_cb *custom;
} Event_Callback;

typedef struct Event
{
    struct Event *next;
    Event_Kind kind;
    Tox *tox;
    Event_Callback cb;
    void *user_data;
    uint32_t group_number;
    uint32_t peer_id;
    uint32_t file_kind;
    uint8_t transfer_id;
    uint32_t generation;
    uint16_t seq_id;
    uint64_t offset;        /* data offset; file_size for EV_RECV_INIT */
    size_t data_size;
    NGC_FT_End_Reason reason;
    uint8_t packet_id;      /* EV_CUSTOM_PACKET */
    uint8_t file_id[NGC_FT_MAX_FILE_ID];
    size_t file_id_size;
    uint8_t data[NGC_FT_MAX_PACKET];
} Event;

struct NGC_FT
{
    pthread_mutex_t lock;       /* PLAIN mutex, never recursive */
    pthread_cond_t idle_cond;   /* signaled when the context goes idle */
    bool dying;                 /* set by kill: refuse new work */
    uint32_t active_calls;      /* public calls in flight (incl. dispatch) */
    bool dispatching;           /* one dispatcher at a time */
    bool in_callback;           /* true while user code runs */
    pthread_t callback_thread;  /* who is running user code right now */

    float now;                  /* virtual clock, seconds (iterate only) */
    NGC_FT_Options options;
    uint32_t next_generation;

    Peer *peers;
    Event *queue_head;
    Event *queue_tail;

    ngc_ft_recv_request_cb *cb_recv_request;
    ngc_ft_recv_init_cb *cb_recv_init;
    ngc_ft_send_data_cb *cb_send_data;
    ngc_ft_recv_data_cb *cb_recv_data;
    ngc_ft_ended_cb *cb_ended;
    void *ud_recv_request;
    void *ud_recv_init;
    void *ud_send_data;
    void *ud_recv_data;
    void *ud_ended;

    ngc_ft_packet_cb *packet_handlers[256];
    void *packet_ud[256];
};

/* ================================================================== */
/* 3. lock / event queue / dispatcher machinery                        */
/* ================================================================== */

/* Enter a public API call. Returns false if the context is dying.
 * The count keeps kill() from freeing memory under our feet. */
static bool enter(NGC_FT *ft)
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
static void leave(NGC_FT *ft)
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
static Event *new_event(Event_Kind kind)
{
    Event *ev = (Event *)calloc(1, sizeof(Event));

    if (ev != NULL)
    {
        ev->kind = kind;
    }

    return ev;
}

/* Append an event. Called WITH the lock held. Takes ownership of ev. */
static void enqueue_event(NGC_FT *ft, Event *ev)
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
static void fire_event(NGC_FT *ft, Event *ev);

/* Fire queued callbacks WITHOUT the lock. Only one thread dispatches
 * at a time (the dispatching flag). If a callback calls back into the
 * API, that nested call sees the flag and leaves its events for us,
 * so ordering stays FIFO and no lock is ever held recursively. */
static void dispatch_events(NGC_FT *ft)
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
        Event *ev = ft->queue_head;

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

        fire_event(ft, ev);   /* user code runs here, NO lock held */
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

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put_u64(uint8_t *p, uint64_t v)
{
    put_u32(p, (uint32_t)(v & 0xffffffffu));
    put_u32(p + 4, (uint32_t)(v >> 32));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t *p)
{
    return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

/* One place where we talk to Tox. Failures are logged, never fatal:
 * the retry logic in iterate() covers lost control packets. */
static bool send_raw(Tox *tox, uint32_t group_number, uint32_t peer_id,
                     bool lossless, const uint8_t *data, size_t length)
{
    Tox_Err_Group_Send_Custom_Private_Packet err;
    bool ok = tox_group_send_custom_private_packet(
                  tox, group_number, peer_id, lossless, data, length, &err);

    if (!ok)
    {
        NGC_FT_LOG("send failed (err=%d, lossless=%d, len=%zu)\n",
                   (int)err, (int)lossless, length);
    }

    return ok;
}

static void send_request_pkt(Tox *tox, uint32_t g, uint32_t p,
                             uint32_t kind, const uint8_t *id, size_t id_size)
{
    uint8_t buf[1 + 4 + NGC_FT_MAX_FILE_ID];
    size_t len = 0;
    buf[len++] = PKT_REQUEST;
    put_u32(buf + len, kind);
    len += 4;

    if (id_size > 0)
    {
        memcpy(buf + len, id, id_size);
    }

    len += id_size;
    send_raw(tox, g, p, true, buf, len);   /* control: lossless */
}

static void send_init_pkt(Tox *tox, uint32_t g, uint32_t p,
                          const Send_Transfer *t)
{
    uint8_t buf[1 + 4 + 8 + 1 + NGC_FT_MAX_FILE_ID];
    size_t len = 0;
    buf[len++] = PKT_INIT;
    put_u32(buf + len, t->file_kind);
    len += 4;
    put_u64(buf + len, t->file_size);
    len += 8;
    buf[len++] = t->transfer_id;
    memcpy(buf + len, t->file_id, t->file_id_size);
    len += t->file_id_size;
    send_raw(tox, g, p, true, buf, len);   /* control: lossless */
}

static void send_init_ack_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf)
{
    uint8_t buf[2];
    buf[0] = PKT_INIT_ACK;
    buf[1] = tf;
    send_raw(tox, g, p, true, buf, sizeof(buf));
}

static void send_init_deny_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf)
{
    uint8_t buf[2];
    buf[0] = PKT_INIT_DENY;
    buf[1] = tf;
    send_raw(tox, g, p, true, buf, sizeof(buf));
}

static void send_data_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                          uint16_t seq, const uint8_t *data, size_t data_size)
{
    uint8_t buf[1 + 1 + 2 + NGC_FT_CHUNK_SIZE];
    size_t len = 0;
    buf[len++] = PKT_DATA;
    buf[len++] = tf;
    put_u16(buf + len, seq);
    len += 2;
    memcpy(buf + len, data, data_size);
    len += data_size;
    send_raw(tox, g, p, false, buf, len);  /* data: lossy on purpose */
}

static void send_data_ack_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                              const uint16_t *seqs, size_t count)
{
    uint8_t buf[1 + 1 + 2 * ACK_BUNDLE];
    size_t len = 0;
    buf[len++] = PKT_DATA_ACK;
    buf[len++] = tf;

    for (size_t i = 0; i < count; i++)
    {
        put_u16(buf + len, seqs[i]);
        len += 2;
    }

    send_raw(tox, g, p, false, buf, len);  /* acks: lossy, they repeat */
}

static void send_stop_pkt(Tox *tox, uint32_t g, uint32_t p, uint8_t tf,
                          uint8_t reason)
{
    uint8_t buf[3];
    buf[0] = PKT_STOP;
    buf[1] = tf;
    buf[2] = reason;
    send_raw(tox, g, p, true, buf, sizeof(buf));
}

/* ================================================================== */
/* 5. lookup / alloc / free helpers (WITH the lock)                    */
/* ================================================================== */

static Peer *find_peer(NGC_FT *ft, uint32_t g, uint32_t p)
{
    for (Peer *it = ft->peers; it != NULL; it = it->next)
    {
        if (it->group_number == g && it->peer_id == p)
        {
            return it;
        }
    }

    return NULL;
}

static Peer *get_peer(NGC_FT *ft, uint32_t g, uint32_t p)
{
    Peer *peer = find_peer(ft, g, p);

    if (peer != NULL)
    {
        return peer;
    }

    peer = (Peer *)calloc(1, sizeof(Peer));

    if (peer == NULL)
    {
        NGC_FT_LOG("out of memory allocating peer\n");
        return NULL;
    }

    peer->group_number = g;
    peer->peer_id = p;
    peer->next = ft->peers;
    ft->peers = peer;
    return peer;
}

static Send_Transfer *find_send(Peer *peer, uint8_t tf)
{
    for (Send_Transfer *it = peer->sends; it != NULL; it = it->next)
    {
        if (it->transfer_id == tf)
        {
            return it;
        }
    }

    return NULL;
}

static Recv_Transfer *find_recv(Peer *peer, uint8_t tf)
{
    for (Recv_Transfer *it = peer->recvs; it != NULL; it = it->next)
    {
        if (it->transfer_id == tf)
        {
            return it;
        }
    }

    return NULL;
}

/* Pick a free transfer id. We check BOTH directions so a local
 * ngc_ft_stop(id) is unambiguous whenever we can make it so. */
static bool alloc_transfer_id(Peer *peer, uint8_t *out)
{
    for (uint32_t i = 0; i < 256; i++)
    {
        uint8_t id = (uint8_t)((peer->next_transfer_id + i) % 256);

        if (find_send(peer, id) == NULL && find_recv(peer, id) == NULL)
        {
            peer->next_transfer_id = (uint8_t)((id + 1) % 256);
            *out = id;
            return true;
        }
    }

    return false;
}

static void free_send(Peer *peer, Send_Transfer *t)
{
    Send_Transfer **link = &peer->sends;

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

static void free_recv(Peer *peer, Recv_Transfer *t)
{
    Recv_Transfer **link = &peer->recvs;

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

static size_t count_inflight(const Send_Transfer *t)
{
    size_t n = 0;

    for (size_t i = 0; i < NGC_FT_MAX_WINDOW; i++)
    {
        if (t->slots[i].state != SLOT_FREE)
        {
            n++;
        }
    }

    return n;
}

/* Queue an "ended" notification. The event copies everything, so the
 * caller may free the transfer right afterwards. */
static void enqueue_ended(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                          uint8_t tf, NGC_FT_End_Reason reason)
{
    if (ft->cb_ended == NULL)
    {
        return;   /* nobody listening */
    }

    Event *ev = new_event(EV_ENDED);

    if (ev == NULL)
    {
        NGC_FT_LOG("out of memory: ended event dropped\n");
        return;
    }

    ev->tox = tox;
    ev->cb.ended = ft->cb_ended;
    ev->user_data = ft->ud_ended;
    ev->group_number = g;
    ev->peer_id = p;
    ev->transfer_id = tf;
    ev->reason = reason;
    enqueue_event(ft, ev);
}

/* ================================================================== */
/* 6. incoming packet handlers (WITH the lock)                         */
/* ================================================================== */

/* Every handler gets the payload AFTER the leading id byte. Every
 * read is bounds-checked with the "if (len - pos < need)" pattern. */

static void handle_request(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                           const uint8_t *data, size_t len)
{
    size_t pos = 0;

    if (len - pos < 4)
    {
        return;
    }

    uint32_t kind = get_u32(data + pos);
    pos += 4;
    size_t id_size = len - pos;

    if (id_size > NGC_FT_MAX_FILE_ID)
    {
        NGC_FT_LOG("request: file_id too big, dropped\n");
        return;
    }

    if (ft->cb_recv_request == NULL)
    {
        NGC_FT_LOG("request: no callback registered\n");
        return;
    }

    Event *ev = new_event(EV_RECV_REQUEST);

    if (ev == NULL)
    {
        NGC_FT_LOG("out of memory: request event dropped\n");
        return;
    }

    ev->tox = tox;
    ev->cb.recv_request = ft->cb_recv_request;
    ev->user_data = ft->ud_recv_request;
    ev->group_number = g;
    ev->peer_id = p;
    ev->file_kind = kind;
    ev->file_id_size = id_size;
    memcpy(ev->file_id, data + pos, id_size);
    enqueue_event(ft, ev);
}

static void handle_init(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                        const uint8_t *data, size_t len)
{
    size_t pos = 0;

    if (len - pos < 4)
    {
        return;
    }

    uint32_t kind = get_u32(data + pos);
    pos += 4;

    if (len - pos < 8)
    {
        return;
    }

    uint64_t size = get_u64(data + pos);
    pos += 8;

    if (len - pos < 1)
    {
        return;
    }

    uint8_t tf = data[pos];
    pos += 1;
    size_t id_size = len - pos;

    if (id_size > NGC_FT_MAX_FILE_ID)
    {
        NGC_FT_LOG("init: file_id too big, dropped\n");
        return;
    }

    if (size == 0 || size > NGC_FT_MAX_FILE_SIZE)
    {
        NGC_FT_LOG("init: bad file size, denying\n");
        send_init_deny_pkt(tox, g, p, tf);
        return;
    }

    Peer *peer = get_peer(ft, g, p);

    if (peer == NULL)
    {
        return;
    }

    Recv_Transfer *existing = find_recv(peer, tf);

    if (existing != NULL)
    {
        if (existing->state == RECV_RECEIVING)
        {
            /* Duplicate INIT (our ack was lost): ack again, do not
             * ask the app a second time. */
            existing->last_activity = ft->now;
            send_init_ack_pkt(tox, g, p, tf);
            return;
        }

        if (existing->state == RECV_PENDING_ACCEPT)
        {
            /* The app decision is already queued. */
            return;
        }

        /* RECV_DONE: the old transfer finished; this is a new one
         * reusing the id. Drop the old leftover and start fresh. */
        free_recv(peer, existing);
    }

    if (ft->cb_recv_init == NULL)
    {
        NGC_FT_LOG("init: no callback registered, denying\n");
        send_init_deny_pkt(tox, g, p, tf);
        return;
    }

    Recv_Transfer *t = (Recv_Transfer *)calloc(1, sizeof(Recv_Transfer));

    if (t == NULL)
    {
        NGC_FT_LOG("out of memory allocating recv transfer\n");
        return;   /* sender will retry INIT */
    }

    t->transfer_id = tf;
    t->generation = ft->next_generation++;
    t->file_kind = kind;
    t->file_id_size = id_size;
    memcpy(t->file_id, data + pos, id_size);
    t->file_size = size;
    t->state = RECV_PENDING_ACCEPT;
    t->last_activity = ft->now;
    t->next = peer->recvs;
    peer->recvs = t;

    Event *ev = new_event(EV_RECV_INIT);

    if (ev == NULL)
    {
        NGC_FT_LOG("out of memory: init event dropped\n");
        free_recv(peer, t);   /* sender will retry INIT */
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
    ev->file_id_size = id_size;
    memcpy(ev->file_id, data + pos, id_size);
    enqueue_event(ft, ev);
}

static void handle_init_ack(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                            const uint8_t *data, size_t len)
{
    (void)tox;

    if (len < 1)
    {
        return;
    }

    Peer *peer = find_peer(ft, g, p);

    if (peer == NULL)
    {
        return;
    }

    Send_Transfer *t = find_send(peer, data[0]);

    if (t == NULL || t->state != SEND_INIT_SENT)
    {
        return;
    }

    t->state = SEND_SENDING;
    t->last_activity = ft->now;
    /* iterate() will now start pulling chunks from the app. */
}

static void handle_init_deny(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                             const uint8_t *data, size_t len)
{
    if (len < 1)
    {
        return;
    }

    Peer *peer = find_peer(ft, g, p);

    if (peer == NULL)
    {
        return;
    }

    Send_Transfer *t = find_send(peer, data[0]);

    if (t == NULL || t->state != SEND_INIT_SENT)
    {
        return;
    }

    enqueue_ended(ft, tox, g, p, t->transfer_id, NGC_FT_END_DENIED);
    free_send(peer, t);
}

/* Deliver every chunk that is contiguous starting at next_seq_id.
 * On completion the transfer moves to RECV_DONE (it lingers to re-ack
 * retransmits in case our final ack was lost). */
static void deliver_recv(NGC_FT *ft, Tox *tox, Peer *peer, Recv_Transfer *t)
{
    for (;;)
    {
        Recv_Slot *slot = &t->ring[t->next_seq_id % NGC_FT_MAX_WINDOW];

        if (!slot->used || slot->seq_id != t->next_seq_id)
        {
            return;   /* hole: wait for the missing chunk */
        }

        if (ft->cb_recv_data != NULL)
        {
            Event *ev = new_event(EV_RECV_DATA);

            if (ev == NULL)
            {
                /* Out of memory: leave the chunk in the ring and try
                 * again on the next iterate. Nothing is lost. */
                NGC_FT_LOG("out of memory: delivery postponed\n");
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
            enqueue_event(ft, ev);
        }

        slot->used = false;
        t->received_bytes += slot->data_size;
        t->next_seq_id++;
        t->last_activity = ft->now;

        if (t->received_bytes == t->file_size)
        {
            enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                          t->transfer_id, NGC_FT_END_COMPLETED);
            t->state = RECV_DONE;
            return;
        }
    }
}

/* Remember a received seq id and send a bundled ack for the last few.
 * Called for new chunks AND for duplicates, so the sender always gets
 * fresh acks and stops retransmitting. */
static void ack_received(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                         Recv_Transfer *t, uint16_t seq)
{
    if (t->ack_count < ACK_BUNDLE)
    {
        t->ack_ids[t->ack_count] = seq;
        t->ack_count++;
    }
    else
    {
        for (size_t i = 0; i + 1 < ACK_BUNDLE; i++)
        {
            t->ack_ids[i] = t->ack_ids[i + 1];
        }

        t->ack_ids[ACK_BUNDLE - 1] = seq;
    }

    send_data_ack_pkt(tox, g, p, t->transfer_id, t->ack_ids, t->ack_count);
    t->last_activity = ft->now;
}

static void handle_data(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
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

    uint16_t seq = get_u16(data + pos);
    pos += 2;
    size_t payload = len - pos;

    if (payload == 0 || payload > NGC_FT_CHUNK_SIZE)
    {
        return;
    }

    Peer *peer = find_peer(ft, g, p);

    if (peer == NULL)
    {
        return;
    }

    Recv_Transfer *t = find_recv(peer, tf);

    if (t == NULL)
    {
        return;   /* unknown transfer */
    }

    if (t->state == RECV_DONE)
    {
        /* Retransmit after completion (our final ack was lost):
         * re-ack so the sender can finish too. */
        ack_received(ft, tox, g, p, t, seq);
        return;
    }

    if (t->state != RECV_RECEIVING)
    {
        return;   /* accept still pending */
    }

    /* A retransmit of a chunk we already delivered: just ack again.
     * Storing it would occupy a ring slot forever (seq numbers do not
     * wrap inside one transfer, so a plain comparison is safe). */
    if (seq < t->next_seq_id)
    {
        ack_received(ft, tox, g, p, t, seq);
        return;
    }

    Recv_Slot *slot = &t->ring[seq % NGC_FT_MAX_WINDOW];

    if (slot->used)
    {
        if (slot->seq_id != seq)
        {
            /* Ring collision: should not happen with a well-behaved
             * sender (window <= ring size). Drop safely. */
            NGC_FT_LOG("data: ring collision, dropped\n");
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

    ack_received(ft, tox, g, p, t, seq);
    deliver_recv(ft, tox, peer, t);
}

static void handle_data_ack(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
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
        || (seq_bytes / 2) > NGC_FT_MAX_WINDOW)
    {
        return;
    }

    Peer *peer = find_peer(ft, g, p);

    if (peer == NULL)
    {
        return;
    }

    Send_Transfer *t = find_send(peer, tf);

    if (t == NULL
        || (t->state != SEND_SENDING && t->state != SEND_FINISHING))
    {
        return;
    }

    t->last_activity = ft->now;

    while (pos < len)
    {
        uint16_t seq = get_u16(data + pos);
        pos += 2;

        for (size_t i = 0; i < NGC_FT_MAX_WINDOW; i++)
        {
            Send_Slot *slot = &t->slots[i];

            if (slot->state != SLOT_SENT || slot->seq_id != seq)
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

            slot->state = SLOT_FREE;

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

    if (t->pulled_bytes == t->file_size && count_inflight(t) == 0)
    {
        enqueue_ended(ft, tox, g, p, t->transfer_id, NGC_FT_END_COMPLETED);
        free_send(peer, t);
    }
}

static void handle_stop(NGC_FT *ft, Tox *tox, uint32_t g, uint32_t p,
                        const uint8_t *data, size_t len)
{
    if (len < 1)
    {
        return;
    }

    uint8_t tf = data[0];
    Peer *peer = find_peer(ft, g, p);

    if (peer == NULL)
    {
        return;
    }

    Send_Transfer *st = find_send(peer, tf);

    if (st != NULL)
    {
        enqueue_ended(ft, tox, g, p, tf, NGC_FT_END_STOPPED_REMOTE);
        free_send(peer, st);
        return;
    }

    Recv_Transfer *rt = find_recv(peer, tf);

    if (rt != NULL)
    {
        /* A leftover RECV_DONE transfer already sent its ended event. */
        if (rt->state != RECV_DONE)
        {
            enqueue_ended(ft, tox, g, p, tf, NGC_FT_END_STOPPED_REMOTE);
        }

        free_recv(peer, rt);
    }
}

/* ================================================================== */
/* 7. iterate (WITH the lock)                                          */
/* ================================================================== */

static float retransmit_timeout(const Send_Transfer *t, float give_up_timeout)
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

static void iterate_send_transfer(NGC_FT *ft, Tox *tox, Peer *peer,
                                  Send_Transfer *t)
{
    if (t->state == SEND_INIT_SENT)
    {
        if (ft->now - t->last_activity >= ft->options.init_retry_timeout)
        {
            if (t->inits_sent >= 3)
            {
                enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                              t->transfer_id, NGC_FT_END_TIMEOUT);
                free_send(peer, t);
                return;
            }

            send_init_pkt(tox, peer->group_number, peer->peer_id, t);
            t->inits_sent++;
            t->last_activity = ft->now;
        }

        return;
    }

    /* SENDING or FINISHING */
    if (ft->now - t->last_activity >= ft->options.give_up_timeout)
    {
        enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                      t->transfer_id, NGC_FT_END_TIMEOUT);
        free_send(peer, t);
        return;
    }

    /* Retransmit chunks whose ack is overdue. Before the first ack
     * there is no RTT estimate: use a conservative 1 second initial
     * timeout (like TCP), so a transfer whose very first chunks were
     * all lost still recovers instead of waiting for give_up. */
    float rto = 1.0f;

    if (t->srtt > 0.0f)
    {
        rto = retransmit_timeout(t, ft->options.give_up_timeout);
    }

    for (size_t i = 0; i < NGC_FT_MAX_WINDOW; i++)
    {
        Send_Slot *slot = &t->slots[i];

        if (slot->state == SLOT_SENT && ft->now - slot->sent_at > rto)
        {
            send_data_pkt(tox, peer->group_number, peer->peer_id,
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
     * in a ring of NGC_FT_MAX_WINDOW slots indexed by (seq % ring).
     * If one early chunk stays lost while later ones are acked, a
     * count-only window would keep pulling new seqs forever and the
     * receiver's ring would overflow (collisions -> deadlock).
     * Every seq below the oldest unacked one is acked, hence received,
     * hence already delivered in order - so the receiver's undelivered
     * span is always within [oldest_unacked, next_seq_id). */
    if (t->state == SEND_SENDING && ft->cb_send_data != NULL)
    {
        uint16_t min_unacked = t->next_seq_id;

        for (size_t i = 0; i < NGC_FT_MAX_WINDOW; i++)
        {
            if (t->slots[i].state != SLOT_FREE && t->slots[i].seq_id < min_unacked)
            {
                min_unacked = t->slots[i].seq_id;
            }
        }

        while (count_inflight(t) < t->window
               && (uint16_t)(t->next_seq_id - min_unacked) < NGC_FT_MAX_WINDOW
               && t->pulled_bytes < t->file_size)
        {
            Send_Slot *slot = NULL;

            for (size_t i = 0; i < NGC_FT_MAX_WINDOW; i++)
            {
                if (t->slots[i].state == SLOT_FREE)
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
            size_t chunk = NGC_FT_CHUNK_SIZE;

            if (left < chunk)
            {
                chunk = (size_t)left;
            }

            Event *ev = new_event(EV_SEND_DATA);

            if (ev == NULL)
            {
                NGC_FT_LOG("out of memory: pull postponed\n");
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
            enqueue_event(ft, ev);

            slot->state = SLOT_FILLING;
            slot->seq_id = t->next_seq_id;
            slot->data_size = chunk;
            t->next_seq_id++;
            t->pulled_bytes += chunk;
        }

        if (t->pulled_bytes == t->file_size)
        {
            t->state = SEND_FINISHING;
        }
    }

    if (t->state == SEND_FINISHING && count_inflight(t) == 0)
    {
        enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                      t->transfer_id, NGC_FT_END_COMPLETED);
        free_send(peer, t);
    }
}

static void iterate_locked(NGC_FT *ft, Tox *tox, float time_delta)
{
    if (tox == NULL)
    {
        return;
    }

    /* Clamp: negative time would break timers, huge jumps (debugger
     * pause) would kill every transfer at once. */
    if (time_delta < 0.0f)
    {
        time_delta = 0.0f;
    }

    if (time_delta > 1.0f)
    {
        time_delta = 1.0f;
    }

    ft->now += time_delta;

    for (Peer *peer = ft->peers; peer != NULL; peer = peer->next)
    {
        /* Capture next BEFORE the body: the body may free the node. */
        Send_Transfer *st = peer->sends;

        while (st != NULL)
        {
            Send_Transfer *next = st->next;
            iterate_send_transfer(ft, tox, peer, st);
            st = next;
        }

        Recv_Transfer *rt = peer->recvs;

        while (rt != NULL)
        {
            Recv_Transfer *next = rt->next;

            if (rt->state == RECV_PENDING_ACCEPT)
            {
                /* The app never answered (or events were lost). */
                if (ft->now - rt->last_activity >= ft->options.give_up_timeout)
                {
                    free_recv(peer, rt);
                }
            }
            else if (rt->state == RECV_RECEIVING)
            {
                /* Retry deliveries postponed by OOM, then check age. */
                deliver_recv(ft, tox, peer, rt);

                if (rt->state == RECV_RECEIVING
                    && ft->now - rt->last_activity >= ft->options.give_up_timeout)
                {
                    enqueue_ended(ft, tox, peer->group_number, peer->peer_id,
                                  rt->transfer_id, NGC_FT_END_TIMEOUT);
                    free_recv(peer, rt);
                }
            }
            else
            {
                /* RECV_DONE: linger finished, clean up the leftover. */
                if (ft->now - rt->last_activity >= ft->options.give_up_timeout)
                {
                    free_recv(peer, rt);
                }
            }

            rt = next;
        }
    }
}

/* ================================================================== */
/* 8. callback firing + pull completions (NO lock during user code)    */
/* ================================================================== */

/* After recv_init_cb returned: apply the accept/deny decision.
 * Re-validate everything: the transfer may be gone (stopped, timed
 * out) or the id may have been reused (generation check). */
static void complete_recv_init(NGC_FT *ft, const Event *ev, bool accept)
{
    pthread_mutex_lock(&ft->lock);
    Peer *peer = find_peer(ft, ev->group_number, ev->peer_id);

    if (peer != NULL)
    {
        Recv_Transfer *t = find_recv(peer, ev->transfer_id);

        if (t != NULL && t->generation == ev->generation
            && t->state == RECV_PENDING_ACCEPT)
        {
            if (accept)
            {
                t->state = RECV_RECEIVING;
                t->last_activity = ft->now;
                send_init_ack_pkt(ev->tox, ev->group_number, ev->peer_id,
                                  ev->transfer_id);
            }
            else
            {
                send_init_deny_pkt(ev->tox, ev->group_number, ev->peer_id,
                                   ev->transfer_id);
                free_recv(peer, t);
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
}

/* After send_data_cb filled the buffer: put the bytes into the slot
 * and send them. Same re-validation as above. */
static void complete_send_data(NGC_FT *ft, const Event *ev)
{
    pthread_mutex_lock(&ft->lock);
    Peer *peer = find_peer(ft, ev->group_number, ev->peer_id);

    if (peer != NULL)
    {
        Send_Transfer *t = find_send(peer, ev->transfer_id);

        if (t != NULL && t->generation == ev->generation)
        {
            for (size_t i = 0; i < NGC_FT_MAX_WINDOW; i++)
            {
                Send_Slot *slot = &t->slots[i];

                if (slot->state == SLOT_FILLING && slot->seq_id == ev->seq_id)
                {
                    memcpy(slot->data, ev->data, slot->data_size);
                    slot->state = SLOT_SENT;
                    slot->sent_at = ft->now;
                    send_data_pkt(ev->tox, ev->group_number, ev->peer_id,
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
static void fire_event(NGC_FT *ft, Event *ev)
{
    pthread_mutex_lock(&ft->lock);
    ft->in_callback = true;
    ft->callback_thread = pthread_self();
    pthread_mutex_unlock(&ft->lock);

    switch (ev->kind)
    {
        case EV_RECV_REQUEST:
        {
            if (ev->cb.recv_request != NULL)
            {
                ev->cb.recv_request(ev->tox, ev->group_number, ev->peer_id,
                                    ev->file_kind, ev->file_id,
                                    ev->file_id_size, ev->user_data);
            }

            break;
        }

        case EV_RECV_INIT:
        {
            bool accept = false;

            if (ev->cb.recv_init != NULL)
            {
                accept = ev->cb.recv_init(ev->tox, ev->group_number,
                                          ev->peer_id, ev->file_kind,
                                          ev->file_id, ev->file_id_size,
                                          ev->transfer_id, ev->offset,
                                          ev->user_data);
            }

            complete_recv_init(ft, ev, accept);
            break;
        }

        case EV_SEND_DATA:
        {
            if (ev->cb.send_data != NULL)
            {
                ev->cb.send_data(ev->tox, ev->group_number, ev->peer_id,
                                 ev->transfer_id, ev->offset, ev->data,
                                 ev->data_size, ev->user_data);
            }

            complete_send_data(ft, ev);
            break;
        }

        case EV_RECV_DATA:
        {
            if (ev->cb.recv_data != NULL)
            {
                ev->cb.recv_data(ev->tox, ev->group_number, ev->peer_id,
                                 ev->transfer_id, ev->offset, ev->data,
                                 ev->data_size, ev->user_data);
            }

            break;
        }

        case EV_ENDED:
        {
            if (ev->cb.ended != NULL)
            {
                ev->cb.ended(ev->tox, ev->group_number, ev->peer_id,
                             ev->transfer_id, ev->reason, ev->user_data);
            }

            break;
        }

        case EV_CUSTOM_PACKET:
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
            NGC_FT_LOG("unknown event kind %d\n", (int)ev->kind);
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

NGC_FT *ngc_ft_new(const NGC_FT_Options *options)
{
    NGC_FT *ft = (NGC_FT *)calloc(1, sizeof(NGC_FT));

    if (ft == NULL)
    {
        return NULL;
    }

    ft->options.init_retry_timeout = DEFAULT_INIT_RETRY;
    ft->options.give_up_timeout = DEFAULT_GIVE_UP;
    ft->options.max_window_chunks = DEFAULT_WINDOW;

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

    if (ft->options.max_window_chunks > NGC_FT_MAX_WINDOW)
    {
        ft->options.max_window_chunks = NGC_FT_MAX_WINDOW;
    }

    ft->next_generation = 1;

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

void ngc_ft_kill(NGC_FT *ft)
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
        NGC_FT_LOG("kill() from inside a callback was refused\n");
        return;
    }

    ft->dying = true;

    while (ft->active_calls > 0 || ft->dispatching)
    {
        pthread_cond_wait(&ft->idle_cond, &ft->lock);
    }

    /* Nobody is inside the API anymore: free everything. */
    Peer *peer = ft->peers;

    while (peer != NULL)
    {
        Peer *next_peer = peer->next;

        while (peer->sends != NULL)
        {
            Send_Transfer *t = peer->sends;
            peer->sends = t->next;
            free(t);
        }

        while (peer->recvs != NULL)
        {
            Recv_Transfer *t = peer->recvs;
            peer->recvs = t->next;
            free(t);
        }

        free(peer);
        peer = next_peer;
    }

    Event *ev = ft->queue_head;

    while (ev != NULL)
    {
        Event *next_ev = ev->next;
        free(ev);
        ev = next_ev;
    }

    pthread_mutex_unlock(&ft->lock);
    pthread_cond_destroy(&ft->idle_cond);
    pthread_mutex_destroy(&ft->lock);
    free(ft);
}

/* The five setters share one pattern, so they are tiny. */
void ngc_ft_set_recv_request_cb(NGC_FT *ft, ngc_ft_recv_request_cb *cb, void *user_data)
{
    if (!enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_recv_request = cb;
    ft->ud_recv_request = user_data;
    pthread_mutex_unlock(&ft->lock);
    leave(ft);
}

void ngc_ft_set_recv_init_cb(NGC_FT *ft, ngc_ft_recv_init_cb *cb, void *user_data)
{
    if (!enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_recv_init = cb;
    ft->ud_recv_init = user_data;
    pthread_mutex_unlock(&ft->lock);
    leave(ft);
}

void ngc_ft_set_send_data_cb(NGC_FT *ft, ngc_ft_send_data_cb *cb, void *user_data)
{
    if (!enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_send_data = cb;
    ft->ud_send_data = user_data;
    pthread_mutex_unlock(&ft->lock);
    leave(ft);
}

void ngc_ft_set_recv_data_cb(NGC_FT *ft, ngc_ft_recv_data_cb *cb, void *user_data)
{
    if (!enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_recv_data = cb;
    ft->ud_recv_data = user_data;
    pthread_mutex_unlock(&ft->lock);
    leave(ft);
}

void ngc_ft_set_ended_cb(NGC_FT *ft, ngc_ft_ended_cb *cb, void *user_data)
{
    if (!enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    ft->cb_ended = cb;
    ft->ud_ended = user_data;
    pthread_mutex_unlock(&ft->lock);
    leave(ft);
}

bool ngc_ft_request(NGC_FT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
                    uint32_t file_kind, const uint8_t *file_id, size_t file_id_size)
{
    if (!enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    bool ok = false;

    if (tox != NULL && file_id_size <= NGC_FT_MAX_FILE_ID
        && (file_id != NULL || file_id_size == 0))
    {
        send_request_pkt(tox, group_number, peer_id, file_kind,
                         file_id, file_id_size);
        ok = true;
    }

    pthread_mutex_unlock(&ft->lock);
    dispatch_events(ft);
    leave(ft);
    return ok;
}

bool ngc_ft_start(NGC_FT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
                  uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
                  uint64_t file_size, uint8_t *out_transfer_id)
{
    if (!enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    bool ok = false;

    if (tox == NULL || file_id_size > NGC_FT_MAX_FILE_ID
        || (file_id == NULL && file_id_size > 0)
        || file_size == 0 || file_size > NGC_FT_MAX_FILE_SIZE)
    {
        pthread_mutex_unlock(&ft->lock);
        dispatch_events(ft);
        leave(ft);
        return false;
    }

    Tox_Err_Group_Peer_Query qerr;
    Tox_Connection conn =
        tox_group_peer_get_connection_status(tox, group_number, peer_id, &qerr);

    if (qerr != TOX_ERR_GROUP_PEER_QUERY_OK || conn == TOX_CONNECTION_NONE)
    {
        NGC_FT_LOG("start: peer offline or unknown\n");
        pthread_mutex_unlock(&ft->lock);
        dispatch_events(ft);
        leave(ft);
        return false;
    }

    Peer *peer = get_peer(ft, group_number, peer_id);

    if (peer != NULL)
    {
        uint8_t tf = 0;

        if (alloc_transfer_id(peer, &tf))
        {
            Send_Transfer *t = (Send_Transfer *)calloc(1, sizeof(Send_Transfer));

            if (t != NULL)
            {
                t->transfer_id = tf;
                t->generation = ft->next_generation++;
                t->file_kind = file_kind;
                t->file_id_size = file_id_size;

                if (file_id_size > 0)
                {
                    memcpy(t->file_id, file_id, file_id_size);
                }

                t->file_size = file_size;
                t->state = SEND_INIT_SENT;
                t->inits_sent = 1;
                t->last_activity = ft->now;
                t->window = 2;
                t->next = peer->sends;
                peer->sends = t;

                send_init_pkt(tox, group_number, peer_id, t);

                if (out_transfer_id != NULL)
                {
                    *out_transfer_id = tf;
                }

                ok = true;
            }
            else
            {
                NGC_FT_LOG("out of memory allocating send transfer\n");
            }
        }
        else
        {
            NGC_FT_LOG("start: no free transfer id\n");
        }
    }

    pthread_mutex_unlock(&ft->lock);
    dispatch_events(ft);
    leave(ft);
    return ok;
}

bool ngc_ft_stop(NGC_FT *ft, Tox *tox, uint32_t group_number, uint32_t peer_id,
                 uint8_t transfer_id, uint8_t reason)
{
    if (!enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    bool ok = false;

    if (tox != NULL)
    {
        Peer *peer = find_peer(ft, group_number, peer_id);

        if (peer != NULL)
        {
            /* Send direction first, then receive direction. */
            Send_Transfer *st = find_send(peer, transfer_id);

            if (st != NULL)
            {
                send_stop_pkt(tox, group_number, peer_id, transfer_id, reason);
                enqueue_ended(ft, tox, group_number, peer_id, transfer_id,
                              NGC_FT_END_STOPPED_LOCAL);
                free_send(peer, st);
                ok = true;
            }
            else
            {
                Recv_Transfer *rt = find_recv(peer, transfer_id);

                if (rt != NULL)
                {
                    send_stop_pkt(tox, group_number, peer_id, transfer_id, reason);
                    enqueue_ended(ft, tox, group_number, peer_id, transfer_id,
                                  NGC_FT_END_STOPPED_LOCAL);
                    free_recv(peer, rt);
                    ok = true;
                }
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
    dispatch_events(ft);
    leave(ft);
    return ok;
}

void ngc_ft_iterate(NGC_FT *ft, Tox *tox, float time_delta)
{
    if (!enter(ft))
    {
        return;
    }

    pthread_mutex_lock(&ft->lock);
    iterate_locked(ft, tox, time_delta);
    pthread_mutex_unlock(&ft->lock);
    dispatch_events(ft);
    leave(ft);
}

void ngc_ft_feed(Tox *tox, uint32_t group_number, uint32_t peer_id,
                 const uint8_t *data, size_t length, void *user_data)
{
    NGC_FT *ft = (NGC_FT *)user_data;

    if (!enter(ft))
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
            case PKT_REQUEST:
            {
                handle_request(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case PKT_INIT:
            {
                handle_init(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case PKT_INIT_ACK:
            {
                handle_init_ack(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case PKT_DATA:
            {
                handle_data(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case PKT_DATA_ACK:
            {
                handle_data_ack(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case PKT_STOP:
            {
                handle_stop(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            case PKT_INIT_DENY:
            {
                handle_init_deny(ft, tox, group_number, peer_id, payload, payload_len);
                break;
            }

            default:
            {
                /* The old tox_ngc_ext demux feature: hand unknown ids
                 * to a registered handler, as a queued event. */
                ngc_ft_packet_cb *cb = ft->packet_handlers[id];

                if (cb != NULL && payload_len <= NGC_FT_MAX_PACKET)
                {
                    Event *ev = new_event(EV_CUSTOM_PACKET);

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
                        enqueue_event(ft, ev);
                    }
                }

                break;
            }
        }
    }

    pthread_mutex_unlock(&ft->lock);
    dispatch_events(ft);
    leave(ft);
}

bool ngc_ft_set_packet_handler(NGC_FT *ft, uint8_t packet_id,
                               ngc_ft_packet_cb *cb, void *user_data)
{
    if (packet_id == 0x00 || (packet_id >= PKT_REQUEST && packet_id <= PKT_INIT_DENY))
    {
        return false;   /* reserved for the transfer engine */
    }

    if (!enter(ft))
    {
        return false;
    }

    pthread_mutex_lock(&ft->lock);
    ft->packet_handlers[packet_id] = cb;
    ft->packet_ud[packet_id] = user_data;
    pthread_mutex_unlock(&ft->lock);
    leave(ft);
    return true;
}
