#include "m8emu/m8rt.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

#ifndef M8_TEST_FIRMWARE
#error "M8_TEST_FIRMWARE must be defined"
#endif

int main(void) {
    m8rt_options opts = {0, 1, 1, 0};
    m8rt *rt = m8rt_create_aot(M8_TEST_FIRMWARE, NULL, &opts, 0);
    assert(rt != NULL);
    assert(m8rt_error(rt)[0] == '\0');

    assert(m8rt_set_midi(rt, 1) == 0);

    /* Valid note on, CC, realtime clock, and SysEx messages. */
    const uint8_t note_on[3] = {0x90, 0x3C, 0x64};
    const uint8_t cc[3] = {0xB0, 0x01, 0x7F};
    const uint8_t clock_msg[1] = {0xF8};
    const uint8_t sysex[6] = {0xF0, 0x7D, 0x01, 0x02, 0x03, 0xF7};
    assert(m8rt_midi_send(rt, note_on, sizeof note_on) == 0);
    assert(m8rt_midi_send(rt, cc, sizeof cc) == 0);
    assert(m8rt_midi_send(rt, clock_msg, sizeof clock_msg) == 0);
    assert(m8rt_midi_send(rt, sysex, sizeof sysex) == 0);

    /* Invalid messages are rejected with -2 without faulting runtime. */
    const uint8_t truncated[2] = {0x90, 0x3C};
    const uint8_t bad_status[2] = {0x3C, 0x64};
    const uint8_t bad_sysex[3] = {0xF0, 0x01, 0x02};
    assert(m8rt_midi_send(rt, truncated, sizeof truncated) == -2);
    assert(m8rt_midi_send(rt, bad_status, sizeof bad_status) == -2);
    assert(m8rt_midi_send(rt, bad_sysex, sizeof bad_sysex) == -2);
    assert(m8rt_error(rt)[0] == '\0');

    /* Disabling resets queues cleanly. */
    assert(m8rt_set_midi(rt, 0) == 0);
    uint8_t out[16];
    assert(m8rt_midi_read(rt, out, sizeof out) == 0);

    m8rt_destroy(rt);
    puts("test_midi_core: ok");
    return 0;
}
