/*
 * test_ngcft_packets.c - the packets on the wire are exactly as in
 * docs/ngcft_spec.md, and broken packets do nothing.
 */
#include "test_app.h"

static uint8_t g_packet[256][1400];       /* the last packet with each packet id */
static size_t g_length[256];
static bool g_is_lossless[256];

static void spy(const Tox *from, const uint8_t *data, size_t length, bool lossless)
{
    (void)from;
    memcpy(g_packet[data[0]], data, length);
    g_length[data[0]] = length;
    g_is_lossless[data[0]] = lossless;
}

/* Little endian, the lowest byte first. */
static void put_number(uint8_t *out, uint64_t number, int count)
{
    for (int i = 0; i < count; i++)
    {
        out[i] = (uint8_t)(number >> (8 * i));
    }
}

/* Write the header of 129 bytes. */
static void put_header(uint8_t *packet, uint8_t packet_id, const Test_Transfer *t)
{
    packet[0] = packet_id;
    memcpy(packet + 1, t->group_id, 32);
    memcpy(packet + 33, t->sender_key, 32);
    memcpy(packet + 65, t->receiver_key, 32);
    memcpy(packet + 97, t->file_id, 32);
}

static void put_fingerprint(uint8_t *packet, uint8_t packet_id, const Test_Transfer *t)
{
    uint8_t ids[129];
    uint8_t hash[32];
    put_header(ids, 0, t);
    tox_hash(hash, ids + 1, 128);
    packet[0] = packet_id;
    memcpy(packet + 1, hash, 16);
}

/* A peer sends these bytes, without using ngcft. */
static bool send_raw(const App *from, const App *to, const uint8_t *data, size_t length)
{
    Tox_Err_Group_Send_Custom_Private_Packet error;
    uint32_t peer_id = mock_get_peer_id(from->tox, 0, to->tox);
    return tox_group_send_custom_private_packet(from->tox, 0, peer_id, true, data, length, &error);
}

/* ------------------------------------------------------------------ */

static bool test_fingerprint_is_like_in_the_spec(void)
{
    static const uint8_t want[16] =
    {
        0xFE, 0xFE, 0x0B, 0x60, 0x76, 0x0D, 0x09, 0xAD,
        0x6B, 0xC1, 0xAD, 0xD6, 0x3E, 0xDF, 0xB2, 0x7B
    };
    Test_Transfer t;
    memset(t.group_id, 1, 32);
    memset(t.sender_key, 2, 32);
    memset(t.receiver_key, 3, 32);
    memset(t.file_id, 4, 32);
    uint8_t packet[17];
    put_fingerprint(packet, 0xC3, &t);
    T_ASSERT_MEM_EQ(packet + 1, want, 16, "fingerprint");
    return true;
}

static bool test_init_packet(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_spy(spy);
    Test_Transfer t = make_transfer(a, b, 0, 7);
    App_File *file = from_file(&t);
    file_fill(file, 1, 5000);
    file->kind = 0x11223344;
    strcpy(file->filename, "cat.jpg");
    T_ASSERT_TRUE(offer(&t), "offer");
    step(20);

    uint8_t want[397] = { 0 };
    put_header(want, 0xC1, &t);
    want[129] = 2;
    put_number(want + 130, 0x11223344, 4);
    put_number(want + 134, 5000, 8);
    memcpy(want + 142, "cat.jpg", 7);
    T_ASSERT_INT_EQ(g_length[0xC1], 397, "INIT length");
    T_ASSERT_MEM_EQ(g_packet[0xC1], want, 397, "INIT bytes");
    T_ASSERT_TRUE(g_is_lossless[0xC1], "INIT is lossless");
    free_apps();
    return true;
}

static bool test_other_packets(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_spy(spy);
    mock_net(0, 30, 0);
    Test_Transfer t = make_transfer(a, b, 0, 7);
    file_fill(from_file(&t), 1, CHUNK + 100);
    T_ASSERT_TRUE(request(&t), "request");
    step(3000);
    T_ASSERT_TRUE(is_complete(&t), "complete");

    uint8_t want[1361] = { 0 };
    put_header(want, 0xC0, &t);
    want[129] = 2;
    T_ASSERT_INT_EQ(g_length[0xC0], 130, "REQUEST length");
    T_ASSERT_MEM_EQ(g_packet[0xC0], want, 130, "REQUEST bytes");

    memset(want, 0, sizeof(want));
    put_header(want, 0xC2, &t);
    want[129] = 2;
    T_ASSERT_INT_EQ(g_length[0xC2], 138, "INIT_ACK length");
    T_ASSERT_MEM_EQ(g_packet[0xC2], want, 138, "INIT_ACK bytes");

    memset(want, 0, sizeof(want));
    put_fingerprint(want, 0xC3, &t);
    put_number(want + 17, CHUNK, 8);
    memcpy(want + 25, from_file(&t)->bytes + CHUNK, 100);
    T_ASSERT_INT_EQ(g_length[0xC3], 125, "DATA length");
    T_ASSERT_MEM_EQ(g_packet[0xC3], want, 125, "DATA bytes");
    T_ASSERT_FALSE(g_is_lossless[0xC3], "DATA is lossy");

    memset(want, 0, sizeof(want));
    put_header(want, 0xC6, &t);
    T_ASSERT_INT_EQ(g_length[0xC6], 130, "END length");
    T_ASSERT_MEM_EQ(g_packet[0xC6], want, 130, "END bytes");
    want[0] = 0xC5;
    T_ASSERT_INT_EQ(g_length[0xC5], 129, "END_ACK length");
    T_ASSERT_MEM_EQ(g_packet[0xC5], want, 129, "END_ACK bytes");
    T_ASSERT_TRUE(g_is_lossless[0xC5] && g_is_lossless[0xC6], "END is lossless");
    free_apps();
    return true;
}

/* A receiver that has chunk 0 and chunk 2 answers: position = 1 chunk, bit 1. */
static bool test_data_ack_and_resume_packet(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 7);
    uint8_t init[397] = { 0 };
    put_header(init, 0xC1, &t);
    init[129] = 2;
    put_number(init + 134, 10 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, init, sizeof(init)), "send INIT");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    mock_set_spy(spy);

    uint8_t data[25 + CHUNK] = { 0 };
    put_fingerprint(data, 0xC3, &t);
    put_number(data + 17, 2 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, data, sizeof(data)), "send chunk 2");
    put_number(data + 17, 0, 8);
    T_ASSERT_TRUE(send_raw(a, b, data, sizeof(data)), "send chunk 0");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);

    uint8_t want[129] = { 0 };
    put_fingerprint(want, 0xC4, &t);
    put_number(want + 17, CHUNK, 8);
    put_number(want + 25, 2, 4);
    T_ASSERT_INT_EQ(g_length[0xC4], 29, "DATA_ACK length");
    T_ASSERT_MEM_EQ(g_packet[0xC4], want, 29, "DATA_ACK bytes");
    T_ASSERT_FALSE(g_is_lossless[0xC4], "DATA_ACK is lossy");

    /* No DATA for 30 seconds: the receiver sends RESUME. */
    for (int i = 0; i < 31 * 50; i++)
    {
        mock_advance(20);
        ngcft_iterate(b->ft, b->tox);
    }

    T_ASSERT_INT_EQ(mock_sent(0xC4), 1, "no DATA_ACK without DATA");
    put_header(want, 0xC7, &t);
    T_ASSERT_INT_EQ(g_length[0xC7], 129, "RESUME length");
    T_ASSERT_MEM_EQ(g_packet[0xC7], want, 129, "RESUME bytes");
    T_ASSERT_TRUE(g_is_lossless[0xC7], "RESUME is lossless");
    free_apps();
    return true;
}

/* INIT_ACK comes twice, and the second one is older than some DATA_ACKs. Then the
 * receiver has more than the sender thinks. It must go on at once. */
static bool test_old_init_ack(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_callback(a->tox, NULL, NULL);
    Test_Transfer t = make_transfer(b, a, 0, 1);         /* b sends */
    file_fill(from_file(&t), 1, 100 * CHUNK);
    T_ASSERT_TRUE(offer(&t), "offer");
    ngcft_iterate(b->ft, b->tox);
    uint8_t init_ack[138] = { 0 };
    uint8_t data_ack[29] = { 0 };
    put_header(init_ack, 0xC2, &t);
    init_ack[129] = 2;
    put_fingerprint(data_ack, 0xC4, &t);

    for (int round = 0; round < 2; round++)
    {
        T_ASSERT_TRUE(send_raw(a, b, init_ack, 138), "send INIT_ACK");
        mock_deliver();
        ngcft_iterate(b->ft, b->tox);
    }

    put_number(data_ack + 17, 10 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, data_ack, 29), "send DATA_ACK");
    mock_set_spy(spy);
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    uint8_t want[8];
    put_number(want, 12 * CHUNK, 8);
    T_ASSERT_MEM_EQ(g_packet[0xC3] + 17, want, 8, "chunk 10, 11 and 12 are sent now");

    /* Too far away: this is nonsense and changes nothing. */
    memset(g_packet[0xC3], 0, sizeof(g_packet[0xC3]));
    put_number(data_ack + 17, 43 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, data_ack, 29), "send DATA_ACK");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_INT_EQ(g_packet[0xC3][0], 0, "no DATA");
    T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    free_apps();
    return true;
}

/* Chunk 32 is too far away. It must not be taken for chunk 0. */
static bool test_chunk_too_far_away(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 1);
    uint8_t init[397] = { 0 };
    put_header(init, 0xC1, &t);
    init[129] = 2;
    put_number(init + 134, 50 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, init, sizeof(init)), "send INIT");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);

    uint8_t data[25 + CHUNK];
    memset(data, 32, sizeof(data));
    put_fingerprint(data, 0xC3, &t);
    put_number(data + 17, 32 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, data, sizeof(data)), "send chunk 32");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_INT_EQ(to_file(&t)->writes, 0, "nothing was written");
    memset(data + 25, 7, CHUNK);
    put_number(data + 17, 0, 8);
    T_ASSERT_TRUE(send_raw(a, b, data, sizeof(data)), "send chunk 0");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_INT_EQ(to_file(&t)->written, CHUNK, "one chunk");
    T_ASSERT_INT_EQ(to_file(&t)->bytes[0], 7, "the right chunk");
    free_apps();
    return true;
}

/* A chunk was sent twice. Nobody knows which one was answered, so the time must
 * not be measured. The resend time stays at 1 second. */
static bool test_resend_time(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_callback(a->tox, NULL, NULL);
    Test_Transfer t = make_transfer(b, a, 0, 1);         /* b sends */
    file_fill(from_file(&t), 1, 3 * CHUNK);
    T_ASSERT_TRUE(offer(&t), "offer");
    ngcft_iterate(b->ft, b->tox);
    uint8_t packet[138] = { 0 };
    put_header(packet, 0xC2, &t);
    packet[129] = 2;
    T_ASSERT_TRUE(send_raw(a, b, packet, 138), "send INIT_ACK");
    step(20);
    T_ASSERT_INT_EQ(mock_sent(0xC3), 2, "2 chunks");
    step(980);
    T_ASSERT_INT_EQ(mock_sent(0xC3), 2, "not sent again before 1 second");
    step(40);
    T_ASSERT_INT_EQ(mock_sent(0xC3), 4, "sent again after 1 second");

    put_fingerprint(packet, 0xC4, &t);
    put_number(packet + 17, 2 * CHUNK, 8);
    put_number(packet + 25, 0, 4);
    T_ASSERT_TRUE(send_raw(a, b, packet, 29), "send DATA_ACK");
    step(20);
    T_ASSERT_INT_EQ(mock_sent(0xC3), 5, "the last chunk");
    step(900);
    T_ASSERT_INT_EQ(mock_sent(0xC3), 5, "not sent again before 1 second");
    step(200);
    T_ASSERT_INT_EQ(mock_sent(0xC3), 6, "sent again after 1 second");
    free_apps();
    return true;
}

/* INIT is sent after 0, 5, 15, 35, 65, 95, ... seconds, and END too. */
static bool test_repeat_times(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_callback(a->tox, NULL, NULL);
    Test_Transfer t = make_transfer(b, a, 0, 1);
    T_ASSERT_TRUE(offer(&t), "offer");
    static const uint32_t seconds[6] = { 5, 10, 20, 30, 30, 30 };
    step(1000);

    for (uint32_t i = 0; i < 6; i++)
    {
        T_ASSERT_INT_EQ(mock_sent(0xC1), i + 1, "INIT");
        step(seconds[i] * 1000);
    }

    /* A position behind the end is not valid: it still sends INIT. */
    uint8_t packet[138] = { 0 };
    put_header(packet, 0xC2, &t);
    packet[129] = 2;
    put_number(packet + 130, 11 * CHUNK, 8);
    T_ASSERT_TRUE(send_raw(a, b, packet, 138), "send INIT_ACK");
    step(30000);
    T_ASSERT_INT_EQ(mock_sent(0xC1), 8, "INIT");

    T_ASSERT_TRUE(stop(b, &t), "stop");
    step(1000);

    for (uint32_t i = 0; i < 6; i++)
    {
        T_ASSERT_INT_EQ(mock_sent(0xC6), i + 1, "END");
        step(seconds[i] * 1000);
    }

    free_apps();
    return true;
}

/* The reason "observer" is only for the own app, it is not in the spec. */
static bool test_observer_reason_is_not_sent(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_spy(spy);
    Test_Transfer t = make_transfer(a, b, 0, 1);
    file_fill(from_file(&t), 1, 1000000);
    T_ASSERT_TRUE(offer(&t), "offer");
    step(100);
    mock_set_role(a->tox, 0, TOX_GROUP_ROLE_OBSERVER);
    ngcft_iterate(a->ft, a->tox);
    mock_set_role(a->tox, 0, TOX_GROUP_ROLE_USER);
    step(100);
    T_ASSERT_INT_EQ(from_file(&t)->reason, NGCFT_END_REASON_OBSERVER, "for the own app");
    T_ASSERT_INT_EQ(g_packet[0xC6][129], 1, "END with STOPPED");
    T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_STOPPED, "for the peer");
    free_apps();
    return true;
}

/* Each packet with each length: only the right lengths are accepted. */
static bool test_wrong_lengths_are_ignored(void)
{
    static const size_t min[8] = { 130, 397, 138, 26, 29, 129, 130, 129 };
    static const size_t max[8] = { 1372, 1372, 1372, 1361, 29, 129, 130, 129 };
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 7);
    uint8_t packet[1400] = { 0 };

    for (int id = 0; id < 8; id++)
    {
        put_header(packet, (uint8_t)(0xC0 + id), &t);
        packet[129] = 2;

        for (size_t length = 0; length <= 1400; length++)
        {
            if (length >= min[id] && length <= max[id])
            {
                continue;
            }

            /* A copy with the exact size, so ASan finds each read behind the end. */
            uint8_t *copy = (uint8_t *)malloc(length + 1);
            memcpy(copy, packet, length);
            uint32_t peer_id = mock_get_peer_id(b->tox, 0, a->tox);
            ngcft_feed(b->tox, 0, peer_id, copy, length, b->ft);
            free(copy);
        }

        ngcft_iterate(b->ft, b->tox);
    }

    T_ASSERT_INT_EQ(b->file_count, 0, "no callback");
    T_ASSERT_INT_EQ(mock_sent(0xC5) + mock_sent(0xC6), 0, "no answer");
    free_apps();
    return true;
}

static bool test_longer_start_packets_are_accepted(void)
{
    App *a = app_new();
    App *b = app_new();
    Test_Transfer t = make_transfer(a, b, 0, 7);
    uint8_t init[1372];
    memset(init, 0xEE, sizeof(init));
    put_header(init, 0xC1, &t);
    init[129] = 3;                        /* a newer version that also speaks 2 */
    put_number(init + 134, 5000, 8);
    memset(init + 142, 0, 255);
    b->answer = ANSWER_YES;
    mock_set_spy(spy);
    T_ASSERT_TRUE(send_raw(a, b, init, sizeof(init)), "send INIT");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_INT_EQ(to_file(&t)->offers, 1, "on_offer");
    T_ASSERT_INT_EQ(to_file(&t)->size, 5000, "size");
    T_ASSERT_INT_EQ(g_packet[0xC2][129], 2, "answer with version 2");
    free_apps();
    return true;
}

/* Versions 0 and 1 are too old. Both sides are told. */
static bool test_old_versions(void)
{
    App *a = app_new();
    App *b = app_new();
    mock_set_callback(a->tox, NULL, NULL);
    mock_set_spy(spy);
    Test_Transfer t = make_transfer(a, b, 0, 7);
    uint8_t packet[397] = { 0 };

    for (uint8_t version = 0; version < 2; version++)
    {
        memset(g_packet[0xC6], 0, 130);
        put_header(packet, 0xC1, &t);
        packet[129] = version;
        T_ASSERT_TRUE(send_raw(a, b, packet, 397), "send INIT");
        mock_deliver();
        ngcft_iterate(b->ft, b->tox);
        T_ASSERT_INT_EQ(g_packet[0xC6][129], 7, "END with WRONG_VERSION");

        Test_Transfer u = make_transfer(b, a, 0, 8);
        memset(g_packet[0xC6], 0, 130);
        put_header(packet, 0xC0, &u);
        packet[129] = version;
        T_ASSERT_TRUE(send_raw(a, b, packet, 130), "send REQUEST");
        mock_deliver();
        ngcft_iterate(b->ft, b->tox);
        T_ASSERT_INT_EQ(g_packet[0xC6][129], 7, "END with WRONG_VERSION");
    }

    T_ASSERT_INT_EQ(b->file_count, 0, "the app is not asked");

    /* INIT_ACK with a version that we do not speak. */
    static const uint8_t bad_versions[4] = { 0, 1, 3, 255 };

    for (int i = 0; i < 4; i++)
    {
        Test_Transfer v = make_transfer(b, a, 0, (uint8_t)(20 + i));
        file_fill(from_file(&v), 1, 100);
        T_ASSERT_TRUE(offer(&v), "offer");
        ngcft_iterate(b->ft, b->tox);
        memset(packet, 0, sizeof(packet));
        put_header(packet, 0xC2, &v);
        packet[129] = bad_versions[i];
        T_ASSERT_TRUE(send_raw(a, b, packet, 138), "send INIT_ACK");
        mock_deliver();
        ngcft_iterate(b->ft, b->tox);
        T_ASSERT_INT_EQ(from_file(&v)->ended, 1, "ended");
        T_ASSERT_INT_EQ(from_file(&v)->reason, NGCFT_END_REASON_WRONG_VERSION, "reason");
    }

    free_apps();
    return true;
}

/* Every byte that can be in END gives a reason that the app can understand. */
static bool test_all_end_reasons(void)
{
    App *a = app_new();
    App *b = app_new();

    for (int reason = 0; reason < 256; reason++)
    {
        uint8_t packet[130];
        Test_Transfer t = make_transfer(b, a, 0, 7);     /* b sends, a receives */
        App_File *file = from_file(&t);
        file_fill(file, 1, 100);
        a->answer = ANSWER_LATER;
        T_ASSERT_TRUE(offer(&t), "offer");
        ngcft_iterate(b->ft, b->tox);
        put_header(packet, 0xC6, &t);
        packet[129] = (uint8_t)reason;
        T_ASSERT_TRUE(send_raw(a, b, packet, 130), "send END");
        mock_set_callback(a->tox, NULL, NULL);
        mock_deliver();
        ngcft_iterate(b->ft, b->tox);
        bool is_reserved = reason > 7 && reason < 128;
        T_ASSERT_INT_EQ(file->ended, reason + 1, "ended");
        T_ASSERT_INT_EQ(file->reason, is_reserved ? 1 : reason, "reason");
    }

    /* Only the receiver can say that it is complete. */
    uint8_t packet[130];
    Test_Transfer t = make_transfer(a, b, 0, 9);
    b->answer = ANSWER_LATER;
    uint8_t init[397] = { 0 };
    put_header(init, 0xC1, &t);
    init[129] = 2;
    init[134] = 5;
    T_ASSERT_TRUE(send_raw(a, b, init, 397), "send INIT");
    put_header(packet, 0xC6, &t);
    packet[129] = 0;
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_TRUE(send_raw(a, b, packet, 130), "send END");
    mock_deliver();
    ngcft_iterate(b->ft, b->tox);
    T_ASSERT_INT_EQ(to_file(&t)->reason, NGCFT_END_REASON_STOPPED, "reason");
    free_apps();
    return true;
}

/* A receiver that lies about the position can not make the sender read outside
 * of the file, and not crash it. apps_are_ok() checks the positions in on_read. */
static bool test_wrong_positions(void)
{
    static const uint64_t sizes[3] = { 1, 10 * CHUNK + 5, UINT64_MAX };
    static const uint64_t positions[12] =
    {
        0, 1, CHUNK - 1, CHUNK, 10 * CHUNK, 10 * CHUNK + 5, 11 * CHUNK, 31 * CHUNK, 32 * CHUNK,
        UINT64_MAX / CHUNK *CHUNK, UINT64_MAX - 1, UINT64_MAX
    };
    App *a = app_new();
    App *b = app_new();
    mock_set_callback(a->tox, NULL, NULL);

    for (int s = 0; s < 3; s++)
    {
        for (int p = 0; p < 12; p++)
        {
            uint8_t packet[25 + CHUNK] = { 0 };

            /* b sends */
            Test_Transfer t = make_transfer(b, a, 0, (uint8_t)(1 + s * 12 + p));
            App_File *file = from_file(&t);
            file->size = sizes[s];
            file->can_read = true;
            T_ASSERT_TRUE(offer(&t), "offer");
            ngcft_iterate(b->ft, b->tox);

            for (int q = 0; q < 12; q++)
            {
                put_header(packet, 0xC2, &t);
                packet[129] = 2;
                put_number(packet + 130, positions[p], 8);
                T_ASSERT_TRUE(send_raw(a, b, packet, 138), "send INIT_ACK");
                put_fingerprint(packet, 0xC4, &t);
                put_number(packet + 17, positions[q], 8);
                put_number(packet + 25, 0xFFFFFFFF, 4);
                T_ASSERT_TRUE(send_raw(a, b, packet, 29), "send DATA_ACK");
                mock_advance(20);
                mock_deliver();
                ngcft_iterate(b->ft, b->tox);
            }

            stop(b, &t);
            ngcft_iterate(b->ft, b->tox);

            /* b receives */
            t = make_transfer(a, b, 0, (uint8_t)(101 + s * 12 + p));
            memset(packet, 0, sizeof(packet));
            put_header(packet, 0xC1, &t);
            packet[129] = 2;
            put_number(packet + 134, sizes[s], 8);
            T_ASSERT_TRUE(send_raw(a, b, packet, 397), "send INIT");
            put_fingerprint(packet, 0xC3, &t);
            put_number(packet + 17, positions[p], 8);

            for (int q = 0; q < 12; q++)
            {
                T_ASSERT_TRUE(send_raw(a, b, packet, (size_t)(26 + q * 121)), "send DATA");
                mock_deliver();
                ngcft_iterate(b->ft, b->tox);
            }

            uint8_t end[130];
            put_header(end, 0xC6, &t);
            end[129] = 1;
            T_ASSERT_TRUE(send_raw(a, b, end, 130), "send END");
            mock_deliver();
            ngcft_iterate(b->ft, b->tox);
            T_ASSERT_TRUE(apps_are_ok(), "callbacks");

            /* b has no END to repeat for the next rounds */
            t = make_transfer(b, a, 0, (uint8_t)(1 + s * 12 + p));
            put_header(end, 0xC5, &t);
            T_ASSERT_TRUE(send_raw(a, b, end, 129), "send END_ACK");
            mock_deliver();
            ngcft_iterate(b->ft, b->tox);
        }
    }

    free_apps();
    return true;
}

/* Random packets with the right header, in each state. */
static bool test_random_packets(void)
{
    App *a = app_new();
    App *b = app_new();
    App *c = app_new();
    mock_seed(5);
    a->answer = ANSWER_YES;

    for (int i = 0; i < 60000; i++)
    {
        App *from = mock_random(2) == 0 ? a : c;
        bool b_sends = mock_random(2) == 0;
        uint8_t file_id = (uint8_t)(1 + mock_random(3));
        Test_Transfer t = b_sends ? make_transfer(b, from, 0, file_id)
                          : make_transfer(from, b, 0, file_id);
        uint8_t packet[1400];
        size_t length = mock_random(4) == 0 ? mock_random(1372) + 1 : 0;

        for (int k = 0; k < 1400; k++)
        {
            packet[k] = (uint8_t)(mock_random(3) == 0 ? mock_random(256) : 0);
        }

        uint8_t packet_id = (uint8_t)(0xC0 + mock_random(8));

        if (packet_id == 0xC3 || packet_id == 0xC4)
        {
            put_fingerprint(packet, packet_id, &t);
            put_number(packet + 17, (uint64_t)mock_random(40) * CHUNK, 8);
        }
        else
        {
            put_header(packet, packet_id, &t);
            packet[129] = (uint8_t)(mock_random(20) == 0 ? mock_random(256) : 2);
            put_number(packet + (packet_id == 0xC1 ? 134 : 130), mock_random(40) * CHUNK, 8);
        }

        if (length == 0)
        {
            static const size_t right[8] = { 130, 397, 138, 1361, 29, 129, 130, 129 };
            length = right[packet_id - 0xC0];
        }

        if (mock_random(50) == 0 && b_sends)
        {
            App_File *file = from_file(&t);

            if (!file->is_active)
            {
                file_fill(file, 1, mock_random(40) * CHUNK);
                offer(&t);
            }
        }

        T_ASSERT_TRUE(send_raw(from, b, packet, length), "send");
        mock_deliver();
        mock_advance(mock_random(100) == 0 ? 10000 : 5);
        ngcft_iterate(b->ft, b->tox);
        T_ASSERT_TRUE(apps_are_ok(), "callbacks");
    }

    free_apps();
    return true;
}

int main(void)
{
    printf("test_ngcft_packets\n");
    TEST_SUITE("the bytes of each packet");
    RUN_TEST(test_fingerprint_is_like_in_the_spec);
    RUN_TEST(test_init_packet);
    RUN_TEST(test_other_packets);
    RUN_TEST(test_data_ack_and_resume_packet);
    RUN_TEST(test_old_init_ack);
    RUN_TEST(test_chunk_too_far_away);
    RUN_TEST(test_resend_time);
    RUN_TEST(test_repeat_times);
    TEST_SUITE("versions and reasons");
    RUN_TEST(test_longer_start_packets_are_accepted);
    RUN_TEST(test_old_versions);
    RUN_TEST(test_all_end_reasons);
    RUN_TEST(test_observer_reason_is_not_sent);
    TEST_SUITE("broken packets");
    RUN_TEST(test_wrong_lengths_are_ignored);
    RUN_TEST(test_wrong_positions);
    RUN_TEST(test_random_packets);
    SUITE_END();
    return test_summary("test_ngcft_packets");
}
