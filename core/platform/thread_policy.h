#ifndef M8_THREAD_POLICY_H
#define M8_THREAD_POLICY_H

#include <stddef.h>
#include <stdint.h>

/* Bind only the caller to a CSV list of CPU numbers. The first call saves
 * its original allowed mask. Call at startup, main first and then guest;
 * concurrent initialization is not supported. No priority is changed. */
int m8_thread_policy_bind(const char *cpus, char *error, size_t capacity);

/* Request user-interactive QoS for the caller on macOS. This is a scheduling
 * hint, not a real-time guarantee. Other hosts keep their current policy. */
int m8_thread_policy_interactive(char *error, size_t capacity);

/* Report guest slice work duration vs produced audio duration for Android ADPF.
 * Call only from the guest execution thread. No-op on non-Android platforms. */
void m8_thread_policy_report_work(int64_t work_ns, int64_t audio_ns);

#endif
