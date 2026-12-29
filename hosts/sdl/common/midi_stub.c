#include "midi.h"
#include <stdio.h>

m8_host_midi *m8_host_midi_open(const char *client_name, char *error, size_t error_capacity) {
    (void)client_name;
    if (error && error_capacity)
        snprintf(error, error_capacity, "Host MIDI is not implemented on this platform yet");
    return NULL;
}

void m8_host_midi_close(m8_host_midi *midi) {
    (void)midi;
}

size_t m8_host_midi_read(m8_host_midi *midi, uint8_t *out, size_t capacity) {
    (void)midi; (void)out; (void)capacity;
    return 0;
}

int m8_host_midi_send(m8_host_midi *midi, const uint8_t *data, size_t size) {
    (void)midi; (void)data; (void)size;
    return -1;
}
