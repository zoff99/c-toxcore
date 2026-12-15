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

struct NGCFT
{
    struct NGCFT *next;              /* protected by ngcft_all_lock */
    uint32_t users;                  /* protected by ngcft_all_lock, see ngcft_enter() */

    pthread_mutex_t lock;            /* protects everything below */

    /* For ngcft_iterate(). */
    bool is_iterating;
    pthread_t iterate_thread;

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
