/* 4050_ngcft_group_number_reuse.c
 *
 * ngcft custom test, user scenario: a group is deleted DURING a file
 * transfer, then a DIFFERENT group is created which reuses the same
 * group number. A new transfer runs in the new group while the old
 * transfer state (keyed by group number + peer id + transfer id) is
 * still alive inside ngcft.
 * - the new transfer must complete and verify byte-exact
 * - the old transfer must end with PEER_LOST on BOTH sides: it must
 *   NEVER resume in, receive from, or send to the new group, even
 *   though the group number (and peer ids) are identical
 * - no byte of the old file may arrive after the group was deleted
 * - old and new transfer ids must not collide
 *
 * Exit code 0 = pass, non-zero = fail. Extensive logging on stdout.
 */

#define _GNU_SOURCE

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>

#include <tox/tox.h>
#include <tox/ngcft.h>

#define CURRENT_LOG_LEVEL 9 /* 0 -> error, 1 -> warn, 2 -> info, 9 -> debug */
const char *log_filename = "output.log";
const char *savedata_filename1 = "savedata1.tox";
const char *savedata_filename2 = "savedata2.tox";
FILE *logfile = NULL;

static uint64_t g_start_ms = 0;
static uint64_t g_deadline_ms = 0;

/* ---------------- logging ---------------- */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return 1000ULL * (uint64_t)ts.tv_sec + (uint64_t)(ts.tv_nsec / 1000000L);
}

void dbg(int level, const char *fmt, ...)
{
    if (fmt == NULL)
    {
        return;
    }

    if (logfile == NULL)
    {
        return;
    }

    if (level > CURRENT_LOG_LEVEL)
    {
        return;
    }

    fprintf(logfile, "[+%06llums][%d] ",
            (unsigned long long)(now_ms() - g_start_ms), level);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(logfile, fmt, ap);
    va_end(ap);
    fflush(logfile);
}

static const char *reason_str(NGCFT_End_Reason r)
{
    switch (r)
    {
        case NGCFT_END_COMPLETED:
        {
            return "COMPLETED";
        }

        case NGCFT_END_STOPPED_LOCAL:
        {
            return "STOPPED_LOCAL";
        }

        case NGCFT_END_STOPPED_REMOTE:
        {
            return "STOPPED_REMOTE";
        }

        case NGCFT_END_TIMEOUT:
        {
            return "TIMEOUT";
        }

        case NGCFT_END_DENIED:
        {
            return "DENIED";
        }

        case NGCFT_END_PEER_LOST:
        {
            return "PEER_LOST";
        }

        default:
        {
            return "?";
        }
    }
}

/* ---------------- local test network ---------------- */

struct Node1
{
    char *ip;
    char *key;
    uint16_t udp_port;
    uint16_t tcp_port;
} nodes1[] =
{
    { "127.0.2.2", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABBBBBBBBBBBBBBBBBBBBBBBBBB", 33445, 3389 },
    { NULL, NULL, 0, 0 }
};

static void hex_string_to_bin2(const char *hex_string, uint8_t *ret)
{
    size_t len = strlen(hex_string) / 2;

    for (size_t i = 0; i < len; i++)
    {
        char buf[3];
        buf[0] = hex_string[i * 2];
        buf[1] = hex_string[i * 2 + 1];
        buf[2] = 0;
        ret[i] = (uint8_t)strtol(buf, NULL, 16);
    }
}

static void to_hex(char *out, const uint8_t *in, int size)
{
    for (int i = 0; i < size; i++)
    {
        sprintf(out + i * 2, "%02X", in[i]);
    }
}

static void del_savefile(int num)
{
    if (num == 1)
    {
        remove(savedata_filename1);
    }
    else
    {
        remove(savedata_filename2);
    }
}

/* ---------------- per-peer application state ---------------- */

#define MAX_SLOTS 4

typedef struct Slot
{
    bool used;
    bool is_sender;
    uint8_t tf;
    uint32_t peer_id;
    uint64_t size;
    uint8_t *buf;          /* sender: source pattern, receiver: reassembly */
    uint64_t recv_bytes;   /* receiver: bytes taken from recv_data_cb */
    uint64_t pulled;       /* sender: bytes pulled via send_data_cb */
    bool ended;
    NGCFT_End_Reason reason;
    uint32_t seed;         /* pattern seed */
} Slot;

typedef struct App
{
    int num;
    Tox *tox;
    NGCFT *ft;
    uint32_t group;
    uint32_t self_peer_id;
    uint32_t other_peer_id;
    bool self_online;
    bool friend_online;
    bool self_joined;
    bool other_joined;
    bool other_exited;
    bool auto_accept;
    bool deny_next;
    bool answer_requests;
    uint64_t answer_size;
    int ended_count;
    int requests_received;
    Slot slots[MAX_SLOTS];
} App;

static uint8_t pattern_byte(uint64_t offset, uint32_t seed)
{
    return (uint8_t)((offset * 7ULL + (uint64_t)seed * 13ULL + 11ULL) & 0xffULL);
}

static Slot *slot_by_tf(App *app, uint8_t tf)
{
    for (int i = 0; i < MAX_SLOTS; i++)
    {
        if (app->slots[i].used && app->slots[i].tf == tf)
        {
            return &app->slots[i];
        }
    }

    return NULL;
}

static Slot *slot_free(App *app)
{
    for (int i = 0; i < MAX_SLOTS; i++)
    {
        if (!app->slots[i].used)
        {
            return &app->slots[i];
        }
    }

    return NULL;
}

/* ---------------- ngcft callbacks (fire WITHOUT the ngcft lock) ---------------- */

static void on_recv_request(Tox *tox, uint32_t group_number, uint32_t peer_id,
                            uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
                            void *user_data)
{
    App *app = (App *)user_data;
    app->requests_received++;
    dbg(2, "[%d] recv_request: g=%u peer=%u kind=%u id_size=%zu\n",
        app->num, group_number, peer_id, file_kind, file_id_size);

    if (app->answer_requests)
    {
        Slot *s = slot_free(app);

        if (s == NULL)
        {
            dbg(0, "[%d] recv_request: no free slot!\n", app->num);
            return;
        }

        memset(s, 0, sizeof(*s));
        s->used = true;
        s->is_sender = true;
        s->peer_id = peer_id;
        s->size = app->answer_size;
        s->seed = (file_id_size > 0 && file_id != NULL) ? file_id[0] : 4242u;
        s->buf = (uint8_t *)calloc(1, (size_t)s->size);

        if (s->buf == NULL)
        {
            dbg(0, "[%d] recv_request: OOM\n", app->num);
            exit(1);
        }

        for (uint64_t o = 0; o < s->size; o++)
        {
            s->buf[o] = pattern_byte(o, s->seed);
        }

        uint8_t tf = 0;
        bool ok = ngcft_start(app->ft, tox, group_number, peer_id,
                              file_kind, file_id, file_id_size, s->size, NULL, 0, &tf);
        s->tf = tf;
        dbg(2, "[%d] recv_request: answered with ngcft_start ok=%d tf=%u size=%llu\n",
            app->num, (int)ok, tf, (unsigned long long)s->size);
    }
}

static bool on_recv_init(Tox *tox, uint32_t group_number, uint32_t peer_id,
                         uint32_t file_kind, const uint8_t *file_id, size_t file_id_size,
                         uint8_t transfer_id, uint64_t file_size,
                         const uint8_t *filename, size_t filename_size, void *user_data)
{
    App *app = (App *)user_data;
    dbg(2, "[%d] recv_init: g=%u peer=%u kind=%u id_size=%zu tf=%u size=%llu\n",
        app->num, group_number, peer_id, file_kind, file_id_size,
        transfer_id, (unsigned long long)file_size);

    if (app->deny_next)
    {
        app->deny_next = false;
        dbg(2, "[%d] recv_init: DENYING (test flag)\n", app->num);
        return false;
    }

    if (!app->auto_accept)
    {
        dbg(2, "[%d] recv_init: auto_accept off, denying\n", app->num);
        return false;
    }

    /* defensive: never allocate absurd buffers from a hostile INIT */
    if (file_size > 64ULL * 1024ULL * 1024ULL)
    {
        dbg(0, "[%d] recv_init: absurd size %llu, denying\n",
            app->num, (unsigned long long)file_size);
        return false;
    }

    Slot *s = slot_free(app);

    if (s == NULL)
    {
        dbg(0, "[%d] recv_init: no free slot, denying\n", app->num);
        return false;
    }

    memset(s, 0, sizeof(*s));
    s->used = true;
    s->is_sender = false;
    s->tf = transfer_id;
    s->peer_id = peer_id;
    s->size = file_size;
    s->seed = (file_id_size > 0 && file_id != NULL) ? file_id[0] : 4242u;
    s->buf = (uint8_t *)calloc(1, (size_t)file_size + 1);

    if (s->buf == NULL)
    {
        dbg(0, "[%d] recv_init: OOM\n", app->num);
        exit(1);
    }

    dbg(9, "[%d] recv_init: ACCEPTED tf=%u, buffer ready\n", app->num, transfer_id);
    return true;
}

static void on_send_data(Tox *tox, uint32_t group_number, uint32_t peer_id,
                         uint8_t transfer_id, uint64_t offset, uint8_t *out_data,
                         size_t data_size, void *user_data)
{
    App *app = (App *)user_data;
    Slot *s = slot_by_tf(app, transfer_id);
    dbg(9, "[%d] send_data: g=%u peer=%u tf=%u offset=%llu n=%zu\n",
        app->num, group_number, peer_id, transfer_id,
        (unsigned long long)offset, data_size);

    if (s == NULL || !s->is_sender || s->buf == NULL)
    {
        dbg(0, "[%d] send_data: no sender slot for tf=%u!\n", app->num, transfer_id);
        return;
    }

    if (offset + data_size > s->size)
    {
        dbg(0, "[%d] send_data: offset out of range!\n", app->num);
        return;
    }

    memcpy(out_data, s->buf + offset, data_size);
    s->pulled += data_size;
}

static void on_recv_data(Tox *tox, uint32_t group_number, uint32_t peer_id,
                         uint8_t transfer_id, uint64_t offset, const uint8_t *data,
                         size_t data_size, void *user_data)
{
    App *app = (App *)user_data;
    Slot *s = slot_by_tf(app, transfer_id);
    dbg(9, "[%d] recv_data: g=%u peer=%u tf=%u offset=%llu n=%zu\n",
        app->num, group_number, peer_id, transfer_id,
        (unsigned long long)offset, data_size);

    if (s == NULL || s->is_sender || s->buf == NULL)
    {
        dbg(0, "[%d] recv_data: no receiver slot for tf=%u!\n", app->num, transfer_id);
        return;
    }

    if (offset + data_size > s->size)
    {
        dbg(0, "[%d] recv_data: offset out of range!\n", app->num);
        exit(1);
    }

    memcpy(s->buf + offset, data, data_size);
    s->recv_bytes += data_size;
}

static void on_ended(Tox *tox, uint32_t group_number, uint32_t peer_id,
                     uint8_t transfer_id, NGCFT_End_Reason reason, void *user_data)
{
    App *app = (App *)user_data;
    Slot *s = slot_by_tf(app, transfer_id);
    app->ended_count++;
    dbg(2, "[%d] ENDED: g=%u peer=%u tf=%u reason=%s(%d)\n",
        app->num, group_number, peer_id, transfer_id,
        reason_str(reason), (int)reason);

    if (s != NULL)
    {
        s->ended = true;
        s->reason = reason;
        dbg(2, "[%d] ENDED: tf=%u was %s, size=%llu recv=%llu pulled=%llu\n",
            app->num, transfer_id, s->is_sender ? "SEND" : "RECV",
            (unsigned long long)s->size,
            (unsigned long long)s->recv_bytes,
            (unsigned long long)s->pulled);
    }
}

/* ---------------- tox callbacks ---------------- */

static void self_connection_change_cb(Tox *tox, TOX_CONNECTION status, void *user_data)
{
    App *app = (App *)user_data;
    dbg(2, "[%d] self connection status: %d\n", app->num, (int)status);
    app->self_online = (status != TOX_CONNECTION_NONE);
}

static void friend_connection_change_cb(Tox *tox, uint32_t friend_number,
                                        TOX_CONNECTION status, void *user_data)
{
    App *app = (App *)user_data;
    dbg(2, "[%d] friend %u connection status: %d\n", app->num, friend_number, (int)status);
    app->friend_online = (status != TOX_CONNECTION_NONE);
}

static void group_invite_cb(Tox *tox, uint32_t friend_number, const uint8_t *invite_data,
                            size_t length, const uint8_t *group_name, size_t group_name_length,
                            void *user_data)
{
    App *app = (App *)user_data;
    dbg(2, "[%d] group invite from friend %u, name='%.*s', accepting\n",
        app->num, friend_number, (int)group_name_length, (const char *)group_name);
    Tox_Err_Group_Invite_Accept err;
    uint32_t g = tox_group_invite_accept(tox, friend_number, invite_data, length,
                                         (const uint8_t *)"ngcft_peer", 10,
                                         NULL, 0, &err);
    dbg(2, "[%d] tox_group_invite_accept: group=%u err=%d\n", app->num, g, (int)err);
}

static void group_self_join_cb(Tox *tox, uint32_t group_number, void *user_data)
{
    App *app = (App *)user_data;
    Tox_Err_Group_Self_Query err;
    uint32_t pid = tox_group_self_get_peer_id(tox, group_number, &err);
    dbg(2, "[%d] SELF JOIN group=%u self_peer_id=%u err=%d\n",
        app->num, group_number, pid, (int)err);
    app->group = group_number;
    app->self_peer_id = pid;
    app->self_joined = true;
}

static void group_peer_join_cb(Tox *tox, uint32_t group_number, uint32_t peer_id,
                               void *user_data)
{
    App *app = (App *)user_data;
    Tox_Err_Group_Self_Query err;
    uint32_t self_id = tox_group_self_get_peer_id(tox, group_number, &err);
    dbg(2, "[%d] PEER JOIN group=%u peer_id=%u (self=%u)\n",
        app->num, group_number, peer_id, self_id);

    if (peer_id == self_id)
    {
        dbg(9, "[%d] PEER JOIN is our own id (peer list sync echo), ignoring\n",
            app->num);
        return;
    }

    app->other_peer_id = peer_id;
    app->other_joined = true;
}

static void group_peer_exit_cb(Tox *tox, uint32_t group_number, uint32_t peer_id,
                               Tox_Group_Exit_Type exit_type, const uint8_t *name,
                               size_t name_length, const uint8_t *part_message,
                               size_t part_message_length, void *user_data)
{
    App *app = (App *)user_data;
    dbg(2, "[%d] PEER EXIT group=%u peer_id=%u type=%d msg='%.*s'\n",
        app->num, group_number, peer_id, (int)exit_type,
        (int)part_message_length, (const char *)part_message);
    app->other_exited = true;
}

/* wiring B: trampoline forwards to ngcft_feed with our own context */
static void custom_private_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id,
                                     const uint8_t *data, size_t length, void *user_data)
{
    App *app = (App *)user_data;
    dbg(9, "[%d] custom pkt: g=%u peer=%u len=%zu id=0x%02X\n",
        app->num, group_number, peer_id, length,
        (length > 0 && data != NULL) ? data[0] : 0);

    if (app->ft == NULL)
    {
        dbg(2, "[%d] custom pkt: ft already killed, dropping\n", app->num);
        return;
    }

    ngcft_feed(tox, group_number, peer_id, data, length, app->ft);
}

/* ---------------- init / pump / wait helpers ---------------- */

static Tox *tox_init(int num)
{
    struct Tox_Options options;
    tox_options_default(&options);
    options.ipv6_enabled = false;
    options.local_discovery_enabled = true;
    options.hole_punching_enabled = true;
    options.udp_enabled = true;
    options.tcp_port = 0; /* disable tcp relay function! */

    const char *fname = (num == 1) ? savedata_filename1 : savedata_filename2;
    FILE *f = fopen(fname, "rb");

    if (f != NULL)
    {
        fseek(f, 0, SEEK_END);
        long fsize = ftell(f);
        fseek(f, 0, SEEK_SET);
        uint8_t *savedata = (uint8_t *)calloc(1, (size_t)fsize);
        size_t dummy = fread(savedata, (size_t)fsize, 1, f);
        (void)dummy;
        fclose(f);
        options.savedata_type = TOX_SAVEDATA_TYPE_TOX_SAVE;
        options.savedata_data = savedata;
        options.savedata_length = (size_t)fsize;
        Tox *tox = tox_new(&options, NULL);
        free(savedata);
        return tox;
    }

    return tox_new(&options, NULL);
}

static void app_init(App *app, int num, const NGCFT_Options *opts)
{
    memset(app, 0, sizeof(*app));
    app->num = num;
    app->auto_accept = true;
    app->tox = tox_init(num);

    if (app->tox == NULL)
    {
        dbg(0, "[%d] tox_new FAILED\n", num);
        exit(1);
    }

    app->ft = ngcft_new(opts);

    if (app->ft == NULL)
    {
        dbg(0, "[%d] ngcft_new FAILED\n", num);
        exit(1);
    }

    ngcft_set_recv_request_cb(app->ft, on_recv_request, app);
    ngcft_set_recv_init_cb(app->ft, on_recv_init, app);
    ngcft_set_send_data_cb(app->ft, on_send_data, app);
    ngcft_set_recv_data_cb(app->ft, on_recv_data, app);
    ngcft_set_ended_cb(app->ft, on_ended, app);

    tox_callback_self_connection_status(app->tox, self_connection_change_cb);
    tox_callback_friend_connection_status(app->tox, friend_connection_change_cb);
    tox_callback_group_invite(app->tox, group_invite_cb);
    tox_callback_group_self_join(app->tox, group_self_join_cb);
    tox_callback_group_peer_join(app->tox, group_peer_join_cb);
    tox_callback_group_peer_exit(app->tox, group_peer_exit_cb);
    tox_callback_group_custom_private_packet(app->tox, custom_private_packet_cb);

    for (int i = 0; nodes1[i].ip != NULL; i++)
    {
        uint8_t key[32];
        hex_string_to_bin2(nodes1[i].key, key);
        tox_bootstrap(app->tox, nodes1[i].ip, nodes1[i].udp_port, key, NULL);
    }

    dbg(2, "[%d] init done (LAN discovery, UDP only)\n", num);
}

static void pump_once(App *a, App *b)
{
    if (now_ms() > g_deadline_ms)
    {
        dbg(0, "TEST DEADLINE EXCEEDED in pump_once\n");
        exit(1);
    }

    tox_iterate(a->tox, a);
    ngcft_iterate(a->ft, a->tox);
    tox_iterate(b->tox, b);
    ngcft_iterate(b->ft, b->tox);
    uint32_t iv = tox_iteration_interval(a->tox);
    usleep(iv * 1000);
}

typedef bool (*Pred)(App *, App *);

static bool wait_for(App *a, App *b, Pred pred, int max_seconds, const char *what)
{
    dbg(2, "waiting for: %s (max %ds)\n", what, max_seconds);
    uint64_t end = now_ms() + (uint64_t)max_seconds * 1000ULL;
    uint64_t next_log = now_ms() + 2000ULL;
    int turns = 0;

    while (now_ms() < end)
    {
        pump_once(a, b);
        turns++;

        if (pred(a, b))
        {
            dbg(2, "wait_for '%s': satisfied after %d turns\n", what, turns);
            return true;
        }

        if (now_ms() >= next_log)
        {
            dbg(9, "wait_for '%s': still waiting (turn %d)\n", what, turns);
            next_log = now_ms() + 2000ULL;
        }
    }

    dbg(0, "wait_for '%s': TIMED OUT after %d turns\n", what, turns);
    return false;
}

static bool start_send(App *app, uint32_t peer_id, uint32_t kind,
                       const uint8_t *id, size_t id_size, uint64_t size,
                       uint32_t seed, uint8_t *out_tf)
{
    Slot *s = slot_free(app);

    if (s == NULL)
    {
        dbg(0, "[%d] start_send: no free slot\n", app->num);
        return false;
    }

    memset(s, 0, sizeof(*s));
    s->used = true;
    s->is_sender = true;
    s->peer_id = peer_id;
    s->size = size;
    s->seed = (id_size > 0 && id != NULL) ? id[0] : seed;
    s->buf = (uint8_t *)calloc(1, (size_t)size + 1);

    if (s->buf == NULL)
    {
        dbg(0, "[%d] start_send: OOM\n", app->num);
        exit(1);
    }

    for (uint64_t o = 0; o < size; o++)
    {
        s->buf[o] = pattern_byte(o, s->seed);
    }

    uint8_t tf = 0;
    bool ok = ngcft_start(app->ft, app->tox, app->group, peer_id,
                          kind, id, id_size, size, NULL, 0, &tf);
    s->tf = tf;
    *out_tf = tf;
    dbg(2, "[%d] start_send: kind=%u size=%llu seed=%u -> ok=%d tf=%u\n",
        app->num, kind, (unsigned long long)size, seed, (int)ok, tf);
    return ok;
}

static bool verify_slot(App *app, Slot *s)
{
    if (s->recv_bytes != s->size)
    {
        dbg(0, "[%d] verify tf=%u: recv_bytes=%llu != size=%llu\n",
            app->num, s->tf, (unsigned long long)s->recv_bytes,
            (unsigned long long)s->size);
        return false;
    }

    for (uint64_t o = 0; o < s->size; o++)
    {
        if (s->buf[o] != pattern_byte(o, s->seed))
        {
            dbg(0, "[%d] verify tf=%u: BYTE MISMATCH at offset %llu\n",
                app->num, s->tf, (unsigned long long)o);
            return false;
        }
    }

    dbg(2, "[%d] verify tf=%u: all %llu bytes correct\n",
        app->num, s->tf, (unsigned long long)s->size);
    return true;
}

static void app_cleanup(App *app)
{
    dbg(2, "[%d] cleanup\n", app->num);

    for (int i = 0; i < MAX_SLOTS; i++)
    {
        if (app->slots[i].buf != NULL)
        {
            free(app->slots[i].buf);
            app->slots[i].buf = NULL;
        }
    }

    if (app->ft != NULL)
    {
        ngcft_kill(app->ft);
        app->ft = NULL;
    }

    if (app->tox != NULL)
    {
        tox_kill(app->tox);
        app->tox = NULL;
    }
}

/* fail helper: log, clean up both peers, exit non-zero */
#define CHECK_OR_FAIL(cond, ...) \
    do \
    { \
        if (!(cond)) \
        { \
            dbg(0, __VA_ARGS__); \
            app_cleanup(&a); \
            app_cleanup(&b); \
            return 1; \
        } \
    } while (0)

static bool both_online(App *a, App *b)
{
    return a->self_online && a->friend_online && b->self_online && b->friend_online;
}

static bool both_joined(App *a, App *b)
{
    return a->self_joined && a->other_joined && b->self_joined && b->other_joined;
}

static uint8_t g_watch_tf = 0;

static bool watch_recv_flowing(App *a, App *b)
{
    Slot *s = slot_by_tf(b, g_watch_tf);
    return s != NULL && s->recv_bytes > 10000ULL;
}

static bool watch_ended_both(App *a, App *b)
{
    Slot *sa = slot_by_tf(a, g_watch_tf);
    Slot *sb = slot_by_tf(b, g_watch_tf);
    return sa != NULL && sb != NULL && sa->ended && sb->ended;
}

int main(void)
{
    logfile = stdout;
    setvbuf(logfile, NULL, _IOLBF, 0);
    g_start_ms = now_ms();
    g_deadline_ms = g_start_ms + 180000ULL; /* whole test deadline */

    dbg(9, "--start-- 4050_ngcft_group_number_reuse\n");

    struct timeval time;
    gettimeofday(&time, NULL);
    srand((unsigned int)((time.tv_sec * 1000) + (time.tv_usec / 1000)));

    del_savefile(1);
    del_savefile(2);

    NGCFT_Options opts;
    memset(&opts, 0, sizeof(opts));
    opts.init_retry_timeout = 1.0f;
    opts.give_up_timeout = 10.0f;
    opts.max_window_chunks = 32;

    App a;
    App b;
    app_init(&a, 1, &opts);
    app_init(&b, 2, &opts);

    /* HINT: force to use only UDP */
    tox_set_force_udp_only_mode(true);

    uint8_t pk1[TOX_ADDRESS_SIZE];
    uint8_t pk2[TOX_ADDRESS_SIZE];
    char hex1[TOX_ADDRESS_SIZE * 2 + 1];
    char hex2[TOX_ADDRESS_SIZE * 2 + 1];
    tox_self_get_address(a.tox, pk1);
    tox_self_get_address(b.tox, pk2);
    to_hex(hex1, pk1, TOX_ADDRESS_SIZE);
    to_hex(hex2, pk2, TOX_ADDRESS_SIZE);
    dbg(9, "[1] ID: %s\n", hex1);
    dbg(9, "[2] ID: %s\n", hex2);

    tox_self_set_name(a.tox, (const uint8_t *)"ngcft_tox1", 10, NULL);
    tox_self_set_name(b.tox, (const uint8_t *)"ngcft_tox2", 10, NULL);

    /* ----------- wait for friends to come online ----------- */
    Tox_Err_Friend_Add errf1;
    Tox_Err_Friend_Add errf2;
    tox_friend_add(a.tox, pk2, (const uint8_t *)"hi", 2, &errf1);
    tox_friend_add(b.tox, pk1, (const uint8_t *)"hi", 2, &errf2);
    dbg(2, "friend_add res: %d / %d\n", (int)errf1, (int)errf2);

    if (!wait_for(&a, &b, both_online, 60, "both toxes + friends online"))
    {
        dbg(0, "FAIL: friends never came online\n");
        app_cleanup(&a);
        app_cleanup(&b);
        return 1;
    }

    dbg(2, "friends online via UDP\n");

    /* ----------- create public NGC group, invite, join ----------- */
    Tox_Err_Group_New errg;
    uint32_t g = tox_group_new(a.tox, TOX_GROUP_PRIVACY_STATE_PUBLIC,
                               (const uint8_t *)"ngcftg", 6,
                               (const uint8_t *)"peer1a", 6, &errg);
    dbg(2, "[1] tox_group_new: group=%u err=%d\n", g, (int)errg);
    a.group = g;

    /* HINT: the group creator does NOT get a self join callback */
    a.self_joined = true;
    Tox_Err_Group_Self_Query errsq;
    a.self_peer_id = tox_group_self_get_peer_id(a.tox, g, &errsq);
    dbg(2, "[1] creator self_peer_id=%u err=%d\n", a.self_peer_id, (int)errsq);

    Tox_Err_Group_Invite_Friend erri;
    tox_group_invite_friend(a.tox, g, 0, &erri);
    dbg(2, "[1] tox_group_invite_friend: err=%d\n", (int)erri);

    if (!wait_for(&a, &b, both_joined, 30, "both peers joined the group"))
    {
        dbg(0, "FAIL: group join never completed\n");
        app_cleanup(&a);
        app_cleanup(&b);
        return 1;
    }

    Tox_Err_Group_Self_Query errsq2;
    b.self_peer_id = tox_group_self_get_peer_id(b.tox, b.group, &errsq2);
    dbg(2, "group ready: [1] g=%u self=%u other=%u | [2] g=%u self=%u other=%u\n",
        a.group, a.self_peer_id, a.other_peer_id,
        b.group, b.self_peer_id, b.other_peer_id);

    /* ----------- old transfer in the first group ----------- */
    uint8_t id_old[32] = { 0x51, 0x01, 0x02, 0x03 };
    uint8_t tf_old = 0;
    CHECK_OR_FAIL(start_send(&a, a.other_peer_id, 1, id_old, sizeof(id_old),
                             5000000ULL, 5555u, &tf_old),
                  "FAIL: ngcft_start (old) returned false");
    g_watch_tf = tf_old;
    uint32_t group_old = a.group;

    CHECK_OR_FAIL(wait_for(&a, &b, watch_recv_flowing, 30, "old transfer flowing"),
                  "FAIL: old transfer never flowed");
    Slot *sa_old = slot_by_tf(&a, tf_old);
    Slot *sb_old = slot_by_tf(&b, tf_old);
    uint64_t recv_before = sb_old->recv_bytes;
    uint64_t pulled_before = sa_old->pulled;
    dbg(2, "old transfer tf=%u in group %u: recv=%llu pulled=%llu, deleting group on BOTH sides\n",
        tf_old, group_old, (unsigned long long)recv_before,
        (unsigned long long)pulled_before);

    Tox_Err_Group_Leave errl1;
    Tox_Err_Group_Leave errl2;
    tox_group_leave(a.tox, a.group, (const uint8_t *)"bye", 3, &errl1);
    tox_group_leave(b.tox, b.group, (const uint8_t *)"bye", 3, &errl2);
    dbg(2, "leave errs: %d / %d\n", (int)errl1, (int)errl2);

    /* ----------- the old transfer must die with PEER_LOST ----------- */
    CHECK_OR_FAIL(wait_for(&a, &b, watch_ended_both, 20, "old transfer PEER_LOST both sides"),
                  "FAIL: old transfer did not end after group delete");
    CHECK_OR_FAIL(sa_old->reason == NGCFT_END_PEER_LOST,
                  "FAIL: old sender reason=%s (expected PEER_LOST)", reason_str(sa_old->reason));
    CHECK_OR_FAIL(sb_old->reason == NGCFT_END_PEER_LOST,
                  "FAIL: old receiver reason=%s (expected PEER_LOST)", reason_str(sb_old->reason));
    CHECK_OR_FAIL(sb_old->recv_bytes == recv_before,
                  "FAIL: old receiver got data AFTER group delete (%llu -> %llu)",
                  (unsigned long long)recv_before, (unsigned long long)sb_old->recv_bytes);
    CHECK_OR_FAIL(sa_old->pulled == pulled_before,
                  "FAIL: old sender pulled data AFTER group delete");
    dbg(2, "old transfer dead on both sides, zero bytes crossed the deletion\n");

    /* Retire the dead slots: tf numbers restart for the new group's
     * peer identity, so callbacks must not find these old slots. */
    sa_old->tf = 0xFE;
    sb_old->tf = 0xFE;

    /* ----------- create a DIFFERENT group (number will be reused) ----------- */
    a.self_joined = false;
    a.other_joined = false;
    b.self_joined = false;
    b.other_joined = false;
    a.other_exited = false;
    b.other_exited = false;

    uint32_t g_new = tox_group_new(a.tox, TOX_GROUP_PRIVACY_STATE_PUBLIC,
                                   (const uint8_t *)"ngcft2", 6,
                                   (const uint8_t *)"peer1b", 6, &errg);
    dbg(2, "[1] NEW group: number=%u err=%d (old was %u)\n",
        g_new, (int)errg, group_old);
    CHECK_OR_FAIL(errg == TOX_ERR_GROUP_NEW_OK, "FAIL: new group err=%d", (int)errg);
    a.group = g_new;
    a.self_joined = true;   /* creator gets no self join callback */
    a.self_peer_id = tox_group_self_get_peer_id(a.tox, g_new, &errsq);

    tox_group_invite_friend(a.tox, g_new, 0, &erri);
    dbg(2, "[1] invite to new group err=%d\n", (int)erri);

    CHECK_OR_FAIL(wait_for(&a, &b, both_joined, 30, "both joined the NEW group"),
                  "FAIL: new group join never completed");
    b.self_peer_id = tox_group_self_get_peer_id(b.tox, b.group, &errsq);
    dbg(2, "new group ready: [1] g=%u self=%u other=%u | [2] g=%u self=%u other=%u\n",
        a.group, a.self_peer_id, a.other_peer_id,
        b.group, b.self_peer_id, b.other_peer_id);

    if (g_new == group_old)
    {
        dbg(2, "GROUP NUMBER REUSED: old=%u new=%u (the dangerous case)\n",
            group_old, g_new);
    }
    else
    {
        dbg(2, "note: group number NOT reused: old=%u new=%u\n", group_old, g_new);
    }

    /* ----------- new transfer: must be clean, old state must not leak ----------- */
    uint8_t id_new[32] = { 0x52, 0x04, 0x05, 0x06 };
    uint8_t tf_new = 0;
    CHECK_OR_FAIL(start_send(&a, a.other_peer_id, 1, id_new, sizeof(id_new),
                             150000ULL, 6666u, &tf_new),
                  "FAIL: ngcft_start (new) returned false");
    dbg(2, "new transfer tf=%u (old tf=%u is dead)\n", tf_new, tf_old);
    g_watch_tf = tf_new;

    CHECK_OR_FAIL(wait_for(&a, &b, watch_ended_both, 40, "new transfer ended"),
                  "FAIL: new transfer did not end");
    Slot *sa_new = slot_by_tf(&a, tf_new);
    Slot *sb_new = slot_by_tf(&b, tf_new);
    CHECK_OR_FAIL(sa_new->reason == NGCFT_END_COMPLETED,
                  "FAIL: new sender reason=%s", reason_str(sa_new->reason));
    CHECK_OR_FAIL(sb_new->reason == NGCFT_END_COMPLETED,
                  "FAIL: new receiver reason=%s", reason_str(sb_new->reason));
    CHECK_OR_FAIL(verify_slot(&b, sb_new), "FAIL: new transfer data mismatch");
    CHECK_OR_FAIL(sb_old->recv_bytes == recv_before,
                  "FAIL: old receiver got data while the NEW group was active");

    dbg(2, "PASS: reused group number never revived the old transfer, new one clean\n");

    app_cleanup(&a);
    app_cleanup(&b);

    dbg(9, "--END-- 4050_ngcft_group_number_reuse OK\n");
    return 0;
}
