#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#include "thread_policy.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#ifdef __linux__
#include <sched.h>

static cpu_set_t initial_allowed;
static int initial_saved;
#elif defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

#ifdef __ANDROID__
#include <android/log.h>
#include <dlfcn.h>
#include <stdint.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

typedef struct APerformanceHintManager APerformanceHintManager;
typedef struct APerformanceHintSession APerformanceHintSession;
typedef APerformanceHintManager *(*m8_adpf_get_manager_fn)(void);
typedef APerformanceHintSession *(*m8_adpf_create_session_fn)(
    APerformanceHintManager *, const int32_t *, size_t, int64_t);
typedef int (*m8_adpf_report_actual_fn)(APerformanceHintSession *, int64_t);
typedef int64_t (*m8_adpf_pref_rate_fn)(APerformanceHintManager *);

static APerformanceHintSession *m8_adpf_session;
static m8_adpf_report_actual_fn m8_adpf_report_actual;
static int64_t m8_adpf_interval_ns = 16000000LL;
#endif

static int fail(char *error, size_t capacity, const char *format, ...)
{
    if (error && capacity) {
        va_list args;
        va_start(args, format);
        vsnprintf(error, capacity, format, args);
        va_end(args);
    }
    return -1;
}

int m8_thread_policy_bind(const char *cpus, char *error, size_t capacity)
{
    if (error && capacity) *error = 0;
#ifdef __linux__
    if (!cpus || !*cpus)
        return fail(error, capacity, "first=cpu_list_present present=%u empty=%u",
                    cpus != NULL, cpus && !*cpus);
    cpu_set_t requested;
    unsigned order[CPU_SETSIZE], count = 0;
    CPU_ZERO(&requested);
    size_t offset = 0;
    for (;;) {
        size_t token = offset;
        unsigned cpu = 0;
        if (cpus[offset] < '0' || cpus[offset] > '9')
            return fail(error, capacity, "first=cpu_token_integer offset=%zu byte=%u",
                        offset, (unsigned char)cpus[offset]);
        do {
            /* The previous value is below CPU_SETSIZE, so this cannot
             * overflow before the range guard rejects the next digit. */
            cpu = cpu * 10 + (unsigned)(cpus[offset] - '0');
            if (cpu >= CPU_SETSIZE)
                return fail(error, capacity,
                            "first=cpu_index_range offset=%zu parsed=%u limit=%u",
                            token, cpu, (unsigned)CPU_SETSIZE);
            ++offset;
        } while (cpus[offset] >= '0' && cpus[offset] <= '9');
        if (cpus[offset] && cpus[offset] != ',')
            return fail(error, capacity, "first=cpu_separator offset=%zu byte=%u",
                        offset, (unsigned char)cpus[offset]);
        if (CPU_ISSET(cpu, &requested))
            return fail(error, capacity, "first=cpu_unique offset=%zu cpu=%u", token, cpu);
        CPU_SET(cpu, &requested);
        order[count++] = cpu;
        if (!cpus[offset]) break;
        ++offset;
    }
    if (!initial_saved) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (sched_getaffinity(0, sizeof mask, &mask)) {
            int saved_errno = errno;
            return fail(error, capacity,
                        "first=initial_affinity_read errno=%d mask_bytes=%zu: %s",
                        saved_errno, sizeof mask, strerror(saved_errno));
        }
        if (!CPU_COUNT(&mask))
            return fail(error, capacity, "first=initial_affinity_nonempty count=0");
        initial_allowed = mask;
        initial_saved = 1;
    }
    for (unsigned i = 0; i < count; ++i)
        if (!CPU_ISSET(order[i], &initial_allowed))
            return fail(error, capacity,
                        "first=cpu_initially_allowed index=%u cpu=%u allowed_count=%u",
                        i, order[i], (unsigned)CPU_COUNT(&initial_allowed));
    if (sched_setaffinity(0, sizeof requested, &requested)) {
        int saved_errno = errno;
        return fail(error, capacity,
                    "first=thread_affinity_apply errno=%d requested_count=%u: %s",
                    saved_errno, count, strerror(saved_errno));
    }
    return 0;
#else
    errno = ENOTSUP;
    return fail(error, capacity,
                "first=cpu_affinity_supported platform=non_linux cpus_present=%u",
                cpus != NULL);
#endif
}

int m8_thread_policy_interactive(char *error, size_t capacity)
{
    if (error && capacity) *error = 0;
#ifdef __APPLE__
    int result = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    if (result) {
        errno = result;
        return fail(error, capacity,
                    "first=thread_qos_apply errno=%d qos=user_interactive: %s",
                    result, strerror(result));
    }
#elif defined(__ANDROID__)
    (void)setpriority(PRIO_PROCESS, 0, -16);

    unsigned freqs[16] = {0};
    unsigned max_freq = 0;
    unsigned total_cpus = 0;
    for (unsigned i = 0; i < 16; ++i) {
        char path[96];
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", i);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        unsigned khz = 0;
        if (fscanf(f, "%u", &khz) == 1 && khz > 0) {
            freqs[i] = khz;
            ++total_cpus;
            if (khz > max_freq) max_freq = khz;
        }
        fclose(f);
    }

    unsigned big_mask = 0;
    unsigned big_count = 0;
    int pinned = 0;
    if (max_freq > 0) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        for (unsigned i = 0; i < 16; ++i) {
            if (freqs[i] == max_freq) {
                CPU_SET(i, &mask);
                big_mask |= (1u << i);
                ++big_count;
            }
        }
        if (big_count > 0 && big_count < total_cpus) {
            if (sched_setaffinity(0, sizeof mask, &mask) == 0) pinned = 1;
        }
    }

    int adpf_ok = 0;
    if (!m8_adpf_session) {
        void *lib = dlopen("libandroid.so", RTLD_LAZY);
        if (lib) {
            void *sym_get = dlsym(lib, "APerformanceHint_getManager");
            void *sym_create = dlsym(lib, "APerformanceHint_createSession");
            void *sym_report = dlsym(lib, "APerformanceHint_reportActualWorkDuration");
            if (sym_get && sym_create && sym_report) {
                m8_adpf_get_manager_fn get_manager = NULL;
                m8_adpf_create_session_fn create_session = NULL;
                m8_adpf_report_actual_fn report_actual = NULL;
                memcpy(&get_manager, &sym_get, sizeof get_manager);
                memcpy(&create_session, &sym_create, sizeof create_session);
                memcpy(&report_actual, &sym_report, sizeof report_actual);
                APerformanceHintManager *mgr = get_manager();
                if (mgr) {
                    int32_t tid = (int32_t)syscall(SYS_gettid);
                    m8_adpf_session = create_session(mgr, &tid, 1, 3000000LL);
                    if (m8_adpf_session) {
                        void *sym_rate = dlsym(lib, "APerformanceHint_getPreferredUpdateRateNanos");
                        if (sym_rate) {
                            m8_adpf_pref_rate_fn pref_rate = NULL;
                            memcpy(&pref_rate, &sym_rate, sizeof pref_rate);
                            int64_t rate = pref_rate(mgr);
                            if (rate > 16000000LL)
                                m8_adpf_interval_ns = rate < 50000000LL ? rate : 50000000LL;
                        }
                        m8_adpf_report_actual = report_actual;
                        adpf_ok = 1;
                    }
                }
            }
            if (!adpf_ok) dlclose(lib);
        }
    } else {
        adpf_ok = 1;
    }

    __android_log_print(ANDROID_LOG_INFO, "m8emu",
                        "thread_policy: big_mask=0x%x max_khz=%u adpf=%d pinned=%d",
                        big_mask, max_freq, adpf_ok, pinned);
#endif
    return 0;
}

void m8_thread_policy_report_work(int64_t work_ns, int64_t audio_ns)
{
#ifdef __ANDROID__
    static int64_t acc_work_ns;
    static int64_t acc_audio_ns;
    if (!m8_adpf_session || !m8_adpf_report_actual || work_ns <= 0 || audio_ns <= 0)
        return;
    acc_work_ns += work_ns;
    acc_audio_ns += audio_ns;
    if (acc_audio_ns < m8_adpf_interval_ns)
        return;
    int64_t scaled = (int64_t)((__int128)3000000LL * acc_work_ns / acc_audio_ns);
    if (scaled < 100000LL) scaled = 100000LL;
    else if (scaled > 12000000LL) scaled = 12000000LL;
    (void)m8_adpf_report_actual(m8_adpf_session, scaled);
    acc_work_ns = 0;
    acc_audio_ns = 0;
#else
    (void)work_ns;
    (void)audio_ns;
#endif
}
