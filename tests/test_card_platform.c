#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "card_platform.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const unsigned char *bytes;
    size_t size;
} mem_source;

static int read_mem(void *context, size_t offset, unsigned char *out, size_t n) {
    mem_source *src = context;
    if (offset > src->size || n > src->size - offset) return -1;
    memcpy(out, src->bytes + offset, n);
    return 0;
}

static void read_file_exact(const char *path, unsigned char *out, size_t n) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fread(out, 1, n, f) == n);
    assert(fgetc(f) == EOF);
    fclose(f);
}

int main(void) {
    char tmpl[] = "/tmp/m8emu_card_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    /* M8_DATA_DIR overrides default storage root when XDG_DATA_HOME is unset. */
    assert(unsetenv("XDG_DATA_HOME") == 0);
    assert(setenv("M8_DATA_DIR", dir, 1) == 0);

    const size_t size = 4096;
    unsigned char initial[4096];
    unsigned char updated[4096];
    memset(initial, 0x11, size);
    memset(updated, 0x42, size);

    mem_source src_init = {initial, size};
    char err[512] = {0};
    m8_card_platform *card = m8_card_platform_open(
        NULL, 0, 1, size, read_mem, &src_init, err, sizeof err);
    assert(card != NULL);

    char expected_path[512];
    char backup_path[512];
    snprintf(expected_path, sizeof expected_path, "%s/card.img", dir);
    snprintf(backup_path, sizeof backup_path, "%s/card.img.bak", dir);
    assert(strcmp(m8_card_platform_path(card), expected_path) == 0);
    assert(m8_card_platform_size(card) == size);

    /* Save updated image (exercises APFS clonefile backup on macOS + fast staging). */
    mem_source src_upd = {updated, size};
    assert(m8_card_platform_save(card, size, read_mem, &src_upd) == 0);
    m8_card_platform_close(card);

    unsigned char got[4096];
    read_file_exact(expected_path, got, size);
    assert(memcmp(got, updated, size) == 0);
    read_file_exact(backup_path, got, size);
    assert(memcmp(got, initial, size) == 0);

    /* Clean up temp artifacts. */
    char lock_path[512];
    snprintf(lock_path, sizeof lock_path, "%s/card.img.lock", dir);
    unlink(expected_path);
    unlink(backup_path);
    unlink(lock_path);
    rmdir(dir);

    puts("test_card_platform: ok");
    return 0;
}
