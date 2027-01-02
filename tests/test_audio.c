#include "audio.h"
#include <assert.h>
#include <math.h>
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

    /* Resampler 1:1 passthrough (44100 -> 44100). */
    {
        m8live_resampler r;
        m8live_resampler_init(&r, 44100, 44100);
        int16_t src[64 * 2];
        float dst[64 * 2];
        for (size_t i = 0; i < 64; i++) {
            src[i * 2] = (int16_t)((int)i * 100 - 3200);
            src[i * 2 + 1] = (int16_t)(-((int)i * 100 - 3200));
        }
        assert(m8live_resampler_needed(&r, 64) == 64);
        m8live_resampler_process(&r, src, 64, dst, 64);
        for (size_t i = 0; i < 64; i++) {
            float ex_l = (float)src[i * 2] * (1.0f / 32768.0f);
            float ex_r = (float)src[i * 2 + 1] * (1.0f / 32768.0f);
            assert(fabsf(dst[i * 2] - ex_l) < 1e-7f);
            assert(fabsf(dst[i * 2 + 1] - ex_r) < 1e-7f);
        }
    }

    /* Resampler 44100 -> 48000 DC preservation. */
    {
        m8live_resampler r;
        m8live_resampler_init(&r, 44100, 48000);
        int16_t src[512 * 2];
        float dst[512 * 2];
        for (size_t i = 0; i < 512; i++) { src[i * 2] = 16384; src[i * 2 + 1] = -16384; }
        size_t need = m8live_resampler_needed(&r, 256);
        m8live_resampler_process(&r, src, need, dst, 256);
        for (size_t i = 0; i < 256; i++) {
            assert(fabsf(dst[i * 2] - 0.5f) < 1e-4f);
            assert(fabsf(dst[i * 2 + 1] + 0.5f) < 1e-4f);
        }
    }

    /* Resampler 44100 -> 48000 1 kHz sine accuracy & continuity across uneven chunks. */
    {
        m8live_resampler r;
        m8live_resampler_init(&r, 44100, 48000);
        const double freq = 1000.0;
        const double pi2 = 6.28318530717958647692;
        const size_t chunks[3] = { 256, 192, 512 };
        size_t in_idx = 0, out_idx = 0;
        int16_t src[1024 * 2];
        float dst[1024 * 2];
        double max_err = 0.0;
        for (int c = 0; c < 3; c++) {
            size_t out_n = chunks[c];
            size_t need = m8live_resampler_needed(&r, out_n);
            for (size_t i = 0; i < need; i++) {
                double s = 0.5 * sin(pi2 * freq * (double)(in_idx + i) / 44100.0);
                src[i * 2] = (int16_t)lrint(s * 32767.0);
                src[i * 2 + 1] = (int16_t)lrint(-s * 32767.0);
            }
            in_idx += need;
            m8live_resampler_process(&r, src, need, dst, out_n);
            for (size_t i = 0; i < out_n; i++) {
                assert(isfinite(dst[i * 2]) && isfinite(dst[i * 2 + 1]));
                assert(dst[i * 2] >= -1.0f && dst[i * 2] <= 1.0f);
                /* After initial 4-sample filter group delay (hist[1] is 2 samples behind hist[3]). */
                if (out_idx + i >= 8) {
                    double t = (double)(out_idx + i) / 48000.0 - 3.0 / 44100.0;
                    double ref = 0.5 * sin(pi2 * freq * t);
                    double err = fabs((double)dst[i * 2] - ref);
                    if (err > max_err) max_err = err;
                }
            }
            out_idx += out_n;
        }
        assert(max_err < 0.02);
    }

    puts("test_audio: ok");
    return 0;
}
