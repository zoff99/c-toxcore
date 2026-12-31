/*
 * Tox instances that have no UDP and talk only through a TCP relay, one of
 * them directly, one through a HTTP proxy and one through a SOCKS5 proxy.
 * The relay is a fourth Tox instance with a TCP server, the proxies are
 * small threads in this test. The three become friends and use messages,
 * custom packets, a file transfer, a conference and an NGC group, all over
 * TCP. More instances try proxies that refuse, close, stay silent or
 * answer nonsense. At the end the relay goes away.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <tox/tox.h>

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

#define RELAY_UDP_PORT 45000
#define RELAY_TCP_PORT 45100
#define PROXY_PORT_BASE 45200

/* ---- the proxies ---- */

typedef enum Proxy_Mode {
    PROXY_HTTP_OK,
    PROXY_SOCKS5_OK,
    PROXY_HTTP_REFUSE,
    PROXY_SOCKS5_REFUSE_METHOD,
    PROXY_SOCKS5_REFUSE_CONNECT,
    PROXY_CLOSE,
    PROXY_GARBAGE,
    PROXY_SILENT,
    PROXY_MODES
} Proxy_Mode;

typedef struct Proxy {
    Proxy_Mode mode;
    uint16_t port;
    int listen_fd;
    volatile int connections;
} Proxy;

typedef struct Proxy_Conn {
    Proxy *proxy;
    int fd;
} Proxy_Conn;

static volatile bool proxies_stop = false;

static bool read_exact(int fd, uint8_t *buffer, size_t length)
{
    size_t have = 0;

    while (have < length) {
        struct pollfd pfd = {fd, POLLIN, 0};

        if (poll(&pfd, 1, 200) <= 0) {
            if (proxies_stop) {
                return false;
            }

            continue;
        }

        const ssize_t n = recv(fd, buffer + have, length - have, 0);

        if (n <= 0) {
            return false;
        }

        have += (size_t)n;
    }

    return true;
}

static int connect_to_relay(void)
{
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(RELAY_TCP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (fd >= 0) {
            close(fd);
        }

        return -1;
    }

    return fd;
}

/* copies bytes in both directions until one side closes */
static void pump(int a, int b)
{
    uint8_t buffer[8192];

    while (!proxies_stop) {
        struct pollfd pfds[2] = {{a, POLLIN, 0}, {b, POLLIN, 0}};

        if (poll(pfds, 2, 200) <= 0) {
            continue;
        }

        for (int i = 0; i < 2; ++i) {
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                const ssize_t n = recv(pfds[i].fd, buffer, sizeof(buffer), 0);

                if (n <= 0) {
                    return;
                }

                const int out = i == 0 ? b : a;
                ssize_t sent = 0;

                while (sent < n) {
                    const ssize_t s = send(out, buffer + sent, (size_t)(n - sent), MSG_NOSIGNAL);

                    if (s <= 0) {
                        return;
                    }

                    sent += s;
                }
            }
        }
    }
}

static void *proxy_conn_thread(void *arg)
{
    Proxy_Conn *conn = (Proxy_Conn *)arg;
    const int fd = conn->fd;
    const Proxy_Mode mode = conn->proxy->mode;
    uint8_t buffer[1024];
    int relay = -1;
    free(conn);

    switch (mode) {
        case PROXY_HTTP_OK:
        case PROXY_HTTP_REFUSE: {
            /* "CONNECT host:port HTTP/1.0\r\n\r\n" */
            size_t have = 0;

            while (have < sizeof(buffer) - 1 && read_exact(fd, buffer + have, 1)) {
                ++have;

                if (have >= 4 && memcmp(buffer + have - 4, "\r\n\r\n", 4) == 0) {
                    break;
                }
            }

            if (mode == PROXY_HTTP_REFUSE) {
                const char *no = "HTTP/1.0 403 Forbidden\r\n\r\n";
                send(fd, no, strlen(no), MSG_NOSIGNAL);
                break;
            }

            relay = connect_to_relay();

            if (relay >= 0) {
                const char *ok = "HTTP/1.0 200 Connection established\r\nProxy-agent: test\r\n\r\n";
                send(fd, ok, strlen(ok), MSG_NOSIGNAL);
                pump(fd, relay);
            }

            break;
        }

        case PROXY_SOCKS5_OK:
        case PROXY_SOCKS5_REFUSE_METHOD:
        case PROXY_SOCKS5_REFUSE_CONNECT: {
            /* greeting: version, number of methods, methods */
            if (!read_exact(fd, buffer, 2) || !read_exact(fd, buffer + 2, buffer[1])) {
                break;
            }

            if (mode == PROXY_SOCKS5_REFUSE_METHOD) {
                const uint8_t no[2] = {5, 0xff};
                send(fd, no, sizeof(no), MSG_NOSIGNAL);
                break;
            }

            const uint8_t method[2] = {5, 0};
            send(fd, method, sizeof(method), MSG_NOSIGNAL);

            /* request: version, connect, reserved, address type, address, port */
            if (!read_exact(fd, buffer, 4)) {
                break;
            }

            const size_t address_length = buffer[3] == 1 ? 4 : (buffer[3] == 4 ? 16 : 0);

            if (address_length == 0 || !read_exact(fd, buffer + 4, address_length + 2)) {
                break;
            }

            if (mode == PROXY_SOCKS5_REFUSE_CONNECT) {
                const uint8_t no[10] = {5, 5, 0, 1, 0, 0, 0, 0, 0, 0};
                send(fd, no, sizeof(no), MSG_NOSIGNAL);
                break;
            }

            relay = connect_to_relay();

            if (relay >= 0) {
                const uint8_t ok[10] = {5, 0, 0, 1, 127, 0, 0, 1, 0, 0};
                send(fd, ok, sizeof(ok), MSG_NOSIGNAL);
                pump(fd, relay);
            }

            break;
        }

        case PROXY_GARBAGE: {
            memset(buffer, 0x7e, sizeof(buffer));
            send(fd, buffer, sizeof(buffer), MSG_NOSIGNAL);
            usleep(200000);
            break;
        }

        case PROXY_SILENT: {
            /* takes the connection and never answers */
            for (int i = 0; i < 100 && !proxies_stop; ++i) {
                usleep(100000);
            }

            break;
        }

        default:
            break;
    }

    if (relay >= 0) {
        close(relay);
    }

    close(fd);
    return NULL;
}

static void *proxy_listen_thread(void *arg)
{
    Proxy *proxy = (Proxy *)arg;

    while (!proxies_stop) {
        struct pollfd pfd = {proxy->listen_fd, POLLIN, 0};

        if (poll(&pfd, 1, 200) <= 0) {
            continue;
        }

        const int fd = accept(proxy->listen_fd, NULL, NULL);

        if (fd < 0) {
            continue;
        }

        ++proxy->connections;
        Proxy_Conn *conn = (Proxy_Conn *)malloc(sizeof(Proxy_Conn));
        conn->proxy = proxy;
        conn->fd = fd;
        pthread_t thread;

        if (pthread_create(&thread, NULL, proxy_conn_thread, conn) == 0) {
            pthread_detach(thread);
        } else {
            close(fd);
            free(conn);
        }
    }

    close(proxy->listen_fd);
    return NULL;
}

static Proxy proxies[PROXY_MODES];
static pthread_t proxy_threads[PROXY_MODES];

static void start_proxies(void)
{
    for (int mode = 0; mode < PROXY_MODES; ++mode) {
        Proxy *proxy = &proxies[mode];
        proxy->mode = (Proxy_Mode)mode;
        proxy->port = (uint16_t)(PROXY_PORT_BASE + mode);
        proxy->listen_fd = socket(AF_INET, SOCK_STREAM, 0);
        const int one = 1;
        setsockopt(proxy->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(proxy->port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (bind(proxy->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(proxy->listen_fd, 16) != 0) {
            printf("FAILED: can not listen on port %d: %s\n", proxy->port, strerror(errno));
            exit(2);
        }

        pthread_create(&proxy_threads[mode], NULL, proxy_listen_thread, proxy);
    }
}

static void stop_proxies(void)
{
    proxies_stop = true;

    for (int mode = 0; mode < PROXY_MODES; ++mode) {
        pthread_join(proxy_threads[mode], NULL);
    }

    /* the connection threads see the flag within 200 ms */
    usleep(500000);
}

/* ---- tox ---- */

#define NUM 3
static Tox *relay;
static Tox *toxes[NUM];
#define NUM_BAD 6
static Tox *bad[NUM_BAD];

typedef struct State {
    int messages;
    int lossless;
    int lossy;
    uint64_t received_bytes;
    bool receive_done;
    bool send_done;
    int conference_invites;
    uint8_t cookie[600];
    size_t cookie_length;
    uint32_t cookie_friend;
    int conference_messages;
    int group_invites;
    uint8_t invite[2000];
    size_t invite_length;
    uint32_t invite_friend;
    int group_messages;
    int group_private_messages;
    int group_custom_packets;
} State;

static State states[NUM];

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void iterate_all(unsigned ms)
{
    const uint64_t end = now_ms() + ms;

    do {
        tox_iterate(relay, NULL);

        for (int i = 0; i < NUM; ++i) {
            if (toxes[i] != NULL) {
                tox_iterate(toxes[i], &states[i]);
            }
        }

        for (int i = 0; i < NUM_BAD; ++i) {
            if (bad[i] != NULL) {
                tox_iterate(bad[i], NULL);
            }
        }

        usleep(2000);
    } while (now_ms() < end);
}

static bool wait_for(bool (*cond)(void), unsigned timeout_ms)
{
    const uint64_t end = now_ms() + timeout_ms;

    while (!cond()) {
        if (now_ms() > end) {
            return false;
        }

        iterate_all(10);
    }

    return true;
}

static int want_count;
static int *want_counter;
static bool cond_counter(void)
{
    return *want_counter >= want_count;
}

static bool wait_counter(int *counter, int count, unsigned timeout_ms)
{
    want_counter = counter;
    want_count = count;
    return wait_for(cond_counter, timeout_ms);
}

static void friend_request_cb(Tox *tox, const uint8_t *public_key, const uint8_t *message, size_t length, void *user_data)
{
    tox_friend_add_norequest(tox, public_key, NULL);
}

static void friend_message_cb(Tox *tox, uint32_t friend_number, Tox_Message_Type type, const uint8_t *message,
                              size_t length, void *user_data)
{
    ++((State *)user_data)->messages;
}

static void friend_lossless_packet_cb(Tox *tox, uint32_t friend_number, const uint8_t *data, size_t length,
                                      void *user_data)
{
    ++((State *)user_data)->lossless;
}

static void friend_lossy_packet_cb(Tox *tox, uint32_t friend_number, const uint8_t *data, size_t length, void *user_data)
{
    ++((State *)user_data)->lossy;
}

static void file_recv_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint32_t kind, uint64_t file_size,
                         const uint8_t *filename, size_t filename_length, void *user_data)
{
    State *state = (State *)user_data;
    state->received_bytes = 0;
    state->receive_done = false;
    tox_file_control(tox, friend_number, file_number, TOX_FILE_CONTROL_RESUME, NULL);
}

static void file_recv_chunk_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint64_t position,
                               const uint8_t *data, size_t length, void *user_data)
{
    State *state = (State *)user_data;

    if (length == 0) {
        state->receive_done = true;
        return;
    }

    state->received_bytes += length;
}

static void file_chunk_request_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint64_t position,
                                  size_t length, void *user_data)
{
    State *state = (State *)user_data;
    static uint8_t data[4096];

    if (length == 0) {
        state->send_done = true;
        return;
    }

    memset(data, (int)(position & 0xff), sizeof(data));
    tox_file_send_chunk(tox, friend_number, file_number, position, data, length, NULL);
}

static void conference_invite_cb(Tox *tox, uint32_t friend_number, Tox_Conference_Type type, const uint8_t *cookie,
                                 size_t length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->conference_invites;
    state->cookie_friend = friend_number;
    state->cookie_length = length < sizeof(state->cookie) ? length : sizeof(state->cookie);
    memcpy(state->cookie, cookie, state->cookie_length);
}

static void conference_message_cb(Tox *tox, uint32_t conference_number, uint32_t peer_number, Tox_Message_Type type,
                                  const uint8_t *message, size_t length, void *user_data)
{
    ++((State *)user_data)->conference_messages;
}

static void group_invite_cb(Tox *tox, uint32_t friend_number, const uint8_t *invite_data, size_t length,
                            const uint8_t *group_name, size_t group_name_length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->group_invites;
    state->invite_friend = friend_number;
    state->invite_length = length < sizeof(state->invite) ? length : sizeof(state->invite);
    memcpy(state->invite, invite_data, state->invite_length);
}

static void group_message_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Message_Type type,
                             const uint8_t *message, size_t length, uint32_t message_id, void *user_data)
{
    ++((State *)user_data)->group_messages;
}

static void group_private_message_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, Tox_Message_Type type,
                                     const uint8_t *message, size_t length, uint32_t message_id, void *user_data)
{
    ++((State *)user_data)->group_private_messages;
}

static void group_custom_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id, const uint8_t *data,
                                   size_t length, void *user_data)
{
    ++((State *)user_data)->group_custom_packets;
}

/* a Tox without UDP, with a proxy or without one */
static Tox *new_tcp_tox(Tox_Proxy_Type proxy_type, uint16_t proxy_port)
{
    struct Tox_Options *options = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_udp_enabled(options, false);

    if (proxy_type != TOX_PROXY_TYPE_NONE) {
        tox_options_set_proxy_type(options, proxy_type);
        tox_options_set_proxy_host(options, "127.0.0.1");
        tox_options_set_proxy_port(options, proxy_port);
    }

    Tox_Err_New error;
    Tox *tox = tox_new(options, &error);
    tox_options_free(options);

    if (tox == NULL) {
        printf("FAILED: can not make a tox without UDP (error %d)\n", (int)error);
        exit(2);
    }

    uint8_t relay_key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_dht_id(relay, relay_key);
    CHECK(tox_add_tcp_relay(tox, "127.0.0.1", RELAY_TCP_PORT, relay_key, NULL));
    CHECK(tox_bootstrap(tox, "127.0.0.1", RELAY_UDP_PORT, relay_key, NULL));
    tox_callback_friend_request(tox, friend_request_cb);
    tox_callback_friend_message(tox, friend_message_cb);
    tox_callback_friend_lossless_packet(tox, friend_lossless_packet_cb);
    tox_callback_friend_lossy_packet(tox, friend_lossy_packet_cb);
    tox_callback_file_recv(tox, file_recv_cb);
    tox_callback_file_recv_chunk(tox, file_recv_chunk_cb);
    tox_callback_file_chunk_request(tox, file_chunk_request_cb);
    tox_callback_conference_invite(tox, conference_invite_cb);
    tox_callback_conference_message(tox, conference_message_cb);
    tox_callback_group_invite(tox, group_invite_cb);
    tox_callback_group_message(tox, group_message_cb);
    tox_callback_group_private_message(tox, group_private_message_cb);
    tox_callback_group_custom_packet(tox, group_custom_packet_cb);
    return tox;
}

static uint32_t friend_of(int who, int whom)
{
    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[whom], key);
    return tox_friend_by_public_key(toxes[who], key, NULL);
}

static bool all_connected(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_self_get_connection_status(toxes[i]) != TOX_CONNECTION_TCP) {
            return false;
        }

        for (uint32_t f = 0; f < NUM - 1; ++f) {
            if (tox_friend_get_connection_status(toxes[i], f, NULL) == TOX_CONNECTION_NONE) {
                return false;
            }
        }
    }

    return true;
}

static void setup(void)
{
    printf("TEST a relay, three instances without UDP (direct, HTTP proxy, SOCKS5 proxy)\n");
    struct Tox_Options *options = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_start_port(options, RELAY_UDP_PORT);
    tox_options_set_end_port(options, RELAY_UDP_PORT);
    tox_options_set_tcp_port(options, RELAY_TCP_PORT);
    relay = tox_new(options, NULL);
    tox_options_free(options);

    if (relay == NULL) {
        printf("FAILED: can not make the relay\n");
        exit(2);
    }

    CHECK(tox_self_get_tcp_port(relay, NULL) == RELAY_TCP_PORT);
    start_proxies();

    toxes[0] = new_tcp_tox(TOX_PROXY_TYPE_NONE, 0);
    toxes[1] = new_tcp_tox(TOX_PROXY_TYPE_HTTP, PROXY_PORT_BASE + PROXY_HTTP_OK);
    toxes[2] = new_tcp_tox(TOX_PROXY_TYPE_SOCKS5, PROXY_PORT_BASE + PROXY_SOCKS5_OK);

    /* proxies that do not work: these instances just never get online */
    bad[0] = new_tcp_tox(TOX_PROXY_TYPE_HTTP, PROXY_PORT_BASE + PROXY_HTTP_REFUSE);
    bad[1] = new_tcp_tox(TOX_PROXY_TYPE_SOCKS5, PROXY_PORT_BASE + PROXY_SOCKS5_REFUSE_METHOD);
    bad[2] = new_tcp_tox(TOX_PROXY_TYPE_SOCKS5, PROXY_PORT_BASE + PROXY_SOCKS5_REFUSE_CONNECT);
    bad[3] = new_tcp_tox(TOX_PROXY_TYPE_HTTP, PROXY_PORT_BASE + PROXY_CLOSE);
    bad[4] = new_tcp_tox(TOX_PROXY_TYPE_SOCKS5, PROXY_PORT_BASE + PROXY_GARBAGE);
    bad[5] = new_tcp_tox(TOX_PROXY_TYPE_HTTP, PROXY_PORT_BASE + PROXY_SILENT);

    uint8_t address[TOX_ADDRESS_SIZE];

    for (int i = 0; i < NUM; ++i) {
        for (int k = i + 1; k < NUM; ++k) {
            tox_self_get_address(toxes[k], address);
            CHECK(tox_friend_add(toxes[i], address, (const uint8_t *)"be my friend", 12, NULL) != UINT32_MAX);
        }
    }

    CHECK(wait_for(all_connected, 240000));

    for (int i = 0; i < NUM; ++i) {
        for (uint32_t f = 0; f < NUM - 1; ++f) {
            CHECK(tox_friend_get_connection_status(toxes[i], f, NULL) == TOX_CONNECTION_TCP);
        }
    }

    CHECK(proxies[PROXY_HTTP_OK].connections > 0);
    CHECK(proxies[PROXY_SOCKS5_OK].connections > 0);
    Tox_Err_Get_Port port_error;
    CHECK(tox_self_get_udp_port(toxes[0], &port_error) == 0 && port_error == TOX_ERR_GET_PORT_NOT_BOUND);
}

static bool cond_file_done(void)
{
    return states[1].receive_done && states[0].send_done;
}

static void test_friends_over_tcp(void)
{
    printf("TEST messages, packets and a file over TCP\n");
    static uint8_t big[TOX_MAX_MESSAGE_LENGTH];
    uint8_t packet[TOX_MAX_CUSTOM_PACKET_SIZE];
    memset(big, 'x', sizeof(big));
    memset(packet, 1, sizeof(packet));

    /* every pair, in both directions */
    for (int i = 0; i < NUM; ++i) {
        for (int k = 0; k < NUM; ++k) {
            if (i == k) {
                continue;
            }

            const int before = states[k].messages;
            tox_friend_send_message(toxes[i], friend_of(i, k), TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"hello", 5, NULL);
            tox_friend_send_message(toxes[i], friend_of(i, k), TOX_MESSAGE_TYPE_NORMAL, big, sizeof(big), NULL);
            CHECK(wait_counter(&states[k].messages, before + 2, 60000));
        }
    }

    int before = states[1].lossless;
    const int before_lossy = states[1].lossy;
    packet[0] = 170;
    CHECK(tox_friend_send_lossless_packet(toxes[0], friend_of(0, 1), packet, sizeof(packet), NULL));
    packet[0] = 200;

    for (int i = 0; i < 20; ++i) {
        tox_friend_send_lossy_packet(toxes[0], friend_of(0, 1), packet, sizeof(packet), NULL);
        iterate_all(20);
    }

    CHECK(wait_counter(&states[1].lossless, before + 1, 60000));
    CHECK(wait_counter(&states[1].lossy, before_lossy + 1, 60000));

    states[0].send_done = false;
    states[1].receive_done = false;
    CHECK(tox_file_send(toxes[0], friend_of(0, 1), TOX_FILE_KIND_DATA, 400000, NULL, (const uint8_t *)"tcp.bin", 7,
                        NULL) != UINT32_MAX);
    CHECK(wait_for(cond_file_done, 240000));
    CHECK(states[1].received_bytes == 400000);

    static char report[20000];
    tox_get_all_tcp_relays(toxes[0], report);
    CHECK(strlen(report) > 0);
    tox_get_all_udp_connections(toxes[0], report);
    tox_self_get_network_health(toxes[0]);
    uint8_t ip_str[500];
    tox_friend_get_connection_ip(toxes[0], friend_of(0, 1), ip_str);

    for (int type = 0; type < 4; ++type) {
        for (int direction = 0; direction < 2; ++direction) {
            tox_netprof_get_packet_total_count(toxes[0], (Tox_Netprof_Packet_Type)type, (Tox_Netprof_Direction)direction);
            tox_netprof_get_packet_total_bytes(toxes[0], (Tox_Netprof_Packet_Type)type, (Tox_Netprof_Direction)direction);
            tox_netprof_get_packet_total_count(relay, (Tox_Netprof_Packet_Type)type, (Tox_Netprof_Direction)direction);
            tox_netprof_get_packet_total_bytes(relay, (Tox_Netprof_Packet_Type)type, (Tox_Netprof_Direction)direction);

            for (int id = 0; id < 256; ++id) {
                tox_netprof_get_packet_id_count(toxes[0], (Tox_Netprof_Packet_Type)type, (uint8_t)id,
                                                (Tox_Netprof_Direction)direction);
                tox_netprof_get_packet_id_bytes(relay, (Tox_Netprof_Packet_Type)type, (uint8_t)id,
                                                (Tox_Netprof_Direction)direction);
            }
        }
    }

    CHECK(tox_netprof_get_packet_total_count(toxes[0], TOX_NETPROF_PACKET_TYPE_TCP_CLIENT, TOX_NETPROF_DIRECTION_SENT) > 0);
    CHECK(tox_netprof_get_packet_total_count(relay, TOX_NETPROF_PACKET_TYPE_TCP_SERVER, TOX_NETPROF_DIRECTION_RECV) > 0);
}

static uint32_t conferences[NUM];

static bool cond_conference_three(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_conference_peer_count(toxes[i], conferences[i], NULL) != 3) {
            return false;
        }
    }

    return true;
}

static void test_conference_over_tcp(void)
{
    printf("TEST a conference over TCP\n");
    conferences[0] = tox_conference_new(toxes[0], NULL);
    CHECK(conferences[0] != UINT32_MAX);

    for (int i = 1; i < NUM; ++i) {
        const int before = states[i].conference_invites;
        CHECK(tox_conference_invite(toxes[0], friend_of(0, i), conferences[0], NULL));
        CHECK(wait_counter(&states[i].conference_invites, before + 1, 60000));
        conferences[i] = tox_conference_join(toxes[i], states[i].cookie_friend, states[i].cookie,
                                             states[i].cookie_length, NULL);
        CHECK(conferences[i] != UINT32_MAX);
        iterate_all(1000);
    }

    CHECK(wait_for(cond_conference_three, 120000));
    const int before1 = states[1].conference_messages;
    const int before2 = states[2].conference_messages;
    CHECK(tox_conference_send_message(toxes[0], conferences[0], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"over tcp", 8,
                                      NULL));
    CHECK(wait_counter(&states[1].conference_messages, before1 + 1, 60000));
    CHECK(wait_counter(&states[2].conference_messages, before2 + 1, 60000));
}

static uint32_t groups[NUM];

static uint32_t peer_of(int who, int whom)
{
    uint8_t key[TOX_GROUP_PEER_PUBLIC_KEY_SIZE];

    if (!tox_group_self_get_public_key(toxes[whom], groups[whom], key, NULL)) {
        return UINT32_MAX;
    }

    return tox_group_peer_by_public_key(toxes[who], groups[who], key, NULL);
}

static bool cond_group_three(void)
{
    for (int i = 0; i < NUM; ++i) {
        for (int k = 0; k < NUM; ++k) {
            if (i != k && peer_of(i, k) == UINT32_MAX) {
                return false;
            }
        }
    }

    return true;
}

static void test_group_over_tcp(void)
{
    printf("TEST an NGC group over TCP\n");
    static uint8_t data[1000];
    memset(data, 3, sizeof(data));
    groups[0] = tox_group_new(toxes[0], TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"tcp group", 9,
                              (const uint8_t *)"Alice", 5, NULL);
    CHECK(groups[0] != UINT32_MAX);
    static const char *names[NUM] = {"Alice", "Bob", "Carol"};

    for (int i = 1; i < NUM; ++i) {
        const int before = states[i].group_invites;
        CHECK(tox_group_invite_friend(toxes[0], groups[0], friend_of(0, i), NULL));
        CHECK(wait_counter(&states[i].group_invites, before + 1, 60000));
        groups[i] = tox_group_invite_accept(toxes[i], states[i].invite_friend, states[i].invite, states[i].invite_length,
                                            (const uint8_t *)names[i], strlen(names[i]), NULL, 0, NULL);
        CHECK(groups[i] != UINT32_MAX);
        iterate_all(2000);
    }

    CHECK(wait_for(cond_group_three, 240000));

    /* send until everybody hears us (a new peer misses the first seconds) */
    const uint64_t end = now_ms() + 120000;

    while ((states[1].group_messages == 0 || states[2].group_messages == 0) && now_ms() < end) {
        tox_group_send_message(toxes[0], groups[0], TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"over tcp", 8, NULL, NULL);
        iterate_all(500);
    }

    CHECK(states[1].group_messages > 0 && states[2].group_messages > 0);
    /* the two that were invited need their own connection to each other first */
    int before = states[2].group_private_messages;
    const uint64_t private_end = now_ms() + 120000;

    while (states[2].group_private_messages == before && now_ms() < private_end) {
        tox_group_send_private_message(toxes[1], groups[1], peer_of(1, 2), TOX_MESSAGE_TYPE_NORMAL,
                                       (const uint8_t *)"psst", 4, NULL);
        iterate_all(500);
    }

    CHECK(states[2].group_private_messages > before);
    before = states[1].group_custom_packets;
    CHECK(tox_group_send_custom_packet(toxes[0], groups[0], true, data, sizeof(data), NULL));
    tox_group_send_custom_packet(toxes[0], groups[0], false, data, sizeof(data), NULL);
    CHECK(wait_counter(&states[1].group_custom_packets, before + 1, 60000));
    uint8_t ip_str[500];
    tox_group_get_peer_connection_ip(toxes[0], groups[0], peer_of(0, 1), ip_str);
    CHECK(tox_group_peer_get_connection_status(toxes[0], groups[0], peer_of(0, 1), NULL) == TOX_CONNECTION_TCP);
    tox_group_get_health(toxes[0]);

    /* topic and a role change, so that the shared state travels over TCP too */
    CHECK(tox_group_set_topic(toxes[0], groups[0], (const uint8_t *)"tcp topic", 9, NULL));
    CHECK(tox_group_mod_set_role(toxes[0], groups[0], peer_of(0, 1), TOX_GROUP_ROLE_MODERATOR, NULL));
    iterate_all(3000);
    CHECK(tox_group_get_topic_size(toxes[2], groups[2], NULL) == 9);
    CHECK(tox_group_leave(toxes[2], groups[2], (const uint8_t *)"bye", 3, NULL));
    iterate_all(2000);
}

static bool cond_all_offline(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_self_get_connection_status(toxes[i]) != TOX_CONNECTION_NONE
                || tox_friend_get_connection_status(toxes[i], 0, NULL) != TOX_CONNECTION_NONE
                || tox_friend_get_connection_status(toxes[i], 1, NULL) != TOX_CONNECTION_NONE) {
            return false;
        }
    }

    return true;
}

/* The only relay goes away: everybody has to notice that. */
static void test_relay_goes_away(void)
{
    printf("TEST the relay goes away\n");
    tox_kill(relay);
    const uint64_t end = now_ms() + 180000;

    while (!cond_all_offline() && now_ms() < end) {
        for (int i = 0; i < NUM; ++i) {
            tox_iterate(toxes[i], &states[i]);
        }

        usleep(5000);
    }

    CHECK(cond_all_offline());
    CHECK(!tox_friend_send_lossless_packet(toxes[0], friend_of(0, 1), (const uint8_t *)"\xaa\x01", 2, NULL));
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);

    setup();

    if (checks_failed == 0) {
        test_friends_over_tcp();
        test_conference_over_tcp();
        test_group_over_tcp();
    }

    printf("    proxy connections: HTTP %d, SOCKS5 %d, refusing %d %d %d, closing %d, garbage %d, silent %d\n",
           proxies[PROXY_HTTP_OK].connections, proxies[PROXY_SOCKS5_OK].connections,
           proxies[PROXY_HTTP_REFUSE].connections, proxies[PROXY_SOCKS5_REFUSE_METHOD].connections,
           proxies[PROXY_SOCKS5_REFUSE_CONNECT].connections, proxies[PROXY_CLOSE].connections,
           proxies[PROXY_GARBAGE].connections, proxies[PROXY_SILENT].connections);
    CHECK(proxies[PROXY_HTTP_REFUSE].connections > 0);
    CHECK(proxies[PROXY_SOCKS5_REFUSE_METHOD].connections > 0);
    CHECK(proxies[PROXY_SOCKS5_REFUSE_CONNECT].connections > 0);
    CHECK(proxies[PROXY_CLOSE].connections > 0);
    CHECK(proxies[PROXY_GARBAGE].connections > 0);
    CHECK(proxies[PROXY_SILENT].connections > 0);

    for (int i = 0; i < NUM_BAD; ++i) {
        CHECK(tox_self_get_connection_status(bad[i]) == TOX_CONNECTION_NONE);
        tox_kill(bad[i]);
    }

    test_relay_goes_away();

    for (int i = 0; i < NUM; ++i) {
        tox_kill(toxes[i]);
    }

    stop_proxies();

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
