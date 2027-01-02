#include "audio.h"
#include "audio_clock.h"
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

void m8live_resampler_init(m8live_resampler *r, uint32_t in_rate, uint32_t out_rate) {
    memset(r, 0, sizeof(*r));
    if (!in_rate) in_rate = 44100;
    if (!out_rate) out_rate = in_rate;
    r->step = (UINT64_C(1) << 32) * (uint64_t)in_rate / (uint64_t)out_rate;
}

size_t m8live_resampler_needed(const m8live_resampler *r, size_t out_frames) {
    if (r->step == (UINT64_C(1) << 32)) return out_frames;
    return (size_t)((r->phase + (uint64_t)out_frames * r->step) >> 32);
}

static inline float hermite_sample(float y0, float y1, float y2, float y3, float t) {
    float c0 = y1;
    float c1 = 0.5f * (y2 - y0);
    float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    float v = (((c3 * t + c2) * t + c1) * t + c0) * (1.0f / 32768.0f);
    if (v > 1.0f) return 1.0f;
    if (v < -1.0f) return -1.0f;
    return v;
}

void m8live_resampler_process(m8live_resampler *r, const int16_t *in_stereo,
                              size_t in_frames, float *out_stereo, size_t out_frames) {
    if (!out_frames) return;
    if (r->step == (UINT64_C(1) << 32)) {
        size_t n = in_frames < out_frames ? in_frames : out_frames;
        for (size_t i = 0; i < n; i++) {
            out_stereo[i * 2] = (float)in_stereo[i * 2] * (1.0f / 32768.0f);
            out_stereo[i * 2 + 1] = (float)in_stereo[i * 2 + 1] * (1.0f / 32768.0f);
        }
        for (size_t i = n; i < out_frames; i++) {
            out_stereo[i * 2] = 0.0f;
            out_stereo[i * 2 + 1] = 0.0f;
        }
        return;
    }
    if (!r->primed && in_frames > 0) {
        for (int k = 0; k < 4; k++) {
            r->hist[k][0] = in_stereo[0];
            r->hist[k][1] = in_stereo[1];
        }
        r->primed = 1;
    }
    size_t in_pos = 0;
    uint64_t phase = r->phase;
    for (size_t i = 0; i < out_frames; i++) {
        while ((phase >> 32) > 0 && in_pos < in_frames) {
            r->hist[0][0] = r->hist[1][0]; r->hist[0][1] = r->hist[1][1];
            r->hist[1][0] = r->hist[2][0]; r->hist[1][1] = r->hist[2][1];
            r->hist[2][0] = r->hist[3][0]; r->hist[2][1] = r->hist[3][1];
            r->hist[3][0] = in_stereo[in_pos * 2];
            r->hist[3][1] = in_stereo[in_pos * 2 + 1];
            in_pos++;
            phase -= (UINT64_C(1) << 32);
        }
        float t = (float)(phase & UINT32_MAX) * (1.0f / 4294967296.0f);
        out_stereo[i * 2] = hermite_sample((float)r->hist[0][0], (float)r->hist[1][0],
                                           (float)r->hist[2][0], (float)r->hist[3][0], t);
        out_stereo[i * 2 + 1] = hermite_sample((float)r->hist[0][1], (float)r->hist[1][1],
                                               (float)r->hist[2][1], (float)r->hist[3][1], t);
        phase += r->step;
    }
    while (in_pos < in_frames) {
        r->hist[0][0] = r->hist[1][0]; r->hist[0][1] = r->hist[1][1];
        r->hist[1][0] = r->hist[2][0]; r->hist[1][1] = r->hist[2][1];
        r->hist[2][0] = r->hist[3][0]; r->hist[2][1] = r->hist[3][1];
        r->hist[3][0] = in_stereo[in_pos * 2];
        r->hist[3][1] = in_stereo[in_pos * 2 + 1];
        in_pos++;
        if (phase >= (UINT64_C(1) << 32)) phase -= (UINT64_C(1) << 32);
    }
    r->phase = phase;
}

struct m8live_audio {
    uint8_t *ring;
    uint32_t capacity;
    _Atomic uint32_t device_frames, device_rate;
    _Atomic uint64_t written, read, consumed, xruns, missing, maximum, minimum;
    _Atomic uint64_t rejected, errors, max_request, onset_frame, onset_ns;
    _Atomic uint64_t discarded;
    _Atomic uint64_t nonzero, peak, sum_squared, sample_count;
    _Atomic unsigned threshold;
    _Atomic int muted;
    _Atomic int metering;
    int shortage;
    int sdl_initialized, simulation_running;
    _Atomic int simulation_stop;
    _Atomic int running;
    SDL_Thread *simulation_thread;
    SDL_AudioStream *stream;
    SDL_AudioDeviceID device_id;
#ifdef __ANDROID__
    AAudioStream *aaudio_stream;
    m8live_resampler resampler;
    _Atomic int aaudio_disconnected;
#endif
    char error[256], driver[64];
};

static uint64_t monotonic_ns(void) {
    return m8_audio_now_ns();
}

static void maximum(_Atomic uint64_t *value, uint64_t candidate) {
    uint64_t old = atomic_load_explicit(value, memory_order_relaxed);
    while (candidate > old && !atomic_compare_exchange_weak_explicit(
            value, &old, candidate, memory_order_relaxed, memory_order_relaxed)) {}
}

void m8live_consume(m8live_audio *a, void *output, size_t frames) {
    uint64_t rd = atomic_load_explicit(&a->read, memory_order_relaxed);
    uint64_t wr = atomic_load_explicit(&a->written, memory_order_acquire);
    uint64_t position = atomic_load_explicit(&a->consumed, memory_order_relaxed);
    size_t take = wr - rd < frames ? (size_t)(wr - rd) : frames;
    size_t offset = (size_t)(rd % a->capacity), first = a->capacity - offset;
    if (first > take) first = take;
    if (output) {
        memcpy(output, a->ring + offset * 4, first * 4);
        memcpy((uint8_t *)output + first * 4, a->ring, (take - first) * 4);
        memset((uint8_t *)output + take * 4, 0, (frames - take) * 4);
    }
    unsigned threshold = atomic_load_explicit(&a->threshold, memory_order_relaxed);
    if (threshold && !atomic_load_explicit(&a->onset_frame, memory_order_relaxed)) {
        for (size_t i = 0; i < take; i++) {
            const uint8_t *p = a->ring + ((rd + i) % a->capacity) * 4;
            int l = (int16_t)(p[0] | p[1] << 8), r = (int16_t)(p[2] | p[3] << 8);
            if ((unsigned)abs(l) >= threshold || (unsigned)abs(r) >= threshold) {
                atomic_store_explicit(&a->onset_ns, monotonic_ns(), memory_order_relaxed);
                atomic_store_explicit(&a->onset_frame, position + i + 1, memory_order_release);
                break;
            }
        }
    }
    atomic_store_explicit(&a->read, rd + take, memory_order_release);
    atomic_fetch_add_explicit(&a->consumed, frames, memory_order_relaxed);
    maximum(&a->max_request, frames);
    uint64_t minimum = atomic_load_explicit(&a->minimum, memory_order_relaxed);
    if (wr - rd - take < minimum)
        atomic_store_explicit(&a->minimum, wr - rd - take, memory_order_relaxed);
    if (take < frames) {
        if (!a->shortage) atomic_fetch_add_explicit(&a->xruns, 1, memory_order_relaxed);
        a->shortage = 1;
        atomic_fetch_add_explicit(&a->missing, frames - take, memory_order_relaxed);
    } else a->shortage = 0;
}

static void SDLCALL callback(void *userdata, SDL_AudioStream *stream,
                            int additional, int total) {
    (void)total;
    m8live_audio *a = userdata;
    if (additional <= 0) return;
    /* SDL may round a resampling request up. Each frame is complete stereo. */
    size_t frames = ((size_t)additional + 3) / 4;
    uint8_t scratch[4096 * 4];
    while (frames) {
        size_t n = frames < 4096 ? frames : 4096;
        m8live_consume(a, scratch, n);
        if (atomic_load_explicit(&a->muted, memory_order_relaxed)) memset(scratch, 0, n * 4);
        if (!SDL_PutAudioStreamData(stream, scratch, (int)(n * 4)))
            atomic_fetch_add_explicit(&a->errors, 1, memory_order_relaxed);
        frames -= n;
    }
}

static void SDLCALL input_callback(void *userdata, SDL_AudioStream *stream,
                                  int additional, int total) {
    (void)additional;
    (void)total;
    m8live_audio *a = userdata;
    uint8_t scratch[4096 * 4];
    int available;
    while ((available = SDL_GetAudioStreamAvailable(stream)) >= 4) {
        int count = available < (int)sizeof(scratch) ? available : (int)sizeof(scratch);
        count -= count % 4;
        int received = SDL_GetAudioStreamData(stream, scratch, count);
        if (received < 0 || received % 4) {
            atomic_fetch_add_explicit(&a->errors, 1, memory_order_relaxed);
            return;
        }
        if (!received) return;
        /* Capture cannot pause a physical source. Count rejected frames and
         * keep the already captured prefix when the bounded ring is full. */
        (void)m8live_write(a, scratch, (size_t)received / 4);
    }
    if (available < 0) atomic_fetch_add_explicit(&a->errors, 1, memory_order_relaxed);
}

static int simulate(void *userdata) {
    m8live_audio *a = userdata;
    uint64_t start = monotonic_ns(), consumed = 0;
    while (!atomic_load(&a->simulation_stop)) {
        uint64_t next = start + (consumed + 128) * 1000000000 / 44100;
        uint64_t now = monotonic_ns();
        if (next > now) SDL_DelayNS(next - now);
        if (atomic_load(&a->simulation_stop)) break;
        m8live_consume(a, NULL, 128);
        consumed += 128;
    }
    return 0;
}

#ifdef __ANDROID__
static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *stream,
                                                    void *userdata,
                                                    void *audioData,
                                                    int32_t numFrames) {
    (void)stream;
    m8live_audio *a = userdata;
    if (numFrames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    float *out = (float *)audioData;
    int muted = atomic_load_explicit(&a->muted, memory_order_relaxed);
    size_t rem = (size_t)numFrames;
    int16_t scratch[2048 * 2];
    while (rem > 0) {
        size_t chunk = rem < 1024 ? rem : 1024;
        size_t need = m8live_resampler_needed(&a->resampler, chunk);
        if (need > 2048) need = 2048;
        m8live_consume(a, scratch, need);
        m8live_resampler_process(&a->resampler, scratch, need, out, chunk);
        if (muted) memset(out, 0, chunk * 2 * sizeof(float));
        out += chunk * 2;
        rem -= chunk;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void aaudio_error_cb(AAudioStream *stream, void *userdata, aaudio_result_t error) {
    (void)stream;
    (void)error;
    m8live_audio *a = userdata;
    atomic_store_explicit(&a->aaudio_disconnected, 1, memory_order_release);
}

static int open_android_aaudio(m8live_audio *a) {
    const char *force_sdl = getenv("M8_ANDROID_SDL_AUDIO");
    if (force_sdl && force_sdl[0] == '1') return -1;

    AAudioStreamBuilder *builder = NULL;
    if (AAudio_createStreamBuilder(&builder) != AAUDIO_OK || !builder) return -1;

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setSampleRate(builder, 48000);
    AAudioStreamBuilder_setDataCallback(builder, aaudio_data_cb, a);
    AAudioStreamBuilder_setErrorCallback(builder, aaudio_error_cb, a);

    AAudioStream *s = NULL;
    aaudio_result_t rc = AAudioStreamBuilder_openStream(builder, &s);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || !s) return -1;

    int32_t rate = AAudioStream_getSampleRate(s);
    int32_t burst = AAudioStream_getFramesPerBurst(s);
    if (rate <= 0 || burst <= 0) {
        AAudioStream_close(s);
        return -1;
    }
    int32_t target_buf = burst * 2;
    int32_t cap = AAudioStream_getBufferCapacityInFrames(s);
    if (cap > 0 && target_buf > cap) target_buf = cap;
    AAudioStream_setBufferSizeInFrames(s, target_buf);
    int32_t actual_buf = AAudioStream_getBufferSizeInFrames(s);

    m8live_resampler_init(&a->resampler, 44100, (uint32_t)rate);
    atomic_store_explicit(&a->aaudio_disconnected, 0, memory_order_relaxed);
    a->aaudio_stream = s;
    a->device_rate = (uint32_t)rate;
    a->device_frames = (uint32_t)burst;
    SDL_strlcpy(a->driver, "aaudio-direct", sizeof(a->driver));
    SDL_Log("m8emu: direct AAudio opened rate=%d burst=%d buf=%d", rate, burst, actual_buf);
    return 0;
}

static void close_android_aaudio(m8live_audio *a) {
    if (a && a->aaudio_stream) {
        AAudioStream_close(a->aaudio_stream);
        a->aaudio_stream = NULL;
    }
}

static void reopen_android_aaudio_if_disconnected(m8live_audio *a) {
    if (!a || !a->aaudio_stream) return;
    if (!atomic_exchange_explicit(&a->aaudio_disconnected, 0, memory_order_acq_rel)) return;
    int was_running = atomic_load_explicit(&a->running, memory_order_acquire);
    close_android_aaudio(a);
    if (open_android_aaudio(a) == 0 && was_running && a->aaudio_stream) {
        AAudioStream_requestStart(a->aaudio_stream);
    }
}

static SDL_AudioStream *open_android_playback(m8live_audio *a,
                                              SDL_AudioDeviceID req_dev,
                                              SDL_AudioDeviceID *out_dev,
                                              SDL_AudioSpec *out_format,
                                              int *out_frames,
                                              char *error, size_t error_cap) {
    /* SDL3 defaults NULL specs to 44.1 kHz S16LE, which causes Android's
     * 48 kHz F32 FastMixer HAL to deny AUDIO_OUTPUT_FLAG_FAST. Request the
     * HAL's native format explicitly and let the audio stream convert/resample
     * from 44.1 kHz S16LE. */
    SDL_AudioSpec input = {SDL_AUDIO_S16LE, 2, 44100};
    SDL_AudioSpec want = {SDL_AUDIO_F32LE, 2, 48000};
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(req_dev, &want);
    if (!dev) {
        SDL_strlcpy(error, SDL_GetError(), error_cap);
        return NULL;
    }
    if (!SDL_PauseAudioDevice(dev)) {
        SDL_strlcpy(error, SDL_GetError(), error_cap);
        SDL_CloseAudioDevice(dev);
        return NULL;
    }
    if (!SDL_GetAudioDeviceFormat(dev, out_format, out_frames)) {
        SDL_strlcpy(error, SDL_GetError(), error_cap);
        SDL_CloseAudioDevice(dev);
        return NULL;
    }
    SDL_Log("m8emu: audio device opened freq=%d format=0x%x channels=%d frames=%d",
            out_format->freq, (unsigned)out_format->format,
            out_format->channels, *out_frames);
    SDL_AudioStream *stream = SDL_CreateAudioStream(&input, out_format);
    if (!stream) {
        SDL_strlcpy(error, SDL_GetError(), error_cap);
        SDL_CloseAudioDevice(dev);
        return NULL;
    }
    if (!SDL_SetAudioStreamGetCallback(stream, callback, a) ||
        !SDL_BindAudioStream(dev, stream)) {
        SDL_strlcpy(error, SDL_GetError(), error_cap);
        SDL_DestroyAudioStream(stream);
        SDL_CloseAudioDevice(dev);
        return NULL;
    }
    *out_dev = dev;
    return stream;
}
#endif

m8live_audio *m8live_create(uint32_t capacity, int sdl) {
    if (!capacity || capacity > 44100 * 2) return NULL;
    m8live_audio *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->capacity = capacity;
    a->ring = malloc((size_t)capacity * 4);
    if (!a->ring) { free(a); return NULL; }
    atomic_store(&a->minimum, capacity);
    if (sdl) {
#ifdef __ANDROID__
        if (open_android_aaudio(a) == 0) {
            return a;
        }
#endif
#ifdef __linux__
        /* Without a node latency the PipeWire stream inherits the server
         * quantum (for example 1024 frames at 48 kHz), which exceeds the
         * bounded ring and starves the device. 256/48000 is about 5.3 ms;
         * an explicit environment value still wins. */
        SDL_setenv_unsafe("PIPEWIRE_LATENCY", "256/48000", 0);
#endif
        if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) goto error;
        a->sdl_initialized = 1;
        SDL_AudioSpec device;
        int frames = 0;
#ifdef __ANDROID__
        a->stream = open_android_playback(a, SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                          &a->device_id, &device, &frames,
                                          a->error, sizeof(a->error));
        if (!a->stream) return a;
#else
        SDL_AudioSpec input = {SDL_AUDIO_S16LE, 2, 44100};
        a->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                              &input, callback, a);
        if (!a->stream) goto error;
        if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->stream), &device, &frames))
            goto error;
#endif
        a->device_frames = (uint32_t)frames;
        a->device_rate = (uint32_t)device.freq;
        const char *driver = SDL_GetCurrentAudioDriver();
        if (driver) SDL_strlcpy(a->driver, driver, sizeof(a->driver));
    } else {
        SDL_strlcpy(a->driver, "simulated", sizeof(a->driver));
        a->device_frames = 128;
        a->device_rate = 44100;
    }
    return a;
error:
    SDL_strlcpy(a->error, SDL_GetError(), sizeof(a->error));
    return a;
}

struct m8live_output { SDL_AudioStream *stream; SDL_AudioDeviceID device_id; uint32_t rate,frames; };
m8live_output *m8live_output_prepare(m8live_audio *a,uint32_t device,char *error,size_t capacity) {
    if(!a||!a->sdl_initialized){SDL_strlcpy(error,"Audio device selection requires SDL playback.",capacity);return NULL;}
    m8live_output *output=calloc(1,sizeof *output);
    if(!output){SDL_strlcpy(error,"Cannot allocate audio output.",capacity);return NULL;}
    SDL_AudioSpec format;int frames=0;
#ifdef __ANDROID__
    output->stream=open_android_playback(a,device?device:SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                         &output->device_id,&format,&frames,error,capacity);
    if(!output->stream){m8live_output_discard(output);return NULL;}
#else
    SDL_AudioSpec input={SDL_AUDIO_S16LE,2,44100};
    output->stream=SDL_OpenAudioDeviceStream(device?device:SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,&input,callback,a);
    if(!output->stream||!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(output->stream),&format,&frames)) {
        SDL_strlcpy(error,SDL_GetError(),capacity);m8live_output_discard(output);return NULL;
    }
#endif
    output->rate=(uint32_t)format.freq;output->frames=(uint32_t)frames;return output;
}
void m8live_output_discard(m8live_output *output) {
    if(output){
        if(output->stream)SDL_DestroyAudioStream(output->stream);
        if(output->device_id)SDL_CloseAudioDevice(output->device_id);
        free(output);
    }
}
int m8live_output_apply(m8live_audio *a,m8live_output *output,int running,char *error,size_t capacity) {
    if(!a||!output)return -1;
    SDL_AudioStream *previous=a->stream;
    SDL_AudioDeviceID previous_device=a->device_id;
    /* Destroy waits for the previous callback. Both consumers must never read
     * the single-consumer ring at the same time. Device opening is already done. */
    if(!SDL_PauseAudioStreamDevice(previous)) {
        SDL_strlcpy(error,SDL_GetError(),capacity);m8live_output_discard(output);return -1;
    }
    SDL_LockAudioStream(previous);SDL_UnlockAudioStream(previous);
    if(running&&!SDL_ResumeAudioStreamDevice(output->stream)) {
        SDL_strlcpy(error,SDL_GetError(),capacity);m8live_output_discard(output);
        SDL_ResumeAudioStreamDevice(previous);return -1;
    }
    a->stream=output->stream;a->device_id=output->device_id;a->device_rate=output->rate;a->device_frames=output->frames;
    output->stream=NULL;output->device_id=0;free(output);
    SDL_DestroyAudioStream(previous);
    if(previous_device)SDL_CloseAudioDevice(previous_device);
    return 0;
}

m8live_audio *m8live_input_create(uint32_t capacity) {
    m8live_audio *a = m8live_create(capacity, 0);
    if (!a) return NULL;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) goto error;
    a->sdl_initialized = 1;
    SDL_AudioSpec format = {SDL_AUDIO_S16LE, 2, 44100}, device;
    a->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_RECORDING,
                                        &format, input_callback, a);
    if (!a->stream) goto error;
    int frames = 0;
    if (!SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->stream), &device, &frames))
        goto error;
    a->device_frames = (uint32_t)frames;
    a->device_rate = (uint32_t)device.freq;
    const char *driver = SDL_GetCurrentAudioDriver();
    if (driver) SDL_strlcpy(a->driver, driver, sizeof(a->driver));
    return a;
error:
    SDL_strlcpy(a->error, SDL_GetError(), sizeof(a->error));
    return a;
}

size_t m8live_input_read(m8live_audio *a, void *pcm, size_t frames) {
    uint64_t rd = atomic_load_explicit(&a->read, memory_order_relaxed);
    uint64_t wr = atomic_load_explicit(&a->written, memory_order_acquire);
    size_t take = wr - rd < frames ? (size_t)(wr - rd) : frames;
    size_t offset = (size_t)(rd % a->capacity), first = a->capacity - offset;
    if (first > take) first = take;
    memcpy(pcm, a->ring + offset * 4, first * 4);
    memcpy((uint8_t *)pcm + first * 4, a->ring, (take - first) * 4);
    atomic_store_explicit(&a->read, rd + take, memory_order_release);
    atomic_fetch_add_explicit(&a->consumed, take, memory_order_relaxed);
    return take;
}

const char *m8live_error(m8live_audio *a) { return a ? a->error : "audio allocation failed"; }
const char *m8live_driver(m8live_audio *a) { return a->driver; }
int m8live_start(m8live_audio *a) {
    if (a->error[0]) return -1;
#ifdef __ANDROID__
    if (a->aaudio_stream) {
        aaudio_result_t rc = AAudioStream_requestStart(a->aaudio_stream);
        if (rc != AAUDIO_OK) {
            SDL_strlcpy(a->error, AAudio_convertResultToText(rc), sizeof(a->error));
            return -1;
        }
        atomic_store_explicit(&a->running, 1, memory_order_release);
        return 0;
    }
#endif
    if (a->stream && !SDL_ResumeAudioStreamDevice(a->stream)) {
        SDL_strlcpy(a->error, SDL_GetError(), sizeof(a->error));
        return -1;
    }
    if (!a->stream && !a->simulation_running) {
        atomic_store(&a->simulation_stop, 0);
        a->simulation_thread = SDL_CreateThread(simulate, "m8-consumer", a);
        if (!a->simulation_thread) {
            SDL_strlcpy(a->error, "cannot start simulated consumer", sizeof(a->error));
            return -1;
        }
        a->simulation_running = 1;
    }
    atomic_store_explicit(&a->running,1,memory_order_release);return 0;
}
void m8live_pause(m8live_audio *a) {
#ifdef __ANDROID__
    if (a && a->aaudio_stream) {
        aaudio_stream_state_t state = AAudioStream_getState(a->aaudio_stream);
        AAudioStream_requestPause(a->aaudio_stream);
        if (state == AAUDIO_STREAM_STATE_STARTED || state == AAUDIO_STREAM_STATE_STARTING) {
            aaudio_stream_state_t next = AAUDIO_STREAM_STATE_UNKNOWN;
            AAudioStream_waitForStateChange(a->aaudio_stream, state, &next, 200000000LL);
        }
        atomic_store_explicit(&a->running, 0, memory_order_release);
        return;
    }
#endif
    if (a && a->stream) {
        SDL_PauseAudioStreamDevice(a->stream);
        SDL_LockAudioStream(a->stream);SDL_UnlockAudioStream(a->stream);
    }
    if (a && a->simulation_running) {
        atomic_store(&a->simulation_stop, 1);
        SDL_WaitThread(a->simulation_thread, NULL);
        a->simulation_thread = NULL;
        a->simulation_running = 0;
    }
    if(a)atomic_store_explicit(&a->running,0,memory_order_release);
}
int m8live_running(m8live_audio *a){return a&&atomic_load_explicit(&a->running,memory_order_acquire);}
int m8live_discard_pending(m8live_audio *a) {
    if(!a||m8live_running(a))return -1;
#ifdef __ANDROID__
    if (a->aaudio_stream) {
        AAudioStream_requestFlush(a->aaudio_stream);
        m8live_resampler_init(&a->resampler, 44100, atomic_load_explicit(&a->device_rate, memory_order_relaxed));
    } else
#endif
    if(a->stream&&!SDL_ClearAudioStream(a->stream))return -1;
    uint64_t rd=atomic_load_explicit(&a->read,memory_order_relaxed),wr=atomic_load_explicit(&a->written,memory_order_relaxed);
    atomic_store_explicit(&a->read,wr,memory_order_release);
    atomic_fetch_add_explicit(&a->discarded,wr-rd,memory_order_release);return 0;
}
void m8live_destroy(m8live_audio *a) {
    if (!a) return;
    m8live_pause(a);
#ifdef __ANDROID__
    close_android_aaudio(a);
#endif
    if (a->stream) {
        SDL_DestroyAudioStream(a->stream);
    }
    if (a->device_id) {
        SDL_CloseAudioDevice(a->device_id);
    }
    if (a->sdl_initialized) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    free(a->ring);
    free(a);
}

int m8live_write(m8live_audio *a, const void *pcm, size_t frames) {
#ifdef __ANDROID__
    reopen_android_aaudio_if_disconnected(a);
#endif
    uint64_t wr = atomic_load_explicit(&a->written, memory_order_relaxed);
    uint64_t rd = atomic_load_explicit(&a->read, memory_order_acquire);
    if (frames > a->capacity - (wr - rd)) {
        atomic_fetch_add_explicit(&a->rejected, frames, memory_order_relaxed);
        return -1;
    }
    size_t offset = (size_t)(wr % a->capacity), first = a->capacity - offset;
    if (first > frames) first = frames;
    memcpy(a->ring + offset * 4, pcm, first * 4);
    memcpy(a->ring, (const uint8_t *)pcm + first * 4, (frames - first) * 4);
    if (atomic_load_explicit(&a->metering, memory_order_relaxed)) {
        const uint8_t *p = pcm;
        uint64_t nonzero = 0, square = 0, peak = 0;
        for (size_t i = 0; i < frames; i++, p += 4) {
            int l = (int16_t)(p[0] | p[1] << 8), r = (int16_t)(p[2] | p[3] << 8);
            if (l || r) nonzero++;
            if ((uint64_t)abs(l) > peak) peak = (uint64_t)abs(l);
            if ((uint64_t)abs(r) > peak) peak = (uint64_t)abs(r);
            square += (uint64_t)((int64_t)l * l + (int64_t)r * r);
        }
        atomic_fetch_add_explicit(&a->nonzero, nonzero, memory_order_relaxed);
        atomic_fetch_add_explicit(&a->sum_squared, square, memory_order_relaxed);
        atomic_fetch_add_explicit(&a->sample_count, frames * 2, memory_order_relaxed);
        maximum(&a->peak, peak);
    }
    atomic_store_explicit(&a->written, wr + frames, memory_order_release);
    maximum(&a->maximum, wr + frames - rd);
    return 0;
}

void m8live_mark_onset(m8live_audio *a, unsigned threshold) {
    /* Call while the consumer is paused, or before it is started. */
    atomic_store(&a->onset_frame, 0);
    atomic_store(&a->onset_ns, 0);
    atomic_store(&a->threshold, threshold);
}

void m8live_mute(m8live_audio *a, int muted) {
    if (a) atomic_store_explicit(&a->muted, muted != 0, memory_order_relaxed);
}

void m8live_set_metering(m8live_audio *a, int enabled) {
    if (a) atomic_store_explicit(&a->metering, enabled != 0, memory_order_relaxed);
}

void m8live_update_format(m8live_audio *a) {
#ifdef __ANDROID__
    if (a && a->aaudio_stream) {
        reopen_android_aaudio_if_disconnected(a);
        return;
    }
#endif
    SDL_AudioSpec device;int frames=0;
    if(a&&a->stream&&SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(a->stream),&device,&frames)) {
        atomic_store_explicit(&a->device_frames,(uint32_t)frames,memory_order_relaxed);
        atomic_store_explicit(&a->device_rate,(uint32_t)device.freq,memory_order_relaxed);
    }
}
uint64_t m8live_get(m8live_audio *a, unsigned field) {
    switch (field) {
    case 0: {
        /* Read the consumer first, so concurrent consumption cannot underflow. */
        uint64_t rd = atomic_load_explicit(&a->read, memory_order_acquire);
        return atomic_load_explicit(&a->written, memory_order_acquire) - rd;
    }
    case 1: return atomic_load(&a->written);
    case 2: return atomic_load(&a->consumed);
    case 3: {
        uint64_t discarded=atomic_load_explicit(&a->discarded,memory_order_acquire);
        return atomic_load_explicit(&a->read,memory_order_acquire)-discarded;
    }
    case 4: return atomic_load(&a->xruns);
    case 5: return atomic_load(&a->missing);
    case 6: return atomic_load(&a->maximum);
    case 7: return atomic_load(&a->minimum);
    case 8: return atomic_load(&a->rejected);
    case 9: return atomic_load(&a->errors);
    case 10: return atomic_load_explicit(&a->device_frames,memory_order_relaxed);
    case 11: return atomic_load_explicit(&a->device_rate,memory_order_relaxed);
    case 12: return atomic_load(&a->max_request);
    case 13: return atomic_load_explicit(&a->onset_frame, memory_order_acquire);
    case 14: return atomic_load(&a->onset_ns);
    case 15: return atomic_load(&a->nonzero);
    case 16: return atomic_load(&a->peak);
    case 17: return atomic_load(&a->sum_squared);
    case 18: return atomic_load(&a->sample_count);
    default: return 0;
    }
}

/* The stopped producer owns ring bytes. The consumer only advances read;
 * sample that position once, then copy immutable bytes without stopping audio. */
size_t m8live_copy_pending(m8live_audio *a,void *out,size_t capacity) {
    if(!a)return 0;
    uint64_t rd=atomic_load_explicit(&a->read,memory_order_acquire);
    uint64_t wr=atomic_load_explicit(&a->written,memory_order_relaxed);
    if(wr<rd||wr-rd>a->capacity||wr-rd>capacity/4)return SIZE_MAX;
    size_t frames=(size_t)(wr-rd),first=a->capacity-(size_t)(rd%a->capacity);
    if(first>frames)first=frames;
    memcpy(out,a->ring+(rd%a->capacity)*4,first*4);
    memcpy((uint8_t *)out+first*4,a->ring,(frames-first)*4);
    return frames*4;
}
