#ifndef M8RT_FIRMWARE_PROFILE_H
#define M8RT_FIRMWARE_PROFILE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct m8_firmware_profile {
    uint32_t main_pc;
    uint32_t resume_pc;
    uint32_t wait_pc;
    uint32_t delay_pc;
    uint32_t sampling_poll_pc;
    uint32_t scc_addr;
    uint32_t audio_producer_entry;
    uint32_t audio_producer_head;
    uint32_t audio_producer_return;
    uint32_t audio_ring_head;
    uint32_t audio_ring_flags;
    uint32_t audio_ring_pool;
    uint32_t audio_flash_offset;
    bool has_hooks;
    bool local_tap_supported;
    char id[64];
} m8_firmware_profile;

void m8_firmware_profile_from_image(const uint8_t sha256[32],
                                    const uint8_t *flash,
                                    uint32_t flash_size,
                                    m8_firmware_profile *out);

struct m8rt;
void m8_firmware_profile_detect(struct m8rt *rt);

#endif
