/* Hostile-network stress test for toxcore.
 *
 * N tox instances talk to each other over real UDP sockets on localhost. Every
 * instance gets its own Network object whose recvfrom() damages a share of the
 * incoming datagrams (bit flips, random bytes, truncation, growth, replays of
 * older datagrams, datagrams made of noise behind a real first byte). On top
 * of that the instances keep doing things: messages, custom packets, file
 * transfers, conferences, NGC groups, profile changes, friend delete/add and
 * save/kill/reload.
 *
 * Built against a toxcore with FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION there
 * is no encryption and no MAC, so damaged packets reach every packet handler,
 * as if an authenticated friend or group peer were sending garbage. Built
 * against a normal toxcore only the unauthenticated parts are reached.
 *
 * usage: chaos_net_test [-seed N] [-time SEC] [-n TOXES] [-ppm N] [-threads]
 *                       [-port BASE]
 */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "toxcore/crypto_core.h"
#include "toxcore/network.h"
#include "toxcore/tox.h"
#include "toxcore/tox_private.h"

struct Network_Addr {
    struct sockaddr_storage addr;
    size_t size;
};

#define MAX_TOXES 8
#define RING 64
#define PKT_MAX 2048

typedef struct Rng {
    uint64_t s;
} Rng;

static uint64_t rng_next(Rng *r)
{
    uint64_t x = r->s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    r->s = x;
    return x;
}

static uint32_t rng_below(Rng *r, uint32_t n)
{
    return n == 0 ? 0 : (uint32_t)(rng_next(r) % n);
}

typedef struct Stored {
    uint8_t data[PKT_MAX];
    int len;
    struct Network_Addr from;
} Stored;

typedef struct Node {
    int idx;
    Tox *tox;
    Rng net_rng;    /* drives packet damage */
    Rng tox_rng;    /* handed to toxcore */
    Rng act_rng;    /* drives actions */
    Random random;
    Network network;
    Tox_System sys;
    Stored *ring;
    int ring_fill;
    int ring_pos;
    uint64_t rx, damaged, replayed;
    uint64_t msg_tx, msg_rx, custom_rx, file_rx_bytes, conf_rx, group_rx, reloads;
    uint32_t conf;
    bool have_conf;
    uint32_t group;
    bool have_group;
    uint32_t files_active;
} Node;

static Node nodes[MAX_TOXES];
static int n_toxes = 4;
static uint32_t damage_ppm = 20000;
static uint16_t base_port = 34000;
static volatile bool stop_all = false;

/* ---- clock and random handed to toxcore ---- */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t clock_cb(void *user_data)
{
    return now_ms() + 100000;
}

static void rnd_bytes(void *obj, uint8_t *bytes, size_t length)
{
    Rng *r = (Rng *)obj;

    for (size_t i = 0; i < length; ++i) {
        bytes[i] = (uint8_t)rng_next(r);
    }
}

static uint32_t rnd_uniform(void *obj, uint32_t upper_bound)
{
    return rng_below((Rng *)obj, upper_bound);
}

static const Random_Funcs random_funcs = {rnd_bytes, rnd_uniform};

/* ---- network: real sockets, hostile receive path ---- */

static int n_close(void *obj, int sock)
{
    return close(sock);
}
static int n_accept(void *obj, int sock)
{
    return accept(sock, NULL, NULL);
}
static int n_bind(void *obj, int sock, const Network_Addr *addr)
{
    return bind(sock, (const struct sockaddr *)&addr->addr, (socklen_t)addr->size);
}
static int n_listen(void *obj, int sock, int backlog)
{
    return listen(sock, backlog);
}
static int n_recvbuf(void *obj, int sock)
{
    int count = 0;
    ioctl(sock, FIONREAD, &count);
    return count;
}
static int n_recv(void *obj, int sock, uint8_t *buf, size_t len)
{
    return (int)recv(sock, buf, len, MSG_NOSIGNAL);
}
static int n_send(void *obj, int sock, const uint8_t *buf, size_t len)
{
    return (int)send(sock, buf, len, MSG_NOSIGNAL);
}
static int n_sendto(void *obj, int sock, const uint8_t *buf, size_t len, const Network_Addr *addr)
{
    return (int)sendto(sock, buf, len, 0, (const struct sockaddr *)&addr->addr, (socklen_t)addr->size);
}
static int n_socket(void *obj, int domain, int type, int proto)
{
    return socket(domain, type, proto);
}
static int n_socket_nonblock(void *obj, int sock, bool nonblock)
{
    return fcntl(sock, F_SETFL, nonblock ? O_NONBLOCK : 0);
}
static int n_getsockopt(void *obj, int sock, int level, int optname, void *optval, size_t *optlen)
{
    socklen_t len = (socklen_t) * optlen;
    const int ret = getsockopt(sock, level, optname, optval, &len);
    *optlen = len;
    return ret;
}
static int n_setsockopt(void *obj, int sock, int level, int optname, const void *optval, size_t optlen)
{
    return setsockopt(sock, level, optname, optval, (socklen_t)optlen);
}
static int n_getaddrinfo(void *obj, int family, Network_Addr **addrs)
{
    return 0;
}
static int n_freeaddrinfo(void *obj, Network_Addr *addrs)
{
    return 0;
}

static int damage(Node *n, uint8_t *buf, int len, size_t cap)
{
    Rng *r = &n->net_rng;
    const int rounds = 1 + (int)rng_below(r, 3);

    for (int k = 0; k < rounds && len > 0; ++k) {
        switch (rng_below(r, 9)) {
            case 0:
                buf[rng_below(r, (uint32_t)len)] ^= (uint8_t)(1u << rng_below(r, 8));
                break;

            case 1:
                buf[rng_below(r, (uint32_t)len)] = (uint8_t)rng_next(r);
                break;

            case 2: {
                static const uint8_t vals[] = {0x00, 0x01, 0x7f, 0x80, 0xff, 0xfe, 0x10, 0x40};
                buf[rng_below(r, (uint32_t)len)] = vals[rng_below(r, 8)];
                break;
            }

            case 3:
                len = 1 + (int)rng_below(r, (uint32_t)len);
                break;

            case 4: {
                const int room = (int)cap - len;
                int add = room > 0 ? (int)rng_below(r, (uint32_t)(room > 600 ? 600 : room) + 1) : 0;

                while (add-- > 0) {
                    buf[len++] = (uint8_t)rng_next(r);
                }

                break;
            }

            case 5: {
                /* keep a prefix, noise behind it */
                const int keep = 1 + (int)rng_below(r, len > 80 ? 80 : (uint32_t)len);

                for (int i = keep; i < len; ++i) {
                    buf[i] = (uint8_t)rng_next(r);
                }

                break;
            }

            case 6: {
                /* overwrite a 16/32 bit field with a boundary value */
                if (len >= 4) {
                    static const uint32_t vals[] = {0, 1, 0xffffffffu, 0x7fffffffu, 0x80000000u, 0xffff, 0x10000, 0xff000000u};
                    const uint32_t v = vals[rng_below(r, 8)];
                    memcpy(buf + rng_below(r, (uint32_t)len - 3), &v, rng_below(r, 2) ? 4 : 2);
                }

                break;
            }

            case 7: {
                /* delete a chunk in the middle */
                if (len > 4) {
                    const int pos = 1 + (int)rng_below(r, (uint32_t)len - 2);
                    const int cut = 1 + (int)rng_below(r, (uint32_t)(len - pos));
                    memmove(buf + pos, buf + pos + cut, (size_t)(len - pos - cut));
                    len -= cut;
                }

                break;
            }

            default: {
                /* splice the tail of an older datagram in */
                if (n->ring_fill > 0) {
                    const Stored *s = &n->ring[rng_below(r, (uint32_t)n->ring_fill)];
                    const int pos = 1 + (int)rng_below(r, (uint32_t)len);
                    int take = s->len > pos ? s->len - pos : 0;

                    if ((size_t)(pos + take) > cap) {
                        take = (int)cap - pos;
                    }

                    if (take > 0) {
                        memcpy(buf + pos, s->data + pos, (size_t)take);
                        len = pos + take;
                    }
                }

                break;
            }
        }
    }

    return len;
}

static int n_recvfrom(void *obj, int sock, uint8_t *buf, size_t len, Network_Addr *addr)
{
    Node *n = (Node *)obj;
    socklen_t alen = sizeof(addr->addr);
    int ret = (int)recvfrom(sock, buf, len, 0, (struct sockaddr *)&addr->addr, &alen);

    if (ret < 0) {
        /* Nothing on the wire: sometimes replay an old datagram instead. */
        if (n->ring_fill > 0 && rng_below(&n->net_rng, 1000000) < damage_ppm / 4) {
            const Stored *s = &n->ring[rng_below(&n->net_rng, (uint32_t)n->ring_fill)];
            ret = s->len < (int)len ? s->len : (int)len;
            memcpy(buf, s->data, (size_t)ret);
            *addr = s->from;
            ++n->replayed;

            if (rng_below(&n->net_rng, 2) != 0) {
                ret = damage(n, buf, ret, len);
            }

            return ret;
        }

        return ret;
    }

    addr->size = alen;
    ++n->rx;

    if (ret > 0 && ret <= PKT_MAX) {
        Stored *s = &n->ring[n->ring_pos];
        memcpy(s->data, buf, (size_t)ret);
        s->len = ret;
        s->from = *addr;
        n->ring_pos = (n->ring_pos + 1) % RING;

        if (n->ring_fill < RING) {
            ++n->ring_fill;
        }
    }

    if (ret > 0 && rng_below(&n->net_rng, 1000000) < damage_ppm) {
        ret = damage(n, buf, ret, len);
        ++n->damaged;
    }

    return ret;
}

static const Network_Funcs net_funcs = {
    n_close, n_accept, n_bind, n_listen, n_recvbuf, n_recv, n_recvfrom, n_send, n_sendto,
    n_socket, n_socket_nonblock, n_getsockopt, n_setsockopt, n_getaddrinfo, n_freeaddrinfo,
};

/* ---- callbacks ---- */

static void on_friend_request(Tox *tox, const uint8_t *pk, const uint8_t *msg, size_t len, void *ud)
{
    tox_friend_add_norequest(tox, pk, NULL);
}

static void on_friend_message(Tox *tox, uint32_t fn, Tox_Message_Type type, const uint8_t *msg, size_t len, void *ud)
{
    Node *n = (Node *)ud;
    volatile uint8_t sum = 0;

    for (size_t i = 0; i < len; ++i) {
        sum ^= msg[i];
    }

    ++n->msg_rx;
}

static void on_custom(Tox *tox, uint32_t fn, const uint8_t *data, size_t len, void *ud)
{
    Node *n = (Node *)ud;
    volatile uint8_t sum = 0;

    for (size_t i = 0; i < len; ++i) {
        sum ^= data[i];
    }

    ++n->custom_rx;
}

static void on_file_recv(Tox *tox, uint32_t fn, uint32_t file, uint32_t kind, uint64_t size, const uint8_t *name,
                         size_t name_len, void *ud)
{
    Node *n = (Node *)ud;
    volatile uint8_t sum = 0;

    for (size_t i = 0; i < name_len; ++i) {
        sum ^= name[i];
    }

    const uint32_t what = rng_below(&n->act_rng, 20);
    tox_file_control(tox, fn, file, what == 0 ? TOX_FILE_CONTROL_CANCEL : TOX_FILE_CONTROL_RESUME, NULL);

    if (what == 1) {
        tox_file_seek(tox, fn, file, rng_next(&n->act_rng) % (size + 1), NULL);
    }
}

static void on_file_recv_chunk(Tox *tox, uint32_t fn, uint32_t file, uint64_t pos, const uint8_t *data, size_t len,
                               void *ud)
{
    Node *n = (Node *)ud;
    volatile uint8_t sum = 0;

    for (size_t i = 0; i < len; ++i) {
        sum ^= data[i];
    }

    n->file_rx_bytes += len;

    if (rng_below(&n->act_rng, 400) == 0) {
        tox_file_control(tox, fn, file, rng_below(&n->act_rng, 2) ? TOX_FILE_CONTROL_PAUSE : TOX_FILE_CONTROL_CANCEL, NULL);
    }
}

static void on_file_chunk_request(Tox *tox, uint32_t fn, uint32_t file, uint64_t pos, size_t len, void *ud)
{
    Node *n = (Node *)ud;
    uint8_t chunk[TOX_MAX_CUSTOM_PACKET_SIZE];

    if (len == 0) {
        if (n->files_active > 0) {
            --n->files_active;
        }

        return;
    }

    if (len > sizeof(chunk)) {
        len = sizeof(chunk);
    }

    memset(chunk, (int)(pos & 0xff), len);
    tox_file_send_chunk(tox, fn, file, pos, chunk, len, NULL);
}

static void on_file_recv_control(Tox *tox, uint32_t fn, uint32_t file, Tox_File_Control control, void *ud)
{
    Node *n = (Node *)ud;

    if (control == TOX_FILE_CONTROL_PAUSE) {
        tox_file_control(tox, fn, file, TOX_FILE_CONTROL_RESUME, NULL);
    } else if (control == TOX_FILE_CONTROL_CANCEL && n->files_active > 0) {
        --n->files_active;
    }
}

static void on_conference_invite(Tox *tox, uint32_t fn, Tox_Conference_Type type, const uint8_t *cookie, size_t len,
                                 void *ud)
{
    Node *n = (Node *)ud;
    Tox_Err_Conference_Join err;
    const uint32_t c = tox_conference_join(tox, fn, cookie, len, &err);

    if (err == TOX_ERR_CONFERENCE_JOIN_OK && !n->have_conf) {
        n->conf = c;
        n->have_conf = true;
    }
}

static void on_conference_message(Tox *tox, uint32_t c, uint32_t peer, Tox_Message_Type type, const uint8_t *msg,
                                  size_t len, void *ud)
{
    Node *n = (Node *)ud;
    uint8_t name[TOX_MAX_NAME_LENGTH];
    tox_conference_peer_get_name(tox, c, peer, name, NULL);
    ++n->conf_rx;
}

static void on_group_invite(Tox *tox, uint32_t fn, const uint8_t *data, size_t len, const uint8_t *gname,
                            size_t gname_len, void *ud)
{
    Node *n = (Node *)ud;
    Tox_Err_Group_Invite_Accept err;
    const uint32_t g = tox_group_invite_accept(tox, fn, data, len, (const uint8_t *)"chaos", 5, NULL, 0, &err);

    if (err == TOX_ERR_GROUP_INVITE_ACCEPT_OK && !n->have_group) {
        n->group = g;
        n->have_group = true;
    }
}

static void on_group_message(Tox *tox, uint32_t g, uint32_t peer, Tox_Message_Type type, const uint8_t *msg,
                             size_t len, uint32_t id, void *ud)
{
    Node *n = (Node *)ud;
    volatile uint8_t sum = 0;

    for (size_t i = 0; i < len; ++i) {
        sum ^= msg[i];
    }

    ++n->group_rx;
}

static void on_group_custom(Tox *tox, uint32_t g, uint32_t peer, const uint8_t *data, size_t len, void *ud)
{
    Node *n = (Node *)ud;
    volatile uint8_t sum = 0;

    for (size_t i = 0; i < len; ++i) {
        sum ^= data[i];
    }

    ++n->group_rx;
}

static void on_log(Tox *tox, Tox_Log_Level level, const char *file, uint32_t line, const char *func,
                   const char *message, void *user_data)
{
    printf("[%c] %s:%u(%s): %s\n", "TDIWE"[level], file, line, func, message);
}

/* ---- instance life cycle ---- */

static void node_start(Node *n, const uint8_t *save, size_t save_len)
{
    struct Tox_Options *opts = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(opts, false);
    tox_options_set_local_discovery_enabled(opts, false);
    tox_options_set_udp_enabled(opts, true);
    tox_options_set_start_port(opts, (uint16_t)(base_port + n->idx * 20));
    tox_options_set_end_port(opts, (uint16_t)(base_port + n->idx * 20 + 19));
    tox_options_set_operating_system(opts, &n->sys);

    if (getenv("CHAOS_LOG") != NULL) {
        tox_options_set_log_callback(opts, on_log);
    }

    if (save != NULL) {
        tox_options_set_savedata_type(opts, TOX_SAVEDATA_TYPE_TOX_SAVE);
        tox_options_set_savedata_data(opts, save, save_len);
    }

    Tox_Err_New err;
    n->tox = tox_new(opts, &err);
    tox_options_free(opts);

    if (n->tox == NULL) {
        fprintf(stderr, "tox_new failed for node %d: %d\n", n->idx, (int)err);

        if (save != NULL) {
            char name[64];
            snprintf(name, sizeof(name), "badsave-%d-%d.tox", (int)getpid(), n->idx);
            FILE *f = fopen(name, "wb");
            fwrite(save, 1, save_len, f);
            fclose(f);
            fprintf(stderr, "savedata of %zu bytes written to %s\n", save_len, name);
        }

        exit(3);
    }

    Tox *t = n->tox;
    tox_callback_friend_request(t, on_friend_request);
    tox_callback_friend_message(t, on_friend_message);
    tox_callback_friend_lossy_packet(t, on_custom);
    tox_callback_friend_lossless_packet(t, on_custom);
    tox_callback_file_recv(t, on_file_recv);
    tox_callback_file_recv_chunk(t, on_file_recv_chunk);
    tox_callback_file_chunk_request(t, on_file_chunk_request);
    tox_callback_file_recv_control(t, on_file_recv_control);
    tox_callback_conference_invite(t, on_conference_invite);
    tox_callback_conference_message(t, on_conference_message);
    tox_callback_group_invite(t, on_group_invite);
    tox_callback_group_message(t, on_group_message);
    tox_callback_group_private_message(t, on_group_message);
    tox_callback_group_custom_packet(t, on_group_custom);
    tox_callback_group_custom_private_packet(t, on_group_custom);
    n->have_conf = false;
    n->have_group = false;
    n->files_active = 0;
}

static uint8_t dht_id0[TOX_PUBLIC_KEY_SIZE];
static uint16_t port0;
static uint8_t addresses[MAX_TOXES][TOX_ADDRESS_SIZE];

static void node_bootstrap(Node *n)
{
    if (n->idx != 0) {
        tox_bootstrap(n->tox, "127.0.0.1", port0, dht_id0, NULL);
    }
}

static void node_reload(Node *n)
{
    const size_t len = tox_get_savedata_size(n->tox);
    uint8_t *save = (uint8_t *)malloc(len);
    tox_get_savedata(n->tox, save);
    tox_kill(n->tox);
    node_start(n, save, len);
    free(save);
    node_bootstrap(n);
    ++n->reloads;
}

/* ---- random actions ---- */

static void fill(Rng *r, uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        buf[i] = (uint8_t)rng_next(r);
    }
}

static void node_act(Node *n)
{
    Tox *t = n->tox;
    Rng *r = &n->act_rng;
    uint8_t buf[TOX_MAX_CUSTOM_PACKET_SIZE + 64];
    const uint32_t friends = (uint32_t)tox_self_get_friend_list_size(t);
    const uint32_t fn = rng_below(r, friends == 0 ? 1 : friends);
    const uint32_t roll = rng_below(r, 1000);

    if (roll < 250) {
        const size_t len = 1 + rng_below(r, rng_below(r, 4) == 0 ? TOX_MAX_MESSAGE_LENGTH : 60);
        fill(r, buf, len);
        Tox_Err_Friend_Send_Message err;
        tox_friend_send_message(t, fn, rng_below(r, 2) ? TOX_MESSAGE_TYPE_NORMAL : TOX_MESSAGE_TYPE_ACTION, buf, len, &err);

        if (err == TOX_ERR_FRIEND_SEND_MESSAGE_OK) {
            ++n->msg_tx;
        }
    } else if (roll < 400) {
        const size_t len = 1 + rng_below(r, rng_below(r, 4) == 0 ? TOX_MAX_CUSTOM_PACKET_SIZE : 100);
        fill(r, buf, len);

        if (rng_below(r, 2) != 0) {
            buf[0] = (uint8_t)(160 + rng_below(r, 32));
            tox_friend_send_lossless_packet(t, fn, buf, len, NULL);
        } else {
            buf[0] = (uint8_t)(200 + rng_below(r, 55));
            tox_friend_send_lossy_packet(t, fn, buf, len, NULL);
        }
    } else if (roll < 470) {
        if (n->files_active < 3) {
            const uint64_t size = rng_below(r, 10) == 0 ? 0 : rng_below(r, 300000);
            const size_t name_len = rng_below(r, TOX_MAX_FILENAME_LENGTH + 1);
            fill(r, buf, name_len);
            Tox_Err_File_Send err;
            tox_file_send(t, fn, rng_below(r, 4) == 0 ? TOX_FILE_KIND_AVATAR : TOX_FILE_KIND_DATA, size, NULL, buf,
                          name_len, &err);

            if (err == TOX_ERR_FILE_SEND_OK) {
                ++n->files_active;
            }
        }
    } else if (roll < 600) {
        if (!n->have_conf) {
            if (n->idx == 1 || rng_below(r, 40) == 0) {
                Tox_Err_Conference_New err;
                n->conf = tox_conference_new(t, &err);
                n->have_conf = err == TOX_ERR_CONFERENCE_NEW_OK;
            }
        } else {
            switch (rng_below(r, 12)) {
                case 0:
                    tox_conference_invite(t, fn, n->conf, NULL);
                    break;

                case 1: {
                    const size_t len = 1 + rng_below(r, TOX_MAX_NAME_LENGTH);
                    fill(r, buf, len);
                    tox_conference_set_title(t, n->conf, buf, len, NULL);
                    break;
                }

                case 2:
                    if (rng_below(r, 30) == 0) {
                        tox_conference_delete(t, n->conf, NULL);
                        n->have_conf = false;
                    }

                    break;

                default: {
                    const size_t len = 1 + rng_below(r, 200);
                    fill(r, buf, len);
                    tox_conference_send_message(t, n->conf, TOX_MESSAGE_TYPE_NORMAL, buf, len, NULL);
                    break;
                }
            }
        }
    } else if (roll < 800) {
        if (!n->have_group) {
            if (n->idx == 2 || rng_below(r, 40) == 0) {
                Tox_Err_Group_New err;
                n->group = tox_group_new(t, rng_below(r, 2) ? TOX_GROUP_PRIVACY_STATE_PRIVATE : TOX_GROUP_PRIVACY_STATE_PUBLIC,
                                         (const uint8_t *)"chaos group", 11, (const uint8_t *)"founder", 7, &err);
                n->have_group = err == TOX_ERR_GROUP_NEW_OK;
            }
        } else {
            switch (rng_below(r, 14)) {
                case 0:
                case 1:
                    tox_group_invite_friend(t, n->group, fn, NULL);
                    break;

                case 2: {
                    const size_t len = rng_below(r, TOX_GROUP_MAX_TOPIC_LENGTH + 1);
                    fill(r, buf, len);
                    tox_group_set_topic(t, n->group, buf, len, NULL);
                    break;
                }

                case 3: {
                    const size_t len = 1 + rng_below(r, TOX_MAX_NAME_LENGTH);
                    fill(r, buf, len);
                    tox_group_self_set_name(t, n->group, buf, len, NULL);
                    break;
                }

                case 4:
                    if (rng_below(r, 30) == 0) {
                        tox_group_leave(t, n->group, (const uint8_t *)"bye", 3, NULL);
                        n->have_group = false;
                    }

                    break;

                case 5:
                case 6: {
                    const size_t len = 1 + rng_below(r, 1300);
                    fill(r, buf, len);
                    tox_group_send_custom_packet(t, n->group, rng_below(r, 2) != 0, buf, len, NULL);
                    break;
                }

                case 7:
                    tox_group_founder_set_peer_limit(t, n->group, (uint16_t)(1 + rng_below(r, 100)), NULL);
                    break;

                default: {
                    const size_t len = 1 + rng_below(r, 300);
                    fill(r, buf, len);
                    tox_group_send_message(t, n->group, TOX_MESSAGE_TYPE_NORMAL, buf, len, NULL, NULL);
                    break;
                }
            }
        }
    } else if (roll < 900) {
        const size_t len = rng_below(r, TOX_MAX_NAME_LENGTH + 1);
        fill(r, buf, len);

        switch (rng_below(r, 4)) {
            case 0:
                tox_self_set_name(t, buf, len, NULL);
                break;

            case 1:
                tox_self_set_status_message(t, buf, len, NULL);
                break;

            case 2:
                tox_self_set_status(t, (Tox_User_Status)rng_below(r, 3));
                break;

            default:
                tox_self_set_typing(t, fn, rng_below(r, 2) != 0, NULL);
                break;
        }
    } else if (roll < 903 && n->idx != 0 && rng_below(r, 60) == 0) {
        /* drop one friend and add it again */
        uint8_t pk[TOX_PUBLIC_KEY_SIZE];

        if (friends > 0 && tox_friend_get_public_key(t, fn, pk, NULL)) {
            tox_friend_delete(t, fn, NULL);
            tox_friend_add_norequest(t, pk, NULL);
        }
    } else if (roll >= 903 && roll < 905 && n->idx != 0 && rng_below(r, 60) == 0) {
        node_reload(n);
    }
}

/* ---- main ---- */

static void *node_thread(void *arg)
{
    Node *n = (Node *)arg;

    while (!stop_all) {
        tox_iterate(n->tox, n);

        for (int k = 0; k < 3; ++k) {
            node_act(n);
        }

        usleep(4000);
    }

    return NULL;
}

int main(int argc, char **argv)
{
    uint64_t seed = 1;
    unsigned run_seconds = 30;
    bool threads = false;
    const char *load_file = NULL;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-seed") == 0 && i + 1 < argc) {
            seed = strtoull(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "-time") == 0 && i + 1 < argc) {
            run_seconds = (unsigned)atoi(argv[++i]);
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            n_toxes = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-ppm") == 0 && i + 1 < argc) {
            damage_ppm = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "-port") == 0 && i + 1 < argc) {
            base_port = (uint16_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "-load") == 0 && i + 1 < argc) {
            load_file = argv[++i];
        } else if (strcmp(argv[i], "-threads") == 0) {
            threads = true;
        } else {
            fprintf(stderr, "unknown option %s\n", argv[i]);
            return 2;
        }
    }

    if (n_toxes < 2 || n_toxes > MAX_TOXES) {
        return 2;
    }

    for (int i = 0; i < n_toxes; ++i) {
        Node *n = &nodes[i];
        n->idx = i;
        n->net_rng.s = seed * 1000003u + (uint64_t)i * 7919u + 11;
        n->tox_rng.s = seed * 2000003u + (uint64_t)i * 104729u + 13;
        n->act_rng.s = seed * 3000017u + (uint64_t)i * 15485863u + 17;
        n->ring = (Stored *)calloc(RING, sizeof(Stored));
        n->random.funcs = &random_funcs;
        n->random.obj = &n->tox_rng;
        n->network.funcs = &net_funcs;
        n->network.obj = n;
        n->sys.mono_time_callback = clock_cb;
        n->sys.mono_time_user_data = n;
        n->sys.rng = &n->random;
        n->sys.ns = &n->network;

        if (load_file != NULL) {
            /* only try to load one savedata file and report */
            static uint8_t save[4 * 1024 * 1024];
            FILE *f = fopen(load_file, "rb");
            const size_t save_len = f == NULL ? 0 : fread(save, 1, sizeof(save), f);
            node_start(n, save, save_len);
            printf("loaded %zu bytes of savedata\n", save_len);
            tox_kill(n->tox);
            return 0;
        }

        node_start(n, NULL, 0);
        tox_self_get_address(n->tox, addresses[i]);
    }

    tox_self_get_dht_id(nodes[0].tox, dht_id0);
    port0 = tox_self_get_udp_port(nodes[0].tox, NULL);

    for (int i = 0; i < n_toxes; ++i) {
        node_bootstrap(&nodes[i]);

        for (int j = 0; j < n_toxes; ++j) {
            if (i != j) {
                tox_friend_add_norequest(nodes[i].tox, addresses[j], NULL);
            }
        }
    }

    const uint64_t start = now_ms();
    const uint64_t end = start + (uint64_t)run_seconds * 1000;
    pthread_t th[MAX_TOXES];

    if (threads) {
        for (int i = 0; i < n_toxes; ++i) {
            pthread_create(&th[i], NULL, node_thread, &nodes[i]);
        }

        while (now_ms() < end) {
            usleep(100000);
        }

        stop_all = true;

        for (int i = 0; i < n_toxes; ++i) {
            pthread_join(th[i], NULL);
        }
    } else {
        while (now_ms() < end) {
            for (int i = 0; i < n_toxes; ++i) {
                tox_iterate(nodes[i].tox, &nodes[i]);
                node_act(&nodes[i]);
            }

            usleep(2000);
        }
    }

    uint64_t total_rx = 0;

    for (int i = 0; i < n_toxes; ++i) {
        Node *n = &nodes[i];
        uint32_t online = 0;
        const uint32_t friends = (uint32_t)tox_self_get_friend_list_size(n->tox);

        for (uint32_t f = 0; f < friends; ++f) {
            online += tox_friend_get_connection_status(n->tox, f, NULL) != TOX_CONNECTION_NONE;
        }

        printf("tox%d: rx=%llu damaged=%llu replayed=%llu friends_online=%u/%u msg_tx=%llu msg_rx=%llu custom_rx=%llu "
               "file_rx=%llu conf_rx=%llu group_rx=%llu reloads=%llu\n",
               i, (unsigned long long)n->rx, (unsigned long long)n->damaged, (unsigned long long)n->replayed, online,
               friends, (unsigned long long)n->msg_tx, (unsigned long long)n->msg_rx, (unsigned long long)n->custom_rx,
               (unsigned long long)n->file_rx_bytes, (unsigned long long)n->conf_rx, (unsigned long long)n->group_rx,
               (unsigned long long)n->reloads);
        total_rx += n->msg_rx + n->custom_rx + n->group_rx + n->conf_rx;
        tox_kill(n->tox);
        free(n->ring);
    }

    printf("done: seed=%llu ppm=%u, %llu payload callbacks, no panic\n", (unsigned long long)seed, damage_ppm,
           (unsigned long long)total_rx);
    return 0;
}
