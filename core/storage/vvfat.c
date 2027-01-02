#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "vvfat.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define VV_SECTOR_SIZE   512u
#define VV_START_LBA     2048u
#define VV_RESERVED_SEC  32u
#define VV_BACKUP_SEC    6u
#define VV_FSINFO_SEC    1u
#define VV_NUM_FATS      2u
#define VV_ROOT_CLUSTER  2u
#define VV_EOC           0x0FFFFFFFu
#define VV_FAT_MASK      0x0FFFFFFFu
#define VV_FD_CACHE_SIZE 8u

static inline uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint8_t lfn_checksum(const uint8_t shortname[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + shortname[i]);
    }
    return sum;
}

static char *vv_strdup(const char *s) {
    size_t n = strlen(s) + 1u;
    char *p = malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char *vv_join(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    int need_slash = (la > 0 && a[la - 1] != '/');
    char *p = malloc(la + (size_t)need_slash + lb + 1u);
    if (!p) return NULL;
    memcpy(p, a, la);
    if (need_slash) p[la++] = '/';
    memcpy(p + la, b, lb + 1u);
    return p;
}

static int vv_fsync_fd(int fd) {
    if (fsync(fd) == 0) return 0;
#ifdef __ANDROID__
    if (errno == EINVAL || errno == ENOTSUP || errno == EOPNOTSUPP) return 0;
#endif
    return -1;
}

static void dos_datetime(time_t t, uint16_t *date_out, uint16_t *time_out) {
    struct tm tm_buf;
    struct tm *tm = localtime_r(&t, &tm_buf);
    if (!tm) {
        *date_out = (uint16_t)(((2026u - 1980u) << 9) | (1u << 5) | 1u);
        *time_out = 0;
        return;
    }
    int year = tm->tm_year + 1900;
    if (year < 1980) year = 1980;
    if (year > 2107) year = 2107;
    *date_out = (uint16_t)(((year - 1980) << 9) | ((tm->tm_mon + 1) << 5) | tm->tm_mday);
    *time_out = (uint16_t)((tm->tm_hour << 11) | (tm->tm_min << 5) | (tm->tm_sec / 2));
}

/* Open-addressed hash map: uint32_t cluster -> uint8_t *buf (dirty overlay). */
typedef struct {
    uint32_t key; /* 0 = empty, UINT32_MAX = tombstone */
    uint8_t *data;
} dirty_entry;

/* Open-addressed hash map: uint32_t cluster -> clean host file backing. */
typedef struct {
    uint32_t key;      /* 0 = empty, UINT32_MAX = tombstone */
    uint32_t file_idx; /* index into vv->files */
    uint64_t file_off; /* byte offset inside host file */
} cmap_entry;

/* Synthesized directory cluster buffer (kept separate from dirty overlay). */
typedef struct {
    uint32_t key; /* 0 = empty */
    uint8_t *data;
} dmap_entry;

typedef struct {
    char *rel_path;  /* e.g. "Songs/DEMO.M8S" */
    char *host_path; /* e.g. "/path/to/root/Songs/DEMO.M8S" */
    uint64_t size;
    uint32_t first_cluster;
    uint32_t num_clusters;
} vv_file;

typedef struct {
    char *rel_path;
    char *host_path;
    int is_dir;
    uint64_t size;
    uint32_t first_cluster;
} vv_manifest_entry;

typedef struct {
    int fd;
    uint32_t file_idx;
    uint64_t last_use;
    char *path;
} vv_fd_slot;

struct m8_vvfat {
    char *root_dir;
    int read_only;

    uint64_t virtual_bytes;
    uint32_t total_sectors;
    uint32_t part_sectors;
    uint32_t spc;           /* sectors per cluster */
    uint32_t cluster_bytes; /* spc * 512 */
    uint32_t fat_sectors;
    uint32_t fat1_lba;
    uint32_t fat2_lba;
    uint32_t data_lba;
    uint32_t total_clusters; /* number of usable data clusters (2 .. total_clusters + 1) */
    uint32_t max_cluster;    /* total_clusters + 1 */
    uint32_t next_free_cluster;

    uint8_t mbr[VV_SECTOR_SIZE];
    uint8_t vbr[VV_SECTOR_SIZE];
    uint8_t fsinfo[VV_SECTOR_SIZE];
    uint32_t *fat; /* max_cluster + 1 entries */

    vv_file *files;
    size_t nfiles, files_cap;

    vv_manifest_entry *committed;
    size_t ncommitted, committed_cap;

    dirty_entry *dirty;
    size_t dirty_cap, dirty_count, dirty_tombs;
    int dirty_meta;

    cmap_entry *cmap;
    size_t cmap_cap, cmap_count, cmap_tombs;

    dmap_entry *dmap;
    size_t dmap_cap, dmap_count;

    vv_fd_slot fd_cache[VV_FD_CACHE_SIZE];
    uint64_t fd_clock;
};

static uint32_t h32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

/* ---------- FD Cache ---------- */
static void fd_cache_close_all(m8_vvfat *vv) {
    for (unsigned i = 0; i < VV_FD_CACHE_SIZE; i++) {
        if (vv->fd_cache[i].fd >= 0) {
            close(vv->fd_cache[i].fd);
            vv->fd_cache[i].fd = -1;
        }
        free(vv->fd_cache[i].path);
        vv->fd_cache[i].path = NULL;
        vv->fd_cache[i].file_idx = UINT32_MAX;
    }
}

static void fd_cache_evict_path(m8_vvfat *vv, const char *path) {
    for (unsigned i = 0; i < VV_FD_CACHE_SIZE; i++) {
        if (vv->fd_cache[i].fd >= 0 && vv->fd_cache[i].path &&
            strcmp(vv->fd_cache[i].path, path) == 0) {
            close(vv->fd_cache[i].fd);
            vv->fd_cache[i].fd = -1;
            free(vv->fd_cache[i].path);
            vv->fd_cache[i].path = NULL;
            vv->fd_cache[i].file_idx = UINT32_MAX;
        }
    }
}

static int fd_cache_get(m8_vvfat *vv, uint32_t file_idx) {
    if (file_idx >= vv->nfiles) return -1;
    const char *path = vv->files[file_idx].host_path;
    if (!path) return -1;
    for (unsigned i = 0; i < VV_FD_CACHE_SIZE; i++) {
        if (vv->fd_cache[i].fd >= 0 && vv->fd_cache[i].file_idx == file_idx &&
            vv->fd_cache[i].path && strcmp(vv->fd_cache[i].path, path) == 0) {
            vv->fd_cache[i].last_use = ++vv->fd_clock;
            return vv->fd_cache[i].fd;
        }
    }
    unsigned victim = 0;
    uint64_t best = UINT64_MAX;
    for (unsigned i = 0; i < VV_FD_CACHE_SIZE; i++) {
        if (vv->fd_cache[i].fd < 0) { victim = i; break; }
        if (vv->fd_cache[i].last_use < best) {
            best = vv->fd_cache[i].last_use;
            victim = i;
        }
    }
    if (vv->fd_cache[victim].fd >= 0) {
        close(vv->fd_cache[victim].fd);
        vv->fd_cache[victim].fd = -1;
    }
    free(vv->fd_cache[victim].path);
    vv->fd_cache[victim].path = NULL;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    vv->fd_cache[victim].fd = fd;
    vv->fd_cache[victim].file_idx = file_idx;
    vv->fd_cache[victim].last_use = ++vv->fd_clock;
    vv->fd_cache[victim].path = vv_strdup(path);
    return fd;
}

/* ---------- Hash maps ---------- */
static void dirty_rehash(m8_vvfat *vv, size_t new_cap) {
    dirty_entry *nt = calloc(new_cap, sizeof(*nt));
    if (!nt) return;
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < vv->dirty_cap; i++) {
        uint32_t k = vv->dirty[i].key;
        if (k == 0 || k == UINT32_MAX) continue;
        size_t idx = h32(k) & mask;
        while (nt[idx].key != 0) idx = (idx + 1u) & mask;
        nt[idx] = vv->dirty[i];
    }
    free(vv->dirty);
    vv->dirty = nt;
    vv->dirty_cap = new_cap;
    vv->dirty_tombs = 0;
}

static uint8_t *dirty_get(const m8_vvfat *vv, uint32_t cluster) {
    if (!vv->dirty_cap || cluster == 0 || cluster == UINT32_MAX) return NULL;
    size_t mask = vv->dirty_cap - 1u;
    size_t idx = h32(cluster) & mask;
    for (size_t i = 0; i < vv->dirty_cap; i++) {
        uint32_t k = vv->dirty[idx].key;
        if (k == cluster) return vv->dirty[idx].data;
        if (k == 0) return NULL;
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static uint8_t *dirty_put(m8_vvfat *vv, uint32_t cluster, uint8_t *buf) {
    if ((vv->dirty_count + vv->dirty_tombs + 1u) * 10u >= vv->dirty_cap * 7u) {
        size_t nc = vv->dirty_cap ? (vv->dirty_count * 2u >= vv->dirty_cap ? vv->dirty_cap * 2u : vv->dirty_cap) : 256u;
        dirty_rehash(vv, nc);
    }
    size_t mask = vv->dirty_cap - 1u;
    size_t idx = h32(cluster) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        uint32_t k = vv->dirty[idx].key;
        if (k == cluster) {
            if (vv->dirty[idx].data != buf) {
                free(vv->dirty[idx].data);
                vv->dirty[idx].data = buf;
            }
            return buf;
        }
        if (k == UINT32_MAX && first_tomb == SIZE_MAX) first_tomb = idx;
        if (k == 0) {
            size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
            if (vv->dirty[dst].key == UINT32_MAX) vv->dirty_tombs--;
            vv->dirty[dst].key = cluster;
            vv->dirty[dst].data = buf;
            vv->dirty_count++;
            return buf;
        }
        idx = (idx + 1u) & mask;
    }
}

static void dirty_remove(m8_vvfat *vv, uint32_t cluster) {
    if (!vv->dirty_cap || cluster == 0 || cluster == UINT32_MAX) return;
    size_t mask = vv->dirty_cap - 1u;
    size_t idx = h32(cluster) & mask;
    for (size_t i = 0; i < vv->dirty_cap; i++) {
        uint32_t k = vv->dirty[idx].key;
        if (k == cluster) {
            free(vv->dirty[idx].data);
            vv->dirty[idx].data = NULL;
            vv->dirty[idx].key = UINT32_MAX;
            vv->dirty_count--;
            vv->dirty_tombs++;
            return;
        }
        if (k == 0) return;
        idx = (idx + 1u) & mask;
    }
}

static void cmap_rehash(m8_vvfat *vv, size_t new_cap) {
    cmap_entry *nt = calloc(new_cap, sizeof(*nt));
    if (!nt) return;
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < vv->cmap_cap; i++) {
        uint32_t k = vv->cmap[i].key;
        if (k == 0 || k == UINT32_MAX) continue;
        size_t idx = h32(k) & mask;
        while (nt[idx].key != 0) idx = (idx + 1u) & mask;
        nt[idx] = vv->cmap[i];
    }
    free(vv->cmap);
    vv->cmap = nt;
    vv->cmap_cap = new_cap;
    vv->cmap_tombs = 0;
}

static const cmap_entry *cmap_get(const m8_vvfat *vv, uint32_t cluster) {
    if (!vv->cmap_cap || cluster == 0 || cluster == UINT32_MAX) return NULL;
    size_t mask = vv->cmap_cap - 1u;
    size_t idx = h32(cluster) & mask;
    for (size_t i = 0; i < vv->cmap_cap; i++) {
        uint32_t k = vv->cmap[idx].key;
        if (k == cluster) return &vv->cmap[idx];
        if (k == 0) return NULL;
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static void cmap_put(m8_vvfat *vv, uint32_t cluster, uint32_t file_idx, uint64_t file_off) {
    if ((vv->cmap_count + vv->cmap_tombs + 1u) * 10u >= vv->cmap_cap * 7u) {
        size_t nc = vv->cmap_cap ? (vv->cmap_count * 2u >= vv->cmap_cap ? vv->cmap_cap * 2u : vv->cmap_cap) : 1024u;
        cmap_rehash(vv, nc);
    }
    size_t mask = vv->cmap_cap - 1u;
    size_t idx = h32(cluster) & mask;
    size_t first_tomb = SIZE_MAX;
    for (;;) {
        uint32_t k = vv->cmap[idx].key;
        if (k == cluster) {
            vv->cmap[idx].file_idx = file_idx;
            vv->cmap[idx].file_off = file_off;
            return;
        }
        if (k == UINT32_MAX && first_tomb == SIZE_MAX) first_tomb = idx;
        if (k == 0) {
            size_t dst = (first_tomb != SIZE_MAX) ? first_tomb : idx;
            if (vv->cmap[dst].key == UINT32_MAX) vv->cmap_tombs--;
            vv->cmap[dst].key = cluster;
            vv->cmap[dst].file_idx = file_idx;
            vv->cmap[dst].file_off = file_off;
            vv->cmap_count++;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

static void dmap_rehash(m8_vvfat *vv, size_t new_cap) {
    dmap_entry *nt = calloc(new_cap, sizeof(*nt));
    if (!nt) return;
    size_t mask = new_cap - 1u;
    for (size_t i = 0; i < vv->dmap_cap; i++) {
        uint32_t k = vv->dmap[i].key;
        if (k == 0) continue;
        size_t idx = h32(k) & mask;
        while (nt[idx].key != 0) idx = (idx + 1u) & mask;
        nt[idx] = vv->dmap[i];
    }
    free(vv->dmap);
    vv->dmap = nt;
    vv->dmap_cap = new_cap;
}

static uint8_t *dmap_get(const m8_vvfat *vv, uint32_t cluster) {
    if (!vv->dmap_cap || cluster == 0) return NULL;
    size_t mask = vv->dmap_cap - 1u;
    size_t idx = h32(cluster) & mask;
    for (size_t i = 0; i < vv->dmap_cap; i++) {
        uint32_t k = vv->dmap[idx].key;
        if (k == cluster) return vv->dmap[idx].data;
        if (k == 0) return NULL;
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static void dmap_put(m8_vvfat *vv, uint32_t cluster, uint8_t *buf) {
    if ((vv->dmap_count + 1u) * 10u >= vv->dmap_cap * 7u) {
        size_t nc = vv->dmap_cap ? vv->dmap_cap * 2u : 128u;
        dmap_rehash(vv, nc);
    }
    size_t mask = vv->dmap_cap - 1u;
    size_t idx = h32(cluster) & mask;
    for (;;) {
        uint32_t k = vv->dmap[idx].key;
        if (k == cluster) {
            free(vv->dmap[idx].data);
            vv->dmap[idx].data = buf;
            return;
        }
        if (k == 0) {
            vv->dmap[idx].key = cluster;
            vv->dmap[idx].data = buf;
            vv->dmap_count++;
            return;
        }
        idx = (idx + 1u) & mask;
    }
}

/* ---------- Cluster Allocation ---------- */
static uint32_t alloc_clusters(m8_vvfat *vv, uint32_t count) {
    if (count == 0) return 0;
    if (vv->next_free_cluster + count > vv->max_cluster + 1u) return 0;
    uint32_t first = vv->next_free_cluster;
    for (uint32_t i = 0; i < count; i++) {
        vv->fat[first + i] = (i + 1u == count) ? VV_EOC : (first + i + 1u);
    }
    vv->next_free_cluster += count;
    return first;
}

static int vv_add_file(m8_vvfat *vv, const char *rel, const char *host,
                       uint64_t size, uint32_t first, uint32_t nclus, uint32_t *idx_out) {
    if (vv->nfiles == vv->files_cap) {
        size_t nc = vv->files_cap ? vv->files_cap * 2u : 64u;
        vv_file *nf = realloc(vv->files, nc * sizeof(*nf));
        if (!nf) return -1;
        vv->files = nf;
        vv->files_cap = nc;
    }
    uint32_t idx = (uint32_t)vv->nfiles++;
    vv->files[idx].rel_path = vv_strdup(rel);
    vv->files[idx].host_path = vv_strdup(host);
    vv->files[idx].size = size;
    vv->files[idx].first_cluster = first;
    vv->files[idx].num_clusters = nclus;
    if (idx_out) *idx_out = idx;
    return 0;
}

static int manifest_add(vv_manifest_entry **arr, size_t *cnt, size_t *cap,
                        const char *rel, const char *host, int is_dir,
                        uint64_t size, uint32_t first) {
    if (*cnt == *cap) {
        size_t nc = *cap ? (*cap) * 2u : 64u;
        vv_manifest_entry *na = realloc(*arr, nc * sizeof(*na));
        if (!na) return -1;
        *arr = na;
        *cap = nc;
    }
    vv_manifest_entry *e = &(*arr)[(*cnt)++];
    e->rel_path = vv_strdup(rel);
    e->host_path = vv_strdup(host);
    e->is_dir = is_dir;
    e->size = size;
    e->first_cluster = first;
    return 0;
}

static void manifest_free(vv_manifest_entry *arr, size_t cnt) {
    for (size_t i = 0; i < cnt; i++) {
        free(arr[i].rel_path);
        free(arr[i].host_path);
    }
    free(arr);
}

/* ---------- UTF-8 <-> UTF-16 LE & 8.3 short name helpers ---------- */
static size_t utf8_to_u16(const char *s, uint16_t *out, size_t cap) {
    size_t n = 0;
    const uint8_t *p = (const uint8_t *)s;
    while (*p && n < cap) {
        uint32_t cp;
        if (*p < 0x80u) { cp = *p++; }
        else if ((*p & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (p[1] & 0x3Fu); p += 2;
        } else if ((*p & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (p[2] & 0x3Fu); p += 3;
        } else if ((*p & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
            cp = ((uint32_t)(p[0] & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
                 ((uint32_t)(p[2] & 0x3Fu) << 6) | (p[3] & 0x3Fu); p += 4;
        } else { cp = '_'; p++; }
        if (cp <= 0xFFFFu) {
            out[n++] = (uint16_t)cp;
        } else if (n + 2u <= cap) {
            cp -= 0x10000u;
            out[n++] = (uint16_t)(0xD800u | (cp >> 10));
            out[n++] = (uint16_t)(0xDC00u | (cp & 0x3FFu));
        } else {
            break;
        }
    }
    return n;
}

static size_t u16_to_utf8(const uint16_t *u, size_t ulen, char *out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < ulen; i++) {
        uint32_t cp = u[i];
        if (cp == 0 || cp == 0xFFFFu) break;
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1u < ulen && u[i + 1] >= 0xDC00u && u[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + (((cp - 0xD800u) << 10) | (u[i + 1] - 0xDC00u));
            i++;
        }
        if (cp < 0x80u) {
            if (n + 1u >= cap) break;
            out[n++] = (char)cp;
        } else if (cp < 0x800u) {
            if (n + 2u >= cap) break;
            out[n++] = (char)(0xC0u | (cp >> 6));
            out[n++] = (char)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            if (n + 3u >= cap) break;
            out[n++] = (char)(0xE0u | (cp >> 12));
            out[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[n++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            if (n + 4u >= cap) break;
            out[n++] = (char)(0xF0u | (cp >> 18));
            out[n++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            out[n++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[n++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    if (cap) out[n] = '\0';
    return n;
}

static int is_valid_83_char(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return 1;
    return strchr("!#$%&'()-@^_`{}~", (int)c) != NULL;
}

static int short_name_taken(const uint8_t (*used)[11], size_t nused, const uint8_t cand[11]) {
    for (size_t i = 0; i < nused; i++) {
        if (memcmp(used[i], cand, 11) == 0) return 1;
    }
    return 0;
}

static int make_short_name(const char *name, const uint8_t (*used)[11], size_t nused,
                           uint8_t out[11]) {
    memset(out, ' ', 11);
    const char *dot = strrchr(name, '.');
    size_t base_len = (dot && dot != name) ? (size_t)(dot - name) : strlen(name);
    const char *ext = (dot && dot != name) ? (dot + 1) : "";
    size_t ext_len = strlen(ext);

    /* Check if name fits cleanly in uppercase 8.3 without LFN */
    int exact = (base_len >= 1 && base_len <= 8 && ext_len <= 3);
    char base[8], extb[3];
    size_t bl = 0, el = 0;
    for (size_t i = 0; i < base_len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == ' ' || c == '.') { exact = 0; continue; }
        unsigned char u = (c >= 'a' && c <= 'z') ? (unsigned char)(c - 32) : c;
        if (c >= 'a' && c <= 'z') exact = 0;
        if (!is_valid_83_char(u)) { u = '_'; exact = 0; }
        if (bl < 8) base[bl++] = (char)u;
    }
    for (size_t i = 0; i < ext_len; i++) {
        unsigned char c = (unsigned char)ext[i];
        if (c == ' ' || c == '.') { exact = 0; continue; }
        unsigned char u = (c >= 'a' && c <= 'z') ? (unsigned char)(c - 32) : c;
        if (c >= 'a' && c <= 'z') exact = 0;
        if (!is_valid_83_char(u)) { u = '_'; exact = 0; }
        if (el < 3) extb[el++] = (char)u;
    }
    if (bl == 0) { base[0] = '_'; bl = 1; exact = 0; }

    memcpy(out, base, bl);
    memcpy(out + 8, extb, el);
    if (exact && !short_name_taken(used, nused, out)) {
        return 0; /* no LFN needed */
    }
    if (!short_name_taken(used, nused, out)) {
        return 1; /* LFN preserves case/chars */
    }
    for (unsigned num = 1; num <= 999999u; num++) {
        char suf[8];
        int sl = snprintf(suf, sizeof(suf), "~%u", num);
        if (sl <= 0 || sl >= 8) break;
        size_t keep = (size_t)(8 - sl);
        if (keep > bl) keep = bl;
        memset(out, ' ', 8);
        memcpy(out, base, keep);
        memcpy(out + keep, suf, (size_t)sl);
        memcpy(out + 8, extb, el);
        if (!short_name_taken(used, nused, out)) return 1;
    }
    return 1;
}

static void put_lfn_entry(uint8_t e[32], unsigned seq, const uint16_t chars[13], uint8_t csum) {
    memset(e, 0xFF, 32);
    e[0] = (uint8_t)seq;
    e[11] = 0x0F;
    e[12] = 0x00;
    e[13] = csum;
    wr16(e + 26, 0);
    for (int i = 0; i < 5; i++) wr16(e + 1 + i * 2, chars[i]);
    for (int i = 0; i < 6; i++) wr16(e + 14 + i * 2, chars[5 + i]);
    for (int i = 0; i < 2; i++) wr16(e + 28 + i * 2, chars[11 + i]);
}

static void put_short_entry(uint8_t e[32], const uint8_t shortname[11], uint8_t attr,
                            uint32_t cluster, uint32_t size, uint16_t date, uint16_t time) {
    memset(e, 0, 32);
    memcpy(e, shortname, 11);
    e[11] = attr;
    wr16(e + 14, time);
    wr16(e + 16, date);
    wr16(e + 18, date);
    wr16(e + 20, (uint16_t)(cluster >> 16));
    wr16(e + 22, time);
    wr16(e + 24, date);
    wr16(e + 26, (uint16_t)(cluster & 0xFFFFu));
    wr32(e + 28, size);
}

/* ---------- Directory Scan & Build ---------- */
static int ignore_name(const char *name) {
    if (!name || !name[0] || name[0] == '.') return 1;
    size_t len = strlen(name);
    if (len > 6 && strcmp(name + len - 6, ".m8tmp") == 0) return 1;
    if (len > 13 && strcmp(name + len - 13, ".settings.nor") == 0) return 1;
    return 0;
}

typedef struct {
    char *name;
    char *host_path;
    char *rel_path;
    struct stat st;
    int is_dir;
} scan_item;

static int cmp_scan_item(const void *a, const void *b) {
    const scan_item *x = (const scan_item *)a;
    const scan_item *y = (const scan_item *)b;
    return strcmp(x->name, y->name);
}

static uint64_t scan_total_bytes(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return 0;
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (ignore_name(de->d_name)) continue;
        char *p = vv_join(dir_path, de->d_name);
        if (!p) continue;
        struct stat st;
        if (lstat(p, &st) == 0 && !S_ISLNK(st.st_mode)) {
            if (S_ISDIR(st.st_mode)) total += scan_total_bytes(p) + 65536u;
            else if (S_ISREG(st.st_mode)) total += (uint64_t)st.st_size + 32768u;
        }
        free(p);
    }
    closedir(d);
    return total;
}

static int build_dir(m8_vvfat *vv, const char *host_dir, const char *rel_dir,
                     uint32_t self_cluster, uint32_t parent_cluster) {
    DIR *d = opendir(host_dir);
    if (!d) return 0;

    scan_item *items = NULL;
    size_t nitems = 0, cap = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (ignore_name(de->d_name)) continue;
        char *hp = vv_join(host_dir, de->d_name);
        if (!hp) continue;
        struct stat st;
        if (lstat(hp, &st) != 0 || S_ISLNK(st.st_mode) ||
            (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))) {
            free(hp);
            continue;
        }
        if (nitems == cap) {
            size_t nc = cap ? cap * 2u : 32u;
            scan_item *ni = realloc(items, nc * sizeof(*ni));
            if (!ni) { free(hp); break; }
            items = ni;
            cap = nc;
        }
        items[nitems].name = vv_strdup(de->d_name);
        items[nitems].host_path = hp;
        items[nitems].rel_path = rel_dir[0] ? vv_join(rel_dir, de->d_name) : vv_strdup(de->d_name);
        items[nitems].st = st;
        items[nitems].is_dir = S_ISDIR(st.st_mode);
        nitems++;
    }
    closedir(d);
    if (nitems > 1) qsort(items, nitems, sizeof(*items), cmp_scan_item);

    /* Reserve enough raw directory entries (worst case 21 entries per item + . .. + label). */
    size_t max_entries = 3u + nitems * 21u;
    uint8_t *buf = calloc(max_entries, 32u);
    uint8_t (*used_short)[11] = calloc(nitems + 2u, 11u);
    size_t nused = 0, ent_count = 0;
    if (!buf || !used_short) {
        free(buf); free(used_short);
        for (size_t i = 0; i < nitems; i++) {
            free(items[i].name); free(items[i].host_path); free(items[i].rel_path);
        }
        free(items);
        return -1;
    }

    uint16_t now_d = 0, now_t = 0;
    dos_datetime(time(NULL), &now_d, &now_t);
    if (self_cluster == VV_ROOT_CLUSTER) {
        uint8_t lbl[11];
        memcpy(lbl, "M8         ", 11);
        put_short_entry(buf + ent_count * 32u, lbl, 0x08, 0, 0, now_d, now_t);
        ent_count++;
    } else {
        uint8_t dot[11], dotdot[11];
        memset(dot, ' ', 11); dot[0] = '.';
        memset(dotdot, ' ', 11); dotdot[0] = '.'; dotdot[1] = '.';
        put_short_entry(buf + ent_count * 32u, dot, 0x10, self_cluster, 0, now_d, now_t);
        ent_count++;
        put_short_entry(buf + ent_count * 32u, dotdot, 0x10,
                        parent_cluster == VV_ROOT_CLUSTER ? 0u : parent_cluster, 0, now_d, now_t);
        ent_count++;
    }

    for (size_t i = 0; i < nitems; i++) {
        scan_item *it = &items[i];
        uint16_t fdate = 0, ftime = 0;
        dos_datetime(it->st.st_mtime, &fdate, &ftime);

        uint32_t first_c = 0;
        uint32_t fsize = 0;
        if (it->is_dir) {
            first_c = alloc_clusters(vv, 1u);
            if (!first_c) continue;
            manifest_add(&vv->committed, &vv->ncommitted, &vv->committed_cap,
                         it->rel_path, it->host_path, 1, 0, first_c);
            build_dir(vv, it->host_path, it->rel_path, first_c, self_cluster);
        } else {
            uint64_t sz = (uint64_t)it->st.st_size;
            if (sz > UINT32_MAX) continue; /* FAT32 max single file < 4 GiB */
            fsize = (uint32_t)sz;
            uint32_t nclus = (uint32_t)((sz + vv->cluster_bytes - 1u) / vv->cluster_bytes);
            if (nclus > 0) {
                first_c = alloc_clusters(vv, nclus);
                if (!first_c) continue;
            }
            uint32_t fidx = 0;
            vv_add_file(vv, it->rel_path, it->host_path, sz, first_c, nclus, &fidx);
            for (uint32_t c = 0; c < nclus; c++) {
                cmap_put(vv, first_c + c, fidx, (uint64_t)c * vv->cluster_bytes);
            }
            manifest_add(&vv->committed, &vv->ncommitted, &vv->committed_cap,
                         it->rel_path, it->host_path, 0, sz, first_c);
        }

        uint8_t sname[11];
        int need_lfn = make_short_name(it->name, (const uint8_t (*)[11])used_short, nused, sname);
        memcpy(used_short[nused++], sname, 11);
        if (need_lfn) {
            uint16_t u16[256];
            size_t ulen = utf8_to_u16(it->name, u16, 255);
            if (ulen < 256) u16[ulen] = 0;
            unsigned nent = (unsigned)((ulen + 12u) / 13u);
            if (nent == 0) nent = 1;
            uint8_t csum = lfn_checksum(sname);
            for (unsigned e = nent; e >= 1u; e--) {
                uint16_t chunk[13];
                for (int k = 0; k < 13; k++) {
                    size_t pos = (size_t)(e - 1u) * 13u + (size_t)k;
                    if (pos < ulen) chunk[k] = u16[pos];
                    else if (pos == ulen) chunk[k] = 0x0000u;
                    else chunk[k] = 0xFFFFu;
                }
                unsigned seq = e | ((e == nent) ? 0x40u : 0u);
                put_lfn_entry(buf + ent_count * 32u, seq, chunk, csum);
                ent_count++;
            }
        }
        put_short_entry(buf + ent_count * 32u, sname, it->is_dir ? 0x10 : 0x20,
                        first_c, fsize, fdate, ftime);
        ent_count++;
    }

    /* Split synthesized directory buffer across clusters (extending chain if > 1). */
    size_t total_bytes = ent_count * 32u;
    if (total_bytes == 0) total_bytes = 32u;
    uint32_t need_clus = (uint32_t)((total_bytes + vv->cluster_bytes - 1u) / vv->cluster_bytes);
    uint32_t cur = self_cluster;
    for (uint32_t ci = 0; ci < need_clus; ci++) {
        uint8_t *cb = calloc(1, vv->cluster_bytes);
        if (!cb) break;
        size_t off = (size_t)ci * vv->cluster_bytes;
        if (off < total_bytes) {
            size_t part = total_bytes - off;
            if (part > vv->cluster_bytes) part = vv->cluster_bytes;
            memcpy(cb, buf + off, part);
        }
        dmap_put(vv, cur, cb);
        if (ci + 1u < need_clus) {
            uint32_t next = alloc_clusters(vv, 1u);
            if (!next) break;
            vv->fat[cur] = next;
            cur = next;
        }
    }

    free(buf);
    free(used_short);
    for (size_t i = 0; i < nitems; i++) {
        free(items[i].name); free(items[i].host_path); free(items[i].rel_path);
    }
    free(items);
    return 0;
}

/* ---------- Cluster Read/Write ---------- */
static void read_clean_cluster(m8_vvfat *vv, uint32_t cluster, uint8_t *dst) {
    uint8_t *db = dmap_get(vv, cluster);
    if (db) {
        memcpy(dst, db, vv->cluster_bytes);
        return;
    }
    const cmap_entry *ce = cmap_get(vv, cluster);
    if (!ce) {
        memset(dst, 0, vv->cluster_bytes);
        return;
    }
    int fd = fd_cache_get(vv, ce->file_idx);
    if (fd < 0) {
        memset(dst, 0, vv->cluster_bytes);
        return;
    }
    size_t got = 0;
    while (got < vv->cluster_bytes) {
        ssize_t r = pread(fd, dst + got, vv->cluster_bytes - got, (off_t)(ce->file_off + got));
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    if (got < vv->cluster_bytes) memset(dst + got, 0, vv->cluster_bytes - got);
}

static void read_cluster_bytes(m8_vvfat *vv, uint32_t cluster, uint32_t in_off,
                               uint8_t *dst, uint32_t n) {
    uint8_t *dirty = dirty_get(vv, cluster);
    if (dirty) {
        memcpy(dst, dirty + in_off, n);
        return;
    }
    uint8_t *db = dmap_get(vv, cluster);
    if (db) {
        memcpy(dst, db + in_off, n);
        return;
    }
    const cmap_entry *ce = cmap_get(vv, cluster);
    if (!ce) {
        memset(dst, 0, n);
        return;
    }
    int fd = fd_cache_get(vv, ce->file_idx);
    if (fd < 0) {
        memset(dst, 0, n);
        return;
    }
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, dst + got, n - got, (off_t)(ce->file_off + in_off + got));
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    if (got < n) memset(dst + got, 0, n - got);
}

/* ---------- Public Open / Close / Read / Write ---------- */
m8_vvfat *m8_vvfat_open(const char *dir_path, int read_only, uint64_t virtual_bytes) {
    if (!dir_path) return NULL;
    struct stat st;
    if (stat(dir_path, &st) != 0 || !S_ISDIR(st.st_mode)) return NULL;

    m8_vvfat *vv = calloc(1, sizeof(*vv));
    if (!vv) return NULL;
    vv->root_dir = vv_strdup(dir_path);
    vv->read_only = read_only != 0;
    for (unsigned i = 0; i < VV_FD_CACHE_SIZE; i++) {
        vv->fd_cache[i].fd = -1;
        vv->fd_cache[i].file_idx = UINT32_MAX;
    }

    uint64_t host_bytes = scan_total_bytes(dir_path);
    if (virtual_bytes == 0) {
        virtual_bytes = (host_bytes > (UINT64_C(12) << 30))
            ? (UINT64_C(32) << 30) : (UINT64_C(16) << 30);
    }
    if (virtual_bytes < (UINT64_C(36) << 20)) virtual_bytes = (UINT64_C(36) << 20);
    /* Align to whole sectors. */
    vv->virtual_bytes = (virtual_bytes / VV_SECTOR_SIZE) * VV_SECTOR_SIZE;
    vv->total_sectors = (uint32_t)(vv->virtual_bytes / VV_SECTOR_SIZE);
    vv->part_sectors = vv->total_sectors - VV_START_LBA;

    /* Pick cluster size so total_clusters is ALWAYS >= 65525 for valid FAT32. */
    if (vv->virtual_bytes < (UINT64_C(256) << 20)) vv->spc = 1u;
    else if (vv->virtual_bytes <= (UINT64_C(2) << 30)) vv->spc = 8u;
    else vv->spc = 64u;
    vv->cluster_bytes = vv->spc * VV_SECTOR_SIZE;

    uint32_t fat_sec = 1u, clusters = 0u;
    for (int i = 0; i < 32; i++) {
        uint32_t data_sec = vv->part_sectors - VV_RESERVED_SEC - VV_NUM_FATS * fat_sec;
        clusters = data_sec / vv->spc;
        uint32_t need = ((clusters + 2u) * 4u + VV_SECTOR_SIZE - 1u) / VV_SECTOR_SIZE;
        if (need == fat_sec) break;
        fat_sec = need;
    }
    if (clusters < 65525u) {
        m8_vvfat_close(vv);
        return NULL;
    }
    vv->fat_sectors = fat_sec;
    vv->fat1_lba = VV_START_LBA + VV_RESERVED_SEC;
    vv->fat2_lba = vv->fat1_lba + vv->fat_sectors;
    vv->data_lba = vv->fat2_lba + vv->fat_sectors;
    vv->total_clusters = clusters;
    vv->max_cluster = clusters + 1u;
    vv->next_free_cluster = VV_ROOT_CLUSTER + 1u;

    vv->fat = calloc((size_t)vv->max_cluster + 1u, sizeof(uint32_t));
    if (!vv->fat) { m8_vvfat_close(vv); return NULL; }
    vv->fat[0] = 0x0FFFFFF8u;
    vv->fat[1] = 0x0FFFFFFFu;
    vv->fat[VV_ROOT_CLUSTER] = VV_EOC;

    /* Scan directory tree starting at root cluster 2. */
    if (build_dir(vv, dir_path, "", VV_ROOT_CLUSTER, VV_ROOT_CLUSTER) != 0) {
        m8_vvfat_close(vv);
        return NULL;
    }

    /* Build MBR. */
    vv->mbr[0x1BE + 4] = 0x0C; /* FAT32 LBA */
    wr32(vv->mbr + 0x1BE + 8, VV_START_LBA);
    wr32(vv->mbr + 0x1BE + 12, vv->part_sectors);
    wr16(vv->mbr + 510, 0xAA55);

    /* Build FAT32 VBR. */
    vv->vbr[0] = 0xEB; vv->vbr[1] = 0x58; vv->vbr[2] = 0x90;
    memcpy(vv->vbr + 3, "MSDOS5.0", 8);
    wr16(vv->vbr + 11, VV_SECTOR_SIZE);
    vv->vbr[13] = (uint8_t)vv->spc;
    wr16(vv->vbr + 14, VV_RESERVED_SEC);
    vv->vbr[16] = VV_NUM_FATS;
    wr16(vv->vbr + 17, 0);
    wr16(vv->vbr + 19, 0);
    vv->vbr[21] = 0xF8;
    wr16(vv->vbr + 22, 0);
    wr16(vv->vbr + 24, 63);
    wr16(vv->vbr + 26, 255);
    wr32(vv->vbr + 28, VV_START_LBA);
    wr32(vv->vbr + 32, vv->part_sectors);
    wr32(vv->vbr + 36, vv->fat_sectors);
    wr16(vv->vbr + 40, 0);
    wr16(vv->vbr + 42, 0);
    wr32(vv->vbr + 44, VV_ROOT_CLUSTER);
    wr16(vv->vbr + 48, VV_FSINFO_SEC);
    wr16(vv->vbr + 50, VV_BACKUP_SEC);
    vv->vbr[64] = 0x80;
    vv->vbr[66] = 0x29;
    wr32(vv->vbr + 67, 0x4D384633u);
    memcpy(vv->vbr + 71, "M8         ", 11);
    memcpy(vv->vbr + 82, "FAT32   ", 8);
    wr16(vv->vbr + 510, 0xAA55);

    /* Build FSInfo. */
    uint32_t free_cnt = (vv->max_cluster >= vv->next_free_cluster)
        ? (vv->max_cluster - vv->next_free_cluster + 1u) : 0u;
    wr32(vv->fsinfo + 0, 0x41615252u);
    wr32(vv->fsinfo + 484, 0x61417272u);
    wr32(vv->fsinfo + 488, free_cnt);
    wr32(vv->fsinfo + 492, vv->next_free_cluster);
    wr32(vv->fsinfo + 508, 0xAA550000u);

    return vv;
}

void m8_vvfat_close(m8_vvfat *vv) {
    if (!vv) return;
    fd_cache_close_all(vv);
    for (size_t i = 0; i < vv->dirty_cap; i++) {
        uint32_t k = vv->dirty[i].key;
        if (k != 0 && k != UINT32_MAX) free(vv->dirty[i].data);
    }
    free(vv->dirty);
    for (size_t i = 0; i < vv->dmap_cap; i++) {
        if (vv->dmap[i].key != 0) free(vv->dmap[i].data);
    }
    free(vv->dmap);
    free(vv->cmap);
    for (size_t i = 0; i < vv->nfiles; i++) {
        free(vv->files[i].rel_path);
        free(vv->files[i].host_path);
    }
    free(vv->files);
    manifest_free(vv->committed, vv->ncommitted);
    free(vv->fat);
    free(vv->root_dir);
    free(vv);
}

size_t m8_vvfat_size(const m8_vvfat *vv) {
    return vv ? (size_t)vv->virtual_bytes : 0;
}

void m8_vvfat_read(m8_vvfat *vv, size_t offset, uint8_t *dst, size_t n) {
    if (!vv || !dst || !n) return;
    if ((uint64_t)offset >= vv->virtual_bytes) { memset(dst, 0, n); return; }
    if ((uint64_t)n > vv->virtual_bytes - (uint64_t)offset) {
        size_t avail = (size_t)(vv->virtual_bytes - (uint64_t)offset);
        memset(dst + avail, 0, n - avail);
        n = avail;
    }

    while (n > 0) {
        uint32_t lba = (uint32_t)((uint64_t)offset / VV_SECTOR_SIZE);
        uint32_t in_sec = (uint32_t)((uint64_t)offset % VV_SECTOR_SIZE);
        uint32_t sec_part = VV_SECTOR_SIZE - in_sec;
        if (sec_part > n) sec_part = (uint32_t)n;

        if (lba == 0) {
            memcpy(dst, vv->mbr + in_sec, sec_part);
        } else if (lba == VV_START_LBA || lba == VV_START_LBA + VV_BACKUP_SEC) {
            memcpy(dst, vv->vbr + in_sec, sec_part);
        } else if (lba == VV_START_LBA + VV_FSINFO_SEC ||
                   lba == VV_START_LBA + VV_BACKUP_SEC + VV_FSINFO_SEC) {
            memcpy(dst, vv->fsinfo + in_sec, sec_part);
        } else if (lba >= vv->fat1_lba && lba < vv->data_lba) {
            uint32_t rel_lba = (lba < vv->fat2_lba)
                ? (lba - vv->fat1_lba) : (lba - vv->fat2_lba);
            uint32_t fat_byte = rel_lba * VV_SECTOR_SIZE + in_sec;
            uint32_t fat_bytes_total = (vv->max_cluster + 1u) * 4u;
            uint32_t done = 0;
            while (done < sec_part) {
                uint32_t pos = fat_byte + done;
                if (pos >= fat_bytes_total) { dst[done++] = 0; continue; }
                uint32_t ent = vv->fat[pos >> 2];
                dst[done++] = (uint8_t)(ent >> ((pos & 3u) * 8u));
            }
        } else if (lba >= vv->data_lba) {
            uint64_t data_off = (uint64_t)(lba - vv->data_lba) * VV_SECTOR_SIZE + in_sec;
            uint32_t cluster = (uint32_t)(data_off / vv->cluster_bytes) + VV_ROOT_CLUSTER;
            uint32_t in_clus = (uint32_t)(data_off % vv->cluster_bytes);
            uint32_t cpart = vv->cluster_bytes - in_clus;
            if (cpart > n) cpart = (uint32_t)n;
            if (cluster <= vv->max_cluster) {
                read_cluster_bytes(vv, cluster, in_clus, dst, cpart);
            } else {
                memset(dst, 0, cpart);
            }
            dst += cpart;
            offset += cpart;
            n -= cpart;
            continue;
        } else {
            memset(dst, 0, sec_part);
        }
        dst += sec_part;
        offset += sec_part;
        n -= sec_part;
    }
}

void m8_vvfat_write(m8_vvfat *vv, size_t offset, const uint8_t *src, size_t n) {
    if (!vv || vv->read_only || !src || !n) return;
    if ((uint64_t)offset >= vv->virtual_bytes) return;
    if ((uint64_t)n > vv->virtual_bytes - (uint64_t)offset) {
        n = (size_t)(vv->virtual_bytes - (uint64_t)offset);
    }

    while (n > 0) {
        uint32_t lba = (uint32_t)((uint64_t)offset / VV_SECTOR_SIZE);
        uint32_t in_sec = (uint32_t)((uint64_t)offset % VV_SECTOR_SIZE);
        uint32_t sec_part = VV_SECTOR_SIZE - in_sec;
        if (sec_part > n) sec_part = (uint32_t)n;

        if (lba == VV_START_LBA + VV_FSINFO_SEC ||
            lba == VV_START_LBA + VV_BACKUP_SEC + VV_FSINFO_SEC) {
            memcpy(vv->fsinfo + in_sec, src, sec_part);
        } else if (lba >= vv->fat1_lba && lba < vv->fat2_lba) {
            uint32_t fat_byte = (lba - vv->fat1_lba) * VV_SECTOR_SIZE + in_sec;
            uint32_t fat_bytes_total = (vv->max_cluster + 1u) * 4u;
            for (uint32_t i = 0; i < sec_part; i++) {
                uint32_t pos = fat_byte + i;
                if (pos >= fat_bytes_total) break;
                uint32_t cidx = pos >> 2;
                uint32_t sh = (pos & 3u) * 8u;
                uint32_t mask = ~(0xFFu << sh);
                vv->fat[cidx] = (vv->fat[cidx] & mask) | ((uint32_t)src[i] << sh);
            }
            vv->dirty_meta = 1;
        } else if (lba >= vv->fat2_lba && lba < vv->data_lba) {
            /* Mirror FAT2 accepted silently. */
        } else if (lba >= vv->data_lba) {
            uint64_t data_off = (uint64_t)(lba - vv->data_lba) * VV_SECTOR_SIZE + in_sec;
            uint32_t cluster = (uint32_t)(data_off / vv->cluster_bytes) + VV_ROOT_CLUSTER;
            uint32_t in_clus = (uint32_t)(data_off % vv->cluster_bytes);
            uint32_t cpart = vv->cluster_bytes - in_clus;
            if (cpart > n) cpart = (uint32_t)n;
            if (cluster <= vv->max_cluster) {
                uint8_t *buf = dirty_get(vv, cluster);
                if (!buf) {
                    buf = malloc(vv->cluster_bytes);
                    if (buf) {
                        if (in_clus != 0 || cpart != vv->cluster_bytes) {
                            read_clean_cluster(vv, cluster, buf);
                        }
                        dirty_put(vv, cluster, buf);
                    }
                }
                if (buf) {
                    memcpy(buf + in_clus, src, cpart);
                    if (dmap_get(vv, cluster)) vv->dirty_meta = 1;
                }
            }
            src += cpart;
            offset += cpart;
            n -= cpart;
            continue;
        }
        src += sec_part;
        offset += sec_part;
        n -= sec_part;
    }
}

/* ---------- Atomic Write-Safe Sync ---------- */
static int manifest_find(const vv_manifest_entry *arr, size_t cnt, const char *rel) {
    for (size_t i = 0; i < cnt; i++) {
        if (strcasecmp(arr[i].rel_path, rel) == 0) return (int)i;
    }
    return -1;
}

static int valid_rel_component(const char *name) {
    if (!name || !name[0]) return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 0;
    if (strchr(name, '/') != NULL) return 0;
    return 1;
}

static void decode_short_name(const uint8_t e[32], char out[32]) {
    size_t n = 0;
    int base_end = 8;
    while (base_end > 0 && e[base_end - 1] == ' ') base_end--;
    int ext_end = 3;
    while (ext_end > 0 && e[8 + ext_end - 1] == ' ') ext_end--;
    int lower_base = (e[12] & 0x08u) != 0;
    int lower_ext = (e[12] & 0x10u) != 0;
    for (int i = 0; i < base_end; i++) {
        unsigned char c = e[i];
        if (lower_base && c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
        out[n++] = (char)c;
    }
    if (ext_end > 0) {
        out[n++] = '.';
        for (int i = 0; i < ext_end; i++) {
            unsigned char c = e[8 + i];
            if (lower_ext && c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
            out[n++] = (char)c;
        }
    }
    out[n] = '\0';
}

static int walk_dir_tree(m8_vvfat *vv, uint32_t start_cluster, const char *rel_dir,
                         uint8_t *visited, vv_manifest_entry **out, size_t *out_n, size_t *out_cap) {
    uint8_t *cbuf = malloc(vv->cluster_bytes);
    if (!cbuf) return -1;

    uint16_t lfn_u16[260];
    int lfn_valid = 0;
    uint8_t lfn_csum = 0;
    uint32_t lfn_seen = 0;
    memset(lfn_u16, 0, sizeof(lfn_u16));

    uint32_t cur = start_cluster;
    int done = 0;
    while (!done && cur >= VV_ROOT_CLUSTER && cur <= vv->max_cluster) {
        if (visited[cur >> 3] & (1u << (cur & 7u))) break; /* cycle guard */
        visited[cur >> 3] |= (uint8_t)(1u << (cur & 7u));

        read_cluster_bytes(vv, cur, 0, cbuf, vv->cluster_bytes);
        uint32_t nent = vv->cluster_bytes / 32u;
        for (uint32_t i = 0; i < nent; i++) {
            const uint8_t *e = cbuf + i * 32u;
            if (e[0] == 0x00) { done = 1; break; }
            if (e[0] == 0xE5) { lfn_valid = 0; lfn_seen = 0; continue; }
            if (e[11] == 0x0F) {
                unsigned seq = e[0];
                if (seq & 0x40u) {
                    memset(lfn_u16, 0, sizeof(lfn_u16));
                    lfn_csum = e[13];
                    lfn_valid = 1;
                    lfn_seen = 0;
                }
                unsigned ord = seq & 0x1Fu;
                if (lfn_valid && e[13] == lfn_csum && ord >= 1u && ord <= 20u) {
                    size_t base = (size_t)(ord - 1u) * 13u;
                    for (int k = 0; k < 5; k++) lfn_u16[base + k] = rd16(e + 1 + k * 2);
                    for (int k = 0; k < 6; k++) lfn_u16[base + 5 + k] = rd16(e + 14 + k * 2);
                    for (int k = 0; k < 2; k++) lfn_u16[base + 11 + k] = rd16(e + 28 + k * 2);
                    lfn_seen |= (1u << (ord - 1u));
                } else {
                    lfn_valid = 0;
                }
                continue;
            }
            if (e[11] & 0x08u) { lfn_valid = 0; lfn_seen = 0; continue; } /* volume label */

            char name[512];
            if (lfn_valid && lfn_seen && lfn_checksum(e) == lfn_csum) {
                u16_to_utf8(lfn_u16, 260, name, sizeof(name));
            } else {
                decode_short_name(e, name);
            }
            lfn_valid = 0;
            lfn_seen = 0;

            if (!valid_rel_component(name)) continue;

            uint32_t fclus = ((uint32_t)rd16(e + 20) << 16) | rd16(e + 26);
            uint32_t fsize = rd32(e + 28);
            int is_dir = (e[11] & 0x10u) != 0;
            char *rel = rel_dir[0] ? vv_join(rel_dir, name) : vv_strdup(name);
            char *host = vv_join(vv->root_dir, rel);
            if (!rel || !host) { free(rel); free(host); continue; }

            manifest_add(out, out_n, out_cap, rel, host, is_dir, is_dir ? 0 : (uint64_t)fsize, fclus);
            if (is_dir && fclus >= VV_ROOT_CLUSTER && fclus <= vv->max_cluster) {
                walk_dir_tree(vv, fclus, rel, visited, out, out_n, out_cap);
            }
            free(rel);
            free(host);
        }
        uint32_t next = vv->fat[cur] & VV_FAT_MASK;
        if (next >= 0x0FFFFFF8u) break;
        cur = next;
    }
    free(cbuf);
    return 0;
}

static int file_chain_is_dirty(const m8_vvfat *vv, uint32_t first_cluster, uint64_t size) {
    if (size == 0 || first_cluster < VV_ROOT_CLUSTER) return 0;
    uint32_t cur = first_cluster;
    uint64_t rem = size;
    uint32_t steps = 0;
    while (rem > 0 && cur >= VV_ROOT_CLUSTER && cur <= vv->max_cluster && steps++ <= vv->total_clusters) {
        if (dirty_get(vv, cur)) return 1;
        if (rem <= vv->cluster_bytes) break;
        rem -= vv->cluster_bytes;
        uint32_t next = vv->fat[cur] & VV_FAT_MASK;
        if (next >= 0x0FFFFFF8u) break;
        cur = next;
    }
    return 0;
}

static int stream_chain_to_host(m8_vvfat *vv, const vv_manifest_entry *e) {
    size_t plen = strlen(e->host_path);
    char *tmp = malloc(plen + 8u);
    if (!tmp) return -1;
    memcpy(tmp, e->host_path, plen);
    memcpy(tmp + plen, ".m8tmp", 7u);

    fd_cache_evict_path(vv, e->host_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) { free(tmp); return -1; }

    uint8_t *cbuf = malloc(vv->cluster_bytes);
    if (!cbuf) { close(fd); unlink(tmp); free(tmp); return -1; }

    uint64_t rem = e->size;
    uint32_t cur = e->first_cluster;
    uint32_t steps = 0;
    int err = 0;
    while (rem > 0 && cur >= VV_ROOT_CLUSTER && cur <= vv->max_cluster && steps++ <= vv->total_clusters) {
        uint32_t chunk = (rem > vv->cluster_bytes) ? vv->cluster_bytes : (uint32_t)rem;
        read_cluster_bytes(vv, cur, 0, cbuf, chunk);
        uint32_t wrote = 0;
        while (wrote < chunk) {
            ssize_t w = write(fd, cbuf + wrote, chunk - wrote);
            if (w < 0) {
                if (errno == EINTR) continue;
                err = -1;
                break;
            }
            wrote += (uint32_t)w;
        }
        if (err) break;
        rem -= chunk;
        if (rem == 0) break;
        uint32_t next = vv->fat[cur] & VV_FAT_MASK;
        if (next >= 0x0FFFFFF8u) break;
        cur = next;
    }
    free(cbuf);
    if (!err && vv_fsync_fd(fd) != 0) err = -1;
    if (close(fd) != 0) err = -1;
    if (err) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    if (rename(tmp, e->host_path) != 0) {
        unlink(tmp);
        free(tmp);
        return -1;
    }
    free(tmp);
    return 0;
}

static size_t count_slashes(const char *s) {
    size_t c = 0;
    for (; *s; s++) if (*s == '/') c++;
    return c;
}

static int cmp_manifest_depth_asc(const void *a, const void *b) {
    size_t da = count_slashes(((const vv_manifest_entry *)a)->rel_path);
    size_t db = count_slashes(((const vv_manifest_entry *)b)->rel_path);
    return (da > db) - (da < db);
}

static int cmp_manifest_depth_desc(const void *a, const void *b) {
    size_t da = count_slashes(((const vv_manifest_entry *)a)->rel_path);
    size_t db = count_slashes(((const vv_manifest_entry *)b)->rel_path);
    return (db > da) - (db < da);
}

int m8_vvfat_sync(m8_vvfat *vv) {
    if (!vv || vv->read_only) return 0;
    if (!vv->dirty_meta && vv->dirty_count == 0) return 0;

    uint8_t *visited = calloc((vv->max_cluster >> 3) + 1u, 1);
    if (!visited) return -1;

    vv_manifest_entry *next = NULL;
    size_t nnext = 0, next_cap = 0;
    walk_dir_tree(vv, VV_ROOT_CLUSTER, "", visited, &next, &nnext, &next_cap);
    free(visited);

    /* 1. Create new directories shallowest-first. */
    qsort(next, nnext, sizeof(*next), cmp_manifest_depth_asc);
    int failed = 0;
    for (size_t i = 0; i < nnext; i++) {
        if (!next[i].is_dir) continue;
        if (mkdir(next[i].host_path, 0755) != 0 && errno != EEXIST) {
            failed = -1;
        }
    }

    /* 2. Stream new, resized, moved, or dirty-cluster files atomically. */
    for (size_t i = 0; i < nnext; i++) {
        if (next[i].is_dir) continue;
        const vv_manifest_entry *e = &next[i];
        int old_i = manifest_find(vv->committed, vv->ncommitted, e->rel_path);
        int needs_write = (old_i < 0) ||
            vv->committed[old_i].is_dir ||
            vv->committed[old_i].size != e->size ||
            vv->committed[old_i].first_cluster != e->first_cluster ||
            file_chain_is_dirty(vv, e->first_cluster, e->size);
        if (!needs_write) continue;
        if (stream_chain_to_host(vv, e) != 0) {
            failed = -1;
            continue;
        }
        /* Register/refresh clean cluster map and evict dirty file clusters. */
        uint32_t fidx = 0;
        uint32_t nclus = (e->size > 0)
            ? (uint32_t)((e->size + vv->cluster_bytes - 1u) / vv->cluster_bytes) : 0u;
        if (vv_add_file(vv, e->rel_path, e->host_path, e->size, e->first_cluster, nclus, &fidx) == 0) {
            uint32_t cur = e->first_cluster;
            uint64_t off = 0;
            uint32_t steps = 0;
            while (off < e->size && cur >= VV_ROOT_CLUSTER && cur <= vv->max_cluster &&
                   steps++ <= vv->total_clusters) {
                cmap_put(vv, cur, fidx, off);
                if (!dmap_get(vv, cur)) dirty_remove(vv, cur);
                off += vv->cluster_bytes;
                uint32_t nxt = vv->fat[cur] & VV_FAT_MASK;
                if (nxt >= 0x0FFFFFF8u) break;
                cur = nxt;
            }
        }
    }

    /* 3. Remove previously-committed entries missing from the live tree. */
    qsort(vv->committed, vv->ncommitted, sizeof(*vv->committed), cmp_manifest_depth_desc);
    for (size_t i = 0; i < vv->ncommitted; i++) {
        if (vv->committed[i].is_dir) continue;
        if (manifest_find(next, nnext, vv->committed[i].rel_path) < 0) {
            fd_cache_evict_path(vv, vv->committed[i].host_path);
            (void)unlink(vv->committed[i].host_path);
        }
    }
    for (size_t i = 0; i < vv->ncommitted; i++) {
        if (!vv->committed[i].is_dir) continue;
        if (manifest_find(next, nnext, vv->committed[i].rel_path) < 0) {
            (void)rmdir(vv->committed[i].host_path);
        }
    }

    if (failed) {
        manifest_free(next, nnext);
        return -1;
    }

    manifest_free(vv->committed, vv->ncommitted);
    vv->committed = next;
    vv->ncommitted = nnext;
    vv->committed_cap = next_cap;
    vv->dirty_meta = 0;
    return 0;
}
