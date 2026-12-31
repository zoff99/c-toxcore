/*
 * Calls the public API on one Tox instance that never goes online:
 * constants, options, all the ways tox_new() can fail, own data, friends
 * that are offline, file and packet functions without a connection,
 * savedata, MessageV2 helpers, network profile and toxencryptsave.
 * Most calls are made once with good and once with wrong arguments, to
 * run through the error paths of the API.
 */

#define _GNU_SOURCE

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <tox/tox.h>
#include <tox/toxencryptsave.h>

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

static int log_lines = 0;

static void log_cb(Tox *tox, Tox_Log_Level level, const char *file, uint32_t line, const char *func,
                   const char *message, void *user_data)
{
    ++log_lines;
}

static struct Tox_Options *new_options(void)
{
    Tox_Err_Options_New error;
    struct Tox_Options *options = tox_options_new(&error);
    CHECK(options != NULL && error == TOX_ERR_OPTIONS_NEW_OK);
    tox_options_set_ipv6_enabled(options, false);
    tox_options_set_local_discovery_enabled(options, false);
    tox_options_set_log_callback(options, log_cb);
    return options;
}

static void test_constants(void)
{
    printf("TEST constants\n");
    CHECK(tox_version_major() == TOX_VERSION_MAJOR);
    CHECK(tox_version_minor() == TOX_VERSION_MINOR);
    CHECK(tox_version_patch() == TOX_VERSION_PATCH);
    CHECK(tox_version_is_compatible(TOX_VERSION_MAJOR, TOX_VERSION_MINOR, TOX_VERSION_PATCH));
    CHECK(!tox_version_is_compatible(TOX_VERSION_MAJOR + 1, 0, 0));
    CHECK(!tox_version_is_compatible(TOX_VERSION_MAJOR, TOX_VERSION_MINOR + 1, 0));
    tox_version_is_compatible(TOX_VERSION_MAJOR, TOX_VERSION_MINOR, TOX_VERSION_PATCH + 1);
    tox_version_is_compatible(0, 0, 0);
    tox_version_is_compatible(0, 1, 0);
    tox_version_is_compatible(0, 2, 0);
    CHECK(tox_public_key_size() == TOX_PUBLIC_KEY_SIZE);
    CHECK(tox_secret_key_size() == TOX_SECRET_KEY_SIZE);
    CHECK(tox_nospam_size() == TOX_NOSPAM_SIZE);
    CHECK(tox_address_size() == TOX_ADDRESS_SIZE);
    CHECK(tox_max_name_length() == TOX_MAX_NAME_LENGTH);
    CHECK(tox_max_status_message_length() == TOX_MAX_STATUS_MESSAGE_LENGTH);
    CHECK(tox_max_friend_request_length() == TOX_MAX_FRIEND_REQUEST_LENGTH);
    CHECK(tox_max_message_length() == TOX_MAX_MESSAGE_LENGTH);
    CHECK(tox_max_custom_packet_size() == TOX_MAX_CUSTOM_PACKET_SIZE);
    CHECK(tox_hash_length() == TOX_HASH_LENGTH);
    CHECK(tox_file_id_length() == TOX_FILE_ID_LENGTH);
    CHECK(tox_max_filename_length() == TOX_MAX_FILENAME_LENGTH);
    CHECK(tox_max_hostname_length() == TOX_MAX_HOSTNAME_LENGTH);
    tox_self_get_capabilities();
    tox_get_estimated_cpu_cycles();
    tox_reset_estimated_cpu_cycles();

    uint8_t hash[TOX_HASH_LENGTH];
    CHECK(tox_hash(hash, (const uint8_t *)"abc", 3));
    CHECK(tox_hash(hash, NULL, 0));
    CHECK(!tox_hash(NULL, (const uint8_t *)"abc", 3));
    CHECK(!tox_hash(hash, NULL, 3));
}

static void test_options(void)
{
    printf("TEST options\n");
    struct Tox_Options *options = new_options();
    tox_options_default(options);
    tox_options_default(NULL);

    tox_options_set_ipv6_enabled(options, true);
    CHECK(tox_options_get_ipv6_enabled(options));
    tox_options_set_udp_enabled(options, false);
    CHECK(!tox_options_get_udp_enabled(options));
    tox_options_set_local_discovery_enabled(options, false);
    CHECK(!tox_options_get_local_discovery_enabled(options));
    tox_options_set_dht_announcements_enabled(options, false);
    CHECK(!tox_options_get_dht_announcements_enabled(options));
    tox_options_set_proxy_type(options, TOX_PROXY_TYPE_SOCKS5);
    CHECK(tox_options_get_proxy_type(options) == TOX_PROXY_TYPE_SOCKS5);
    tox_options_set_proxy_host(options, "127.0.0.1");
    CHECK(strcmp(tox_options_get_proxy_host(options), "127.0.0.1") == 0);
    tox_options_set_proxy_port(options, 9050);
    CHECK(tox_options_get_proxy_port(options) == 9050);
    tox_options_set_start_port(options, 40000);
    CHECK(tox_options_get_start_port(options) == 40000);
    tox_options_set_end_port(options, 40100);
    CHECK(tox_options_get_end_port(options) == 40100);
    tox_options_set_tcp_port(options, 40200);
    CHECK(tox_options_get_tcp_port(options) == 40200);
    tox_options_set_hole_punching_enabled(options, false);
    CHECK(!tox_options_get_hole_punching_enabled(options));
    tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_SECRET_KEY);
    CHECK(tox_options_get_savedata_type(options) == TOX_SAVEDATA_TYPE_SECRET_KEY);
    tox_options_set_savedata_data(options, (const uint8_t *)"x", 1);
    CHECK(tox_options_get_savedata_data(options) != NULL);
    tox_options_set_savedata_length(options, 1);
    CHECK(tox_options_get_savedata_length(options) == 1);
    tox_options_set_log_callback(options, log_cb);
    CHECK(tox_options_get_log_callback(options) == log_cb);
    tox_options_set_log_user_data(options, options);
    CHECK(tox_options_get_log_user_data(options) == options);
    tox_options_set_experimental_thread_safety(options, true);
    CHECK(tox_options_get_experimental_thread_safety(options));
    tox_options_set_operating_system(options, NULL);
    CHECK(tox_options_get_operating_system(options) == NULL);
    tox_options_free(options);
    tox_options_free(NULL);
}

/* All the ways tox_new() can fail without running out of memory. */
static void test_new_errors(void)
{
    printf("TEST tox_new() errors\n");
    Tox_Err_New error;
    struct Tox_Options *options;
    Tox *tox;

    /* no options and no error pointer: the defaults */
    tox = tox_new(NULL, NULL);

    if (tox != NULL) {
        tox_kill(tox);
    }

    tox_kill(NULL);

    /* proxy problems */
    options = new_options();
    tox_options_set_proxy_type(options, (Tox_Proxy_Type)77);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_PROXY_BAD_TYPE);
    tox_options_set_proxy_type(options, TOX_PROXY_TYPE_SOCKS5);
    tox_options_set_proxy_host(options, NULL);
    tox_options_set_proxy_port(options, 9050);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_PROXY_BAD_HOST);
    tox_options_set_proxy_host(options, "127.0.0.1");
    tox_options_set_proxy_port(options, 0);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_PROXY_BAD_PORT);
    tox_options_set_proxy_host(options, "this host does not exist.invalid");
    tox_options_set_proxy_port(options, 9050);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_PROXY_BAD_HOST);
    /* a proxy that is there by address: tox starts, TCP only */
    tox_options_set_proxy_host(options, "127.0.0.1");
    tox_options_set_proxy_type(options, TOX_PROXY_TYPE_HTTP);
    tox = tox_new(options, &error);
    CHECK(tox != NULL && error == TOX_ERR_NEW_OK);

    if (tox != NULL) {
        Tox_Err_Bootstrap bootstrap_error;
        uint8_t key[TOX_PUBLIC_KEY_SIZE] = {1, 2, 3};
        /* with a proxy only addresses are allowed, no host names */
        CHECK(!tox_bootstrap(tox, "localhost", 33445, key, &bootstrap_error));
        CHECK(!tox_add_tcp_relay(tox, "localhost", 33445, key, &bootstrap_error));
        tox_add_tcp_relay(tox, "127.0.0.1", 33445, key, &bootstrap_error);

        for (int i = 0; i < 5; ++i) {
            tox_iterate(tox, NULL);
        }

        tox_kill(tox);
    }

    tox_options_free(options);

    /* ports */
    options = new_options();
    tox_options_set_start_port(options, 0);
    tox_options_set_end_port(options, 40000);
    tox = tox_new(options, &error);
    CHECK(tox != NULL);
    tox_kill(tox);
    tox_options_set_start_port(options, 40000);
    tox_options_set_end_port(options, 0);
    tox = tox_new(options, &error);
    CHECK(tox != NULL);
    tox_kill(tox);
    /* start is after end: they are used the other way round */
    tox_options_set_start_port(options, 41010);
    tox_options_set_end_port(options, 41000);
    tox = tox_new(options, &error);
    CHECK(tox != NULL);
    /* the same single port again can not be bound */
    tox_options_set_start_port(options, tox_self_get_udp_port(tox, NULL));
    tox_options_set_end_port(options, tox_self_get_udp_port(tox, NULL));
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_PORT_ALLOC);
    tox_options_free(options);

    /* a TCP server on a port that is in use, and TCP server without UDP */
    options = new_options();
    tox_options_set_tcp_port(options, 41050);
    Tox *server = tox_new(options, &error);
    CHECK(server != NULL);
    Tox_Err_Get_Port port_error;
    CHECK(tox_self_get_tcp_port(server, &port_error) == 41050 && port_error == TOX_ERR_GET_PORT_OK);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_PORT_ALLOC);
    tox_options_set_udp_enabled(options, false);
    tox_options_set_tcp_port(options, 41051);
    Tox *tcp_only_server = tox_new(options, &error);

    if (tcp_only_server != NULL) {
        tox_kill(tcp_only_server);
    }

    tox_options_free(options);
    tox_kill(server);
    tox_kill(tox);

    /* savedata problems */
    options = new_options();
    tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_TOX_SAVE);
    tox_options_set_savedata_data(options, NULL, 100);
    tox = tox_new(options, &error);

    if (tox != NULL) {
        tox_kill(tox);
    }

    static uint8_t junk[2000];
    memset(junk, 0x55, sizeof(junk));
    tox_options_set_savedata_data(options, junk, sizeof(junk));
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_LOAD_BAD_FORMAT);
    tox_options_set_savedata_data(options, junk, 4);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_LOAD_BAD_FORMAT);
    memcpy(junk, "toxEsave", 8);
    tox_options_set_savedata_data(options, junk, sizeof(junk));
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_LOAD_ENCRYPTED);
    tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_SECRET_KEY);
    tox_options_set_savedata_data(options, junk, 5);
    CHECK(tox_new(options, &error) == NULL && error == TOX_ERR_NEW_LOAD_BAD_FORMAT);
    tox_options_set_savedata_type(options, (Tox_Savedata_Type)99);
    tox_options_set_savedata_data(options, junk, 5);
    tox = tox_new(options, &error);

    if (tox != NULL) {
        tox_kill(tox);
    }

    tox_options_free(options);
}

static void test_self(Tox *tox)
{
    printf("TEST own data\n");
    uint8_t address[TOX_ADDRESS_SIZE];
    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];
    uint8_t secret_key[TOX_SECRET_KEY_SIZE];
    uint8_t dht_id[TOX_PUBLIC_KEY_SIZE];
    uint8_t buffer[TOX_MAX_STATUS_MESSAGE_LENGTH + 10];
    static uint8_t too_long[TOX_MAX_STATUS_MESSAGE_LENGTH + 10];
    Tox_Err_Set_Info error;

    tox_self_get_address(tox, address);
    tox_self_get_address(tox, NULL);
    tox_self_get_public_key(tox, public_key);
    tox_self_get_public_key(tox, NULL);
    tox_self_get_secret_key(tox, secret_key);
    tox_self_get_secret_key(tox, NULL);
    tox_self_get_dht_id(tox, dht_id);
    tox_self_get_dht_id(tox, NULL);
    CHECK(memcmp(address, public_key, TOX_PUBLIC_KEY_SIZE) == 0);
    tox_self_set_nospam(tox, 0xdeadbeef);
    CHECK(tox_self_get_nospam(tox) == 0xdeadbeef);

    CHECK(tox_self_set_name(tox, (const uint8_t *)"name", 4, &error) && error == TOX_ERR_SET_INFO_OK);
    CHECK(tox_self_get_name_size(tox) == 4);
    tox_self_get_name(tox, buffer);
    tox_self_get_name(tox, NULL);
    CHECK(memcmp(buffer, "name", 4) == 0);
    CHECK(!tox_self_set_name(tox, NULL, 4, &error) && error == TOX_ERR_SET_INFO_NULL);
    CHECK(!tox_self_set_name(tox, too_long, TOX_MAX_NAME_LENGTH + 1, &error) && error == TOX_ERR_SET_INFO_TOO_LONG);
    CHECK(tox_self_set_name(tox, too_long, TOX_MAX_NAME_LENGTH, NULL));
    CHECK(tox_self_set_name(tox, NULL, 0, &error));

    CHECK(tox_self_set_status_message(tox, (const uint8_t *)"status", 6, &error) && error == TOX_ERR_SET_INFO_OK);
    CHECK(tox_self_get_status_message_size(tox) == 6);
    tox_self_get_status_message(tox, buffer);
    tox_self_get_status_message(tox, NULL);
    CHECK(memcmp(buffer, "status", 6) == 0);
    CHECK(!tox_self_set_status_message(tox, NULL, 4, &error) && error == TOX_ERR_SET_INFO_NULL);
    CHECK(!tox_self_set_status_message(tox, too_long, TOX_MAX_STATUS_MESSAGE_LENGTH + 1, &error)
          && error == TOX_ERR_SET_INFO_TOO_LONG);
    CHECK(tox_self_set_status_message(tox, too_long, TOX_MAX_STATUS_MESSAGE_LENGTH, NULL));
    CHECK(tox_self_set_status_message(tox, NULL, 0, &error));

    tox_self_set_status(tox, TOX_USER_STATUS_BUSY);
    CHECK(tox_self_get_status(tox) == TOX_USER_STATUS_BUSY);
    tox_self_set_status(tox, TOX_USER_STATUS_AWAY);
    tox_self_set_status(tox, TOX_USER_STATUS_NONE);
    CHECK(tox_self_get_connection_status(tox) == TOX_CONNECTION_NONE);
    tox_self_get_network_health(tox);
    CHECK(tox_iteration_interval(tox) > 0);

    Tox_Err_Get_Port port_error;
    CHECK(tox_self_get_udp_port(tox, &port_error) != 0 && port_error == TOX_ERR_GET_PORT_OK);
    CHECK(tox_self_get_tcp_port(tox, &port_error) == 0 && port_error == TOX_ERR_GET_PORT_NOT_BOUND);
    tox_self_get_udp_port(tox, NULL);
    tox_self_get_tcp_port(tox, NULL);

    struct Tox_Options *options = tox_options_new(NULL);
    tox_get_options(tox, options);
    CHECK(tox_options_get_udp_enabled(options));
    tox_options_free(options);
    tox_get_options(tox, NULL);
    tox_get_options(NULL, NULL);

    Tox_Err_Bootstrap bootstrap_error;
    CHECK(!tox_bootstrap(tox, NULL, 33445, public_key, &bootstrap_error) && bootstrap_error == TOX_ERR_BOOTSTRAP_NULL);
    CHECK(!tox_bootstrap(tox, "127.0.0.1", 33445, NULL, &bootstrap_error) && bootstrap_error == TOX_ERR_BOOTSTRAP_NULL);
    CHECK(!tox_bootstrap(tox, "127.0.0.1", 0, public_key, &bootstrap_error)
          && bootstrap_error == TOX_ERR_BOOTSTRAP_BAD_PORT);
    CHECK(!tox_bootstrap(tox, "this host does not exist.invalid", 33445, public_key, &bootstrap_error)
          && bootstrap_error == TOX_ERR_BOOTSTRAP_BAD_HOST);
    CHECK(tox_bootstrap(tox, "127.0.0.1", 33445, dht_id, &bootstrap_error));
    tox_bootstrap(tox, "localhost", 33445, dht_id, NULL);
    CHECK(!tox_add_tcp_relay(tox, NULL, 33445, public_key, &bootstrap_error)
          && bootstrap_error == TOX_ERR_BOOTSTRAP_NULL);
    CHECK(!tox_add_tcp_relay(tox, "127.0.0.1", 0, public_key, &bootstrap_error)
          && bootstrap_error == TOX_ERR_BOOTSTRAP_BAD_PORT);
    CHECK(!tox_add_tcp_relay(tox, "this host does not exist.invalid", 33445, public_key, &bootstrap_error)
          && bootstrap_error == TOX_ERR_BOOTSTRAP_BAD_HOST);
    CHECK(tox_add_tcp_relay(tox, "127.0.0.1", 33445, dht_id, &bootstrap_error));

    static char report[20000];
    tox_get_all_tcp_relays(tox, report);
    tox_get_all_udp_connections(tox, report);

    for (int type = 0; type < 5; ++type) {
        for (int direction = 0; direction < 2; ++direction) {
            tox_netprof_get_packet_total_count(tox, (Tox_Netprof_Packet_Type)type, (Tox_Netprof_Direction)direction);
            tox_netprof_get_packet_total_bytes(tox, (Tox_Netprof_Packet_Type)type, (Tox_Netprof_Direction)direction);

            for (int id = 0; id < 256; id += 5) {
                tox_netprof_get_packet_id_count(tox, (Tox_Netprof_Packet_Type)type, (uint8_t)id,
                                                (Tox_Netprof_Direction)direction);
                tox_netprof_get_packet_id_bytes(tox, (Tox_Netprof_Packet_Type)type, (uint8_t)id,
                                                (Tox_Netprof_Direction)direction);
            }
        }
    }

    tox_set_force_udp_only_mode(false);
    tox_set_do_not_sync_av(false);
    tox_set_onion_active(true);
}

/* Friends that never come online: everything that works without a
 * connection, and the error codes of everything that needs one. */
static void test_offline_friends(Tox *tox, Tox *other)
{
    printf("TEST offline friends\n");
    uint8_t own_address[TOX_ADDRESS_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];
    uint8_t public_key[TOX_PUBLIC_KEY_SIZE];
    static uint8_t big[TOX_MAX_FRIEND_REQUEST_LENGTH + 2000];
    Tox_Err_Friend_Add add_error;

    tox_self_get_address(tox, own_address);
    tox_self_get_address(other, address);

    CHECK(tox_friend_add(tox, NULL, (const uint8_t *)"hi", 2, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_NULL);
    CHECK(tox_friend_add(tox, address, NULL, 2, &add_error) == UINT32_MAX && add_error == TOX_ERR_FRIEND_ADD_NULL);
    CHECK(tox_friend_add(tox, address, big, TOX_MAX_FRIEND_REQUEST_LENGTH + 1, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_TOO_LONG);
    CHECK(tox_friend_add(tox, address, (const uint8_t *)"", 0, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_NO_MESSAGE);
    CHECK(tox_friend_add(tox, own_address, (const uint8_t *)"hi", 2, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_OWN_KEY);
    uint8_t bad_checksum[TOX_ADDRESS_SIZE];
    memcpy(bad_checksum, address, TOX_ADDRESS_SIZE);
    bad_checksum[TOX_ADDRESS_SIZE - 1] ^= 0xff;
    CHECK(tox_friend_add(tox, bad_checksum, (const uint8_t *)"hi", 2, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_BAD_CHECKSUM);

    const uint32_t friend_number = tox_friend_add(tox, address, (const uint8_t *)"hi", 2, &add_error);
    CHECK(friend_number == 0 && add_error == TOX_ERR_FRIEND_ADD_OK);
    CHECK(tox_friend_add(tox, address, (const uint8_t *)"hi", 2, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_ALREADY_SENT);
    /* the same friend with another nospam */
    tox_self_set_nospam(other, tox_self_get_nospam(other) + 1);
    tox_self_get_address(other, address);
    CHECK(tox_friend_add(tox, address, (const uint8_t *)"hi", 2, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_SET_NEW_NOSPAM);

    CHECK(tox_friend_add_norequest(tox, NULL, &add_error) == UINT32_MAX && add_error == TOX_ERR_FRIEND_ADD_NULL);
    CHECK(tox_friend_add_norequest(tox, own_address, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_OWN_KEY);
    CHECK(tox_friend_add_norequest(tox, address, &add_error) == UINT32_MAX
          && add_error == TOX_ERR_FRIEND_ADD_ALREADY_SENT);
    /* many more friends, to make the friend list grow and shrink */
    uint32_t extra[40];

    for (int i = 0; i < 40; ++i) {
        uint8_t key[TOX_PUBLIC_KEY_SIZE];
        memset(key, 0x30 + i, sizeof(key));
        key[0] = (uint8_t)i;
        extra[i] = tox_friend_add_norequest(tox, key, &add_error);
        CHECK(extra[i] != UINT32_MAX);
    }

    CHECK(tox_self_get_friend_list_size(tox) == 41);
    uint32_t list[41];
    tox_self_get_friend_list(tox, list);
    tox_self_get_friend_list(tox, NULL);
    CHECK(list[0] == 0);

    for (int i = 0; i < 20; ++i) {
        tox_iterate(tox, NULL);
    }

    for (int i = 39; i >= 0; i -= 2) {
        CHECK(tox_friend_delete(tox, extra[i], NULL));
    }

    for (int i = 38; i >= 0; i -= 2) {
        CHECK(tox_friend_delete(tox, extra[i], NULL));
    }

    CHECK(tox_self_get_friend_list_size(tox) == 1);

    /* queries */
    Tox_Err_Friend_By_Public_Key by_key_error;
    CHECK(tox_friend_by_public_key(tox, address, &by_key_error) == 0 && by_key_error == TOX_ERR_FRIEND_BY_PUBLIC_KEY_OK);
    CHECK(tox_friend_by_public_key(tox, NULL, &by_key_error) == UINT32_MAX
          && by_key_error == TOX_ERR_FRIEND_BY_PUBLIC_KEY_NULL);
    CHECK(tox_friend_by_public_key(tox, own_address, &by_key_error) == UINT32_MAX
          && by_key_error == TOX_ERR_FRIEND_BY_PUBLIC_KEY_NOT_FOUND);
    CHECK(tox_friend_exists(tox, 0));
    CHECK(!tox_friend_exists(tox, 77));
    Tox_Err_Friend_Get_Public_Key get_key_error;
    CHECK(tox_friend_get_public_key(tox, 0, public_key, &get_key_error) && memcmp(public_key, address, sizeof(public_key)) == 0);
    CHECK(!tox_friend_get_public_key(tox, 77, public_key, &get_key_error)
          && get_key_error == TOX_ERR_FRIEND_GET_PUBLIC_KEY_FRIEND_NOT_FOUND);
    CHECK(!tox_friend_get_public_key(tox, 0, NULL, &get_key_error));
    Tox_Err_Friend_Get_Last_Online last_online_error;
    tox_friend_get_last_online(tox, 0, &last_online_error);
    CHECK(last_online_error == TOX_ERR_FRIEND_GET_LAST_ONLINE_OK);
    CHECK(tox_friend_get_last_online(tox, 77, &last_online_error) == UINT64_MAX
          && last_online_error == TOX_ERR_FRIEND_GET_LAST_ONLINE_FRIEND_NOT_FOUND);
    tox_friend_get_capabilities(tox, 0);
    tox_friend_get_capabilities(tox, 77);

    Tox_Err_Friend_Query query_error;
    CHECK(tox_friend_get_name_size(tox, 0, &query_error) == 0 && query_error == TOX_ERR_FRIEND_QUERY_OK);
    CHECK(tox_friend_get_name_size(tox, 77, &query_error) == SIZE_MAX
          && query_error == TOX_ERR_FRIEND_QUERY_FRIEND_NOT_FOUND);
    CHECK(tox_friend_get_name(tox, 0, big, &query_error));
    CHECK(!tox_friend_get_name(tox, 0, NULL, &query_error) && query_error == TOX_ERR_FRIEND_QUERY_NULL);
    CHECK(!tox_friend_get_name(tox, 77, big, &query_error) && query_error == TOX_ERR_FRIEND_QUERY_FRIEND_NOT_FOUND);
    CHECK(tox_friend_get_status_message_size(tox, 0, &query_error) != SIZE_MAX);
    CHECK(tox_friend_get_status_message_size(tox, 77, &query_error) == SIZE_MAX);
    CHECK(tox_friend_get_status_message(tox, 0, big, &query_error));
    CHECK(!tox_friend_get_status_message(tox, 0, NULL, &query_error) && query_error == TOX_ERR_FRIEND_QUERY_NULL);
    CHECK(!tox_friend_get_status_message(tox, 77, big, &query_error));
    tox_friend_get_status(tox, 0, &query_error);
    CHECK(query_error == TOX_ERR_FRIEND_QUERY_OK);
    tox_friend_get_status(tox, 77, &query_error);
    CHECK(query_error == TOX_ERR_FRIEND_QUERY_FRIEND_NOT_FOUND);
    CHECK(tox_friend_get_connection_status(tox, 0, &query_error) == TOX_CONNECTION_NONE);
    tox_friend_get_connection_status(tox, 77, &query_error);
    CHECK(query_error == TOX_ERR_FRIEND_QUERY_FRIEND_NOT_FOUND);
    CHECK(!tox_friend_get_typing(tox, 0, &query_error));
    tox_friend_get_typing(tox, 77, &query_error);
    CHECK(query_error == TOX_ERR_FRIEND_QUERY_FRIEND_NOT_FOUND);
    uint8_t ip_str[500];
    tox_friend_get_connection_ip(tox, 0, ip_str);
    tox_friend_get_connection_ip(tox, 77, ip_str);
    Tox_Err_Set_Typing typing_error;
    CHECK(tox_self_set_typing(tox, 0, true, &typing_error));
    CHECK(tox_self_set_typing(tox, 0, false, &typing_error));
    CHECK(!tox_self_set_typing(tox, 77, true, &typing_error) && typing_error == TOX_ERR_SET_TYPING_FRIEND_NOT_FOUND);

    /* messages and packets need a connection */
    Tox_Err_Friend_Send_Message send_error;
    tox_friend_send_message(tox, 0, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"m", 1, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_FRIEND_NOT_CONNECTED);
    tox_friend_send_message(tox, 77, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"m", 1, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_FRIEND_NOT_FOUND);
    tox_friend_send_message(tox, 0, TOX_MESSAGE_TYPE_NORMAL, NULL, 1, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_NULL);
    tox_friend_send_message(tox, 0, TOX_MESSAGE_TYPE_NORMAL, (const uint8_t *)"m", 0, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_EMPTY);
    tox_friend_send_message(tox, 0, TOX_MESSAGE_TYPE_ACTION, big, TOX_MAX_MESSAGE_LENGTH + 1, &send_error);
    CHECK(send_error == TOX_ERR_FRIEND_SEND_MESSAGE_TOO_LONG);

    Tox_Err_Friend_Custom_Packet packet_error;
    uint8_t packet[TOX_MAX_CUSTOM_PACKET_SIZE + 1];
    memset(packet, 0, sizeof(packet));
    packet[0] = 200;
    CHECK(!tox_friend_send_lossy_packet(tox, 0, packet, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_FRIEND_NOT_CONNECTED);
    CHECK(!tox_friend_send_lossy_packet(tox, 77, packet, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_FRIEND_NOT_FOUND);
    CHECK(!tox_friend_send_lossy_packet(tox, 0, NULL, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_NULL);
    CHECK(!tox_friend_send_lossy_packet(tox, 0, packet, 0, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_EMPTY);
    CHECK(!tox_friend_send_lossy_packet(tox, 0, packet, sizeof(packet), &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_TOO_LONG);
    packet[0] = 10;
    CHECK(!tox_friend_send_lossy_packet(tox, 0, packet, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_INVALID);
    packet[0] = 170;
    CHECK(!tox_friend_send_lossless_packet(tox, 0, packet, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_FRIEND_NOT_CONNECTED);
    CHECK(!tox_friend_send_lossless_packet(tox, 77, packet, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_FRIEND_NOT_FOUND);
    CHECK(!tox_friend_send_lossless_packet(tox, 0, NULL, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_NULL);
    CHECK(!tox_friend_send_lossless_packet(tox, 0, packet, 0, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_EMPTY);
    CHECK(!tox_friend_send_lossless_packet(tox, 0, packet, sizeof(packet), &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_TOO_LONG);
    packet[0] = 10;
    CHECK(!tox_friend_send_lossless_packet(tox, 0, packet, 10, &packet_error)
          && packet_error == TOX_ERR_FRIEND_CUSTOM_PACKET_INVALID);

    /* files need a connection */
    Tox_Err_File_Send file_send_error;
    uint8_t file_id[TOX_FILE_ID_LENGTH] = {9};
    CHECK(tox_file_send(tox, 0, TOX_FILE_KIND_DATA, 100, file_id, (const uint8_t *)"f", 1, &file_send_error) == UINT32_MAX
          && file_send_error == TOX_ERR_FILE_SEND_FRIEND_NOT_CONNECTED);
    CHECK(tox_file_send(tox, 77, TOX_FILE_KIND_DATA, 100, file_id, (const uint8_t *)"f", 1, &file_send_error) == UINT32_MAX
          && file_send_error == TOX_ERR_FILE_SEND_FRIEND_NOT_FOUND);
    CHECK(tox_file_send(tox, 0, TOX_FILE_KIND_DATA, 100, file_id, NULL, 1, &file_send_error) == UINT32_MAX
          && file_send_error == TOX_ERR_FILE_SEND_NULL);
    CHECK(tox_file_send(tox, 0, TOX_FILE_KIND_DATA, 100, file_id, big, TOX_MAX_FILENAME_LENGTH + 1,
                        &file_send_error) == UINT32_MAX
          && file_send_error == TOX_ERR_FILE_SEND_NAME_TOO_LONG);
    Tox_Err_File_Control control_error;
    CHECK(!tox_file_control(tox, 0, 0, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_FRIEND_NOT_CONNECTED);
    CHECK(!tox_file_control(tox, 77, 0, TOX_FILE_CONTROL_RESUME, &control_error)
          && control_error == TOX_ERR_FILE_CONTROL_FRIEND_NOT_FOUND);
    Tox_Err_File_Seek seek_error;
    CHECK(!tox_file_seek(tox, 0, 0, 10, &seek_error) && seek_error == TOX_ERR_FILE_SEEK_FRIEND_NOT_CONNECTED);
    CHECK(!tox_file_seek(tox, 77, 0, 10, &seek_error) && seek_error == TOX_ERR_FILE_SEEK_FRIEND_NOT_FOUND);
    Tox_Err_File_Get get_error;
    CHECK(!tox_file_get_file_id(tox, 0, 0, NULL, &get_error) && get_error == TOX_ERR_FILE_GET_NULL);
    CHECK(!tox_file_get_file_id(tox, 77, 0, file_id, &get_error) && get_error == TOX_ERR_FILE_GET_FRIEND_NOT_FOUND);
    CHECK(!tox_file_get_file_id(tox, 0, 0, file_id, &get_error) && get_error == TOX_ERR_FILE_GET_NOT_FOUND);
    CHECK(!tox_file_get_file_id(tox, 0, 70000, file_id, &get_error) && get_error == TOX_ERR_FILE_GET_NOT_FOUND);
    CHECK(!tox_file_get_file_id(tox, 0, 300, file_id, &get_error) && get_error == TOX_ERR_FILE_GET_NOT_FOUND);
    Tox_Err_File_Send_Chunk chunk_error;
    CHECK(!tox_file_send_chunk(tox, 0, 0, 0, big, 10, &chunk_error)
          && chunk_error == TOX_ERR_FILE_SEND_CHUNK_FRIEND_NOT_CONNECTED);
    CHECK(!tox_file_send_chunk(tox, 77, 0, 0, big, 10, &chunk_error)
          && chunk_error == TOX_ERR_FILE_SEND_CHUNK_FRIEND_NOT_FOUND);

    /* delete */
    Tox_Err_Friend_Delete delete_error;
    CHECK(!tox_friend_delete(tox, 77, &delete_error) && delete_error == TOX_ERR_FRIEND_DELETE_FRIEND_NOT_FOUND);
    CHECK(tox_friend_delete(tox, 0, &delete_error) && delete_error == TOX_ERR_FRIEND_DELETE_OK);
    CHECK(!tox_friend_delete(tox, 0, &delete_error));
    CHECK(tox_self_get_friend_list_size(tox) == 0);
    /* and again, to have a friend in the savedata */
    tox_self_get_address(other, address);
    CHECK(tox_friend_add(tox, address, (const uint8_t *)"hello again", 11, &add_error) == 0);
}

/* Save, and load in all the ways there are. */
static void test_savedata(Tox *tox)
{
    printf("TEST savedata\n");
    Tox_Err_New error;
    uint8_t name[TOX_MAX_NAME_LENGTH];
    uint8_t secret_key[TOX_SECRET_KEY_SIZE];
    uint8_t address[TOX_ADDRESS_SIZE];
    uint8_t address2[TOX_ADDRESS_SIZE];

    tox_self_set_name(tox, (const uint8_t *)"saved name", 10, NULL);
    tox_self_set_status_message(tox, (const uint8_t *)"saved status", 12, NULL);
    tox_self_set_status(tox, TOX_USER_STATUS_AWAY);
    tox_self_get_address(tox, address);
    tox_self_get_secret_key(tox, secret_key);
    /* a conference and a group, to have them in the savedata too */
    tox_conference_new(tox, NULL);
    tox_group_new(tox, TOX_GROUP_PRIVACY_STATE_PRIVATE, (const uint8_t *)"group", 5, (const uint8_t *)"me", 2, NULL);

    const size_t size = tox_get_savedata_size(tox);
    CHECK(size > 100);
    uint8_t *savedata = (uint8_t *)malloc(size + 100);
    tox_get_savedata(tox, savedata);
    tox_get_savedata(tox, NULL);
    CHECK(tox_get_savedata_len(tox, savedata, size + 100) == size);
    tox_get_savedata_len(tox, savedata, 10);
    tox_get_savedata_len(tox, NULL, 0);

    struct Tox_Options *options = new_options();
    tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_TOX_SAVE);
    tox_options_set_savedata_data(options, savedata, size);
    Tox *loaded = tox_new(options, &error);
    CHECK(loaded != NULL && error == TOX_ERR_NEW_OK);

    if (loaded != NULL) {
        tox_self_get_address(loaded, address2);
        CHECK(memcmp(address, address2, TOX_ADDRESS_SIZE) == 0);
        CHECK(tox_self_get_name_size(loaded) == 10);
        tox_self_get_name(loaded, name);
        CHECK(memcmp(name, "saved name", 10) == 0);
        CHECK(tox_self_get_status(loaded) == TOX_USER_STATUS_AWAY);
        CHECK(tox_self_get_friend_list_size(loaded) == 1);
        CHECK(tox_conference_get_chatlist_size(loaded) == 1);
        CHECK(tox_group_get_number_groups(loaded) == 1);

        for (int i = 0; i < 10; ++i) {
            tox_iterate(loaded, NULL);
        }

        tox_kill(loaded);
    }

    /* savedata that is cut off or damaged must never crash. It loads or it does not. */
    for (size_t cut = 0; cut < size; cut += (cut < 300 ? 1 : 37)) {
        tox_options_set_savedata_data(options, savedata, cut);
        loaded = tox_new(options, &error);

        if (loaded != NULL) {
            tox_kill(loaded);
        }
    }

    uint8_t *damaged = (uint8_t *)malloc(size);

    for (size_t pos = 0; pos < size; pos += (pos < 400 ? 1 : 23)) {
        memcpy(damaged, savedata, size);
        damaged[pos] ^= 0xff;
        tox_options_set_savedata_data(options, damaged, size);
        loaded = tox_new(options, &error);

        if (loaded != NULL) {
            tox_kill(loaded);
        }
    }

    free(damaged);

    /* only the secret key */
    tox_options_set_savedata_type(options, TOX_SAVEDATA_TYPE_SECRET_KEY);
    tox_options_set_savedata_data(options, secret_key, sizeof(secret_key));
    loaded = tox_new(options, &error);
    CHECK(loaded != NULL);

    if (loaded != NULL) {
        tox_self_get_public_key(loaded, address2);
        CHECK(memcmp(address, address2, TOX_PUBLIC_KEY_SIZE) == 0);
        tox_kill(loaded);
    }

    tox_options_free(options);
    free(savedata);
}

static void test_messagev2(void)
{
    printf("TEST MessageV2 helpers\n");
    const char *text = "the text of the message";
    const uint32_t text_length = (uint32_t)strlen(text);
    uint8_t msgid[TOX_PUBLIC_KEY_SIZE];
    uint8_t msgid2[TOX_PUBLIC_KEY_SIZE];
    uint8_t pubkey[TOX_PUBLIC_KEY_SIZE];
    uint8_t out[5000];
    uint32_t out_length = 0;

    CHECK(tox_messagev3_get_new_message_id(msgid));
    CHECK(!tox_messagev3_get_new_message_id(NULL));

    for (uint32_t type = 0; type < 12; ++type) {
        for (uint32_t alter_type = 0; alter_type < 3; ++alter_type) {
            tox_messagev2_size(text_length, type, alter_type);
        }
    }

    /* a normal message */
    uint32_t size = tox_messagev2_size(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0);
    CHECK(size > text_length);
    uint8_t *raw = (uint8_t *)calloc(1, size + 100);
    CHECK(tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0, (const uint8_t *)text, 1234, 567, raw, msgid));
    CHECK(tox_messagev2_get_message_id(raw, msgid2) && memcmp(msgid, msgid2, sizeof(msgid)) == 0);
    CHECK(tox_messagev2_get_ts_sec(raw) == 1234);
    CHECK(tox_messagev2_get_ts_ms(raw) == 567);
    CHECK(tox_messagev2_get_message_text(raw, size, false, 0, out, &out_length) && out_length == text_length
          && memcmp(out, text, text_length) == 0);
    /* automatic time stamp and id */
    tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0, (const uint8_t *)text, 0, 0, raw, NULL);
    tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0, (const uint8_t *)text, 0, 0, raw, msgid);
    /* wrong arguments */
    CHECK(!tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0, (const uint8_t *)text, 1, 1, NULL, msgid));
    CHECK(!tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0, NULL, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_wrap(0, TOX_FILE_KIND_MESSAGEV2_SEND, 0, (const uint8_t *)text, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_wrap(text_length, TOX_FILE_KIND_DATA, 0, (const uint8_t *)text, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_get_message_id(NULL, msgid2));
    CHECK(!tox_messagev2_get_message_id(raw, NULL));
    tox_messagev2_get_ts_sec(NULL);
    tox_messagev2_get_ts_ms(NULL);
    CHECK(!tox_messagev2_get_message_text(NULL, size, false, 0, out, &out_length));
    CHECK(!tox_messagev2_get_message_text(raw, size, false, 0, NULL, &out_length));
    CHECK(!tox_messagev2_get_message_text(raw, size, false, 0, out, NULL));
    tox_messagev2_get_message_text(raw, 10, false, 0, out, &out_length);
    tox_messagev2_get_message_text(raw, size, true, 0, out, &out_length);
    tox_messagev2_get_message_text(raw, size, true, 1, out, &out_length);
    free(raw);

    /* an answer (receipt) and the two kinds of changed messages */
    size = tox_messagev2_size(0, TOX_FILE_KIND_MESSAGEV2_ANSWER, 0);
    raw = (uint8_t *)calloc(1, size + 100);
    tox_messagev2_wrap(0, TOX_FILE_KIND_MESSAGEV2_ANSWER, 0, (const uint8_t *)text, 1234, 567, raw, msgid);
    tox_messagev2_get_message_id(raw, msgid2);
    tox_messagev2_get_ts_sec(raw);
    free(raw);

    for (uint32_t alter_type = 0; alter_type < 3; ++alter_type) {
        size = tox_messagev2_size(text_length, TOX_FILE_KIND_MESSAGEV2_ALTER, alter_type);
        raw = (uint8_t *)calloc(1, size + 200);
        tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_ALTER, alter_type, (const uint8_t *)text, 1234, 567, raw,
                           msgid);
        tox_messagev2_get_alter_type(raw);
        tox_messagev2_get_message_alter_id(raw, msgid2);
        tox_messagev2_get_message_text(raw, size, true, alter_type, out, &out_length);
        free(raw);
    }

    tox_messagev2_get_alter_type(NULL);
    tox_messagev2_get_message_alter_id(NULL, msgid2);
    uint8_t dummy[400] = {0};
    tox_messagev2_get_message_alter_id(dummy, NULL);

    /* a sync message: a whole message inside of another one */
    memset(pubkey, 7, sizeof(pubkey));
    const uint32_t inner_size = tox_messagev2_size(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0);
    uint8_t *inner = (uint8_t *)calloc(1, inner_size + 100);
    tox_messagev2_wrap(text_length, TOX_FILE_KIND_MESSAGEV2_SEND, 0, (const uint8_t *)text, 1234, 567, inner, msgid);
    size = tox_messagev2_size(inner_size, TOX_FILE_KIND_MESSAGEV2_SYNC, 0);
    raw = (uint8_t *)calloc(1, size + 100);
    CHECK(tox_messagev2_sync_wrap(inner_size, pubkey, TOX_FILE_KIND_MESSAGEV2_SEND, inner, 4321, 765, raw, msgid));
    CHECK(tox_messagev2_get_sync_message_type(raw) == TOX_FILE_KIND_MESSAGEV2_SEND);
    uint8_t pubkey2[TOX_PUBLIC_KEY_SIZE];
    CHECK(tox_messagev2_get_sync_message_pubkey(raw, pubkey2) && memcmp(pubkey, pubkey2, sizeof(pubkey)) == 0);
    tox_messagev2_get_sync_message_data(raw, size, out, &out_length);
    tox_messagev2_sync_wrap(inner_size, pubkey, TOX_FILE_KIND_MESSAGEV2_SEND, inner, 0, 0, raw, NULL);
    tox_messagev2_sync_wrap(inner_size, pubkey, TOX_FILE_KIND_MESSAGEV2_SEND, inner, 0, 0, raw, msgid);
    CHECK(!tox_messagev2_sync_wrap(inner_size, NULL, TOX_FILE_KIND_MESSAGEV2_SEND, inner, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_sync_wrap(inner_size, pubkey, TOX_FILE_KIND_MESSAGEV2_SEND, NULL, 1, 1, raw, msgid));
    CHECK(!tox_messagev2_sync_wrap(inner_size, pubkey, TOX_FILE_KIND_MESSAGEV2_SEND, inner, 1, 1, NULL, msgid));
    CHECK(!tox_messagev2_sync_wrap(0, pubkey, TOX_FILE_KIND_MESSAGEV2_SEND, inner, 1, 1, raw, msgid));
    tox_messagev2_sync_wrap(inner_size, pubkey, TOX_FILE_KIND_DATA, inner, 1, 1, raw, msgid);
    tox_messagev2_get_sync_message_type(NULL);
    CHECK(!tox_messagev2_get_sync_message_pubkey(NULL, pubkey2));
    CHECK(!tox_messagev2_get_sync_message_pubkey(raw, NULL));
    CHECK(!tox_messagev2_get_sync_message_data(NULL, size, out, &out_length));
    CHECK(!tox_messagev2_get_sync_message_data(raw, size, NULL, &out_length));
    CHECK(!tox_messagev2_get_sync_message_data(raw, size, out, NULL));
    tox_messagev2_get_sync_message_data(raw, 10, out, &out_length);
    free(inner);
    free(raw);
}

static void test_encryptsave(void)
{
    printf("TEST toxencryptsave\n");
    const uint8_t passphrase[] = "the passphrase";
    const size_t pplength = sizeof(passphrase) - 1;
    uint8_t plain[300];
    uint8_t encrypted[300 + TOX_PASS_ENCRYPTION_EXTRA_LENGTH];
    uint8_t decrypted[300];
    uint8_t salt[TOX_PASS_SALT_LENGTH];
    Tox_Err_Encryption encryption_error;
    Tox_Err_Decryption decryption_error;
    Tox_Err_Key_Derivation key_error;
    Tox_Err_Get_Salt salt_error;

    memset(plain, 0x42, sizeof(plain));
    CHECK(tox_pass_salt_length() == TOX_PASS_SALT_LENGTH);
    CHECK(tox_pass_key_length() == TOX_PASS_KEY_LENGTH);
    CHECK(tox_pass_encryption_extra_length() == TOX_PASS_ENCRYPTION_EXTRA_LENGTH);

    CHECK(tox_pass_encrypt(plain, sizeof(plain), passphrase, pplength, encrypted, &encryption_error)
          && encryption_error == TOX_ERR_ENCRYPTION_OK);
    CHECK(tox_is_data_encrypted(encrypted));
    CHECK(!tox_is_data_encrypted(plain));
    CHECK(tox_get_salt(encrypted, salt, &salt_error) && salt_error == TOX_ERR_GET_SALT_OK);
    CHECK(!tox_get_salt(plain, salt, &salt_error) && salt_error == TOX_ERR_GET_SALT_BAD_FORMAT);
    CHECK(!tox_get_salt(NULL, salt, &salt_error) && salt_error == TOX_ERR_GET_SALT_NULL);
    CHECK(!tox_get_salt(encrypted, NULL, &salt_error) && salt_error == TOX_ERR_GET_SALT_NULL);
    CHECK(tox_pass_decrypt(encrypted, sizeof(encrypted), passphrase, pplength, decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_OK && memcmp(plain, decrypted, sizeof(plain)) == 0);
    /* wrong passphrase, damaged data, wrong arguments */
    CHECK(!tox_pass_decrypt(encrypted, sizeof(encrypted), (const uint8_t *)"wrong", 5, decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_FAILED);
    CHECK(!tox_pass_decrypt(plain, sizeof(plain), passphrase, pplength, decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_BAD_FORMAT);
    CHECK(!tox_pass_decrypt(encrypted, TOX_PASS_ENCRYPTION_EXTRA_LENGTH, passphrase, pplength, decrypted,
                            &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_INVALID_LENGTH);
    CHECK(!tox_pass_decrypt(NULL, sizeof(encrypted), passphrase, pplength, decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_NULL);
    CHECK(!tox_pass_decrypt(encrypted, sizeof(encrypted), NULL, pplength, decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_NULL);
    CHECK(!tox_pass_decrypt(encrypted, sizeof(encrypted), passphrase, pplength, NULL, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_NULL);
    CHECK(!tox_pass_encrypt(NULL, sizeof(plain), passphrase, pplength, encrypted, &encryption_error)
          && encryption_error == TOX_ERR_ENCRYPTION_NULL);
    CHECK(!tox_pass_encrypt(plain, sizeof(plain), NULL, pplength, encrypted, &encryption_error)
          && encryption_error == TOX_ERR_ENCRYPTION_NULL);
    CHECK(!tox_pass_encrypt(plain, sizeof(plain), passphrase, pplength, NULL, &encryption_error)
          && encryption_error == TOX_ERR_ENCRYPTION_NULL);
    /* an empty passphrase is allowed */
    CHECK(tox_pass_encrypt(plain, sizeof(plain), (const uint8_t *)"", 0, encrypted, &encryption_error));
    CHECK(tox_pass_decrypt(encrypted, sizeof(encrypted), (const uint8_t *)"", 0, decrypted, &decryption_error));
    tox_pass_encrypt(plain, sizeof(plain), NULL, 0, encrypted, &encryption_error);

    /* with a key that is made once */
    Tox_Pass_Key *key = tox_pass_key_derive(passphrase, pplength, &key_error);
    CHECK(key != NULL && key_error == TOX_ERR_KEY_DERIVATION_OK);
    CHECK(tox_pass_key_encrypt(key, plain, sizeof(plain), encrypted, &encryption_error));
    CHECK(tox_pass_key_decrypt(key, encrypted, sizeof(encrypted), decrypted, &decryption_error)
          && memcmp(plain, decrypted, sizeof(plain)) == 0);
    CHECK(!tox_pass_key_encrypt(key, NULL, sizeof(plain), encrypted, &encryption_error));
    CHECK(!tox_pass_key_encrypt(key, plain, sizeof(plain), NULL, &encryption_error));
    CHECK(!tox_pass_key_encrypt(NULL, plain, sizeof(plain), encrypted, &encryption_error));
    CHECK(!tox_pass_key_decrypt(key, NULL, sizeof(encrypted), decrypted, &decryption_error));
    CHECK(!tox_pass_key_decrypt(key, encrypted, sizeof(encrypted), NULL, &decryption_error));
    CHECK(!tox_pass_key_decrypt(NULL, encrypted, sizeof(encrypted), decrypted, &decryption_error));
    CHECK(!tox_pass_key_decrypt(key, encrypted, 10, decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_INVALID_LENGTH);
    CHECK(!tox_pass_key_decrypt(key, plain, sizeof(plain), decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_BAD_FORMAT);
    encrypted[sizeof(encrypted) - 1] ^= 0xff;
    CHECK(!tox_pass_key_decrypt(key, encrypted, sizeof(encrypted), decrypted, &decryption_error)
          && decryption_error == TOX_ERR_DECRYPTION_FAILED);
    tox_pass_key_free(key);
    tox_pass_key_free(NULL);

    CHECK(tox_pass_key_derive(NULL, pplength, &key_error) == NULL && key_error == TOX_ERR_KEY_DERIVATION_NULL);
    key = tox_pass_key_derive(NULL, 0, &key_error);
    tox_pass_key_free(key);
    key = tox_pass_key_derive_with_salt(passphrase, pplength, salt, &key_error);
    CHECK(key != NULL);
    tox_pass_key_free(key);
    CHECK(tox_pass_key_derive_with_salt(NULL, pplength, salt, &key_error) == NULL);
    CHECK(tox_pass_key_derive_with_salt(passphrase, pplength, NULL, &key_error) == NULL);
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);

    test_constants();
    test_options();
    test_new_errors();

    struct Tox_Options *options = new_options();
    Tox_Err_New error;
    Tox *tox = tox_new(options, &error);
    Tox *other = tox_new(options, &error);
    tox_options_free(options);

    if (tox == NULL || other == NULL) {
        printf("FAILED: can not make the tox instances\n");
        return 1;
    }

    test_self(tox);
    test_offline_friends(tox, other);

    for (int i = 0; i < 50; ++i) {
        tox_iterate(tox, NULL);
        tox_iterate(other, NULL);
    }

    test_savedata(tox);
    test_messagev2();
    test_encryptsave();

    tox_kill(tox);
    tox_kill(other);

    printf("%d checks passed, %d checks failed\n", checks_ok, checks_failed);
    return checks_failed == 0 ? 0 : 1;
}
