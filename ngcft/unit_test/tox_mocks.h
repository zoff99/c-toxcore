/*
 * tox_mocks.h - control functions for the fake Tox, see tox_mocks.c.
 */
#ifndef TOX_MOCKS_H
#define TOX_MOCKS_H

#include "../../toxcore/tox.h"

#define MOCK_MAX_NODES 6
#define MOCK_MAX_GROUPS 3

typedef void mock_packet_cb(Tox *tox, uint32_t group_number, uint32_t peer_id,
                            const uint8_t *data, size_t length, void *user_data);
typedef void mock_spy_cb(const Tox *from, const uint8_t *data, size_t length, bool lossless);

/* Make a Tox. It is a member of group 0. All members of a group see each other. */
Tox *mock_tox_new(void);
void mock_tox_kill(Tox *tox);
void mock_set_callback(Tox *tox, mock_packet_cb *callback, void *user_data);

/* Time and packets. mock_deliver() delivers the packets that have arrived. */
uint64_t ngcft_test_clock_ms(void);
void mock_advance(uint64_t ms);
void mock_deliver(void);

/* The network. Loss and jitter are only for lossy packets. */
void mock_net(uint32_t loss_percent, uint64_t delay_ms, uint64_t jitter_ms);
void mock_fail_sends(bool fail);
void mock_set_online(Tox *tox, bool online);
void mock_set_frozen(Tox *tox, bool frozen);
bool mock_is_frozen(const Tox *tox);
void mock_restart(Tox *tox);

/* How many packets with this packet id were sent by all? */
uint32_t mock_sent(uint8_t packet_id);
/* Look at each sent packet. */
void mock_set_spy(mock_spy_cb *spy);

/* Groups. The key of a member is new each time it joins. */
void mock_join(Tox *tox, int group);
void mock_leave(Tox *tox, int group);
void mock_rejoin(Tox *tox, int group);     /* with the same key as before */
void mock_set_role(Tox *tox, int group, Tox_Group_Role role);
void mock_group_id(int group, uint8_t *group_id);
void mock_key(const Tox *tox, int group, uint8_t *key);
void mock_new_key(Tox *tox, int group);

/* Change the numbers that Tox gives to groups and peers. */
void mock_set_group_number(Tox *tox, int group, uint32_t number);
void mock_set_peer_id(Tox *tox, int group, const Tox *peer, uint32_t peer_id);
uint32_t mock_get_peer_id(const Tox *tox, int group, const Tox *peer);

/* Random numbers that are always the same for the same seed. */
void mock_seed(uint64_t seed);
uint32_t mock_random(uint32_t limit);

#endif
