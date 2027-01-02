#ifndef M8_VVFAT_H
#define M8_VVFAT_H
#include <stddef.h>
#include <stdint.h>

/* Write-safe Virtual FAT32 (VVFAT) backed by a live host directory.
 * Synthesizes MBR, FAT32 VBR/backup/FSInfo, FAT tables, and directories in
 * memory; streams file bytes directly from host files via pread() using a
 * bounded LRU FD cache. Guest writes are staged in a sparse dirty-cluster
 * overlay and atomically reconciled to disk (temp + fsync + rename) on sync. */
typedef struct m8_vvfat m8_vvfat;

m8_vvfat *m8_vvfat_open(const char *dir_path, int read_only, uint64_t virtual_bytes);
void      m8_vvfat_close(m8_vvfat *vv);
size_t    m8_vvfat_size(const m8_vvfat *vv);
void      m8_vvfat_read(m8_vvfat *vv, size_t offset, uint8_t *dst, size_t n);
void      m8_vvfat_write(m8_vvfat *vv, size_t offset, const uint8_t *src, size_t n);
int       m8_vvfat_sync(m8_vvfat *vv);

#endif
