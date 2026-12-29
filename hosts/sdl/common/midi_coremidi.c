#include "midi.h"
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIDI_RING_CAP 512u
#define MIDI_MSG_MAX 256u

typedef struct {
    uint8_t bytes[MIDI_MSG_MAX];
    uint16_t len;
} midi_slot;

struct m8_host_midi {
    MIDIClientRef client;
    MIDIPortRef in_port;
    MIDIEndpointRef virtual_dest;
    MIDIEndpointRef virtual_src;
    SDL_Mutex *lock;
    midi_slot ring[MIDI_RING_CAP];
    unsigned head, count;
    /* Parser state (only accessed on CoreMIDI read callback thread). */
    uint8_t running_status;
    uint8_t msg[MIDI_MSG_MAX];
    size_t msg_len;
    size_t msg_expected;
    int in_sysex;
    int sysex_overflow;
};

static void set_error(char *error, size_t cap, const char *msg) {
    if (error && cap) snprintf(error, cap, "%s", msg);
}

static size_t status_expected_len(uint8_t status) {
    if (status >= 0x80u && status < 0xF0u) {
        uint8_t hi = status & 0xF0u;
        return (hi == 0xC0u || hi == 0xD0u) ? 2u : 3u;
    }
    switch (status) {
    case 0xF1u: case 0xF3u: return 2u;
    case 0xF2u: return 3u;
    case 0xF6u: return 1u;
    default: return 0u;
    }
}

static void ring_push(m8_host_midi *m, const uint8_t *data, size_t len) {
    if (!len || len > MIDI_MSG_MAX) return;
    if (!SDL_TryLockMutex(m->lock)) return;
    if (m->count >= MIDI_RING_CAP) {
        m->head = (m->head + 1u) % MIDI_RING_CAP;
        --m->count;
    }
    midi_slot *slot = &m->ring[(m->head + m->count) % MIDI_RING_CAP];
    memcpy(slot->bytes, data, len);
    slot->len = (uint16_t)len;
    ++m->count;
    SDL_UnlockMutex(m->lock);
}

static void parse_bytes(m8_host_midi *m, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        uint8_t b = data[i];
        /* System Real-Time messages can interleave anywhere without disturbing state. */
        if (b >= 0xF8u) {
            ring_push(m, &b, 1u);
            continue;
        }
        if (m->in_sysex) {
            if (b == 0xF7u) {
                if (!m->sysex_overflow && m->msg_len < MIDI_MSG_MAX) {
                    m->msg[m->msg_len++] = b;
                    ring_push(m, m->msg, m->msg_len);
                }
                m->in_sysex = 0;
                m->sysex_overflow = 0;
                m->msg_len = 0;
            } else if (b & 0x80u) {
                /* Any non-realtime status aborts an unterminated SysEx. */
                m->in_sysex = 0;
                m->sysex_overflow = 0;
                m->msg_len = 0;
                if (b == 0xF0u) {
                    m->in_sysex = 1;
                    m->msg[0] = b;
                    m->msg_len = 1u;
                } else {
                    m->running_status = (b < 0xF0u) ? b : 0u;
                    m->msg_expected = status_expected_len(b);
                    if (m->msg_expected == 1u) {
                        ring_push(m, &b, 1u);
                        m->msg_expected = 0u;
                    } else if (m->msg_expected > 1u) {
                        m->msg[0] = b;
                        m->msg_len = 1u;
                    }
                }
            } else if (!m->sysex_overflow) {
                if (m->msg_len + 1u < MIDI_MSG_MAX) m->msg[m->msg_len++] = b;
                else m->sysex_overflow = 1;
            }
            continue;
        }
        if (b == 0xF0u) {
            m->in_sysex = 1;
            m->sysex_overflow = 0;
            m->running_status = 0u;
            m->msg[0] = b;
            m->msg_len = 1u;
            m->msg_expected = 0u;
            continue;
        }
        if (b & 0x80u) {
            m->running_status = (b < 0xF0u) ? b : 0u;
            m->msg_expected = status_expected_len(b);
            if (m->msg_expected == 1u) {
                ring_push(m, &b, 1u);
                m->msg_len = 0u;
                m->msg_expected = 0u;
            } else if (m->msg_expected > 1u) {
                m->msg[0] = b;
                m->msg_len = 1u;
            } else {
                m->msg_len = 0u;
            }
            continue;
        }
        /* Data byte. */
        if (m->msg_len == 0u) {
            if (!m->running_status) continue;
            m->msg_expected = status_expected_len(m->running_status);
            if (m->msg_expected < 2u) continue;
            m->msg[0] = m->running_status;
            m->msg_len = 1u;
        }
        if (m->msg_len < MIDI_MSG_MAX) m->msg[m->msg_len++] = b;
        if (m->msg_expected && m->msg_len >= m->msg_expected) {
            ring_push(m, m->msg, m->msg_expected);
            m->msg_len = 0u;
        }
    }
}

static void midi_read_proc(const MIDIPacketList *pktlist, void *read_ref, void *src_ref) {
    (void)src_ref;
    m8_host_midi *m = read_ref;
    if (!m || !pktlist) return;
    const MIDIPacket *pkt = &pktlist->packet[0];
    for (UInt32 i = 0; i < pktlist->numPackets; ++i) {
        if (pkt->length) parse_bytes(m, pkt->data, pkt->length);
        pkt = MIDIPacketNext(pkt);
    }
}

m8_host_midi *m8_host_midi_open(const char *client_name, char *error, size_t error_capacity) {
    if (error && error_capacity) *error = 0;
    m8_host_midi *m = calloc(1, sizeof(*m));
    if (!m) {
        set_error(error, error_capacity, "Cannot allocate CoreMIDI state");
        return NULL;
    }
    m->lock = SDL_CreateMutex();
    if (!m->lock) {
        free(m);
        set_error(error, error_capacity, "Cannot create CoreMIDI mutex");
        return NULL;
    }
    const char *label = (client_name && *client_name) ? client_name : "m8emu";
    CFStringRef name = CFStringCreateWithCString(NULL, label, kCFStringEncodingUTF8);
    CFStringRef in_name = CFStringCreateWithCString(NULL, "m8emu In", kCFStringEncodingUTF8);
    CFStringRef out_name = CFStringCreateWithCString(NULL, "m8emu Out", kCFStringEncodingUTF8);
    CFStringRef port_name = CFStringCreateWithCString(NULL, "m8emu Input Port", kCFStringEncodingUTF8);
    OSStatus st = noErr;
    if (!name || !in_name || !out_name || !port_name) {
        set_error(error, error_capacity, "Cannot allocate CoreMIDI strings");
        st = -1;
    }
    if (st == noErr) st = MIDIClientCreate(name, NULL, NULL, &m->client);
    if (st == noErr) st = MIDIDestinationCreate(m->client, in_name, midi_read_proc, m, &m->virtual_dest);
    if (st == noErr) st = MIDISourceCreate(m->client, out_name, &m->virtual_src);
    if (st == noErr) st = MIDIInputPortCreate(m->client, port_name, midi_read_proc, m, &m->in_port);
    if (name) CFRelease(name);
    if (in_name) CFRelease(in_name);
    if (out_name) CFRelease(out_name);
    if (port_name) CFRelease(port_name);
    if (st != noErr) {
        char buf[128];
        snprintf(buf, sizeof(buf), "CoreMIDI initialization failed (OSStatus %d)", (int)st);
        set_error(error, error_capacity, buf);
        m8_host_midi_close(m);
        return NULL;
    }
    ItemCount sources = MIDIGetNumberOfSources();
    for (ItemCount i = 0; i < sources; ++i) {
        MIDIEndpointRef src = MIDIGetSource(i);
        if (src && src != m->virtual_src)
            (void)MIDIPortConnectSource(m->in_port, src, NULL);
    }
    return m;
}

void m8_host_midi_close(m8_host_midi *m) {
    if (!m) return;
    if (m->in_port) MIDIPortDispose(m->in_port);
    if (m->virtual_dest) MIDIEndpointDispose(m->virtual_dest);
    if (m->virtual_src) MIDIEndpointDispose(m->virtual_src);
    if (m->client) MIDIClientDispose(m->client);
    if (m->lock) SDL_DestroyMutex(m->lock);
    free(m);
}

size_t m8_host_midi_read(m8_host_midi *m, uint8_t *out, size_t capacity) {
    if (!m || !out || !capacity) return 0;
    if (!SDL_TryLockMutex(m->lock)) return 0;
    size_t len = 0;
    if (m->count) {
        midi_slot *slot = &m->ring[m->head];
        if (slot->len <= capacity) {
            memcpy(out, slot->bytes, slot->len);
            len = slot->len;
            m->head = (m->head + 1u) % MIDI_RING_CAP;
            --m->count;
        }
    }
    SDL_UnlockMutex(m->lock);
    return len;
}

int m8_host_midi_send(m8_host_midi *m, const uint8_t *data, size_t size) {
    if (!m || !data || !size || size > MIDI_MSG_MAX) return -1;
    if (!m->virtual_src) return -1;
    Byte storage[512];
    MIDIPacketList *list = (MIDIPacketList *)storage;
    MIDIPacket *pkt = MIDIPacketListInit(list);
    pkt = MIDIPacketListAdd(list, sizeof(storage), pkt, 0, size, data);
    if (!pkt) return -1;
    return MIDIReceived(m->virtual_src, list) == noErr ? 0 : -1;
}
