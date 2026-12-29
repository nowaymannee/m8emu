#define _POSIX_C_SOURCE 200809L

#include "midi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __ANDROID__

#include <amidi/AMidi.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include "render_platform.h"

static _Atomic int g_android_keypad_req = -1;
static _Atomic int g_android_theme_req = -1;
static _Atomic int g_android_redraw_req = 0;
static _Atomic int g_android_quit_req = 0;

void m8_android_consume_control(int *keypad_visible, int *keypad_theme, bool *redraw, bool *quit) {
    if (keypad_visible) *keypad_visible = atomic_exchange(&g_android_keypad_req, -1);
    if (keypad_theme) *keypad_theme = atomic_exchange(&g_android_theme_req, -1);
    if (redraw) *redraw = atomic_exchange(&g_android_redraw_req, 0) != 0;
    if (quit) *quit = atomic_exchange(&g_android_quit_req, 0) != 0;
}

#define MIDI_RING_CAP 512u
#define MIDI_MSG_MAX 256u
#define MIDI_RECV_BUF_SIZE 256u
#define MIDI_RECV_MAX_PACKETS 64u

typedef struct {
    uint8_t bytes[MIDI_MSG_MAX];
    uint16_t len;
} midi_slot;

struct m8_host_midi {
    midi_slot ring[MIDI_RING_CAP];
    unsigned head;
    unsigned count;
    uint32_t attach_gen;
    /* Parser state (only accessed on guest execution thread via m8_host_midi_read). */
    uint8_t running_status;
    uint8_t msg[MIDI_MSG_MAX];
    size_t msg_len;
    size_t msg_expected;
    int in_sysex;
    int sysex_overflow;
};

static pthread_mutex_t g_midi_lock = PTHREAD_MUTEX_INITIALIZER;
static AMidiDevice *g_device = NULL;
static AMidiOutputPort *g_out_port = NULL;
static AMidiInputPort *g_in_port = NULL;
static uint32_t g_attach_gen = 0;

static void set_error(char *error, size_t cap, const char *msg) {
    if (error && cap) snprintf(error, cap, "%s", msg);
}

static void detach_locked(void) {
    if (g_out_port) {
        AMidiOutputPort_close(g_out_port);
        g_out_port = NULL;
    }
    if (g_in_port) {
        AMidiInputPort_close(g_in_port);
        g_in_port = NULL;
    }
    if (g_device) {
        AMidiDevice_release(g_device);
        g_device = NULL;
    }
    ++g_attach_gen;
}

static void reset_parser(m8_host_midi *m) {
    m->running_status = 0u;
    m->msg_len = 0u;
    m->msg_expected = 0u;
    m->in_sysex = 0;
    m->sysex_overflow = 0;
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
    if (m->count >= MIDI_RING_CAP) {
        m->head = (m->head + 1u) % MIDI_RING_CAP;
        --m->count;
    }
    midi_slot *slot = &m->ring[(m->head + m->count) % MIDI_RING_CAP];
    memcpy(slot->bytes, data, len);
    slot->len = (uint16_t)len;
    ++m->count;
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
                m->msg_len = 0u;
            } else if (b & 0x80u) {
                /* Any non-realtime status aborts an unterminated SysEx. */
                m->in_sysex = 0;
                m->sysex_overflow = 0;
                m->msg_len = 0u;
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

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeSetEnv(JNIEnv *env, jclass cls, jstring key, jstring value) {
    (void)cls;
    if (!env || !key) return;
    const char *k = (*env)->GetStringUTFChars(env, key, NULL);
    if (!k) return;
    if (k[0]) {
        if (value) {
            const char *v = (*env)->GetStringUTFChars(env, value, NULL);
            if (v) {
                (void)setenv(k, v, 1);
                (*env)->ReleaseStringUTFChars(env, value, v);
            }
        } else {
            (void)unsetenv(k);
        }
    }
    (*env)->ReleaseStringUTFChars(env, key, k);
}

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeAttachMidiDevice(JNIEnv *env, jclass cls, jobject device) {
    (void)cls;
    pthread_mutex_lock(&g_midi_lock);
    detach_locked();
    if (env && device) {
        AMidiDevice *dev = NULL;
        if (AMidiDevice_fromJava(env, device, &dev) == AMEDIA_OK && dev) {
            AMidiOutputPort *out_port = NULL;
            AMidiInputPort *in_port = NULL;
            ssize_t num_out = AMidiDevice_getNumOutputPorts(dev);
            if (num_out > 0) {
                if (AMidiOutputPort_open(dev, 0, &out_port) != AMEDIA_OK)
                    out_port = NULL;
            }
            ssize_t num_in = AMidiDevice_getNumInputPorts(dev);
            if (num_in > 0) {
                if (AMidiInputPort_open(dev, 0, &in_port) != AMEDIA_OK)
                    in_port = NULL;
            }
            if (out_port || in_port) {
                g_device = dev;
                g_out_port = out_port;
                g_in_port = in_port;
            } else {
                AMidiDevice_release(dev);
            }
        }
    }
    pthread_mutex_unlock(&g_midi_lock);
}

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeDetachMidiDevice(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    pthread_mutex_lock(&g_midi_lock);
    detach_locked();
    pthread_mutex_unlock(&g_midi_lock);
}

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeSetKeypadVisible(JNIEnv *env, jclass cls, jboolean visible) {
    (void)env;
    (void)cls;
    atomic_store(&g_android_keypad_req, visible ? 1 : 0);
}

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeSetKeypadTheme(JNIEnv *env, jclass cls, jint theme) {
    (void)env;
    (void)cls;
    if (theme >= 0 && theme < 5) {
        atomic_store(&g_android_theme_req, (int)theme);
    }
}

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeSetThemeBars(JNIEnv *env, jclass cls, jboolean enabled) {
    (void)env;
    (void)cls;
    m8_android_set_theme_bars(enabled != 0);
    atomic_store(&g_android_redraw_req, 1);
}

JNIEXPORT void JNICALL Java_com_m8emu_app_M8Activity_nativeRequestQuit(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    atomic_store(&g_android_quit_req, 1);
}

m8_host_midi *m8_host_midi_open(const char *client_name, char *error, size_t error_capacity) {
    (void)client_name;
    if (error && error_capacity) *error = 0;
    m8_host_midi *m = calloc(1, sizeof(*m));
    if (!m) {
        set_error(error, error_capacity, "Cannot allocate AMidi state");
        return NULL;
    }
    pthread_mutex_lock(&g_midi_lock);
    m->attach_gen = g_attach_gen;
    pthread_mutex_unlock(&g_midi_lock);
    return m;
}

void m8_host_midi_close(m8_host_midi *m) {
    if (!m) return;
    pthread_mutex_lock(&g_midi_lock);
    detach_locked();
    pthread_mutex_unlock(&g_midi_lock);
    free(m);
}

size_t m8_host_midi_read(m8_host_midi *m, uint8_t *out, size_t capacity) {
    if (!m || !out || !capacity) return 0;
    if (pthread_mutex_trylock(&g_midi_lock) == 0) {
        if (m->attach_gen != g_attach_gen) {
            reset_parser(m);
            m->attach_gen = g_attach_gen;
        }
        if (g_out_port) {
            uint8_t buf[MIDI_RECV_BUF_SIZE];
            for (unsigned i = 0; i < MIDI_RECV_MAX_PACKETS; ++i) {
                int32_t opcode = 0;
                size_t received = 0;
                int64_t timestamp = 0;
                ssize_t count = AMidiOutputPort_receive(
                    g_out_port, &opcode, buf, sizeof(buf), &received, &timestamp);
                if (count <= 0) break;
                if (opcode == AMIDI_OPCODE_DATA && received > 0) {
                    parse_bytes(m, buf, received);
                } else if (opcode == AMIDI_OPCODE_FLUSH) {
                    reset_parser(m);
                }
            }
        }
        pthread_mutex_unlock(&g_midi_lock);
    }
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
    return len;
}

int m8_host_midi_send(m8_host_midi *m, const uint8_t *data, size_t size) {
    if (!m || !data || !size || size > MIDI_MSG_MAX) return -1;
    if (pthread_mutex_trylock(&g_midi_lock) != 0) return 0;
    int rc = 0;
    if (g_in_port) {
        ssize_t sent = AMidiInputPort_send(g_in_port, data, size);
        rc = sent < 0 ? -1 : 0;
    }
    pthread_mutex_unlock(&g_midi_lock);
    return rc;
}

#else

m8_host_midi *m8_host_midi_open(const char *client_name, char *error, size_t error_capacity) {
    (void)client_name;
    if (error && error_capacity)
        snprintf(error, error_capacity, "AMidi backend is only available on Android");
    return NULL;
}

void m8_host_midi_close(m8_host_midi *midi) {
    (void)midi;
}

size_t m8_host_midi_read(m8_host_midi *midi, uint8_t *out, size_t capacity) {
    (void)midi;
    (void)out;
    (void)capacity;
    return 0;
}

int m8_host_midi_send(m8_host_midi *midi, const uint8_t *data, size_t size) {
    (void)midi;
    (void)data;
    (void)size;
    return -1;
}

#endif
