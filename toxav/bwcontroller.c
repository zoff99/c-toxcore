/*
 * Copyright © 2016-2018 The TokTok team.
 * Copyright © 2013-2015 Tox project.
 *
 * This file is part of Tox, the free peer to peer instant messenger.
 *
 * Tox is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Tox is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Tox.  If not, see <http://www.gnu.org/licenses/>.
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include "bwcontroller.h"
#include "ring_buffer.h"
#include "toxav_hacks.h"

#include "../toxcore/tox_private.h"
#include "../toxcore/ccompat.h"
#include "../toxcore/logger.h"
#include "../toxcore/mono_time.h"
#include "../toxcore/util.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

#define BWC_PACKET_ID (196)
#define BWC_SEND_INTERVAL_MS (200)     // in milliseconds

/**
 *
 */

typedef struct BWCCycle {
    /* these must be 64 bit, in 32 bit they wrap after 49.7 days uptime */
    uint64_t last_recv_timestamp; /* Last recv update time stamp */
    uint64_t last_sent_timestamp; /* Last sent update time stamp */
    uint64_t last_refresh_timestamp; /* Last refresh time stamp */

    uint32_t lost;
    uint32_t recv;
} BWCCycle;

struct BWController_s {
    m_cb *mcb;
    void *mcb_user_data;
    Tox *tox;
    uint32_t friend_number;
    BWCCycle cycle;
    Mono_Time *bwc_mono_time;
    uint32_t packet_loss_counted_cycles;
    bool bwc_receive_active;
    pthread_mutex_t mutex_bwc[1];
    int refcount;
};

struct BWCMessage {
    uint32_t lost;
    uint32_t recv;
};

static int bwc_send_custom_lossy_packet(Tox *tox, int32_t friendnumber, const uint8_t *data, uint32_t length);

void bwc_handle_data(Tox *tox, uint32_t friendnumber, const uint8_t *data, size_t length, void *dummy);
void send_update(BWController *bwc, bool force_update_now);

BWController *bwc_new(Tox *tox, Mono_Time *mono_time_given, uint32_t friendnumber, m_cb *mcb, void *mcb_user_data)
{
    BWController *retu = (BWController *)calloc(sizeof(struct BWController_s), 1);

    if (retu == nullptr) {
        return nullptr;
    }

    if (create_recursive_mutex(retu->mutex_bwc) != 0) {
        free(retu);
        return nullptr;
    }

    retu->mcb = mcb;
    retu->mcb_user_data = mcb_user_data;
    retu->friend_number = friendnumber;
    retu->bwc_mono_time = mono_time_given;
    uint64_t now = current_time_monotonic(retu->bwc_mono_time);
    retu->cycle.last_sent_timestamp = now;
    retu->cycle.last_refresh_timestamp = now;
    retu->tox = tox;
    retu->bwc_receive_active = true; /* default: true */

    retu->cycle.lost = 0;
    retu->cycle.recv = 0;
    retu->packet_loss_counted_cycles = 0;
    retu->refcount = 1;  // owned by call

    return retu;
}

static BWController *bwc_ref_if_active(BWController *bwc)
{
    if (bwc == nullptr) {
        return nullptr;
    }

    pthread_mutex_lock(bwc->mutex_bwc);

    if (!bwc->bwc_receive_active || bwc->refcount <= 0) {
        pthread_mutex_unlock(bwc->mutex_bwc);
        return nullptr;
    }

    bwc->refcount++;

    pthread_mutex_unlock(bwc->mutex_bwc);

    return bwc;
}

static void bwc_unref(BWController *bwc)
{
    if (bwc == nullptr) {
        return;
    }

    bool do_free = false;

    pthread_mutex_lock(bwc->mutex_bwc);

    bwc->refcount--;

    if (bwc->refcount == 0) {
        do_free = true;
    }

    pthread_mutex_unlock(bwc->mutex_bwc);

    if (do_free) {
        pthread_mutex_destroy(bwc->mutex_bwc);
        free(bwc);
    }
}

void bwc_kill(BWController *bwc)
{
    if (bwc == nullptr) {
        return;
    }

    pthread_mutex_lock(bwc->mutex_bwc);
    bwc->bwc_receive_active = false;
    pthread_mutex_unlock(bwc->mutex_bwc);

    // Drop the owner reference held by the call.
    bwc_unref(bwc);
}

void bwc_add_lost_v3(BWController *bwc, uint32_t bytes_lost, bool dummy)
{
    if (!bwc) {
        return;
    }

    bwc->cycle.lost = bwc->cycle.lost + bytes_lost;
    send_update(bwc, dummy);
}


void bwc_add_recv(BWController *bwc, uint32_t recv_bytes)
{
    if (!bwc) {
        return;
    }

    ++bwc->packet_loss_counted_cycles;
    bwc->cycle.recv = bwc->cycle.recv + recv_bytes;
    send_update(bwc, false);
}


void send_update(BWController *bwc, bool dummy)
{
    if (current_time_monotonic(bwc->bwc_mono_time) - bwc->cycle.last_sent_timestamp > BWC_SEND_INTERVAL_MS) {
        bwc->packet_loss_counted_cycles = 0;

        if ((bwc->cycle.recv + bwc->cycle.lost) > 0) {
            if (bwc->cycle.lost > 0) {
                LOGGER_API_DEBUG(bwc->tox, "%p Sent update rcv: %u lost: %u percent: %f %%",
                             (void *)bwc, bwc->cycle.recv, bwc->cycle.lost,
                             (double)(((float) bwc->cycle.lost / (bwc->cycle.recv + bwc->cycle.lost)) * 100.0f));
            }
        }

        uint8_t bwc_packet[sizeof(struct BWCMessage) + 1];
        size_t offset = 0;

        bwc_packet[offset] = BWC_PACKET_ID; // set packet ID
        ++offset;

        offset += net_pack_u32(bwc_packet + offset, bwc->cycle.lost);
        offset += net_pack_u32(bwc_packet + offset, bwc->cycle.recv);
        assert(offset == sizeof(bwc_packet));

        if (-1 == bwc_send_custom_lossy_packet(bwc->tox, bwc->friend_number, bwc_packet, sizeof(bwc_packet))) {
            LOGGER_API_WARNING(bwc->tox, "BWC send failed (len: %zu)! std error: %s", sizeof(bwc_packet), strerror(errno));
        } else {
            bwc->cycle.last_sent_timestamp = current_time_monotonic(bwc->bwc_mono_time);

            bwc->cycle.lost = 0;
            bwc->cycle.recv = 0;
        }
    }
}

inline static int on_update(BWController *bwc, const struct BWCMessage *msg)
{
    if (!bwc) {
        return -1;
    }

    if (!bwc->mcb) {
        return -1;
    }

    /* Peers sent update too soon */
    if ((bwc->cycle.last_recv_timestamp + (BWC_SEND_INTERVAL_MS / 2)) > current_time_monotonic(bwc->bwc_mono_time)) {
        return -1;
    }

    bwc->cycle.last_recv_timestamp = current_time_monotonic(bwc->bwc_mono_time);
    const uint32_t recv = msg->recv;
    const uint32_t lost = msg->lost;

    if ((bwc) && (bwc->mcb)) {
        if ((recv + lost) > 0) {
            bwc->mcb(bwc, bwc->friend_number,
                     ((float) lost / (recv + lost)),
                     bwc->mcb_user_data);
        } else {
            bwc->mcb(bwc, bwc->friend_number,
                     0,
                     bwc->mcb_user_data);
        }
    }

    return 0;
}


void bwc_handle_data(Tox *tox, uint32_t friendnumber, const uint8_t *data, size_t length, void *dummy)
{
    if (sizeof(struct BWCMessage) != (length - 1)) {
        return;
    }

    void *toxav = (void *)tox_get_av_object(tox);

    if (toxav == nullptr) {
        return;
    }

    pthread_mutex_t *endcall_mutex = NULL;
    endcall_mutex = (void *)endcall_mutex_get(toxav);

    if (!endcall_mutex) {
        return;
    }

    if (pthread_mutex_trylock(endcall_mutex) != 0) {
        LOGGER_API_DEBUG(tox, "could not lock mutex, we are ending a call");
        return;
    }

    void *call = NULL;
    call = (void *)call_get(toxav, friendnumber);

    if (!call) {
        LOGGER_API_INFO(tox, "No Call Object!");
        pthread_mutex_unlock(endcall_mutex);
        return;
    }

    /* get Call object from Tox */

    BWController *bwc = NULL;
    bwc = bwc_controller_get(call);

    if (!bwc) {
        LOGGER_API_INFO(tox, "No BWC Object!");
        pthread_mutex_unlock(endcall_mutex);
        return;
    }

    if (!bwc->bwc_receive_active) {
        LOGGER_API_INFO(tox, "receiving not allowed!");
        pthread_mutex_unlock(endcall_mutex);
        return;
    }

    size_t offset = 1;  // Ignore packet id.
    struct BWCMessage msg;
    offset += net_unpack_u32(data + offset, &msg.lost);
    offset += net_unpack_u32(data + offset, &msg.recv);
    assert(offset == length);

    if (bwc) {
        on_update(bwc, &msg);
    }

    pthread_mutex_unlock(endcall_mutex);
}

/*
 * return -1 on failure, 0 on success
 *
 */
static int bwc_send_custom_lossy_packet(Tox *tox, int32_t friendnumber, const uint8_t *data, uint32_t length)
{
    TOX_ERR_FRIEND_CUSTOM_PACKET error;
    tox_friend_send_lossy_packet(tox, friendnumber, data, (size_t)length, &error);

    if (error == TOX_ERR_FRIEND_CUSTOM_PACKET_OK) {
        return 0;
    }

    return -1;
}

void bwc_allow_receiving(Tox *tox)
{
    tox_callback_friend_lossy_packet_per_pktid(tox, bwc_handle_data, BWC_PACKET_ID);
}

void bwc_stop_receiving(Tox *tox)
{
    tox_callback_friend_lossy_packet_per_pktid(tox, NULL, BWC_PACKET_ID);
}
