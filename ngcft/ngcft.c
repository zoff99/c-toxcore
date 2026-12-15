/*
 * ngcft.c - send files to one peer in a Tox NGC group, in pure C.
 *
 * Read ngcft.h first. The protocol is described in docs/ngcft_spec.md.
 *
 * How it works:
 *   - There is one list of transfers. Each transfer has a state.
 *   - ngcft_offer(), ngcft_answer(), ... only change the state.
 *   - ngcft_iterate() does all the work:
 *       1. it reads the received packets, and changes the states
 *       2. it looks at each transfer, calls your callbacks and sends packets
 *
 * The rules in this file:
 *   - ft->lock protects everything in NGCFT. The lock is never held while
 *     Tox or a callback is called.
 *   - Only one thread can be in ngcft_iterate(). But other threads can change
 *     or remove a transfer whenever the lock is free. So never keep a pointer
 *     to a transfer without the lock. Look it up again and check its state.
 *   - Group numbers and peer ids are never stored, because Tox gives them to
 *     somebody else later. They are looked up right before they are used.
 */

/* This must be above all includes, to get clock_gettime() in C99. */
#if !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE) && !defined(_XOPEN_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "ngcft.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#if !defined(WIN32_LEAN_AND_MEAN)   /* the amalgamation has it already */
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach/mach_time.h>
#else
#include <time.h>
#endif

/* ================================================================== */
/* 1. Constants and structs                                             */
/* ================================================================== */

/* The packet ids. */
#define NGCFT_PACKET_REQUEST   0xC0
#define NGCFT_PACKET_INIT      0xC1
#define NGCFT_PACKET_INIT_ACK  0xC2
#define NGCFT_PACKET_DATA      0xC3
#define NGCFT_PACKET_DATA_ACK  0xC4
#define NGCFT_PACKET_END_ACK   0xC5
#define NGCFT_PACKET_END       0xC6
#define NGCFT_PACKET_RESUME    0xC7

/* The versions of the protocol that this file speaks. */
#define NGCFT_VERSION      2   /* the newest */
#define NGCFT_VERSION_MIN  2   /* the oldest */

/* Sizes in bytes. */
#define NGCFT_ID_SIZE           32    /* each of the 4 IDs */
#define NGCFT_FINGERPRINT_SIZE  16
#define NGCFT_HEADER_SIZE       129   /* packet id + 4 IDs */
#define NGCFT_FILENAME_SIZE     255   /* the filename field in INIT */
#define NGCFT_REQUEST_SIZE      (NGCFT_HEADER_SIZE + 1)
#define NGCFT_INIT_SIZE         (NGCFT_HEADER_SIZE + 1 + 4 + 8 + NGCFT_FILENAME_SIZE)
#define NGCFT_INIT_ACK_SIZE     (NGCFT_HEADER_SIZE + 1 + 8)
#define NGCFT_END_SIZE          (NGCFT_HEADER_SIZE + 1)
#define NGCFT_DATA_HEADER_SIZE  (1 + NGCFT_FINGERPRINT_SIZE + 8)
#define NGCFT_DATA_ACK_SIZE     (NGCFT_DATA_HEADER_SIZE + 4)
#define NGCFT_MAX_PACKET_SIZE   1372  /* the biggest lossy packet of Tox */

/* Limits. */
#define NGCFT_MAX_TRANSFERS  64     /* with one peer */
#define NGCFT_MAX_WINDOW     32     /* chunks on the way at once */
#define NGCFT_MAX_INBOX      4096   /* received packets that wait for ngcft_iterate() */

/* Times in milliseconds. */
#define NGCFT_TIME_LIMIT       (5 * 60 * 1000)   /* no progress: the transfer ends */
#define NGCFT_KEEP_ENDED       (6 * 60 * 1000)   /* must be longer than NGCFT_TIME_LIMIT */
#define NGCFT_STALL_TIME       (30 * 1000)       /* no progress: ask with RESUME */
#define NGCFT_FIRST_REPEAT     (5 * 1000)        /* repeat a packet after 5, 10, 20, 30, 30 s */
#define NGCFT_MAX_REPEAT       (30 * 1000)
#define NGCFT_SLEEP_TIME       (5 * 1000)        /* no ngcft_iterate() for this time: we slept */
#define NGCFT_FIRST_RTO        1000              /* send a chunk again after this time */
#define NGCFT_MIN_RTO          250
#define NGCFT_MAX_RTO          7500
#define NGCFT_MIN_RTT          1
#define NGCFT_MAX_RTT          2000

/* The 4 IDs of a transfer. The app never sees this struct. */
typedef struct NGCFT_Key
{
    uint8_t group_id[NGCFT_ID_SIZE];
    uint8_t sender_key[NGCFT_ID_SIZE];     /* has the file */
    uint8_t receiver_key[NGCFT_ID_SIZE];   /* gets the file */
    uint8_t file_id[NGCFT_ID_SIZE];        /* made by the app */
} NGCFT_Key;

typedef enum NGCFT_State
{
    /* The peer asked for a file. The app still has to say yes or no. */
    NGCFT_STATE_ASKED,
    /* We are the sender. */
    NGCFT_STATE_OFFERED,      /* sends INIT, waits for INIT_ACK */
    NGCFT_STATE_SENDING,      /* sends DATA */
    NGCFT_STATE_PAUSED,       /* sends RESUME, waits for INIT_ACK */
    /* We are the receiver. */
    NGCFT_STATE_REQUESTED,    /* sends REQUEST, waits for INIT */
    NGCFT_STATE_DECIDING,     /* waits for ngcft_answer() */
    NGCFT_STATE_RECEIVING,    /* gets DATA */
    /* Both. */
    NGCFT_STATE_ENDED,        /* sends END, waits for END_ACK */
    NGCFT_STATE_OVER          /* only waits until the app was told, then it is freed */
} NGCFT_State;

/* A chunk that was sent, but the peer did not confirm it yet. */
typedef struct NGCFT_Sent_Chunk
{
    bool used;
    uint64_t position;
    uint64_t sent_time;
    bool sent_again;          /* then we can not measure the round trip time */
    bool must_send;
} NGCFT_Sent_Chunk;

/* A chunk that was received, but not given to the app yet. */
typedef struct NGCFT_Received_Chunk
{
    uint8_t *data;            /* NULL: the chunk is not here */
    size_t length;
} NGCFT_Received_Chunk;

typedef struct NGCFT_Transfer
{
    struct NGCFT_Transfer *next;
    uint64_t number;                 /* 1, 2, 3, ... only to find it again in this file */

    NGCFT_Key key;
    uint8_t fingerprint[NGCFT_FINGERPRINT_SIZE];
    bool i_am_sender;
    NGCFT_State state;

    /* What we know about the file. */
    uint32_t kind;
    uint64_t file_size;
    uint8_t filename[NGCFT_FILENAME_SIZE + 1];   /* + 1: always a null byte at the end */
    size_t filename_length;

    uint8_t version;                 /* both sides use this version */
    /* What the app knows, and what we still have to tell it. */
    bool app_knows;                  /* the app has heard of this transfer */
    bool tell_offer;                 /* call on_offer */
    bool tell_ended;                 /* call on_ended */
    bool is_telling_ended;           /* on_ended is running right now */
    NGCFT_End_Reason end_reason;

    /* Times. */
    uint64_t last_progress;          /* for the 5 minute limit */
    uint64_t ended_time;
    uint64_t last_move;              /* for the 30 second limit */
    uint64_t repeat_time;            /* send INIT, REQUEST, RESUME or END again at this time */
    uint64_t repeat_gap;
    bool peer_was_there;

    /* Only for the sender. */
    uint64_t acked;                  /* the receiver has all bytes before this position */
    uint64_t next_position;          /* the next new chunk */
    uint32_t window;                 /* how many chunks can be on the way */
    uint32_t rto;                    /* send a chunk again after this time */
    NGCFT_Sent_Chunk sent[NGCFT_MAX_WINDOW];
    uint64_t best_acked;             /* the biggest value that acked ever had */
    uint32_t acked_in_window;
    uint32_t srtt;                   /* smoothed round trip time, 0 = not known yet */

    /* Only for the receiver. */
    uint64_t position;               /* the app has all bytes before this position */
    bool send_init_ack;
    bool send_data_ack;
    NGCFT_Received_Chunk received[NGCFT_MAX_WINDOW];
} NGCFT_Transfer;

/* A received packet, and who sent it. Tox knows this for sure. */
typedef struct NGCFT_Packet
{
    struct NGCFT_Packet *next;
    uint8_t group_id[NGCFT_ID_SIZE];
    uint8_t peer_key[NGCFT_ID_SIZE];
    uint8_t own_key[NGCFT_ID_SIZE];
    size_t length;
    uint8_t data[NGCFT_MAX_PACKET_SIZE];
} NGCFT_Packet;

/* A packet that we send as a direct answer, without a transfer. */
typedef struct NGCFT_Reply
{
    uint8_t packet_id;        /* 0 = no answer, NGCFT_PACKET_END or NGCFT_PACKET_END_ACK */
    NGCFT_End_Reason reason;
} NGCFT_Reply;

struct NGCFT
{
    struct NGCFT *next;              /* protected by ngcft_all_lock */
    uint32_t users;                  /* protected by ngcft_all_lock, see ngcft_enter() */

    pthread_mutex_t lock;            /* protects everything below */

    /* For ngcft_iterate(). */
    bool is_iterating;
    pthread_t iterate_thread;
    uint64_t last_iterate_time;

    NGCFT_Transfer *transfers;       /* the oldest first */
    uint64_t last_number;

    NGCFT_Packet *inbox_first;
    NGCFT_Packet *inbox_last;
    uint32_t inbox_count;

    ngcft_on_offer_cb *on_offer;
    void *on_offer_data;
    ngcft_on_request_cb *on_request;
    void *on_request_data;
    ngcft_on_read_cb *on_read;
    void *on_read_data;
    ngcft_on_write_cb *on_write;
    void *on_write_data;
    ngcft_on_ended_cb *on_ended;
    void *on_ended_data;
};

/* ================================================================== */
/* 2. The lock                                                          */
/* ================================================================== */

/* All NGCFT that exist. So we notice if a function is called with an NGCFT that
 * another thread has killed, and do nothing. If you need both locks, always
 * take ngcft_all_lock first. */
static pthread_mutex_t ngcft_all_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ngcft_user_has_left = PTHREAD_COND_INITIALIZER;
static NGCFT *ngcft_all = NULL;

/* Returns the place where the pointer to ft is, or NULL if ft does not exist.
 * Call with ngcft_all_lock. */
static NGCFT **ngcft_find_context(const NGCFT *ft)
{
    for (NGCFT **place = &ngcft_all; *place != NULL; place = &(*place)->next)
    {
        if (*place == ft)
        {
            return place;
        }
    }

    return NULL;
}

/* Every public function starts with ngcft_enter() and ends with ngcft_leave().
 * ngcft_enter() takes ft->lock. Returns false if ft is NULL or was killed,
 * then the function must return at once. ngcft_kill() waits for all users. */
static bool ngcft_enter(NGCFT *ft)
{
    pthread_mutex_lock(&ngcft_all_lock);
    bool exists = ngcft_find_context(ft) != NULL;

    if (exists)
    {
        ft->users++;
    }

    pthread_mutex_unlock(&ngcft_all_lock);

    if (exists)
    {
        pthread_mutex_lock(&ft->lock);
    }

    return exists;
}

/* Gives ft->lock back. After this, ft can be freed at any time. */
static void ngcft_leave(NGCFT *ft)
{
    pthread_mutex_unlock(&ft->lock);

    pthread_mutex_lock(&ngcft_all_lock);
    ft->users--;
    pthread_cond_broadcast(&ngcft_user_has_left);
    pthread_mutex_unlock(&ngcft_all_lock);
}

/* Is this function called from inside of a callback? Call with the lock. */
static bool ngcft_is_in_callback(const NGCFT *ft)
{
    return ft->is_iterating && pthread_equal(ft->iterate_thread, pthread_self()) != 0;
}

/* ================================================================== */
/* 3. Small helpers, they need no lock                                  */
/* ================================================================== */

#if defined(NGCFT_TEST_CLOCK)
uint64_t ngcft_test_clock_ms(void);   /* the unit tests make their own time */
#endif

/* Milliseconds from a clock that never jumps. It must also count while the
 * phone sleeps, so CLOCK_MONOTONIC is wrong on Linux and Android. */
static uint64_t ngcft_clock_ms(void)
{
#if defined(NGCFT_TEST_CLOCK)
    return ngcft_test_clock_ms();
#elif defined(_WIN32)
    return (uint64_t)GetTickCount64();
#elif defined(__APPLE__)
    mach_timebase_info_data_t info;
    mach_timebase_info(&info);
    return mach_continuous_time() / 1000000 * info.numer / info.denom;
#else
    struct timespec now;
#if defined(CLOCK_BOOTTIME)

    if (clock_gettime(CLOCK_BOOTTIME, &now) == 0)
    {
        return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    }

#endif
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
#endif
}

/* Write the lowest count bytes of number, the lowest byte first. */
static void ngcft_put_number(uint8_t *out, uint64_t number, int count)
{
    for (int i = 0; i < count; i++)
    {
        out[i] = (uint8_t)(number >> (8 * i));
    }
}

static uint64_t ngcft_get_number(const uint8_t *data, int count)
{
    uint64_t number = 0;

    for (int i = 0; i < count; i++)
    {
        number = number | ((uint64_t)data[i] << (8 * i));
    }

    return number;
}

static bool ngcft_same_id(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, NGCFT_ID_SIZE) == 0;
}

static bool ngcft_same_key(const NGCFT_Key *a, const NGCFT_Key *b)
{
    return ngcft_same_id(a->group_id, b->group_id)
           && ngcft_same_id(a->sender_key, b->sender_key)
           && ngcft_same_id(a->receiver_key, b->receiver_key)
           && ngcft_same_id(a->file_id, b->file_id);
}

static NGCFT_Key ngcft_make_key(const uint8_t *group_id, const uint8_t *sender_key,
                                const uint8_t *receiver_key, const uint8_t *file_id)
{
    NGCFT_Key key;
    memcpy(key.group_id, group_id, NGCFT_ID_SIZE);
    memcpy(key.sender_key, sender_key, NGCFT_ID_SIZE);
    memcpy(key.receiver_key, receiver_key, NGCFT_ID_SIZE);
    memcpy(key.file_id, file_id, NGCFT_ID_SIZE);
    return key;
}

/* The 129 byte header: the packet id and the 4 IDs. */
static void ngcft_write_header(uint8_t *out, uint8_t packet_id, const NGCFT_Key *key)
{
    out[0] = packet_id;
    memcpy(out + 1, key->group_id, NGCFT_ID_SIZE);
    memcpy(out + 33, key->sender_key, NGCFT_ID_SIZE);
    memcpy(out + 65, key->receiver_key, NGCFT_ID_SIZE);
    memcpy(out + 97, key->file_id, NGCFT_ID_SIZE);
}

/* The first 16 bytes of the SHA-256 of the 4 IDs. DATA and DATA_ACK contain
 * this instead of the 4 IDs, because it is much shorter. */
static void ngcft_make_fingerprint(const NGCFT_Key *key, uint8_t *fingerprint)
{
    uint8_t header[NGCFT_HEADER_SIZE];
    ngcft_write_header(header, 0, key);

    uint8_t hash[TOX_HASH_LENGTH];
    tox_hash(hash, header + 1, NGCFT_HEADER_SIZE - 1);   /* + 1: without the packet id */
    memcpy(fingerprint, hash, NGCFT_FINGERPRINT_SIZE);
}

/* Size of the UTF-8 character at text (1 to 4 bytes), or 0 if it is broken. */
static size_t ngcft_utf8_char_size(const uint8_t *text, size_t bytes_left)
{
    uint8_t first = text[0];
    size_t size;
    uint32_t code;       /* the unicode number of the character */
    uint32_t min_code;   /* smaller numbers must use fewer bytes */

    if (first < 0x80)
    {
        return 1;        /* plain ASCII */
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
        return 0;        /* no character can start with this byte */
    }

    if (size > bytes_left)
    {
        return 0;        /* the text ends in the middle of the character */
    }

    for (size_t i = 1; i < size; i++)
    {
        if ((text[i] & 0xC0) != 0x80)
        {
            return 0;    /* this byte does not belong to the character */
        }

        code = (code << 6) | (text[i] & 0x3F);
    }

    bool is_surrogate = code >= 0xD800 && code <= 0xDFFF;

    if (code < min_code || code > 0x10FFFF || is_surrogate)
    {
        return 0;        /* not allowed in UTF-8 */
    }

    return size;
}

/* Copy a filename that is at most 255 bytes long. It ends at the first null
 * byte. Broken UTF-8 bytes become '_'. out needs NGCFT_FILENAME_SIZE + 1
 * bytes and is filled up with null bytes. Returns the length of the name. */
static size_t ngcft_copy_filename(uint8_t *out, const uint8_t *filename, size_t max_length)
{
    memset(out, 0, NGCFT_FILENAME_SIZE + 1);
    size_t length = 0;

    while (length < max_length && filename[length] != 0)
    {
        out[length] = filename[length];
        length++;
    }

    size_t i = 0;

    while (i < length)
    {
        size_t char_size = ngcft_utf8_char_size(out + i, length - i);

        if (char_size == 0)
        {
            out[i] = '_';
            char_size = 1;
        }

        i += char_size;
    }

    return length;
}

/* Is this a packet of ngcft with the right length? */
static bool ngcft_length_is_ok(uint8_t packet_id, size_t length)
{
    switch (packet_id)
    {
        /* These 3 can be longer in newer versions. The extra bytes are ignored. */
        case NGCFT_PACKET_REQUEST:
        {
            return length >= NGCFT_REQUEST_SIZE && length <= NGCFT_MAX_PACKET_SIZE;
        }

        case NGCFT_PACKET_INIT:
        {
            return length >= NGCFT_INIT_SIZE && length <= NGCFT_MAX_PACKET_SIZE;
        }

        case NGCFT_PACKET_INIT_ACK:
        {
            return length >= NGCFT_INIT_ACK_SIZE && length <= NGCFT_MAX_PACKET_SIZE;
        }

        case NGCFT_PACKET_DATA:
        {
            return length > NGCFT_DATA_HEADER_SIZE
                   && length <= NGCFT_DATA_HEADER_SIZE + NGCFT_CHUNK_SIZE;
        }

        case NGCFT_PACKET_DATA_ACK:
        {
            return length == NGCFT_DATA_ACK_SIZE;
        }

        case NGCFT_PACKET_END:
        {
            return length == NGCFT_END_SIZE;
        }

        case NGCFT_PACKET_END_ACK:
        case NGCFT_PACKET_RESUME:
        {
            return length == NGCFT_HEADER_SIZE;
        }

        default:
        {
            return false;
        }
    }
}

/* Make a reason out of the byte in an END packet. */
static NGCFT_End_Reason ngcft_read_end_reason(uint8_t reason, bool from_sender)
{
    if (reason > NGCFT_END_REASON_WRONG_VERSION && reason < NGCFT_END_REASON_APP_FIRST)
    {
        return NGCFT_END_REASON_STOPPED;   /* reserved, maybe from a newer version */
    }

    if (reason == NGCFT_END_REASON_COMPLETE && from_sender)
    {
        return NGCFT_END_REASON_STOPPED;   /* only the receiver can know that */
    }

    return (NGCFT_End_Reason)reason;
}

/* The newest version that both sides speak, or 0 if there is none. */
static uint8_t ngcft_choose_version(uint8_t peer_version)
{
    if (peer_version < NGCFT_VERSION_MIN)
    {
        return 0;
    }

    if (peer_version > NGCFT_VERSION)
    {
        return NGCFT_VERSION;
    }

    return peer_version;
}

/* ================================================================== */
/* 4. The list of transfers. Call all these functions with the lock.    */
/* ================================================================== */

static const uint8_t *ngcft_other_key(const NGCFT_Key *key, bool i_am_sender)
{
    if (i_am_sender)
    {
        return key->receiver_key;
    }

    return key->sender_key;
}

/* Returns NULL if it was removed. */
static NGCFT_Transfer *ngcft_find_number(NGCFT *ft, uint64_t number)
{
    for (NGCFT_Transfer *t = ft->transfers; t != NULL; t = t->next)
    {
        if (t->number == number)
        {
            return t;
        }
    }

    return NULL;
}

/* Returns NULL if there is no such transfer. A transfer that is over does not
 * count: only the app does not know it yet. */
static NGCFT_Transfer *ngcft_find_key(NGCFT *ft, const NGCFT_Key *key)
{
    for (NGCFT_Transfer *t = ft->transfers; t != NULL; t = t->next)
    {
        if (t->state == NGCFT_STATE_OVER)
        {
            continue;
        }

        if (ngcft_same_key(&t->key, key))
        {
            return t;
        }
    }

    return NULL;
}

/* How many transfers do we have with this peer, in both directions? */
static uint32_t ngcft_count_transfers(const NGCFT *ft, const NGCFT_Key *key, bool i_am_sender)
{
    const uint8_t *peer_key = ngcft_other_key(key, i_am_sender);
    uint32_t count = 0;

    for (const NGCFT_Transfer *t = ft->transfers; t != NULL; t = t->next)
    {
        if (t->state == NGCFT_STATE_OVER)
        {
            continue;
        }

        if (ngcft_same_id(t->key.group_id, key->group_id)
            && ngcft_same_id(ngcft_other_key(&t->key, t->i_am_sender), peer_key))
        {
            count++;
        }
    }

    return count;
}

/* Send a repeated packet now, then after 5, 10, 20, 30, 30, ... seconds. */
static void ngcft_start_repeat(NGCFT_Transfer *t, uint64_t now)
{
    t->repeat_gap = NGCFT_FIRST_REPEAT;
    t->repeat_time = now;

    /* While we receive, RESUME is only needed after 30 s without progress. */
    if (t->state == NGCFT_STATE_RECEIVING && t->last_move + NGCFT_STALL_TIME > now)
    {
        t->repeat_time = t->last_move + NGCFT_STALL_TIME;
    }
}

/* Is it time to send the repeated packet? Then also set the next time. */
static bool ngcft_repeat_is_due(NGCFT_Transfer *t, uint64_t now)
{
    if (now < t->repeat_time)
    {
        return false;
    }

    t->repeat_time = now + t->repeat_gap;
    t->repeat_gap = t->repeat_gap * 2;

    if (t->repeat_gap > NGCFT_MAX_REPEAT)
    {
        t->repeat_gap = NGCFT_MAX_REPEAT;
    }

    return true;
}

/* Add a transfer at the end of the list. Returns NULL if there is no memory. */
static NGCFT_Transfer *ngcft_add_transfer(NGCFT *ft, const NGCFT_Key *key, bool i_am_sender,
                                          NGCFT_State state, uint64_t now)
{
    NGCFT_Transfer *t = (NGCFT_Transfer *)calloc(1, sizeof(NGCFT_Transfer));

    if (t == NULL)
    {
        return NULL;
    }

    ft->last_number++;
    t->number = ft->last_number;
    t->key = *key;
    ngcft_make_fingerprint(key, t->fingerprint);
    t->i_am_sender = i_am_sender;
    t->state = state;
    t->last_progress = now;
    ngcft_start_repeat(t, now);

    NGCFT_Transfer **place = &ft->transfers;

    while (*place != NULL)
    {
        place = &(*place)->next;
    }

    *place = t;
    return t;
}

/* Forget all chunks that were received, but not given to the app. */
static void ngcft_free_chunks(NGCFT_Transfer *t)
{
    for (int i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        free(t->received[i].data);
        t->received[i].data = NULL;
        t->received[i].length = 0;
    }
}

static void ngcft_remove_transfer(NGCFT *ft, NGCFT_Transfer *t)
{
    NGCFT_Transfer **place = &ft->transfers;

    while (*place != t)
    {
        place = &(*place)->next;
    }

    *place = t->next;
    ngcft_free_chunks(t);
    free(t);
}

/* WE end a transfer. The peer gets END until it answers with END_ACK. */
static void ngcft_end_transfer(NGCFT_Transfer *t, NGCFT_End_Reason reason, uint64_t now)
{
    ngcft_free_chunks(t);
    t->state = NGCFT_STATE_ENDED;
    t->end_reason = reason;
    t->tell_ended = t->app_knows;
    t->ended_time = now;
    ngcft_start_repeat(t, now);
}

/* It is over, also for the peer. Tell the app if it does not know it yet. */
static void ngcft_finish_transfer(NGCFT *ft, NGCFT_Transfer *t, NGCFT_End_Reason reason)
{
    if (t->state == NGCFT_STATE_OVER)
    {
        return;
    }

    if (t->state != NGCFT_STATE_ENDED)
    {
        t->end_reason = reason;
        t->tell_ended = t->app_knows;
    }

    if (t->tell_ended)
    {
        ngcft_free_chunks(t);
        t->state = NGCFT_STATE_OVER;
    }
    else
    {
        ngcft_remove_transfer(ft, t);
    }
}

/* ================================================================== */
/* 5. Asking Tox and sending. Call all these functions WITHOUT the lock. */
/* ================================================================== */

typedef enum NGCFT_Presence
{
    NGCFT_PRESENCE_THERE,          /* we can send now */
    NGCFT_PRESENCE_AWAY,           /* maybe the peer comes back */
    NGCFT_PRESENCE_NOT_IN_GROUP,   /* we are not in this group with this key: never again */
    NGCFT_PRESENCE_OBSERVER        /* we or the peer can not send packets */
} NGCFT_Presence;

/* Find the group number and the peer id for a transfer. They are only valid
 * right now. If the result is THERE, they were written. */
static NGCFT_Presence ngcft_find_peer(const Tox *tox, const NGCFT_Key *key, bool i_am_sender,
                                      uint32_t *group_number, uint32_t *peer_id)
{
    const uint8_t *own_key = ngcft_other_key(key, !i_am_sender);
    const uint8_t *peer_key = ngcft_other_key(key, i_am_sender);

    Tox_Err_Group_State_Queries group_error;
    *group_number = tox_group_by_chat_id(tox, key->group_id, &group_error);

    if (group_error != TOX_ERR_GROUP_STATE_QUERIES_OK)
    {
        return NGCFT_PRESENCE_NOT_IN_GROUP;
    }

    uint8_t real_own_key[TOX_GROUP_PEER_PUBLIC_KEY_SIZE];
    Tox_Err_Group_Self_Query self_error;

    if (!tox_group_self_get_public_key(tox, *group_number, real_own_key, &self_error)
        || !ngcft_same_id(real_own_key, own_key))
    {
        return NGCFT_PRESENCE_NOT_IN_GROUP;
    }

    Tox_Err_Group_Peer_Query peer_error;
    *peer_id = tox_group_peer_by_public_key(tox, *group_number, peer_key, &peer_error);

    if (peer_error != TOX_ERR_GROUP_PEER_QUERY_OK)
    {
        return NGCFT_PRESENCE_AWAY;
    }

    Tox_Connection connection =
        tox_group_peer_get_connection_status(tox, *group_number, *peer_id, &peer_error);

    if (peer_error != TOX_ERR_GROUP_PEER_QUERY_OK || connection == TOX_CONNECTION_NONE)
    {
        return NGCFT_PRESENCE_AWAY;
    }

    Tox_Group_Role own_role = tox_group_self_get_role(tox, *group_number, &self_error);

    if (self_error == TOX_ERR_GROUP_SELF_QUERY_OK && own_role == TOX_GROUP_ROLE_OBSERVER)
    {
        return NGCFT_PRESENCE_OBSERVER;
    }

    Tox_Group_Role peer_role = tox_group_peer_get_role(tox, *group_number, *peer_id, &peer_error);

    if (peer_error == TOX_ERR_GROUP_PEER_QUERY_OK && peer_role == TOX_GROUP_ROLE_OBSERVER)
    {
        return NGCFT_PRESENCE_OBSERVER;
    }

    return NGCFT_PRESENCE_THERE;
}

/* Send a packet to the other peer of this key. The numbers of Tox are looked
 * up right before, so a packet can never go to somebody else. */
static bool ngcft_send(const Tox *tox, const NGCFT_Key *key, bool i_am_sender, bool lossless,
                       const uint8_t *data, size_t length)
{
    uint32_t group_number;
    uint32_t peer_id;

    if (ngcft_find_peer(tox, key, i_am_sender, &group_number, &peer_id) != NGCFT_PRESENCE_THERE)
    {
        return false;
    }

    Tox_Err_Group_Send_Custom_Private_Packet error;
    return tox_group_send_custom_private_packet(tox, group_number, peer_id, lossless,
                                                data, length, &error);
}

/* The byte for an END packet. Some reasons are only for our own app. */
static uint8_t ngcft_wire_reason(NGCFT_End_Reason reason)
{
    if (reason == NGCFT_END_REASON_NOT_IN_GROUP || reason == NGCFT_END_REASON_OBSERVER)
    {
        return NGCFT_END_REASON_STOPPED;
    }

    return (uint8_t)reason;
}

/* Send a packet that has only the header, or the header and one more byte. */
static bool ngcft_send_header(const Tox *tox, const NGCFT_Key *key, bool i_am_sender,
                              uint8_t packet_id, uint8_t last_byte)
{
    uint8_t packet[NGCFT_HEADER_SIZE + 1];
    size_t length = NGCFT_HEADER_SIZE + 1;
    ngcft_write_header(packet, packet_id, key);
    packet[NGCFT_HEADER_SIZE] = last_byte;

    if (packet_id == NGCFT_PACKET_END_ACK || packet_id == NGCFT_PACKET_RESUME)
    {
        length = NGCFT_HEADER_SIZE;
    }

    return ngcft_send(tox, key, i_am_sender, true, packet, length);
}

static bool ngcft_send_init(const Tox *tox, const NGCFT_Transfer *t)
{
    uint8_t packet[NGCFT_INIT_SIZE];
    ngcft_write_header(packet, NGCFT_PACKET_INIT, &t->key);
    packet[129] = NGCFT_VERSION;
    ngcft_put_number(packet + 130, t->kind, 4);
    ngcft_put_number(packet + 134, t->file_size, 8);
    memcpy(packet + 142, t->filename, NGCFT_FILENAME_SIZE);
    return ngcft_send(tox, &t->key, t->i_am_sender, true, packet, sizeof(packet));
}

static bool ngcft_send_init_ack(const Tox *tox, const NGCFT_Transfer *t)
{
    uint8_t packet[NGCFT_INIT_ACK_SIZE];
    ngcft_write_header(packet, NGCFT_PACKET_INIT_ACK, &t->key);
    packet[129] = t->version;
    ngcft_put_number(packet + 130, t->position, 8);
    return ngcft_send(tox, &t->key, t->i_am_sender, true, packet, sizeof(packet));
}

static bool ngcft_send_data_ack(const Tox *tox, const NGCFT_Transfer *t)
{
    uint32_t chunk_bits = 0;

    for (uint32_t i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        uint64_t position = t->position + (uint64_t)i * NGCFT_CHUNK_SIZE;
        uint64_t place = position / NGCFT_CHUNK_SIZE % NGCFT_MAX_WINDOW;

        if (t->received[place].data != NULL)
        {
            chunk_bits = chunk_bits | ((uint32_t)1 << i);
        }
    }

    uint8_t packet[NGCFT_DATA_ACK_SIZE];
    packet[0] = NGCFT_PACKET_DATA_ACK;
    memcpy(packet + 1, t->fingerprint, NGCFT_FINGERPRINT_SIZE);
    ngcft_put_number(packet + 17, t->position, 8);
    ngcft_put_number(packet + 25, chunk_bits, 4);
    return ngcft_send(tox, &t->key, t->i_am_sender, false, packet, sizeof(packet));
}

/* ================================================================== */
/* 6. Received packets. Call all these functions with the lock.         */
/* ================================================================== */

/* Are the group and the peer, as Tox reports them, the ones in this key?
 * And may this peer send this packet? */
static bool ngcft_sender_is_ok(const NGCFT_Packet *packet, const NGCFT_Key *key)
{
    if (!ngcft_same_id(packet->group_id, key->group_id))
    {
        return false;
    }

    bool from_sender = ngcft_same_id(packet->peer_key, key->sender_key)
                       && ngcft_same_id(packet->own_key, key->receiver_key);
    bool from_receiver = ngcft_same_id(packet->peer_key, key->receiver_key)
                         && ngcft_same_id(packet->own_key, key->sender_key);

    switch (packet->data[0])
    {
        case NGCFT_PACKET_INIT:
        case NGCFT_PACKET_DATA:
        {
            return from_sender;
        }

        case NGCFT_PACKET_REQUEST:
        case NGCFT_PACKET_INIT_ACK:
        case NGCFT_PACKET_DATA_ACK:
        {
            return from_receiver;
        }

        default:
        {
            return from_sender || from_receiver;   /* END, END_ACK, RESUME */
        }
    }
}

/* Find the transfer of a DATA or DATA_ACK packet. Both checks are needed:
 * what Tox says about the sender, and the fingerprint. Never use only one. */
static NGCFT_Transfer *ngcft_find_fingerprint(NGCFT *ft, const NGCFT_Packet *packet)
{
    for (NGCFT_Transfer *t = ft->transfers; t != NULL; t = t->next)
    {
        if (t->state == NGCFT_STATE_OVER)
        {
            continue;
        }

        if (ngcft_sender_is_ok(packet, &t->key)
            && memcmp(packet->data + 1, t->fingerprint, NGCFT_FINGERPRINT_SIZE) == 0)
        {
            return t;
        }
    }

    return NULL;
}

/* We can not go on with this packet. End the transfer if we have one,
 * otherwise only tell the peer. */
static void ngcft_refuse(NGCFT_Transfer *t, NGCFT_End_Reason reason, NGCFT_Reply *reply,
                         uint64_t now)
{
    if (t == NULL)
    {
        reply->packet_id = NGCFT_PACKET_END;
        reply->reason = reason;
    }
    else if (t->state == NGCFT_STATE_ENDED)
    {
        ngcft_start_repeat(t, now);   /* send END again */
    }
    else
    {
        ngcft_end_transfer(t, reason, now);
    }
}

static void ngcft_handle_request(NGCFT *ft, NGCFT_Transfer *t, const NGCFT_Key *key,
                                 const uint8_t *data, NGCFT_Reply *reply, uint64_t now)
{
    if (ngcft_choose_version(data[129]) == 0)
    {
        ngcft_refuse(t, NGCFT_END_REASON_WRONG_VERSION, reply, now);
        return;
    }

    if (t != NULL && (t->state == NGCFT_STATE_OFFERED || t->state == NGCFT_STATE_ENDED))
    {
        ngcft_start_repeat(t, now);   /* send INIT or END again */
        return;
    }

    if (t != NULL && t->state == NGCFT_STATE_ASKED)
    {
        return;
    }

    if (t != NULL)
    {
        /* The peer has accepted this file before, and now it asks for it. So its
         * client was restarted. The old transfer is over, start a new one. */
        ngcft_finish_transfer(ft, t, NGCFT_END_REASON_UNKNOWN_TRANSFER);
    }

    if (ngcft_count_transfers(ft, key, true) >= NGCFT_MAX_TRANSFERS)
    {
        ngcft_refuse(NULL, NGCFT_END_REASON_NO_FILE, reply, now);
        return;
    }

    ngcft_add_transfer(ft, key, true, NGCFT_STATE_ASKED, now);
}

static void ngcft_handle_init(NGCFT *ft, NGCFT_Transfer *t, const NGCFT_Key *key,
                              const uint8_t *data, NGCFT_Reply *reply, uint64_t now)
{
    uint8_t version = ngcft_choose_version(data[129]);
    uint32_t kind = (uint32_t)ngcft_get_number(data + 130, 4);
    uint64_t file_size = ngcft_get_number(data + 134, 8);
    uint8_t filename[NGCFT_FILENAME_SIZE + 1];
    size_t filename_length = ngcft_copy_filename(filename, data + 142, NGCFT_FILENAME_SIZE);

    if (version == 0)
    {
        ngcft_refuse(t, NGCFT_END_REASON_WRONG_VERSION, reply, now);
        return;
    }

    if (t != NULL && t->state == NGCFT_STATE_ENDED)
    {
        ngcft_start_repeat(t, now);   /* send END again */
        return;
    }

    if (t != NULL && (t->state == NGCFT_STATE_DECIDING || t->state == NGCFT_STATE_RECEIVING))
    {
        if (t->file_size != file_size || strcmp((char *)t->filename, (char *)filename) != 0)
        {
            ngcft_end_transfer(t, NGCFT_END_REASON_FILE_CHANGED, now);
            return;
        }

        t->version = version;

        if (t->state == NGCFT_STATE_RECEIVING)
        {
            /* Maybe the client of the sender was restarted, and the file is not
             * the same any more. So always start again at 0. */
            t->position = 0;
            t->send_init_ack = true;
            ngcft_free_chunks(t);
        }

        return;
    }

    if (t == NULL)
    {
        if (ngcft_count_transfers(ft, key, false) >= NGCFT_MAX_TRANSFERS)
        {
            ngcft_refuse(NULL, NGCFT_END_REASON_NOT_WANTED, reply, now);
            return;
        }

        t = ngcft_add_transfer(ft, key, false, NGCFT_STATE_DECIDING, now);

        if (t == NULL)
        {
            return;   /* no memory. The peer sends INIT again later. */
        }
    }

    t->state = NGCFT_STATE_DECIDING;
    t->version = version;
    t->kind = kind;
    t->file_size = file_size;
    memcpy(t->filename, filename, sizeof(filename));
    t->filename_length = filename_length;
    t->tell_offer = true;
}

static void ngcft_handle_init_ack(NGCFT_Transfer *t, const uint8_t *data, NGCFT_Reply *reply,
                                  uint64_t now)
{
    uint8_t version = data[129];
    uint64_t position = ngcft_get_number(data + 130, 8);

    if (t == NULL)
    {
        ngcft_refuse(NULL, NGCFT_END_REASON_UNKNOWN_TRANSFER, reply, now);
        return;
    }

    if (t->state != NGCFT_STATE_OFFERED && t->state != NGCFT_STATE_SENDING
        && t->state != NGCFT_STATE_PAUSED)
    {
        return;
    }

    if (version < NGCFT_VERSION_MIN || version > NGCFT_VERSION)
    {
        ngcft_end_transfer(t, NGCFT_END_REASON_WRONG_VERSION, now);
        return;
    }

    if (position > t->file_size
        || (position % NGCFT_CHUNK_SIZE != 0 && position != t->file_size))
    {
        return;
    }

    /* Start at this position, with nothing on the way. */
    t->state = NGCFT_STATE_SENDING;
    t->version = version;
    t->acked = position;
    t->next_position = position;
    t->last_move = now;
    t->window = 2;
    t->rto = NGCFT_FIRST_RTO;
    t->acked_in_window = 0;
    t->srtt = 0;
    memset(t->sent, 0, sizeof(t->sent));
}

static void ngcft_handle_data(NGCFT_Transfer *t, const uint8_t *data, size_t length)
{
    uint64_t position = ngcft_get_number(data + 17, 8);
    const uint8_t *bytes = data + NGCFT_DATA_HEADER_SIZE;
    size_t bytes_length = length - NGCFT_DATA_HEADER_SIZE;

    if (t == NULL || t->state != NGCFT_STATE_RECEIVING)
    {
        return;
    }

    if (position >= t->file_size || position % NGCFT_CHUNK_SIZE != 0)
    {
        return;
    }

    uint64_t right_length = t->file_size - position;

    if (right_length > NGCFT_CHUNK_SIZE)
    {
        right_length = NGCFT_CHUNK_SIZE;
    }

    if (bytes_length != right_length)
    {
        return;
    }

    if (position < t->position)
    {
        t->send_data_ack = true;   /* we have it already, the last DATA_ACK was lost */
        return;
    }

    if (position - t->position >= NGCFT_MAX_WINDOW * NGCFT_CHUNK_SIZE)
    {
        return;   /* too far away */
    }

    NGCFT_Received_Chunk *chunk =
        &t->received[position / NGCFT_CHUNK_SIZE % NGCFT_MAX_WINDOW];

    if (chunk->data == NULL)
    {
        chunk->data = (uint8_t *)malloc(bytes_length);

        if (chunk->data == NULL)
        {
            return;   /* no memory. The peer sends it again later. */
        }

        memcpy(chunk->data, bytes, bytes_length);
        chunk->length = bytes_length;
    }

    t->send_data_ack = true;
}

/* The receiver has this chunk. Measure the time and make the window bigger. */
static void ngcft_chunk_is_acked(NGCFT_Transfer *t, NGCFT_Sent_Chunk *chunk, uint64_t now)
{
    chunk->used = false;

    if (!chunk->sent_again)
    {
        uint64_t rtt = now - chunk->sent_time;

        if (rtt < NGCFT_MIN_RTT)
        {
            rtt = NGCFT_MIN_RTT;
        }

        if (rtt > NGCFT_MAX_RTT)
        {
            rtt = NGCFT_MAX_RTT;
        }

        if (t->srtt == 0)
        {
            t->srtt = (uint32_t)rtt;
        }
        else
        {
            t->srtt = (t->srtt * 7 + (uint32_t)rtt) / 8;
        }

        t->rto = t->srtt * 5 / 2;

        if (t->rto < NGCFT_MIN_RTO)
        {
            t->rto = NGCFT_MIN_RTO;
        }

        if (t->rto > NGCFT_MAX_RTO)
        {
            t->rto = NGCFT_MAX_RTO;
        }
    }

    t->acked_in_window++;

    if (t->acked_in_window >= t->window)
    {
        t->acked_in_window = 0;

        if (t->window < NGCFT_MAX_WINDOW)
        {
            t->window++;
        }
    }
}

static void ngcft_handle_data_ack(NGCFT_Transfer *t, const uint8_t *data, uint64_t now)
{
    uint64_t position = ngcft_get_number(data + 17, 8);
    uint32_t chunk_bits = (uint32_t)ngcft_get_number(data + 25, 4);

    if (t == NULL || t->state != NGCFT_STATE_SENDING)
    {
        return;
    }

    if (position < t->acked || position - t->acked > NGCFT_MAX_WINDOW * NGCFT_CHUNK_SIZE)
    {
        return;   /* an old packet, or nonsense */
    }

    if (position % NGCFT_CHUNK_SIZE != 0 && position != t->file_size)
    {
        return;
    }

    if (position > t->next_position)
    {
        /* INIT_ACK came twice, and the second one has set us back. The receiver
         * already has these chunks from before. Do not send them again. */
        t->next_position = position;
    }

    for (int i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        NGCFT_Sent_Chunk *chunk = &t->sent[i];

        if (!chunk->used)
        {
            continue;
        }

        bool is_acked = chunk->position < position;

        if (!is_acked)
        {
            /* Always smaller than 32, see ngcft_can_send_new_chunk(). */
            uint64_t bit = (chunk->position - position) / NGCFT_CHUNK_SIZE;
            is_acked = ((chunk_bits >> bit) & 1) != 0;
        }

        if (is_acked)
        {
            ngcft_chunk_is_acked(t, chunk, now);
        }
    }

    if (position > t->acked)
    {
        t->acked = position;
        t->last_move = now;
    }

    if (position > t->best_acked)
    {
        t->best_acked = position;
        t->last_progress = now;
    }
}

static void ngcft_handle_resume(NGCFT_Transfer *t, NGCFT_Reply *reply, uint64_t now)
{
    if (t == NULL)
    {
        /* Our client was restarted. Do not ask the user again. */
        ngcft_refuse(NULL, NGCFT_END_REASON_UNKNOWN_TRANSFER, reply, now);
    }
    else if (t->state == NGCFT_STATE_ENDED)
    {
        ngcft_start_repeat(t, now);   /* send END again */
    }
    else if (t->state == NGCFT_STATE_RECEIVING)
    {
        t->send_init_ack = true;      /* go on at my position */
    }
    else if (t->state == NGCFT_STATE_SENDING || t->state == NGCFT_STATE_PAUSED)
    {
        t->state = NGCFT_STATE_PAUSED;
        ngcft_start_repeat(t, now);   /* send RESUME back */
    }
}

/* Returns what must be sent back directly. */
static NGCFT_Reply ngcft_handle_packet(NGCFT *ft, const NGCFT_Packet *packet, NGCFT_Key *key,
                                       uint64_t now)
{
    const uint8_t *data = packet->data;
    NGCFT_Reply reply = { 0, NGCFT_END_REASON_STOPPED };

    if (data[0] == NGCFT_PACKET_DATA)
    {
        ngcft_handle_data(ngcft_find_fingerprint(ft, packet), data, packet->length);
        return reply;
    }

    if (data[0] == NGCFT_PACKET_DATA_ACK)
    {
        ngcft_handle_data_ack(ngcft_find_fingerprint(ft, packet), data, now);
        return reply;
    }

    /* All other packets contain the 4 IDs. */
    *key = ngcft_make_key(data + 1, data + 33, data + 65, data + 97);

    if (!ngcft_sender_is_ok(packet, key))
    {
        return reply;
    }

    NGCFT_Transfer *t = ngcft_find_key(ft, key);

    switch (data[0])
    {
        case NGCFT_PACKET_REQUEST:
        {
            ngcft_handle_request(ft, t, key, data, &reply, now);
            break;
        }

        case NGCFT_PACKET_INIT:
        {
            ngcft_handle_init(ft, t, key, data, &reply, now);
            break;
        }

        case NGCFT_PACKET_INIT_ACK:
        {
            ngcft_handle_init_ack(t, data, &reply, now);
            break;
        }

        case NGCFT_PACKET_RESUME:
        {
            ngcft_handle_resume(t, &reply, now);
            break;
        }

        case NGCFT_PACKET_END:
        {
            if (t != NULL)
            {
                bool from_sender = !t->i_am_sender;
                ngcft_finish_transfer(ft, t, ngcft_read_end_reason(data[129], from_sender));
            }

            /* Also for an unknown transfer: then our last END_ACK was lost. */
            reply.packet_id = NGCFT_PACKET_END_ACK;
            break;
        }

        case NGCFT_PACKET_END_ACK:
        {
            if (t != NULL && t->state == NGCFT_STATE_ENDED)
            {
                ngcft_finish_transfer(ft, t, t->end_reason);
            }

            break;
        }

        default:
        {
            break;
        }
    }

    return reply;
}

/* ================================================================== */
/* 7. Parts of ngcft_iterate(). Call all these functions WITHOUT the    */
/*    lock. They take the lock themselves when they need it.            */
/* ================================================================== */

/* Take the lock and find the transfer. Returns NULL if it was removed, then
 * the lock is NOT taken. */
static NGCFT_Transfer *ngcft_lock_transfer(NGCFT *ft, uint64_t number)
{
    pthread_mutex_lock(&ft->lock);
    NGCFT_Transfer *t = ngcft_find_number(ft, number);

    if (t == NULL)
    {
        pthread_mutex_unlock(&ft->lock);
    }

    return t;
}

/* Handle all packets that ngcft_feed() has received. */
static void ngcft_read_inbox(NGCFT *ft, const Tox *tox)
{
    pthread_mutex_lock(&ft->lock);
    NGCFT_Packet *packet = ft->inbox_first;
    ft->inbox_first = NULL;
    ft->inbox_last = NULL;
    ft->inbox_count = 0;
    pthread_mutex_unlock(&ft->lock);

    while (packet != NULL)
    {
        NGCFT_Key key;
        pthread_mutex_lock(&ft->lock);
        NGCFT_Reply reply = ngcft_handle_packet(ft, packet, &key, ngcft_clock_ms());
        pthread_mutex_unlock(&ft->lock);

        if (reply.packet_id != 0)
        {
            bool i_am_sender = ngcft_same_id(packet->own_key, key.sender_key);
            ngcft_send_header(tox, &key, i_am_sender, reply.packet_id, (uint8_t)reply.reason);
        }

        NGCFT_Packet *next = packet->next;
        free(packet);
        packet = next;
    }
}

/* Look at the time and at the peer, and change the state if needed. Returns
 * true if we can send something to the peer. */
static bool ngcft_check_transfer(NGCFT *ft, uint64_t number, NGCFT_Presence presence,
                                 bool we_slept, uint64_t now)
{
    NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return false;
    }

    bool is_there = presence == NGCFT_PRESENCE_THERE;

    if (presence == NGCFT_PRESENCE_NOT_IN_GROUP)
    {
        /* We can never send END to this peer again. */
        ngcft_finish_transfer(ft, t, NGCFT_END_REASON_NOT_IN_GROUP);
        pthread_mutex_unlock(&ft->lock);
        return false;
    }

    if (t->state == NGCFT_STATE_ENDED)
    {
        if (now - t->ended_time >= NGCFT_KEEP_ENDED && !t->tell_ended)
        {
            /* Now the peer has forgotten it too. */
            ngcft_remove_transfer(ft, t);
            pthread_mutex_unlock(&ft->lock);
            return false;
        }
    }
    else if (t->state != NGCFT_STATE_OVER)
    {
        if (now - t->last_progress >= NGCFT_TIME_LIMIT)
        {
            ngcft_end_transfer(t, NGCFT_END_REASON_TIMEOUT, now);
        }
        else if (presence == NGCFT_PRESENCE_OBSERVER)
        {
            ngcft_end_transfer(t, NGCFT_END_REASON_OBSERVER, now);
        }
    }

    if (t->state == NGCFT_STATE_SENDING)
    {
        if (!is_there || now - t->last_move >= NGCFT_STALL_TIME)
        {
            t->state = NGCFT_STATE_PAUSED;
            ngcft_start_repeat(t, now);
        }
    }

    if (is_there && (!t->peer_was_there || we_slept))
    {
        ngcft_start_repeat(t, now);
    }

    t->peer_was_there = is_there;
    pthread_mutex_unlock(&ft->lock);
    return is_there;
}

/* Give the received chunks to the app, in the right order. */
static void ngcft_write_chunks(NGCFT *ft, Tox *tox, uint64_t number)
{
    while (true)
    {
        NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

        if (t == NULL)
        {
            return;
        }

        NGCFT_Received_Chunk *chunk =
            &t->received[t->position / NGCFT_CHUNK_SIZE % NGCFT_MAX_WINDOW];

        if (t->state != NGCFT_STATE_RECEIVING || chunk->data == NULL)
        {
            pthread_mutex_unlock(&ft->lock);
            return;
        }

        /* Take the chunk out of the list, so nobody else can free it. */
        uint8_t *data = chunk->data;
        size_t length = chunk->length;
        chunk->data = NULL;
        chunk->length = 0;
        NGCFT_Key key = t->key;
        uint64_t position = t->position;
        ngcft_on_write_cb *callback = ft->on_write;
        void *user_data = ft->on_write_data;
        pthread_mutex_unlock(&ft->lock);

        bool is_written = false;

        if (callback != NULL)
        {
            is_written = callback(tox, key.group_id, key.sender_key, key.receiver_key,
                                  key.file_id, position, data, length, user_data);
        }

        free(data);
        t = ngcft_lock_transfer(ft, number);

        if (t == NULL)
        {
            return;
        }

        /* Was it stopped while the callback was running? */
        if (t->state == NGCFT_STATE_RECEIVING)
        {
            uint64_t now = ngcft_clock_ms();

            if (!is_written)
            {
                ngcft_end_transfer(t, NGCFT_END_REASON_STOPPED, now);
            }
            else
            {
                t->position = position + length;
                t->last_progress = now;
                t->last_move = now;
                ngcft_start_repeat(t, now);

                if (t->position == t->file_size)
                {
                    ngcft_end_transfer(t, NGCFT_END_REASON_COMPLETE, now);
                }
            }
        }

        pthread_mutex_unlock(&ft->lock);
    }
}

static void ngcft_tell_offer(NGCFT *ft, Tox *tox, uint64_t number)
{
    NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    if (t->state != NGCFT_STATE_DECIDING || !t->tell_offer)
    {
        pthread_mutex_unlock(&ft->lock);
        return;
    }

    t->tell_offer = false;
    NGCFT_Key key = t->key;
    uint32_t kind = t->kind;
    uint64_t file_size = t->file_size;
    size_t filename_length = t->filename_length;
    uint8_t filename[NGCFT_FILENAME_SIZE + 1];
    memcpy(filename, t->filename, sizeof(filename));
    ngcft_on_offer_cb *callback = ft->on_offer;
    void *user_data = ft->on_offer_data;

    if (callback == NULL)
    {
        ngcft_end_transfer(t, NGCFT_END_REASON_NOT_WANTED, ngcft_clock_ms());
    }
    else
    {
        t->app_knows = true;
    }

    pthread_mutex_unlock(&ft->lock);

    if (callback != NULL)
    {
        callback(tox, key.group_id, key.sender_key, key.receiver_key, key.file_id,
                 kind, file_size, filename, filename_length, user_data);
    }
}

static void ngcft_tell_request(NGCFT *ft, Tox *tox, uint64_t number)
{
    NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    if (t->state != NGCFT_STATE_ASKED)
    {
        pthread_mutex_unlock(&ft->lock);
        return;
    }

    NGCFT_Key key = t->key;
    ngcft_on_request_cb *callback = ft->on_request;
    void *user_data = ft->on_request_data;
    pthread_mutex_unlock(&ft->lock);

    bool has_file = false;

    if (callback != NULL)
    {
        has_file = callback(tox, key.group_id, key.sender_key, key.receiver_key, key.file_id,
                            user_data);
    }

    t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    /* If the app has called ngcft_offer(), the state is OFFERED now. */
    bool is_offered = t->state != NGCFT_STATE_ASKED;

    if (!is_offered)
    {
        ngcft_remove_transfer(ft, t);
    }

    pthread_mutex_unlock(&ft->lock);

    if (!is_offered && !has_file)
    {
        ngcft_send_header(tox, &key, true, NGCFT_PACKET_END, NGCFT_END_REASON_NO_FILE);
    }
}

static void ngcft_tell_ended(NGCFT *ft, Tox *tox, uint64_t number)
{
    NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    if (!t->tell_ended)
    {
        pthread_mutex_unlock(&ft->lock);
        return;
    }

    t->tell_ended = false;
    t->is_telling_ended = true;
    NGCFT_Key key = t->key;
    NGCFT_End_Reason reason = t->end_reason;
    ngcft_on_ended_cb *callback = ft->on_ended;
    void *user_data = ft->on_ended_data;
    pthread_mutex_unlock(&ft->lock);

    if (callback != NULL)
    {
        callback(tox, key.group_id, key.sender_key, key.receiver_key, key.file_id,
                 reason, user_data);
    }

    t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;   /* the app has started it again in the callback */
    }

    t->is_telling_ended = false;

    if (t->state == NGCFT_STATE_OVER)
    {
        ngcft_remove_transfer(ft, t);
    }

    pthread_mutex_unlock(&ft->lock);
}

/* Send the packets that only depend on the state: everything except DATA. */
static void ngcft_send_state(NGCFT *ft, const Tox *tox, uint64_t number, uint64_t now)
{
    NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    bool is_due = false;
    bool send_init_ack = false;
    bool send_data_ack = false;

    if (t->state == NGCFT_STATE_RECEIVING)
    {
        send_init_ack = t->send_init_ack;
        t->send_init_ack = false;
        send_data_ack = t->send_data_ack;
        t->send_data_ack = false;
    }

    switch (t->state)
    {
        case NGCFT_STATE_OFFERED:
        case NGCFT_STATE_PAUSED:
        case NGCFT_STATE_RECEIVING:
        case NGCFT_STATE_REQUESTED:
        case NGCFT_STATE_ENDED:
        {
            is_due = ngcft_repeat_is_due(t, now);
            break;
        }

        default:
        {
            break;
        }
    }

    NGCFT_Transfer copy = *t;   /* so we can send without the lock */
    pthread_mutex_unlock(&ft->lock);

    bool init_ack_failed = send_init_ack && !ngcft_send_init_ack(tox, &copy);

    if (send_data_ack)
    {
        ngcft_send_data_ack(tox, &copy);   /* if it is lost, the next one tells the same */
    }

    bool repeat_failed = false;

    if (is_due)
    {
        bool is_sent;

        switch (copy.state)
        {
            case NGCFT_STATE_OFFERED:
            {
                is_sent = ngcft_send_init(tox, &copy);
                break;
            }

            case NGCFT_STATE_REQUESTED:
            {
                is_sent = ngcft_send_header(tox, &copy.key, copy.i_am_sender,
                                            NGCFT_PACKET_REQUEST, NGCFT_VERSION);
                break;
            }

            case NGCFT_STATE_ENDED:
            {
                is_sent = ngcft_send_header(tox, &copy.key, copy.i_am_sender, NGCFT_PACKET_END,
                                            ngcft_wire_reason(copy.end_reason));
                break;
            }

            default:
            {
                /* PAUSED and RECEIVING */
                is_sent = ngcft_send_header(tox, &copy.key, copy.i_am_sender,
                                            NGCFT_PACKET_RESUME, 0);
                break;
            }
        }

        repeat_failed = !is_sent;
    }

    if (!repeat_failed && !init_ack_failed)
    {
        return;
    }

    /* Tox could not send it. Try it again in the next round. */
    t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    if (repeat_failed)
    {
        t->repeat_time = now;
    }

    if (init_ack_failed)
    {
        t->send_init_ack = true;
    }

    pthread_mutex_unlock(&ft->lock);
}

/* Can we send a chunk that was never sent before? Call with the lock. */
static bool ngcft_can_send_new_chunk(const NGCFT_Transfer *t)
{
    uint32_t on_the_way = 0;

    for (int i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        if (t->sent[i].used)
        {
            on_the_way++;
        }
    }

    /* The second line makes sure that the receiver needs at most 32 buffers,
     * and that each chunk has its own place in t->sent. */
    return t->next_position < t->file_size
           && t->next_position - t->acked < NGCFT_MAX_WINDOW * NGCFT_CHUNK_SIZE
           && on_the_way < t->window;
}

/* Mark all chunks that are on the way for too long. They must be sent again. */
static void ngcft_find_lost_chunks(NGCFT *ft, uint64_t number, uint64_t now)
{
    NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

    if (t == NULL)
    {
        return;
    }

    bool is_lost = false;

    for (int i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        if (t->state == NGCFT_STATE_SENDING && t->sent[i].used
            && now - t->sent[i].sent_time > t->rto)
        {
            t->sent[i].must_send = true;
            t->sent[i].sent_again = true;
            is_lost = true;
        }
    }

    if (is_lost)
    {
        /* Maybe the connection is too slow: send less at once. */
        t->window = t->window / 2;

        if (t->window < 2)
        {
            t->window = 2;
        }
    }

    pthread_mutex_unlock(&ft->lock);
}

/* Choose the next chunk to send: first the lost ones, then a new one. Returns
 * NULL if there is nothing to send now. Call with the lock. */
static NGCFT_Sent_Chunk *ngcft_next_chunk(NGCFT_Transfer *t)
{
    for (int i = 0; i < NGCFT_MAX_WINDOW; i++)
    {
        if (t->sent[i].used && t->sent[i].must_send)
        {
            return &t->sent[i];
        }
    }

    if (!ngcft_can_send_new_chunk(t))
    {
        return NULL;
    }

    NGCFT_Sent_Chunk *chunk =
        &t->sent[t->next_position / NGCFT_CHUNK_SIZE % NGCFT_MAX_WINDOW];
    chunk->used = true;
    chunk->position = t->next_position;
    chunk->sent_again = false;

    if (t->file_size - t->next_position > NGCFT_CHUNK_SIZE)
    {
        t->next_position += NGCFT_CHUNK_SIZE;
    }
    else
    {
        t->next_position = t->file_size;
    }

    return chunk;
}

/* Get bytes from the app and send them as DATA. */
static void ngcft_send_chunks(NGCFT *ft, Tox *tox, uint64_t number)
{
    ngcft_find_lost_chunks(ft, number, ngcft_clock_ms());

    while (true)
    {
        NGCFT_Transfer *t = ngcft_lock_transfer(ft, number);

        if (t == NULL)
        {
            return;
        }

        NGCFT_Sent_Chunk *chunk = NULL;

        if (t->state == NGCFT_STATE_SENDING)
        {
            chunk = ngcft_next_chunk(t);
        }

        if (chunk == NULL)
        {
            pthread_mutex_unlock(&ft->lock);
            return;
        }

        chunk->must_send = false;
        chunk->sent_time = ngcft_clock_ms();

        NGCFT_Key key = t->key;
        uint64_t position = chunk->position;
        size_t length = NGCFT_CHUNK_SIZE;

        if (t->file_size - position < NGCFT_CHUNK_SIZE)
        {
            length = (size_t)(t->file_size - position);
        }

        uint8_t packet[NGCFT_DATA_HEADER_SIZE + NGCFT_CHUNK_SIZE] = { 0 };
        packet[0] = NGCFT_PACKET_DATA;
        memcpy(packet + 1, t->fingerprint, NGCFT_FINGERPRINT_SIZE);
        ngcft_put_number(packet + 17, position, 8);
        ngcft_on_read_cb *callback = ft->on_read;
        void *user_data = ft->on_read_data;
        pthread_mutex_unlock(&ft->lock);

        bool is_read = false;

        if (callback != NULL)
        {
            is_read = callback(tox, key.group_id, key.sender_key, key.receiver_key, key.file_id,
                               position, packet + NGCFT_DATA_HEADER_SIZE, length, user_data);
        }

        t = ngcft_lock_transfer(ft, number);

        if (t == NULL)
        {
            return;
        }

        /* Was it stopped while the callback was running? */
        bool is_sending = t->state == NGCFT_STATE_SENDING;

        if (is_sending && !is_read)
        {
            ngcft_end_transfer(t, NGCFT_END_REASON_NO_FILE, ngcft_clock_ms());
            is_sending = false;
        }

        pthread_mutex_unlock(&ft->lock);

        if (!is_sending)
        {
            return;
        }

        /* If Tox can not send it, it counts as lost and is sent again later. */
        ngcft_send(tox, &key, true, false, packet, NGCFT_DATA_HEADER_SIZE + length);
    }
}

/* Do everything for one transfer. */
static void ngcft_iterate_transfer(NGCFT *ft, Tox *tox, uint64_t number, const NGCFT_Key *key,
                                   bool i_am_sender, bool we_slept)
{
    uint32_t group_number;
    uint32_t peer_id;
    NGCFT_Presence presence =
        ngcft_find_peer(tox, key, i_am_sender, &group_number, &peer_id);
    bool can_send = ngcft_check_transfer(ft, number, presence, we_slept, ngcft_clock_ms());

    ngcft_write_chunks(ft, tox, number);
    ngcft_tell_offer(ft, tox, number);
    ngcft_tell_request(ft, tox, number);

    if (can_send)
    {
        ngcft_send_chunks(ft, tox, number);
        ngcft_send_state(ft, tox, number, ngcft_clock_ms());
    }

    ngcft_tell_ended(ft, tox, number);
}

/* ================================================================== */
/* 8. The public functions                                              */
/* ================================================================== */

NGCFT *ngcft_new(void)
{
    NGCFT *ft = (NGCFT *)calloc(1, sizeof(NGCFT));

    if (ft == NULL)
    {
        return NULL;
    }

    if (pthread_mutex_init(&ft->lock, NULL) != 0)
    {
        free(ft);
        return NULL;
    }

    ft->last_iterate_time = ngcft_clock_ms();

    pthread_mutex_lock(&ngcft_all_lock);
    ft->next = ngcft_all;
    ngcft_all = ft;
    pthread_mutex_unlock(&ngcft_all_lock);
    return ft;
}

void ngcft_kill(NGCFT *ft)
{
    pthread_mutex_lock(&ngcft_all_lock);
    NGCFT **place = ngcft_find_context(ft);

    if (place == NULL)
    {
        pthread_mutex_unlock(&ngcft_all_lock);
        return;   /* NULL, or killed before */
    }

    pthread_mutex_lock(&ft->lock);
    bool in_callback = ngcft_is_in_callback(ft);
    pthread_mutex_unlock(&ft->lock);

    if (in_callback)
    {
        pthread_mutex_unlock(&ngcft_all_lock);
        return;   /* we would wait for ourselves */
    }

    *place = ft->next;   /* from now on ngcft_enter() lets nobody in */

    while (ft->users > 0)
    {
        pthread_cond_wait(&ngcft_user_has_left, &ngcft_all_lock);
    }

    pthread_mutex_unlock(&ngcft_all_lock);

    /* Nobody else is here any more. */
    while (ft->transfers != NULL)
    {
        ngcft_remove_transfer(ft, ft->transfers);
    }

    while (ft->inbox_first != NULL)
    {
        NGCFT_Packet *next = ft->inbox_first->next;
        free(ft->inbox_first);
        ft->inbox_first = next;
    }

    pthread_mutex_destroy(&ft->lock);
    free(ft);
}

void ngcft_set_on_offer_cb(NGCFT *ft, ngcft_on_offer_cb *callback, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    ft->on_offer = callback;
    ft->on_offer_data = user_data;
    ngcft_leave(ft);
}

void ngcft_set_on_request_cb(NGCFT *ft, ngcft_on_request_cb *callback, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    ft->on_request = callback;
    ft->on_request_data = user_data;
    ngcft_leave(ft);
}

void ngcft_set_on_read_cb(NGCFT *ft, ngcft_on_read_cb *callback, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    ft->on_read = callback;
    ft->on_read_data = user_data;
    ngcft_leave(ft);
}

void ngcft_set_on_write_cb(NGCFT *ft, ngcft_on_write_cb *callback, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    ft->on_write = callback;
    ft->on_write_data = user_data;
    ngcft_leave(ft);
}

void ngcft_set_on_ended_cb(NGCFT *ft, ngcft_on_ended_cb *callback, void *user_data)
{
    if (!ngcft_enter(ft))
    {
        return;
    }

    ft->on_ended = callback;
    ft->on_ended_data = user_data;
    ngcft_leave(ft);
}

/* Are the parameters of a new transfer possible? */
static bool ngcft_ids_are_ok(const uint8_t *group_id, const uint8_t *sender_key,
                             const uint8_t *receiver_key, const uint8_t *file_id)
{
    if (group_id == NULL || sender_key == NULL || receiver_key == NULL || file_id == NULL)
    {
        return false;
    }

    return !ngcft_same_id(sender_key, receiver_key);
}

/* Start a new transfer for the app. Returns NULL if it is not possible now.
 * Call with the lock. */
static NGCFT_Transfer *ngcft_start_transfer(NGCFT *ft, const NGCFT_Key *key, bool i_am_sender,
                                            NGCFT_State state)
{
    uint64_t now = ngcft_clock_ms();

    /* The app must get on_ended for the old transfer first. Inside of on_ended,
     * it can start it again. But other threads have to wait until it returns. */
    for (const NGCFT_Transfer *t = ft->transfers; t != NULL; t = t->next)
    {
        bool must_wait = t->tell_ended || (t->is_telling_ended && !ngcft_is_in_callback(ft));

        if (must_wait && ngcft_same_key(&t->key, key))
        {
            return NULL;
        }
    }

    NGCFT_Transfer *old = ngcft_find_key(ft, key);

    if (old != NULL && old->state == NGCFT_STATE_ASKED)
    {
        /* The peer has asked for this file. Use this transfer. */
        old->state = state;
        old->app_knows = true;
        old->last_progress = now;
        ngcft_start_repeat(old, now);
        return old;
    }

    if (old != NULL && old->state != NGCFT_STATE_ENDED)
    {
        return NULL;
    }

    if (old != NULL)
    {
        /* The app wants it again, so the peer does not need our END any more. */
        ngcft_remove_transfer(ft, old);
    }

    if (ngcft_count_transfers(ft, key, i_am_sender) >= NGCFT_MAX_TRANSFERS)
    {
        return NULL;
    }

    NGCFT_Transfer *t = ngcft_add_transfer(ft, key, i_am_sender, state, now);

    if (t != NULL)
    {
        t->app_knows = true;
    }

    return t;
}

bool ngcft_offer(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                 const uint8_t *receiver_key, const uint8_t *file_id,
                 uint32_t kind, uint64_t file_size, const uint8_t *filename,
                 size_t filename_length)
{
    if (!ngcft_ids_are_ok(group_id, sender_key, receiver_key, file_id))
    {
        return false;
    }

    if (filename_length > NGCFT_FILENAME_SIZE || (filename == NULL && filename_length > 0))
    {
        return false;
    }

    if (!ngcft_enter(ft))
    {
        return false;
    }

    NGCFT_Key key = ngcft_make_key(group_id, sender_key, receiver_key, file_id);
    NGCFT_Transfer *t = ngcft_start_transfer(ft, &key, true, NGCFT_STATE_OFFERED);

    if (t != NULL)
    {
        t->kind = kind;
        t->file_size = file_size;
        t->filename_length = ngcft_copy_filename(t->filename, filename, filename_length);
    }

    ngcft_leave(ft);
    return t != NULL;
}

bool ngcft_request(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                   const uint8_t *receiver_key, const uint8_t *file_id)
{
    if (!ngcft_ids_are_ok(group_id, sender_key, receiver_key, file_id))
    {
        return false;
    }

    if (!ngcft_enter(ft))
    {
        return false;
    }

    NGCFT_Key key = ngcft_make_key(group_id, sender_key, receiver_key, file_id);
    NGCFT_Transfer *t = ngcft_start_transfer(ft, &key, false, NGCFT_STATE_REQUESTED);
    ngcft_leave(ft);
    return t != NULL;
}

bool ngcft_answer(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                  const uint8_t *receiver_key, const uint8_t *file_id, bool accept)
{
    if (!ngcft_ids_are_ok(group_id, sender_key, receiver_key, file_id))
    {
        return false;
    }

    if (!ngcft_enter(ft))
    {
        return false;
    }

    NGCFT_Key key = ngcft_make_key(group_id, sender_key, receiver_key, file_id);
    NGCFT_Transfer *t = ngcft_find_key(ft, &key);
    uint64_t now = ngcft_clock_ms();

    /* tell_offer: the app does not know this offer yet, so it can not answer it. */
    if (t == NULL || t->state != NGCFT_STATE_DECIDING || t->tell_offer)
    {
        ngcft_leave(ft);
        return false;
    }

    if (!accept)
    {
        ngcft_end_transfer(t, NGCFT_END_REASON_NOT_WANTED, now);
    }
    else if (t->file_size == 0)
    {
        ngcft_end_transfer(t, NGCFT_END_REASON_COMPLETE, now);   /* an empty file */
    }
    else
    {
        t->state = NGCFT_STATE_RECEIVING;
        t->position = 0;
        t->send_init_ack = true;
        t->last_move = now;
        ngcft_start_repeat(t, now);
    }

    ngcft_leave(ft);
    return true;
}

bool ngcft_stop(NGCFT *ft, const uint8_t *group_id, const uint8_t *sender_key,
                const uint8_t *receiver_key, const uint8_t *file_id)
{
    if (!ngcft_ids_are_ok(group_id, sender_key, receiver_key, file_id))
    {
        return false;
    }

    if (!ngcft_enter(ft))
    {
        return false;
    }

    NGCFT_Key key = ngcft_make_key(group_id, sender_key, receiver_key, file_id);
    NGCFT_Transfer *t = ngcft_find_key(ft, &key);
    bool can_stop = t != NULL && t->state != NGCFT_STATE_ENDED && t->app_knows;

    if (can_stop)
    {
        ngcft_end_transfer(t, NGCFT_END_REASON_STOPPED, ngcft_clock_ms());
    }

    ngcft_leave(ft);
    return can_stop;
}

void ngcft_iterate(NGCFT *ft, Tox *tox)
{
    if (tox == NULL || !ngcft_enter(ft))
    {
        return;
    }

    if (ft->is_iterating)
    {
        ngcft_leave(ft);   /* another thread does it already, or we are in a callback */
        return;
    }

    ft->is_iterating = true;
    ft->iterate_thread = pthread_self();

    uint64_t now = ngcft_clock_ms();
    bool we_slept = now - ft->last_iterate_time > NGCFT_SLEEP_TIME;
    ft->last_iterate_time = now;
    pthread_mutex_unlock(&ft->lock);   /* but we stay in ft->users */

    ngcft_read_inbox(ft, tox);

    /* Walk through the list by number. It can change while we are here. */
    uint64_t number = 0;

    while (true)
    {
        pthread_mutex_lock(&ft->lock);
        const NGCFT_Transfer *t = ft->transfers;

        while (t != NULL && t->number <= number)
        {
            t = t->next;
        }

        if (t == NULL)
        {
            break;   /* we still have the lock */
        }

        number = t->number;
        NGCFT_Key key = t->key;
        bool i_am_sender = t->i_am_sender;
        pthread_mutex_unlock(&ft->lock);

        ngcft_iterate_transfer(ft, tox, number, &key, i_am_sender, we_slept);
    }

    ft->is_iterating = false;
    ngcft_leave(ft);
}

void ngcft_feed(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
                size_t length, void *user_data)
{
    NGCFT *ft = (NGCFT *)user_data;

    if (tox == NULL || data == NULL || length == 0)
    {
        return;
    }

    if (!ngcft_length_is_ok(data[0], length))
    {
        return;   /* not a packet of ngcft, or a broken one */
    }

    NGCFT_Packet *packet = (NGCFT_Packet *)calloc(1, sizeof(NGCFT_Packet));

    if (packet == NULL)
    {
        return;   /* no memory. All packets are repeated by the peer. */
    }

    packet->length = length;
    memcpy(packet->data, data, length);

    if (!ngcft_enter(ft))
    {
        free(packet);
        return;
    }

    pthread_mutex_unlock(&ft->lock);   /* but we stay in ft->users */

    /* Ask now who sent this packet. Later the numbers can belong to others. */
    Tox_Err_Group_State_Queries group_error;
    Tox_Err_Group_Peer_Query peer_error;
    Tox_Err_Group_Self_Query self_error;
    bool is_known =
        tox_group_get_chat_id(tox, group_number, packet->group_id, &group_error)
        && tox_group_peer_get_public_key(tox, group_number, peer_id, packet->peer_key, &peer_error)
        && tox_group_self_get_public_key(tox, group_number, packet->own_key, &self_error);

    pthread_mutex_lock(&ft->lock);

    if (!is_known || ft->inbox_count >= NGCFT_MAX_INBOX)
    {
        ngcft_leave(ft);
        free(packet);
        return;
    }

    if (ft->inbox_last != NULL)
    {
        ft->inbox_last->next = packet;
    }
    else
    {
        ft->inbox_first = packet;
    }

    ft->inbox_last = packet;
    ft->inbox_count++;
    ngcft_leave(ft);
}
