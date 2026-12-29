#include "firmware_profile.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    const uint8_t sha_652c[32] = {
        0x20, 0x49, 0x8b, 0x76, 0x37, 0xce, 0xe1, 0x7b,
        0xaa, 0xe2, 0x49, 0x37, 0x2d, 0xb3, 0xb8, 0x37,
        0x7a, 0xfd, 0x4e, 0x12, 0xa5, 0xe7, 0x06, 0x27,
        0x54, 0xc2, 0xdd, 0xd8, 0x36, 0x21, 0x36, 0x7f,
    };
    m8_firmware_profile p;
    m8_firmware_profile_from_image(sha_652c, NULL, 0, &p);
    assert(strcmp(p.id, "6.5.2C") == 0);
    assert(p.has_hooks);
    assert(p.local_tap_supported);
    assert(p.main_pc == 0x6005118cu);
    assert(p.wait_pc == 0x60005b98u);
    assert(p.delay_pc == 0x0003205au);
    assert(p.sampling_poll_pc == 0x6003b6b0u);
    assert(p.scc_addr == 0x2003a1ccu);
    assert(p.audio_producer_entry == 0x00033f9cu);

    /* Padded 8 MiB flash + FCFB digest matches rt->firmware_sha256. */
    const uint8_t sha_652c_padded[32] = {
        0xdd, 0xd2, 0xbf, 0xd4, 0x30, 0xbd, 0xee, 0x6b,
        0xb7, 0xb5, 0x4e, 0x7c, 0x78, 0xd4, 0x3d, 0x07,
        0x78, 0x43, 0xab, 0x87, 0x48, 0x4d, 0xe6, 0xec,
        0x35, 0x15, 0xc1, 0xa1, 0xef, 0xc8, 0x08, 0xa8,
    };
    m8_firmware_profile_from_image(sha_652c_padded, NULL, 0, &p);
    assert(strcmp(p.id, "6.5.2C") == 0);
    assert(p.has_hooks);
    assert(p.local_tap_supported);

    /* Generic synthetic firmware without signature falls back cleanly. */
    uint8_t other_sha[32];
    memset(other_sha, 0xAB, sizeof other_sha);
    uint8_t flash[4096];
    memset(flash, 0xFF, sizeof flash);
    m8_firmware_profile_from_image(other_sha, flash, sizeof flash, &p);
    assert(strcmp(p.id, "generic-rt1062") == 0);
    assert(!p.has_hooks);
    assert(!p.local_tap_supported);
    assert(p.main_pc == 0u);
    assert(p.sampling_poll_pc == 0u);

    /* Signature scan locates sampling_poll_pc in generic firmware images. */
    const uint8_t sig[8] = {0x94, 0xf8, 0x3d, 0x30, 0x0c, 0xee, 0x90, 0x3a};
    memcpy(flash + 0x420, sig, sizeof sig);
    m8_firmware_profile_from_image(other_sha, flash, sizeof flash, &p);
    assert(strcmp(p.id, "generic-rt1062") == 0);
    assert(!p.has_hooks);
    assert(p.sampling_poll_pc == 0x60000420u);

    puts("test_firmware_profile: ok");
    return 0;
}
