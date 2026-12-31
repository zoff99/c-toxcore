/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright © 2016-2018 The TokTok team.
 * Copyright © 2013-2015 Tox project.
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include "toxav.h"
#include "../toxcore/tox.h"

#include "msi.h"
#include "rtp.h"
#include "video.h"


#include "../toxcore/ccompat.h"
#include "../toxcore/logger.h"
#include "../toxcore/util.h"
#include "../toxcore/mono_time.h"
#include "../toxcore/tox_private.h"
#include "../toxcore/tox_struct.h"


#include "tox_generic.h"

#include "codecs/toxav_codecs.h"

#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>


#if defined(AUDIO_DEBUGGING_SKIP_FRAMES)
uint32_t _debug_count_sent_audio_frames = 0;
uint32_t _debug_skip_every_x_audio_frame = 10;
#endif

// #define AUDIO_ITERATATIONS_WHILE_VIDEO (5)
#define VIDEO_MIN_SEND_KEYFRAME_INTERVAL 6000

void callback_bwc(BWController *bwc, uint32_t friend_number, float loss, void *user_data);

static int callback_invite(void *toxav_inst, MSICall *call);
static int callback_start(void *toxav_inst, MSICall *call);
static int callback_end(void *toxav_inst, MSICall *call);
static int callback_error(void *toxav_inst, MSICall *call);
static int callback_capabilites(void *toxav_inst, MSICall *call);

static void h264_bw_check_silence(ToxAVCall *call);
static bool audio_bit_rate_invalid(uint32_t bit_rate);
static bool video_bit_rate_invalid(uint32_t bit_rate);
static bool invoke_call_state_callback(ToxAV *av, uint32_t friend_number, uint32_t state);
static ToxAVCall *call_new(ToxAV *av, uint32_t friend_number, TOXAV_ERR_CALL *error);
static ToxAVCall *call_remove(ToxAVCall *call);
static bool call_prepare_transmission(ToxAVCall *call);
static void call_kill_transmission(ToxAVCall *call);

MSISession *tox_av_msi_get(ToxAV *av);
int toxav_friend_exists(const Tox *tox, int32_t friendnumber);
Mono_Time *toxav_get_av_mono_time(ToxAV *toxav);
pthread_mutex_t *call_mutex_get(ToxAVCall *call);


MSISession *tox_av_msi_get(ToxAV *av)
{
    if (av == nullptr) {
        return nullptr;
    }

    return av->msi;
}

ToxAVCall *call_get(ToxAV *av, uint32_t friend_number)
{
    if (av == nullptr) {
        return nullptr;
    }

    /* Assumes mutex locked */
    if (av->calls == nullptr || av->calls_tail < friend_number) {
        return nullptr;
    }

    return av->calls[friend_number];
}

RTPSession *rtp_session_get(ToxAVCall *call, int payload_type)
{
    if (call == nullptr) {
        return nullptr;
    }

    if (payload_type == RTP_TYPE_VIDEO) {
        return call->video_rtp;
    } else if (payload_type == RTP_TYPE_AUDIO) {
        return call->audio_rtp;
    }

    return nullptr;
}

pthread_mutex_t *call_mutex_get(ToxAVCall *call)
{
    if (call == nullptr) {
        return nullptr;
    }

    return call->toxav_call_mutex;
}

pthread_mutex_t *endcall_mutex_get(ToxAV *av)
{
    if (av == nullptr) {
        return nullptr;
    }

    return av->toxav_endcall_mutex;
}

BWController *bwc_controller_get(ToxAVCall *call)
{
    if (call == nullptr) {
        return nullptr;
    }

    return call->bwc;
}

ToxAV *toxav_new(Tox *tox, Toxav_Err_New *error)
{
    Toxav_Err_New rc = TOXAV_ERR_NEW_OK;
    ToxAV *av = nullptr;

    if (tox == nullptr) {
        rc = TOXAV_ERR_NEW_NULL;
        goto RETURN;
    }

    if (tox_get_av_object(tox) != nullptr) {
        rc = TOXAV_ERR_NEW_MULTIPLE;
        goto RETURN;
    }

    av = (ToxAV *)calloc(sizeof(ToxAV), 1);

    if (av == nullptr) {
        rc = TOXAV_ERR_NEW_MALLOC;
        goto RETURN;
    }

    if (create_recursive_mutex(av->mutex) != 0) {
        LOGGER_API_WARNING(tox, "Mutex creation failed!");
        rc = TOXAV_ERR_NEW_MALLOC;
        goto RETURN;
    }

    if (create_recursive_mutex(av->toxav_endcall_mutex) != 0) {
        pthread_mutex_destroy(av->mutex);
        LOGGER_API_WARNING(tox, "Mutex creation failed!");
        rc = TOXAV_ERR_NEW_MALLOC;
        goto RETURN;
    }

    av->toxav_mono_time = mono_time_new(nullptr, nullptr);
    av->tox = tox;
    av->msi = msi_new(av->tox);

    if (av->msi == nullptr) {
        pthread_mutex_destroy(av->mutex);
        pthread_mutex_destroy(av->toxav_endcall_mutex);
        rc = TOXAV_ERR_NEW_MALLOC;
        goto RETURN;
    }

    av->interval = 200;
    av->msi->av = av;

    // save Tox object into toxcore
    tox_set_av_object(av->tox, (void *)av);

    rtp_allow_receiving(av->tox);
    bwc_allow_receiving(av->tox);

    msi_register_callback(av->msi, callback_invite, MSI_ON_INVITE);
    msi_register_callback(av->msi, callback_start, MSI_ON_START);
    msi_register_callback(av->msi, callback_end, MSI_ON_END);
    msi_register_callback(av->msi, callback_error, MSI_ON_ERROR);
    msi_register_callback(av->msi, callback_error, MSI_ON_PEERTIMEOUT);
    msi_register_callback(av->msi, callback_capabilites, MSI_ON_CAPABILITIES);

RETURN:

    if (error) {
        *error = rc;
    }

    if (rc != TOXAV_ERR_NEW_OK) {
        free(av);
        av = nullptr;
    }

    return av;
}

void toxav_kill(ToxAV *av)
{
    if (av == nullptr) {
        return;
    }

    pthread_mutex_lock(av->mutex);

    // unregister callbacks
    for (uint8_t i = PACKET_ID_RANGE_LOSSY_AV_START; i <= PACKET_ID_RANGE_LOSSY_AV_END; ++i) {
        tox_callback_friend_lossy_packet_per_pktid(av->tox, nullptr, i);
    }

    rtp_stop_receiving(av->tox);
    bwc_stop_receiving(av->tox);

    /* To avoid possible deadlocks */
    while (av->msi && msi_kill(av->tox, av->msi, nullptr) != 0) {
        pthread_mutex_unlock(av->mutex);
        pthread_mutex_lock(av->mutex);
    }

    /* Msi kill will hang up all calls so just clean these calls */
    if (av->calls) {
        ToxAVCall *it = call_get(av, av->calls_head);

        while (it) {
            call_kill_transmission(it);
            it->msi_call = nullptr; /* msi_kill() frees the call's msi_call handle; which causes #278 */
            it = call_remove(it); /* This will eventually free av->calls */
        }
    }

    // set ToxAV object to NULL in toxcore, to signal ToxAV has been shutdown
    tox_set_av_object(av->tox, nullptr);

    mono_time_free(av->toxav_mono_time);

    pthread_mutex_unlock(av->mutex);
    pthread_mutex_destroy(av->mutex);

    pthread_mutex_lock(av->toxav_endcall_mutex);
    pthread_mutex_unlock(av->toxav_endcall_mutex);
    pthread_mutex_destroy(av->toxav_endcall_mutex);

#ifdef HAVE_H265_ENCODER
    // HINT: to prevent leaks, cleanup x265
    x265_cleanup();
#endif

    free(av);
    av = nullptr;
}

Tox *toxav_get_tox(const ToxAV *av)
{
    return av->tox;
}

uint32_t toxav_iteration_interval(const ToxAV *av)
{
    /* If no call is active interval is 200 */
    return av->calls ? av->interval : 200;
}

void toxav_audio_iterate_seperation(ToxAV *av, bool active)
{
    if (av) {
        pthread_mutex_lock(av->mutex);
        av->toxav_audio_iterate_seperation_active = active;
        pthread_mutex_unlock(av->mutex);
    }
}

void toxav_audio_iterate(ToxAV *av)
{
    pthread_mutex_lock(av->mutex);

    if (av->calls == nullptr) {
        pthread_mutex_unlock(av->mutex);
        return;
    }

    // TODO: this works, but is not future proof
    uint32_t num_friends = (uint32_t)tox_self_get_friend_list_size(av->tox);

    for (uint32_t fid = 0; fid < num_friends; ++fid) {

        ToxAVCall *i = call_get(av,  fid);

        if (i) {
            if (i->active) {

                pthread_mutex_unlock(av->mutex);
                pthread_mutex_lock(i->toxav_call_mutex);
                if ((!i->msi_call) || (i->active == 0))
                {
                    // this call has ended
                }
                else
                {
                    int64_t copy_of_value = i->call_timestamp_difference_to_sender;
                    int video_cap_copy = (int)(i->msi_call->self_capabilities & MSI_CAP_S_VIDEO);

                    uint8_t res_ac = ac_iterate(i->audio,
                                                &(i->last_incoming_audio_frame_rtimestamp),
                                                &(i->last_incoming_audio_frame_ltimestamp),
                                                &(i->last_incoming_video_frame_rtimestamp),
                                                &(i->last_incoming_video_frame_ltimestamp),
                                                &(i->call_timestamp_difference_adjustment),
                                                &(copy_of_value),
                                                video_cap_copy,
                                                &(i->call_video_has_rountrip_time_ms)
                                               );
                }
                pthread_mutex_unlock(i->toxav_call_mutex);
                pthread_mutex_lock(av->mutex);
            }
        }
    }

    pthread_mutex_unlock(av->mutex);
}

void toxav_iterate(ToxAV *av)
{
    pthread_mutex_lock(av->mutex);

    if (av->calls == nullptr) {
        pthread_mutex_unlock(av->mutex);
        return;
    }

    uint64_t start = current_time_monotonic(av->toxav_mono_time);
    int32_t rc = 500;
    uint32_t audio_iterations = 0;

    ToxAVCall *i = av->calls[av->calls_head];

    LOGGER_API_DEBUG(av->tox, "iterate:000:START:h=%d t=%d i=%p", av->calls_head, av->calls_tail, (void *)i);
    uint32_t dummy_counter = 0;
    for (; i; i = i->next) {
        dummy_counter++;

        audio_iterations = 0;

        LOGGER_API_DEBUG(av->tox, "iterate:001:%d:i->active=%d i=%p", dummy_counter, (int)i->active, (void *)i);

        if (i->active) {

            bool audio_iterate_seperation_active = av->toxav_audio_iterate_seperation_active;

            uint32_t fid = i->friend_number;
            MSISession *session = i->msi_call ? i->msi_call->session : nullptr;

            bool is_offline = false;
            if (session) {
                TOX_CONNECTION f_conn_status = tox_friend_get_connection_status(av->tox, fid, nullptr);
                if (f_conn_status == TOX_CONNECTION_NONE) {
                    is_offline = true;
                }
            }

            if (is_offline) {
                LOGGER_API_DEBUG(av->tox, "iterate:004:%d:fnum=%d:is_offline=%d", dummy_counter, fid, is_offline);
                pthread_mutex_unlock(av->mutex);
                bool actually_killed = check_peer_offline_status(av->tox, session, fid);
                pthread_mutex_lock(av->mutex);
                if (actually_killed) {
                    break;
                }
            }

            pthread_mutex_lock(i->toxav_call_mutex);
            pthread_mutex_unlock(av->mutex);

            LOGGER_API_DEBUG(av->tox, "iterate:002:%d:fnum=%d i=%p", dummy_counter, fid, (void *)i);

            if ((!i->msi_call) || (i->active == 0))
            {
                // call has ended
                LOGGER_API_DEBUG(av->tox, "iterate:003:%d:fnum=%d:call has ended", dummy_counter, fid);
                pthread_mutex_unlock(i->toxav_call_mutex);
                pthread_mutex_lock(av->mutex);
                break;
            }

            // ------- ac_iterate for audio -------
            if (!audio_iterate_seperation_active) {
                uint8_t res_ac = ac_iterate(i->audio,
                                            &(i->last_incoming_audio_frame_rtimestamp),
                                            &(i->last_incoming_audio_frame_ltimestamp),
                                            &(i->last_incoming_video_frame_rtimestamp),
                                            &(i->last_incoming_video_frame_ltimestamp),
                                            &(i->call_timestamp_difference_adjustment),
                                            &(i->call_timestamp_difference_to_sender),
                                            (int)(i->msi_call->self_capabilities & MSI_CAP_S_VIDEO),
                                            &(i->call_video_has_rountrip_time_ms)
                                           );

                i->skip_video_flag = 0;
            }

            // ------- ac_iterate for audio -------

            // ------- av_iterate for VIDEO -------

            LOGGER_API_DEBUG(av->tox, "iterate:005:%d:fnum=%d:call->vc_iterate", dummy_counter, fid);
            uint8_t got_video_frame = vc_iterate(i->video, i->av->tox, i->skip_video_flag,
                                                 &(i->last_incoming_audio_frame_rtimestamp),
                                                 &(i->last_incoming_audio_frame_ltimestamp),
                                                 &(i->last_incoming_video_frame_rtimestamp),
                                                 &(i->last_incoming_video_frame_ltimestamp),
                                                 i->bwc,
                                                 &(i->call_timestamp_difference_adjustment),
                                                 &(i->call_timestamp_difference_to_sender),
                                                 &(i->call_video_has_rountrip_time_ms)
                                                );
            // ------- av_iterate for VIDEO -------

#define MIN(a,b) (((a)<(b))?(a):(b))

            if (i->msi_call->self_capabilities & MSI_CAP_R_AUDIO &&
                    i->msi_call->peer_capabilities & MSI_CAP_S_AUDIO) {
                rc = MIN((i->audio->lp_frame_duration - 4), rc);
            }

            if (i->msi_call->self_capabilities & MSI_CAP_R_VIDEO &&
                    i->msi_call->peer_capabilities & MSI_CAP_S_VIDEO) {

                pthread_mutex_lock(i->video->queue_mutex);
                rc = MIN(i->video->lcfd, (uint32_t) rc);
                pthread_mutex_unlock(i->video->queue_mutex);

            }

            pthread_mutex_unlock(i->toxav_call_mutex);
            pthread_mutex_lock(av->mutex);

            /* In case this call is popped from container stop iteration */
            if (call_get(av, fid) != i) {
                LOGGER_API_DEBUG(av->tox, "iterate:077:pop:fnum=%d:h=%d t=%d", fid, av->calls_head, av->calls_tail);
                break;
            }

        }
    }

    av->interval = rc < av->dmssa ? 0 : (rc - av->dmssa);
    av->dmsst += current_time_monotonic(av->toxav_mono_time) - start;

    if (++av->dmssc == 3) {
        av->dmssa = av->dmsst / 3 + 5; /* NOTE Magic Offset 5 for precision */
        av->dmssc = 0;
        av->dmsst = 0;
    }

    LOGGER_API_DEBUG(av->tox, "iterate:099:END:h=%d t=%d", av->calls_head, av->calls_tail);

    pthread_mutex_unlock(av->mutex);
}

bool toxav_call(ToxAV *av, uint32_t friend_number, uint32_t audio_bit_rate, uint32_t video_bit_rate,
                Toxav_Err_Call *error)
{
    Toxav_Err_Call rc = TOXAV_ERR_CALL_OK;
    ToxAVCall *call;

    pthread_mutex_lock(av->mutex);

    if ((audio_bit_rate && audio_bit_rate_invalid(audio_bit_rate))
            || (video_bit_rate && video_bit_rate_invalid(video_bit_rate))) {
        rc = TOXAV_ERR_CALL_INVALID_BIT_RATE;
        goto RETURN;
    }

    call = call_new(av, friend_number, &rc);

    if (call == nullptr) {
        goto RETURN;
    }

    call->audio_bit_rate = audio_bit_rate;
    call->video_bit_rate = video_bit_rate;

    call->video_bit_rate_not_yet_set = call->video_bit_rate;

    call->previous_self_capabilities = MSI_CAP_R_AUDIO | MSI_CAP_R_VIDEO;
    call->previous_self_capabilities |= audio_bit_rate > 0 ? MSI_CAP_S_AUDIO : 0;
    call->previous_self_capabilities |= video_bit_rate > 0 ? MSI_CAP_S_VIDEO : 0;

    if (msi_invite(av->msi, &call->msi_call, friend_number, call->previous_self_capabilities) != 0) {
        call_remove(call);
        rc = TOXAV_ERR_CALL_SYNC;
        goto RETURN;
    }

    call->msi_call->av_call = call;

RETURN:
    pthread_mutex_unlock(av->mutex);

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_CALL_OK;
}

void toxav_callback_call(ToxAV *av, toxav_call_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->ccb = callback;
    av->ccb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

int toxav_friend_exists(const Tox *tox, int32_t friendnumber)
{
    if (tox) {
        bool res = tox_friend_exists(tox, friendnumber);

        if (res) {
            return 1;
        } else {
            return 0;
        }
    }

    return 0;
}

void toxav_callback_call_comm(ToxAV *av, toxav_call_comm_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->call_comm_cb = callback;
    av->call_comm_cb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

bool toxav_answer(ToxAV *av, uint32_t friend_number, uint32_t audio_bit_rate, uint32_t video_bit_rate,
                  Toxav_Err_Answer *error)
{
    pthread_mutex_lock(av->mutex);

    Toxav_Err_Answer rc = TOXAV_ERR_ANSWER_OK;
    ToxAVCall *call;

    LOGGER_API_DEBUG(av->tox, "answer:fnum=%d", friend_number);

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        LOGGER_API_WARNING(av->tox, "answer:fnum=%d:TOXAV_ERR_ANSWER_FRIEND_NOT_FOUND", friend_number);
        rc = TOXAV_ERR_ANSWER_FRIEND_NOT_FOUND;
        goto RETURN;
    }

    if ((audio_bit_rate && audio_bit_rate_invalid(audio_bit_rate))
            || (video_bit_rate && video_bit_rate_invalid(video_bit_rate))
       ) {
        LOGGER_API_WARNING(av->tox, "answer:fnum=%d:TOXAV_ERR_ANSWER_INVALID_BIT_RATE", friend_number);
        rc = TOXAV_ERR_ANSWER_INVALID_BIT_RATE;
        goto RETURN;
    }

    call = call_get(av, friend_number);

    if (call == nullptr || call->active) {
        LOGGER_API_WARNING(av->tox, "answer:fnum=%d:TOXAV_ERR_ANSWER_FRIEND_NOT_CALLING", friend_number);
        rc = TOXAV_ERR_ANSWER_FRIEND_NOT_CALLING;
        goto RETURN;
    }

    if (!call_prepare_transmission(call)) {
        LOGGER_API_WARNING(av->tox, "answer:fnum=%d:TOXAV_ERR_ANSWER_CODEC_INITIALIZATION", friend_number);
        rc = TOXAV_ERR_ANSWER_CODEC_INITIALIZATION;
        goto RETURN;
    }

    call->audio_bit_rate = audio_bit_rate;
    call->video_bit_rate = video_bit_rate;
    call->video_bit_rate_not_yet_set = call->video_bit_rate;

    call->previous_self_capabilities = MSI_CAP_R_AUDIO | MSI_CAP_R_VIDEO;

    call->previous_self_capabilities |= audio_bit_rate > 0 ? MSI_CAP_S_AUDIO : 0;
    call->previous_self_capabilities |= video_bit_rate > 0 ? MSI_CAP_S_VIDEO : 0;

    if (msi_answer(call->msi_call, call->previous_self_capabilities) != 0) {
        LOGGER_API_WARNING(av->tox, "answer:fnum=%d:TOXAV_ERR_ANSWER_SYNC", friend_number);
        rc = TOXAV_ERR_ANSWER_SYNC;
    }

RETURN:
    pthread_mutex_unlock(av->mutex);

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_ANSWER_OK;
}

void toxav_callback_call_state(ToxAV *av, toxav_call_state_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->scb = callback;
    av->scb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

bool toxav_call_control(ToxAV *av, uint32_t friend_number, Toxav_Call_Control control, Toxav_Err_Call_Control *error)
{
    // HINT: avoid a crash
    if (!av)
    {
        Toxav_Err_Call_Control rc2 = TOXAV_ERR_CALL_CONTROL_FRIEND_NOT_IN_CALL;
        if (error) {
            *error = rc2;
        }

        return rc2 == TOXAV_ERR_CALL_CONTROL_OK;
    }
    // HINT: avoid a crash

    pthread_mutex_lock(av->mutex);
    Toxav_Err_Call_Control rc = TOXAV_ERR_CALL_CONTROL_OK;
    ToxAVCall *call;

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_CALL_CONTROL_FRIEND_NOT_FOUND;
        goto RETURN;
    }

    call = call_get(av, friend_number);

    if (call == nullptr || (!call->active && control != TOXAV_CALL_CONTROL_CANCEL)) {
        rc = TOXAV_ERR_CALL_CONTROL_FRIEND_NOT_IN_CALL;
        goto RETURN;
    }

    switch (control) {
        case TOXAV_CALL_CONTROL_RESUME: {
            /* Only act if paused and had media transfer active before */
            if (call->msi_call->self_capabilities == 0 &&
                    call->previous_self_capabilities) {

                if (msi_change_capabilities(call->msi_call,
                                            call->previous_self_capabilities) == -1) {
                    rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                    goto RETURN;
                }

                rtp_allow_receiving_mark(av->tox, call->audio_rtp);
                rtp_allow_receiving_mark(av->tox, call->video_rtp);
            } else {
                rc = TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION;
                goto RETURN;
            }
        }
        break;

        case TOXAV_CALL_CONTROL_PAUSE: {
            /* Only act if not already paused */
            if (call->msi_call->self_capabilities) {
                call->previous_self_capabilities = call->msi_call->self_capabilities;

                if (msi_change_capabilities(call->msi_call, 0) == -1) {
                    rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                    goto RETURN;
                }

                rtp_stop_receiving_mark(av->tox, call->audio_rtp);
                rtp_stop_receiving_mark(av->tox, call->video_rtp);
            } else {
                rc = TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION;
                goto RETURN;
            }
        }
        break;

        case TOXAV_CALL_CONTROL_CANCEL: {
            /* Hang up */
            pthread_mutex_lock(call->toxav_call_mutex);

            if (msi_hangup(call->msi_call) != 0) {
                rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                pthread_mutex_unlock(call->toxav_call_mutex);
                goto RETURN;
            }

            call->msi_call = nullptr;
            pthread_mutex_unlock(call->toxav_call_mutex);

            /* No mather the case, terminate the call */
            call_kill_transmission(call);
            call_remove(call);
        }
        break;

        case TOXAV_CALL_CONTROL_MUTE_AUDIO: {
            if (call->msi_call->self_capabilities & MSI_CAP_R_AUDIO) {
                if (msi_change_capabilities(call->msi_call, call->
                                            msi_call->self_capabilities ^ MSI_CAP_R_AUDIO) == -1) {
                    rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                    goto RETURN;
                }

                rtp_stop_receiving_mark(av->tox, call->audio_rtp);
            } else {
                rc = TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION;
                goto RETURN;
            }
        }
        break;

        case TOXAV_CALL_CONTROL_UNMUTE_AUDIO: {
            if (call->msi_call->self_capabilities ^ MSI_CAP_R_AUDIO) {
                if (msi_change_capabilities(call->msi_call, call->
                                            msi_call->self_capabilities | MSI_CAP_R_AUDIO) == -1) {
                    rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                    goto RETURN;
                }

                rtp_allow_receiving_mark(av->tox, call->audio_rtp);
            } else {
                rc = TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION;
                goto RETURN;
            }
        }
        break;

        case TOXAV_CALL_CONTROL_HIDE_VIDEO: {
            if (call->msi_call->self_capabilities & MSI_CAP_R_VIDEO) {
                if (msi_change_capabilities(call->msi_call, call->
                                            msi_call->self_capabilities ^ MSI_CAP_R_VIDEO) == -1) {
                    rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                    goto RETURN;
                }

                rtp_stop_receiving_mark(av->tox, call->video_rtp);
            } else {
                rc = TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION;
                goto RETURN;
            }
        }
        break;

        case TOXAV_CALL_CONTROL_SHOW_VIDEO: {
            if (call->msi_call->self_capabilities ^ MSI_CAP_R_VIDEO) {
                if (msi_change_capabilities(call->msi_call, call->
                                            msi_call->self_capabilities | MSI_CAP_R_VIDEO) == -1) {
                    rc = TOXAV_ERR_CALL_CONTROL_SYNC;
                    goto RETURN;
                }

                rtp_allow_receiving_mark(av->tox, call->video_rtp);
            } else {
                rc = TOXAV_ERR_CALL_CONTROL_INVALID_TRANSITION;
                goto RETURN;
            }
        }
        break;
    }

RETURN:
    pthread_mutex_unlock(av->mutex);

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_CALL_CONTROL_OK;
}

bool toxav_option_set(ToxAV *av, uint32_t friend_number, TOXAV_OPTIONS_OPTION option, int32_t value,
                      TOXAV_ERR_OPTION_SET *error)
{
    TOXAV_ERR_OPTION_SET rc = TOXAV_ERR_OPTION_SET_OK;

    ToxAVCall *call;

    LOGGER_API_DEBUG(av->tox, "toxav_option_set:1 %d %d", (int)option, (int)value);

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        LOGGER_API_DEBUG(av->tox, "toxav_friend_exists:NO");
        rc = TOXAV_ERR_OPTION_SET_OTHER_ERROR;
        goto END;
    }

    pthread_mutex_lock(av->mutex);
    call = call_get(av, friend_number);

    if (call == NULL || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        LOGGER_API_DEBUG(av->tox, "NO active call");
        rc = TOXAV_ERR_OPTION_SET_OTHER_ERROR;
        goto END;
    }

    if (pthread_mutex_trylock(call->toxav_call_mutex) != 0) {
        pthread_mutex_unlock(av->mutex);
        LOGGER_API_DEBUG(av->tox, "pthread_mutex_trylock failed");
        rc = TOXAV_ERR_OPTION_SET_OTHER_ERROR;
        goto END;
    }

    LOGGER_API_DEBUG(av->tox, "toxav_option_set:2 %d %d", (int)option, (int)value);

    if (option == TOXAV_ENCODER_CPU_USED) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_encoder_cpu_used == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder cpu_used already set to: %d", (int)value);
        } else {
            vc->video_encoder_cpu_used_prev = vc->video_encoder_cpu_used;
            vc->video_encoder_cpu_used = (int32_t)value;
            LOGGER_API_WARNING(av->tox, "video encoder setting cpu_used to: %d", (int)value);
        }
    } else if (option == TOXAV_CLIENT_VIDEO_CAPTURE_DELAY_MS) {
        VCSession *vc = (VCSession *)call->video;

        if (((int32_t)value >= 0)
                && ((int32_t)value <= 10000)) {
            vc->client_video_capture_delay_ms = (int32_t)value;
        }
    } else if (option == TOXAV_ENCODER_CODEC_USED) {
        VCSession *vc = (VCSession *)call->video;

        if (((int32_t)value >= TOXAV_ENCODER_CODEC_USED_VP8)
                && ((int32_t)value <= TOXAV_ENCODER_CODEC_USED_H265)) {

#ifndef HAVE_H265_ENCODER
            if ((int32_t)value == TOXAV_ENCODER_CODEC_USED_H265) {

                pthread_mutex_unlock(call->toxav_call_mutex);
                pthread_mutex_unlock(av->mutex);
                LOGGER_API_WARNING(av->tox, "trying to set H265 encoder when no H265 encoder is available in this toxcore library");
                rc = TOXAV_ERR_OPTION_SET_OTHER_ERROR;
                goto END;
            }
#endif

            if (vc->video_encoder_coded_used == (int32_t)value) {
                LOGGER_API_WARNING(av->tox, "video video_encoder_coded_used already set to: %d", (int)value);
            } else {
                vc->video_encoder_coded_used_prev = vc->video_encoder_coded_used;
                vc->video_encoder_coded_used = (int32_t)value;
                LOGGER_API_WARNING(av->tox, "video video_encoder_coded_used to: %d", (int)value);
            }
        }
    } else if (option == TOXAV_CLIENT_INPUT_VIDEO_ORIENTATION) {
        VCSession *vc = (VCSession *)call->video;

        if (((int32_t)value >= TOXAV_CLIENT_INPUT_VIDEO_ORIENTATION_0)
                && ((int32_t)value <= TOXAV_CLIENT_INPUT_VIDEO_ORIENTATION_270)) {

            if (vc->video_encoder_frame_orientation_angle == (int32_t)value) {
                LOGGER_API_WARNING(av->tox, "video video_encoder_frame_orientation_angle already set to: %d", (int)value);
            } else {
                vc->video_encoder_frame_orientation_angle = (int32_t)value;
                LOGGER_API_WARNING(av->tox, "video video_encoder_frame_orientation_angle to: %d", (int)value);
            }
        }
    } else if (option == TOXAV_ENCODER_VP8_QUALITY) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_encoder_vp8_quality == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder vp8_quality already set to: %d", (int)value);
        } else {
            vc->video_encoder_vp8_quality_prev = vc->video_encoder_vp8_quality;
            vc->video_encoder_vp8_quality = (int32_t)value;

            if (vc->video_encoder_vp8_quality == TOXAV_ENCODER_VP8_QUALITY_HIGH) {
                vc->video_rc_max_quantizer_prev = vc->video_rc_max_quantizer;
                vc->video_rc_min_quantizer_prev = vc->video_rc_min_quantizer;
                vc->video_rc_max_quantizer = TOXAV_ENCODER_VP8_RC_MAX_QUANTIZER_HIGH;
                vc->video_rc_min_quantizer = TOXAV_ENCODER_VP8_RC_MIN_QUANTIZER_HIGH;
            } else {
                vc->video_rc_max_quantizer_prev = vc->video_rc_max_quantizer;
                vc->video_rc_min_quantizer_prev = vc->video_rc_min_quantizer;
                vc->video_rc_max_quantizer = TOXAV_ENCODER_VP8_RC_MAX_QUANTIZER_NORMAL;
                vc->video_rc_min_quantizer = TOXAV_ENCODER_VP8_RC_MIN_QUANTIZER_NORMAL;
            }

            LOGGER_API_WARNING(av->tox, "video encoder setting vp8_quality to: %d", (int)value);
        }
    } else if (option == TOXAV_ENCODER_RC_MAX_QUANTIZER) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_rc_max_quantizer == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder rc_max_quantizer already set to: %d", (int)value);
        } else {
            if ((value >= AV_BUFFERING_MS_MIN) && (value <= AV_BUFFERING_MS_MAX)) {
                vc->video_rc_max_quantizer_prev = vc->video_rc_max_quantizer;
                vc->video_rc_max_quantizer = (int32_t)value;
                LOGGER_API_WARNING(av->tox, "video encoder setting rc_max_quantizer to: %d", (int)value);
            }
        }
    } else if (option == TOXAV_DECODER_VIDEO_ADD_DELAY_MS) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_decoder_add_delay_ms == (int32_t)value) {
            LOGGER_API_DEBUG(av->tox, "video decoder video_decoder_add_delay_ms already set to: %d", (int)value);
        } else {

            if (((int32_t)value < -650) || ((int32_t)value > 350)) {
                LOGGER_API_DEBUG(av->tox, "video decoder video_decoder_add_delay_ms value outside of valid range: %d", (int)value);
            } else {
                vc->video_decoder_add_delay_ms = (int32_t)value;
            }
        }
    } else if (option == TOXAV_DECODER_VIDEO_BUFFER_MS) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_decoder_buffer_ms == (int32_t)value) {
            LOGGER_API_DEBUG(av->tox, "video decoder video_decoder_buffer_ms already set to: %d", (int)value);
        } else {
            if (((int32_t)value < 0) || ((int32_t)value > 2000)) {
                LOGGER_API_DEBUG(av->tox, "video decoder video_decoder_buffer_ms value outside of valid range: %d", (int)value);
            } else {
                vc->video_decoder_buffer_ms = (int32_t)value;
            }

            LOGGER_API_WARNING(av->tox, "video decoder setting video_decoder_buffer_ms to: %d", (int)value);
        }
    } else if (option == TOXAV_ENCODER_VIDEO_MAX_BITRATE) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_max_bitrate == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder video_max_bitrate already set to: %d", (int)value);
        } else {
            vc->video_max_bitrate = (int32_t)value;

            if (call->video_bit_rate > (uint32_t)vc->video_max_bitrate) {
                call->video_bit_rate = (uint32_t)vc->video_max_bitrate;
                call->video_bit_rate_not_yet_set = call->video_bit_rate;
            }

            LOGGER_API_WARNING(av->tox, "video encoder setting video_max_bitrate to: %d", (int)value);
        }
    } else if (option == TOXAV_ENCODER_VIDEO_MIN_BITRATE) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_min_bitrate == (int32_t)value) {
                    LOGGER_API_WARNING(av->tox, "video encoder video_min_bitrate already set to: %d", (int)value);
        } else {
            vc->video_min_bitrate = (int32_t)value;

            if (call->video_bit_rate < (uint32_t)vc->video_min_bitrate) {
                call->video_bit_rate = (uint32_t)vc->video_min_bitrate;
                call->video_bit_rate_not_yet_set = call->video_bit_rate;
            }

            LOGGER_API_WARNING(av->tox, "video encoder setting video_min_bitrate to: %d", (int)value);
        }
    } else if (option == TOXAV_ENCODER_VIDEO_BITRATE_AUTOSET) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_bitrate_autoset == (uint8_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder video_bitrate_autoset already set to: %d", (int)value);
        } else {
            vc->video_bitrate_autoset = (uint8_t)value;
            LOGGER_API_WARNING(av->tox, "video encoder setting video_bitrate_autoset to: %d", (int)value);
        }
    } else if (option == TOXAV_ENCODER_KF_METHOD) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_keyframe_method == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder keyframe_method already set to: %d", (int)value);
        } else {
            vc->video_keyframe_method_prev = vc->video_keyframe_method;
            vc->video_keyframe_method = (int32_t)value;
            LOGGER_API_WARNING(av->tox, "video encoder setting keyframe_method to: %d", (int)value);
        }
    } else if (option == TOXAV_ENCODER_RC_MIN_QUANTIZER) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_rc_min_quantizer == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder video_rc_min_quantizer already set to: %d", (int)value);
        } else {
            vc->video_rc_min_quantizer_prev = vc->video_rc_min_quantizer;
            vc->video_rc_min_quantizer = (int32_t)value;
            LOGGER_API_WARNING(av->tox, "video encoder setting video_rc_min_quantizer to: %d", (int)value);
        }
    } else if (option == TOXAV_DECODER_ERROR_CONCEALMENT) {
        VCSession *vc = (VCSession *)call->video;

        if (vc->video_decoder_error_concealment == (int32_t)value) {
            LOGGER_API_WARNING(av->tox, "video encoder video_decoder_error_concealment already set to: %d", (int)value);
        } else {
            vc->video_decoder_error_concealment_prev = vc->video_decoder_error_concealment;
            vc->video_decoder_error_concealment = (int32_t)value;
            LOGGER_API_WARNING(av->tox, "video encoder setting video_decoder_error_concealment to: %d", (int)value);
        }
    }

    pthread_mutex_unlock(call->toxav_call_mutex);
    pthread_mutex_unlock(av->mutex);
END:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_OPTION_SET_OK;
}

bool toxav_video_set_bit_rate(ToxAV *av, uint32_t friend_number, uint32_t video_bit_rate,
                              Toxav_Err_Bit_Rate_Set *error)
{
    Toxav_Err_Bit_Rate_Set rc = TOXAV_ERR_BIT_RATE_SET_OK;
    ToxAVCall *call;

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_FOUND;
        goto RETURN;
    }

    if (video_bit_rate > 0 && video_bit_rate_invalid(video_bit_rate)) {
        rc = TOXAV_ERR_BIT_RATE_SET_INVALID_BIT_RATE;
        goto RETURN;
    }

    pthread_mutex_lock(av->mutex);
    call = call_get(av, friend_number);

    if (call == nullptr || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_IN_CALL;
        goto RETURN;
    }

    LOGGER_API_DEBUG(av->tox, "Setting new video bitrate to: %d", video_bit_rate);

    if (call->video_bit_rate == video_bit_rate) {
        LOGGER_API_DEBUG(av->tox, "Video bitrate already set to: %d", video_bit_rate);
    } else if (video_bit_rate == 0) {
        LOGGER_API_DEBUG(av->tox, "Turned off video sending");

        /* Video sending is turned off; notify peer */
        if (msi_change_capabilities(call->msi_call, call->msi_call->
                                    self_capabilities ^ MSI_CAP_S_VIDEO) != 0) {
            pthread_mutex_unlock(av->mutex);
            rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
            goto RETURN;
        }

        call->video_bit_rate = 0;
        call->video_bit_rate_not_yet_set = call->video_bit_rate;
    } else {
        pthread_mutex_lock(call->toxav_call_mutex);

        if (call->video_bit_rate == 0) {
            LOGGER_API_DEBUG(av->tox, "Turned on video sending");

            /* The video has been turned off before this */
            if (msi_change_capabilities(call->msi_call, call->
                                        msi_call->self_capabilities | MSI_CAP_S_VIDEO) != 0) {
                pthread_mutex_unlock(call->toxav_call_mutex);
                pthread_mutex_unlock(av->mutex);
                rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
                goto RETURN;
            }
        } else {
            LOGGER_API_DEBUG(av->tox, "Set new video bit rate %d", video_bit_rate);
        }

        call->video_bit_rate = video_bit_rate;
        call->video_bit_rate_not_yet_set = call->video_bit_rate;
        pthread_mutex_unlock(call->toxav_call_mutex);
    }

    pthread_mutex_unlock(av->mutex);
RETURN:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_BIT_RATE_SET_OK;
}

bool toxav_audio_set_bit_rate(ToxAV *av, uint32_t friend_number, uint32_t audio_bit_rate,
                              Toxav_Err_Bit_Rate_Set *error)
{
    Toxav_Err_Bit_Rate_Set rc = TOXAV_ERR_BIT_RATE_SET_OK;
    ToxAVCall *call;

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_FOUND;
        goto RETURN;
    }

    if (audio_bit_rate > 0 && audio_bit_rate_invalid(audio_bit_rate)) {
        rc = TOXAV_ERR_BIT_RATE_SET_INVALID_BIT_RATE;
        goto RETURN;
    }

    pthread_mutex_lock(av->mutex);
    call = call_get(av, friend_number);

    if (call == nullptr || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_IN_CALL;
        goto RETURN;
    }

    LOGGER_API_DEBUG(av->tox, "Setting new audio bitrate to: %d", audio_bit_rate);

    if (call->audio_bit_rate == audio_bit_rate) {
        LOGGER_API_DEBUG(av->tox, "Audio bitrate already set to: %d", audio_bit_rate);
    } else if (audio_bit_rate == 0) {
        LOGGER_API_DEBUG(av->tox, "Turned off audio sending");

        if (msi_change_capabilities(call->msi_call, call->msi_call->
                                    self_capabilities ^ MSI_CAP_S_AUDIO) != 0) {
            pthread_mutex_unlock(av->mutex);
            rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
            goto RETURN;
        }

        /* Audio sending is turned off; notify peer */
        call->audio_bit_rate = 0;
    } else {
        pthread_mutex_lock(call->toxav_call_mutex);

        if (call->audio_bit_rate == 0) {
            LOGGER_API_DEBUG(av->tox, "Turned on audio sending");

            /* The audio has been turned off before this */
            if (msi_change_capabilities(call->msi_call, call->
                                        msi_call->self_capabilities | MSI_CAP_S_AUDIO) != 0) {
                pthread_mutex_unlock(call->toxav_call_mutex);
                pthread_mutex_unlock(av->mutex);
                rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
                goto RETURN;
            }
        } else {
            LOGGER_API_DEBUG(av->tox, "Set new audio bit rate %d", audio_bit_rate);
        }

        call->audio_bit_rate = audio_bit_rate;
        pthread_mutex_unlock(call->toxav_call_mutex);
    }

    pthread_mutex_unlock(av->mutex);
RETURN:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_BIT_RATE_SET_OK;
}

bool toxav_bit_rate_set(ToxAV *av, uint32_t friend_number, int32_t audio_bit_rate,
                        int32_t video_bit_rate, TOXAV_ERR_BIT_RATE_SET *error)
{
    TOXAV_ERR_BIT_RATE_SET rc = TOXAV_ERR_BIT_RATE_SET_OK;
    ToxAVCall *call;

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_FOUND;
        goto END;
    }

    if (audio_bit_rate > 0 && audio_bit_rate_invalid(audio_bit_rate)) {
        rc = TOXAV_ERR_BIT_RATE_SET_INVALID_BIT_RATE;
        goto END;
    }

    if (video_bit_rate > 0 && video_bit_rate_invalid(video_bit_rate)) {
        rc = TOXAV_ERR_BIT_RATE_SET_INVALID_BIT_RATE;
        goto END;
    }

    pthread_mutex_lock(av->mutex);
    call = call_get(av, friend_number);

    if (call == NULL || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_BIT_RATE_SET_FRIEND_NOT_IN_CALL;
        goto END;
    }

    if (audio_bit_rate >= 0) {
        LOGGER_API_DEBUG(av->tox, "Setting new audio bitrate to: %d", audio_bit_rate);

        if (call->audio_bit_rate == (uint32_t)audio_bit_rate) {
            LOGGER_API_DEBUG(av->tox, "Audio bitrate already set to: %d", audio_bit_rate);
        } else if (audio_bit_rate == 0) {
            LOGGER_API_DEBUG(av->tox, "Turned off audio sending");

            if (msi_change_capabilities(call->msi_call, call->msi_call->
                                        self_capabilities ^ MSI_CAP_S_AUDIO) != 0) {
                pthread_mutex_unlock(av->mutex);
                rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
                goto END;
            }

            /* Audio sending is turned off; notify peer */
            call->audio_bit_rate = 0;
        } else {
            pthread_mutex_lock(call->toxav_call_mutex);

            if (call->audio_bit_rate == 0) {
                LOGGER_API_DEBUG(av->tox, "Turned on audio sending");

                /* The audio has been turned off before this */
                if (msi_change_capabilities(call->msi_call, call->
                                            msi_call->self_capabilities | MSI_CAP_S_AUDIO) != 0) {
                    pthread_mutex_unlock(call->toxav_call_mutex);
                    pthread_mutex_unlock(av->mutex);
                    rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
                    goto END;
                }
            } else {
                LOGGER_API_DEBUG(av->tox, "Set new audio bit rate %d", audio_bit_rate);
            }

            call->audio_bit_rate = audio_bit_rate;
            pthread_mutex_unlock(call->toxav_call_mutex);
        }
    }

    if (video_bit_rate >= 0) {
        LOGGER_API_DEBUG(av->tox, "Setting new video bitrate to: %d", video_bit_rate);

        if (call->video_bit_rate == (uint32_t)video_bit_rate) {
            LOGGER_API_DEBUG(av->tox, "Video bitrate already set to: %d", video_bit_rate);
        } else if (video_bit_rate == 0) {
            LOGGER_API_DEBUG(av->tox, "Turned off video sending");

            /* Video sending is turned off; notify peer */
            if (msi_change_capabilities(call->msi_call, call->msi_call->
                                        self_capabilities ^ MSI_CAP_S_VIDEO) != 0) {
                pthread_mutex_unlock(av->mutex);
                rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
                goto END;
            }

            call->video_bit_rate = 0;
            call->video_bit_rate_not_yet_set = call->video_bit_rate;
        } else {
            pthread_mutex_lock(call->toxav_call_mutex);

            if (call->video_bit_rate == 0) {
                LOGGER_API_DEBUG(av->tox, "Turned on video sending");

                /* The video has been turned off before this */
                if (msi_change_capabilities(call->msi_call, call->
                                            msi_call->self_capabilities | MSI_CAP_S_VIDEO) != 0) {
                    pthread_mutex_unlock(call->toxav_call_mutex);
                    pthread_mutex_unlock(av->mutex);
                    rc = TOXAV_ERR_BIT_RATE_SET_SYNC;
                    goto END;
                }
            } else {
                LOGGER_API_DEBUG(av->tox, "Set new video bit rate %d", video_bit_rate);
            }

            call->video_bit_rate = video_bit_rate;
            call->video_bit_rate_not_yet_set = call->video_bit_rate;

            LOGGER_API_ERROR(av->tox, "toxav_bit_rate_set:vb=%d", (int)video_bit_rate);

            pthread_mutex_unlock(call->toxav_call_mutex);
        }
    }

    pthread_mutex_unlock(av->mutex);
END:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_BIT_RATE_SET_OK;
}

void toxav_callback_bit_rate_status(ToxAV *av, toxav_bit_rate_status_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->bcb = callback;
    av->bcb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}


void toxav_callback_audio_bit_rate(ToxAV *av, toxav_audio_bit_rate_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->abcb = callback;
    av->abcb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

void toxav_callback_video_bit_rate(ToxAV *av, toxav_video_bit_rate_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->vbcb = callback;
    av->vbcb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

bool toxav_audio_send_frame(ToxAV *av, uint32_t friend_number, const int16_t *pcm, size_t sample_count,
                            uint8_t channels, uint32_t sampling_rate, Toxav_Err_Send_Frame *error)
{
    return toxav_audio_send_frame_age(av, friend_number, pcm, sample_count, channels, sampling_rate, error, 0);
}

bool toxav_audio_send_frame_age(ToxAV *av, uint32_t friend_number, const int16_t *pcm, size_t sample_count,
                            uint8_t channels, uint32_t sampling_rate, Toxav_Err_Send_Frame *error, int32_t age_ms)
{
    Toxav_Err_Send_Frame rc = TOXAV_ERR_SEND_FRAME_OK;
    ToxAVCall *call;

    // add the time the data has already aged (in the client)
    uint64_t audio_frame_record_timestamp = 0;
    uint64_t mono_now = current_time_monotonic(av->toxav_mono_time);
    if (age_ms <= 0)
    {
        audio_frame_record_timestamp = mono_now - age_ms;
    }
    else
    {
        if (mono_now <= age_ms)
        {
            audio_frame_record_timestamp = mono_now;
        }
        else
        {
            audio_frame_record_timestamp = mono_now - age_ms;
        }
    }

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_SEND_FRAME_FRIEND_NOT_FOUND;
        goto RETURN;
    }

    if (pthread_mutex_trylock(av->mutex) != 0) {
        rc = TOXAV_ERR_SEND_FRAME_SYNC;
        goto RETURN;
    }

    call = call_get(av, friend_number);

    if (call == nullptr || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_SEND_FRAME_FRIEND_NOT_IN_CALL;
        goto RETURN;
    }

    if (call->audio_bit_rate == 0 ||
            !(call->msi_call->self_capabilities & MSI_CAP_S_AUDIO) ||
            !(call->msi_call->peer_capabilities & MSI_CAP_R_AUDIO)) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_SEND_FRAME_PAYLOAD_TYPE_DISABLED;
        goto RETURN;
    }

    pthread_mutex_lock(call->mutex_audio);
    pthread_mutex_unlock(av->mutex);

    if (pcm == nullptr) {
        pthread_mutex_unlock(call->mutex_audio);
        rc = TOXAV_ERR_SEND_FRAME_NULL;
        goto RETURN;
    }

    if (channels > 2) {
        pthread_mutex_unlock(call->mutex_audio);
        rc = TOXAV_ERR_SEND_FRAME_INVALID;
        goto RETURN;
    }

    { /* Encode and send */
        if (ac_reconfigure_encoder(call->audio, call->audio_bit_rate * 1000, sampling_rate, channels) != 0) {
            pthread_mutex_unlock(call->mutex_audio);
            LOGGER_API_WARNING(av->tox, "Failed reconfigure audio encoder");
            rc = TOXAV_ERR_SEND_FRAME_INVALID;
            goto RETURN;
        }

        VLA(uint8_t, dest, sample_count + sizeof(sampling_rate)); /* This is more than enough always */

        sampling_rate = net_htonl(sampling_rate);

        memcpy(dest, &sampling_rate, sizeof(sampling_rate));
        int vrc = opus_encode(call->audio->encoder, pcm, sample_count,
                              dest + sizeof(sampling_rate), SIZEOF_VLA(dest) - sizeof(sampling_rate));

        if (vrc < 0) {
            LOGGER_API_DEBUG(av->tox, "Failed to encode frame %s", opus_strerror(vrc));
            pthread_mutex_unlock(call->mutex_audio);
            rc = TOXAV_ERR_SEND_FRAME_INVALID;
            goto RETURN;
        }

#if defined(AUDIO_DEBUGGING_SIMULATE_SOME_DATA_LOSS)
        // set last part of audio frame to all zeros
        size_t ten_percent_size = ((size_t)vrc / 10);
        size_t start_offset = ((size_t)vrc - ten_percent_size - 1);
        memset((dest + 4 + start_offset), (int)0, ten_percent_size);
        LOGGER_API_WARNING(av->tox, "* audio packet set some ZERO data at the end *");
#endif

#if defined(AUDIO_DEBUGGING_SKIP_FRAMES)
        // skip sending some audio frames
        _debug_count_sent_audio_frames++;

        if (_debug_count_sent_audio_frames > _debug_skip_every_x_audio_frame) {
            call->audio_rtp->sequnum++;
            LOGGER_API_WARNING(av->tox, "* audio packet sending SKIPPED * %d", (int)call->audio_rtp->sequnum);
            _debug_count_sent_audio_frames = 0;
        } else {
#endif
            LOGGER_API_DEBUG(av->tox, "audio packet record time: seqnum=%d %d", (int)call->audio_rtp->sequnum,
                         (int)audio_frame_record_timestamp);

            uint16_t seq_num_save = call->audio_rtp->sequnum;

            if (rtp_send_data(call->audio_rtp, dest,
                              vrc + sizeof(sampling_rate),
                              false,
                              audio_frame_record_timestamp,
                              VIDEO_FRAGMENT_NUM_NO_FRAG,
                              0,
                              call->audio_bit_rate,
                              0,
                              0,
                              nullptr) != 0) {
                LOGGER_API_DEBUG(av->tox, "Failed to send audio packet");
                rc = TOXAV_ERR_SEND_FRAME_RTP_FAILED;
            }

#if defined(AUDIO_DEBUGGING_SKIP_FRAMES)
        }
#endif

    }

    pthread_mutex_unlock(call->mutex_audio);

RETURN:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_SEND_FRAME_OK;
}


/* --- VIDEO EN-CODING happens here --- */
/* --- VIDEO EN-CODING happens here --- */
/* --- VIDEO EN-CODING happens here --- */
bool toxav_video_send_frame(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height, const uint8_t *y,
                            const uint8_t *u, const uint8_t *v, TOXAV_ERR_SEND_FRAME *error)
{
    return toxav_video_send_frame_age(av, friend_number, width, height, y, u, v, error, 0);
}

bool toxav_video_send_frame_age(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height, const uint8_t *y,
                                const uint8_t *u, const uint8_t *v, TOXAV_ERR_SEND_FRAME *error, int32_t age_ms)
{
    TOXAV_ERR_SEND_FRAME rc = TOXAV_ERR_SEND_FRAME_OK;
    ToxAVCall *call;

    // add the time the data has already aged (in the client)
    uint64_t video_frame_record_timestamp = 0;
    uint64_t mono_now = current_time_monotonic(av->toxav_mono_time);
    if (age_ms <= 0)
    {
        video_frame_record_timestamp = mono_now - age_ms;
    }
    else
    {
        if (mono_now <= age_ms)
        {
            video_frame_record_timestamp = mono_now;
        }
        else
        {
            video_frame_record_timestamp = mono_now - age_ms;
        }
    }

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_SEND_FRAME_FRIEND_NOT_FOUND;
        goto END;
    }

    if (pthread_mutex_trylock(av->mutex) != 0) {
        rc = TOXAV_ERR_SEND_FRAME_SYNC;
        goto END;
    }

    call = call_get(av, friend_number);

    if (call == NULL || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_SEND_FRAME_FRIEND_NOT_IN_CALL;
        goto END;
    }

    if (call->video_bit_rate == 0 ||
            !(call->msi_call->self_capabilities & MSI_CAP_S_VIDEO) ||
            !(call->msi_call->peer_capabilities & MSI_CAP_R_VIDEO)) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_SEND_FRAME_PAYLOAD_TYPE_DISABLED;
        goto END;
    }

    pthread_mutex_lock(call->mutex_video);
    pthread_mutex_unlock(av->mutex);

    if (y == NULL || u == NULL || v == NULL) {
        pthread_mutex_unlock(call->mutex_video);
        rc = TOXAV_ERR_SEND_FRAME_NULL;
        goto END;
    }

    if (width == 0 || height == 0) {
        pthread_mutex_unlock(call->mutex_video);
        rc = TOXAV_ERR_SEND_FRAME_INVALID;
        goto END;
    }

    uint64_t ms_to_last_frame = 1;

    if (call->video) {
        ms_to_last_frame = current_time_monotonic(av->toxav_mono_time) - call->video->last_encoded_frame_ts;

        if (call->video->last_encoded_frame_ts == 0) {
            ms_to_last_frame = 1;
        }
    }

    int16_t force_reinit_encoder = -1;

    pthread_mutex_lock(call->toxav_call_mutex);
    // HINT: auto switch encoder, if we got capabilities packet from friend ------
    if ((call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_H264) &&
        (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_H265)) {
        const uint64_t friend_caps = tox_friend_get_capabilities(av->tox, friend_number);
        LOGGER_API_DEBUG(av->tox, "-------> CCCCCC:%ld", (long)friend_caps);
        if ((friend_caps & TOX_CAPABILITY_TOXAV_H264) != 0) {
            LOGGER_API_DEBUG(av->tox, "-------> HHH___: * set *");
            call->video->h264_video_capabilities_received = 1;
        }
    }

    if ((call->video->h264_video_capabilities_received == 1)
            &&
            (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_H264)
            &&
            (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_H265)
            ) {
        // when switching to H264 set default video bitrate

        if (call->video_bit_rate > 0) {
            call->video_bit_rate = VIDEO_BITRATE_INITIAL_VALUE_H264;
            if (call->video_bit_rate < (uint32_t)call->video->video_min_bitrate) {
                call->video_bit_rate = (uint32_t)call->video->video_min_bitrate;
            }
            call->video_bit_rate_not_yet_set = call->video_bit_rate;
        }

        call->video->video_encoder_coded_used = TOXAV_ENCODER_CODEC_USED_H264;
        force_reinit_encoder = -2;

        if (av->call_comm_cb) {

            TOXAV_CALL_COMM_INFO cmi;
            cmi = TOXAV_CALL_COMM_ENCODER_IN_USE_H264;

            if (call->video->video_encoder_coded_used_hw_accel == TOXAV_ENCODER_CODEC_HW_ACCEL_OMX_PI) {
                cmi = TOXAV_CALL_COMM_ENCODER_IN_USE_H264_OMX_PI;
            }

            av->call_comm_cb(av, friend_number, cmi,
                             0, av->call_comm_cb_user_data);
        }

        // reset flag again
        call->video->h264_video_capabilities_received = 0;

    }
    pthread_mutex_unlock(call->toxav_call_mutex);


    pthread_mutex_lock(call->toxav_call_mutex);
    if (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_VP8)
    {
        // HINT: x264 encoder needs even width and height
        if ((width % 2) != 0)
        {
            pthread_mutex_unlock(call->toxav_call_mutex);
            pthread_mutex_unlock(call->mutex_video);
            rc = TOXAV_ERR_SEND_FRAME_INVALID;
            goto END;
        }

        if ((height % 2) != 0)
        {
            pthread_mutex_unlock(call->toxav_call_mutex);
            pthread_mutex_unlock(call->mutex_video);
            rc = TOXAV_ERR_SEND_FRAME_INVALID;
            goto END;
        }
    }
    pthread_mutex_unlock(call->toxav_call_mutex);

    pthread_mutex_lock(call->toxav_call_mutex);
    h264_bw_check_silence(call);

    // HINT: auto switch encoder, if we got capabilities packet from friend ------
    if ((call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_VP8)
            || (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_VP9)) {

        if (vc_reconfigure_encoder(nullptr, call->video, call->video_bit_rate * 1000,
                                   width, height, -1) != 0) {
            pthread_mutex_unlock(call->toxav_call_mutex);
            pthread_mutex_unlock(call->mutex_video);
            rc = TOXAV_ERR_SEND_FRAME_INVALID;
            goto END;
        }
    } else {
        // HINT: H264 (and H265)
        if (vc_reconfigure_encoder(nullptr, call->video, call->video_bit_rate * 1000,
                                   width, height, force_reinit_encoder) != 0) {
            pthread_mutex_unlock(call->toxav_call_mutex);
            pthread_mutex_unlock(call->mutex_video);
            rc = TOXAV_ERR_SEND_FRAME_INVALID;
            goto END;
        }
    }

    if ((call->video_bit_rate_last_last_changed_cb_ts + 500) < current_time_monotonic(av->toxav_mono_time)) {
        if (call->video_bit_rate_last_last_changed != call->video_bit_rate) {
            if (av->call_comm_cb) {
                int64_t bitrate_copy = (int64_t)call->video_bit_rate;
                pthread_mutex_unlock(call->toxav_call_mutex);
                av->call_comm_cb(av, friend_number,
                                 TOXAV_CALL_COMM_ENCODER_CURRENT_BITRATE,
                                 bitrate_copy,
                                 av->call_comm_cb_user_data);
                pthread_mutex_lock(call->toxav_call_mutex);
            }

            call->video_bit_rate_last_last_changed = call->video_bit_rate;
        }

        call->video_bit_rate_last_last_changed_cb_ts = current_time_monotonic(av->toxav_mono_time);
    }
    pthread_mutex_unlock(call->toxav_call_mutex);

    int vpx_encode_flags = 0;
    unsigned long max_encode_time_in_us = MAX_ENCODE_TIME_US;

    int h264_iframe_factor = 1;

    if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H264) {
        h264_iframe_factor = 1;
    }

    if (call->video->video_keyframe_method == TOXAV_ENCODER_KF_METHOD_NORMAL) {
        if (call->video_rtp->ssrc < (uint32_t)(VIDEO_SEND_X_KEYFRAMES_FIRST * h264_iframe_factor)) {

            if (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_VP9) {
                // Key frame flag for first frames
                vpx_encode_flags = VPX_EFLAG_FORCE_KF;
                vpx_encode_flags |= VP8_EFLAG_FORCE_GF;
                max_encode_time_in_us = VPX_DL_REALTIME;
            }

            call->video_rtp->ssrc++;
        } else if (call->video_rtp->ssrc == (uint32_t)(VIDEO_SEND_X_KEYFRAMES_FIRST * h264_iframe_factor)) {
            if (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_VP9) {
                // normal keyframe placement
                vpx_encode_flags = 0;
                max_encode_time_in_us = MAX_ENCODE_TIME_US;
                LOGGER_API_INFO(av->tox, "I_FRAME_FLAG:%d normal mode", call->video_rtp->ssrc);
            }

            call->video_rtp->ssrc++;
        }
    }


    // we start with I-frames (full frames) and then switch to normal mode later
    call->video->last_encoded_frame_ts = current_time_monotonic(av->toxav_mono_time);

    if (call->video->send_keyframe_request_received == 1) {
        vpx_encode_flags = VPX_EFLAG_FORCE_KF;
        vpx_encode_flags |= VP8_EFLAG_FORCE_GF;
        call->video->send_keyframe_request_received = 0;
    } else {
        if ((call->video->last_sent_keyframe_ts + VIDEO_MIN_SEND_KEYFRAME_INTERVAL)
                < current_time_monotonic(av->toxav_mono_time)) {
            // it's been x seconds without a keyframe, send one now
            vpx_encode_flags = VPX_EFLAG_FORCE_KF;
            vpx_encode_flags |= VP8_EFLAG_FORCE_GF;
        }
    }

    // for the H264 encoder -------
    x264_nal_t *nal = NULL;
    int i_frame_size = 0;
    // for the H264 encoder -------

#ifdef HAVE_H265_ENCODER
    // for the H265 encoder -------
    x265_nal* h265_nals = NULL;
    // for the H265 encoder -------
#endif

    int h265_num_nals = 0;

    { /* Encode */

        if ((call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_VP8)
                || (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_VP9)) {

            LOGGER_API_DEBUG(av->tox, "++++++ encoding VP8 frame ++++++");
            uint32_t result = encode_frame_vpx(av, friend_number, width, height,
                                               y, u, v, call,
                                               &video_frame_record_timestamp,
                                               vpx_encode_flags,
                                               &nal,
                                               &i_frame_size);

            if (result != 0) {
                pthread_mutex_unlock(call->mutex_video);
                rc = TOXAV_ERR_SEND_FRAME_INVALID;
                goto END;
            }
        } else {

#ifdef HAVE_H265_ENCODER
            if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H265)
            {
                LOGGER_API_DEBUG(av->tox, "**__** encoding H265 frame **__**");
                uint32_t result = encode_frame_h265(av, friend_number, width, height,
                                           y, u, v, call,
                                           &video_frame_record_timestamp,
                                           vpx_encode_flags,
                                           &h265_num_nals,
                                           &nal,
                                           &i_frame_size, &h265_nals);
                if (result != 0) {
                    pthread_mutex_unlock(call->mutex_video);
                    rc = TOXAV_ERR_SEND_FRAME_INVALID;
                    goto END;
                }
            }
#endif

            if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H264)
            {
                LOGGER_API_DEBUG(av->tox, "**##** encoding H264 frame **##**");
                uint32_t result = encode_frame_h264(av, friend_number, width, height,
                                                    y, u, v, call,
                                                    &video_frame_record_timestamp,
                                                    vpx_encode_flags,
                                                    &nal,
                                                    &i_frame_size);
                if (result != 0) {
                    pthread_mutex_unlock(call->mutex_video);
                    rc = TOXAV_ERR_SEND_FRAME_INVALID;
                    goto END;
                }
            }
        }
    }


    ++call->video->frame_counter;

    LOGGER_API_DEBUG(av->tox, "VPXENC:======================\n");
    LOGGER_API_DEBUG(av->tox, "VPXENC:frame num=%ld\n", (long)call->video->frame_counter);

    { /* Send frames */


        if ((call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_VP8)
                || (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_VP9)) {

            uint32_t result = send_frames_vpx(av, friend_number, width, height,
                                              y, u, v, call,
                                              &video_frame_record_timestamp,
                                              vpx_encode_flags,
                                              &nal,
                                              &i_frame_size,
                                              &rc);

            if (result != 0) {
                pthread_mutex_unlock(call->mutex_video);
                goto END;
            }

        } else {

#ifdef HAVE_H265_ENCODER
            if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H265) {
                uint32_t result = send_frames_h265(av, friend_number, width, height,
                                                   y, u, v, call,
                                                   &video_frame_record_timestamp,
                                                   vpx_encode_flags,
                                                   &nal,
                                                   &i_frame_size,
                                                   h265_num_nals,
                                                   &h265_nals,
                                                   &rc);
                if (result != 0) {
                    pthread_mutex_unlock(call->mutex_video);
                    goto END;
                }
            }
#endif

            if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H264) {
                uint32_t result = send_frames_h264(av, friend_number, width, height,
                                                   y, u, v, call,
                                                   &video_frame_record_timestamp,
                                                   vpx_encode_flags,
                                                   &nal,
                                                   &i_frame_size,
                                                   &rc);

                if (result != 0) {
                    pthread_mutex_unlock(call->mutex_video);
                    goto END;
                }
            }
        }
    }

    pthread_mutex_unlock(call->mutex_video);

END:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_SEND_FRAME_OK;
}
/* --- VIDEO EN-CODING happens here --- */
/* --- VIDEO EN-CODING happens here --- */
/* --- VIDEO EN-CODING happens here --- */

bool toxav_video_send_frame_h264(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height, const uint8_t *buf,
                                 uint32_t data_len, TOXAV_ERR_SEND_FRAME *error)
{
    return toxav_video_send_frame_h264_age(av, friend_number, width, height, buf, data_len, error, 0);
}

bool toxav_video_send_frame_h264_age(ToxAV *av, uint32_t friend_number, uint16_t width, uint16_t height,
                                     const uint8_t *buf,
                                     uint32_t data_len, TOXAV_ERR_SEND_FRAME *error, int32_t age_ms)
{
    TOXAV_ERR_SEND_FRAME rc = TOXAV_ERR_SEND_FRAME_OK;
    ToxAVCall *call;

    // add the time the data has already aged (in the client)
    uint64_t video_frame_record_timestamp;
    uint64_t mono_now = current_time_monotonic(av->toxav_mono_time);
    if (age_ms < 0)
    {
        video_frame_record_timestamp = mono_now - age_ms;
    }
    else
    {
        if (mono_now <= age_ms)
        {
            video_frame_record_timestamp = mono_now;
        }
        else
        {
            video_frame_record_timestamp = mono_now - age_ms;
            LOGGER_API_DEBUG(av->tox, "toxav_video_send_frame_h264_age:age_ms=%d", age_ms);
        }
    }

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_SEND_FRAME_FRIEND_NOT_FOUND;
        goto RETURN;
    }

    if (pthread_mutex_trylock(av->mutex) != 0) {
        rc = TOXAV_ERR_SEND_FRAME_SYNC;
        goto RETURN;
    }

    call = call_get(av, friend_number);

    if (call == nullptr || !call->active || call->msi_call->state != MSI_CALL_ACTIVE) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_SEND_FRAME_FRIEND_NOT_IN_CALL;
        goto RETURN;
    }

    uint64_t ms_to_last_frame = 1;

    if (call->video) {
        ms_to_last_frame = current_time_monotonic(av->toxav_mono_time) - call->video->last_encoded_frame_ts;

        if (call->video->last_encoded_frame_ts == 0) {
            ms_to_last_frame = 1;
        }
    }

    if (call->video_bit_rate == 0 ||
            !(call->msi_call->self_capabilities & MSI_CAP_S_VIDEO) ||
            !(call->msi_call->peer_capabilities & MSI_CAP_R_VIDEO)) {
        pthread_mutex_unlock(av->mutex);
        rc = TOXAV_ERR_SEND_FRAME_PAYLOAD_TYPE_DISABLED;
        goto RETURN;
    }

    pthread_mutex_lock(call->mutex_video);
    pthread_mutex_unlock(av->mutex);

    if (buf == NULL) {
        pthread_mutex_unlock(call->mutex_video);
        rc = TOXAV_ERR_SEND_FRAME_NULL;
        goto RETURN;
    }

    int16_t force_reinit_encoder = -1;

    // HINT: auto switch encoder, if we got capabilities packet from friend ------
    if (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_H264) {
        const uint64_t friend_caps = tox_friend_get_capabilities(av->tox, friend_number);
        LOGGER_API_DEBUG(av->tox, "-------> CCCCCC:%ld", (long)friend_caps);
        if ((friend_caps & TOX_CAPABILITY_TOXAV_H264) != 0) {
            LOGGER_API_DEBUG(av->tox, "-------> HHH___: * set *");
            call->video->h264_video_capabilities_received = 1;
        }
    }

    if ((call->video->h264_video_capabilities_received == 1)
            &&
            (call->video->video_encoder_coded_used != TOXAV_ENCODER_CODEC_USED_H264)) {
        // when switching to H264 set default video bitrate

        if (call->video_bit_rate > 0) {
            call->video_bit_rate = VIDEO_BITRATE_INITIAL_VALUE_H264;
            if (call->video_bit_rate < (uint32_t)call->video->video_min_bitrate) {
                call->video_bit_rate = (uint32_t)call->video->video_min_bitrate;
            }
            call->video_bit_rate_not_yet_set = call->video_bit_rate;
        }

        call->video->video_encoder_coded_used = TOXAV_ENCODER_CODEC_USED_H264;
        // LOGGER_API_ERROR(av->tox, "TOXAV_ENCODER_CODEC_USED_H264");
        force_reinit_encoder = -2;

        if (av->call_comm_cb) {

            TOXAV_CALL_COMM_INFO cmi;
            cmi = TOXAV_CALL_COMM_ENCODER_IN_USE_H264;

            if (call->video->video_encoder_coded_used_hw_accel == TOXAV_ENCODER_CODEC_HW_ACCEL_OMX_PI) {
                cmi = TOXAV_CALL_COMM_ENCODER_IN_USE_H264_OMX_PI;
            }

            av->call_comm_cb(av, friend_number, cmi,
                             0, av->call_comm_cb_user_data);
        }

        // reset flag again
        call->video->h264_video_capabilities_received = 0;
    }

    // HINT: auto switch encoder, if we got capabilities packet from friend ------

    pthread_mutex_lock(call->toxav_call_mutex);
    h264_bw_check_silence(call);
    pthread_mutex_unlock(call->toxav_call_mutex);

    if ((call->video_bit_rate_last_last_changed_cb_ts + 500) < current_time_monotonic(av->toxav_mono_time)) {
        if (call->video_bit_rate_last_last_changed != call->video_bit_rate) {
            if (av->call_comm_cb) {
                av->call_comm_cb(av, friend_number,
                                 TOXAV_CALL_COMM_ENCODER_CURRENT_BITRATE,
                                 (int64_t)call->video_bit_rate,
                                 av->call_comm_cb_user_data);
            }

            call->video_bit_rate_last_last_changed = call->video_bit_rate;
        }

        call->video_bit_rate_last_last_changed_cb_ts = current_time_monotonic(av->toxav_mono_time);
    }

    call->video->last_encoded_frame_ts = current_time_monotonic(av->toxav_mono_time);

    ++call->video->frame_counter;

    LOGGER_API_DEBUG(av->tox, "VPXENC:======================\n");
    LOGGER_API_DEBUG(av->tox, "VPXENC:frame num=%ld\n", (long)call->video->frame_counter);


    { /* Send frames */
        uint32_t result = 0;
        const uint32_t frame_length_in_bytes = data_len;
        const int keyframe = (int)0; // TODO: use the actual value!

        LOGGER_API_DEBUG(av->tox, "video packet record time: %d", (int)(video_frame_record_timestamp));
        int res = rtp_send_data
                  (
                      call->video_rtp,
                      (const uint8_t *)buf,
                      frame_length_in_bytes,
                      keyframe,
                      video_frame_record_timestamp,
                      (int32_t)0,
                      TOXAV_ENCODER_CODEC_USED_H264,
                      call->video_bit_rate,
                      call->video->client_video_capture_delay_ms,
                      call->video->video_encoder_frame_orientation_angle,
                      nullptr
                  );

        video_frame_record_timestamp++;

        if (res < 0) {
            LOGGER_API_WARNING(av->tox, "Could not send video frame: %s", strerror(errno));
            rc = TOXAV_ERR_SEND_FRAME_RTP_FAILED;
            result = 1;
        } else {
            result = 0;
        }

        if (result != 0) {
            pthread_mutex_unlock(call->mutex_video);
            goto RETURN;
        }
    }

    pthread_mutex_unlock(call->mutex_video);

RETURN:

    if (error) {
        *error = rc;
    }

    return rc == TOXAV_ERR_SEND_FRAME_OK;
}

void toxav_callback_audio_receive_frame(ToxAV *av, toxav_audio_receive_frame_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->acb = callback;
    av->acb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

void toxav_callback_audio_receive_frame_pts(ToxAV *av, toxav_audio_receive_frame_pts_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->acb_pts = callback;
    av->acb_pts_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

void toxav_callback_video_receive_frame(ToxAV *av, toxav_video_receive_frame_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->vcb = callback;
    av->vcb_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

void toxav_callback_video_receive_frame_pts(ToxAV *av, toxav_video_receive_frame_pts_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->vcb_pts = callback;
    av->vcb_pts_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

void toxav_callback_video_receive_frame_h264(ToxAV *av, toxav_video_receive_frame_h264_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->vcb_h264 = callback;
    av->vcb_h264_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

void toxav_callback_video_receive_frame_h264_pts(ToxAV *av, toxav_video_receive_frame_h264_pts_cb *callback, void *user_data)
{
    pthread_mutex_lock(av->mutex);
    av->vcb_h264_pts = callback;
    av->vcb_h264_pts_user_data = user_data;
    pthread_mutex_unlock(av->mutex);
}

/*******************************************************************************
 *
 * :: Internal
 *
 ******************************************************************************/
/*
 * ---------------------------------------------------------------------------
 * H264 bandwidth control (sender side)
 *
 * Input:  the loss value of each report from the receiver (about 4 to 5 per second)
 * Output: call->video_bit_rate
 *
 * Rules:
 *  - no loss: raise the bitrate by 6%.
 *  - some loss over a longer time: lower the bitrate by 15%, at most once per second.
 *  - loss 40% or more: the network queue is long, or the video is late at the receiver.
 *    "drain": go very low to empty the queue, then go back up quickly to the bitrate
 *    that worked before. stay there for some seconds, then go up slowly.
 *  - loss 20% or more: the queue starts to grow. go back to the bitrate that worked before.
 *  - loss between 20% and 90% counts only when 2 of the last 3 reports had it.
 *    1 bad report alone is most likely random packet loss.
 *  - no reports at all: the receiver can not play any video. also "drain".
 * ---------------------------------------------------------------------------
 */
#define H264_BW_LOSS_CLEAN_PERCENT 2 // below this a report counts as "no loss"
#define H264_BW_AVG_LOSS_CUT_PERCENT 5.0f // smoothed loss that lowers the bitrate
#define H264_BW_AVG_LOSS_HOLD_PERCENT 2.0f // smoothed loss that stops raising the bitrate
#define H264_BW_LOSS_SOFT_PERCENT 20 // the queue starts to grow
#define H264_BW_LOSS_HARD_PERCENT 40 // the queue is long
#define H264_BW_LOSS_REAL_PERCENT 75 // more than the receiver reports for a queue alone
#define H264_BW_LOSS_LATE_PERCENT 90 // the video is late at the receiver
#define H264_BW_HOLD_MIN_MS 3000 // stay below the working rate at least this long
#define H264_BW_HOLD_MAX_MS 16000
#define H264_BW_DRAIN_AGAIN_MS 20000 // 2 drains inside of this time: use a longer hold time
#define H264_BW_MEMORY_MS 60000 // how long the working rate is remembered
#define H264_BW_SILENCE_BASE_MS 1000 // no report for this long means "silence"
#define H264_BW_SILENCE_REPEAT_MS 500 // go down again when the silence goes on for this long
#define H264_BW_SILENCE_ARMED_MS 5000 // only when a report without loss came in this time before
#define H264_BW_SILENCE_FALSE_ALARM_MS 400 // a clean report this soon after "silence" means: false alarm
#define H264_BW_SILENCE_EXTRA_MS 1000 // after a false alarm wait this much longer ...
#define H264_BW_SILENCE_EXTRA_TIME_MS 30000 // ... for this long

/* return true if the H264 bandwidth control is in charge of this call */
static bool h264_bw_is_used(const ToxAVCall *call)
{
    if (call->video == NULL)
    {
        return false;
    }

    if (call->video_bit_rate == 0)
    {
        // video sending is turned off
        return false;
    }

    if (call->video->video_bitrate_autoset == 0)
    {
        // client does not want bitrate autoset
        return false;
    }

    if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H264)
    {
        return true;
    }

    if (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H265)
    {
        return true;
    }

    return false;
}

/* set a new video bitrate, and keep it inside of the allowed range */
static void h264_bw_set_rate(ToxAVCall *call, uint32_t new_rate)
{
    if (new_rate < VIDEO_BITRATE_MIN_AUTO_VALUE_H264)
    {
        new_rate = VIDEO_BITRATE_MIN_AUTO_VALUE_H264;
    }
    else if (new_rate > VIDEO_BITRATE_MAX_AUTO_VALUE_H264)
    {
        new_rate = VIDEO_BITRATE_MAX_AUTO_VALUE_H264;
    }

    if (new_rate > (uint32_t)call->video->video_max_bitrate)
    {
        new_rate = (uint32_t)call->video->video_max_bitrate;
    }

    if (new_rate < (uint32_t)call->video->video_min_bitrate)
    {
        new_rate = (uint32_t)call->video->video_min_bitrate;
    }

    call->video_bit_rate = new_rate;
    call->video_bit_rate_not_yet_set = new_rate;
}

/*
 * start a drain: go down to 30% of the bitrate that we think the network can carry.
 * the network queue gets empty quickly that way.
 */
static void h264_bw_start_drain(ToxAVCall *call, uint64_t now_ms, uint32_t working_rate)
{
    if (!call->h264_bw_draining)
    {
        if ((call->h264_bw_last_drain_ts != 0)
                && ((now_ms - call->h264_bw_last_drain_ts) < H264_BW_DRAIN_AGAIN_MS))
        {
            // 2 drains shortly after another: wait longer before trying a higher bitrate again
            call->h264_bw_hold_ms = call->h264_bw_hold_ms * 2;

            if (call->h264_bw_hold_ms > H264_BW_HOLD_MAX_MS)
            {
                call->h264_bw_hold_ms = H264_BW_HOLD_MAX_MS;
            }
        }
        else
        {
            call->h264_bw_hold_ms = H264_BW_HOLD_MIN_MS;
        }

        call->h264_bw_last_drain_ts = now_ms;
    }

    call->h264_bw_working_rate = working_rate;
    call->h264_bw_memory_ts = now_ms;
    call->h264_bw_draining = true;
    call->h264_bw_ramping = false;
    call->h264_bw_last_change_ts = now_ms;
    h264_bw_set_rate(call, (working_rate * 3) / 10);
}

/* a drain is active and the problem is still there: go down more */
static void h264_bw_drain_more(ToxAVCall *call, uint64_t now_ms)
{
    call->h264_bw_working_rate = (call->h264_bw_working_rate * 8) / 10;
    call->h264_bw_last_change_ts = now_ms;
    h264_bw_set_rate(call, (call->h264_bw_working_rate * 3) / 10);
}

/* go up by 25%, but not higher than 85% of the working rate. return true if there was room to go up */
static bool h264_bw_ramp_step(ToxAVCall *call)
{
    const uint32_t target = (call->h264_bw_working_rate * 85) / 100;

    if ((call->video_bit_rate + 1) >= target)
    {
        return false;
    }

    uint32_t new_rate = (call->video_bit_rate * 125) / 100;

    if (new_rate > target)
    {
        new_rate = target;
    }

    h264_bw_set_rate(call, new_rate);
    return true;
}

/*
 * a loss report arrived from the receiver.
 * loss: 0.0 = nothing lost, 1.0 = everything lost
 * must be called with call->toxav_call_mutex locked
 */
static void h264_bw_on_report(ToxAVCall *call, float loss)
{
    // make sure that a broken value can do no harm
    if (!(loss >= 0.0f))
    {
        loss = 0.0f;
    }
    else if (loss > 1.0f)
    {
        loss = 1.0f;
    }

    const uint64_t now_ms = current_time_monotonic(call->av->toxav_mono_time);
    const uint32_t rate = call->video_bit_rate;
    const int32_t loss_percent = (int32_t)(loss * 100.0f);
    const bool first_after_silence = (call->h264_bw_silence_count > 0);
    const bool silence_was_false_alarm = (call->h264_bw_silence_count == 1)
                                         && call->h264_bw_silence_started_drain
                                         && (loss_percent < H264_BW_LOSS_CLEAN_PERCENT)
                                         && ((now_ms - call->h264_bw_last_silence_ts) < H264_BW_SILENCE_FALSE_ALARM_MS);

    call->h264_bw_last_report_ts = now_ms;
    call->h264_bw_silence_count = 0;

    if (silence_was_false_alarm)
    {
        // a report came right after we lowered the bitrate and it shows no loss:
        // only some reports got lost on the way. undo everything, and wait longer the next time
        call->h264_bw_draining = false;
        call->h264_bw_ramping = false;
        call->h264_bw_working_rate = call->h264_bw_saved_working_rate;
        call->h264_bw_hold_ms = call->h264_bw_saved_hold_ms;
        call->h264_bw_last_drain_ts = call->h264_bw_saved_last_drain_ts;
        call->h264_bw_memory_ts = call->h264_bw_saved_memory_ts;
        call->h264_bw_last_change_ts = now_ms;
        call->h264_bw_last_clean_report_ts = now_ms;
        call->h264_bw_silence_extra_until_ts = now_ms + H264_BW_SILENCE_EXTRA_TIME_MS;
        h264_bw_set_rate(call, call->h264_bw_saved_rate);
        return;
    }

    if (loss_percent < H264_BW_LOSS_CLEAN_PERCENT)
    {
        call->h264_bw_last_clean_report_ts = now_ms;
    }

    if (first_after_silence)
    {
        // this report is about the time when we already had lowered the bitrate. do not use it
        call->h264_bw_loss_average = 0.0f;
        return;
    }

    call->h264_bw_loss_average = (call->h264_bw_loss_average * 0.7f) + ((float)loss_percent * 0.3f);

    // count how many of the last 3 reports (with this one) had a high loss
    int high_loss_reports = 0;

    if (loss_percent >= H264_BW_LOSS_SOFT_PERCENT)
    {
        high_loss_reports++;
    }

    if (call->h264_bw_prev_loss[0] >= H264_BW_LOSS_SOFT_PERCENT)
    {
        high_loss_reports++;
    }

    if (call->h264_bw_prev_loss[1] >= H264_BW_LOSS_SOFT_PERCENT)
    {
        high_loss_reports++;
    }

    call->h264_bw_prev_loss[1] = call->h264_bw_prev_loss[0];
    call->h264_bw_prev_loss[0] = loss_percent;

    const uint64_t ms_since_change = now_ms - call->h264_bw_last_change_ts;

    // the bitrate that we used about 1.5 seconds ago. the network could most likely carry that
    uint32_t older_rate = call->h264_bw_rate_history[call->h264_bw_rate_history_index];

    if ((older_rate == 0) || (older_rate > rate))
    {
        older_rate = rate;
    }

    call->h264_bw_rate_history[call->h264_bw_rate_history_index] = rate;
    call->h264_bw_rate_history_index = (call->h264_bw_rate_history_index + 1) % 8;

    // ---------- a drain is active ----------
    if (call->h264_bw_draining)
    {
        if ((loss_percent < H264_BW_LOSS_CLEAN_PERCENT) && (ms_since_change >= 400))
        {
            // the queue is empty again: go back up quickly
            call->h264_bw_draining = false;
            call->h264_bw_ramping = true;
            call->h264_bw_last_change_ts = now_ms;
            call->h264_bw_loss_average = 0.0f;
            h264_bw_ramp_step(call);
        }
        else if ((loss_percent >= H264_BW_LOSS_SOFT_PERCENT) && (ms_since_change >= 1000))
        {
            h264_bw_drain_more(call, now_ms);
        }

        return;
    }

    // ---------- 1 bad report alone ----------
    if ((loss_percent >= H264_BW_LOSS_SOFT_PERCENT) && (loss_percent < H264_BW_LOSS_LATE_PERCENT)
            && (high_loss_reports < 2))
    {
        // this is most likely random packet loss: wait for the next report
        return;
    }

    // ---------- the queue starts to grow ----------
    if ((loss_percent >= H264_BW_LOSS_SOFT_PERCENT) && (loss_percent < H264_BW_LOSS_HARD_PERCENT))
    {
        if (call->h264_bw_ramping || (ms_since_change >= 400))
        {
            // go down by 15%, or back to the bitrate from 1.5 seconds ago if that is lower
            uint32_t new_rate = (rate * 85) / 100;

            if (((older_rate * 95) / 100) < new_rate)
            {
                new_rate = (older_rate * 95) / 100;
            }

            const bool memory_is_old = (call->h264_bw_memory_ts == 0)
                                       || ((now_ms - call->h264_bw_memory_ts) > H264_BW_MEMORY_MS);
            const uint32_t new_working_rate = (new_rate * 10) / 9;

            if (call->h264_bw_ramping || memory_is_old || (call->h264_bw_working_rate == 0)
                    || (new_working_rate < call->h264_bw_working_rate))
            {
                call->h264_bw_working_rate = new_working_rate;
            }

            if (call->h264_bw_hold_ms == 0)
            {
                call->h264_bw_hold_ms = H264_BW_HOLD_MIN_MS;
            }

            call->h264_bw_ramping = false;
            call->h264_bw_memory_ts = now_ms;
            call->h264_bw_last_change_ts = now_ms;
            call->h264_bw_loss_average = 0.0f;
            h264_bw_set_rate(call, new_rate);
        }

        return;
    }

    // ---------- the queue is long, or the video is already late: drain ----------
    if (loss_percent >= H264_BW_LOSS_HARD_PERCENT)
    {
        if (ms_since_change >= 500)
        {
            uint32_t working_rate;

            if (loss_percent >= H264_BW_LOSS_LATE_PERCENT)
            {
                // this loss value is not real, it only says "late". guess 70% of the older bitrate
                working_rate = (older_rate * 7) / 10;
            }
            else if (loss_percent >= H264_BW_LOSS_REAL_PERCENT)
            {
                // so much is really lost: the network got a lot slower. guess 50% of the older bitrate
                working_rate = older_rate / 2;
            }
            else
            {
                // most likely the receiver tells us about a long queue: the older bitrate was ok
                working_rate = older_rate;
            }

            if (working_rate < ((rate * 3) / 10))
            {
                working_rate = (rate * 3) / 10;
            }

            h264_bw_start_drain(call, now_ms, working_rate);
            call->h264_bw_loss_average = 0.0f;
        }

        return;
    }

    // ---------- some loss over a longer time ----------
    if (call->h264_bw_loss_average >= H264_BW_AVG_LOSS_CUT_PERCENT)
    {
        if (ms_since_change >= 1000)
        {
            call->h264_bw_ramping = false;
            call->h264_bw_last_change_ts = now_ms;
            call->h264_bw_loss_average = 0.0f;
            h264_bw_set_rate(call, (rate * 85) / 100);
        }

        return;
    }

    if ((loss_percent >= H264_BW_LOSS_CLEAN_PERCENT)
            || (call->h264_bw_loss_average >= H264_BW_AVG_LOSS_HOLD_PERCENT))
    {
        // not clean enough to raise the bitrate
        return;
    }

    // ---------- no loss: raise the bitrate ----------
    if (call->h264_bw_ramping)
    {
        if (h264_bw_ramp_step(call))
        {
            return;
        }

        // arrived at 85% of the working rate
        call->h264_bw_ramping = false;
        call->h264_bw_last_change_ts = now_ms;
        return;
    }

    if (ms_since_change < 500)
    {
        return;
    }

    uint32_t step = (rate * 6) / 100;

    if (step < 20)
    {
        step = 20;
    }

    const bool have_memory = (call->h264_bw_working_rate > 0) && (call->h264_bw_memory_ts != 0)
                             && ((now_ms - call->h264_bw_memory_ts) < H264_BW_MEMORY_MS);

    if (have_memory && (rate < ((call->h264_bw_working_rate * 115) / 100)))
    {
        // near the bitrate where the last problem was: wait, then go up slowly
        if (ms_since_change < call->h264_bw_hold_ms)
        {
            return;
        }

        step = rate / 100;

        if (step < 4)
        {
            step = 4;
        }
    }

    h264_bw_set_rate(call, rate + step);
}

/*
 * check if the reports from the receiver stopped. call this for every video frame that is sent.
 * when the receiver can not play any video (because it is late) it also sends no reports.
 * must be called with call->toxav_call_mutex locked
 */
static void h264_bw_check_silence(ToxAVCall *call)
{
    if (!h264_bw_is_used(call))
    {
        return;
    }

    const uint64_t now_ms = current_time_monotonic(call->av->toxav_mono_time);
    const uint64_t frame_gap_ms = now_ms - call->h264_bw_last_frame_ts;
    call->h264_bw_last_frame_ts = now_ms;

    if (frame_gap_ms > 300)
    {
        // we did not send video for some time, so there was nothing to report. start to wait again
        call->h264_bw_last_report_ts = now_ms;
        return;
    }

    if ((call->h264_bw_last_clean_report_ts == 0)
            || ((now_ms - call->h264_bw_last_clean_report_ts) > H264_BW_SILENCE_ARMED_MS))
    {
        // only a receiver that sends reports all the time can be "silent"
        return;
    }

    // at a low frame rate the reports come less often
    uint64_t silence_limit_ms = H264_BW_SILENCE_BASE_MS + (3 * frame_gap_ms);

    if (now_ms < call->h264_bw_silence_extra_until_ts)
    {
        // reports got lost on the way a short time ago
        silence_limit_ms = silence_limit_ms + H264_BW_SILENCE_EXTRA_MS;
    }

    if ((now_ms - call->h264_bw_last_report_ts) <= silence_limit_ms)
    {
        return;
    }

    if ((now_ms - call->h264_bw_last_silence_ts) <= H264_BW_SILENCE_REPEAT_MS)
    {
        return;
    }

    call->h264_bw_last_silence_ts = now_ms;
    call->h264_bw_silence_count++;

    if (!call->h264_bw_draining)
    {
        // remember the values, in case this turns out to be a false alarm
        call->h264_bw_saved_rate = call->video_bit_rate;
        call->h264_bw_saved_working_rate = call->h264_bw_working_rate;
        call->h264_bw_saved_hold_ms = call->h264_bw_hold_ms;
        call->h264_bw_saved_last_drain_ts = call->h264_bw_last_drain_ts;
        call->h264_bw_saved_memory_ts = call->h264_bw_memory_ts;
        call->h264_bw_silence_started_drain = true;
        h264_bw_start_drain(call, now_ms, (call->video_bit_rate * 7) / 10);
    }
    else
    {
        call->h264_bw_silence_started_drain = false;
        h264_bw_drain_more(call, now_ms);
    }
}

void callback_bwc(BWController *bwc, uint32_t friend_number, float loss, void *user_data)
{
    if (!user_data)
    {
        return;
    }

    ToxAVCall *call = (ToxAVCall *)user_data;

    if (!call) {
        return;
    }

    if (!call->av) {
        return;
    }

    pthread_mutex_lock(call->toxav_call_mutex);
    if (call->active == 0) {
        pthread_mutex_unlock(call->toxav_call_mutex);
        return;
    }

    if (h264_bw_is_used(call))
    {
        // HINT: H264 has its own bandwidth control. it only needs this mutex, so no report gets lost
        h264_bw_on_report(call, loss);
        pthread_mutex_unlock(call->toxav_call_mutex);
        return;
    }
    pthread_mutex_unlock(call->toxav_call_mutex);


    if (pthread_mutex_trylock(call->av->mutex) != 0) {
        LOGGER_API_DEBUG(call->av->tox, "could not lock call->av->mutex, returning without processing BWC data");
        return;
    }

    if (pthread_mutex_trylock(call->mutex_video) != 0) {
        pthread_mutex_unlock(call->av->mutex);
        LOGGER_API_DEBUG(call->av->tox, "could not lock call->mutex_video, returning without processing BWC data");
        return;
    }


    pthread_mutex_lock(call->toxav_call_mutex);
    if (call->active == 0) {
        pthread_mutex_unlock(call->toxav_call_mutex);
        pthread_mutex_unlock(call->mutex_video);
        pthread_mutex_unlock(call->av->mutex);
        return;
    }

    if (call->video_bit_rate == 0) {
        // HINT: video is turned off -> just do nothing
        pthread_mutex_unlock(call->toxav_call_mutex);
        pthread_mutex_unlock(call->mutex_video);
        pthread_mutex_unlock(call->av->mutex);
        return;
    }

    if (!call->video) {
        pthread_mutex_unlock(call->toxav_call_mutex);
        pthread_mutex_unlock(call->mutex_video);
        pthread_mutex_unlock(call->av->mutex);
        return;
    }

    if (call->video->video_bitrate_autoset == 0) {
        // HINT: client does not want bitrate autoset
        pthread_mutex_unlock(call->toxav_call_mutex);
        pthread_mutex_unlock(call->mutex_video);
        pthread_mutex_unlock(call->av->mutex);
        return;
    }

    if ((int)(loss * 100) < (int)VIDEO_BITRATE_AUTO_INC_THRESHOLD) {
        if (call->video_bit_rate < VIDEO_BITRATE_MAX_AUTO_VALUE_H264) {

            int64_t tmp = (uint32_t)call->video_bit_rate_not_yet_set;

            if (tmp < VIDEO_BITRATE_SCALAR_AUTO_VALUE_H264) {
                tmp = tmp + VIDEO_BITRATE_SCALAR_INC_BY_AUTO_VALUE_H264;
            } else if (tmp > VIDEO_BITRATE_SCALAR2_AUTO_VALUE_H264) {
                tmp = tmp + VIDEO_BITRATE_SCALAR2_INC_BY_AUTO_VALUE_H264;
            } else {
                tmp = (uint32_t)((float)tmp * (float)VIDEO_BITRATE_AUTO_INC_TO);
            }

            // HINT: sanity check --------------
            if ((uint32_t)tmp < VIDEO_BITRATE_MIN_AUTO_VALUE_H264) {
                tmp = VIDEO_BITRATE_MIN_AUTO_VALUE_H264;
            } else if ((uint32_t)tmp > VIDEO_BITRATE_MAX_AUTO_VALUE_H264) {
                tmp = VIDEO_BITRATE_MAX_AUTO_VALUE_H264;
            }

            if ((uint32_t)tmp > (uint32_t)call->video->video_max_bitrate) {
                tmp = (uint32_t)call->video->video_max_bitrate;
            }

            call->video_bit_rate_not_yet_set = (uint32_t)tmp;
            // HINT: sanity check --------------

            LOGGER_API_DEBUG(call->av->tox, "callback_bwc:INC:vb=%d loss=%d", (int)call->video_bit_rate_not_yet_set,
                         (int)(loss * 100));
            call->video_bit_rate = (uint32_t)call->video_bit_rate_not_yet_set;
        }
    } else if ((int)(loss * 100) > (int)VIDEO_BITRATE_AUTO_DEC_THRESHOLD) {
        if (call->video_bit_rate > VIDEO_BITRATE_MIN_AUTO_VALUE_H264) {

            int64_t tmp = (int64_t)call->video_bit_rate - (VIDEO_BITRATE_SCALAR_DEC_BY_AUTO_VALUE_H264 * (int)(loss * 100));

            // HINT: sanity check --------------
            if (tmp < VIDEO_BITRATE_MIN_AUTO_VALUE_H264) {
                tmp = VIDEO_BITRATE_MIN_AUTO_VALUE_H264;
            } else if (tmp > VIDEO_BITRATE_MAX_AUTO_VALUE_H264) {
                tmp = VIDEO_BITRATE_MAX_AUTO_VALUE_H264;
            }

            if (tmp > (uint32_t)call->video->video_max_bitrate) {
                tmp = (uint32_t)call->video->video_max_bitrate;
            }
            // HINT: sanity check --------------

            call->video_bit_rate = (uint32_t)tmp;
            call->video_bit_rate_not_yet_set = call->video_bit_rate;
        }
    }

    // HINT: sanity check --------------
    if ((call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H264) ||
        (call->video->video_encoder_coded_used == TOXAV_ENCODER_CODEC_USED_H265)) {
        if (call->video_bit_rate < VIDEO_BITRATE_MIN_AUTO_VALUE_H264) {
            call->video_bit_rate = VIDEO_BITRATE_MIN_AUTO_VALUE_H264;
        } else if (call->video_bit_rate > VIDEO_BITRATE_MAX_AUTO_VALUE_H264) {
            call->video_bit_rate = VIDEO_BITRATE_MAX_AUTO_VALUE_H264;
        }
    } else {
        if (call->video_bit_rate < VIDEO_BITRATE_MIN_AUTO_VALUE_VP8) {
            call->video_bit_rate = VIDEO_BITRATE_MIN_AUTO_VALUE_VP8;
        } else if (call->video_bit_rate > VIDEO_BITRATE_MAX_AUTO_VALUE_VP8) {
            call->video_bit_rate = VIDEO_BITRATE_MAX_AUTO_VALUE_VP8;
        }
        call->video_bit_rate = (uint32_t)((float)call->video_bit_rate * VIDEO_BITRATE_CORRECTION_FACTOR_VP8);
        if (call->video_bit_rate < VIDEO_BITRATE_MIN_AUTO_VALUE_VP8) {
            call->video_bit_rate = VIDEO_BITRATE_MIN_AUTO_VALUE_VP8;
        }
    }

    if (call->video_bit_rate > (uint32_t)call->video->video_max_bitrate) {
        call->video_bit_rate = (uint32_t)call->video->video_max_bitrate;
    }

    if (call->video_bit_rate < (uint32_t)call->video->video_min_bitrate) {
        call->video_bit_rate = (uint32_t)call->video->video_min_bitrate;
    }
    // HINT: sanity check --------------

    pthread_mutex_unlock(call->toxav_call_mutex);
    pthread_mutex_unlock(call->mutex_video);
    pthread_mutex_unlock(call->av->mutex);
}

// ------------ MSI callback function ------------
// ------------ MSI callback function ------------
// ------------ MSI callback function ------------
static int callback_invite(void *toxav_inst, MSICall *call)
{
    ToxAV *toxav = (ToxAV *)toxav_inst;
    pthread_mutex_lock(toxav->mutex);

    ToxAVCall *av_call = call_new(toxav, call->friend_number, nullptr);

    if (av_call == nullptr) {
        LOGGER_API_WARNING(toxav->tox, "Failed to initialize call...");
        pthread_mutex_unlock(toxav->mutex);
        return -1;
    }

    call->av_call = av_call;
    av_call->msi_call = call;

    if (toxav->ccb) {
        toxav->ccb(toxav, call->friend_number, call->peer_capabilities & MSI_CAP_S_AUDIO,
                   call->peer_capabilities & MSI_CAP_S_VIDEO, toxav->ccb_user_data);
    } else {
        /* No handler to capture the call request, send failure */
        pthread_mutex_unlock(toxav->mutex);
        return -1;
    }

    pthread_mutex_unlock(toxav->mutex);
    return 0;
}

static int callback_start(void *toxav_inst, MSICall *call)
{
    ToxAV *toxav = (ToxAV *)toxav_inst;
    pthread_mutex_lock(toxav->mutex);

    ToxAVCall *av_call = call_get(toxav, call->friend_number);

    if (av_call == nullptr) {
        /* Should this ever happen? */
        pthread_mutex_unlock(toxav->mutex);
        return -1;
    }

    if (!call_prepare_transmission(av_call)) {
        callback_error(toxav_inst, call);
        pthread_mutex_unlock(toxav->mutex);
        return -1;
    }

    if (!invoke_call_state_callback(toxav, call->friend_number, call->peer_capabilities)) {
        callback_error(toxav_inst, call);
        pthread_mutex_unlock(toxav->mutex);
        return -1;
    }

    pthread_mutex_unlock(toxav->mutex);
    return 0;
}

static int callback_end(void *toxav_inst, MSICall *call)
{
    ToxAV *toxav = (ToxAV *)toxav_inst;
    pthread_mutex_lock(toxav->mutex);

    invoke_call_state_callback(toxav, call->friend_number, TOXAV_FRIEND_CALL_STATE_FINISHED);

    if (call->av_call) {
        call_kill_transmission(call->av_call);
        call_remove(call->av_call);
    }

    pthread_mutex_unlock(toxav->mutex);
    return 0;
}

static int callback_error(void *toxav_inst, MSICall *call)
{
    ToxAV *toxav = (ToxAV *)toxav_inst;
    pthread_mutex_lock(toxav->mutex);

    invoke_call_state_callback(toxav, call->friend_number, TOXAV_FRIEND_CALL_STATE_ERROR);

    if (call->av_call) {
        call_kill_transmission(call->av_call);
        call_remove(call->av_call);
    }

    pthread_mutex_unlock(toxav->mutex);
    return 0;
}

static int callback_capabilites(void *toxav_inst, MSICall *call)
{
    ToxAV *toxav = (ToxAV *)toxav_inst;
    pthread_mutex_lock(toxav->mutex);

    if (call->peer_capabilities & MSI_CAP_S_AUDIO) {
        rtp_allow_receiving_mark(toxav->tox, call->av_call->audio_rtp);
    } else {
        rtp_stop_receiving_mark(toxav->tox, call->av_call->audio_rtp);
    }

    if (call->peer_capabilities & MSI_CAP_S_VIDEO) {
        rtp_allow_receiving_mark(toxav->tox, call->av_call->video_rtp);
    } else {
        rtp_stop_receiving_mark(toxav->tox, call->av_call->video_rtp);
    }

    invoke_call_state_callback(toxav, call->friend_number, call->peer_capabilities);

    pthread_mutex_unlock(toxav->mutex);
    return 0;
}
// ------------ MSI callback function ------------
// ------------ MSI callback function ------------
// ------------ MSI callback function ------------

static bool audio_bit_rate_invalid(uint32_t bit_rate)
{
    /* Opus RFC 6716 section-2.1.1 dictates the following:
     * Opus supports all bit rates from 6 kbit/s to 510 kbit/s.
     */
    return bit_rate < 6 || bit_rate > 510;
}

static bool video_bit_rate_invalid(uint32_t bit_rate)
{
    (void) bit_rate;
    // TODO: remove this, its useless
    return false;
}

static bool invoke_call_state_callback(ToxAV *av, uint32_t friend_number, uint32_t state)
{
    if (av->scb) {
        av->scb(av, friend_number, state, av->scb_user_data);
    } else {
        return false;
    }

    return true;
}

static ToxAVCall *call_new(ToxAV *av, uint32_t friend_number, Toxav_Err_Call *error)
{
    /* Assumes mutex locked */
    Toxav_Err_Call rc = TOXAV_ERR_CALL_OK;
    ToxAVCall *call = nullptr;

    LOGGER_API_INFO(av->tox, "enter ...:fnum=%d", friend_number);

    if (toxav_friend_exists(av->tox, friend_number) == 0) {
        rc = TOXAV_ERR_CALL_FRIEND_NOT_FOUND;
        LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_FRIEND_NOT_FOUND:fnum=%d", friend_number);
        goto RETURN;
    }

    TOX_ERR_FRIEND_QUERY f_con_query_error;
    TOX_CONNECTION f_conn_status = tox_friend_get_connection_status(av->tox, friend_number, &f_con_query_error);

    if (f_conn_status == TOX_CONNECTION_NONE) {
        rc = TOXAV_ERR_CALL_FRIEND_NOT_CONNECTED;
        LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_FRIEND_NOT_CONNECTED:fnum=%d", friend_number);
        goto RETURN;
    }

    if (call_get(av, friend_number) != nullptr) {
        LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_FRIEND_ALREADY_IN_CALL:fnum=%d", friend_number);
        rc = TOXAV_ERR_CALL_FRIEND_ALREADY_IN_CALL;
        goto RETURN;
    }

    call = (ToxAVCall *)calloc(sizeof(ToxAVCall), 1);

    if (call == nullptr) {
        LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_MALLOC:fnum=%d", friend_number);
        rc = TOXAV_ERR_CALL_MALLOC;
        goto RETURN;
    }

    call->last_incoming_video_frame_rtimestamp = 0;
    call->last_incoming_video_frame_ltimestamp = 0;

    call->last_incoming_audio_frame_rtimestamp = 0;
    call->last_incoming_audio_frame_ltimestamp = 0;

    call->reference_rtimestamp = 0;
    call->reference_ltimestamp = 0;
    call->reference_diff_timestamp = 0;
    call->reference_diff_timestamp_set = 0;
    call->call_video_has_rountrip_time_ms = 0;

    call->av = av;
    call->friend_number = friend_number;

    if (create_recursive_mutex(call->toxav_call_mutex)) {
        free(call);
        call = nullptr;
        LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_MALLOC:2:fnum=%d", friend_number);
        rc = TOXAV_ERR_CALL_MALLOC;
        goto RETURN;
    }

    if (av->calls == nullptr) { /* Creating */
        av->calls = (ToxAVCall **)calloc((friend_number + 1), sizeof(ToxAVCall *));

        LOGGER_API_INFO(av->tox, "Creating:fnum=%d bytes=%d", friend_number, (int)((friend_number + 1) * sizeof(ToxAVCall *)));

        if (av->calls == nullptr) {
            pthread_mutex_destroy(call->toxav_call_mutex);
            free(call);
            call = nullptr;
            LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_MALLOC:3:fnum=%d", friend_number);
            rc = TOXAV_ERR_CALL_MALLOC;
            goto RETURN;
        }

        av->calls_tail = friend_number;
        av->calls_head = friend_number;

        LOGGER_API_INFO(av->tox, "Creating:fnum=%d h=%d t=%d", friend_number, av->calls_head, av->calls_tail);

    } else if (friend_number > av->calls_tail) { /* Appending */
        ToxAVCall **tmp = (ToxAVCall **)realloc(av->calls, (friend_number + 1) * sizeof(ToxAVCall *));

        LOGGER_API_INFO(av->tox, "Appending:fnum=%d bytes=%d", friend_number, (int)((friend_number + 1) * sizeof(ToxAVCall *)));

        if (tmp == nullptr) {
            pthread_mutex_destroy(call->toxav_call_mutex);
            free(call);
            call = nullptr;
            LOGGER_API_WARNING(av->tox, "TOXAV_ERR_CALL_MALLOC:4:fnum=%d", friend_number);
            rc = TOXAV_ERR_CALL_MALLOC;
            goto RETURN;
        }

        av->calls = tmp;

        /* Set fields in between to null */
        for (uint32_t i = av->calls_tail + 1; i < friend_number; ++i) {
            av->calls[i] = nullptr;
        }

        call->prev = av->calls[av->calls_tail];
        av->calls[av->calls_tail]->next = call;

        av->calls_tail = friend_number;

        LOGGER_API_INFO(av->tox, "Appending:fnum=%d h=%d t=%d", friend_number, av->calls_head, av->calls_tail);

    } else if (av->calls_head > friend_number) { /* Inserting at front */

        LOGGER_API_INFO(av->tox, "Inserting at front:fnum=%d", friend_number);

        call->next = av->calls[av->calls_head];
        av->calls[av->calls_head]->prev = call;
        av->calls_head = friend_number;

        LOGGER_API_INFO(av->tox, "Inserting at front:fnum=%d h=%d t=%d", friend_number, av->calls_head, av->calls_tail);
    } else { /* right in the middle somewhere */
        // find the previous entry
        ToxAVCall *found_prev_entry = nullptr;
        for (uint32_t i=av->calls_head;i<=av->calls_tail;i++)
        {
            if (av->calls[i])
            {
                if (i < friend_number)
                {
                    found_prev_entry = av->calls[i];
                }
                else
                {
                    break;
                }
            }
        }

        // find the next entry
        ToxAVCall *found_next_entry = nullptr;
        for (uint32_t i=av->calls_head;i<=av->calls_tail;i++)
        {
            if (av->calls[i])
            {
                if (i > friend_number)
                {
                    found_next_entry = av->calls[i];
                    break;
                }
            }
        }

        // set chain-links correctly
        call->prev = found_prev_entry;
        if (found_prev_entry)
        {
            found_prev_entry->next = call;
        }
        //
        call->next = found_next_entry;
        if (found_next_entry)
        {
            found_next_entry->prev = call;
        }
    }


    av->calls[friend_number] = call;

RETURN:

    if (error) {
        *error = rc;
    }

    return call;
}

static ToxAVCall *call_remove(ToxAVCall *call)
{
    if (call == nullptr) {
        return nullptr;
    }

    uint32_t friend_number = call->friend_number;
    ToxAV *av = call->av;

    LOGGER_API_INFO(av->tox, "call:remove:fnum=%d", friend_number);
    LOGGER_API_INFO(av->tox, "call:remove:fnum=%d before:h=%d t=%d", friend_number, av->calls_head, av->calls_tail);

    ToxAVCall *prev = call->prev;
    ToxAVCall *next = call->next;

    /* Set av call in msi to NULL in order to know if call in ToxAVCall is
     * removed from the msi call.
     */
    if (call->msi_call) {
        call->msi_call->av_call = nullptr;
    }

    /*
     * FIX: Lock av->toxav_endcall_mutex to synchronize with incoming packet handlers
     * (like handle_rtp_packet -> call_get) which read av->calls under this exact lock.
     * If we don't hold this lock here, we will trigger a data race and potential crashes.
     */
    pthread_mutex_lock(av->toxav_endcall_mutex);
    pthread_mutex_lock(call->toxav_call_mutex);
    LOGGER_API_DEBUG(av->tox, "call:calls[friend_number] NULL ...");
    av->calls[friend_number] = nullptr;
    pthread_mutex_unlock(call->toxav_call_mutex);

    /*
     * FIX: Unlink the call from the linked list while STILL holding toxav_endcall_mutex.
     * This ensures that no reader traversing the list sees an inconsistent state.
     *
     * IMPORTANT: We MUST unlink BEFORE freeing the call object. The original code
     * freed the object first, causing a use-after-free if another thread was traversing!
     */
    if (prev) {
        prev->next = next;
    } else if (next) {
        av->calls_head = next->friend_number;
    }

    if (next) {
        next->prev = prev;
    } else if (prev) {
        av->calls_tail = prev->friend_number;
    }

    LOGGER_API_INFO(av->tox, "call:remove:fnum=%d after_01:h=%d t=%d", friend_number, av->calls_head, av->calls_tail);

    ToxAVCall **calls_array_to_free = nullptr;

    /* If the list is now empty, prepare to free the array, but don't free it yet */
    if (!prev && !next) {
        av->calls_head = 0;
        av->calls_tail = 0;
        calls_array_to_free = av->calls;
        av->calls = nullptr;

        LOGGER_API_INFO(av->tox, "call:remove:fnum=%d after_02:h=%d t=%d", friend_number, av->calls_head, av->calls_tail);
    }

    pthread_mutex_unlock(av->toxav_endcall_mutex);

    /*
     * Now it is safe to free the av->calls array. By doing this OUTSIDE the lock,
     * we guarantee that any reader currently inside call_get has finished its
     * critical section and released its reference.
     */
    if (calls_array_to_free) {
        free(calls_array_to_free);
    }

    /*
     * Finally, destroy the call's own mutex and free the call object itself.
     * This is completely safe now because the call is fully unlinked from the
     * av->calls array and the linked list, meaning no new readers can find it.
     */
    LOGGER_API_WARNING(av->tox, "call:freeing ...");
    pthread_mutex_destroy(call->toxav_call_mutex);
    free(call);
    call = nullptr;
    LOGGER_API_WARNING(av->tox, "call:freed");

    return next;
}

static bool call_prepare_transmission(ToxAVCall *call)
{
    /* Assumes mutex locked */

    if (call == nullptr) {
        return false;
    }

    ToxAV *av = call->av;

    LOGGER_API_INFO(av->tox, "prepare_transmissio:fnum=%d", call->friend_number);

    if (!av->acb && !av->vcb) {
        /* It makes no sense to have CSession without callbacks */
        return false;
    }

    if (call->active) {
        LOGGER_API_WARNING(av->tox, "Call already active!");
        return true;
    }

    if (create_recursive_mutex(call->mutex_audio) != 0) {
        return false;
    }

    if (create_recursive_mutex(call->mutex_video) != 0) {
        goto FAILURE_2;
    }

    /* Prepare bwc */
    call->bwc = bwc_new(av->tox, av->toxav_mono_time, call->friend_number, callback_bwc, call);

    { /* Prepare audio */
        call->audio = ac_new(av->toxav_mono_time, nullptr, av, av->tox, call->friend_number,
                                av->acb, av->acb_user_data,
                                av->acb_pts, av->acb_pts_user_data);

        if (!call->audio) {
            LOGGER_API_ERROR(av->tox, "Failed to create audio codec session");
            goto FAILURE;
        }

        call->audio_rtp = rtp_new(RTP_TYPE_AUDIO, av->tox, av, call->friend_number, call->bwc,
                                  call->audio, ac_queue_message);

        if (!call->audio_rtp) {
            LOGGER_API_ERROR(av->tox, "Failed to create audio rtp session");
            goto FAILURE;
        }
    }

    { /* Prepare video */
        call->video = vc_new(av->toxav_mono_time, nullptr, av, call->friend_number, av->vcb, av->vcb_user_data);

        if (!call->video) {
            LOGGER_API_ERROR(av->tox, "Failed to create video codec session");
            goto FAILURE;
        }

        call->video_rtp = rtp_new(RTP_TYPE_VIDEO, av->tox, av, call->friend_number, call->bwc,
                                  call->video, vc_queue_message);

        if (!call->video_rtp) {
            LOGGER_API_ERROR(av->tox, "Failed to create video rtp session");
            goto FAILURE;
        }
    }

    call->active = 1;
    return true;

FAILURE:
    bwc_kill(call->bwc);
    call->bwc = nullptr;
    rtp_kill(av->tox, call->audio_rtp);
    ac_kill(call->audio);
    call->audio_rtp = nullptr;
    call->audio = nullptr;
    rtp_kill(av->tox, call->video_rtp);
    vc_kill(call->video);
    call->video_rtp = nullptr;
    call->video = nullptr;
    pthread_mutex_destroy(call->mutex_video);
FAILURE_2:
    pthread_mutex_destroy(call->mutex_audio);
    return false;
}

static void call_kill_transmission(ToxAVCall *call)
{
    if (call == nullptr) {
        return;
    }

    ToxAV *av = call->av;

    pthread_mutex_lock(call->toxav_call_mutex);
    if (call->active == 0) {
        pthread_mutex_unlock(call->toxav_call_mutex);
        return;
    }
    call->active = 0;
    pthread_mutex_unlock(call->toxav_call_mutex);

    pthread_mutex_lock(call->mutex_audio);
    pthread_mutex_unlock(call->mutex_audio);

    /*
     * Wait for in-flight video senders and iterate loops to finish their current work.
     * We lock and immediately unlock to act as a memory barrier and ensure
     * any threads currently holding these locks have released them.
     */
    pthread_mutex_lock(call->mutex_video);
    pthread_mutex_unlock(call->mutex_video);

    /*
     * The incoming packet callbacks (like bwc_handle_data and handle_rtp_packet)
     * lock av->toxav_endcall_mutex before reading call->bwc, call->audio_rtp, etc.
     *
     * We MUST lock av->toxav_endcall_mutex here to synchronize with those callbacks.
     * If we don't, they could read internal pointers just before we free them,
     * causing a data race or use-after-free.
     */
    pthread_mutex_lock(av->toxav_endcall_mutex);

    /*
     * Safely detach call->bwc.
     * We hold call->mutex_video here because toxav_video_send_frame_age()
     * accesses call->bwc under call->mutex_video. This prevents senders
     * from reading a non-null bwc while we are tearing it down.
     */
    pthread_mutex_lock(call->mutex_video);
    pthread_mutex_lock(call->toxav_call_mutex);

    BWController *bwc_copy = call->bwc;
    call->bwc = nullptr;

    pthread_mutex_unlock(call->toxav_call_mutex);
    pthread_mutex_unlock(call->mutex_video);

    /*
     * Safely detach and destroy the rest of the RTP and codec objects.
     * We hold call->toxav_call_mutex to protect them from concurrent API threads.
     * We are still holding toxav_endcall_mutex to protect them from incoming packet handlers.
     */
    pthread_mutex_lock(call->toxav_call_mutex);

    RTPSession *audio_rtp_copy = call->audio_rtp;
    call->audio_rtp = nullptr;
    rtp_kill(av->tox, audio_rtp_copy);

    ac_kill(call->audio);
    call->audio = nullptr;

    RTPSession *video_rtp_copy = call->video_rtp;
    call->video_rtp = nullptr;
    rtp_kill(av->tox, video_rtp_copy);

    VCSession *vc_copy = (VCSession *)call->video;
    call->video = nullptr;
    vc_kill(vc_copy);

    pthread_mutex_unlock(call->toxav_call_mutex);

    /*
     * Now we can release the endcall mutex. Incoming packet handlers will
     * either fail to acquire it (via trylock) or will get nullptr pointers
     * and return safely.
     */
    pthread_mutex_unlock(av->toxav_endcall_mutex);

    /*
     * Finally, destroy the BWController outside of all critical sections
     * so we don't block the network thread or API threads during its destruction.
     */
    if (bwc_copy != nullptr) {
        bwc_kill(bwc_copy);
    }

    pthread_mutex_destroy(call->mutex_audio);
    pthread_mutex_destroy(call->mutex_video);
}

Mono_Time *toxav_get_av_mono_time(ToxAV *toxav)
{
    if (!toxav) {
        return nullptr;
    }

    return toxav->toxav_mono_time;
}


#ifdef __cplusplus
extern "C" {
#endif
// for H264 ----------
#include <libavutil/opt.h>
// for H264 ----------
#ifdef __cplusplus
}
#endif

#define NGC__X264_ENCODER_THREADS 4
#define NGC__X264_ENCODER_SLICES 4

#define NGC__VIDEO_F_RATE_TOLERANCE_H264 1.3
#define NGC__VIDEO_BUF_FACTOR_H264 1
#define NGC__VIDEO_MAX_KF_H264 30 // index frame every x frames, sadly also SPS and PPS gets sent only every x frames :-(

#define NGC__H264_DECODER_THREADS 4
#define NGC__H264_DECODER_THREAD_FRAME_ACTIVE 1

// #define NGC___TRIFA_CODEC_DECODER_ 1
#define NGC__H264_WANT_DECODER_NAME "h264_mediacodec"

struct ToxAV_NGC_vcoders {
    x264_picture_t ngc__h264_in_pic;
    x264_picture_t ngc__h264_out_pic;
    x264_t *ngc__h264_encoder;
    uint32_t ngc__v_encoder_bitrate;
    uint32_t ngc__v_encoder_max_quantizer;
    uint16_t ngc__v_width;
    uint16_t ngc__v_height;
    AVCodecContext *ngc__h264_decoder;
};

static void toxav_ngc_video_init_encoder_only(struct ToxAV_NGC_vcoders *ngc_video_coders,
            const uint16_t v_bitrate, const uint16_t max_quantizer)
{
    // ENCODER -------
    x264_param_t param;
    if (x264_param_default_preset(&param, "ultrafast", "zerolatency,fastdecode") < 0) {
        // log warning
    }

    //if (x264_param_default_preset(&param, "superfast", "zerolatency,fastdecode") < 0) {
    //    // log warning
    //}

    /* Configure non-default params */
    param.i_csp = X264_CSP_I420;
    param.i_width  = 480; // 240;
    param.i_height = 640; // 320;

    param.i_threads = NGC__X264_ENCODER_THREADS;
    param.b_sliced_threads = true;
    param.i_slice_count = NGC__X264_ENCODER_SLICES;

    param.b_deterministic = false;
    param.b_intra_refresh = 16;
    param.rc.i_lookahead = 0;
    param.i_bframe = 0;
    param.i_keyint_max = NGC__VIDEO_MAX_KF_H264;
    param.b_vfr_input = 1; /* VFR input.  If 1, use timebase and timestamps for ratecontrol purposes.
                            * If 0, use fps only. */
    param.i_timebase_num = 1;       // 1 ms = timebase units = (1/1000)s
    param.i_timebase_den = 1000;   // 1 ms = timebase units = (1/1000)s
    param.b_repeat_headers = 1;
    param.b_annexb = 1;

    uint16_t NGC__VIDEO_BITRATE_INITIAL_VALUE_H264 = v_bitrate;
    if ((v_bitrate < 90) || (v_bitrate > 2000))
    {
        NGC__VIDEO_BITRATE_INITIAL_VALUE_H264 = 200;
    }

    param.rc.f_rate_tolerance = NGC__VIDEO_BITRATE_INITIAL_VALUE_H264;
    param.rc.i_vbv_buffer_size = NGC__VIDEO_BITRATE_INITIAL_VALUE_H264 * NGC__VIDEO_BUF_FACTOR_H264;
    param.rc.i_vbv_max_bitrate = NGC__VIDEO_BITRATE_INITIAL_VALUE_H264 * 1;

    // max quantizer for x264
    if ((max_quantizer < 20) || (max_quantizer > 51))
    {
        param.rc.i_qp_max = 49;
    }
    else
    {
        param.rc.i_qp_max = max_quantizer;
    }

    if (param.rc.i_qp_max == 51) {
        param.rc.i_qp_min = 45;
    } else {
        param.rc.i_qp_min = 3;
    }

    ngc_video_coders->ngc__v_encoder_max_quantizer = param.rc.i_qp_max;
    ngc_video_coders->ngc__v_encoder_bitrate = NGC__VIDEO_BITRATE_INITIAL_VALUE_H264;

    param.rc.b_stat_read = 0;
    param.rc.b_stat_write = 0;

    param.i_log_level = X264_LOG_ERROR; // X264_LOG_ERROR; // X264_LOG_NONE;

    if (x264_param_apply_profile(&param, "baseline") < 0) { // "baseline", "main", "high", "high10", "high422", "high444"
        // log warning
    }

    //if (x264_param_apply_profile(&param, "high") < 0) {
        // log warning
    //}

    if (x264_picture_alloc(&(ngc_video_coders->ngc__h264_in_pic), param.i_csp, param.i_width, param.i_height) < 0) {
        // log error
    }

    // vc->h264_in_pic.img.plane[0] --> Y
    // vc->h264_in_pic.img.plane[1] --> U
    // vc->h264_in_pic.img.plane[2] --> V

    ngc_video_coders->ngc__h264_encoder = x264_encoder_open(&param);

    // ENCODER -------
}

void* toxav_ngc_video_init(const uint16_t v_bitrate, const uint16_t max_quantizer)
{
    struct ToxAV_NGC_vcoders *ngc_video_coders = calloc(1, sizeof(struct ToxAV_NGC_vcoders));

    if (ngc_video_coders == NULL) {
        return NULL;
    }

    // ENCODER -------
    toxav_ngc_video_init_encoder_only(ngc_video_coders,
            ngc_video_coders->ngc__v_encoder_bitrate,
            ngc_video_coders->ngc__v_encoder_max_quantizer);
    // ENCODER -------


    // DECODER -------

    const AVCodec *codec = NULL;
    ngc_video_coders->ngc__h264_decoder = NULL;

// https://github.com/FFmpeg/FFmpeg/blob/70d25268c21cbee5f08304da95be1f647c630c15/doc/APIchanges#L86
// Deprecate use of av_register_all()
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(58, 9, 100)
    avcodec_register_all();
#endif


#ifdef NGC___TRIFA_CODEC_DECODER_
    codec = avcodec_find_decoder_by_name(NGC__H264_WANT_DECODER_NAME);
    if (!codec) {
        printf("codec not found HW Accel H264 on decoder, trying software decoder ...\n");
        codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    } else {
        printf("FOUND: *HW Accel* H264 on decoder\n");
    }
#else
    codec = avcodec_find_decoder(AV_CODEC_ID_H264);
#endif

    if (!codec) {
        // log error: codec not found H264 on decoder
    }

    ngc_video_coders->ngc__h264_decoder = avcodec_alloc_context3(codec);

#if LIBAVCODEC_VERSION_MAJOR < 60
    if (codec->capabilities & AV_CODEC_CAP_TRUNCATED) {
        ngc_video_coders->ngc__h264_decoder->flags |= AV_CODEC_FLAG_TRUNCATED; /* we do not send complete frames */
    }
#endif
    if (codec->capabilities & AV_CODEC_FLAG_LOW_DELAY) {
        ngc_video_coders->ngc__h264_decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
    }

#ifdef AV_CODEC_FLAG2_SHOW_ALL
    ngc_video_coders->ngc__h264_decoder->flags |= AV_CODEC_FLAG2_SHOW_ALL;
#endif

    if (NGC__H264_DECODER_THREADS > 0) {
        if (codec->capabilities & AV_CODEC_CAP_SLICE_THREADS) {
            ngc_video_coders->ngc__h264_decoder->thread_count = NGC__H264_DECODER_THREADS;
            ngc_video_coders->ngc__h264_decoder->thread_type = FF_THREAD_SLICE;
            ngc_video_coders->ngc__h264_decoder->active_thread_type = FF_THREAD_SLICE;
        }

        if (NGC__H264_DECODER_THREAD_FRAME_ACTIVE == 1) {
            if (codec->capabilities & AV_CODEC_CAP_FRAME_THREADS) {
                ngc_video_coders->ngc__h264_decoder->thread_count = NGC__H264_DECODER_THREADS;
                ngc_video_coders->ngc__h264_decoder->thread_type |= FF_THREAD_FRAME;
                ngc_video_coders->ngc__h264_decoder->active_thread_type |= FF_THREAD_FRAME;
            }
        }
    }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(59, 0, 0)
    ngc_video_coders->ngc__h264_decoder->refcounted_frames = 0;
#endif
    /*   When AVCodecContext.refcounted_frames is set to 0, the returned
    *             reference belongs to the decoder and is valid only until the
    *             next call to this function or until closing or flushing the
    *             decoder. The caller may not write to it.
    */
#pragma GCC diagnostic pop

    ngc_video_coders->ngc__h264_decoder->delay = 0;
#define NGC__AV_OPT_SEARCH_CHILDREN   (1 << 0)
    av_opt_set_int(ngc_video_coders->ngc__h264_decoder->priv_data, "delay", 0, NGC__AV_OPT_SEARCH_CHILDREN);

    ngc_video_coders->ngc__h264_decoder->time_base = (AVRational) {
        1, 15
    };
    ngc_video_coders->ngc__h264_decoder->framerate = (AVRational) {
        15, 1
    };

#ifdef NGC___TRIFA_CODEC_DECODER_
        printf("setting up h264_mediacodec decoder ...\n");
        const uint8_t sps[] = {0x00, 0x00, 0x00, 0x01,      0x67, 0x42, 0xC0, 0x1E, 0xA6, 0x81, 0xE0, 0x51, 0xA1};
        // const uint8_t sps[] = {0x00, 0x00, 0x00, 0x01,      0x67, 0x42, 0x80, 0x0C, 0xE4, 0x40, 0xA0, 0xFD, 0x00, 0xDA, 0x14, 0x26, 0xA0};
        const uint8_t pps[] = {0x00, 0x00, 0x00, 0x01,      0x68, 0xCE, 0x38, 0x80};
        const size_t sps_pps_size = sizeof(sps) + sizeof(pps);

        ngc_video_coders->ngc__h264_decoder->extradata = (uint8_t *)av_mallocz(sps_pps_size + AV_INPUT_BUFFER_PADDING_SIZE);
        ngc_video_coders->ngc__h264_decoder->extradata_size = sps_pps_size;
        memset(&ngc_video_coders->ngc__h264_decoder->extradata[ngc_video_coders->ngc__h264_decoder->extradata_size],
            0, AV_INPUT_BUFFER_PADDING_SIZE);
        memcpy(ngc_video_coders->ngc__h264_decoder->extradata, sps, sizeof(sps));
        memcpy(ngc_video_coders->ngc__h264_decoder->extradata + sizeof(sps), pps, sizeof(pps));

        ngc_video_coders->ngc__h264_decoder->codec_type = AVMEDIA_TYPE_VIDEO;
        ngc_video_coders->ngc__h264_decoder->codec_id   = AV_CODEC_ID_H264;

        ngc_video_coders->ngc__h264_decoder->pix_fmt                = AV_PIX_FMT_YUV420P;
        ngc_video_coders->ngc__h264_decoder->width                  = 480;
        ngc_video_coders->ngc__h264_decoder->height                 = 640;
        printf("setting up h264_mediacodec decoder ... DONE\n");
        // av_log_set_level(AV_LOG_ERROR);
        av_log_set_level(AV_LOG_TRACE);
#endif

    if (avcodec_open2(ngc_video_coders->ngc__h264_decoder, codec, NULL) < 0) {
        // log error: could not open codec H264 on decoder
    }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#if LIBAVCODEC_VERSION_INT < AV_VERSION_INT(59, 0, 0)
    ngc_video_coders->ngc__h264_decoder->refcounted_frames = 0;
#endif
#pragma GCC diagnostic pop
    /*   When AVCodecContext.refcounted_frames is set to 0, the returned
    *             reference belongs to the decoder and is valid only until the
    *             next call to this function or until closing or flushing the
    *             decoder. The caller may not write to it.
    */

    // DECODER -------

    return (void*)ngc_video_coders;
}

static void toxav_ngc_video_reconfigure_encoder(struct ToxAV_NGC_vcoders *ngc_video_coders)
{
    if (ngc_video_coders->ngc__h264_encoder) {
        x264_encoder_close(ngc_video_coders->ngc__h264_encoder);
        x264_picture_clean(&(ngc_video_coders->ngc__h264_in_pic));
        ngc_video_coders->ngc__h264_encoder = nullptr;

        toxav_ngc_video_init_encoder_only(ngc_video_coders,
                ngc_video_coders->ngc__v_encoder_bitrate,
                ngc_video_coders->ngc__v_encoder_max_quantizer);
    }
}

void toxav_ngc_video_kill(void *vngc)
{
    struct ToxAV_NGC_vcoders *ngc_video_coders = (struct ToxAV_NGC_vcoders*)vngc;
    if (ngc_video_coders) {
        // encoder
        if (ngc_video_coders->ngc__h264_encoder) {
            x264_encoder_close(ngc_video_coders->ngc__h264_encoder);
            x264_picture_clean(&(ngc_video_coders->ngc__h264_in_pic));
            ngc_video_coders->ngc__h264_encoder = nullptr;
        }
        // decoder
        if (ngc_video_coders->ngc__h264_decoder->extradata) {
            av_free(ngc_video_coders->ngc__h264_decoder->extradata);
            ngc_video_coders->ngc__h264_decoder->extradata = NULL;
        }
        avcodec_free_context(&ngc_video_coders->ngc__h264_decoder);
        free(ngc_video_coders);
    }
}

bool toxav_ngc_video_encode(void *vngc, const uint16_t vbitrate, const uint32_t max_quantizer,
                            const uint16_t width, const uint16_t height,
                            const uint8_t *y, const uint8_t *u, const uint8_t *v,
                            uint8_t *encoded_frame_bytes, uint32_t *encoded_frame_size_bytes)
{
    if ((vngc == nullptr) || (encoded_frame_size_bytes == nullptr)) {
        return false;
    }

    struct ToxAV_NGC_vcoders *ngc_video_coders = (struct ToxAV_NGC_vcoders*)vngc;

    bool need_reconfigure_encoder = false;
    if (ngc_video_coders->ngc__v_encoder_bitrate != vbitrate)
    {
        if ((vbitrate < 90) || (vbitrate > 2000))
        {
            ngc_video_coders->ngc__v_encoder_bitrate = 200;
        }
        else
        {
            ngc_video_coders->ngc__v_encoder_bitrate = vbitrate;
        }
        need_reconfigure_encoder = true;
    }

    if (ngc_video_coders->ngc__v_encoder_max_quantizer != max_quantizer)
    {
        if ((max_quantizer < 20) || (max_quantizer > 51))
        {
            ngc_video_coders->ngc__v_encoder_max_quantizer = 49;
        }
        else
        {
            ngc_video_coders->ngc__v_encoder_max_quantizer = max_quantizer;
        }
        need_reconfigure_encoder = true;
    }

    if (need_reconfigure_encoder) {
        toxav_ngc_video_reconfigure_encoder(ngc_video_coders);
    }


    // the input picture of the encoder is made for 480x640 pixels
    if (((uint32_t)width * height) > (480 * 640)) {
        return false;
    }

    memcpy(ngc_video_coders->ngc__h264_in_pic.img.plane[0], y, width * height);
    memcpy(ngc_video_coders->ngc__h264_in_pic.img.plane[1], u, (width / 2) * (height / 2));
    memcpy(ngc_video_coders->ngc__h264_in_pic.img.plane[2], v, (width / 2) * (height / 2));

    ngc_video_coders->ngc__h264_in_pic.i_type = X264_TYPE_AUTO;

    x264_nal_t *nal = nullptr;
    int i_nal;
    int i_frame_size = x264_encoder_encode(ngc_video_coders->ngc__h264_encoder,
                                        &nal,
                                        &i_nal,
                                        &(ngc_video_coders->ngc__h264_in_pic),
                                        &(ngc_video_coders->ngc__h264_out_pic));

    if (i_frame_size < 0) {
        return false;
    } else if (i_frame_size == 0) {
        return false;
    }
    if (nal == NULL) {
        return false;
    }
    if (nal->p_payload == nullptr) {
        return false;
    }

    if (i_frame_size > 36989) {
        // log error: encoded frame does not fit in NGC custom packet
        return false;
    }

    *encoded_frame_size_bytes = i_frame_size;
    memcpy(encoded_frame_bytes, (const uint8_t *)(nal->p_payload), i_frame_size);
    return true;
}

static void toxav_ngc_video_flush_decoder(struct ToxAV_NGC_vcoders *ngc_video_coders)
{
    if (ngc_video_coders->ngc__h264_decoder) {
        // Receive and discard frames
        AVFrame *frame = av_frame_alloc();
        if (frame != nullptr) {
            while (avcodec_receive_frame(ngc_video_coders->ngc__h264_decoder, frame) == 0) {
                av_frame_unref(frame);
            }
            av_frame_free(&frame);
        }
    }
}

static bool toxav_is_h264_sps(const uint8_t *data, const uint32_t data_len)
{
    if (data_len > 7) {
        //dbg(9, "SPS:len=%d bytes:%d %d %d %d %d %d %d %d\n", data_len, data[0], data[1], data[2], data[3], data[4],
        //             data[5], data[6], data[7]);

        if (
            (data[0] == 0x00)
            &&
            (data[1] == 0x00)
            &&
            (data[2] == 0x00)
            &&
            (data[3] == 0x01)
            &&
            (((data[4] & 0x1F) == 7) || ((data[4] & 0x1F) == 8)) // only the lower 5bits of the 4th byte denote the NAL type
            // 7 --> SPS
            // 8 --> PPS
            // (data[4] == 0x67)
        ) {

            // we found a NAL unit containing the SPS
            if ((data[4] & 0x1F) == 7)
            {
                uint8_t h264_profile = data[5];
                uint8_t h264_constraint_set0_flag = ((data[6] >> 3)  & 0x01);
                uint8_t h264_constraint_set3_flag = (data[6]  & 0x01);
                uint8_t h264_level = data[7];

                if ((h264_profile == 66) && (h264_constraint_set3_flag = 0)) {
                    printf("profile=%s level=%d\n", "baseline", h264_level);
                } else if ((h264_profile == 66) && (h264_constraint_set3_flag = 1)) {
                    printf("profile=%s level=%d\n", "contrained baseline", h264_level);
                } else if ((h264_profile == 77) && (h264_constraint_set0_flag = 0)) {
                    printf("profile=%s level=%d\n", "main", h264_level);
                } else if ((h264_profile == 77) && (h264_constraint_set0_flag = 1)) {
                    printf("profile=%s level=%d\n", "extended", h264_level);
                } else if (h264_profile == 100) {
                    printf("profile=%s level=%d\n", "high", h264_level);
                } else if (h264_profile == 110) {
                    printf("profile=%s level=%d\n", "high10", h264_level);
                } else if (h264_profile == 122) {
                    printf("profile=%s level=%d\n", "high422", h264_level);
                } else if (h264_profile == 244) {
                    printf("profile=%s level=%d\n", "high444", h264_level);
                } else {
                    printf("profile=%s level=%d\n", "unkwn", h264_level);
                }
            }

            if ((data[4] & 0x1F) == 7)
            {
                printf("SPS:");
            }
            else
            {
                printf("PPS:");
            }
            printf(" len=%d", data_len);
            for(int j=0;j<data_len;j++)
            {
                printf(" 0x%02hhX", data[j]);
            }
            printf("\n");

            return true;
        }
    }

    return false;
}

bool toxav_ngc_video_decode(void *vngc, uint8_t *encoded_frame_bytes, uint32_t encoded_frame_size_bytes,
                            uint16_t width, uint16_t height,
                            uint8_t *y, uint8_t *u, uint8_t *v,
                            int32_t *ystride, int32_t *ustride, int32_t *vstride,
                            uint8_t flush_decoder)
{
    if (vngc == nullptr) {
        return false;
    }

    struct ToxAV_NGC_vcoders *ngc_video_coders = (struct ToxAV_NGC_vcoders*)vngc;

    if ((y == nullptr) || (u == nullptr) || (v == nullptr)) {
        return false;
    }
    if ((ystride == nullptr) || (ustride == nullptr) || (vstride == nullptr)) {
        return false;
    }
    if (encoded_frame_bytes == nullptr) {
        return false;
    }
    if (encoded_frame_size_bytes < 1) {
        return false;
    }

    // flush decoder
    if (flush_decoder == 1) {
        toxav_ngc_video_flush_decoder(ngc_video_coders);
    }

    AVPacket *compr_data = av_packet_alloc();
    if (compr_data == NULL) {
        return false;
    }

    compr_data->data = encoded_frame_bytes;
    compr_data->size = (int)encoded_frame_size_bytes; // hmm, "int" again

    // DEBUG // toxav_is_h264_sps(compr_data->data, compr_data->size);

    compr_data->dts = 1;
    compr_data->pts = 2;
    compr_data->duration = 0;

    int result_send_packet = avcodec_send_packet(ngc_video_coders->ngc__h264_decoder, compr_data);
    if (result_send_packet != 0) {
        av_packet_free(&compr_data);
        //printf("toxav_ngc_video_decode:error:007:res=%d (%d) (%d) (%d) (%d)\n", result_send_packet, AVERROR(EAGAIN), AVERROR_EOF, AVERROR(EINVAL), AVERROR(ENOMEM));
        return false;
    }

    int ret_ = 0;
    int result = false;
    while (ret_ >= 0) {
        AVFrame *frame = av_frame_alloc();
        if (frame == NULL) {
            //printf("toxav_ngc_video_decode:error:008\n");
            break;
        }
        ret_ = avcodec_receive_frame(ngc_video_coders->ngc__h264_decoder, frame);
        if (ret_ == AVERROR(EAGAIN) || ret_ == AVERROR_EOF) {
            //printf("toxav_ngc_video_decode:error:009\n");
            av_frame_free(&frame);
            break;
        } else if (ret_ < 0) {
            //printf("toxav_ngc_video_decode:error:010\n");
            av_frame_free(&frame);
            break;
        } else if (ret_ == 0) {
            //printf("toxav_ngc_video_decode:FRAME:011\n");
            if ((frame->data[0] != NULL) && (frame->data[1] != NULL) && (frame->data[2] != NULL)) {
                // ------ GOT a VIDEO FRAME ------
                if ((width < frame->linesize[0]) || (height != frame->height)
                        || ((width / 2) < frame->linesize[1]) || ((width / 2) < frame->linesize[2])) {
                    // log error: video frame stride and height do no match input buffer stride and height
                    //printf("toxav_ngc_video_decode:error:012\n");
                    av_frame_free(&frame);
                    continue;
                } else {
                    *ystride = frame->linesize[0];
                    *ustride = frame->linesize[1];
                    *vstride = frame->linesize[2];
                    memcpy(y, (const uint8_t *)frame->data[0], frame->height * frame->linesize[0]);
                    memcpy(u, (const uint8_t *)frame->data[1], (frame->height / 2) * frame->linesize[1]);
                    memcpy(v, (const uint8_t *)frame->data[2], (frame->height / 2) * frame->linesize[2]);
                    result = true;
                    //printf("toxav_ngc_video_decode:FRAME:013a:OK\n");
                    av_frame_free(&frame);
                    continue;
                }
                // ------ GOT a VIDEO FRAME ------
            } else if ((frame->format == 23) && (frame->linesize[0] > 1)
                    && (frame->linesize[1] > 1) && (frame->data[0]) && (frame->data[1])) {
                    if ((width < frame->linesize[0]) || (height != frame->height)
                            || (width < frame->linesize[1])) {
                        // log error: video frame stride and height do no match input buffer stride and height
                        av_frame_free(&frame);
                        continue;
                    }
                    *ystride = frame->linesize[0];
                    *ustride = frame->linesize[1] / 2;
                    *vstride = frame->linesize[1] / 2;
                    memcpy(y, (const uint8_t *)frame->data[0], frame->height * frame->linesize[0]);
                    const uint8_t *u_c = (const uint8_t *)frame->data[1];
                    const uint8_t *v_c = (const uint8_t *)frame->data[1];
                    uint8_t *u_p = u;
                    uint8_t *v_p = v;
                    v_p++;
                    for (int yy=0;yy<(frame->height/2);yy++) {
                        for (int x=0;x<(*ustride);x++) {
                            *u_p=*u_c;
                            *v_p=*v_c;
                            u_c=u_c+2;
                            v_c=v_c+2;
                            u_p++;
                            v_p++;
                        }
                    }
                    result = true;
                    //printf("toxav_ngc_video_decode:FRAME:013b:OK\n");
                    av_frame_free(&frame);
                    continue;
            } else {
                // log error: no frame data
                //printf("toxav_ngc_video_decode:error:014:frame:w=%d h=%d format=%d\n", frame->width, frame->height, frame->format);
                //for (int i=0; i<AV_NUM_DATA_POINTERS; i++)
                //{
                //    printf("toxav_ngc_video_decode:error:014:i=%d:stride=%d p=%p\n", i, frame->linesize[i], frame->data[i]);
                //}
            }
        } else {
            // log error: some other error
            //printf("toxav_ngc_video_decode:error:015\n");
        }
        av_frame_free(&frame);
    }
    av_packet_free(&compr_data);

    return result;
}

#define NGC__AUDIO_OPUS_COMPLEXITY (10)
#define NGC__AUDIO_OPUS_PACKET_LOSS_PERC (4)
#define NGC__AUDIO_MAX_ENCODED_DATA_BYTES (TOX_MAX_CUSTOM_PACKET_SIZE - 1 - 10) // 10 bytes for NGC audio packet header
#define NGC__AUDIO_MAX_PCM_DATA_BYTES (5760)

struct ToxAV_NGC_acoders {
    OpusEncoder *ngc__opus_encoder;
    OpusDecoder *ngc__opus_decoder;
    int32_t ngc__a_encoder_bitrate;
    int32_t ngc__a_encoder_sampling_rate;
    int32_t ngc__a_encoder_channel_count;
};

void* toxav_ngc_audio_init(const int32_t bit_rate, const int32_t sampling_rate, const int32_t channel_count)
{
    struct ToxAV_NGC_acoders *ngc_audio_coders = calloc(1, sizeof(struct ToxAV_NGC_acoders));

    if (ngc_audio_coders == nullptr) {
        return nullptr;
    }

    // ENCODER -------
    int status_enc = OPUS_OK;
    OpusEncoder *opus_encoder = opus_encoder_create(sampling_rate, channel_count, OPUS_APPLICATION_VOIP, &status_enc);

    if (status_enc != OPUS_OK) {
        printf("Error while starting audio encoder: %s\n", opus_strerror(status_enc));
        ngc_audio_coders->ngc__opus_encoder = nullptr;
        opus_encoder = nullptr;
    } else {
        printf("starting audio encoder OK: %s\n", opus_strerror(status_enc));
        ngc_audio_coders->ngc__opus_encoder = opus_encoder;
    }

    ngc_audio_coders->ngc__a_encoder_sampling_rate = sampling_rate;
    ngc_audio_coders->ngc__a_encoder_channel_count = channel_count;
    ngc_audio_coders->ngc__a_encoder_bitrate = bit_rate;

    // bitrate in bits per second !!
    // Rates from 500 to 512000 bits per second are meaningful
    // an encoder that is not there, or was destroyed after an error, is not used again
    if (opus_encoder != nullptr) {
        status_enc = opus_encoder_ctl(opus_encoder, OPUS_SET_BITRATE(bit_rate));
        if (status_enc != OPUS_OK) {
            printf("Error while setting encoder ctl: %s\n", opus_strerror(status_enc));
            opus_encoder_destroy(opus_encoder);
            ngc_audio_coders->ngc__opus_encoder = nullptr;
            opus_encoder = nullptr;
        }
    }

    if (opus_encoder != nullptr) {
        status_enc = opus_encoder_ctl(opus_encoder, OPUS_SET_VBR(1));
        if (status_enc != OPUS_OK) {
            printf("Error while setting encoder ctl: %s\n", opus_strerror(status_enc));
            opus_encoder_destroy(opus_encoder);
            ngc_audio_coders->ngc__opus_encoder = nullptr;
            opus_encoder = nullptr;
        }
    }

    if (opus_encoder != nullptr) {
        status_enc = opus_encoder_ctl(opus_encoder, OPUS_SET_INBAND_FEC(1));
        status_enc = opus_encoder_ctl(opus_encoder, OPUS_SET_PACKET_LOSS_PERC(NGC__AUDIO_OPUS_PACKET_LOSS_PERC));

        printf("starting audio encoder complexity: %d\n", (int)NGC__AUDIO_OPUS_COMPLEXITY);
        status_enc = opus_encoder_ctl(opus_encoder, OPUS_SET_COMPLEXITY(NGC__AUDIO_OPUS_COMPLEXITY));

        if (status_enc != OPUS_OK) {
            printf("Error while setting encoder ctl: %s\n", opus_strerror(status_enc));
            opus_encoder_destroy(opus_encoder);
            ngc_audio_coders->ngc__opus_encoder = nullptr;
            opus_encoder = nullptr;
        }
    }
    // ENCODER -------

    // DECODER -------
    int status_dec;
    ngc_audio_coders->ngc__opus_decoder = opus_decoder_create(sampling_rate, channel_count, &status_dec);

    if (status_dec != OPUS_OK) {
        printf("Error while starting audio decoder: %s\n", opus_strerror(status_dec));
        opus_decoder_destroy(ngc_audio_coders->ngc__opus_decoder);
        ngc_audio_coders->ngc__opus_decoder = nullptr;
    }
    // DECODER -------

    return (void*)ngc_audio_coders;
}

void toxav_ngc_audio_kill(void *angc)
{
    struct ToxAV_NGC_acoders *ngc_audio_coders = (struct ToxAV_NGC_acoders*)angc;
    if (ngc_audio_coders) {
        if (ngc_audio_coders->ngc__opus_encoder) {
            opus_encoder_destroy(ngc_audio_coders->ngc__opus_encoder);
            ngc_audio_coders->ngc__opus_encoder = nullptr;
        }

        if (ngc_audio_coders->ngc__opus_decoder) {
            opus_decoder_destroy(ngc_audio_coders->ngc__opus_decoder);
            ngc_audio_coders->ngc__opus_decoder = nullptr;
        }
        free(ngc_audio_coders);
    }
}

bool toxav_ngc_audio_encode(void *angc, const int16_t *pcm, const int32_t sample_count_per_frame,
                        uint8_t *encoded_frame_bytes, uint32_t *encoded_frame_size_bytes)
{
    if (!pcm) {
        return false;
    }

    if (sample_count_per_frame <= 0) {
        return false;
    }

    if (!encoded_frame_bytes) {
        return false;
    }

    if (!encoded_frame_size_bytes) {
        return false;
    }

    struct ToxAV_NGC_acoders *ngc_audio_coders = (struct ToxAV_NGC_acoders*)angc;
    if ((ngc_audio_coders) && (ngc_audio_coders->ngc__opus_encoder)) {

        const int max_data_bytes = NGC__AUDIO_MAX_ENCODED_DATA_BYTES;
        const int encoded_bytes = opus_encode(ngc_audio_coders->ngc__opus_encoder,
                pcm,
                sample_count_per_frame,
                encoded_frame_bytes,
                max_data_bytes);

        if (encoded_bytes <= 0) {
            printf("Failed to encode frame %s\n", opus_strerror(encoded_bytes));
        } else {
            *encoded_frame_size_bytes = encoded_bytes;
            return true;
        }
    }

    return false;
}

int32_t toxav_ngc_audio_decode(void *angc, const uint8_t *encoded_frame_bytes,
                        const uint32_t encoded_frame_size_bytes,
                        int16_t *pcm_decoded)
{
    if (!pcm_decoded) {
        return -1;
    }

    if (!encoded_frame_bytes) {
        return -1;
    }

    if (encoded_frame_size_bytes < 1) {
        return -1;
    }

    struct ToxAV_NGC_acoders *ngc_audio_coders = (struct ToxAV_NGC_acoders*)angc;
    if ((ngc_audio_coders) && (ngc_audio_coders->ngc__opus_decoder)) {
        //
        // Number of samples per channel of available space in *pcm, if less than
        // the maximum frame size (120ms) some frames can not be decoded
        const int max_frame_size = NGC__AUDIO_MAX_PCM_DATA_BYTES;
        //
        const int samples_decoded = opus_decode(ngc_audio_coders->ngc__opus_decoder,
                encoded_frame_bytes, encoded_frame_size_bytes,
                pcm_decoded, max_frame_size, 0);

        if (samples_decoded <= 0) {
            printf("Decoding error: %s\n", opus_strerror(samples_decoded));
        } else {
            // const int frame_duration = (samples_decoded * 1000) / ngc_audio_coders->ngc__a_encoder_sampling_rate;
            // printf("Decoding frame_duration=%d samples_decoded=%d sampling_rate=%d\n",
            //    frame_duration, samples_decoded, ngc_audio_coders->ngc__a_encoder_sampling_rate);
            return samples_decoded;
        }
    }
    return -1;
}

