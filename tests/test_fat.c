#include "fat.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    m8_fat_card *card = NULL;
    m8_fat_error err = {0};
    const size_t image_size = 4u * 1024u * 1024u;
    const m8_fat_time ts = {.date = (uint16_t)(((2026u - 1980u) << 9) | (12u << 5) | 29u), .time = 0};

    assert(m8_fat_create(image_size, &card, &err) == M8_FAT_OK);
    assert(card != NULL);
    assert(m8_fat_bits(card) == 12 || m8_fat_bits(card) == 16 || m8_fat_bits(card) == 32);

    /* Leading-slash paths are rejected by m8_fat. */
    assert(m8_fat_mkdir(card, "/Songs", ts, image_size) == M8_FAT_INVALID);

    /* Directories and basic write/read round-trip. */
    assert(m8_fat_mkdir(card, "Songs", ts, image_size) == M8_FAT_OK);
    assert(m8_fat_mkdir(card, "Samples", ts, image_size) == M8_FAT_OK);

    const char payload_a[] = "M8S_TEST_PAYLOAD_ALPHA_0123456789";
    assert(m8_fat_write(card, "Songs/test.m8s", payload_a, sizeof(payload_a) - 1, ts, image_size) == M8_FAT_OK);
    assert(m8_fat_changed(card) != 0);

    const void *read_ptr = NULL;
    size_t read_len = 0;
    assert(m8_fat_read(card, "Songs/test.m8s", &read_ptr, &read_len) == M8_FAT_OK);
    assert(read_len == sizeof(payload_a) - 1);
    assert(memcmp(read_ptr, payload_a, read_len) == 0);

    /* Root listing order: directories first, then case-folded name. */
    const char root_file[] = "readme_like.txt";
    assert(m8_fat_write(card, "alpha.txt", root_file, sizeof(root_file) - 1, ts, image_size) == M8_FAT_OK);

    m8_fat_entry e = {0};
    assert(m8_fat_list(card, "", 0, &e) == M8_FAT_OK);
    assert(e.directory != 0);
    assert(strcmp(e.name, "Samples") == 0);

    assert(m8_fat_list(card, "", 1, &e) == M8_FAT_OK);
    assert(e.directory != 0);
    assert(strcmp(e.name, "Songs") == 0);

    assert(m8_fat_list(card, "", 2, &e) == M8_FAT_OK);
    assert(e.directory == 0);
    assert(strcmp(e.name, "alpha.txt") == 0);

    assert(m8_fat_list(card, "", 3, &e) == M8_FAT_NOT_FOUND);

    /* Stat check. */
    assert(m8_fat_stat(card, "Songs", &e) == M8_FAT_OK);
    assert(e.directory != 0);
    assert(e.children == 1);

    /* Case-insensitive overwrite keeps a single entry. */
    const char payload_b[] = "UPDATED_BETA_PAYLOAD";
    assert(m8_fat_write(card, "songs/TEST.M8S", payload_b, sizeof(payload_b) - 1, ts, image_size) == M8_FAT_OK);
    assert(m8_fat_stat(card, "Songs", &e) == M8_FAT_OK);
    assert(e.children == 1);
    assert(m8_fat_read(card, "Songs/test.m8s", &read_ptr, &read_len) == M8_FAT_OK);
    assert(read_len == sizeof(payload_b) - 1);
    assert(memcmp(read_ptr, payload_b, read_len) == 0);

    /* Remove check. */
    assert(m8_fat_remove(card, "alpha.txt") == M8_FAT_OK);
    assert(m8_fat_stat(card, "alpha.txt", &e) == M8_FAT_NOT_FOUND);

    /* Image export and re-open round-trip. */
    size_t out_size = 0;
    const void *out_bytes = m8_fat_image(card, &out_size);
    assert(out_bytes != NULL && out_size >= image_size);

    m8_fat_card *reopened = NULL;
    assert(m8_fat_open(out_bytes, out_size, &reopened, &err) == M8_FAT_OK);
    assert(reopened != NULL);
    assert(m8_fat_read(reopened, "songs/test.m8s", &read_ptr, &read_len) == M8_FAT_OK);
    assert(read_len == sizeof(payload_b) - 1);
    assert(memcmp(read_ptr, payload_b, read_len) == 0);
    m8_fat_close(reopened);
    m8_fat_close(card);

    /* Reject corrupt and truncated buffers. */
    uint8_t bad[256];
    memset(bad, 0xA5, sizeof(bad));
    m8_fat_card *invalid = NULL;
    assert(m8_fat_open(bad, sizeof(bad), &invalid, &err) != M8_FAT_OK);
    assert(invalid == NULL);
    assert(m8_fat_open(bad, 16, &invalid, &err) != M8_FAT_OK);
    assert(invalid == NULL);

    puts("test_fat: ok");
    return 0;
}
