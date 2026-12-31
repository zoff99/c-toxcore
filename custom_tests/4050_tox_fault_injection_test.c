/*
 * What happens when there is no memory and when the network calls fail.
 *
 * This test has its own malloc(), calloc() and realloc(). They can be told
 * to fail, but only for callers inside this executable, which is the Tox
 * library when it is linked statically (codec and system libraries always
 * get their memory). It also has its own socket(), bind(), listen(),
 * connect(), accept(), setsockopt(), sendto(), recvfrom(), send() and
 * recv(), which can fail in the same way.
 *
 * Every operation is repeated again and again, and each time one more
 * call works before the first one fails, until the operation gets through
 * without a failure. Then instances talk to each other while calls fail
 * at random. Nothing may crash, and after the failures the instances must
 * still be usable and must go away cleanly.
 *
 * With a shared Tox library no allocation fails and that part only runs
 * through. The test is skipped with the sanitizers and with Fil-C, which
 * have their own malloc().
 */

#define _GNU_SOURCE

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <tox/tox.h>
#include <tox/toxav.h>
#include <tox/toxencryptsave.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define NO_FAULT_INJECTION 1
#endif
#endif

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || defined(__FILC__) || !defined(__GLIBC__)
#define NO_FAULT_INJECTION 1
#endif

/* the network calls are made directly, that needs one system call for each */
#if !defined(SYS_socket) || !defined(SYS_bind) || !defined(SYS_listen) || !defined(SYS_connect) \
    || !defined(SYS_accept) || !defined(SYS_setsockopt) || !defined(SYS_sendto) || !defined(SYS_recvfrom)
#define NO_FAULT_INJECTION 1
#endif

#ifdef NO_FAULT_INJECTION

int main(void)
{
    printf("skipped: no own malloc() and network calls with this compiler or these options\n");
    return 0;
}

#else

static int checks_ok = 0;
static int checks_failed = 0;

#define CHECK(cond) \
    do { \
        if (cond) { \
            ++checks_ok; \
        } else { \
            ++checks_failed; \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

/* ---- malloc that can fail ---- */

extern void *__libc_malloc(size_t size);
extern void *__libc_calloc(size_t count, size_t size);
extern void *__libc_realloc(void *ptr, size_t size);

/* set by the linker: start and end of the code of this executable */
extern char __executable_start;
extern char etext;

typedef enum Fail_Mode {
    FAIL_OFF,
    FAIL_ONE,        /* allocation number `fail_at` fails */
    FAIL_FROM,       /* allocation number `fail_at` and all after it fail */
    FAIL_RANDOM,     /* one of `fail_at` allocations fails */
} Fail_Mode;

static volatile Fail_Mode fail_mode = FAIL_OFF;
static volatile long fail_at = 0;
static volatile long fail_seen = 0;
static volatile long fail_done = 0;
static unsigned int fail_seed = 1;

static bool must_fail(const void *caller)
{
    if (fail_mode == FAIL_OFF) {
        return false;
    }

    if ((const char *)caller < &__executable_start || (const char *)caller >= &etext) {
        return false;
    }

    const long number = __atomic_add_fetch(&fail_seen, 1, __ATOMIC_SEQ_CST);
    bool fail = false;

    switch (fail_mode) {
        case FAIL_ONE:
            fail = number == fail_at;
            break;

        case FAIL_FROM:
            fail = number >= fail_at;
            break;

        case FAIL_RANDOM:
            fail = rand_r(&fail_seed) % fail_at == 0;
            break;

        default:
            break;
    }

    if (fail) {
        __atomic_add_fetch(&fail_done, 1, __ATOMIC_SEQ_CST);
        errno = ENOMEM;
    }

    return fail;
}

void *malloc(size_t size)
{
    return must_fail(__builtin_return_address(0)) ? NULL : __libc_malloc(size);
}

void *calloc(size_t count, size_t size)
{
    return must_fail(__builtin_return_address(0)) ? NULL : __libc_calloc(count, size);
}

void *realloc(void *ptr, size_t size)
{
    /* a realloc to nothing is a free and can not fail */
    return size != 0 && must_fail(__builtin_return_address(0)) ? NULL : __libc_realloc(ptr, size);
}

static void fail_start(Fail_Mode mode, long at)
{
    fail_seen = 0;
    fail_done = 0;
    fail_at = at;
    fail_mode = mode;
}

/* returns how many allocations failed */
static long fail_stop(void)
{
    fail_mode = FAIL_OFF;
    return fail_done;
}

/* ---- network calls that can fail ---- */

typedef enum Net_Call {
    NET_SOCKET,
    NET_BIND,
    NET_LISTEN,
    NET_CONNECT,
    NET_ACCEPT,
    NET_SETSOCKOPT,
    NET_SENDTO,
    NET_RECVFROM,
    NET_SEND,
    NET_RECV,
    NET_CALLS
} Net_Call;

static const char *const net_names[NET_CALLS] = {
    "socket", "bind", "listen", "connect", "accept", "setsockopt", "sendto", "recvfrom", "send", "recv",
};

/* what a failing call says; the next one in the list each time */
static const int net_errors[NET_CALLS][4] = {
    {EMFILE, ENOBUFS, EACCES, EMFILE},
    {EADDRINUSE, EACCES, EADDRNOTAVAIL, EADDRINUSE},
    {EADDRINUSE, EOPNOTSUPP, EADDRINUSE, EOPNOTSUPP},
    {ECONNREFUSED, ENETUNREACH, ETIMEDOUT, EINTR},
    {EMFILE, ECONNABORTED, EINTR, ENOBUFS},
    {ENOPROTOOPT, EINVAL, ENOBUFS, ENOPROTOOPT},
    {ENOBUFS, EPERM, ENETUNREACH, EMSGSIZE},
    {ECONNRESET, EINTR, ECONNREFUSED, ENOMEM},
    {EPIPE, ECONNRESET, ENOBUFS, EINTR},
    {ECONNRESET, EINTR, ETIMEDOUT, ENOMEM},
};

static volatile Fail_Mode net_mode[NET_CALLS];
static volatile long net_at[NET_CALLS];
static volatile long net_seen[NET_CALLS];
static volatile long net_done[NET_CALLS];
static unsigned int net_seed = 1;

static bool net_must_fail(Net_Call call)
{
    if (net_mode[call] == FAIL_OFF) {
        return false;
    }

    const long number = __atomic_add_fetch(&net_seen[call], 1, __ATOMIC_SEQ_CST);
    bool fail = false;

    switch (net_mode[call]) {
        case FAIL_ONE:
            fail = number == net_at[call];
            break;

        case FAIL_FROM:
            fail = number >= net_at[call];
            break;

        case FAIL_RANDOM:
            fail = rand_r(&net_seed) % net_at[call] == 0;
            break;

        default:
            break;
    }

    if (fail) {
        const long done = __atomic_add_fetch(&net_done[call], 1, __ATOMIC_SEQ_CST);
        errno = net_errors[call][done % 4];
    }

    return fail;
}

int socket(int domain, int type, int protocol)
{
    return net_must_fail(NET_SOCKET) ? -1 : (int)syscall(SYS_socket, domain, type, protocol);
}

int bind(int fd, const struct sockaddr *addr, socklen_t length)
{
    return net_must_fail(NET_BIND) ? -1 : (int)syscall(SYS_bind, fd, addr, length);
}

int listen(int fd, int backlog)
{
    return net_must_fail(NET_LISTEN) ? -1 : (int)syscall(SYS_listen, fd, backlog);
}

int connect(int fd, const struct sockaddr *addr, socklen_t length)
{
    return net_must_fail(NET_CONNECT) ? -1 : (int)syscall(SYS_connect, fd, addr, length);
}

int accept(int fd, struct sockaddr *addr, socklen_t *length)
{
    return net_must_fail(NET_ACCEPT) ? -1 : (int)syscall(SYS_accept, fd, addr, length);
}

int setsockopt(int fd, int level, int name, const void *value, socklen_t length)
{
    return net_must_fail(NET_SETSOCKOPT) ? -1 : (int)syscall(SYS_setsockopt, fd, level, name, value, length);
}

ssize_t sendto(int fd, const void *data, size_t length, int flags, const struct sockaddr *addr, socklen_t addr_length)
{
    return net_must_fail(NET_SENDTO) ? -1 : syscall(SYS_sendto, fd, data, length, flags, addr, addr_length);
}

ssize_t recvfrom(int fd, void *data, size_t length, int flags, struct sockaddr *addr, socklen_t *addr_length)
{
    return net_must_fail(NET_RECVFROM) ? -1 : syscall(SYS_recvfrom, fd, data, length, flags, addr, addr_length);
}

ssize_t send(int fd, const void *data, size_t length, int flags)
{
    return net_must_fail(NET_SEND) ? -1 : syscall(SYS_sendto, fd, data, length, flags, NULL, 0);
}

ssize_t recv(int fd, void *data, size_t length, int flags)
{
    return net_must_fail(NET_RECV) ? -1 : syscall(SYS_recvfrom, fd, data, length, flags, NULL, NULL);
}

static void net_start(Net_Call call, Fail_Mode mode, long at)
{
    net_seen[call] = 0;
    net_done[call] = 0;
    net_at[call] = at;
    net_mode[call] = mode;
}

/* returns how many calls failed */
static long net_stop(void)
{
    long failed = 0;

    for (int call = 0; call < NET_CALLS; ++call) {
        net_mode[call] = FAIL_OFF;
        failed += net_done[call];
        net_done[call] = 0;
    }

    return failed;
}

/* ---- helpers ---- */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint16_t next_port = 46000;

static uint8_t savedata[200000];
static size_t savedata_size = 0;

static struct Tox_Options *new_options(bool with_savedata)
{
    struct Tox_Options *options = tox_options_new(NULL);

    if (options == NULL) {
        return NULL;
    }

    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_start_port(options, next_port);
    tox_options_set_end_port(options, next_port + 50);

    if (with_savedata) {
        tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_TOX_SAVE);
        tox_options_set_savedata_data(options, savedata, savedata_size);
    }

    return options;
}

static Tox *new_tox(bool with_savedata)
{
    struct Tox_Options *options = new_options(with_savedata);

    if (options == NULL) {
        return NULL;
    }

    Tox *tox = tox_new(options, NULL);
    tox_options_free(options);
    return tox;
}

static void random_key(uint8_t *key, uint8_t seed)
{
    for (int i = 0; i < TOX_PUBLIC_KEY_SIZE; ++i) {
        key[i] = (uint8_t)(seed * 31 + i * 7 + 1);
    }

    /* the highest bit must not be set in a public key */
    key[TOX_PUBLIC_KEY_SIZE - 1] &= 0x7f;
}

/* an instance with friends, a conference and groups, saved */
static void make_savedata(void)
{
    Tox *tox = new_tox(false);

    if (tox == NULL) {
        printf("FAILED: can not make a tox\n");
        exit(2);
    }

    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    tox_self_set_name(tox, (const uint8_t *)"Out Of Memory", 13, NULL);
    tox_self_set_status_message(tox, (const uint8_t *)"saving", 6, NULL);

    for (uint8_t i = 1; i <= 5; ++i) {
        random_key(key, i);
        CHECK(tox_friend_add_norequest(tox, key, NULL) != UINT32_MAX);
    }

    CHECK(tox_conference_new(tox, NULL) != UINT32_MAX);
    CHECK(tox_group_new(tox, TOX_GROUP_PRIVACY_STATE_PUBLIC, (const uint8_t *)"public group", 12,
                        (const uint8_t *)"me", 2, NULL) != UINT32_MAX);
    const uint32_t group = tox_group_new(tox, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"private group", 13,
                                         (const uint8_t *)"me", 2, NULL);
    CHECK(group != UINT32_MAX);
    tox_group_set_topic(tox, group, (const uint8_t *)"topic", 5, NULL);
    tox_group_founder_set_password(tox, group, (const uint8_t *)"secret", 6, NULL);

    for (int i = 0; i < 20; ++i) {
        tox_iterate(tox, NULL);
        usleep(1000);
    }

    savedata_size = tox_get_savedata_size(tox);
    CHECK(savedata_size > 0 && savedata_size <= sizeof(savedata));
    tox_get_savedata(tox, savedata);
    tox_kill(tox);
}

/* ---- the operations ---- */

static Tox *op_tox;
static ToxAV *op_av;

static void use_and_kill(Tox *tox)
{
    if (tox == NULL) {
        return;
    }

    /* what is there must work, with memory again */
    for (int i = 0; i < 3; ++i) {
        tox_iterate(tox, NULL);
    }

    static uint8_t buffer[sizeof(savedata)];

    if (tox_get_savedata_size(tox) <= sizeof(buffer)) {
        tox_get_savedata(tox, buffer);
    }

    tox_kill(tox);
}

static void op_new(void)
{
    op_tox = new_tox(false);
}

static void op_new_savedata(void)
{
    op_tox = new_tox(true);
}

static void op_new_tcp_server(void)
{
    struct Tox_Options *options = new_options(false);

    if (options != NULL) {
        tox_options_set_tcp_port(options, next_port + 60);
        op_tox = tox_new(options, NULL);
        tox_options_free(options);
    }
}

static void op_new_no_udp_proxy(void)
{
    struct Tox_Options *options = new_options(true);

    if (options != NULL) {
        tox_options_set_udp_enabled(options, false);
        tox_options_set_proxy_type(options, TOX_PROXY_TYPE_SOCKS5);
        tox_options_set_proxy_host(options, "127.0.0.1");
        tox_options_set_proxy_port(options, 9);
        op_tox = tox_new(options, NULL);
        tox_options_free(options);
    }
}

static void op_iterate(void)
{
    for (int i = 0; i < 5; ++i) {
        tox_iterate(op_tox, NULL);
    }
}

static void op_friend_add(void)
{
    uint8_t address[TOX_ADDRESS_SIZE];
    uint8_t key[TOX_PUBLIC_KEY_SIZE];

    /* a valid address: the address of another instance would do, ours with another key does not */
    for (uint8_t i = 50; i < 53; ++i) {
        random_key(key, i);
        tox_friend_add_norequest(op_tox, key, NULL);
    }

    tox_self_get_address(op_tox, address);
    address[0] ^= 1;
    tox_friend_add(op_tox, address, (const uint8_t *)"hello", 5, NULL);
    tox_iterate(op_tox, NULL);
    tox_friend_delete(op_tox, 0, NULL);
}

static void op_bootstrap(void)
{
    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    random_key(key, 77);
    tox_bootstrap(op_tox, "127.0.0.1", 9, key, NULL);
    tox_add_tcp_relay(op_tox, "127.0.0.1", 9, key, NULL);
    tox_iterate(op_tox, NULL);
}

static void op_self_data(void)
{
    static uint8_t long_text[TOX_MAX_STATUS_MESSAGE_LENGTH];
    memset(long_text, 'm', sizeof(long_text));
    tox_self_set_name(op_tox, long_text, TOX_MAX_NAME_LENGTH, NULL);
    tox_self_set_status_message(op_tox, long_text, sizeof(long_text), NULL);
    tox_self_set_nospam(op_tox, 1234);
    static uint32_t list[100];
    tox_self_get_friend_list(op_tox, list);
    tox_iterate(op_tox, NULL);
}

static void op_messages_offline(void)
{
    static uint8_t message[TOX_MAX_MESSAGE_LENGTH];
    memset(message, 'o', sizeof(message));
    tox_friend_send_message(op_tox, 0, TOX_MESSAGE_TYPE_NORMAL, message, sizeof(message), NULL);
    tox_friend_send_lossless_packet(op_tox, 0, (const uint8_t *)"\xaa\x01", 2, NULL);
    tox_file_send(op_tox, 0, TOX_FILE_KIND_DATA, 1000, NULL, (const uint8_t *)"a.bin", 5, NULL);
    tox_self_set_typing(op_tox, 0, true, NULL);
    tox_iterate(op_tox, NULL);
}

static void op_conference(void)
{
    const uint32_t conference = tox_conference_new(op_tox, NULL);

    if (conference == UINT32_MAX) {
        return;
    }

    tox_conference_set_title(op_tox, conference, (const uint8_t *)"title", 5, NULL);
    tox_conference_send_message(op_tox, conference, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"alone", 5, NULL);
    tox_conference_invite(op_tox, 0, conference, NULL);
    tox_conference_set_max_offline(op_tox, conference, 3, NULL);
    static uint32_t list[100];
    tox_conference_get_chatlist(op_tox, list);
    tox_iterate(op_tox, NULL);
    tox_conference_delete(op_tox, conference, NULL);
}

static void op_group(void)
{
    const uint32_t group = tox_group_new(op_tox, TOX_GROUP_PRIVACY_STATE_PUBLIC, (const uint8_t *)"oom group", 9,
                                         (const uint8_t *)"me", 2, NULL);

    if (group == UINT32_MAX) {
        return;
    }

    tox_group_set_topic(op_tox, group, (const uint8_t *)"a topic", 7, NULL);
    tox_group_founder_set_password(op_tox, group, (const uint8_t *)"secret", 6, NULL);
    tox_group_founder_set_peer_limit(op_tox, group, 50, NULL);
    tox_group_founder_set_privacy_state(op_tox, group, TOX_GROUP_PRIVACY_STATE_PRIVATE, NULL);
    tox_group_founder_set_topic_lock(op_tox, group, TOX_GROUP_TOPIC_LOCK_DISABLED, NULL);
    tox_group_founder_set_voice_state(op_tox, group, TOX_GROUP_VOICE_STATE_MODERATOR, NULL);
    tox_group_self_set_name(op_tox, group, (const uint8_t *)"other", 5, NULL);
    tox_group_self_set_status(op_tox, group, TOX_USER_STATUS_AWAY, NULL);
    tox_group_send_message(op_tox, group, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"alone", 5, NULL, NULL);
    tox_group_send_custom_packet(op_tox, group, true, (const uint8_t *)"data", 4, NULL);
    tox_group_invite_friend(op_tox, group, 0, NULL);
    tox_iterate(op_tox, NULL);
    tox_group_disconnect(op_tox, group, NULL);
    tox_group_reconnect(op_tox, group, NULL);
    tox_iterate(op_tox, NULL);
    tox_group_leave(op_tox, group, (const uint8_t *)"bye", 3, NULL);
}

static void op_group_join(void)
{
    uint8_t chat_id[TOX_GROUP_CHAT_ID_SIZE];
    memset(chat_id, 0x42, sizeof(chat_id));
    const uint32_t group = tox_group_join(op_tox, chat_id, (const uint8_t *)"me", 2, (const uint8_t *)"pass", 4, NULL);
    tox_iterate(op_tox, NULL);

    if (group != UINT32_MAX) {
        tox_group_leave(op_tox, group, NULL, 0, NULL);
    }
}

static void op_saved_groups(void)
{
    /* the groups and the conference out of the savedata */
    for (uint32_t group = 0; group < 2; ++group) {
        tox_group_send_message(op_tox, group, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"saved", 5, NULL, NULL);
        tox_group_set_topic(op_tox, group, (const uint8_t *)"new topic", 9, NULL);
        tox_group_invite_friend(op_tox, group, 1, NULL);
    }

    tox_conference_send_message(op_tox, 0, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"saved", 5, NULL);
    tox_iterate(op_tox, NULL);
    tox_group_leave(op_tox, 0, NULL, 0, NULL);
    tox_friend_delete(op_tox, 2, NULL);
    tox_iterate(op_tox, NULL);
}

static void op_savedata(void)
{
    static uint8_t buffer[sizeof(savedata)];

    if (tox_get_savedata_size(op_tox) <= sizeof(buffer)) {
        tox_get_savedata(op_tox, buffer);
    }
}

static void op_toxav(void)
{
    op_av = toxav_new(op_tox, NULL);

    if (op_av != NULL) {
        toxav_iterate(op_av);
        toxav_call(op_av, 0, 48, 1000, NULL);
        toxav_iterate(op_av);
        toxav_kill(op_av);
        op_av = NULL;
    }
}

static void op_ngc_coders(void)
{
    static uint8_t y[640 * 480];
    static uint8_t u[320 * 240];
    static uint8_t v[320 * 240];
    static uint8_t encoded[200000];
    static int16_t pcm[5760];
    uint32_t encoded_size = 0;
    void *video = toxav_ngc_video_init(500, 40);

    if (video != NULL) {
        if (toxav_ngc_video_encode(video, 500, 40, 480, 640, y, u, v, encoded, &encoded_size)) {
            int32_t ystride = 0;
            int32_t ustride = 0;
            int32_t vstride = 0;
            toxav_ngc_video_decode(video, encoded, encoded_size, 480, 640, y, u, v, &ystride, &ustride, &vstride, 0);
        }

        toxav_ngc_video_kill(video);
    }

    void *audio = toxav_ngc_audio_init(16000, 48000, 1);

    if (audio != NULL) {
        if (toxav_ngc_audio_encode(audio, pcm, 960, encoded, &encoded_size)) {
            toxav_ngc_audio_decode(audio, encoded, encoded_size, pcm);
        }

        toxav_ngc_audio_kill(audio);
    }
}

static void op_encryptsave(void)
{
    static uint8_t plain[500];
    static uint8_t encrypted[500 + TOX_PASS_ENCRYPTION_EXTRA_LENGTH];
    static uint8_t decrypted[500];
    memset(plain, 7, sizeof(plain));

    if (tox_pass_encrypt(plain, sizeof(plain), (const uint8_t *)"password", 8, encrypted, NULL)) {
        tox_pass_decrypt(encrypted, sizeof(encrypted), (const uint8_t *)"password", 8, decrypted, NULL);
    }

    Tox_Pass_Key *key = tox_pass_key_derive((const uint8_t *)"password", 8, NULL);

    if (key != NULL) {
        tox_pass_key_encrypt(key, plain, sizeof(plain), encrypted, NULL);
        tox_pass_key_free(key);
    }
}

static void op_options(void)
{
    struct Tox_Options *options = new_options(true);

    if (options != NULL) {
        tox_options_set_proxy_host(options, "localhost");
        tox_options_free(options);
    }
}

typedef struct Operation {
    const char *name;
    void (*run)(void);
    bool makes_tox;      /* the operation is tox_new() itself */
    bool with_savedata;  /* the instance for the operation comes out of the savedata */
} Operation;

static const Operation operations[] = {
    {"tox_new", op_new, true, false},
    {"tox_new with savedata", op_new_savedata, true, false},
    {"tox_new with a TCP server", op_new_tcp_server, true, false},
    {"tox_new without UDP, with a proxy", op_new_no_udp_proxy, true, false},
    {"options", op_options, true, false},
    {"encrypted savedata", op_encryptsave, true, false},
    {"NGC audio and video coders", op_ngc_coders, true, false},
    {"tox_iterate", op_iterate, false, true},
    {"add and delete friends", op_friend_add, false, false},
    {"bootstrap", op_bootstrap, false, false},
    {"own name and status", op_self_data, false, true},
    {"messages and files for offline friends", op_messages_offline, false, true},
    {"a conference", op_conference, false, true},
    {"a group", op_group, false, true},
    {"join a group", op_group_join, false, false},
    {"groups out of the savedata", op_saved_groups, false, true},
    {"get the savedata", op_savedata, false, true},
    {"ToxAV", op_toxav, false, true},
};

#define NUM_OPERATIONS (sizeof(operations) / sizeof(operations[0]))

/*
 * Runs one operation again and again, with one more good call each time.
 * `net_call` is the network call that fails, or -1 for the allocations.
 * Returns the number of runs in which something failed.
 */
static long sweep(const Operation *operation, Fail_Mode mode, int net_call)
{
    long runs_with_failure = 0;
    const long first = getenv("FAULT_FIRST") != NULL ? atol(getenv("FAULT_FIRST")) : 1;

    for (long at = first; at < 100000; ++at) {
        op_tox = NULL;

        if (!operation->makes_tox) {
            op_tox = new_tox(operation->with_savedata);

            if (op_tox == NULL) {
                printf("FAILED: can not make a tox with all memory\n");
                exit(2);
            }
        }

        if (getenv("FAULT_VERBOSE") != NULL) {
            printf("    %s: %s %ld\n", operation->name, net_call < 0 ? "allocation" : net_names[net_call], at);
        }

        if (net_call < 0) {
            fail_start(mode, at);
        } else {
            net_start((Net_Call)net_call, mode, at);
        }

        operation->run();
        const long failed = net_call < 0 ? fail_stop() : net_stop();
        use_and_kill(op_tox);

        if (failed == 0) {
            break;
        }

        ++runs_with_failure;
    }

    return runs_with_failure;
}

/* ---- instances that talk to each other while calls fail ---- */

typedef struct Live {
    Tox *tox;
    ToxAV *av;
    uint32_t conference;
    uint32_t group;
    bool in_call;
    int messages;
    int group_messages;
    int video_frames;
} Live;

/*
 * Alice and Bob use UDP. Carol, when she is there, has no UDP: she uses
 * the TCP server of Alice and is a friend of Bob.
 */
#define LIVE_MAX 3
static Live live[LIVE_MAX];
static int live_count = 2;

static void live_friend_request_cb(Tox *tox, const uint8_t *public_key, const uint8_t *message, size_t length,
                                   void *user_data)
{
    tox_friend_add_norequest(tox, public_key, NULL);
}

static void live_friend_message_cb(Tox *tox, uint32_t friend_number, Tox_Message_Type type, const uint8_t *message,
                                   size_t length, void *user_data)
{
    ++((Live *)user_data)->messages;
}

static void live_file_recv_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint32_t kind,
                              uint64_t file_size, const uint8_t *filename, size_t filename_length, void *user_data)
{
    tox_file_control(tox, friend_number, file_number, TOX_FILE_CONTROL_RESUME, NULL);
}

static void live_file_chunk_request_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint64_t position,
                                       size_t length, void *user_data)
{
    static uint8_t data[4096];
    tox_file_send_chunk(tox, friend_number, file_number, position, data, length, NULL);
}

static void live_conference_invite_cb(Tox *tox, uint32_t friend_number, Tox_Conference_Type type,
                                      const uint8_t *cookie, size_t length, void *user_data)
{
    const uint32_t conference = tox_conference_join(tox, friend_number, cookie, length, NULL);

    if (conference != UINT32_MAX) {
        ((Live *)user_data)->conference = conference;
    }
}

static void live_group_invite_cb(Tox *tox, uint32_t friend_number, const uint8_t *invite_data, size_t length,
                                 const uint8_t *group_name, size_t group_name_length, void *user_data)
{
    const uint32_t group = tox_group_invite_accept(tox, friend_number, invite_data, length, (const uint8_t *)"Bob", 3,
                           NULL, 0, NULL);

    if (group != UINT32_MAX) {
        ((Live *)user_data)->group = group;
    }
}

static void live_group_message_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Message_Type type,
                                  const uint8_t *message, size_t length, uint32_t message_id, void *user_data)
{
    ++((Live *)user_data)->group_messages;
}

static void live_call_cb(ToxAV *av, uint32_t friend_number, bool audio_enabled, bool video_enabled, void *user_data)
{
    if (toxav_answer(av, friend_number, 48, 500, NULL)) {
        ((Live *)user_data)->in_call = true;
    }
}

static void live_call_state_cb(ToxAV *av, uint32_t friend_number, uint32_t state, void *user_data)
{
    if ((state & (TOXAV_FRIEND_CALL_STATE_FINISHED | TOXAV_FRIEND_CALL_STATE_ERROR)) != 0) {
        ((Live *)user_data)->in_call = false;
    }
}

static void live_video_receive_frame_cb(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height,
                                        const uint8_t *y, const uint8_t *u, const uint8_t *v, int32_t ystride,
                                        int32_t ustride, int32_t vstride, void *user_data)
{
    ++((Live *)user_data)->video_frames;
}

static void live_audio_receive_frame_cb(ToxAV *av, uint32_t friend_number, const int16_t *pcm, size_t sample_count,
                                        uint8_t channels, uint32_t sampling_rate, void *user_data)
{
}

static void live_iterate(unsigned ms)
{
    const uint64_t end = now_ms() + ms;

    do {
        for (int i = 0; i < live_count; ++i) {
            tox_iterate(live[i].tox, &live[i]);

            if (live[i].av != NULL) {
                toxav_iterate(live[i].av);
            }
        }

        usleep(2000);
    } while (now_ms() < end);
}

static bool live_wait(bool (*cond)(void), unsigned timeout_ms)
{
    const uint64_t end = now_ms() + timeout_ms;

    while (!cond()) {
        if (now_ms() > end) {
            return false;
        }

        live_iterate(10);
    }

    return true;
}

static bool live_friends(void)
{
    return tox_friend_get_connection_status(live[0].tox, 0, NULL) != TOX_CONNECTION_NONE
           && tox_friend_get_connection_status(live[1].tox, 0, NULL) != TOX_CONNECTION_NONE;
}

static bool live_in_conference(void)
{
    return live[1].conference != UINT32_MAX && tox_conference_peer_count(live[0].tox, live[0].conference, NULL) == 2;
}

static bool live_in_group(void)
{
    return live[1].group != UINT32_MAX && tox_group_peer_count(live[0].tox, live[0].group, NULL) == 2
           && tox_group_peer_count(live[1].tox, live[1].group, NULL) == 2;
}

static bool live_both_in_call(void)
{
    return live[0].in_call && live[1].in_call;
}

static bool live_carol_and_bob(void)
{
    return tox_friend_get_connection_status(live[2].tox, 0, NULL) != TOX_CONNECTION_NONE
           && tox_friend_get_connection_status(live[1].tox, 1, NULL) != TOX_CONNECTION_NONE;
}

/* everything is set up before the first call fails */
static void live_start(bool with_carol)
{
    next_port += 100;
    live_count = with_carol ? 3 : 2;

    for (int i = 0; i < live_count; ++i) {
        memset(&live[i], 0, sizeof(live[i]));
        live[i].conference = UINT32_MAX;
        live[i].group = UINT32_MAX;
        struct Tox_Options *options = new_options(false);

        if (with_carol && i == 0) {
            tox_options_set_tcp_port(options, next_port + 60);
        }

        if (i == 2) {
            tox_options_set_udp_enabled(options, false);
        }

        live[i].tox = tox_new(options, NULL);
        tox_options_free(options);

        if (live[i].tox == NULL) {
            printf("FAILED: can not make a tox\n");
            exit(2);
        }

        tox_callback_friend_request(live[i].tox, live_friend_request_cb);
        tox_callback_friend_message(live[i].tox, live_friend_message_cb);
        tox_callback_file_recv(live[i].tox, live_file_recv_cb);
        tox_callback_file_chunk_request(live[i].tox, live_file_chunk_request_cb);
        tox_callback_conference_invite(live[i].tox, live_conference_invite_cb);
        tox_callback_group_invite(live[i].tox, live_group_invite_cb);
        tox_callback_group_message(live[i].tox, live_group_message_cb);
        live[i].av = toxav_new(live[i].tox, NULL);
        CHECK(live[i].av != NULL);
        toxav_callback_call(live[i].av, live_call_cb, &live[i]);
        toxav_callback_call_state(live[i].av, live_call_state_cb, &live[i]);
        toxav_callback_video_receive_frame(live[i].av, live_video_receive_frame_cb, &live[i]);
        toxav_callback_audio_receive_frame(live[i].av, live_audio_receive_frame_cb, &live[i]);
    }

    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];
    tox_self_get_dht_id(live[0].tox, key);
    tox_bootstrap(live[1].tox, "127.0.0.1", tox_self_get_udp_port(live[0].tox, NULL), key, NULL);
    tox_self_get_address(live[1].tox, address);
    tox_friend_add(live[0].tox, address, (const uint8_t *)"hello", 5, NULL);
    CHECK(live_wait(live_friends, 120000));

    live[0].conference = tox_conference_new(live[0].tox, NULL);
    tox_conference_invite(live[0].tox, 0, live[0].conference, NULL);
    CHECK(live_wait(live_in_conference, 60000));

    live[0].group = tox_group_new(live[0].tox, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"live", 4,
                                  (const uint8_t *)"Alice", 5, NULL);
    tox_group_invite_friend(live[0].tox, live[0].group, 0, NULL);
    CHECK(live_wait(live_in_group, 60000));

    CHECK(toxav_call(live[0].av, 0, 48, 500, NULL));
    live[0].in_call = true;
    CHECK(live_wait(live_both_in_call, 30000));

    if (with_carol) {
        tox_add_tcp_relay(live[2].tox, "127.0.0.1", next_port + 60, key, NULL);
        tox_bootstrap(live[2].tox, "127.0.0.1", tox_self_get_udp_port(live[0].tox, NULL), key, NULL);
        tox_friend_add(live[2].tox, address, (const uint8_t *)"hello", 5, NULL);
        CHECK(live_wait(live_carol_and_bob, 240000));
    }
}

static void live_stop(void)
{
    for (int i = 0; i < live_count; ++i) {
        toxav_kill(live[i].av);
        tox_kill(live[i].tox);
    }
}

/* a bit of everything; nothing of it has to work */
static void live_traffic(int round)
{
    static uint8_t message[TOX_MAX_MESSAGE_LENGTH];
    static uint8_t y[320 * 240];
    static uint8_t u[160 * 120];
    static uint8_t v[160 * 120];
    static int16_t pcm[960];
    memset(y, round, sizeof(y));

    for (int i = 0; i < 2; ++i) {
        Live *me = &live[i];
        tox_friend_send_message(me->tox, 0, TOX_MESSAGE_TYPE_NORMAL, message, 1 + (size_t)(round * 37) % sizeof(message), NULL);
        tox_friend_send_lossless_packet(me->tox, 0, (const uint8_t *)"\xaa packet", 8, NULL);
        tox_friend_send_lossy_packet(me->tox, 0, (const uint8_t *)"\xc8 packet", 8, NULL);
        tox_conference_send_message(me->tox, me->conference, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"conf", 4, NULL);
        tox_group_send_message(me->tox, me->group, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"group", 5, NULL, NULL);
        tox_group_send_custom_packet(me->tox, me->group, round % 2 == 0, message, 500, NULL);
        toxav_audio_send_frame(me->av, 0, pcm, 960, 1, 48000, NULL);
        toxav_video_send_frame(me->av, 0, 320, 240, y, u, v, NULL);

        if (round % 10 == i) {
            tox_file_send(me->tox, 0, TOX_FILE_KIND_DATA, 30000, NULL, (const uint8_t *)"live.bin", 8, NULL);
        }

        if (round % 15 == 3 + i) {
            tox_self_set_name(me->tox, message, 20 + (size_t)round % 50, NULL);
            tox_self_set_status_message(me->tox, message, 30 + (size_t)round % 50, NULL);
            tox_group_set_topic(me->tox, me->group, message, 10 + (size_t)round % 50, NULL);
            tox_conference_set_title(me->tox, me->conference, message, 10 + (size_t)round % 50, NULL);
        }
    }

    if (live_count == 3) {
        tox_friend_send_message(live[2].tox, 0, TOX_MESSAGE_TYPE_NORMAL, message, 1 + (size_t)(round * 41) % sizeof(message),
                                NULL);
        tox_friend_send_message(live[1].tox, 1, TOX_MESSAGE_TYPE_NORMAL, message, 1 + (size_t)(round * 43) % sizeof(message),
                                NULL);
        tox_friend_send_lossless_packet(live[2].tox, 0, message, 900, NULL);

        if (round % 10 == 5) {
            tox_file_send(live[2].tox, 0, TOX_FILE_KIND_DATA, 30000, NULL, (const uint8_t *)"tcp.bin", 7, NULL);
        }
    }

    /* new things while calls fail */
    if (round % 20 == 7) {
        const uint32_t conference = tox_conference_new(live[0].tox, NULL);

        if (conference != UINT32_MAX) {
            tox_conference_invite(live[0].tox, 0, conference, NULL);
        }

        const uint32_t group = tox_group_new(live[1].tox, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"more", 4,
                                             (const uint8_t *)"Bob", 3, NULL);

        if (group != UINT32_MAX) {
            tox_group_invite_friend(live[1].tox, group, 0, NULL);
        }
    }

    if (round % 20 == 13) {
        /* hang up and call again */
        toxav_call_control(live[0].av, 0, TOXAV_CALL_CONTROL_CANCEL, NULL);
        live[0].in_call = false;
        live[1].in_call = false;
    }

    if (round % 20 == 16) {
        if (toxav_call(live[1].av, 0, 48, 500, NULL)) {
            live[1].in_call = true;
        }
    }
}

static void test_live_memory(long one_of)
{
    printf("TEST two instances, one of %ld allocations fails\n", one_of);
    live_start(false);
    fail_seed = (unsigned int)one_of;
    fail_start(FAIL_RANDOM, one_of);

    for (int round = 0; round < 100; ++round) {
        live_traffic(round);
        live_iterate(30);
    }

    const long seen = fail_seen;
    const long failed = fail_stop();
    printf("    %ld of %ld allocations failed, %d messages, %d group messages, %d pictures arrived\n", failed, seen,
           live[1].messages, live[1].group_messages, live[1].video_frames);
    /* with memory again */
    live_iterate(500);
    live_stop();
}

static bool live_message_arrived(void)
{
    return live[1].messages > 0;
}

/* `first` to `last` are the calls that fail, one of `one_of` each */
static void test_live_network(Net_Call first, Net_Call last, long one_of, bool must_recover)
{
    printf("TEST three instances, one of %ld calls of %s to %s fails\n", one_of, net_names[first], net_names[last]);
    live_start(true);
    net_seed = (unsigned int)(one_of + first);

    for (int call = first; call <= last; ++call) {
        net_start((Net_Call)call, FAIL_RANDOM, one_of);
    }

    for (int round = 0; round < 100; ++round) {
        live_traffic(round);
        live_iterate(30);
    }

    long seen = 0;

    for (int call = first; call <= last; ++call) {
        seen += net_seen[call];
    }

    const long failed = net_stop();
    printf("    %ld of %ld calls failed, %d messages, %d group messages, %d pictures arrived\n", failed, seen,
           live[1].messages, live[1].group_messages, live[1].video_frames);

    if (must_recover) {
        /* the network is back: Alice and Bob find each other again */
        CHECK(live_wait(live_friends, 120000));
        live[1].messages = 0;
        tox_friend_send_message(live[0].tox, 0, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"back", 4, NULL);
        CHECK(live_wait(live_message_arrived, 60000));
    }

    live_iterate(500);
    live_stop();
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    const uint64_t start = now_ms();
    make_savedata();
    const char *only = getenv("FAULT_ONLY");
    long total = 0;

    for (size_t i = 0; i < NUM_OPERATIONS; ++i) {
        if (only != NULL && strstr(operations[i].name, only) == NULL) {
            continue;
        }

        printf("TEST calls fail: %s\n", operations[i].name);
        const long one = sweep(&operations[i], FAIL_ONE, -1);
        const long from = sweep(&operations[i], FAIL_FROM, -1);
        printf("    allocations: %ld runs with one failure, %ld runs with failures from some point on\n", one, from);
        total += one + from;

        for (int call = 0; call < NET_CALLS; ++call) {
            const long net_one = sweep(&operations[i], FAIL_ONE, call);
            const long net_from = sweep(&operations[i], FAIL_FROM, call);

            if (net_one + net_from > 0) {
                printf("    %s: %ld runs with one failure, %ld runs with failures from some point on\n",
                       net_names[call], net_one, net_from);
            }
        }
    }

    if (only == NULL) {
        /* no socket and no port: no instance */
        net_start(NET_SOCKET, FAIL_FROM, 1);
        Tox *no_socket = new_tox(false);
        net_stop();
        CHECK(no_socket == NULL);
        net_start(NET_BIND, FAIL_FROM, 1);
        struct Tox_Options *options = new_options(false);
        Tox_Err_New error;
        Tox *no_port = tox_new(options, &error);
        net_stop();
        tox_options_free(options);
        CHECK(no_port == NULL && error == TOX_ERR_NEW_PORT_ALLOC);

        if (total == 0) {
            printf("    no allocation failed: the Tox library is not part of this executable\n");
        }
    }

    if (only == NULL || strstr("live memory", only) != NULL) {
        test_live_memory(500);
        test_live_memory(100);
        test_live_memory(25);
        test_live_memory(5);
    }

    if (only == NULL || strstr("live network", only) != NULL) {
        test_live_network(NET_SENDTO, NET_RECVFROM, 3, true);
        test_live_network(NET_SEND, NET_RECV, 50, true);
        test_live_network(NET_SEND, NET_RECV, 4, true);
        test_live_network(NET_CONNECT, NET_SETSOCKOPT, 2, true);
        test_live_network(NET_SOCKET, NET_RECV, 10, false);
    }

    /* everything still works afterwards */
    Tox *tox = new_tox(true);
    CHECK(tox != NULL);

    if (tox != NULL) {
        CHECK(tox_self_get_friend_list_size(tox) == 5);
        CHECK(tox_group_get_number_groups(tox) == 2);
        tox_kill(tox);
    }

    printf("%ld runs with failed allocations in %d ms\n", total, (int)(now_ms() - start));
    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}

#endif /* NO_FAULT_INJECTION */
