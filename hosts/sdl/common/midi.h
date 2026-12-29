#ifndef M8_HOST_MIDI_H
#define M8_HOST_MIDI_H

#include <stddef.h>
#include <stdint.h>

/* Pluggable host MIDI transport (CoreMIDI on macOS, AMidi on Android, etc.).
 * Thread contract:
 *   - m8_host_midi_open / m8_host_midi_close: owner lifecycle.
 *   - m8_host_midi_read / m8_host_midi_send: guest execution thread.
 * Returned messages are complete explicit-status MIDI messages (no running status).
 */
typedef struct m8_host_midi m8_host_midi;

m8_host_midi *m8_host_midi_open(const char *client_name, char *error, size_t error_capacity);
void m8_host_midi_close(m8_host_midi *midi);
/* Returns message length in bytes (>0), or 0 if no message is pending. */
size_t m8_host_midi_read(m8_host_midi *midi, uint8_t *out, size_t capacity);
/* Returns 0 on success, negative on error. */
int m8_host_midi_send(m8_host_midi *midi, const uint8_t *data, size_t size);

#endif
