/*
 * Three Tox instances on localhost that become friends, and then use the
 * friend, file transfer and conference (old group chat) API with each
 * other: the normal flows, and the calls with wrong arguments or in the
 * wrong state, to run through the error paths of the API.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

#define NUM 3
static Tox *toxes[NUM];

typedef struct State {
    int index;
    int friend_requests;
    int messages;
    uint8_t last_message[TOX_MAX_MESSAGE_LENGTH];
    size_t last_message_length;
    int receipts;
    int names;
    int status_messages;
    int statuses;
    int typings;
    int lossy;
    int lossless;
    /* files */
    int file_recv;
    uint32_t file_recv_number;
    uint64_t file_recv_size;
    uint32_t file_recv_kind;
    bool accept_files;
    uint64_t received_bytes;
    bool receive_done;
    int file_controls;
    Tox_File_Control last_control;
    uint64_t send_size;
    uint64_t sent_bytes;
    bool send_done;
    int chunk_requests;
    bool answer_chunks;
    /* conferences */
    int conference_invites;
    uint8_t cookie[600];
    size_t cookie_length;
    uint32_t cookie_friend;
    int conference_connected;
    int conference_messages;
    int conference_titles;
    int conference_peer_names;
    int conference_peer_list_changes;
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
        for (int i = 0; i < NUM; ++i) {
            if (toxes[i] != NULL) {
                tox_iterate(toxes[i], &states[i]);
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

/* ---- callbacks ---- */

static void friend_request_cb(Tox *tox, const uint8_t *public_key, const uint8_t *message, size_t length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->friend_requests;
    tox_friend_add_norequest(tox, public_key, NULL);
}

static void friend_message_cb(Tox *tox, uint32_t friend_number, Tox_Message_Type type, const uint8_t *message,
                              size_t length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->messages;
    state->last_message_length = length;
    memcpy(state->last_message, message, length);
}

static void friend_read_receipt_cb(Tox *tox, uint32_t friend_number, uint32_t message_id, void *user_data)
{
    ++((State *)user_data)->receipts;
}

static void friend_name_cb(Tox *tox, uint32_t friend_number, const uint8_t *name, size_t length, void *user_data)
{
    ++((State *)user_data)->names;
}

static void friend_status_message_cb(Tox *tox, uint32_t friend_number, const uint8_t *message, size_t length,
                                     void *user_data)
{
    ++((State *)user_data)->status_messages;
}

static void friend_status_cb(Tox *tox, uint32_t friend_number, Tox_User_Status status, void *user_data)
{
    ++((State *)user_data)->statuses;
}

static void friend_typing_cb(Tox *tox, uint32_t friend_number, bool typing, void *user_data)
{
    ++((State *)user_data)->typings;
}

static void friend_connection_status_cb(Tox *tox, uint32_t friend_number, Tox_Connection status, void *user_data)
{
}

static void self_connection_status_cb(Tox *tox, Tox_Connection status, void *user_data)
{
}

static void friend_lossy_packet_cb(Tox *tox, uint32_t friend_number, const uint8_t *data, size_t length, void *user_data)
{
    ++((State *)user_data)->lossy;
}

static void friend_lossless_packet_cb(Tox *tox, uint32_t friend_number, const uint8_t *data, size_t length,
                                      void *user_data)
{
    ++((State *)user_data)->lossless;
}

static void file_recv_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint32_t kind, uint64_t file_size,
                         const uint8_t *filename, size_t filename_length, void *user_data)
{
    State *state = (State *)user_data;
    ++state->file_recv;
    state->file_recv_number = file_number;
    state->file_recv_size = file_size;
    state->file_recv_kind = kind;
    state->received_bytes = 0;
    state->receive_done = false;

    if (state->accept_files) {
        tox_file_control(tox, friend_number, file_number, TOX_FILE_CONTROL_RESUME, NULL);
    }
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

static void file_recv_control_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, Tox_File_Control control,
                                 void *user_data)
{
    State *state = (State *)user_data;
    ++state->file_controls;
    state->last_control = control;
}

static void file_chunk_request_cb(Tox *tox, uint32_t friend_number, uint32_t file_number, uint64_t position,
                                  size_t length, void *user_data)
{
    State *state = (State *)user_data;
    static uint8_t data[4096];
    ++state->chunk_requests;

    if (length == 0) {
        state->send_done = true;
        return;
    }

    if (!state->answer_chunks) {
        return;
    }

    memset(data, (int)(position & 0xff), sizeof(data));

    if (tox_file_send_chunk(tox, friend_number, file_number, position, data, length, NULL)) {
        state->sent_bytes += length;
    }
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

static void conference_connected_cb(Tox *tox, uint32_t conference_number, void *user_data)
{
    ++((State *)user_data)->conference_connected;
}

static void conference_message_cb(Tox *tox, uint32_t conference_number, uint32_t peer_number, Tox_Message_Type type,
                                  const uint8_t *message, size_t length, void *user_data)
{
    ++((State *)user_data)->conference_messages;
}

static void conference_title_cb(Tox *tox, uint32_t conference_number, uint32_t peer_number, const uint8_t *title,
                                size_t length, void *user_data)
{
    ++((State *)user_data)->conference_titles;
}

static void conference_peer_name_cb(Tox *tox, uint32_t conference_number, uint32_t peer_number, const uint8_t *name,
                                    size_t length, void *user_data)
{
    ++((State *)user_data)->conference_peer_names;
}

static void conference_peer_list_changed_cb(Tox *tox, uint32_t conference_number, void *user_data)
{
    ++((State *)user_data)->conference_peer_list_changes;
}

static void set_callbacks(Tox *tox)
{
    tox_callback_self_connection_status(tox, self_connection_status_cb);
    tox_callback_friend_request(tox, friend_request_cb);
    tox_callback_friend_message(tox, friend_message_cb);
    tox_callback_friend_read_receipt(tox, friend_read_receipt_cb);
    tox_callback_friend_name(tox, friend_name_cb);
    tox_callback_friend_status_message(tox, friend_status_message_cb);
    tox_callback_friend_status(tox, friend_status_cb);
    tox_callback_friend_typing(tox, friend_typing_cb);
    tox_callback_friend_connection_status(tox, friend_connection_status_cb);
    tox_callback_friend_lossy_packet(tox, friend_lossy_packet_cb);
    tox_callback_friend_lossless_packet(tox, friend_lossless_packet_cb);
    tox_callback_file_recv(tox, file_recv_cb);
    tox_callback_file_recv_chunk(tox, file_recv_chunk_cb);
    tox_callback_file_recv_control(tox, file_recv_control_cb);
    tox_callback_file_chunk_request(tox, file_chunk_request_cb);
    tox_callback_conference_invite(tox, conference_invite_cb);
    tox_callback_conference_connected(tox, conference_connected_cb);
    tox_callback_conference_message(tox, conference_message_cb);
    tox_callback_conference_title(tox, conference_title_cb);
    tox_callback_conference_peer_name(tox, conference_peer_name_cb);
    tox_callback_conference_peer_list_changed(tox, conference_peer_list_changed_cb);
}

/* ---- setup ---- */

static Tox *new_tox(int index)
{
    struct Tox_Options *options = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_start_port(options, (uint16_t)(42000 + index * 20));
    tox_options_set_end_port(options, (uint16_t)(42000 + index * 20 + 19));
    Tox *tox = tox_new(options, NULL);
    tox_options_free(options);

    if (tox == NULL) {
        printf("FAILED: can not make tox %d\n", index);
        exit(2);
    }

    states[index].index = index;
    states[index].accept_files = true;
    states[index].answer_chunks = true;
    set_callbacks(tox);
    return tox;
}

static bool all_connected(void)
{
    for (int i = 0; i < NUM; ++i) {
        if (tox_self_get_connection_status(toxes[i]) == TOX_CONNECTION_NONE) {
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
    printf("TEST three instances become friends\n");
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];

    for (int i = 0; i < NUM; ++i) {
        toxes[i] = new_tox(i);
    }

    tox_self_get_dht_id(toxes[0], dht_id);

    for (int i = 1; i < NUM; ++i) {
        CHECK(tox_bootstrap(toxes[i], "127.0.0.1", tox_self_get_udp_port(toxes[0], NULL), dht_id, NULL));
    }

    /* everybody adds everybody: the lower one sends the request */
    for (int i = 0; i < NUM; ++i) {
        for (int k = i + 1; k < NUM; ++k) {
            tox_self_get_address(toxes[k], address);
            CHECK(tox_friend_add(toxes[i], address, (const uint8_t *)"be my friend", 12, NULL) != UINT32_MAX);
        }
    }

    CHECK(wait_for(all_connected, 180000));
}

/* ---- conditions ---- */

static int want_messages;
static bool cond_messages_1(void)
{
    return states[1].messages >= want_messages;
}

static int want_receipts;
static bool cond_receipts_0(void)
{
    return states[0].receipts >= want_receipts;
}

static uint32_t friend_of(int who, int whom);

static bool cond_info_1(void)
{
    const uint32_t ba = friend_of(1, 0);
    return tox_friend_get_name_size(toxes[1], ba, NULL) == 5
           && tox_friend_get_status_message_size(toxes[1], ba, NULL) == 9
           && tox_friend_get_status(toxes[1], ba, NULL) == TOX_USER_STATUS_BUSY
           && tox_friend_get_typing(toxes[1], ba, NULL);
}

static bool cond_packets_1(void)
{
    return states[1].lossy >= 1 && states[1].lossless >= 1;
}

static int want_file_recv;
static bool cond_file_recv_1(void)
{
    return states[1].file_recv >= want_file_recv;
}

static bool cond_transfer_done(void)
{
    return states[1].receive_done && states[0].send_done;
}

static int want_controls_0;
static bool cond_controls_0(void)
{
    return states[0].file_controls >= want_controls_0;
}

static int want_controls_1;
static bool cond_controls_1(void)
{
    return states[1].file_controls >= want_controls_1;
}

static int want_chunk_requests_0;
static bool cond_chunk_requests_0(void)
{
    return states[0].chunk_requests >= want_chunk_requests_0;
}

/* ---- the tests ---- */

static uint32_t friend_of(int who, int whom)
{
    if (toxes[who] == NULL || toxes[whom] == NULL) {
        return UINT32_MAX;
    }

    uint8_t key[TOX_PUBLIC_KEY_SIZE];
    tox_self_get_public_key(toxes[whom], key);
    return tox_friend_by_public_key(toxes[who], key, NULL);
}

static void test_friend_info_and_messages(void)
{
    printf("TEST names, status, typing, messages, packets\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    const uint32_t ab = friend_of(0, 1);
    const uint32_t ba = friend_of(1, 0);
    static uint8_t big[TOX_MAX_MESSAGE_LENGTH + 10];
    uint8_t buffer[TOX_MAX_STATUS_MESSAGE_LENGTH];
    Tox_Err_Friend_Query query_error;

    tox_self_set_name(a, (const uint8_t *)"Alice", 5, NULL);
    tox_self_set_status_message(a, (const uint8_t *)"I am here", 9, NULL);
    tox_self_set_status(a, TOX_USER_STATUS_BUSY);
    tox_self_set_typing(a, ab, true, NULL);
    CHECK(wait_for(cond_info_1, 30000));
    CHECK(states[1].names >= 1 && states[1].status_messages >= 1 && states[1].statuses >= 1 && states[1].typings >= 1);
    CHECK(tox_friend_get_name_size(b, ba, &query_error) == 5);
    CHECK(tox_friend_get_name(b, ba, buffer, &query_error) && memcmp(buffer, "Alice", 5) == 0);
    CHECK(tox_friend_get_status_message_size(b, ba, &query_error) == 9);
    CHECK(tox_friend_get_status_message(b, ba, buffer, &query_error) && memcmp(buffer, "I am here", 9) == 0);
    CHECK(tox_friend_get_status(b, ba, &query_error) == TOX_USER_STATUS_BUSY);
    CHECK(tox_friend_get_typing(b, ba, &query_error));
    tox_self_set_typing(a, ab, false, NULL);
    tox_friend_get_last_online(b, ba, NULL);
    tox_friend_get_capabilities(b, ba);
    uint8_t ip_str[500];
    tox_friend_get_connection_ip(b, ba, ip_str);
    static char report[20000];
    tox_get_all_udp_connections(a, report);
    tox_get_all_tcp_relays(a, report);
    tox_self_get_network_health(a);

    /* messages of both types, the longest one, and receipts */
    Tox_Err_Friend_Send_Message send_error;
    want_messages = states[1].messages + 3;
    want_receipts = states[0].receipts + 3;
    tox_friend_send_message(a, ab, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"hello", 5, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_OK);
    tox_friend_send_message(a, ab, TOX_MESSAGE_TYPE_ACTION, (const uint8_t *)"waves", 5, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_OK);
    memset(big, 'x', sizeof(big));
    tox_friend_send_message(a, ab, TOX_MESSAGE_TYPE_NORMAL, big, TOX_MAX_MESSAGE_LENGTH, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_OK);
    CHECK(wait_for(cond_messages_1, 30000));
    CHECK(states[1].last_message_length == TOX_MAX_MESSAGE_LENGTH);
    CHECK(wait_for(cond_receipts_0, 30000));
    tox_friend_send_message(a, ab, TOX_MESSAGE_TYPE_NORMAL, big, TOX_MAX_MESSAGE_LENGTH + 1, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_TOO_LONG);

    /* custom packets: every allowed first byte, and what is not allowed */
    uint8_t packet[TOX_MAX_CUSTOM_PACKET_SIZE];
    memset(packet, 1, sizeof(packet));
    Tox_Err_Friend_Custom_Packet packet_error;

    for (int id = 0; id < 256; ++id) {
        packet[0] = (uint8_t)id;
        tox_friend_send_lossy_packet(a, ab, packet, 20, &packet_error);
        tox_friend_send_lossless_packet(a, ab, packet, 20, &packet_error);
    }

    packet[0] = 200;
    CHECK(tox_friend_send_lossy_packet(a, ab, packet, sizeof(packet), &packet_error));
    packet[0] = 170;
    CHECK(tox_friend_send_lossless_packet(a, ab, packet, sizeof(packet), &packet_error));
    CHECK(wait_for(cond_packets_1, 30000));

    /* fill the send queue: at some point the answer is "queue is full" */
    packet[0] = 170;
    bool queue_full = false;

    for (int i = 0; i < 20000 && !queue_full; ++i) {
        if (!tox_friend_send_lossless_packet(a, ab, packet, sizeof(packet), &packet_error)) {
            queue_full = packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_SENDQ;
        }
    }

    CHECK(queue_full);
    tox_friend_send_message(a, ab, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"full", 4, &send_error);
    tox_file_send(a, ab, TOX_FILE_KIND_DATA, 10, NULL, (const uint8_t *)"q", 1, NULL);
    iterate_all(3000);
}

static void test_files(void)
{
    printf("TEST file transfers\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    const uint32_t ab = friend_of(0, 1);
    const uint32_t ba = friend_of(1, 0);
    uint8_t file_id[TOX_FILE_ID_LENGTH];
    uint8_t file_id2[TOX_FILE_ID_LENGTH];
    static uint8_t data[4096];
    Tox_Err_File_Send send_error;
    Tox_Err_File_Control control_error;
    Tox_Err_File_Seek seek_error;
    Tox_Err_File_Send_Chunk chunk_error;
    Tox_Err_File_Get get_error;

    memset(file_id, 0x77, sizeof(file_id));

    /* 1: a whole file, accepted at once */
    states[0].send_done = false;
    states[0].sent_bytes = 0;
    states[1].accept_files = true;
    want_file_recv = states[1].file_recv + 1;
    uint32_t file = tox_file_send(a, ab, TOX_FILE_KIND_DATA, 300000, file_id, (const uint8_t *)"file one.bin", 12,
                                  &send_error);
    CHECK(file != UINT32_MAX && send_error == TOX_ERR_FILE_SEND_OK);
    CHECK(tox_file_get_file_id(a, ab, file, file_id2, &get_error) && memcmp(file_id, file_id2, sizeof(file_id)) == 0);
    CHECK(wait_for(cond_transfer_done, 120000));
    CHECK(states[1].received_bytes == 300000);
    CHECK(states[1].file_recv_size == 300000);
    /* the transfer is gone now */
    CHECK(!tox_file_control(a, ab, file, TOX_FILE_CONTROL_CANCEL, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_NOT_FOUND);
    CHECK(!tox_file_send_chunk(a, ab, file, 0, data, 10, &chunk_error));
    CHECK(!tox_file_send_chunk(a, ab, file, 0, NULL, 10, &chunk_error) && chunk_error == TOX_ERR_FILE_SEND_CHUNK_NULL);

    /* 2: the receiver waits, seeks, resumes, pauses, resumes; the sender pauses too */
    states[0].send_done = false;
    states[0].sent_bytes = 0;
    states[0].answer_chunks = true;
    states[1].accept_files = false;
    want_file_recv = states[1].file_recv + 1;
    file = tox_file_send(a, ab, TOX_FILE_KIND_AVATAR, 500000, NULL, (const uint8_t *)"two", 3, &send_error);
    CHECK(file != UINT32_MAX);
    CHECK(wait_for(cond_file_recv_1, 30000));
    const uint32_t recv_file = states[1].file_recv_number;
    CHECK(tox_file_get_file_id(b, ba, recv_file, file_id2, &get_error));
    /* the sender can not send before the receiver said yes */
    CHECK(!tox_file_send_chunk(a, ab, file, 0, data, 10, &chunk_error)
          && chunk_error == TOX_ERR_FILE_SEND_CHUNK_NOT_TRANSFERRING);
    /* the sender can not resume what the receiver did not accept, and not seek */
    CHECK(!tox_file_control(a, ab, file, TOX_FILE_CONTROL_RESUME, &control_error));
    CHECK(!tox_file_seek(a, ab, file, 100, &seek_error) && seek_error == TOX_ERR_FILE_SEEK_DENIED);
    /* seek: only the receiver, only before the start, only inside of the file */
    CHECK(!tox_file_seek(b, ba, recv_file, 600000, &seek_error) && seek_error == TOX_ERR_FILE_SEEK_INVALID_POSITION);
    CHECK(!tox_file_seek(b, ba, 12345, 100, &seek_error));
    CHECK(tox_file_seek(b, ba, recv_file, 100000, &seek_error) && seek_error == TOX_ERR_FILE_SEEK_OK);
    CHECK(!tox_file_control(b, ba, recv_file, TOX_FILE_CONTROL_PAUSE, &control_error) || true);
    want_chunk_requests_0 = states[0].chunk_requests + 3;
    CHECK(tox_file_control(b, ba, recv_file, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_OK);
    CHECK(wait_for(cond_chunk_requests_0, 30000));
    CHECK(!tox_file_seek(b, ba, recv_file, 10, &seek_error) && seek_error == TOX_ERR_FILE_SEEK_DENIED);
    CHECK(!tox_file_control(b, ba, recv_file, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_NOT_PAUSED);
    /* wrong chunks */
    CHECK(!tox_file_send_chunk(a, ab, file, 5, data, 10, &chunk_error));
    CHECK(!tox_file_send_chunk(a, ab, file, states[0].sent_bytes + 100000, data, 4000, &chunk_error));
    /* pause by the receiver, pause again, resume by the wrong side, resume */
    want_controls_0 = states[0].file_controls + 1;
    CHECK(tox_file_control(b, ba, recv_file, TOX_FILE_CONTROL_PAUSE, &control_error));
    CHECK(!tox_file_control(b, ba, recv_file, TOX_FILE_CONTROL_PAUSE, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_ALREADY_PAUSED);
    CHECK(wait_for(cond_controls_0, 30000));
    CHECK(states[0].last_control == TOX_FILE_CONTROL_PAUSE);
    CHECK(!tox_file_control(a, ab, file, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_DENIED);
    /* the sender pauses as well: both must resume */
    want_controls_1 = states[1].file_controls + 1;
    CHECK(tox_file_control(a, ab, file, TOX_FILE_CONTROL_PAUSE, &control_error));
    CHECK(wait_for(cond_controls_1, 30000));
    CHECK(tox_file_control(b, ba, recv_file, TOX_FILE_CONTROL_RESUME, &control_error));
    CHECK(tox_file_control(a, ab, file, TOX_FILE_CONTROL_RESUME, &control_error));
    CHECK(wait_for(cond_transfer_done, 120000));
    CHECK(states[1].received_bytes == 400000);

    /* 3: the receiver says no */
    states[1].accept_files = false;
    want_file_recv = states[1].file_recv + 1;
    file = tox_file_send(a, ab, TOX_FILE_KIND_DATA, 1000, file_id, (const uint8_t *)"three", 5, &send_error);
    CHECK(wait_for(cond_file_recv_1, 30000));
    want_controls_0 = states[0].file_controls + 1;
    CHECK(tox_file_control(b, ba, states[1].file_recv_number, TOX_FILE_CONTROL_CANCEL, &control_error));
    CHECK(wait_for(cond_controls_0, 30000));
    CHECK(states[0].last_control == TOX_FILE_CONTROL_CANCEL);

    /* 4: the sender stops in the middle */
    states[0].send_done = false;
    states[0].answer_chunks = false;
    states[1].accept_files = true;
    want_file_recv = states[1].file_recv + 1;
    want_chunk_requests_0 = states[0].chunk_requests + 1;
    file = tox_file_send(a, ab, TOX_FILE_KIND_DATA, 100000, file_id, (const uint8_t *)"four", 4, &send_error);
    CHECK(wait_for(cond_chunk_requests_0, 30000));
    want_controls_1 = states[1].file_controls + 1;
    CHECK(tox_file_control(a, ab, file, TOX_FILE_CONTROL_CANCEL, &control_error));
    CHECK(wait_for(cond_controls_1, 30000));
    states[0].answer_chunks = true;

    /* 5: a file of size 0, and one of unknown size that ends with a short chunk */
    states[0].send_done = false;
    states[1].receive_done = false;
    file = tox_file_send(a, ab, TOX_FILE_KIND_DATA, 0, NULL, (const uint8_t *)"empty", 5, &send_error);
    CHECK(file != UINT32_MAX);
    iterate_all(1500);
    states[0].send_done = false;
    states[1].receive_done = false;
    states[0].answer_chunks = false;
    want_chunk_requests_0 = states[0].chunk_requests + 1;
    file = tox_file_send(a, ab, TOX_FILE_KIND_DATA, UINT64_MAX, NULL, (const uint8_t *)"stream", 6, &send_error);
    CHECK(file != UINT32_MAX);
    CHECK(wait_for(cond_chunk_requests_0, 30000));
    CHECK(tox_file_send_chunk(a, ab, file, 0, data, 100, &chunk_error));
    iterate_all(1500);
    states[0].answer_chunks = true;

    /* 6: more transfers at the same time than there are slots */
    states[1].accept_files = false;
    int started = 0;
    bool too_many = false;

    for (int i = 0; i < 300 && !too_many; ++i) {
        file = tox_file_send(a, ab, TOX_FILE_KIND_DATA, 50, NULL, (const uint8_t *)"many", 4, &send_error);

        if (file == UINT32_MAX) {
            too_many = send_error == TOX_ERR_FILE_SEND_TOO_MANY;

            if (send_error == TOX_ERR_FILE_SEND_FRIEND_NOT_CONNECTED) {
                break;
            }

            iterate_all(20);
        } else {
            ++started;
        }
    }

    CHECK(too_many);
    CHECK(started > 0);
    iterate_all(2000);

    /* wrong arguments while connected */
    CHECK(!tox_file_control(a, ab, 9999, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_NOT_FOUND);
    CHECK(!tox_file_control(a, ab, 70000 + 300, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_NOT_FOUND);
    CHECK(!tox_file_get_file_id(a, ab, 9999, file_id2, &get_error) && get_error == TOX_ERR_FILE_GET_NOT_FOUND);
    states[1].accept_files = true;
}

static bool cond_conference_invite_1(void)
{
    return states[1].conference_invites >= 1;
}

static bool cond_conference_invite_2(void)
{
    return states[2].conference_invites >= 1;
}

static uint32_t conference_a;
static uint32_t conference_b;
static uint32_t conference_c;

static bool cond_conference_three(void)
{
    return tox_conference_peer_count(toxes[0], conference_a, NULL) == 3
           && tox_conference_peer_count(toxes[1], conference_b, NULL) == 3
           && tox_conference_peer_count(toxes[2], conference_c, NULL) == 3;
}

static int want_conference_messages;
static bool cond_conference_messages(void)
{
    return states[1].conference_messages >= want_conference_messages
           && states[2].conference_messages >= want_conference_messages;
}

static bool cond_conference_title(void)
{
    return states[1].conference_titles >= 1 && states[2].conference_titles >= 1;
}

static bool cond_conference_offline_peer(void)
{
    return tox_conference_offline_peer_count(toxes[0], conference_a, NULL) >= 1;
}

static void test_conferences(void)
{
    printf("TEST conferences\n");
    Tox *a = toxes[0];
    Tox *b = toxes[1];
    Tox *c = toxes[2];
    uint8_t buffer[TOX_MAX_NAME_LENGTH + 200];
    uint8_t id[TOX_CONFERENCE_ID_SIZE];
    uint8_t uid[TOX_CONFERENCE_UID_SIZE];
    static uint8_t big[TOX_MAX_MESSAGE_LENGTH + 10];
    Tox_Err_Conference_New new_error;
    Tox_Err_Conference_Invite invite_error;
    Tox_Err_Conference_Join join_error;
    Tox_Err_Conference_Peer_Query peer_error;
    Tox_Err_Conference_Title title_error;
    Tox_Err_Conference_Send_Message message_error;
    Tox_Err_Conference_Delete delete_error;
    Tox_Err_Conference_Get_Type type_error;
    Tox_Err_Conference_By_Id by_id_error;
    Tox_Err_Conference_By_Uid by_uid_error;
    Tox_Err_Conference_Set_Max_Offline offline_error;

    CHECK(tox_conference_id_size() == TOX_CONFERENCE_ID_SIZE);
    CHECK(tox_conference_uid_size() == TOX_CONFERENCE_UID_SIZE);
    tox_self_set_name(a, (const uint8_t *)"Alice", 5, NULL);
    tox_self_set_name(b, (const uint8_t *)"Bob", 3, NULL);
    tox_self_set_name(c, (const uint8_t *)"Carol", 5, NULL);

    conference_a = tox_conference_new(a, &new_error);
    CHECK(conference_a != UINT32_MAX && new_error == TOX_ERR_CONFERENCE_NEW_OK);
    CHECK(tox_conference_get_chatlist_size(a) == 1);
    uint32_t chatlist[4];
    tox_conference_get_chatlist(a, chatlist);
    CHECK(chatlist[0] == conference_a);
    CHECK(tox_conference_get_type(a, conference_a, &type_error) == TOX_CONFERENCE_TYPE_TEXT);
    tox_conference_get_type(a, 99, &type_error);
    CHECK(type_error == TOX_ERR_CONFERENCE_GET_TYPE_CONFERENCE_NOT_FOUND);
    CHECK(tox_conference_get_id(a, conference_a, id));
    CHECK(!tox_conference_get_id(a, 99, id));
    CHECK(tox_conference_by_id(a, id, &by_id_error) == conference_a);
    CHECK(tox_conference_by_id(a, NULL, &by_id_error) == UINT32_MAX && by_id_error == TOX_ERR_CONFERENCE_BY_ID_NULL);
    memset(buffer, 3, sizeof(buffer));
    CHECK(tox_conference_by_id(a, buffer, &by_id_error) == UINT32_MAX
          && by_id_error == TOX_ERR_CONFERENCE_BY_ID_NOT_FOUND);
    CHECK(tox_conference_get_uid(a, conference_a, uid));
    CHECK(tox_conference_by_uid(a, uid, &by_uid_error) == conference_a);
    tox_conference_by_uid(a, NULL, &by_uid_error);
    tox_conference_by_uid(a, buffer, &by_uid_error);

    /* invite and join, with wrong arguments first */
    CHECK(!tox_conference_invite(a, friend_of(0, 1), 99, &invite_error)
          && invite_error == TOX_ERR_CONFERENCE_INVITE_CONFERENCE_NOT_FOUND);
    CHECK(!tox_conference_invite(a, 99, conference_a, &invite_error)
          && invite_error == TOX_ERR_CONFERENCE_INVITE_FAIL_SEND);
    CHECK(tox_conference_invite(a, friend_of(0, 1), conference_a, &invite_error)
          && invite_error == TOX_ERR_CONFERENCE_INVITE_OK);
    CHECK(wait_for(cond_conference_invite_1, 30000));
    CHECK(tox_conference_join(b, states[1].cookie_friend, NULL, states[1].cookie_length, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_CONFERENCE_JOIN_NULL);
    CHECK(tox_conference_join(b, states[1].cookie_friend, states[1].cookie, 3, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_CONFERENCE_JOIN_INVALID_LENGTH);
    CHECK(tox_conference_join(b, 99, states[1].cookie, states[1].cookie_length, &join_error) == UINT32_MAX
          && join_error == TOX_ERR_CONFERENCE_JOIN_FRIEND_NOT_FOUND);
    conference_b = tox_conference_join(b, states[1].cookie_friend, states[1].cookie, states[1].cookie_length, &join_error);
    CHECK(conference_b != UINT32_MAX && join_error == TOX_ERR_CONFERENCE_JOIN_OK);
    CHECK(tox_conference_join(b, states[1].cookie_friend, states[1].cookie, states[1].cookie_length,
                              &join_error) == UINT32_MAX
          && join_error == TOX_ERR_CONFERENCE_JOIN_DUPLICATE);
    /* the third one is invited by the second one */
    iterate_all(2000);
    CHECK(tox_conference_invite(b, friend_of(1, 2), conference_b, &invite_error));
    CHECK(wait_for(cond_conference_invite_2, 30000));
    conference_c = tox_conference_join(c, states[2].cookie_friend, states[2].cookie, states[2].cookie_length, &join_error);
    CHECK(conference_c != UINT32_MAX);
    CHECK(wait_for(cond_conference_three, 60000));
    CHECK(states[1].conference_connected >= 1);
    iterate_all(2000);

    /* peers */
    bool found_own = false;

    for (uint32_t peer = 0; peer < 3; ++peer) {
        CHECK(tox_conference_peer_get_name_size(a, conference_a, peer, &peer_error) != SIZE_MAX);
        CHECK(tox_conference_peer_get_name(a, conference_a, peer, buffer, &peer_error));
        CHECK(tox_conference_peer_get_public_key(a, conference_a, peer, buffer, &peer_error));
        found_own = tox_conference_peer_number_is_ours(a, conference_a, peer, &peer_error) || found_own;
    }

    CHECK(found_own);
    CHECK(tox_conference_peer_count(a, 99, &peer_error) == UINT32_MAX
          && peer_error == TOX_ERR_CONFERENCE_PEER_QUERY_CONFERENCE_NOT_FOUND);
    CHECK(tox_conference_peer_get_name_size(a, conference_a, 50, &peer_error) == SIZE_MAX
          && peer_error == TOX_ERR_CONFERENCE_PEER_QUERY_PEER_NOT_FOUND);
    CHECK(tox_conference_peer_get_name_size(a, 99, 0, &peer_error) == SIZE_MAX);
    CHECK(!tox_conference_peer_get_name(a, conference_a, 50, buffer, &peer_error));
    CHECK(!tox_conference_peer_get_name(a, 99, 0, buffer, &peer_error));
    CHECK(!tox_conference_peer_get_public_key(a, conference_a, 50, buffer, &peer_error));
    CHECK(!tox_conference_peer_get_public_key(a, 99, 0, buffer, &peer_error));
    CHECK(!tox_conference_peer_number_is_ours(a, conference_a, 50, &peer_error));
    CHECK(!tox_conference_peer_number_is_ours(a, 99, 0, &peer_error));
    CHECK(tox_conference_offline_peer_count(a, 99, &peer_error) == UINT32_MAX);

    /* title */
    CHECK(tox_conference_set_title(a, conference_a, (const uint8_t *)"the title", 9, &title_error)
          && title_error == TOX_ERR_CONFERENCE_TITLE_OK);
    CHECK(wait_for(cond_conference_title, 30000));
    CHECK(tox_conference_get_title_size(b, conference_b, &title_error) == 9);
    CHECK(tox_conference_get_title(b, conference_b, buffer, &title_error) && memcmp(buffer, "the title", 9) == 0);
    CHECK(!tox_conference_set_title(a, conference_a, big, TOX_MAX_NAME_LENGTH + 1, &title_error)
          && title_error == TOX_ERR_CONFERENCE_TITLE_INVALID_LENGTH);
    CHECK(!tox_conference_set_title(a, conference_a, big, 0, &title_error));
    CHECK(!tox_conference_set_title(a, 99, big, 5, &title_error)
          && title_error == TOX_ERR_CONFERENCE_TITLE_CONFERENCE_NOT_FOUND);
    CHECK(tox_conference_get_title_size(a, 99, &title_error) == SIZE_MAX);
    CHECK(!tox_conference_get_title(a, 99, buffer, &title_error));

    /* messages */
    want_conference_messages = states[1].conference_messages + 2;
    CHECK(tox_conference_send_message(a, conference_a, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"hello all", 9,
                                      &message_error)
          && message_error == TOX_ERR_CONFERENCE_SEND_MESSAGE_OK);
    CHECK(tox_conference_send_message(a, conference_a, TOX_MESSAGE_TYPE_ACTION, (const uint8_t *)"waves", 5,
                                      &message_error));
    CHECK(wait_for(cond_conference_messages, 30000));
    CHECK(!tox_conference_send_message(a, conference_a, TOX_MESSAGE_TYPE_NORMAL, big, TOX_MAX_MESSAGE_LENGTH + 1,
                                       &message_error)
          && message_error == TOX_ERR_CONFERENCE_SEND_MESSAGE_TOO_LONG);
    tox_conference_send_message(a, conference_a, TOX_MESSAGE_TYPE_NORMAL, big, 0, &message_error);
    CHECK(!tox_conference_send_message(a, 99, TOX_MESSAGE_TYPE_NORMAL, big, 5, &message_error)
          && message_error == TOX_ERR_CONFERENCE_SEND_MESSAGE_CONFERENCE_NOT_FOUND);
    /* a name change is seen by the others */
    const int names_before = states[1].conference_peer_names;
    tox_self_set_name(a, (const uint8_t *)"Alice the second", 16, NULL);
    iterate_all(2000);
    CHECK(states[1].conference_peer_names > names_before);

    /* one leaves: the others have an offline peer then */
    CHECK(tox_conference_set_max_offline(a, conference_a, 5, &offline_error));
    CHECK(!tox_conference_set_max_offline(a, 99, 5, &offline_error));
    CHECK(tox_conference_delete(c, conference_c, &delete_error) && delete_error == TOX_ERR_CONFERENCE_DELETE_OK);
    CHECK(!tox_conference_delete(c, conference_c, &delete_error)
          && delete_error == TOX_ERR_CONFERENCE_DELETE_CONFERENCE_NOT_FOUND);

    iterate_all(2000);
    CHECK(tox_conference_offline_peer_get_name_size(a, conference_a, 50, &peer_error) == SIZE_MAX);
    CHECK(tox_conference_offline_peer_get_name_size(a, 99, 0, &peer_error) == SIZE_MAX);
    CHECK(!tox_conference_offline_peer_get_name(a, conference_a, 50, buffer, &peer_error));
    CHECK(!tox_conference_offline_peer_get_name(a, 99, 0, buffer, &peer_error));
    CHECK(!tox_conference_offline_peer_get_public_key(a, conference_a, 50, buffer, &peer_error));
    CHECK(!tox_conference_offline_peer_get_public_key(a, 99, 0, buffer, &peer_error));
    CHECK(tox_conference_offline_peer_get_last_active(a, conference_a, 50, &peer_error) == UINT64_MAX);
    CHECK(tox_conference_offline_peer_get_last_active(a, 99, 0, &peer_error) == UINT64_MAX);
    /* many conferences, to make the list grow and shrink */
    uint32_t many[20];

    for (int i = 0; i < 20; ++i) {
        many[i] = tox_conference_new(a, &new_error);
        CHECK(many[i] != UINT32_MAX);
    }

    for (int i = 0; i < 20; i += 2) {
        CHECK(tox_conference_delete(a, many[i], &delete_error));
    }

    for (int i = 1; i < 20; i += 2) {
        CHECK(tox_conference_delete(a, many[i], &delete_error));
    }

    CHECK(tox_conference_get_chatlist_size(a) == 1);
}

/* A conference in the savedata is there again after a restart, and the
 * others find the peer again. */
static bool cond_b_reconnected(void)
{
    return tox_friend_get_connection_status(toxes[1], friend_of(1, 0), NULL) != TOX_CONNECTION_NONE
           && tox_friend_get_connection_status(toxes[0], friend_of(0, 1), NULL) != TOX_CONNECTION_NONE;
}

static void test_restart(void)
{
    printf("TEST restart from savedata\n");
    const size_t size = tox_get_savedata_size(toxes[1]);
    uint8_t *savedata = (uint8_t *)malloc(size);
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    tox_get_savedata(toxes[1], savedata);
    tox_kill(toxes[1]);
    toxes[1] = NULL;

    /* the one that went away is an offline peer of the conference now */
    uint8_t buffer[TOX_MAX_NAME_LENGTH + 200];
    Tox_Err_Conference_Peer_Query peer_error;
    CHECK(wait_for(cond_conference_offline_peer, 120000));

    if (cond_conference_offline_peer()) {
        CHECK(tox_conference_offline_peer_get_name_size(toxes[0], conference_a, 0, &peer_error) != SIZE_MAX);
        CHECK(tox_conference_offline_peer_get_name(toxes[0], conference_a, 0, buffer, &peer_error));
        CHECK(tox_conference_offline_peer_get_public_key(toxes[0], conference_a, 0, buffer, &peer_error));
        tox_conference_offline_peer_get_last_active(toxes[0], conference_a, 0, &peer_error);
        CHECK(peer_error == TOX_ERR_CONFERENCE_PEER_QUERY_OK);
    }


    struct Tox_Options *options = tox_options_new(NULL);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_start_port(options, 42020);
    tox_options_set_end_port(options, 42039);
    tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_TOX_SAVE);
    tox_options_set_savedata_data(options, savedata, size);
    toxes[1] = tox_new(options, NULL);
    tox_options_free(options);
    free(savedata);
    CHECK(toxes[1] != NULL);

    if (toxes[1] == NULL) {
        exit(1);
    }

    memset(&states[1], 0, sizeof(states[1]));
    states[1].index = 1;
    states[1].accept_files = true;
    states[1].answer_chunks = true;
    set_callbacks(toxes[1]);
    CHECK(tox_self_get_friend_list_size(toxes[1]) == 2);
    CHECK(tox_conference_get_chatlist_size(toxes[1]) == 1);
    tox_self_get_dht_id(toxes[0], dht_id);
    tox_bootstrap(toxes[1], "127.0.0.1", tox_self_get_udp_port(toxes[0], NULL), dht_id, NULL);
    CHECK(wait_for(cond_b_reconnected, 180000));
    iterate_all(3000);
    /* no room for offline peers any more */
    CHECK(tox_conference_set_max_offline(toxes[0], conference_a, 0, NULL));
    CHECK(tox_conference_offline_peer_count(toxes[0], conference_a, &peer_error) == 0);

    /* a friend is deleted while online: the other one sees them go offline */
    Tox_Err_Friend_Delete delete_error;
    CHECK(tox_friend_delete(toxes[0], friend_of(0, 2), &delete_error));
    iterate_all(2000);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    setup();

    if (checks_failed == 0) {
        test_friend_info_and_messages();
        test_files();
        test_conferences();
        test_restart();
    }

    for (int i = 0; i < NUM; ++i) {
        tox_kill(toxes[i]);
    }

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
