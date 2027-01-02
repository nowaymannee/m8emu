#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#define _POSIX_C_SOURCE 200809L
#include "vvfat.h"
#include "fat.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file(const char *path, const void *data, size_t len) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (len > 0) assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static unsigned char *read_file_all(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz >= 0);
    assert(fseek(f, 0, SEEK_SET) == 0);
    unsigned char *buf = malloc((size_t)(sz ? sz : 1));
    assert(buf != NULL);
    if (sz > 0) assert(fread(buf, 1, (size_t)sz, f) == (size_t)sz);
    assert(fclose(f) == 0);
    *out_len = (size_t)sz;
    return buf;
}

static void rm_rf(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        unlink(path);
        return;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char child[4096];
        int n = snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
        assert(n > 0 && (size_t)n < sizeof(child));
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            rm_rf(child);
        } else {
            unlink(child);
        }
    }
    closedir(d);
    rmdir(path);
}

static void check_no_m8tmp(const char *dir) {
    DIR *d = opendir(dir);
    assert(d != NULL);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        size_t len = strlen(de->d_name);
        assert(!(len > 6 && strcmp(de->d_name + len - 6, ".m8tmp") == 0));
        char child[4096];
        int n = snprintf(child, sizeof(child), "%s/%s", dir, de->d_name);
        assert(n > 0 && (size_t)n < sizeof(child));
        struct stat st;
        if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            check_no_m8tmp(child);
        }
    }
    closedir(d);
}

int main(void) {
    char tmpl[] = "/tmp/m8_vvfat_test_XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != NULL);

    char p_songs[4096], p_samples[4096], p_drums[4096];
    char p_song_file[4096], p_lfn_file[4096], p_del_file[4096];
    char p_dot[4096], p_tmp[4096], p_nor[4096];

    snprintf(p_songs, sizeof(p_songs), "%s/Songs", root);
    snprintf(p_samples, sizeof(p_samples), "%s/Samples", root);
    snprintf(p_drums, sizeof(p_drums), "%s/Samples/Drums", root);
    assert(mkdir(p_songs, 0755) == 0);
    assert(mkdir(p_samples, 0755) == 0);
    assert(mkdir(p_drums, 0755) == 0);

    /* Short name binary file, long filename binary file, and file to delete. */
    unsigned char song_data[2048];
    for (size_t i = 0; i < sizeof(song_data); i++) {
        song_data[i] = (unsigned char)((i * 37u + 13u) & 0xFFu);
    }
    unsigned char lfn_data[5000];
    for (size_t i = 0; i < sizeof(lfn_data); i++) {
        lfn_data[i] = (unsigned char)((i * 73u + 5u) & 0xFFu);
    }
    const char *del_data = "remove me";

    snprintf(p_song_file, sizeof(p_song_file), "%s/DEMO.M8S", p_songs);
    snprintf(p_lfn_file, sizeof(p_lfn_file), "%s/My Long Drum Loop 140bpm.wav", p_drums);
    snprintf(p_del_file, sizeof(p_del_file), "%s/OLD.TXT", root);
    snprintf(p_dot, sizeof(p_dot), "%s/.hidden", root);
    snprintf(p_tmp, sizeof(p_tmp), "%s/partial.m8tmp", root);
    snprintf(p_nor, sizeof(p_nor), "%s/card.settings.nor", root);

    write_file(p_song_file, song_data, sizeof(song_data));
    write_file(p_lfn_file, lfn_data, sizeof(lfn_data));
    write_file(p_del_file, del_data, strlen(del_data));
    write_file(p_dot, "skip", 4);
    write_file(p_tmp, "skip", 4);
    write_file(p_nor, "skip", 4);

    /* 1. Default 16 GiB virtual volume opens cleanly with minimal RAM. */
    m8_vvfat *vv16 = m8_vvfat_open(root, 0, 0);
    assert(vv16 != NULL);
    assert(m8_vvfat_size(vv16) >= (size_t)(UINT64_C(16) << 30));
    uint8_t sec[512];
    m8_vvfat_read(vv16, 0, sec, sizeof(sec));
    assert(sec[510] == 0x55 && sec[511] == 0xAA);
    assert(sec[0x1BE + 4] == 0x0C);
    m8_vvfat_read(vv16, 2048u * 512u, sec, sizeof(sec));
    assert(sec[510] == 0x55 && sec[511] == 0xAA);
    assert(memcmp(sec + 82, "FAT32   ", 8) == 0);
    m8_vvfat_close(vv16);

    /* 2. 64 MiB virtual volume validated end-to-end by strict m8_fat_open(). */
    const uint64_t disk_bytes = UINT64_C(64) * 1024u * 1024u;
    m8_vvfat *vv = m8_vvfat_open(root, 0, disk_bytes);
    assert(vv != NULL);
    assert(m8_vvfat_size(vv) == (size_t)disk_bytes);

    uint8_t *img = malloc((size_t)disk_bytes);
    assert(img != NULL);
    m8_vvfat_read(vv, 0, img, (size_t)disk_bytes);

    m8_fat_card *fc = NULL;
    m8_fat_error err;
    memset(&err, 0, sizeof(err));
    m8_fat_result rc = m8_fat_open(img, (size_t)disk_bytes, &fc, &err);
    if (rc != M8_FAT_OK) {
        fprintf(stderr, "m8_fat_open failed: code=%d path=%s msg=%s\n", (int)rc, err.path, err.message);
        assert(rc == M8_FAT_OK);
    }
    assert(m8_fat_bits(fc) == 32);

    /* Ignored entries must not appear. */
    m8_fat_entry ent;
    assert(m8_fat_stat(fc, "", &ent) == M8_FAT_OK && ent.directory && ent.children == 3);
    assert(m8_fat_stat(fc, ".hidden", &ent) == M8_FAT_NOT_FOUND);
    assert(m8_fat_stat(fc, "partial.m8tmp", &ent) == M8_FAT_NOT_FOUND);
    assert(m8_fat_stat(fc, "card.settings.nor", &ent) == M8_FAT_NOT_FOUND);

    /* Byte-for-byte readback of short & LFN files. */
    const void *rb = NULL;
    size_t rsz = 0;
    assert(m8_fat_read(fc, "Songs/DEMO.M8S", &rb, &rsz) == M8_FAT_OK);
    assert(rsz == sizeof(song_data) && memcmp(rb, song_data, sizeof(song_data)) == 0);

    assert(m8_fat_read(fc, "Samples/Drums/My Long Drum Loop 140bpm.wav", &rb, &rsz) == M8_FAT_OK);
    assert(rsz == sizeof(lfn_data) && memcmp(rb, lfn_data, sizeof(lfn_data)) == 0);

    /* 3. Mutate via m8_fat_write + m8_fat_remove, push modified sectors into VVFAT. */
    unsigned char new_data[3000];
    for (size_t i = 0; i < sizeof(new_data); i++) {
        new_data[i] = (unsigned char)((i * 19u + 0xA5u) & 0xFFu);
    }
    unsigned char mod_song[2560];
    for (size_t i = 0; i < sizeof(mod_song); i++) {
        mod_song[i] = (unsigned char)((i * 53u + 7u) & 0xFFu);
    }
    m8_fat_time ft = { (uint16_t)(((2026 - 1980) << 9) | (12 << 5) | 29), 0 };
    assert(m8_fat_write(fc, "Presets/Warm Lead Patch.m8i", new_data, sizeof(new_data), ft, 0) == M8_FAT_OK);
    assert(m8_fat_write(fc, "Songs/DEMO.M8S", mod_song, sizeof(mod_song), ft, 0) == M8_FAT_OK);
    assert(m8_fat_remove(fc, "OLD.TXT") == M8_FAT_OK);

    size_t out_sz = 0;
    const uint8_t *out_img = (const uint8_t *)m8_fat_image(fc, &out_sz);
    assert(out_sz == (size_t)disk_bytes);
    for (size_t off = 0; off < out_sz; off += 512u) {
        if (memcmp(img + off, out_img + off, 512u) != 0) {
            m8_vvfat_write(vv, off, out_img + off, 512u);
        }
    }
    assert(m8_vvfat_sync(vv) == 0);

    m8_fat_close(fc);
    free(img);
    m8_vvfat_close(vv);

    /* 4. Verify host directory reflects all mutations atomically. */
    char p_new[4096];
    snprintf(p_new, sizeof(p_new), "%s/Presets/Warm Lead Patch.m8i", root);
    size_t got_len = 0;
    unsigned char *got = read_file_all(p_new, &got_len);
    assert(got != NULL && got_len == sizeof(new_data) && memcmp(got, new_data, sizeof(new_data)) == 0);
    free(got);

    got = read_file_all(p_song_file, &got_len);
    assert(got != NULL && got_len == sizeof(mod_song) && memcmp(got, mod_song, sizeof(mod_song)) == 0);
    free(got);

    struct stat st;
    assert(stat(p_del_file, &st) != 0 && errno == ENOENT);
    /* Untouched ignored files must still exist. */
    assert(stat(p_dot, &st) == 0);
    assert(stat(p_nor, &st) == 0);
    /* Wait: partial.m8tmp existed before open and was ignored; check no NEW .m8tmp left in Presets/ or Songs/. */
    check_no_m8tmp(p_songs);
    check_no_m8tmp(p_samples);
    char p_presets[4096];
    snprintf(p_presets, sizeof(p_presets), "%s/Presets", root);
    check_no_m8tmp(p_presets);

    rm_rf(root);
    puts("test_vvfat: ok");
    return 0;
}
