#include "audio.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void fill_stereo(int16_t *buf, size_t frames, int16_t base) {
    for (size_t i = 0; i < frames; ++i) {
        buf[i * 2] = (int16_t)(base + (int16_t)i);
        buf[i * 2 + 1] = (int16_t)(-(base + (int16_t)i));
    }
}

int main(void) {
    m8live_audio *a = m8live_create(256, 0);
    assert(a != NULL);
    assert(m8live_error(a)[0] == '\0');
    assert(strcmp(m8live_driver(a), "simulated") == 0);
    assert(m8live_get(a, 0) == 0);

    /* Basic write + wrap-around exact stereo fidelity. */
    int16_t in[200 * 2], out[256 * 2];
    fill_stereo(in, 200, 100);
    assert(m8live_write(a, in, 200) == 0);
    assert(m8live_get(a, 0) == 200);
    assert(m8live_get(a, 1) == 200);

    /* Overflow write is rejected cleanly without partial write. */
    assert(m8live_write(a, in, 100) != 0);
    assert(m8live_get(a, 8) == 100);
    assert(m8live_get(a, 0) == 200);

    /* Consume 150 frames, then write 180 frames to wrap across capacity 256. */
    memset(out, 0x55, sizeof(out));
    m8live_consume(a, out, 150);
    assert(memcmp(out, in, 150 * 4) == 0);
    assert(m8live_get(a, 0) == 50);

    int16_t in2[180 * 2];
    fill_stereo(in2, 180, 1000);
    assert(m8live_write(a, in2, 180) == 0);
    assert(m8live_get(a, 0) == 230);

    /* copy_pending inspects all queued bytes without consuming them. */
    int16_t peek[256 * 2];
    size_t peek_bytes = m8live_copy_pending(a, peek, sizeof(peek));
    assert(peek_bytes == 230 * 4);
    assert(memcmp(peek, in + 150 * 2, 50 * 4) == 0);
    assert(memcmp(peek + 50 * 2, in2, 180 * 4) == 0);
    assert(m8live_get(a, 0) == 230);

    /* Underflow consumes remaining 230 frames, zero-fills 26 shortage frames. */
    memset(out, 0x55, sizeof(out));
    m8live_consume(a, out, 256);
    assert(memcmp(out, in + 150 * 2, 50 * 4) == 0);
    assert(memcmp(out + 50 * 2, in2, 180 * 4) == 0);
    for (size_t i = 230 * 2; i < 256 * 2; ++i) {
        assert(out[i] == 0);
    }
    assert(m8live_get(a, 0) == 0);
    assert(m8live_get(a, 4) == 1);   /* xruns */
    assert(m8live_get(a, 5) == 26);  /* missing frames */

    /* Discard pending clears queued frames when consumer is stopped. */
    assert(m8live_write(a, in, 64) == 0);
    assert(m8live_get(a, 0) == 64);
    assert(m8live_discard_pending(a) == 0);
    assert(m8live_get(a, 0) == 0);

    /* Metering is off by default on the hot path. */
    assert(m8live_get(a, 15) == 0); /* nonzero */
    assert(m8live_get(a, 16) == 0); /* peak */
    assert(m8live_get(a, 17) == 0); /* sum_squared */
    assert(m8live_get(a, 18) == 0); /* sample_count */

    /* Turning metering on records sample statistics accurately. */
    m8live_set_metering(a, 1);
    int16_t tone[4 * 2] = {0, 0, 100, -100, 0, 0, -250, 200};
    assert(m8live_write(a, tone, 4) == 0);
    assert(m8live_get(a, 15) == 2); /* 2 nonzero frames */
    assert(m8live_get(a, 16) == 250); /* peak */
    assert(m8live_get(a, 17) == (uint64_t)(100*100 + 100*100 + 250*250 + 200*200));
    assert(m8live_get(a, 18) == 8); /* 4 stereo frames = 8 samples */

    m8live_destroy(a);
    puts("test_audio: ok");
    return 0;
}
