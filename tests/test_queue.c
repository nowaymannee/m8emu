#include "queue.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    m8_queue q;

    /* Reject zero and non-power-of-two capacities. */
    assert(m8_queue_init(&q, 0) != 0);
    assert(m8_queue_init(&q, 12) != 0);
    assert(m8_queue_init(&q, 100) != 0);

    assert(m8_queue_init(&q, 16) == 0);
    assert(m8_queue_size(&q) == 0);

    /* Fill to exact capacity and reject overflow writes atomically. */
    const uint8_t full[16] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
    };
    const uint8_t extra[4] = {0xAA, 0xBB, 0xCC, 0xDD};
    assert(m8_queue_write(&q, full, 14) == 0);
    assert(m8_queue_size(&q) == 14);
    assert(m8_queue_write(&q, extra, 4) != 0);
    assert(m8_queue_size(&q) == 14);

    assert(m8_queue_write(&q, extra, 2) == 0);
    assert(m8_queue_size(&q) == 16);

    /* Drain partially and force multiple wrap-around cycles. */
    uint8_t out[16] = {0};
    assert(m8_queue_read(&q, out, 10) == 10);
    assert(memcmp(out, full, 10) == 0);
    assert(m8_queue_size(&q) == 6);

    uint8_t seq[10];
    for (unsigned round = 0; round < 20; ++round) {
        for (size_t i = 0; i < sizeof(seq); ++i) {
            seq[i] = (uint8_t)((round * 10u + i) & 0xFFu);
        }
        assert(m8_queue_write(&q, seq, sizeof(seq)) == 0);
        assert(m8_queue_size(&q) == 16);
        assert(m8_queue_read(&q, out, sizeof(seq)) == sizeof(seq));
        if (round == 0) {
            /* First read drains remaining 6 bytes from initial fill. */
            assert(memcmp(out, full + 10, 4) == 0);
            assert(memcmp(out + 4, extra, 2) == 0);
            assert(memcmp(out + 6, seq, 4) == 0);
        }
    }

    /* Final drain leaves queue empty. */
    size_t tail = m8_queue_read(&q, out, sizeof(out));
    assert(tail == 6);
    assert(m8_queue_size(&q) == 0);
    assert(m8_queue_read(&q, out, sizeof(out)) == 0);

    /* Verify exact wrap-around byte ordering cleanly. */
    const uint8_t a[12] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21};
    assert(m8_queue_write(&q, a, 12) == 0);
    assert(m8_queue_read(&q, out, 9) == 9);
    assert(memcmp(out, a, 9) == 0);
    const uint8_t b[10] = {30, 31, 32, 33, 34, 35, 36, 37, 38, 39};
    assert(m8_queue_write(&q, b, sizeof(b)) == 0);
    assert(m8_queue_size(&q) == 13);
    assert(m8_queue_read(&q, out, 13) == 13);
    assert(memcmp(out, a + 9, 3) == 0);
    assert(memcmp(out + 3, b, 10) == 0);
    assert(m8_queue_size(&q) == 0);

    m8_queue_close(&q);
    puts("test_queue: ok");
    return 0;
}
