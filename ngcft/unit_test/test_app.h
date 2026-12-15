/*
 * test_app.h - a small app that uses ngcft, for the unit tests.
 *
 * Each App is one client: it has a fake Tox, an NGCFT and some files in
 * memory. step(ms) lets time pass for all clients.
 */
#ifndef TEST_APP_H
#define TEST_APP_H

#include "ngcft.h"
#include "test_framework.h"
#include "tox_mocks.h"

#define MAX_APPS  MOCK_MAX_NODES
#define MAX_FILES 200
#define CHUNK     NGCFT_CHUNK_SIZE

#define UNUSED_FUNCTION __attribute__((unused)) static

typedef enum Answer
{
    ANSWER_YES,
    ANSWER_NO,
    ANSWER_LATER
} Answer;

/* One transfer as the app sees it. */
typedef struct App_File
{
    uint8_t group_id[32];
    uint8_t sender_key[32];
    uint8_t receiver_key[32];
    uint8_t file_id[32];

    uint8_t *bytes;          /* to read from, or to write to */
    uint64_t size;
    bool can_read;           /* false: on_read and on_request return false */
    bool can_write;
    uint64_t written;        /* bytes up to here are in bytes[] */

    /* What did ngcft tell us? */
    int offers;
    int requests;
    int reads;
    int writes;
    int ended;
    NGCFT_End_Reason reason;
    uint32_t kind;
    char filename[TOX_MAX_FILENAME_LENGTH + 1];
    size_t filename_length;
    bool is_active;          /* for checking: between start and on_ended */
} App_File;

typedef struct App
{
    Tox *tox;
    NGCFT *ft;
    Answer answer;
    App_File files[MAX_FILES];
    int file_count;
    int bad_calls;           /* ngcft has done something that is not allowed */
    const char *bad_text;
} App;

static App *g_apps[MAX_APPS];

UNUSED_FUNCTION void bad_call(App *app, const char *text)
{
    app->bad_calls++;
    app->bad_text = text;
}

/* Find it by the 4 IDs, or add it. */
UNUSED_FUNCTION App_File *app_file(App *app, const uint8_t *group_id, const uint8_t *sender_key,
                                   const uint8_t *receiver_key, const uint8_t *file_id)
{
    for (int i = 0; i < app->file_count; i++)
    {
        App_File *file = &app->files[i];

        if (memcmp(file->group_id, group_id, 32) == 0
            && memcmp(file->sender_key, sender_key, 32) == 0
            && memcmp(file->receiver_key, receiver_key, 32) == 0
            && memcmp(file->file_id, file_id, 32) == 0)
        {
            return file;
        }
    }

    if (app->file_count >= MAX_FILES)
    {
        printf("too many files\n");
        abort();
    }

    App_File *file = &app->files[app->file_count];
    app->file_count++;
    memset(file, 0, sizeof(App_File));
    memcpy(file->group_id, group_id, 32);
    memcpy(file->sender_key, sender_key, 32);
    memcpy(file->receiver_key, receiver_key, 32);
    memcpy(file->file_id, file_id, 32);
    file->can_write = true;
    return file;
}

UNUSED_FUNCTION void on_offer(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                              const uint8_t *receiver_key, const uint8_t *file_id, uint32_t kind,
                              uint64_t file_size, const uint8_t *filename, size_t filename_length,
                              void *user_data)
{
    App *app = (App *)user_data;
    App_File *file = app_file(app, group_id, sender_key, receiver_key, file_id);

    if (tox != app->tox || filename[filename_length] != 0)
    {
        bad_call(app, "on_offer: wrong parameters");
    }

    if (file->is_active && file->offers > 0)
    {
        bad_call(app, "on_offer: this transfer is running");
    }

    file->is_active = true;
    file->offers++;
    file->kind = kind;
    file->size = file_size;
    file->written = 0;
    file->filename_length = filename_length;
    memcpy(file->filename, filename, filename_length + 1);
    free(file->bytes);
    file->bytes = (uint8_t *)calloc(1, file_size < 50000000 ? (size_t)file_size + 1 : 1);

    if (app->answer != ANSWER_LATER)
    {
        if (!ngcft_answer(app->ft, group_id, sender_key, receiver_key, file_id,
                          app->answer == ANSWER_YES))
        {
            bad_call(app, "ngcft_answer() in on_offer returned false");
        }
    }
}

UNUSED_FUNCTION bool on_request(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                                const uint8_t *receiver_key, const uint8_t *file_id,
                                void *user_data)
{
    App *app = (App *)user_data;
    App_File *file = app_file(app, group_id, sender_key, receiver_key, file_id);
    file->requests++;
    (void)tox;

    if (file->is_active)
    {
        bad_call(app, "on_request: this transfer is running");
    }

    if (!file->can_read)
    {
        return false;
    }

    if (app->answer == ANSWER_LATER)
    {
        return true;
    }

    file->is_active = true;

    if (!ngcft_offer(app->ft, group_id, sender_key, receiver_key, file_id, 0, file->size,
                     (const uint8_t *)file->filename, strlen(file->filename)))
    {
        bad_call(app, "ngcft_offer() in on_request returned false");
    }

    return true;
}

UNUSED_FUNCTION bool on_read(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                             const uint8_t *receiver_key, const uint8_t *file_id,
                             uint64_t position, uint8_t *data, size_t length, void *user_data)
{
    App *app = (App *)user_data;
    App_File *file = app_file(app, group_id, sender_key, receiver_key, file_id);
    file->reads++;
    (void)tox;

    if (!file->is_active)
    {
        bad_call(app, "on_read: this transfer is not running");
    }

    if (length == 0 || length > CHUNK || position >= file->size || length > file->size - position)
    {
        bad_call(app, "on_read: wrong position or length");
        return false;
    }

    if (!file->can_read)
    {
        return false;
    }

    if (file->bytes != NULL)
    {
        memcpy(data, file->bytes + position, length);
    }

    return true;
}

UNUSED_FUNCTION bool on_write(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                              const uint8_t *receiver_key, const uint8_t *file_id,
                              uint64_t position, const uint8_t *data, size_t length,
                              void *user_data)
{
    App *app = (App *)user_data;
    App_File *file = app_file(app, group_id, sender_key, receiver_key, file_id);
    file->writes++;
    (void)tox;

    if (!file->is_active)
    {
        bad_call(app, "on_write: this transfer is not running");
    }

    if (position != file->written && position != 0)
    {
        bad_call(app, "on_write: wrong position");
    }

    if (length == 0 || position > file->size || length > file->size - position)
    {
        bad_call(app, "on_write: wrong length");
        return false;
    }

    if (!file->can_write)
    {
        return false;
    }

    memcpy(file->bytes + position, data, length);
    file->written = position + length;
    return true;
}

UNUSED_FUNCTION void on_ended(Tox *tox, const uint8_t *group_id, const uint8_t *sender_key,
                              const uint8_t *receiver_key, const uint8_t *file_id,
                              NGCFT_End_Reason reason, void *user_data)
{
    App *app = (App *)user_data;
    App_File *file = app_file(app, group_id, sender_key, receiver_key, file_id);
    (void)tox;

    if (!file->is_active)
    {
        bad_call(app, "on_ended: this transfer is not running");
    }

    file->is_active = false;
    file->ended++;
    file->reason = reason;
}

/* Start ngcft for this app, also after a restart. */
UNUSED_FUNCTION void app_start(App *app)
{
    app->ft = ngcft_new();

    if (app->ft == NULL)
    {
        abort();
    }

    ngcft_set_on_offer_cb(app->ft, on_offer, app);
    ngcft_set_on_request_cb(app->ft, on_request, app);
    ngcft_set_on_read_cb(app->ft, on_read, app);
    ngcft_set_on_write_cb(app->ft, on_write, app);
    ngcft_set_on_ended_cb(app->ft, on_ended, app);
    mock_set_callback(app->tox, ngcft_feed, app->ft);
}

UNUSED_FUNCTION App *app_new(void)
{
    App *app = (App *)calloc(1, sizeof(App));

    if (app == NULL)
    {
        abort();
    }

    app->tox = mock_tox_new();
    app_start(app);
    int i = 0;

    while (g_apps[i] != NULL)
    {
        i++;
    }

    g_apps[i] = app;
    return app;
}

/* The system has killed the app and started it again. ngcft has lost everything. */
UNUSED_FUNCTION void app_restart(App *app)
{
    ngcft_kill(app->ft);
    mock_restart(app->tox);

    for (int i = 0; i < app->file_count; i++)
    {
        app->files[i].is_active = false;
    }

    app_start(app);
}

UNUSED_FUNCTION void free_apps(void)
{
    for (int i = 0; i < MAX_APPS; i++)
    {
        App *app = g_apps[i];

        if (app == NULL)
        {
            continue;
        }

        for (int k = 0; k < app->file_count; k++)
        {
            free(app->files[k].bytes);
        }

        ngcft_kill(app->ft);
        mock_tox_kill(app->tox);
        free(app);
        g_apps[i] = NULL;
    }
}

/* One round of the main loop of each client. */
UNUSED_FUNCTION void round_of_all(uint64_t ms)
{
    mock_advance(ms);
    mock_deliver();

    for (int i = 0; i < MAX_APPS; i++)
    {
        if (g_apps[i] != NULL && !mock_is_frozen(g_apps[i]->tox))
        {
            ngcft_iterate(g_apps[i]->ft, g_apps[i]->tox);
        }
    }
}

/* Let this time pass, with a round every 20 ms. */
UNUSED_FUNCTION void step(uint64_t ms)
{
    for (uint64_t time = 0; time < ms; time += 20)
    {
        round_of_all(20);
    }
}

/* Did ngcft never do something wrong? */
UNUSED_FUNCTION bool apps_are_ok(void)
{
    for (int i = 0; i < MAX_APPS; i++)
    {
        if (g_apps[i] != NULL && g_apps[i]->bad_calls > 0)
        {
            printf("client %d: %s\n", i, g_apps[i]->bad_text);
            return false;
        }
    }

    return true;
}

/* Byte of a test file. Two seeds give two different files. */
UNUSED_FUNCTION uint8_t file_byte(uint32_t seed, uint64_t position)
{
    uint64_t value = (position + 1) * 2654435761u + seed * 40503u;
    return (uint8_t)((value >> 13) ^ value);
}

UNUSED_FUNCTION void file_fill(App_File *file, uint32_t seed, uint64_t size)
{
    free(file->bytes);
    file->bytes = (uint8_t *)malloc((size_t)size + 1);
    file->size = size;
    file->can_read = true;

    for (uint64_t i = 0; i < size; i++)
    {
        file->bytes[i] = file_byte(seed, i);
    }
}

/* The 4 IDs of a transfer in a test, and what both apps know about it. */
typedef struct Test_Transfer
{
    App *from_app;
    App *to_app;
    uint8_t group_id[32];
    uint8_t sender_key[32];
    uint8_t receiver_key[32];
    uint8_t file_id[32];
} Test_Transfer;

UNUSED_FUNCTION Test_Transfer make_transfer(App *from, App *to, int group, uint8_t file_id)
{
    Test_Transfer t;
    t.from_app = from;
    t.to_app = to;
    mock_group_id(group, t.group_id);
    mock_key(from->tox, group, t.sender_key);
    mock_key(to->tox, group, t.receiver_key);
    memset(t.file_id, file_id, 32);
    return t;
}

/* The file of the sender, and the file of the receiver. The pointers stay valid. */
UNUSED_FUNCTION App_File *from_file(const Test_Transfer *t)
{
    return app_file(t->from_app, t->group_id, t->sender_key, t->receiver_key, t->file_id);
}

UNUSED_FUNCTION App_File *to_file(const Test_Transfer *t)
{
    return app_file(t->to_app, t->group_id, t->sender_key, t->receiver_key, t->file_id);
}

UNUSED_FUNCTION bool offer(const Test_Transfer *t)
{
    App_File *file = from_file(t);
    bool is_ok = ngcft_offer(t->from_app->ft, t->group_id, t->sender_key, t->receiver_key,
                             t->file_id, file->kind, file->size,
                             (const uint8_t *)file->filename, strlen(file->filename));

    if (is_ok)
    {
        file->is_active = true;
    }

    return is_ok;
}

UNUSED_FUNCTION bool request(const Test_Transfer *t)
{
    bool is_ok = ngcft_request(t->to_app->ft, t->group_id, t->sender_key, t->receiver_key,
                               t->file_id);

    if (is_ok)
    {
        App_File *file = to_file(t);
        file->is_active = true;
        file->offers = 0;
    }

    return is_ok;
}

UNUSED_FUNCTION bool stop(App *app, const Test_Transfer *t)
{
    return ngcft_stop(app->ft, t->group_id, t->sender_key, t->receiver_key, t->file_id);
}

UNUSED_FUNCTION bool answer(const Test_Transfer *t, bool accept)
{
    return ngcft_answer(t->to_app->ft, t->group_id, t->sender_key, t->receiver_key, t->file_id,
                        accept);
}

UNUSED_FUNCTION bool same_content(const Test_Transfer *t)
{
    const App_File *from = from_file(t);
    const App_File *to = to_file(t);
    return from->size == to->size && to->written == to->size
           && memcmp(from->bytes, to->bytes, (size_t)from->size) == 0;
}

/* Both apps know that it is complete, and the content is right. */
UNUSED_FUNCTION bool is_complete(const Test_Transfer *t)
{
    return from_file(t)->ended == 1 && to_file(t)->ended == 1
           && from_file(t)->reason == NGCFT_END_REASON_COMPLETE
           && to_file(t)->reason == NGCFT_END_REASON_COMPLETE && same_content(t);
}

/* Both apps know that it has ended with this reason. */
UNUSED_FUNCTION bool both_ended(const Test_Transfer *t, NGCFT_End_Reason reason)
{
    return from_file(t)->ended == 1 && to_file(t)->ended == 1
           && from_file(t)->reason == reason && to_file(t)->reason == reason;
}

/* How many packets does each client send in the next minute? */
UNUSED_FUNCTION uint32_t packets_in_a_minute(void)
{
    uint32_t before = 0;
    uint32_t after = 0;

    for (int id = 0xC0; id <= 0xC7; id++)
    {
        before += mock_sent((uint8_t)id);
    }

    step(60000);

    for (int id = 0xC0; id <= 0xC7; id++)
    {
        after += mock_sent((uint8_t)id);
    }

    return after - before;
}

#endif
