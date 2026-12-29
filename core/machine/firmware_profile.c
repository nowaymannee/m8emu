#include "firmware_profile.h"
#include "internal.h"
#include <stdio.h>
#include <string.h>

/* SHA-256 of the unpadded M8_V6_5_2C_HEADLESS.bin (1,880,064 bytes). */
static const uint8_t k_m8_6_5_2c_bin_sha256[32] = {
    0x20, 0x49, 0x8b, 0x76, 0x37, 0xce, 0xe1, 0x7b,
    0xaa, 0xe2, 0x49, 0x37, 0x2d, 0xb3, 0xb8, 0x37,
    0x7a, 0xfd, 0x4e, 0x12, 0xa5, 0xe7, 0x06, 0x27,
    0x54, 0xc2, 0xdd, 0xd8, 0x36, 0x21, 0x36, 0x7f,
};

/* SHA-256 of the 8 MiB 0xFF-padded flash image with FCFB signature written at 0x7ff000
 * (what m8rt_session_firmware_identity stores in rt->firmware_sha256). */
static const uint8_t k_m8_6_5_2c_padded_sha256[32] = {
    0xdd, 0xd2, 0xbf, 0xd4, 0x30, 0xbd, 0xee, 0x6b,
    0xb7, 0xb5, 0x4e, 0x7c, 0x78, 0xd4, 0x3d, 0x07,
    0x78, 0x43, 0xab, 0x87, 0x48, 0x4d, 0xe6, 0xec,
    0x35, 0x15, 0xc1, 0xa1, 0xef, 0xc8, 0x08, 0xa8,
};

static uint32_t scan_sampling_poll_pc(const uint8_t *flash, uint32_t flash_size) {
    if (!flash || flash_size < 8u) return 0u;
    uint32_t limit = flash_size < (4u * 1024u * 1024u) ? flash_size : (4u * 1024u * 1024u);
    for (uint32_t off = 0u; off + 8u <= limit; off += 2u) {
        if (m8rt_le32(flash + off) == 0x303df894u &&
            m8rt_le32(flash + off + 4u) == 0x3a90ee0cu) {
            return 0x60000000u + off;
        }
    }
    return 0u;
}

void m8_firmware_profile_from_image(const uint8_t sha256[32],
                                    const uint8_t *flash,
                                    uint32_t flash_size,
                                    m8_firmware_profile *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (sha256 &&
        (memcmp(sha256, k_m8_6_5_2c_padded_sha256, 32) == 0 ||
         memcmp(sha256, k_m8_6_5_2c_bin_sha256, 32) == 0)) {
        out->main_pc = 0x6005118cu;
        out->resume_pc = 0x6005118eu;
        out->wait_pc = 0x60005b98u;
        out->delay_pc = 0x0003205au;
        out->sampling_poll_pc = 0x6003b6b0u;
        out->scc_addr = 0x2003a1ccu;
        out->audio_producer_entry = 0x00033f9cu;
        out->audio_producer_head = 0x00033fdau;
        out->audio_producer_return = 0x00021828u;
        out->audio_ring_head = 0x2003b464u;
        out->audio_ring_flags = 0x20254dccu;
        out->audio_ring_pool = 0x2025585cu;
        out->audio_flash_offset = 0x001b4980u;
        out->has_hooks = true;
        out->local_tap_supported = true;
        snprintf(out->id, sizeof(out->id), "6.5.2C");
        return;
    }
    out->sampling_poll_pc = scan_sampling_poll_pc(flash, flash_size);
    out->has_hooks = false;
    out->local_tap_supported = false;
    snprintf(out->id, sizeof(out->id), "generic-rt1062");
}

void m8_firmware_profile_detect(m8rt *rt) {
    if (!rt) return;
    m8_firmware_profile_from_image(rt->firmware_sha256,
                                   rt->memory.flash.host,
                                   rt->memory.flash.size,
                                   &rt->profile);
}
