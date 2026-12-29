/* Firmware-agnostic Thumb-2 -> ARM64 basic-block JIT matching
 * core/engine/thumb-interpreter.c semantics 1-to-1.
 *
 * Host ARM64 register map (x18 is platform-reserved and NEVER touched):
 *   w0..w14 : guest r0..r14
 *   x15..x17: scratch (x15 = exit/target PC on trampoline transitions)
 *   x19     : m8_cpu *cpu
 *   x20     : m8_jit *jit
 *   x21     : m8_native_arch *arch
 *   x22     : read_tbl (2048 entries, 16 B each)
 *   x23     : write_tbl (2048 entries, 16 B each)
 *   x24     : xpsr & 0x0fffffffu (live NZCV kept in host PSTATE.NZCV)
 *   w25     : signed remaining instruction budget
 *   x26     : executed instruction count
 *   x27     : dispatch_tbl (65536 slots, 16 B each)
 *   x28     : chain_trampoline
 *
 * VFP guest s[0..31] live in cpu->s[0..31]; host s0..s7/d0..d7 are scratch.
 * Within non-IT straight-line segments, up to 16 single-precision guest
 * registers are cached in caller-saved host s16..s31 (block-local; flushed
 * before any bail-capable insn, double-precision/multi-register VFP op, IT
 * block and block end). d8..d15 and x18 are never touched.
 *
 * Direct branches to constant targets are linked block-to-block with a
 * flagless budget guard (sub w17, w25, #n; tbnz w17, #31, miss; b target),
 * either at emit time or later by in-place patching of a pending slot.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include "jit-arm64.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
#define M8_JIT_ENABLED 1
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#endif
#else
#define M8_JIT_ENABLED 0
#endif

#if !M8_JIT_ENABLED

struct m8_jit {
    m8_firmware_profile profile;
    int has_profile;
    m8_jit_stats stats;
};

int m8_jit_is_hook_pc(const m8_jit *jit, uint32_t pc) {
    if (!jit || !jit->has_profile) return 0;
    const m8_firmware_profile *p = &jit->profile;
    if (p->main_pc && pc >= p->main_pc && pc <= p->main_pc + 6u) return 1;
    if (p->wait_pc && pc >= p->wait_pc && pc <= p->wait_pc + 20u) return 1;
    if (p->delay_pc && pc >= p->delay_pc && pc <= p->delay_pc + 2u) return 1;
    if (p->sampling_poll_pc && pc >= p->sampling_poll_pc && pc <= p->sampling_poll_pc + 4u) return 1;
    if (p->local_tap_supported &&
        ((p->audio_producer_entry && pc == p->audio_producer_entry) ||
         (p->audio_producer_head && pc == p->audio_producer_head) ||
         (p->audio_producer_return && pc == p->audio_producer_return)))
        return 1;
    return 0;
}

m8_jit *m8_jit_create(const m8_mem *mem, const m8_firmware_profile *profile) {
    (void)mem;
    (void)profile;
    return NULL;
}
void m8_jit_set_fastmem(m8_jit *jit, uint8_t *mem_offset, void *res_base, size_t res_size) {
    (void)jit; (void)mem_offset; (void)res_base; (void)res_size;
}
void m8_jit_set_fast_io(m8_jit *jit, uint8_t *dwt, uint32_t *nvic_iser, const uint32_t *nvic_ispr) {
    (void)jit; (void)dwt; (void)nvic_iser; (void)nvic_ispr;
}

void m8_jit_destroy(m8_jit *jit) { free(jit); }
void m8_jit_invalidate_all(m8_jit *jit) { (void)jit; }
void m8_jit_invalidate_range(m8_jit *jit, uint32_t addr, size_t size) {
    (void)jit; (void)addr; (void)size;
}

int m8_jit_run(m8_jit *jit, m8_cpu *cpu, m8_native_arch *arch,
               uint32_t budget, uint64_t *executed_out) {
    (void)jit; (void)cpu; (void)arch; (void)budget;
    if (executed_out) *executed_out = 0;
    return M8_JIT_EXIT_FALLBACK;
}

void m8_jit_get_stats(const m8_jit *jit, m8_jit_stats *out) {
    if (!out) return;
    if (jit) *out = jit->stats;
    else memset(out, 0, sizeof(*out));
}

#else /* M8_JIT_ENABLED */

/* --------------------------------------------------------------------------
 * Constants & Layouts
 * -------------------------------------------------------------------------- */
#define M8_JIT_ARENA_SIZE     (16u * 1024u * 1024u)
#define M8_JIT_TAIL_OFFSET    4096u
#define M8_JIT_TAIL_SIZE      (64u * 1024u)
#define M8_JIT_FLUSH_RESERVE  (64u * 1024u)
#define M8_JIT_MEM_SLOTS      2048u
#define M8_JIT_DISPATCH_SLOTS 65536u
#define M8_JIT_MAX_INSNS      64u
#define M8_JIT_MAX_BAILS      512u
#define M8_JIT_MAX_FAULTS     65536u
#define M8_JIT_MMIO_SLOTS     1024u
#define M8_JIT_MAX_PENDING    4096u
#define M8_JIT_CTX_PENDING    8u
#define M8_JIT_VC_SLOTS       16u

#define M8_JIT_EXIT_INTERNAL_MISS 2

/* Register aliases */
enum {
    REG_X15 = 15, REG_X16 = 16, REG_X17 = 17,
    REG_CPU = 19, REG_JIT = 20, REG_ARCH = 21,
    REG_RDTBL = 22, REG_WRTBL = 23, REG_XPSR = 24,
    REG_BUDGET = 25, REG_EXEC = 26, REG_DISPATCH = 27,
    REG_CHAIN = 28, REG_FP = 29, REG_LR = 30,
    REG_SP = 31, REG_ZR = 31
};

/* ARM64 condition codes (matching ARMv7-M 4-bit condition encodings) */
enum {
    CC_EQ = 0, CC_NE = 1, CC_CS = 2, CC_CC = 3,
    CC_MI = 4, CC_PL = 5, CC_VS = 6, CC_VC = 7,
    CC_HI = 8, CC_LS = 9, CC_GE = 10, CC_LT = 11,
    CC_GT = 12, CC_LE = 13, CC_AL = 14
};

/* Struct field offsets (checked statically where alignment matters) */
#define OFF_CPU_R(n)      ((uint32_t)(offsetof(m8_cpu, r) + (size_t)(n) * 4u))
#define OFF_CPU_XPSR      ((uint32_t)offsetof(m8_cpu, xpsr))
#define OFF_CPU_S(n)      ((uint32_t)(offsetof(m8_cpu, s) + (size_t)(n) * 4u))
#define OFF_CPU_FPSCR     ((uint32_t)offsetof(m8_cpu, fpscr))

#define OFF_ARCH_CONTROL    ((uint32_t)offsetof(m8_native_arch, control))
#define OFF_ARCH_PRIMASK    ((uint32_t)offsetof(m8_native_arch, primask))
#define OFF_ARCH_FAULTMASK  ((uint32_t)offsetof(m8_native_arch, faultmask))
#define OFF_ARCH_MSP        ((uint32_t)offsetof(m8_native_arch, msp))
#define OFF_ARCH_PSP        ((uint32_t)offsetof(m8_native_arch, psp))
#define OFF_ARCH_IPSR       ((uint32_t)offsetof(m8_native_arch, ipsr))
#define OFF_ARCH_ITSTATE    ((uint32_t)offsetof(m8_native_arch, itstate))
#define OFF_ARCH_EXCL_ADDR  ((uint32_t)offsetof(m8_native_arch, exclusive_address))
#define OFF_ARCH_EXCL_VALID ((uint32_t)offsetof(m8_native_arch, exclusive_valid))
#define OFF_ARCH_EXCL_VAL   ((uint32_t)offsetof(m8_native_arch, exclusive_value))

_Static_assert(offsetof(m8_cpu, s) + 32u * 4u <= 255u, "LDUR/STUR range for cpu->s");

typedef struct jit_mem_entry {
    uint64_t end_addr;
    uintptr_t host_bias;
} jit_mem_entry;

typedef struct jit_dispatch_slot {
    uint32_t pc;
    uint32_t pad;
    void *code;
} jit_dispatch_slot;

_Static_assert(sizeof(jit_mem_entry) == 16, "jit_mem_entry must be 16 bytes");
_Static_assert(sizeof(jit_dispatch_slot) == 16, "jit_dispatch_slot must be 16 bytes");

typedef int (*jit_enter_fn)(m8_jit *jit, m8_cpu *cpu, m8_native_arch *arch, void *code);

/* Unresolved direct-branch link slot (arena byte offsets). Layout at
 * patch_off: [nop, nop, br x28, br x28(miss_off)] -> patched to
 * [sub w17, w25, #n, tbnz w17, #31, miss_off, b target, br x28]. */
typedef struct jit_pending_link {
    uint32_t target_pc;
    uint32_t patch_off;
    uint32_t miss_off;
} jit_pending_link;

typedef struct jit_fault_entry {
    uint32_t fault_off; /* arena byte offset of faulting ldr/ldrb/ldrh */
    uint32_t bail_off;  /* arena byte offset of exact bail stub */
    uint32_t guest_pc;  /* guest Thumb PC for mmio_pcs learning */
} jit_fault_entry;

struct m8_jit {
    /* Fast-access pointers loaded in enter_trampoline */
    uintptr_t read_tbl_ptr;
    uintptr_t mem_base_ptr; /* read_tbl_ptr when fastmem off, fastmem_base when on */
    uintptr_t write_tbl_ptr;
    uintptr_t dispatch_tbl_ptr;
    void *enter_trampoline;
    void *chain_trampoline;
    void *exit_budget_trampoline;
    void *exit_fallback_trampoline;
    void *exit_miss_trampoline;
    void *hi_read_trampoline;
    void *nvic_write_trampoline;
    void *fpsr_sync_trampoline;
    uintptr_t dwt_host;
    uintptr_t nvic_iser_host;
    uintptr_t nvic_ispr_host;
    int32_t run_budget;
    uint32_t run_pad;
    uint64_t run_executed;

    uint8_t *arena;
    size_t arena_size;
    size_t code_used;
    size_t trampoline_end;
    size_t page_size;
    int wx_fallback;

    /* Fastmem sparse 4 GiB PROT_NONE arena state */
    uintptr_t fastmem_base;
    void *fastmem_res;
    size_t fastmem_res_size;
    int fastmem_active;
    volatile uint32_t pending_mmio_pc;
    jit_fault_entry *faults;
    uint32_t nfaults;
    jit_fault_entry tail_faults[M8_JIT_MAX_BAILS];
    uint32_t ntail_faults;
    uint32_t mmio_pcs[M8_JIT_MMIO_SLOTS];
    uint32_t nmmio_pcs;

    m8_firmware_profile profile;
    int has_profile;

    /* 4 KiB page bitmaps: ITCM (512 KiB = 128 pages), Flash (8 MiB = 2048 pages) */
    uint64_t itcm_pages[2];
    uint64_t flash_pages[32];
    uint8_t other_code_used;

    m8_jit_stats stats;

    jit_mem_entry read_tbl[M8_JIT_MEM_SLOTS];
    jit_mem_entry write_tbl[M8_JIT_MEM_SLOTS];
    jit_dispatch_slot dispatch_tbl[M8_JIT_DISPATCH_SLOTS];

    uint32_t npending;
    jit_pending_link pending_links[M8_JIT_MAX_PENDING];
};

#define OFF_JIT_RDTBL     ((uint32_t)offsetof(m8_jit, read_tbl_ptr))
#define OFF_JIT_MEMBASE   ((uint32_t)offsetof(m8_jit, mem_base_ptr))
#define OFF_JIT_WRTBL     ((uint32_t)offsetof(m8_jit, write_tbl_ptr))
#define OFF_JIT_DISPATCH  ((uint32_t)offsetof(m8_jit, dispatch_tbl_ptr))
#define OFF_JIT_CHAIN     ((uint32_t)offsetof(m8_jit, chain_trampoline))
#define OFF_JIT_EXIT_BUD  ((uint32_t)offsetof(m8_jit, exit_budget_trampoline))
#define OFF_JIT_EXIT_FB    ((uint32_t)offsetof(m8_jit, exit_fallback_trampoline))
#define OFF_JIT_EXIT_MISS  ((uint32_t)offsetof(m8_jit, exit_miss_trampoline))
#define OFF_JIT_HI_READ    ((uint32_t)offsetof(m8_jit, hi_read_trampoline))
#define OFF_JIT_NVIC_WRITE ((uint32_t)offsetof(m8_jit, nvic_write_trampoline))
#define OFF_JIT_FPSR_SYNC  ((uint32_t)offsetof(m8_jit, fpsr_sync_trampoline))
#define OFF_JIT_DWT        ((uint32_t)offsetof(m8_jit, dwt_host))
#define OFF_JIT_NVIC_ISER  ((uint32_t)offsetof(m8_jit, nvic_iser_host))
#define OFF_JIT_NVIC_ISPR  ((uint32_t)offsetof(m8_jit, nvic_ispr_host))
#define OFF_JIT_BUDGET     ((uint32_t)offsetof(m8_jit, run_budget))
#define OFF_JIT_EXECUTED  ((uint32_t)offsetof(m8_jit, run_executed))

/* --------------------------------------------------------------------------
 * Platform W^X & I-Cache helpers
 * -------------------------------------------------------------------------- */
#if defined(__linux__)
static size_t jit_align_down(size_t v, size_t a) { return v & ~(a - 1u); }
#endif
static size_t jit_align_up(size_t v, size_t a) { return (v + a - 1u) & ~(a - 1u); }

static void jit_write_begin(m8_jit *jit, size_t offset, size_t max_len) {
#if defined(__APPLE__)
    (void)jit; (void)offset; (void)max_len;
    pthread_jit_write_protect_np(0);
#elif defined(__linux__)
    if (jit->wx_fallback) {
        size_t s = jit_align_down(offset, jit->page_size);
        size_t e = jit_align_up(offset + max_len, jit->page_size);
        if (e > jit->arena_size) e = jit->arena_size;
        (void)mprotect(jit->arena + s, e - s, PROT_READ | PROT_WRITE);
    }
#endif
}

static void jit_write_end(m8_jit *jit, size_t offset, size_t written_len, size_t prot_len) {
    if (written_len > 0) {
#if defined(__APPLE__)
        sys_icache_invalidate(jit->arena + offset, written_len);
#elif defined(__linux__)
        __builtin___clear_cache((char *)(jit->arena + offset),
                                (char *)(jit->arena + offset + written_len));
#endif
    }
#if defined(__APPLE__)
    (void)jit; (void)prot_len;
    pthread_jit_write_protect_np(1);
#elif defined(__linux__)
    if (jit->wx_fallback) {
        size_t s = jit_align_down(offset, jit->page_size);
        size_t e = jit_align_up(offset + prot_len, jit->page_size);
        if (e > jit->arena_size) e = jit->arena_size;
        (void)mprotect(jit->arena + s, e - s, PROT_READ | PROT_EXEC);
    }
#endif
}

/* --------------------------------------------------------------------------
 * Memory translation tables & Hook PC exclusion
 * -------------------------------------------------------------------------- */
static void jit_fill_region(jit_mem_entry *tbl, const m8_region *r) {
    if (!r || !r->host || !r->size) return;
    if (r->base >= 0x80000000u) return;
    uint64_t r_start = r->base;
    uint64_t r_end = (uint64_t)r->base + (uint64_t)r->size;
    if (r_end > 0x80000000ULL) r_end = 0x80000000ULL;
    uintptr_t bias = (uintptr_t)r->host - (uintptr_t)r->base;

    /* Populate every 1 MiB chunk fully starting at or after r_start. */
    uint64_t first_chunk = (r_start + 0xfffffu) >> 20;
    uint64_t last_chunk = (r_end - 1u) >> 20;
    for (uint64_t c = first_chunk; c <= last_chunk && c < M8_JIT_MEM_SLOTS; c++) {
        tbl[c].end_addr = r_end;
        tbl[c].host_bias = bias;
    }
}

static int jit_fetch16(const m8_jit *jit, uint32_t pc, uint16_t *out) {
    if ((pc & 1u) || (pc & 0x80000000u)) return 0;
    const jit_mem_entry *e = &jit->read_tbl[pc >> 20];
    uint64_t end = (uint64_t)pc + 2u;
    if (end > e->end_addr) return 0;
    const uint8_t *p = (const uint8_t *)((uintptr_t)pc + e->host_bias);
    memcpy(out, p, 2);
    return 1;
}

int m8_jit_is_hook_pc(const m8_jit *jit, uint32_t pc) {
    if (!jit || !jit->has_profile) return 0;
    const m8_firmware_profile *p = &jit->profile;
    if (p->main_pc && pc >= p->main_pc && pc <= p->main_pc + 6u) return 1;
    if (p->wait_pc && pc >= p->wait_pc && pc <= p->wait_pc + 20u) return 1;
    if (p->delay_pc && pc >= p->delay_pc && pc <= p->delay_pc + 2u) return 1;
    if (p->sampling_poll_pc && pc >= p->sampling_poll_pc && pc <= p->sampling_poll_pc + 4u) return 1;
    if (p->local_tap_supported &&
        ((p->audio_producer_entry && pc == p->audio_producer_entry) ||
         (p->audio_producer_head && pc == p->audio_producer_head) ||
         (p->audio_producer_return && pc == p->audio_producer_return)))
        return 1;
    return 0;
}

static inline uint32_t jit_dispatch_hash(uint32_t pc) {
    return ((pc ^ (pc >> 15)) >> 1) & (M8_JIT_DISPATCH_SLOTS - 1u);
}

static void jit_mark_page(m8_jit *jit, uint32_t pc) {
    if (pc < 0x80000u) {
        uint32_t pg = pc >> 12;
        jit->itcm_pages[pg >> 6] |= UINT64_C(1) << (pg & 63u);
    } else if (pc >= 0x60000000u && pc < 0x60800000u) {
        uint32_t pg = (pc - 0x60000000u) >> 12;
        jit->flash_pages[pg >> 6] |= UINT64_C(1) << (pg & 63u);
    } else {
        jit->other_code_used = 1;
    }
}

static int jit_bitmap_hit(const uint64_t *bm, uint32_t first_pg, uint32_t last_pg) {
    uint32_t w0 = first_pg >> 6, w1 = last_pg >> 6;
    for (uint32_t w = w0; w <= w1; w++) {
        uint64_t mask = UINT64_MAX;
        if (w == w0) mask &= UINT64_MAX << (first_pg & 63u);
        if (w == w1) mask &= UINT64_MAX >> (63u - (last_pg & 63u));
        if (bm[w] & mask) return 1;
    }
    return 0;
}

/* --------------------------------------------------------------------------
 * Low-level ARM64 Emitter
 * -------------------------------------------------------------------------- */
typedef struct jit_buf {
    uint32_t *base;
    uint32_t *cur;
    uint32_t *end;
    int overflow;
} jit_buf;

static inline uint32_t buf_off(const jit_buf *b) {
    return (uint32_t)((uintptr_t)b->cur - (uintptr_t)b->base);
}

static inline void emit(jit_buf *b, uint32_t insn) {
    if (b->cur < b->end) *b->cur++ = insn;
    else b->overflow = 1;
}

static inline void patch_at(jit_buf *b, uint32_t byte_off, uint32_t insn) {
    if (byte_off + 4u <= (uint32_t)((uintptr_t)b->end - (uintptr_t)b->base)) {
        b->base[byte_off >> 2] = insn;
    }
}

/* Branch & patch helpers */
enum {
    PATCH_B = 0,
    PATCH_BCOND = 1,
    PATCH_CBZ = 2,
    PATCH_CBNZ = 3,
    PATCH_TBZ = 4,
    PATCH_TBNZ = 5
};

static inline uint32_t emit_b_placeholder(jit_buf *b) {
    uint32_t off = buf_off(b); emit(b, 0x14000000u); return off;
}
static inline void patch_b(jit_buf *b, uint32_t from_off, uint32_t to_off) {
    int32_t disp = (int32_t)(to_off - from_off) >> 2;
    patch_at(b, from_off, 0x14000000u | ((uint32_t)disp & 0x03ffffffu));
}
static inline uint32_t emit_bcond_placeholder(jit_buf *b, unsigned cc) {
    uint32_t off = buf_off(b); emit(b, 0x54000000u | (cc & 15u)); return off;
}
static inline void patch_bcond(jit_buf *b, uint32_t from_off, uint32_t to_off) {
    int32_t disp = (int32_t)(to_off - from_off) >> 2;
    uint32_t orig = b->base[from_off >> 2] & 0xff00001fu;
    patch_at(b, from_off, orig | (((uint32_t)disp & 0x7ffffu) << 5));
}
static inline uint32_t emit_cbz_placeholder(jit_buf *b, int sf, unsigned rt, int nz) {
    uint32_t off = buf_off(b);
    emit(b, ((uint32_t)sf << 31) | (nz ? 0x35000000u : 0x34000000u) | (rt & 31u));
    return off;
}
static inline uint32_t emit_tbz_placeholder(jit_buf *b, unsigned rt, unsigned bit, int nz) {
    uint32_t off = buf_off(b);
    uint32_t b5 = (bit >> 5) & 1u, b40 = bit & 31u;
    emit(b, (b5 << 31) | (nz ? 0x37000000u : 0x36000000u) | (b40 << 19) | (rt & 31u));
    return off;
}
static inline void patch_tbz(jit_buf *b, uint32_t from_off, uint32_t to_off) {
    int32_t disp = (int32_t)(to_off - from_off) >> 2;
    uint32_t orig = b->base[from_off >> 2] & 0xfff8001fu;
    patch_at(b, from_off, orig | (((uint32_t)disp & 0x3fffu) << 5));
}
static inline void patch_any(jit_buf *b, uint32_t from_off, uint32_t to_off, unsigned kind) {
    if (kind == PATCH_B) patch_b(b, from_off, to_off);
    else if (kind == PATCH_TBZ || kind == PATCH_TBNZ) patch_tbz(b, from_off, to_off);
    else patch_bcond(b, from_off, to_off);
}

/* Data-processing & moves */
static inline void e_movz(jit_buf *b, int sf, unsigned rd, uint16_t imm, unsigned hw) {
    emit(b, ((uint32_t)sf << 31) | 0x52800000u | (hw << 21) | ((uint32_t)imm << 5) | rd);
}
static inline void e_movk(jit_buf *b, int sf, unsigned rd, uint16_t imm, unsigned hw) {
    emit(b, ((uint32_t)sf << 31) | 0x72800000u | (hw << 21) | ((uint32_t)imm << 5) | rd);
}
static inline void e_movn(jit_buf *b, int sf, unsigned rd, uint16_t imm, unsigned hw) {
    emit(b, ((uint32_t)sf << 31) | 0x12800000u | (hw << 21) | ((uint32_t)imm << 5) | rd);
}
static inline void e_mov_imm32(jit_buf *b, unsigned rd, uint32_t imm) {
    uint16_t lo = (uint16_t)imm, hi = (uint16_t)(imm >> 16);
    if (hi == 0xffffu && lo != 0xffffu) {
        e_movn(b, 0, rd, (uint16_t)~lo, 0);
    } else {
        e_movz(b, 0, rd, lo, 0);
        if (hi) e_movk(b, 0, rd, hi, 1);
    }
}
static inline void e_mov_imm64(jit_buf *b, unsigned rd, uint64_t imm) {
    if (imm <= UINT32_MAX) { e_mov_imm32(b, rd, (uint32_t)imm); return; }
    int first = 1;
    for (unsigned hw = 0; hw < 4; hw++) {
        uint16_t part = (uint16_t)(imm >> (hw * 16));
        if (part || (first && hw == 3)) {
            if (first) { e_movz(b, 1, rd, part, hw); first = 0; }
            else e_movk(b, 1, rd, part, hw);
        }
    }
}
static inline void e_add_imm(jit_buf *b, int sf, int s, unsigned rd, unsigned rn, uint32_t imm12, int sh) {
    emit(b, ((uint32_t)sf << 31) | ((uint32_t)s << 29) | 0x11000000u |
         ((uint32_t)sh << 22) | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd);
}
static inline void e_sub_imm(jit_buf *b, int sf, int s, unsigned rd, unsigned rn, uint32_t imm12, int sh) {
    emit(b, ((uint32_t)sf << 31) | 0x40000000u | ((uint32_t)s << 29) | 0x11000000u |
         ((uint32_t)sh << 22) | ((imm12 & 0xfffu) << 10) | (rn << 5) | rd);
}
static inline void e_add_reg(jit_buf *b, int sf, int s, unsigned rd, unsigned rn, unsigned rm, unsigned shift, unsigned imm6) {
    emit(b, ((uint32_t)sf << 31) | ((uint32_t)s << 29) | 0x0b000000u |
         (shift << 22) | (rm << 16) | ((imm6 & 63u) << 10) | (rn << 5) | rd);
}
/* ADD Xd, Xn, Wm, UXTW (flagless) */
static inline void e_add_uxtw(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) {
    emit(b, 0x8b204000u | (rm << 16) | (rn << 5) | rd);
}
/* EOR Wd, Wn, #0x20000000 (32-bit logical imm: N=0, immr=3, imms=0; flagless) */
static inline void e_eor_imm_bit29(jit_buf *b, unsigned rd, unsigned rn) {
    emit(b, 0x52030000u | (rn << 5) | rd);
}
static inline void e_sub_reg(jit_buf *b, int sf, int s, unsigned rd, unsigned rn, unsigned rm, unsigned shift, unsigned imm6) {
    emit(b, ((uint32_t)sf << 31) | 0x40000000u | ((uint32_t)s << 29) | 0x0b000000u |
         (shift << 22) | (rm << 16) | ((imm6 & 63u) << 10) | (rn << 5) | rd);
}
static inline void e_adc(jit_buf *b, int s, unsigned rd, unsigned rn, unsigned rm) {
    emit(b, ((uint32_t)s << 29) | 0x1a000000u | (rm << 16) | (rn << 5) | rd);
}
static inline void e_sbc(jit_buf *b, int s, unsigned rd, unsigned rn, unsigned rm) {
    emit(b, 0x40000000u | ((uint32_t)s << 29) | 0x1a000000u | (rm << 16) | (rn << 5) | rd);
}
static inline void e_log_reg(jit_buf *b, int sf, unsigned opc, int n, unsigned rd, unsigned rn, unsigned rm, unsigned shift, unsigned imm6) {
    emit(b, ((uint32_t)sf << 31) | (opc << 29) | 0x0a000000u |
         (shift << 22) | ((uint32_t)n << 21) | (rm << 16) | ((imm6 & 63u) << 10) | (rn << 5) | rd);
}
static inline void e_mov_reg(jit_buf *b, int sf, unsigned rd, unsigned rm) {
    e_log_reg(b, sf, 1, 0, rd, REG_ZR, rm, 0, 0);
}
static inline void e_mvn_reg(jit_buf *b, int sf, unsigned rd, unsigned rm) {
    e_log_reg(b, sf, 1, 1, rd, REG_ZR, rm, 0, 0);
}
static inline void e_and_reg(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm) {
    e_log_reg(b, sf, 0, 0, rd, rn, rm, 0, 0);
}
static inline void e_orr_reg(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm) {
    e_log_reg(b, sf, 1, 0, rd, rn, rm, 0, 0);
}
static inline void e_eor_reg(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm) {
    e_log_reg(b, sf, 2, 0, rd, rn, rm, 0, 0);
}
static inline void e_bic_reg(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm) {
    e_log_reg(b, sf, 0, 1, rd, rn, rm, 0, 0);
}
static inline void e_orn_reg(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm) {
    e_log_reg(b, sf, 1, 1, rd, rn, rm, 0, 0);
}
static inline void e_ands_zr(jit_buf *b, unsigned rn) {
    e_log_reg(b, 0, 3, 0, REG_ZR, rn, rn, 0, 0);
}
static inline void e_cmp_reg(jit_buf *b, unsigned rn, unsigned rm) {
    e_sub_reg(b, 0, 1, REG_ZR, rn, rm, 0, 0);
}
static inline void e_cmp_imm(jit_buf *b, unsigned rn, uint32_t imm12) {
    e_sub_imm(b, 0, 1, REG_ZR, rn, imm12, 0);
}

/* Bitfields & shifts */
static inline void e_sbfm(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    emit(b, ((uint32_t)sf << 31) | 0x13000000u | ((uint32_t)sf << 22) | (immr << 16) | (imms << 10) | (rn << 5) | rd);
}
static inline void e_bfm(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    emit(b, ((uint32_t)sf << 31) | 0x33000000u | ((uint32_t)sf << 22) | (immr << 16) | (imms << 10) | (rn << 5) | rd);
}
static inline void e_ubfm(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned immr, unsigned imms) {
    emit(b, ((uint32_t)sf << 31) | 0x53000000u | ((uint32_t)sf << 22) | (immr << 16) | (imms << 10) | (rn << 5) | rd);
}
static inline void e_lsl_imm(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned amt) {
    unsigned bits = sf ? 64u : 32u;
    e_ubfm(b, sf, rd, rn, (bits - amt) & (bits - 1u), bits - 1u - amt);
}
static inline void e_lsr_imm(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned amt) {
    e_ubfm(b, sf, rd, rn, amt, sf ? 63u : 31u);
}
static inline void e_asr_imm(jit_buf *b, unsigned rd, unsigned rn, unsigned amt) {
    e_sbfm(b, 0, rd, rn, amt, 31u);
}
static inline void e_ror_imm(jit_buf *b, unsigned rd, unsigned rn, unsigned amt) {
    emit(b, 0x13800000u | (rn << 16) | ((amt & 31u) << 10) | (rn << 5) | rd);
}
static inline void e_bfi(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
    unsigned bits = sf ? 64u : 32u;
    e_bfm(b, sf, rd, rn, (bits - lsb) & (bits - 1u), width - 1u);
}
static inline void e_bfc(jit_buf *b, unsigned rd, unsigned lsb, unsigned width) {
    e_bfm(b, 0, rd, REG_ZR, (32u - lsb) & 31u, width - 1u);
}
static inline void e_sxtb(jit_buf *b, unsigned rd, unsigned rn) { e_sbfm(b, 0, rd, rn, 0, 7); }
static inline void e_sxth(jit_buf *b, unsigned rd, unsigned rn) { e_sbfm(b, 0, rd, rn, 0, 15); }
static inline void e_sxtw(jit_buf *b, unsigned rd, unsigned rn) { e_sbfm(b, 1, rd, rn, 0, 31); }
static inline void e_uxtb(jit_buf *b, unsigned rd, unsigned rn) { e_ubfm(b, 0, rd, rn, 0, 7); }
static inline void e_uxth(jit_buf *b, unsigned rd, unsigned rn) { e_ubfm(b, 0, rd, rn, 0, 15); }
static inline void e_ubfx(jit_buf *b, unsigned rd, unsigned rn, unsigned lsb, unsigned w) { e_ubfm(b, 0, rd, rn, lsb, lsb + w - 1u); }
static inline void e_sbfx(jit_buf *b, unsigned rd, unsigned rn, unsigned lsb, unsigned w) { e_sbfm(b, 0, rd, rn, lsb, lsb + w - 1u); }

static inline void e_lslv(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) { emit(b, 0x1ac02000u | (rm << 16) | (rn << 5) | rd); }
static inline void e_lsrv(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) { emit(b, 0x1ac02400u | (rm << 16) | (rn << 5) | rd); }
static inline void e_asrv(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) { emit(b, 0x1ac02800u | (rm << 16) | (rn << 5) | rd); }
static inline void e_rorv(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) { emit(b, 0x1ac02c00u | (rm << 16) | (rn << 5) | rd); }
static inline void e_udiv(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) { emit(b, 0x1ac00800u | (rm << 16) | (rn << 5) | rd); }
static inline void e_sdiv(jit_buf *b, unsigned rd, unsigned rn, unsigned rm) { emit(b, 0x1ac00c00u | (rm << 16) | (rn << 5) | rd); }

static inline void e_rbit(jit_buf *b, unsigned rd, unsigned rn) { emit(b, 0x5ac00000u | (rn << 5) | rd); }
static inline void e_rev16(jit_buf *b, unsigned rd, unsigned rn) { emit(b, 0x5ac00400u | (rn << 5) | rd); }
static inline void e_rev32(jit_buf *b, unsigned rd, unsigned rn) { emit(b, 0x5ac00800u | (rn << 5) | rd); }
static inline void e_clz(jit_buf *b, unsigned rd, unsigned rn) { emit(b, 0x5ac01000u | (rn << 5) | rd); }

/* Multiplies */
static inline void e_madd(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    emit(b, ((uint32_t)sf << 31) | 0x1b000000u | (rm << 16) | (ra << 10) | (rn << 5) | rd);
}
static inline void e_msub(jit_buf *b, int sf, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    emit(b, ((uint32_t)sf << 31) | 0x1b008000u | (rm << 16) | (ra << 10) | (rn << 5) | rd);
}
static inline void e_smaddl(jit_buf *b, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    emit(b, 0x9b200000u | (rm << 16) | (ra << 10) | (rn << 5) | rd);
}
static inline void e_umaddl(jit_buf *b, unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
    emit(b, 0x9ba00000u | (rm << 16) | (ra << 10) | (rn << 5) | rd);
}

/* System registers */
static inline void e_mrs_nzcv(jit_buf *b, unsigned rt) { emit(b, 0xd53b4200u | rt); }
static inline void e_msr_nzcv(jit_buf *b, unsigned rt) { emit(b, 0xd51b4200u | rt); }
static inline void e_mrs_fpcr(jit_buf *b, unsigned rt) { emit(b, 0xd53b4400u | rt); }
static inline void e_msr_fpcr(jit_buf *b, unsigned rt) { emit(b, 0xd51b4400u | rt); }
static inline void e_mrs_fpsr(jit_buf *b, unsigned rt) { emit(b, 0xd53b4420u | rt); }
static inline void e_msr_fpsr(jit_buf *b, unsigned rt) { emit(b, 0xd51b4420u | rt); }

/* Indirect branch / ret */
static inline void e_br(jit_buf *b, unsigned rn) { emit(b, 0xd61f0000u | (rn << 5)); }
static inline void e_blr(jit_buf *b, unsigned rn) { emit(b, 0xd63f0000u | (rn << 5)); }
static inline void e_ret(jit_buf *b) { emit(b, 0xd65f03c0u); }

/* Loads / Stores (unsigned scaled offset) */
static inline void e_ldr_uimm(jit_buf *b, unsigned size_log2, unsigned rt, unsigned rn, uint32_t byte_off) {
    emit(b, (size_log2 << 30) | 0x39400000u | (((byte_off >> size_log2) & 0xfffu) << 10) | (rn << 5) | rt);
}
static inline void e_str_uimm(jit_buf *b, unsigned size_log2, unsigned rt, unsigned rn, uint32_t byte_off) {
    emit(b, (size_log2 << 30) | 0x39000000u | (((byte_off >> size_log2) & 0xfffu) << 10) | (rn << 5) | rt);
}
static inline void e_ldrs32_uimm(jit_buf *b, unsigned size_log2, unsigned rt, unsigned rn, uint32_t byte_off) {
    /* size_log2: 0=LDRSB, 1=LDRSH */
    emit(b, (size_log2 << 30) | 0x39c00000u | (((byte_off >> size_log2) & 0xfffu) << 10) | (rn << 5) | rt);
}
static inline void e_ldp64(jit_buf *b, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_off) {
    emit(b, 0xa9400000u | (((uint32_t)(byte_off >> 3) & 0x7fu) << 15) | (rt2 << 10) | (rn << 5) | rt);
}
static inline void e_stp64(jit_buf *b, unsigned rt, unsigned rt2, unsigned rn, int32_t byte_off) {
    emit(b, 0xa9000000u | (((uint32_t)(byte_off >> 3) & 0x7fu) << 15) | (rt2 << 10) | (rn << 5) | rt);
}

/* Floating-point scalar (type: 0=S, 1=D) */
static inline void e_ldr_s_uimm(jit_buf *b, unsigned sd, unsigned rn, uint32_t byte_off) {
    emit(b, 0xbd400000u | (((byte_off >> 2) & 0xfffu) << 10) | (rn << 5) | sd);
}
static inline void e_str_s_uimm(jit_buf *b, unsigned sd, unsigned rn, uint32_t byte_off) {
    emit(b, 0xbd000000u | (((byte_off >> 2) & 0xfffu) << 10) | (rn << 5) | sd);
}
static inline void e_ldur_d(jit_buf *b, unsigned dd, unsigned rn, int32_t byte_off) {
    emit(b, 0xfc400000u | (((uint32_t)byte_off & 0x1ffu) << 12) | (rn << 5) | dd);
}
static inline void e_stur_d(jit_buf *b, unsigned dd, unsigned rn, int32_t byte_off) {
    emit(b, 0xfc000000u | (((uint32_t)byte_off & 0x1ffu) << 12) | (rn << 5) | dd);
}
static inline void e_fp_load(jit_buf *b, int dp, unsigned dst, unsigned rn, uint32_t off) {
    if (dp) e_ldur_d(b, dst, rn, (int32_t)off);
    else e_ldr_s_uimm(b, dst, rn, off);
}
static inline void e_fp_store(jit_buf *b, int dp, unsigned src, unsigned rn, uint32_t off) {
    if (dp) e_stur_d(b, src, rn, (int32_t)off);
    else e_str_s_uimm(b, src, rn, off);
}
static inline void e_fmov_d_x(jit_buf *b, unsigned dd, unsigned xn) { emit(b, 0x9e670000u | (xn << 5) | dd); }
static inline void e_fmov_w_s(jit_buf *b, unsigned wd, unsigned sn) { emit(b, 0x1e260000u | (sn << 5) | wd); }
static inline void e_fmov_s_w(jit_buf *b, unsigned sd, unsigned wn) { emit(b, 0x1e270000u | (wn << 5) | sd); }
static inline void e_fmov_reg(jit_buf *b, int dp, unsigned d, unsigned n) { emit(b, 0x1e204000u | ((uint32_t)dp << 22) | (n << 5) | d); }
static inline void e_fadd(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e202800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fsub(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e203800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fmul(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e200800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fdiv(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e201800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fnmul(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e208800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fmaxnm(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e206800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fminnm(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m) { emit(b, 0x1e207800u | ((uint32_t)dp << 22) | (m << 16) | (n << 5) | d); }
static inline void e_fabs(jit_buf *b, int dp, unsigned d, unsigned n) { emit(b, 0x1e20c000u | ((uint32_t)dp << 22) | (n << 5) | d); }
static inline void e_fneg(jit_buf *b, int dp, unsigned d, unsigned n) { emit(b, 0x1e214000u | ((uint32_t)dp << 22) | (n << 5) | d); }
static inline void e_fsqrt(jit_buf *b, int dp, unsigned d, unsigned n) { emit(b, 0x1e21c000u | ((uint32_t)dp << 22) | (n << 5) | d); }
static inline void e_fmadd(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m, unsigned a) { emit(b, 0x1f000000u | ((uint32_t)dp << 22) | (m << 16) | (a << 10) | (n << 5) | d); }
static inline void e_fmsub(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m, unsigned a) { emit(b, 0x1f008000u | ((uint32_t)dp << 22) | (m << 16) | (a << 10) | (n << 5) | d); }
static inline void e_fnmadd(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m, unsigned a) { emit(b, 0x1f200000u | ((uint32_t)dp << 22) | (m << 16) | (a << 10) | (n << 5) | d); }
static inline void e_fnmsub(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m, unsigned a) { emit(b, 0x1f208000u | ((uint32_t)dp << 22) | (m << 16) | (a << 10) | (n << 5) | d); }
static inline void e_fcmp(jit_buf *b, int dp, unsigned n, unsigned m, int zero, int exc) {
    emit(b, 0x1e202000u | ((uint32_t)dp << 22) | (zero ? 0u : (m << 16)) | (n << 5) | (exc ? 0x10u : 0u) | (zero ? 0x08u : 0u));
}
static inline void e_fcsel(jit_buf *b, int dp, unsigned d, unsigned n, unsigned m, unsigned cond) {
    emit(b, 0x1e200c00u | ((uint32_t)dp << 22) | (m << 16) | (cond << 12) | (n << 5) | d);
}
static inline void e_fcvt_s_d(jit_buf *b, unsigned sd, unsigned dn) { emit(b, 0x1e624000u | (dn << 5) | sd); }
static inline void e_fcvt_d_s(jit_buf *b, unsigned dd, unsigned sn) { emit(b, 0x1e22c000u | (sn << 5) | dd); }
static inline void e_scvtf(jit_buf *b, int dp, unsigned d, unsigned wn) { emit(b, 0x1e220000u | ((uint32_t)dp << 22) | (wn << 5) | d); }
static inline void e_ucvtf(jit_buf *b, int dp, unsigned d, unsigned wn) { emit(b, 0x1e230000u | ((uint32_t)dp << 22) | (wn << 5) | d); }
static inline void e_fcvtzs(jit_buf *b, int dp, unsigned wd, unsigned n) { emit(b, 0x1e380000u | ((uint32_t)dp << 22) | (n << 5) | wd); }
static inline void e_fcvtzu(jit_buf *b, int dp, unsigned wd, unsigned n) { emit(b, 0x1e390000u | ((uint32_t)dp << 22) | (n << 5) | wd); }
/* Fixed-point conversions (1 <= fbits <= 32, round toward zero for FCVTZ*). */
static inline void e_scvtf_fix(jit_buf *b, int dp, unsigned d, unsigned wn, unsigned fbits) {
    emit(b, 0x1e020000u | ((uint32_t)dp << 22) | (((64u - fbits) & 63u) << 10) | (wn << 5) | d);
}
static inline void e_ucvtf_fix(jit_buf *b, int dp, unsigned d, unsigned wn, unsigned fbits) {
    emit(b, 0x1e030000u | ((uint32_t)dp << 22) | (((64u - fbits) & 63u) << 10) | (wn << 5) | d);
}
static inline void e_fcvtzs_fix(jit_buf *b, int dp, unsigned wd, unsigned n, unsigned fbits) {
    emit(b, 0x1e180000u | ((uint32_t)dp << 22) | (((64u - fbits) & 63u) << 10) | (n << 5) | wd);
}
static inline void e_fcvtzu_fix(jit_buf *b, int dp, unsigned wd, unsigned n, unsigned fbits) {
    emit(b, 0x1e190000u | ((uint32_t)dp << 22) | (((64u - fbits) & 63u) << 10) | (n << 5) | wd);
}
static inline void e_fcvt_rmode(jit_buf *b, int dp, unsigned rmode, int uns, unsigned wd, unsigned n) {
    /* rmode: 0=N, 1=P, 2=M, 3=Z, 4=A */
    uint32_t rm_opc = (rmode == 4u) ? (4u << 16) : (rmode << 19);
    uint32_t base = 0x1e200000u | ((uint32_t)dp << 22) | rm_opc | ((uint32_t)uns << 16);
    emit(b, base | (n << 5) | wd);
}
static inline void e_frint(jit_buf *b, int dp, unsigned rmode, unsigned d, unsigned n) {
    /* rmode: 0=N, 1=P, 2=M, 3=Z, 4=A, 6=X, 7=I */
    emit(b, 0x1e244000u | ((uint32_t)dp << 22) | (rmode << 15) | (n << 5) | d);
}

/* Emit flag-preserving FPSR -> cpu->fpscr sync body (respects FZ: UFC clears IXC).
 * Expects w16 = cpu->fpscr. Clobbers x15, x16, x17. Does NOT touch NZCV. */
static void emit_fpsr_sync_body(jit_buf *b) {
    e_mrs_fpsr(b, REG_X15);
    /* and w15, w15, #0x9f */
    e_ubfx(b, REG_X15, REG_X15, 0, 8);
    e_mov_imm32(b, REG_X17, 0x9fu);
    e_and_reg(b, 0, REG_X15, REG_X15, REG_X17);
    uint32_t no_fz = emit_tbz_placeholder(b, REG_X16, 24, 0);
    uint32_t no_uf = emit_tbz_placeholder(b, REG_X15, 3, 0);
    e_bfc(b, REG_X15, 4, 1); /* clear IXC when FZ && UFC */
    uint32_t after_fz = buf_off(b);
    patch_tbz(b, no_fz, after_fz);
    patch_tbz(b, no_uf, after_fz);
    e_orr_reg(b, 0, REG_X16, REG_X16, REG_X15);
    e_str_uimm(b, 2, REG_X16, REG_CPU, OFF_CPU_FPSCR);
    e_msr_fpsr(b, REG_ZR);
}

static void emit_fpsr_sync(jit_buf *b, int always) {
    e_ldr_uimm(b, 2, REG_X16, REG_CPU, OFF_CPU_FPSCR);
    if (always) {
        emit_fpsr_sync_body(b);
        return;
    }
    /* If IXC (bit 4) is already sticky in cpu->fpscr, defer to exit epilogue. */
    uint32_t skip_off = emit_tbz_placeholder(b, REG_X16, 4, 1);
    e_ldr_uimm(b, 3, REG_X17, REG_JIT, OFF_JIT_FPSR_SYNC);
    e_blr(b, REG_X17);
    patch_tbz(b, skip_off, buf_off(b));
}

/* Save guest r13 into arch->msp or arch->psp. Clobbers x15. Does NOT touch NZCV. */
static void emit_sync_sp(jit_buf *b) {
    e_ldr_uimm(b, 2, REG_X15, REG_ARCH, OFF_ARCH_IPSR);
    uint32_t p1 = emit_cbz_placeholder(b, 0, REG_X15, 1);
    e_ldr_uimm(b, 2, REG_X15, REG_ARCH, OFF_ARCH_CONTROL);
    uint32_t p2 = emit_tbz_placeholder(b, REG_X15, 1, 0);
    e_str_uimm(b, 2, 13, REG_ARCH, OFF_ARCH_PSP);
    uint32_t p3 = emit_b_placeholder(b);
    uint32_t msp_off = buf_off(b);
    patch_bcond(b, p1, msp_off);
    patch_tbz(b, p2, msp_off);
    e_str_uimm(b, 2, 13, REG_ARCH, OFF_ARCH_MSP);
    patch_b(b, p3, buf_off(b));
}

/* --------------------------------------------------------------------------
 * Trampolines (built once at arena offset 0)
 * -------------------------------------------------------------------------- */
static int jit_build_trampolines(m8_jit *jit) {
    jit_buf b = {
        .base = (uint32_t *)jit->arena,
        .cur = (uint32_t *)jit->arena,
        .end = (uint32_t *)(jit->arena + 4096u),
        .overflow = 0
    };

    jit_write_begin(jit, 0, 4096u);

    /* enter_trampoline(x0=jit, x1=cpu, x2=arch, x3=code) */
    jit->enter_trampoline = b.cur;
    e_sub_imm(&b, 1, 0, REG_SP, REG_SP, 112, 0);
    e_stp64(&b, 19, 20, REG_SP, 0);
    e_stp64(&b, 21, 22, REG_SP, 16);
    e_stp64(&b, 23, 24, REG_SP, 32);
    e_stp64(&b, 25, 26, REG_SP, 48);
    e_stp64(&b, 27, 28, REG_SP, 64);
    e_stp64(&b, 29, 30, REG_SP, 80);

    /* Save host FPCR/FPSR and configure guest RMode/FZ/DN (bits 25:22). */
    e_mrs_fpcr(&b, REG_X16);
    e_mrs_fpsr(&b, REG_X17);
    e_stp64(&b, REG_X16, REG_X17, REG_SP, 96);

    e_mov_reg(&b, 1, REG_JIT, 0);
    e_mov_reg(&b, 1, REG_CPU, 1);
    e_mov_reg(&b, 1, REG_ARCH, 2);
    e_mov_reg(&b, 1, REG_X15, 3); /* block entry */

    e_ldr_uimm(&b, 2, REG_X17, REG_CPU, OFF_CPU_FPSCR);
    e_bfc(&b, REG_X16, 22, 4);
    e_ubfx(&b, REG_X17, REG_X17, 22, 4);
    e_bfi(&b, 1, REG_X16, REG_X17, 22, 4);
    e_msr_fpcr(&b, REG_X16);
    e_msr_fpsr(&b, REG_ZR);

    /* Load runtime table pointers & counters */
    e_ldr_uimm(&b, 3, REG_RDTBL, REG_JIT, OFF_JIT_MEMBASE);
    e_ldr_uimm(&b, 3, REG_WRTBL, REG_JIT, OFF_JIT_WRTBL);
    e_ldr_uimm(&b, 3, REG_DISPATCH, REG_JIT, OFF_JIT_DISPATCH);
    e_ldr_uimm(&b, 3, REG_CHAIN, REG_JIT, OFF_JIT_CHAIN);
    e_ldr_uimm(&b, 2, REG_BUDGET, REG_JIT, OFF_JIT_BUDGET);
    e_ldr_uimm(&b, 3, REG_EXEC, REG_JIT, OFF_JIT_EXECUTED);

    /* Load guest xpsr -> live host NZCV + x24 (low 28 bits) */
    e_ldr_uimm(&b, 2, REG_XPSR, REG_CPU, OFF_CPU_XPSR);
    e_msr_nzcv(&b, REG_XPSR);
    e_bfc(&b, REG_XPSR, 28, 4);

    /* Load guest r0..r14 */
    for (unsigned r = 0; r < 15; r++) {
        e_ldr_uimm(&b, 2, r, REG_CPU, OFF_CPU_R(r));
    }
    e_br(&b, REG_X15);

    /* Common exit epilogue: w17 = exit code, w15 = exit PC */
    uint32_t exit_common = buf_off(&b);
    for (unsigned r = 0; r < 15; r++) {
        e_str_uimm(&b, 2, r, REG_CPU, OFF_CPU_R(r));
    }
    e_str_uimm(&b, 2, REG_X15, REG_CPU, OFF_CPU_R(15));
    emit_sync_sp(&b);

    /* Pack xpsr = (NZCV & 0xf0000000) | (w24 & 0x0fffffff) */
    e_mrs_nzcv(&b, REG_X16);
    e_ubfx(&b, REG_X16, REG_X16, 28, 4);
    e_bfi(&b, 0, REG_XPSR, REG_X16, 28, 4);
    e_str_uimm(&b, 2, REG_XPSR, REG_CPU, OFF_CPU_XPSR);

    /* Sync FPSR -> cpu->fpscr and restore host FPCR/FPSR */
    /* Save w17 in x14? No, emit_fpsr_sync uses x15, x16, x17! Stash w17 in jit->run_pad! */
    e_str_uimm(&b, 2, REG_X17, REG_JIT, (uint32_t)offsetof(m8_jit, run_pad));
    emit_fpsr_sync(&b, 1);
    e_ldr_uimm(&b, 2, 0, REG_JIT, (uint32_t)offsetof(m8_jit, run_pad));
    e_ldp64(&b, REG_X16, REG_X17, REG_SP, 96);
    e_msr_fpcr(&b, REG_X16);
    e_msr_fpsr(&b, REG_X17);

    /* Store updated budget & executed count */
    e_str_uimm(&b, 2, REG_BUDGET, REG_JIT, OFF_JIT_BUDGET);
    e_str_uimm(&b, 3, REG_EXEC, REG_JIT, OFF_JIT_EXECUTED);

    e_ldp64(&b, 19, 20, REG_SP, 0);
    e_ldp64(&b, 21, 22, REG_SP, 16);
    e_ldp64(&b, 23, 24, REG_SP, 32);
    e_ldp64(&b, 25, 26, REG_SP, 48);
    e_ldp64(&b, 27, 28, REG_SP, 64);
    e_ldp64(&b, 29, 30, REG_SP, 80);
    e_add_imm(&b, 1, 0, REG_SP, REG_SP, 112, 0);
    e_ret(&b);

    /* exit_budget_trampoline */
    jit->exit_budget_trampoline = b.cur;
    e_mov_imm32(&b, REG_X17, M8_JIT_EXIT_BUDGET);
    uint32_t pb = emit_b_placeholder(&b);
    patch_b(&b, pb, exit_common);

    /* exit_fallback_trampoline */
    jit->exit_fallback_trampoline = b.cur;
    e_mov_imm32(&b, REG_X17, M8_JIT_EXIT_FALLBACK);
    uint32_t pf = emit_b_placeholder(&b);
    patch_b(&b, pf, exit_common);

    /* exit_miss_trampoline */
    jit->exit_miss_trampoline = b.cur;
    e_mov_imm32(&b, REG_X17, M8_JIT_EXIT_INTERNAL_MISS);
    uint32_t pm = emit_b_placeholder(&b);
    patch_b(&b, pm, exit_common);

    /* chain_trampoline: w15 = target PC (Thumb bit already cleared).
     * Never clobbers NZCV! */
    jit->chain_trampoline = b.cur;
    /* if (w25 <= 0) goto exit_budget */
    uint32_t p_bud1 = emit_tbz_placeholder(&b, REG_BUDGET, 31, 1);
    uint32_t p_bud2 = emit_cbz_placeholder(&b, 0, REG_BUDGET, 0);
    /* if (w15 >= 0xf0000000u) goto exit_budget  <=>  (~w15 >> 28) == 0 */
    e_mvn_reg(&b, 0, REG_X16, REG_X15);
    e_lsr_imm(&b, 0, REG_X16, REG_X16, 28);
    uint32_t p_exc = emit_cbz_placeholder(&b, 0, REG_X16, 0);
    /* if (w15 & 1) goto exit_fallback */
    uint32_t p_odd = emit_tbz_placeholder(&b, REG_X15, 0, 1);

    /* hash = ((w15 ^ (w15 >> 15)) >> 1) & 0xffff */
    e_log_reg(&b, 0, 2, 0, REG_X16, REG_X15, REG_X15, 1, 15);
    e_ubfx(&b, REG_X16, REG_X16, 1, 16);
    e_add_reg(&b, 1, 0, REG_X16, REG_DISPATCH, REG_X16, 0, 4);
    e_ldr_uimm(&b, 2, REG_X17, REG_X16, 0);          /* slot->pc */
    e_eor_reg(&b, 0, REG_X17, REG_X17, REG_X15);
    uint32_t p_miss1 = emit_cbz_placeholder(&b, 0, REG_X17, 1);
    /* Only chain if remaining budget >= slot->pad (preserves exact budget!) */
    e_ldr_uimm(&b, 2, REG_X17, REG_X16, 4);          /* slot->pad (insn_count) */
    e_sub_reg(&b, 0, 0, REG_X17, REG_BUDGET, REG_X17, 0, 0);
    uint32_t p_low_bud = emit_tbz_placeholder(&b, REG_X17, 31, 1);
    e_ldr_uimm(&b, 3, REG_X16, REG_X16, 8);          /* slot->code */
    uint32_t p_miss2 = emit_cbz_placeholder(&b, 1, REG_X16, 0);
    e_br(&b, REG_X16);

    uint32_t bud_off = buf_off(&b);
    patch_tbz(&b, p_bud1, bud_off);
    patch_bcond(&b, p_bud2, bud_off);
    patch_bcond(&b, p_exc, bud_off);
    e_mov_imm32(&b, REG_X17, M8_JIT_EXIT_BUDGET);
    uint32_t pb2 = emit_b_placeholder(&b);
    patch_b(&b, pb2, exit_common);

    uint32_t odd_off = buf_off(&b);
    patch_tbz(&b, p_odd, odd_off);
    e_mov_imm32(&b, REG_X17, M8_JIT_EXIT_FALLBACK);
    uint32_t pf2 = emit_b_placeholder(&b);
    patch_b(&b, pf2, exit_common);

    uint32_t miss_off = buf_off(&b);
    patch_tbz(&b, p_low_bud, miss_off);
    patch_bcond(&b, p_miss1, miss_off);
    patch_bcond(&b, p_miss2, miss_off);
    e_mov_imm32(&b, REG_X17, M8_JIT_EXIT_INTERNAL_MISS);
    uint32_t pm2 = emit_b_placeholder(&b);
    patch_b(&b, pm2, exit_common);

    /* hi_read_trampoline: w15 = guest addr (>= 0x80000000, zero-ext in x15), w16 = span (1/2/4).
     * Resolves DWT (0xe0001000..0xe0001fff) and NVIC ISER (0xe000e100..0xe000e11c, aligned 4B).
     * Output: x15 = host pointer, or 0 if unhandled. Preserves NZCV and x0..x14. */
    jit->hi_read_trampoline = b.cur;
    e_mov_imm32(&b, REG_X17, 0xe0001000u);
    e_sub_reg(&b, 1, 0, REG_X17, REG_X15, REG_X17, 0, 0);
    uint32_t hr_fail1 = emit_tbz_placeholder(&b, REG_X17, 63, 1);
    e_add_reg(&b, 1, 0, REG_X17, REG_X17, REG_X16, 0, 0);
    e_sub_imm(&b, 1, 0, REG_X17, REG_X17, 1u, 1);
    e_sub_imm(&b, 1, 0, REG_X17, REG_X17, 1u, 0);
    uint32_t hr_try_nvic = emit_tbz_placeholder(&b, REG_X17, 63, 0);
    e_ldr_uimm(&b, 3, REG_X17, REG_JIT, OFF_JIT_DWT);
    uint32_t hr_fail2 = emit_cbz_placeholder(&b, 1, REG_X17, 0);
    e_ubfx(&b, REG_X15, REG_X15, 0, 12);
    e_add_reg(&b, 1, 0, REG_X15, REG_X17, REG_X15, 0, 0);
    e_ret(&b);

    uint32_t hr_nvic_off = buf_off(&b);
    patch_tbz(&b, hr_try_nvic, hr_nvic_off);
    e_sub_imm(&b, 0, 0, REG_X17, REG_X16, 4u, 0);
    uint32_t hr_fail3 = emit_cbz_placeholder(&b, 0, REG_X17, 1);
    e_mov_imm32(&b, REG_X17, 0xe000e100u);
    e_sub_reg(&b, 1, 0, REG_X17, REG_X15, REG_X17, 0, 0);
    uint32_t hr_fail4 = emit_tbz_placeholder(&b, REG_X17, 63, 1);
    uint32_t hr_fail5 = emit_tbz_placeholder(&b, REG_X17, 0, 1);
    uint32_t hr_fail6 = emit_tbz_placeholder(&b, REG_X17, 1, 1);
    e_sub_imm(&b, 1, 0, REG_X16, REG_X17, 32u, 0);
    uint32_t hr_fail7 = emit_tbz_placeholder(&b, REG_X16, 63, 0);
    e_ldr_uimm(&b, 3, REG_X16, REG_JIT, OFF_JIT_NVIC_ISER);
    uint32_t hr_fail8 = emit_cbz_placeholder(&b, 1, REG_X16, 0);
    e_add_reg(&b, 1, 0, REG_X15, REG_X16, REG_X17, 0, 0);
    e_ret(&b);

    uint32_t hr_fail_off = buf_off(&b);
    patch_tbz(&b, hr_fail1, hr_fail_off);
    patch_bcond(&b, hr_fail2, hr_fail_off);
    patch_bcond(&b, hr_fail3, hr_fail_off);
    patch_tbz(&b, hr_fail4, hr_fail_off);
    patch_tbz(&b, hr_fail5, hr_fail_off);
    patch_tbz(&b, hr_fail6, hr_fail_off);
    patch_tbz(&b, hr_fail7, hr_fail_off);
    patch_bcond(&b, hr_fail8, hr_fail_off);
    e_movz(&b, 1, REG_X15, 0, 0);
    e_ret(&b);

    /* nvic_write_trampoline: w15 = guest addr (>= 0x80000000, zero-ext in x15), w16 = value.
     * Handles aligned 32-bit writes to NVIC ISER (when (ispr[bank] & val) == 0) and ICER.
     * Output: w17 = 1 if handled, 0 if unhandled. Preserves NZCV and x0..x14. */
    jit->nvic_write_trampoline = b.cur;
    uint32_t nw_fail1 = emit_tbz_placeholder(&b, REG_X15, 0, 1);
    uint32_t nw_fail2 = emit_tbz_placeholder(&b, REG_X15, 1, 1);
    e_mov_imm32(&b, REG_X17, 0xe000e100u);
    e_sub_reg(&b, 1, 0, REG_X17, REG_X15, REG_X17, 0, 0);
    uint32_t nw_fail3 = emit_tbz_placeholder(&b, REG_X17, 63, 1);
    uint32_t nw_try_icer = emit_tbz_placeholder(&b, REG_X17, 7, 1);

    e_sub_imm(&b, 1, 0, REG_X15, REG_X17, 32u, 0);
    uint32_t nw_fail4 = emit_tbz_placeholder(&b, REG_X15, 63, 0);
    e_ldr_uimm(&b, 3, REG_X15, REG_JIT, OFF_JIT_NVIC_ISPR);
    uint32_t nw_fail5 = emit_cbz_placeholder(&b, 1, REG_X15, 0);
    e_add_reg(&b, 1, 0, REG_X15, REG_X15, REG_X17, 0, 0);
    e_ldr_uimm(&b, 2, REG_X15, REG_X15, 0);
    e_and_reg(&b, 0, REG_X15, REG_X15, REG_X16);
    uint32_t nw_fail6 = emit_cbz_placeholder(&b, 0, REG_X15, 1);
    e_ldr_uimm(&b, 3, REG_X15, REG_JIT, OFF_JIT_NVIC_ISER);
    uint32_t nw_fail7 = emit_cbz_placeholder(&b, 1, REG_X15, 0);
    e_add_reg(&b, 1, 0, REG_X15, REG_X15, REG_X17, 0, 0);
    e_ldr_uimm(&b, 2, REG_X17, REG_X15, 0);
    e_orr_reg(&b, 0, REG_X17, REG_X17, REG_X16);
    e_str_uimm(&b, 2, REG_X17, REG_X15, 0);
    e_movz(&b, 0, REG_X17, 1, 0);
    e_ret(&b);

    uint32_t nw_icer_off = buf_off(&b);
    patch_tbz(&b, nw_try_icer, nw_icer_off);
    e_sub_imm(&b, 1, 0, REG_X17, REG_X17, 128u, 0);
    e_sub_imm(&b, 1, 0, REG_X15, REG_X17, 32u, 0);
    uint32_t nw_fail8 = emit_tbz_placeholder(&b, REG_X15, 63, 0);
    e_ldr_uimm(&b, 3, REG_X15, REG_JIT, OFF_JIT_NVIC_ISER);
    uint32_t nw_fail9 = emit_cbz_placeholder(&b, 1, REG_X15, 0);
    e_add_reg(&b, 1, 0, REG_X15, REG_X15, REG_X17, 0, 0);
    e_ldr_uimm(&b, 2, REG_X17, REG_X15, 0);
    e_bic_reg(&b, 0, REG_X17, REG_X17, REG_X16);
    e_str_uimm(&b, 2, REG_X17, REG_X15, 0);
    e_movz(&b, 0, REG_X17, 1, 0);
    e_ret(&b);

    uint32_t nw_fail_off = buf_off(&b);
    patch_tbz(&b, nw_fail1, nw_fail_off);
    patch_tbz(&b, nw_fail2, nw_fail_off);
    patch_tbz(&b, nw_fail3, nw_fail_off);
    patch_tbz(&b, nw_fail4, nw_fail_off);
    patch_bcond(&b, nw_fail5, nw_fail_off);
    patch_bcond(&b, nw_fail6, nw_fail_off);
    patch_bcond(&b, nw_fail7, nw_fail_off);
    patch_tbz(&b, nw_fail8, nw_fail_off);
    patch_bcond(&b, nw_fail9, nw_fail_off);
    e_movz(&b, 0, REG_X17, 0, 0);
    e_ret(&b);

    /* fpsr_sync_trampoline: expects w16 = cpu->fpscr. Preserves NZCV and x0..x14. */
    jit->fpsr_sync_trampoline = b.cur;
    emit_fpsr_sync_body(&b);
    e_ret(&b);

    size_t used = jit_align_up((size_t)buf_off(&b), 16u);
    jit->trampoline_end = M8_JIT_TAIL_OFFSET + M8_JIT_TAIL_SIZE;
    jit->code_used = jit->trampoline_end;
    jit_write_end(jit, 0, used, M8_JIT_TAIL_OFFSET);
    return b.overflow ? -1 : 0;
}

/* --------------------------------------------------------------------------
 * Pre-Decode & Backward Liveness Analysis
 * -------------------------------------------------------------------------- */
typedef struct jit_insn {
    uint32_t pc;
    uint32_t w;         /* 16-bit halfword or (h<<16)|l for 32-bit */
    uint8_t width;      /* 2 or 4 */
    uint8_t itstate;    /* non-zero for IT member instructions (pre-insn state) */
    uint8_t is_it_hdr;  /* 1 for the IT instruction itself */
    uint8_t nz_live;    /* N,Z live after this insn */
    uint8_t cv_live;    /* C,V live after this insn */
    uint8_t can_bail;   /* 1 if insn may exit to fallback before committing */
    uint8_t is_branch;  /* 1 if insn terminates block with a branch */
    uint8_t reads_nzcv; /* 1 if insn reads NZCV */
    uint8_t reads_c;    /* 1 if insn reads C only (ADC/SBC/RRX) */
    uint8_t wr_flags;   /* 0=none, 1=NZ, 2=NZC (preserve V), 3=NZCV */
} jit_insn;

typedef struct jit_bail_site {
    uint32_t patch_off;
    uint32_t pc;
    uint32_t prefix_count;
    uint8_t itstate;
    uint8_t kind;
} jit_bail_site;

typedef struct jit_ctx_fault {
    uint32_t fault_rel_off;
    uint32_t bail_rel_off;
    uint32_t pc;
    uint32_t prefix_count;
    uint8_t itstate;
} jit_ctx_fault;

typedef struct jit_ctx {
    m8_jit *jit;
    jit_buf b;
    uint32_t block_pc;
    uint32_t insn_count;
    uint32_t nbails;
    uint32_t nfaults;
    int fpca_checked;
    int use_tail;
    /* Block-local single-precision VFP cache (host s16..s31) */
    int vc_on;
    uint32_t vc_pin;
    unsigned vc_next;
    int8_t vc_slot_of[32];
    int8_t vc_guest_of[M8_JIT_VC_SLOTS];
    uint8_t vc_dirty[M8_JIT_VC_SLOTS];
    /* Direct-branch link slots awaiting their target's compilation */
    uint32_t npend;
    struct { uint32_t target_pc, patch_off; } pend[M8_JIT_CTX_PENDING];
    jit_insn insns[M8_JIT_MAX_INSNS];
    jit_bail_site bails[M8_JIT_MAX_BAILS];
    jit_ctx_fault faults[M8_JIT_MAX_BAILS];
    uint32_t nhi_reads;
    struct {
        uint32_t patch_off, resume_off, pc, prefix_count;
        uint8_t span, itstate;
    } hi_reads[M8_JIT_MAX_BAILS];
    uint32_t nnvic_writes;
    struct {
        uint32_t patch_off, done_off, pc, prefix_count;
        uint8_t val_reg, itstate, kind;
    } nvic_writes[M8_JIT_MAX_BAILS];
} jit_ctx;

static int bad_gpr(unsigned r) { return r == 13u || r == 15u; }

static unsigned it_advance(unsigned state) {
    return !(state & 7u) ? 0u : ((state & 0xe0u) | ((state << 1) & 0x1fu));
}

static unsigned bitcount32(uint32_t mask) {
    unsigned n = 0;
    while (mask) { mask &= mask - 1u; n++; }
    return n;
}

static uint32_t expand_mod_imm(unsigned imm, int *sets_carry, uint32_t *carry_out) {
    uint32_t b = imm & 255u;
    if (!(imm & 0xc00u)) {
        *sets_carry = 0;
        switch ((imm >> 8) & 3u) {
        case 0: return b;
        case 1: return b | (b << 16);
        case 2: return (b << 8) | (b << 24);
        default: return b * 0x01010101u;
        }
    }
    unsigned rot = (imm >> 7) & 31u;
    uint32_t v = 0x80u | (imm & 127u);
    v = rot ? ((v >> rot) | (v << (32u - rot))) : v;
    *sets_carry = 1;
    *carry_out = v >> 31;
    return v;
}

/* Classify whether a Thumb instruction is supported natively by the JIT
 * and populate liveness/boundary metadata. Returns:
 *   0 = normal supported insn (continue block)
 *   1 = branch / end-of-block supported insn (include and stop block)
 *   2 = special / unhandled (stop BEFORE this insn; fallback to interpreter)
 */
static int classify_thumb16(uint32_t h, int in_it, jit_insn *in) {
    in->can_bail = 0; in->is_branch = 0;
    in->reads_nzcv = 0; in->reads_c = 0; in->wr_flags = 0;

    /* Shift imm: LSL/LSR/ASR */
    if ((h & 0xe000u) == 0 && (h & 0x1800u) != 0x1800u) {
        if (!in_it) {
            unsigned op = (h >> 11) & 3u, n = (h >> 6) & 31u;
            in->wr_flags = 2; /* NZC, preserve V */
            if (!n && op == 0) in->reads_c = 1; /* LSL #0 preserves C */
        }
        return 0;
    }
    /* ADD/SUB reg/imm3 */
    if ((h & 0xf800u) == 0x1800u) {
        if (!in_it) in->wr_flags = 3;
        return 0;
    }
    /* MOV/CMP/ADD/SUB imm8 */
    if ((h & 0xe000u) == 0x2000u) {
        unsigned op = (h >> 11) & 3u;
        if (op == 1) in->wr_flags = 3; /* CMP always sets flags */
        else if (!in_it) in->wr_flags = (op == 0) ? 1 : 3; /* MOVS=NZ, ADDS/SUBS=NZCV */
        return 0;
    }
    /* ALU16 */
    if ((h & 0xfc00u) == 0x4000u) {
        unsigned op = (h >> 6) & 15u;
        if (op == 5 || op == 6) { /* ADC / SBC */
            in->reads_c = 1;
            if (!in_it) in->wr_flags = 3;
        } else if (op == 8) { /* TST */
            in->reads_c = 1; in->wr_flags = 2;
        } else if (op == 10 || op == 11) { /* CMP / CMN */
            in->wr_flags = 3;
        } else if (op == 9) { /* RSB */
            if (!in_it) in->wr_flags = 3;
        } else if (!in_it) {
            in->wr_flags = 2; /* logical/shift/mul preserve V */
            in->reads_c = 1;  /* logical/mul preserve C; var shift preserves C on 0 */
        }
        return 0;
    }
    /* Special data / BX / BLX */
    if ((h & 0xfc00u) == 0x4400u) {
        unsigned op = (h >> 8) & 3u;
        unsigned rd = (h & 7u) | ((h >> 4) & 8u);
        unsigned rm = (h >> 3) & 15u;
        if (op == 1) { in->wr_flags = 3; return 0; } /* CMP high */
        if (op == 3) {
            if ((h & 7u) || rm == 15u) return 2;
            in->is_branch = 1; in->can_bail = 1; /* odd/even check */
            return 1;
        }
        if (rd == 15u) { in->is_branch = 1; return 1; }
        return 0;
    }
    /* LDR literal */
    if ((h & 0xf800u) == 0x4800u) { in->can_bail = 1; return 0; }
    /* Load/store register offset */
    if ((h & 0xf000u) == 0x5000u) { in->can_bail = 1; return 0; }
    /* Load/store imm5 */
    if ((h & 0xe000u) == 0x6000u || (h & 0xf000u) == 0x8000u) { in->can_bail = 1; return 0; }
    /* Load/store SP imm8 */
    if ((h & 0xf000u) == 0x9000u) { in->can_bail = 1; return 0; }
    /* ADR / ADD SP */
    if ((h & 0xf000u) == 0xa000u || (h & 0xff00u) == 0xb000u) return 0;
    /* PUSH / POP */
    if ((h & 0xf600u) == 0xb400u) {
        unsigned load = (h >> 11) & 1u;
        unsigned list = (h & 255u) | ((h & 256u) ? (load ? 0x8000u : 0x4000u) : 0u);
        if (!list) return 2;
        in->can_bail = 1;
        if (load && (list & 0x8000u)) { in->is_branch = 1; return 1; }
        return 0;
    }
    /* STMIA / LDMIA */
    if ((h & 0xf000u) == 0xc000u) {
        if (!(h & 255u)) return 2;
        in->can_bail = 1;
        return 0;
    }
    /* CBZ / CBNZ */
    if ((h & 0xf500u) == 0xb100u) {
        if (in_it) return 2;
        in->is_branch = 1; return 1;
    }
    /* B.cond */
    if ((h & 0xf000u) == 0xd000u) {
        unsigned cond = (h >> 8) & 15u;
        if (cond >= 14u) return 2; /* UDF/SVC -> fallback */
        in->reads_nzcv = 1; in->is_branch = 1; return 1;
    }
    /* B unconditional */
    if ((h & 0xf800u) == 0xe000u) {
        in->is_branch = 1; return 1;
    }
    /* SXTH/SXTB/UXTH/UXTB */
    if ((h & 0xff00u) == 0xb200u) return 0;
    /* REV/REV16/REVSH */
    if ((h & 0xff00u) == 0xba00u) {
        if (((h >> 6) & 3u) == 2u) return 2;
        return 0;
    }
    /* NOP */
    if (h == 0xbf00u) return 0;
    /* IT header is handled by block decoder */
    if ((h & 0xff00u) == 0xbf00u && (h & 15u)) {
        if (in_it || ((h >> 4) & 15u) >= 14u) return 2;
        return 0;
    }
    /* CPSID / CPSIE */
    if ((h & 0xffecu) == 0xb660u && (h & 3u)) {
        if (in_it) return 2;
        return 0;
    }
    return 2;
}

static int classify_vfp(uint32_t w, jit_insn *in) {
    unsigned dp = ((w >> 8) & 15u) == 11u;
    unsigned d = (w >> 12) & 15u, n = (w >> 16) & 15u, m = w & 15u;
    if (dp) { d |= (w >> 18) & 16u; n |= (w >> 3) & 16u; m |= (w >> 1) & 16u; }
    else { d = d * 2u + ((w >> 22) & 1u); n = n * 2u + ((w >> 7) & 1u); m = m * 2u + ((w >> 5) & 1u); }

    in->can_bail = 1; /* FPCA check */

    /* VMRS / VMSR */
    if ((w & 0xffe00fffu) == 0xeee00a10u) {
        unsigned rt = (w >> 12) & 15u;
        if (((w >> 16) & 15u) != 1u) return 2;
        if (w & (1u << 20)) {
            if (rt == 15u) in->wr_flags = 3; /* VMRS APSR_nzcv, FPSCR */
        } else {
            if (rt == 15u) return 2;
        }
        return 0;
    }
    /* VMOV S <-> R */
    if ((w & 0xffe00f7fu) == 0xee000a10u) {
        if (((w >> 12) & 15u) == 15u) return 2;
        return 0;
    }
    /* VMOV D[i] <-> R */
    if ((w & 0xffc00f7fu) == 0xee000b10u) {
        unsigned dn = ((w >> 16) & 15u) | ((w >> 3) & 16u);
        if (dn >= 16u || ((w >> 12) & 15u) == 15u) return 2;
        return 0;
    }
    /* VMOV 2xR <-> 2xS / D */
    if ((w & 0xffe00fd0u) == 0xec400a10u || (w & 0xffe00fd0u) == 0xec400b10u) {
        unsigned rt = (w >> 12) & 15u, rt2 = (w >> 16) & 15u, idx = dp ? m * 2u : m;
        int load = !!(w & (1u << 20));
        if (idx + 1u >= 32u || rt == 15u || rt2 == 15u || (load && rt == rt2)) return 2;
        return 0;
    }
    /* VLDR/VSTR/VLDM/VSTM/VPUSH/VPOP */
    if ((w >> 24) == 0xecu || (w >> 24) == 0xedu) {
        int p = (w >> 24) & 1, u = (w >> 23) & 1, wb = (w >> 21) & 1;
        unsigned rn = (w >> 16) & 15u, imm = w & 255u, first = dp ? d * 2u : d, count;
        if (p && !wb) count = dp ? 2u : 1u;
        else if ((!p && u) || (p && !u && wb)) {
            if (rn == 15u || !imm || (dp && (imm & 1u))) return 2;
            count = imm;
        } else return 2;
        if (first + count > 32u) return 2;
        return 0;
    }
    if (w & 16u) return 2;
    unsigned major = (w >> 20) & 11u, sub = (w >> 16) & 15u;
    int bit6 = !!(w & 64u);

    /* ARMv8-M / FPv5: VSEL, VMAXNM, VMINNM, VRINT[ANPM], VCVT[ANPM] */
    if ((w >> 24) == 0xfeu) {
        if (!(w & (1u << 23)) && !bit6) {
            if (dp && (d >= 16u || n >= 16u || m >= 16u)) return 2;
            in->reads_nzcv = 1;
            return 0;
        }
        if (major == 8u) {
            if (dp && (d >= 16u || n >= 16u || m >= 16u)) return 2;
            return 0;
        }
        if (major == 11u && bit6) {
            if (sub >= 8u && sub <= 11u && !(w & 128u)) {
                if (dp && (d >= 16u || m >= 16u)) return 2;
                return 0;
            }
            if (sub >= 12u) {
                if (dp && m >= 16u) return 2;
                return 0;
            }
        }
        return 2;
    }
    /* VMLA/VMLS/VNMLA/VNMLS/VMUL/VNMUL/VADD/VSUB/VDIV/VFMA/VFMS/VFNMA/VFNMS */
    if (major <= 3u || major == 8u || major == 9u || major == 10u) {
        if (dp && (d >= 16u || n >= 16u || m >= 16u)) return 2;
        if (major == 8u && bit6) return 2;
        return 0;
    }
    if (major != 11u) return 2;
    /* VMOV imm */
    if (!(w & 0xe0u)) {
        if (dp && d >= 16u) return 2;
        return 0;
    }
    if (!bit6) return 2;
    if (dp) {
        int d_fp = sub != 12u && sub != 13u && !(sub == 7u && (w & 128u));
        int m_fp = sub == 0u || sub == 1u || sub == 4u || sub == 6u || sub == 7u || sub == 12u || sub == 13u;
        if ((d_fp && d >= 16u) || (m_fp && m >= 16u)) return 2;
    }
    if (sub == 0u || sub == 1u || sub == 4u || sub == 5u) return 0; /* VMOV/VABS/VNEG/VSQRT/VCMP/VCMPE */
    if (sub == 6u || sub == 7u || sub == 8u || sub == 12u || sub == 13u) {
        if (sub == 7u && (w & 128u) && !dp) {
            unsigned dest = (w >> 12) & 15u;
            dest |= (w >> 18) & 16u;
            if (dest >= 16u) return 2;
        }
        return 0;
    }
    /* Fixed-point VCVT (sub 10/11/14/15): support 32-bit float<->fixed & 16-bit fixed->float. */
    if (major == 11u && bit6 && (sub == 10u || sub == 11u || sub == 14u || sub == 15u)) {
        unsigned bits = (w & 128u) ? 32u : 16u;
        unsigned imm = (w & 15u) * 2u + ((w >> 5) & 1u);
        if (imm > bits || (dp && d >= 16u)) return 2;
        if ((sub & 4u) && bits == 16u) return 2;
        return 0;
    }
    return 2;
}

static int classify_thumb32(uint32_t w, int in_it, jit_insn *in) {
    uint32_t h = w >> 16, l = w & 65535u;
    unsigned rn = h & 15u, rd = (l >> 8) & 15u, rm = l & 15u, rt = l >> 12;
    in->can_bail = 0; in->is_branch = 0;
    in->reads_nzcv = 0; in->reads_c = 0; in->wr_flags = 0;

    /* VFP */
    if ((((w >> 24) & 0xfeu) == 0xecu || (w >> 24) == 0xeeu || (w >> 24) == 0xfeu) &&
        (((w >> 8) & 15u) == 10u || ((w >> 8) & 15u) == 11u)) {
        return classify_vfp(w, in);
    }
    /* NOP */
    if (w == 0xf3af8000u) return 0;
    /* CLREX / DSB / DMB / ISB */
    if ((w & 0xfffffff0u) == 0xf3bf8f20u) return 0;
    if ((w & 0xfffffff0u) == 0xf3bf8f40u || (w & 0xfffffff0u) == 0xf3bf8f50u ||
        (w & 0xfffffff0u) == 0xf3bf8f60u) return 0;
    /* Branches */
    if ((h & 0xf800u) == 0xf000u && (l & 0x8000u)) {
        if ((l & 0xd000u) == 0x8000u) {
            unsigned cond = (h >> 6) & 15u;
            if (cond >= 14u || in_it) return 2;
            in->reads_nzcv = 1; in->is_branch = 1; return 1;
        }
        if ((l & 0xd000u) == 0x9000u || (l & 0xd000u) == 0xd000u) {
            in->is_branch = 1; return 1;
        }
        return 2;
    }
    /* Shifted-reg ALU / PKHBT / PKHTB */
    if ((h & 0xfe00u) == 0xea00u && !(l & 0x8000u)) {
        unsigned op = (h >> 5) & 15u, s = !!(h & 16u);
        if (rm == 15u) return 2;
        if (op == 6u) {
            if (bad_gpr(rd) || bad_gpr(rn) || s || (l & 16u)) return 2;
            return 0;
        }
        if (op != 0 && op != 1 && op != 2 && op != 3 && op != 4 &&
            op != 8 && op != 10 && op != 11 && op != 13 && op != 14) return 2;
        if (rd == 15u && (!s || (op != 0 && op != 4 && op != 8 && op != 13))) return 2;
        if (rn == 15u && op != 2 && op != 3) return 2;
        if (op == 10 || op == 11) in->reads_c = 1;
        if (s) {
            if (op < 8) { in->wr_flags = 2; in->reads_c = 1; }
            else in->wr_flags = 3;
        }
        if (((l >> 4) & 3u) == 3u && !(((l >> 12) & 7u) * 4u + ((l >> 6) & 3u))) {
            in->reads_c = 1; /* RRX */
        }
        return 0;
    }
    /* Modified-imm ALU */
    if ((h & 0xfa00u) == 0xf000u && !(l & 0x8000u)) {
        unsigned op = (h >> 5) & 15u, s = !!(h & 16u);
        unsigned imm = ((h >> 10) & 1u) * 2048u + ((l >> 12) & 7u) * 256u + (l & 255u);
        if (!(imm & 0xc00u) && (imm & 0x300u) && !(imm & 255u)) return 2;
        if (op != 0 && op != 1 && op != 2 && op != 3 && op != 4 &&
            op != 8 && op != 10 && op != 11 && op != 13 && op != 14) return 2;
        if (rd == 15u && (!s || (op != 0 && op != 4 && op != 8 && op != 13))) return 2;
        if (rn == 15u && op != 2 && op != 3) return 2;
        if (op == 10 || op == 11) in->reads_c = 1;
        if (s) {
            if (op < 8) {
                in->wr_flags = 2;
                if (!(imm & 0xc00u)) in->reads_c = 1;
            } else in->wr_flags = 3;
        }
        return 0;
    }
    /* ADDW / SUBW / ADR.W */
    if (((h & 0xfbf0u) == 0xf200u || (h & 0xfbf0u) == 0xf2a0u) && !(l & 0x8000u)) {
        return rd == 15u ? 2 : 0;
    }
    /* MOVW / MOVT */
    if (((h & 0xfbf0u) == 0xf240u || (h & 0xfbf0u) == 0xf2c0u) && !(l & 0x8000u)) {
        return bad_gpr(rd) ? 2 : 0;
    }
    /* SBFX / UBFX / BFI / BFC */
    if (((h & 0xfbf0u) == 0xf340u || (h & 0xfbf0u) == 0xf3c0u || (h & 0xfbf0u) == 0xf360u) && !(l & 0x8020u)) {
        if (bad_gpr(rd)) return 2;
        unsigned pos = ((l >> 12) & 7u) * 4u + ((l >> 6) & 3u), n = (l & 31u) + 1u;
        if ((h & 0xfbf0u) == 0xf360u) return n <= pos ? 2 : 0;
        if (bad_gpr(rn) || pos + n > 32u) return 2;
        return 0;
    }
    /* SSAT / USAT (exclude SSAT16/USAT16) */
    if (((h & 0xfbd0u) == 0xf300u || (h & 0xfbd0u) == 0xf380u) && !(l & 0x8020u)) {
        if (bad_gpr(rd) || bad_gpr(rn)) return 2;
        unsigned shift = ((l >> 12) & 7u) * 4u + ((l >> 6) & 3u);
        if ((h & 32u) && !shift) return 2; /* SSAT16/USAT16 -> fallback */
        return 0;
    }
    /* Single loads/stores */
    if ((h & 0xfe00u) == 0xf800u) {
        unsigned op = (h >> 4) & 31u, kind = (op >> 1) & 3u;
        int load = op & 1, sign = !!(op & 16u);
        if (kind > 2 || (sign && (!load || kind == 2))) return 2;
        if (rt == 15u && kind != 2) return load ? 0 : 2; /* PLD/PLI hint = NOP */
        if (rn == 15u) { if (!load) return 2; }
        else if (!(h & 128u)) {
            if (l & 0x800u) {
                if (!((l >> 10) & 1u) && !(l & 256u)) return 2;
                if ((l & 256u) && load && rn == rt) return 2;
            } else {
                if ((l & 0xfc0u) || bad_gpr(rm)) return 2;
            }
        }
        in->can_bail = 1;
        if (load && rt == 15u) { in->is_branch = 1; return 1; }
        return 0;
    }
    /* LDM / STM */
    if ((h & 0xffc0u) == 0xe880u || (h & 0xffc0u) == 0xe900u) {
        int load = !!(h & 16u), wb = !!(h & 32u);
        if (!l || rn == 15u || (l & 0x2000u) || (!load && (l & 0x8000u)) || (load && wb && (l & (1u << rn))))
            return 2;
        in->can_bail = 1;
        if (load && (l & 0x8000u)) { in->is_branch = 1; return 1; }
        return 0;
    }
    /* LDRD / STRD */
    if ((h & 0xfe40u) == 0xe840u && (h & 0x120u)) {
        int load = !!(h & 16u), wb = !!(h & 32u);
        unsigned rt2 = (l >> 8) & 15u;
        if (bad_gpr(rt) || bad_gpr(rt2) || (load && rt == rt2) ||
            (rn == 15u && (!load || wb)) || (load && wb && (rn == rt || rn == rt2)))
            return 2;
        in->can_bail = 1;
        return 0;
    }
    /* LDREX / STREX / LDREXB / LDREXH / STREXB / STREXH */
    if ((h & 0xfff0u) == 0xe850u && (l & 0xf00u) == 0xf00u) {
        if (rn == 15u || bad_gpr(rt)) return 2;
        in->can_bail = 1; return 0;
    }
    if ((h & 0xfff0u) == 0xe840u) {
        if (rn == 15u || bad_gpr(rt) || bad_gpr(rd) || rd == rn || rd == rt) return 2;
        in->can_bail = 1; return 0;
    }
    if ((h & 0xfff0u) == 0xe8d0u && ((l & 0xfffu) == 0xf4fu || (l & 0xfffu) == 0xf5fu)) {
        if (rn == 15u || bad_gpr(rt)) return 2;
        in->can_bail = 1; return 0;
    }
    if ((h & 0xfff0u) == 0xe8c0u && ((l & 0xff0u) == 0xf40u || (l & 0xff0u) == 0xf50u)) {
        if (rn == 15u || bad_gpr(rt) || bad_gpr(rm) || rm == rn || rm == rt) return 2;
        in->can_bail = 1; return 0;
    }
    /* TBB / TBH */
    if ((h & 0xfff0u) == 0xe8d0u && (l & 0xffe0u) == 0xf000u) {
        if (bad_gpr(rm)) return 2;
        in->can_bail = 1; in->is_branch = 1; return 1;
    }
    /* Register shifts (LSL/LSR/ASR/ROR.W) */
    if ((h & 0xff80u) == 0xfa00u && (l & 0xf0f0u) == 0xf000u) {
        if (bad_gpr(rd) || bad_gpr(rn) || bad_gpr(rm)) return 2;
        if (h & 16u) { in->wr_flags = 2; in->reads_c = 1; }
        return 0;
    }
    /* SXT* / UXT* / SXTA* / UXTA* */
    if ((h & 0xff80u) == 0xfa00u && (l & 0xf0c0u) == 0xf080u) {
        unsigned op = (h >> 4) & 7u;
        if (bad_gpr(rd) || bad_gpr(rm) || op > 5u) return 2;
        return 0;
    }
    /* REV / REV16 / RBIT / REVSH */
    if ((h & 0xfff0u) == 0xfa90u && (l & 0xf0c0u) == 0xf080u) {
        if (bad_gpr(rd) || bad_gpr(rm) || rn != rm) return 2;
        return 0;
    }
    /* CLZ */
    if ((h & 0xfff0u) == 0xfab0u && (l & 0xf0f0u) == 0xf080u) {
        if (bad_gpr(rd) || bad_gpr(rm) || rn != rm) return 2;
        return 0;
    }
    /* MUL / MLA / MLS */
    if ((h & 0xfff0u) == 0xfb00u && (l & 0xe0u) == 0) {
        if (bad_gpr(rd) || bad_gpr(rn) || bad_gpr(rm) || rt == 13u) return 2;
        if ((l & 16u) && rt == 15u) return 2;
        return 0;
    }
    /* SDIV / UDIV */
    if (((h & 0xfff0u) == 0xfb90u || (h & 0xfff0u) == 0xfbb0u) && (l & 0xf0f0u) == 0xf0f0u) {
        if (bad_gpr(rd) || bad_gpr(rn) || bad_gpr(rm)) return 2;
        return 0;
    }
    /* SMULL / UMULL / SMLAL / UMLAL */
    if ((h & 0xff80u) == 0xfb80u && !(l & 0xf0u)) {
        unsigned op = (h >> 4) & 7u;
        if ((op != 0 && op != 2 && op != 4 && op != 6) ||
            bad_gpr(rt) || bad_gpr(rd) || rt == rd || bad_gpr(rn) || bad_gpr(rm))
            return 2;
        return 0;
    }
    /* DSP multiplies: SMULBB..TT / SMLABB..TT / SMULWB/WT / SMLAWB/WT / SMMUL[R] / SMMLA[R] / SMMLS[R] */
    if ((h & 0xff80u) == 0xfb00u) {
        unsigned op = (h >> 4) & 7u, sub = (l >> 4) & 15u;
        if (bad_gpr(rd) || bad_gpr(rn) || bad_gpr(rm) || rt == 13u) return 2;
        if (op == 1u && sub <= 3u) return 0;
        if (op == 3u && sub <= 1u) return 0;
        if ((op == 5u || op == 6u) && sub <= 1u && (op != 6u || rt != 15u)) return 0;
        return 2;
    }
    return 2;
}

static uint32_t jit_decode_block(jit_ctx *ctx, uint32_t start_pc, uint32_t max_insns) {
    uint32_t pc = start_pc;
    uint32_t page = start_pc & ~0xfffu;
    if (max_insns > M8_JIT_MAX_INSNS) max_insns = M8_JIT_MAX_INSNS;
    ctx->block_pc = start_pc;
    ctx->insn_count = 0;

    while (ctx->insn_count < max_insns) {
        if ((pc & ~0xfffu) != page) break;
        if (ctx->insn_count > 0 && m8_jit_is_hook_pc(ctx->jit, pc)) break;
        if (pc >= 0xf0000000u) break;

        uint16_t h = 0;
        if (!jit_fetch16(ctx->jit, pc, &h)) break;
        unsigned width = ((h & 0xf800u) >= 0xe800u) ? 4u : 2u;

        uint32_t w = h;
        if (width == 4u) {
            uint16_t l = 0;
            if (!jit_fetch16(ctx->jit, pc + 2u, &l)) break;
            w = ((uint32_t)h << 16) | l;
        }

        /* Handle IT block as an atomic pre-decoded sequence */
        if (width == 2u && (h & 0xff00u) == 0xbf00u && (h & 15u)) {
            unsigned it = h & 255u;
            if ((it >> 4) >= 14u) break;
            jit_insn members[4];
            unsigned nmem = 0;
            uint32_t mpc = pc + 2u;
            int ok = 1;
            unsigned cur_it = it;
            int saw_branch = 0;
            while (cur_it && nmem < 4u) {
                if ((mpc & ~0xfffu) != page || m8_jit_is_hook_pc(ctx->jit, mpc) || mpc >= 0xf0000000u) {
                    ok = 0; break;
                }
                uint16_t mh = 0;
                if (!jit_fetch16(ctx->jit, mpc, &mh)) { ok = 0; break; }
                unsigned mw = ((mh & 0xf800u) >= 0xe800u) ? 4u : 2u;
                uint32_t mword = mh;
                if (mw == 4u) {
                    uint16_t ml = 0;
                    if (!jit_fetch16(ctx->jit, mpc + 2u, &ml)) { ok = 0; break; }
                    mword = ((uint32_t)mh << 16) | ml;
                }
                /* Reject IT inside IT */
                if (mw == 2u && (mh & 0xff00u) == 0xbf00u && (mh & 15u)) { ok = 0; break; }
                /* Reject BKPT inside IT (executes regardless of predicate) */
                if (mw == 2u && (mh & 0xff00u) == 0xbe00u) { ok = 0; break; }

                jit_insn *mi = &members[nmem];
                memset(mi, 0, sizeof(*mi));
                mi->pc = mpc; mi->w = mword; mi->width = (uint8_t)mw;
                mi->itstate = (uint8_t)cur_it;
                int cls = (mw == 2u) ? classify_thumb16(mh, 1, mi) : classify_thumb32(mword, 1, mi);
                if (cls == 2) { ok = 0; break; }
                unsigned next_it = it_advance(cur_it);
                if (cls == 1) {
                    if (next_it) { ok = 0; break; } /* branch only valid as last IT member */
                    saw_branch = 1;
                }
                nmem++;
                mpc += mw;
                cur_it = next_it;
            }
            if (!ok || ctx->insn_count + 1u + nmem > max_insns) break;
            jit_insn *hdr = &ctx->insns[ctx->insn_count++];
            memset(hdr, 0, sizeof(*hdr));
            hdr->pc = pc; hdr->w = h; hdr->width = 2; hdr->is_it_hdr = 1;
            for (unsigned k = 0; k < nmem; k++) {
                ctx->insns[ctx->insn_count++] = members[k];
            }
            pc = mpc;
            if (saw_branch) break;
            continue;
        }

        jit_insn *in = &ctx->insns[ctx->insn_count];
        memset(in, 0, sizeof(*in));
        in->pc = pc; in->w = w; in->width = (uint8_t)width;
        int cls = (width == 2u) ? classify_thumb16(h, 0, in) : classify_thumb32(w, 0, in);
        if (cls == 2) break;
        ctx->insn_count++;
        pc += width;
        if (cls == 1) break;
    }

    /* Backward nz_live / cv_live liveness pass.
     * Block exit conservatively marks both live. */
    int nz_live = 1, cv_live = 1;
    for (int i = (int)ctx->insn_count - 1; i >= 0; i--) {
        jit_insn *in = &ctx->insns[i];
        in->nz_live = (uint8_t)nz_live;
        in->cv_live = (uint8_t)cv_live;
        if (in->itstate || in->can_bail || in->is_branch || in->reads_nzcv) {
            nz_live = 1; cv_live = 1;
        } else {
            if (in->wr_flags == 3) {
                nz_live = 0;
                cv_live = in->reads_c ? 1 : 0;
            } else if (in->wr_flags == 2) {
                nz_live = 0;
                cv_live = 1; /* preserves V (and C when shift==0) */
            } else if (in->wr_flags == 1) {
                nz_live = 0;
                /* preserves C,V */
            }
            if (in->reads_c) cv_live = 1;
        }
    }
    return ctx->insn_count;
}

/* --------------------------------------------------------------------------
 * Bail-site & Block Exit Helpers
 * -------------------------------------------------------------------------- */
static void record_bail(jit_ctx *ctx, uint32_t patch_off, unsigned kind,
                        uint32_t pc, uint32_t prefix_count, uint8_t itstate) {
    if (ctx->nbails < M8_JIT_MAX_BAILS) {
        ctx->bails[ctx->nbails++] = (jit_bail_site){
            .patch_off = patch_off,
            .pc = pc,
            .prefix_count = prefix_count,
            .itstate = itstate,
            .kind = (uint8_t)kind
        };
    } else {
        ctx->b.overflow = 1;
    }
}

static void record_fault(jit_ctx *ctx, uint32_t fault_rel_off,
                         uint32_t pc, uint32_t prefix_count, uint8_t itstate) {
    if (ctx->nfaults < M8_JIT_MAX_BAILS) {
        ctx->faults[ctx->nfaults++] = (jit_ctx_fault){
            .fault_rel_off = fault_rel_off,
            .bail_rel_off = 0,
            .pc = pc,
            .prefix_count = prefix_count,
            .itstate = itstate
        };
    } else {
        ctx->b.overflow = 1;
    }
}

static inline uint32_t jit_mmio_hash(uint32_t pc) {
    return ((pc >> 1) ^ (pc >> 11)) & (M8_JIT_MMIO_SLOTS - 1u);
}

static int jit_is_mmio_pc(const m8_jit *jit, uint32_t pc) {
    if (!jit->nmmio_pcs) return 0;
    uint32_t h = jit_mmio_hash(pc);
    for (uint32_t i = 0; i < M8_JIT_MMIO_SLOTS; i++) {
        uint32_t v = jit->mmio_pcs[(h + i) & (M8_JIT_MMIO_SLOTS - 1u)];
        if (v == pc) return 1;
        if (v == UINT32_MAX) return 0;
    }
    return 0;
}

static int jit_mark_mmio_pc(m8_jit *jit, uint32_t pc) {
    if (jit->nmmio_pcs >= (M8_JIT_MMIO_SLOTS * 3u) / 4u) return 0;
    uint32_t h = jit_mmio_hash(pc);
    for (uint32_t i = 0; i < M8_JIT_MMIO_SLOTS; i++) {
        uint32_t idx = (h + i) & (M8_JIT_MMIO_SLOTS - 1u);
        if (jit->mmio_pcs[idx] == pc) return 0;
        if (jit->mmio_pcs[idx] == UINT32_MAX) {
            jit->mmio_pcs[idx] = pc;
            jit->nmmio_pcs++;
            return 1;
        }
    }
    return 0;
}

static int jit_const_readable(const m8_jit *jit, uint32_t addr, uint32_t span) {
    if (addr & 0x80000000u) return 0;
    return (uint64_t)addr + (uint64_t)span <= jit->read_tbl[addr >> 20].end_addr;
}

/* Fastmem write check: strictly inside DTCM (0x20000000..0x20080000) or
 * OCRAM (0x20200000..0x20280000). Preserves NZCV completely.
 * Returns patch_off of CBNZ x16 (leaving w15 untouched on bail/slow path). */
static uint32_t emit_fastmem_write_check(jit_buf *b, uint32_t span) {
    e_eor_imm_bit29(b, REG_X16, REG_X15);
    e_bfc(b, REG_X16, 21, 1);
    if (span > 1u) e_add_imm(b, 1, 0, REG_X16, REG_X16, span - 1u, 0);
    e_lsr_imm(b, 1, REG_X16, REG_X16, 19);
    uint32_t p_slow = emit_cbz_placeholder(b, 1, REG_X16, 1);
    e_add_uxtw(b, REG_X15, REG_RDTBL, REG_X15);
    return p_slow;
}

/* Prepare guest read address in w15 -> host pointer in x15.
 * When single_insn_follows is 1 and fastmem is active, the caller MUST
 * immediately call record_fault(ctx, buf_off(&ctx->b), ...) before its single
 * load instruction. Preserves NZCV completely. */
static void emit_mem_check(jit_ctx *ctx, int is_write, uint32_t span,
                           uint32_t pc, uint32_t prefix_count, uint8_t itstate);

static void emit_mem_read_prep(jit_ctx *ctx, uint32_t span, uint32_t pc,
                               uint32_t prefix_count, uint8_t itstate,
                               int single_insn_follows) {
    jit_buf *b = &ctx->b;
    if (!ctx->jit->fastmem_active) {
        emit_mem_check(ctx, 0, span, pc, prefix_count, itstate);
        return;
    }

    uint32_t p_hi = emit_tbz_placeholder(b, REG_X15, 31, 1);
    int use_hi_read = (span <= 4u && ctx->nhi_reads < M8_JIT_MAX_BAILS);
    if (!use_hi_read)
        record_bail(ctx, p_hi, PATCH_TBNZ, pc, prefix_count, itstate);

    /* Learned MMIO PCs skip the SIGSEGV path entirely. */
    if (jit_is_mmio_pc(ctx->jit, pc)) {
        e_lsr_imm(b, 0, REG_X16, REG_X15, 29);
        e_sub_imm(b, 0, 0, REG_X16, REG_X16, 2u, 0);
        uint32_t p_mmio = emit_cbz_placeholder(b, 0, REG_X16, 0);
        record_bail(ctx, p_mmio, PATCH_CBZ, pc, prefix_count, itstate);
    }

    e_add_uxtw(b, REG_X15, REG_RDTBL, REG_X15);

    if (use_hi_read) {
        uint32_t idx = ctx->nhi_reads++;
        ctx->hi_reads[idx].patch_off = p_hi;
        ctx->hi_reads[idx].resume_off = buf_off(b);
        ctx->hi_reads[idx].pc = pc;
        ctx->hi_reads[idx].prefix_count = prefix_count;
        ctx->hi_reads[idx].span = (uint8_t)span;
        ctx->hi_reads[idx].itstate = itstate;
    }

    if (!single_insn_follows) {
        if (span > 1u) {
            record_fault(ctx, buf_off(b), pc, prefix_count, itstate);
            e_ldr_uimm(b, 0, REG_X16, REG_X15, span - 1u);
        }
        record_fault(ctx, buf_off(b), pc, prefix_count, itstate);
        e_ldr_uimm(b, 0, REG_X16, REG_X15, 0);
    }
}

/* Fast bounds check & host pointer conversion.
 * Input: w15 = guest address (zero-extended into x15).
 * Output: x15 = host pointer.
 * Preserves NZCV completely (uses sub + tbnz #63, never cmp!). */
static void emit_mem_check(jit_ctx *ctx, int is_write, uint32_t span,
                           uint32_t pc, uint32_t prefix_count, uint8_t itstate) {
    jit_buf *b = &ctx->b;
    if (ctx->jit->fastmem_active) {
        if (is_write) {
            uint32_t p_slow = emit_fastmem_write_check(b, span);
            record_bail(ctx, p_slow, PATCH_CBNZ, pc, prefix_count, itstate);
        } else {
            emit_mem_read_prep(ctx, span, pc, prefix_count, itstate, 0);
        }
        return;
    }

    unsigned tbl = is_write ? REG_WRTBL : REG_RDTBL;

    /* High addresses (>= 0x80000000): route small reads through hi_read_trampoline (DWT/NVIC ISER). */
    uint32_t p_hi = emit_tbz_placeholder(b, REG_X15, 31, 1);
    int use_hi_read = (!is_write && span <= 4u && ctx->nhi_reads < M8_JIT_MAX_BAILS);
    if (!use_hi_read)
        record_bail(ctx, p_hi, PATCH_TBNZ, pc, prefix_count, itstate);

    /* idx = addr >> 20 */
    e_lsr_imm(b, 0, REG_X16, REG_X15, 20);
    e_add_reg(b, 1, 0, REG_X16, tbl, REG_X16, 0, 4);
    e_ldr_uimm(b, 3, REG_X17, REG_X16, 0);          /* end_addr */
    e_add_imm(b, 1, 0, REG_X15, REG_X15, span, 0);  /* x15 = addr + span (no 32b wrap) */
    e_sub_reg(b, 1, 0, REG_X17, REG_X17, REG_X15, 0, 0); /* end_addr - (addr + span) */
    uint32_t p_oob = emit_tbz_placeholder(b, REG_X17, 63, 1);
    record_bail(ctx, p_oob, PATCH_TBNZ, pc, prefix_count, itstate);

    e_ldr_uimm(b, 3, REG_X16, REG_X16, 8);          /* host_bias */
    e_sub_imm(b, 1, 0, REG_X15, REG_X15, span, 0);  /* x15 = addr */
    e_add_reg(b, 1, 0, REG_X15, REG_X15, REG_X16, 0, 0); /* x15 = host ptr */

    if (use_hi_read) {
        uint32_t idx = ctx->nhi_reads++;
        ctx->hi_reads[idx].patch_off = p_hi;
        ctx->hi_reads[idx].resume_off = buf_off(b);
        ctx->hi_reads[idx].pc = pc;
        ctx->hi_reads[idx].prefix_count = prefix_count;
        ctx->hi_reads[idx].span = (uint8_t)span;
        ctx->hi_reads[idx].itstate = itstate;
    }
}

static unsigned get_reg_or_pc(jit_buf *b, unsigned r, uint32_t pc4, unsigned scratch);

/* Fast 32-bit store with NVIC ISER/ICER cold-stub fast-path (zero extra hot RAM insns).
 * Input: w15 = guest address, val_reg (0..14) = value to store. */
static void emit_mem_store32(jit_ctx *ctx, unsigned val_reg,
                             uint32_t pc, uint32_t prefix_count, uint8_t itstate) {
    jit_buf *b = &ctx->b;
    if (val_reg >= 15u || ctx->nnvic_writes >= M8_JIT_MAX_BAILS) {
        emit_mem_check(ctx, 1, 4, pc, prefix_count, itstate);
        unsigned sr = get_reg_or_pc(b, val_reg, pc + 4u, REG_X16);
        e_str_uimm(b, 2, sr, REG_X15, 0);
        return;
    }
    if (ctx->jit->fastmem_active) {
        uint32_t p_slow = emit_fastmem_write_check(b, 4u);
        e_str_uimm(b, 2, val_reg, REG_X15, 0);

        uint32_t idx = ctx->nnvic_writes++;
        ctx->nvic_writes[idx].patch_off = p_slow;
        ctx->nvic_writes[idx].done_off = buf_off(b);
        ctx->nvic_writes[idx].pc = pc;
        ctx->nvic_writes[idx].prefix_count = prefix_count;
        ctx->nvic_writes[idx].val_reg = (uint8_t)val_reg;
        ctx->nvic_writes[idx].itstate = itstate;
        ctx->nvic_writes[idx].kind = PATCH_CBNZ;
        return;
    }
    uint32_t p_hi = emit_tbz_placeholder(b, REG_X15, 31, 1);
    e_lsr_imm(b, 0, REG_X16, REG_X15, 20);
    e_add_reg(b, 1, 0, REG_X16, REG_WRTBL, REG_X16, 0, 4);
    e_ldr_uimm(b, 3, REG_X17, REG_X16, 0);
    e_add_imm(b, 1, 0, REG_X15, REG_X15, 4u, 0);
    e_sub_reg(b, 1, 0, REG_X17, REG_X17, REG_X15, 0, 0);
    uint32_t p_oob = emit_tbz_placeholder(b, REG_X17, 63, 1);
    record_bail(ctx, p_oob, PATCH_TBNZ, pc, prefix_count, itstate);
    e_ldr_uimm(b, 3, REG_X16, REG_X16, 8);
    e_sub_imm(b, 1, 0, REG_X15, REG_X15, 4u, 0);
    e_add_reg(b, 1, 0, REG_X15, REG_X15, REG_X16, 0, 0);
    e_str_uimm(b, 2, val_reg, REG_X15, 0);

    uint32_t idx = ctx->nnvic_writes++;
    ctx->nvic_writes[idx].patch_off = p_hi;
    ctx->nvic_writes[idx].done_off = buf_off(b);
    ctx->nvic_writes[idx].pc = pc;
    ctx->nvic_writes[idx].prefix_count = prefix_count;
    ctx->nvic_writes[idx].val_reg = (uint8_t)val_reg;
    ctx->nvic_writes[idx].itstate = itstate;
    ctx->nvic_writes[idx].kind = PATCH_TBNZ;
}

/* Direct-link encodings (flagless: never clobber host NZCV). */
#define JIT_INSN_NOP 0xd503201fu
static inline uint32_t jit_enc_link_sub(uint32_t n) {
    return 0x51000000u | ((n & 0xfffu) << 10) | ((uint32_t)REG_BUDGET << 5) | REG_X17;
}
/* tbnz w17, #31, +8 (skips the following `b target` to the miss `br x28`) */
static inline uint32_t jit_enc_link_tbnz(void) {
    return 0x37000000u | (31u << 19) | (2u << 5) | REG_X17;
}
static inline int jit_enc_link_b(const void *from, const void *to, uint32_t *out) {
    intptr_t disp = (intptr_t)to - (intptr_t)from;
    if ((disp & 3) || disp < -(intptr_t)(128u << 20) || disp >= (intptr_t)(128u << 20)) return 0;
    *out = 0x14000000u | ((uint32_t)(disp >> 2) & 0x03ffffffu);
    return 1;
}

/* Emit a link slot with target_pc load moved off the hot path:
 *   linked:   sub w17, w25, #n; tbnz w17, #31, miss; b target; miss: movz/movk w15, #target_pc; br x28
 *   pending:  nop; nop; nop; miss: movz/movk w15, #target_pc; br x28 */
static void emit_direct_link(jit_ctx *ctx, uint32_t target_pc) {
    jit_buf *b = &ctx->b;
    m8_jit *jit = ctx->jit;
    const void *code = NULL;
    uint32_t n = 0;
    if (target_pc == ctx->block_pc) {
        code = b->base;
        n = ctx->insn_count;
    } else {
        const jit_dispatch_slot *slot = &jit->dispatch_tbl[jit_dispatch_hash(target_pc)];
        if (slot->pc == target_pc && slot->code) { code = slot->code; n = slot->pad; }
    }
    uint32_t slot_off = buf_off(b);
    uint32_t b_insn = 0;
    if (code && n >= 1u && n <= 4095u && b->cur + 6 <= b->end &&
        jit_enc_link_b(b->cur + 2, code, &b_insn)) {
        emit(b, jit_enc_link_sub(n));
        emit(b, jit_enc_link_tbnz());
        emit(b, b_insn);
        e_mov_imm32(b, REG_X15, target_pc);
        e_br(b, REG_CHAIN);
        return;
    }
    emit(b, JIT_INSN_NOP);
    emit(b, JIT_INSN_NOP);
    emit(b, JIT_INSN_NOP);
    e_mov_imm32(b, REG_X15, target_pc);
    e_br(b, REG_CHAIN);
    if (ctx->npend < M8_JIT_CTX_PENDING) {
        ctx->pend[ctx->npend].target_pc = target_pc;
        ctx->pend[ctx->npend].patch_off = slot_off;
        ctx->npend++;
    }
}

/* Advance budget/executed counters and exit to chain_trampoline, a direct
 * block link, or exit_budget. */
static void emit_block_end_branch(jit_ctx *ctx, uint32_t target_pc, uint32_t count, int force_budget_exit) {
    jit_buf *b = &ctx->b;
    e_sub_imm(b, 0, 0, REG_BUDGET, REG_BUDGET, count, 0);
    e_add_imm(b, 1, 0, REG_EXEC, REG_EXEC, count, 0);
    if (force_budget_exit || target_pc >= 0xf0000000u ||
        m8_jit_is_hook_pc(ctx->jit, target_pc)) {
        e_mov_imm32(b, REG_X15, target_pc);
        e_ldr_uimm(b, 3, REG_X16, REG_JIT, OFF_JIT_EXIT_BUD);
        e_br(&ctx->b, REG_X16);
    } else if (!ctx->use_tail && !(target_pc & 1u)) {
        emit_direct_link(ctx, target_pc);
    } else {
        e_mov_imm32(b, REG_X15, target_pc);
        e_br(b, REG_CHAIN);
    }
}

static void emit_block_end_dyn(jit_ctx *ctx, uint32_t count) {
    jit_buf *b = &ctx->b;
    /* w15 already holds target PC with Thumb bit stripped */
    e_sub_imm(b, 0, 0, REG_BUDGET, REG_BUDGET, count, 0);
    e_add_imm(b, 1, 0, REG_EXEC, REG_EXEC, count, 0);
    e_br(b, REG_CHAIN);
}

/* Set N, Z, C (from bit 0 of wCarry) while preserving V (when cv_live),
 * or fast NZ-only when !cv_live. */
static void emit_logic_flags(jit_buf *b, unsigned rd, unsigned carry_reg,
                             int carry_from_old, int nz_live, int cv_live) {
    if (!nz_live && !cv_live) return;
    if (!cv_live) {
        e_ands_zr(b, rd);
        return;
    }
    e_mrs_nzcv(b, REG_X16);          /* old NZCV */
    if (!carry_from_old) {
        /* Capture new C (carry_reg bit 0) into X16[29] before clobbering X17. */
        e_bfi(b, 0, REG_X16, carry_reg, 29, 1);
    }
    e_ands_zr(b, rd);                /* sets N,Z; clears C,V */
    e_mrs_nzcv(b, REG_X17);          /* new N,Z */
    e_ubfx(b, REG_X16, REG_X16, 28, 2); /* C,V */
    e_bfi(b, 0, REG_X17, REG_X16, 28, 2);
    e_msr_nzcv(b, REG_X17);
}

/* Emit exact ARMv7-M variable shift (LSL/LSR/ASR/ROR) with count in (wRm & 255).
 * Writes result to wRd. Updates N,Z,C (preserving V) when flags && (nz_live || cv_live).
 * kind: 0=LSL, 1=LSR, 2=ASR, 3=ROR. */
static void emit_var_shift(jit_buf *b, unsigned kind, unsigned rd, unsigned rn,
                           unsigned rm, int flags, int nz_live, int cv_live) {
    /* Save old NZCV if we need to preserve C (for count==0) or V */
    int keep_cv = flags && cv_live;
    if (keep_cv) e_mrs_nzcv(b, REG_X16); /* x16 has old NZCV */

    e_ubfx(b, REG_X15, rm, 0, 8); /* count = rm & 255 */
    uint32_t p_zero = emit_cbz_placeholder(b, 0, REG_X15, 0);

    if (kind == 0) { /* LSL */
        if (!keep_cv) {
            e_lslv(b, rd, rn, REG_X15);
            e_lsr_imm(b, 0, REG_X17, REG_X15, 5);
            uint32_t p_lt32 = emit_cbz_placeholder(b, 0, REG_X17, 0);
            e_mov_imm32(b, rd, 0);
            patch_bcond(b, p_lt32, buf_off(b));
        } else {
            /* count in 1..255: compute C in x17 bit 0 (clobbering NZCV only after x16 saved) */
            e_cmp_imm(b, REG_X15, 32);
            uint32_t p_ge32 = emit_bcond_placeholder(b, CC_CS);
            /* 1..31 */
            e_mov_imm32(b, REG_X17, 32);
            e_sub_reg(b, 0, 0, REG_X17, REG_X17, REG_X15, 0, 0);
            e_lsrv(b, REG_X17, rn, REG_X17); /* carry = (rn >> (32-n)) & 1 */
            e_lslv(b, rd, rn, REG_X15);
            uint32_t p_done1 = emit_b_placeholder(b);
            patch_bcond(b, p_ge32, buf_off(b));
            uint32_t p_gt32 = emit_bcond_placeholder(b, CC_HI);
            /* count == 32 */
            e_mov_reg(b, 0, REG_X17, rn); /* carry = rn & 1 */
            e_mov_imm32(b, rd, 0);
            uint32_t p_done2 = emit_b_placeholder(b);
            patch_bcond(b, p_gt32, buf_off(b));
            /* count > 32 */
            e_mov_imm32(b, REG_X17, 0);
            e_mov_imm32(b, rd, 0);
            uint32_t end_nz = buf_off(b);
            patch_b(b, p_done1, end_nz);
            patch_b(b, p_done2, end_nz);
            /* Set N,Z from rd, C from x17[0], V from x16[28] */
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X17, 29, 1);
            e_msr_nzcv(b, REG_X15);
            uint32_t p_exit = emit_b_placeholder(b);
            patch_bcond(b, p_zero, buf_off(b));
            e_mov_reg(b, 0, rd, rn);
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 2);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 2);
            e_msr_nzcv(b, REG_X15);
            patch_b(b, p_exit, buf_off(b));
            return;
        }
    } else if (kind == 1) { /* LSR */
        if (!keep_cv) {
            e_lsrv(b, rd, rn, REG_X15);
            e_lsr_imm(b, 0, REG_X17, REG_X15, 5);
            uint32_t p_lt32 = emit_cbz_placeholder(b, 0, REG_X17, 0);
            e_mov_imm32(b, rd, 0);
            patch_bcond(b, p_lt32, buf_off(b));
        } else {
            e_cmp_imm(b, REG_X15, 32);
            uint32_t p_ge32 = emit_bcond_placeholder(b, CC_CS);
            /* 1..31 */
            e_sub_imm(b, 0, 0, REG_X17, REG_X15, 1, 0);
            e_lsrv(b, REG_X17, rn, REG_X17);
            e_lsrv(b, rd, rn, REG_X15);
            uint32_t p_done1 = emit_b_placeholder(b);
            patch_bcond(b, p_ge32, buf_off(b));
            uint32_t p_gt32 = emit_bcond_placeholder(b, CC_HI);
            /* count == 32 */
            e_lsr_imm(b, 0, REG_X17, rn, 31);
            e_mov_imm32(b, rd, 0);
            uint32_t p_done2 = emit_b_placeholder(b);
            patch_bcond(b, p_gt32, buf_off(b));
            /* count > 32 */
            e_mov_imm32(b, REG_X17, 0);
            e_mov_imm32(b, rd, 0);
            uint32_t end_nz = buf_off(b);
            patch_b(b, p_done1, end_nz);
            patch_b(b, p_done2, end_nz);
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X17, 29, 1);
            e_msr_nzcv(b, REG_X15);
            uint32_t p_exit = emit_b_placeholder(b);
            patch_bcond(b, p_zero, buf_off(b));
            e_mov_reg(b, 0, rd, rn);
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 2);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 2);
            e_msr_nzcv(b, REG_X15);
            patch_b(b, p_exit, buf_off(b));
            return;
        }
    } else if (kind == 2) { /* ASR */
        if (keep_cv) {
            e_cmp_imm(b, REG_X15, 32);
            uint32_t p_ge = emit_bcond_placeholder(b, CC_CS);
            /* 1..31 */
            e_sub_imm(b, 0, 0, REG_X17, REG_X15, 1, 0);
            e_lsrv(b, REG_X17, rn, REG_X17);
            e_asrv(b, rd, rn, REG_X15);
            uint32_t p_d = emit_b_placeholder(b);
            patch_bcond(b, p_ge, buf_off(b));
            /* >= 32 */
            e_lsr_imm(b, 0, REG_X17, rn, 31);
            e_asr_imm(b, rd, rn, 31);
            patch_b(b, p_d, buf_off(b));
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X17, 29, 1);
            e_msr_nzcv(b, REG_X15);
            uint32_t p_exit = emit_b_placeholder(b);
            patch_bcond(b, p_zero, buf_off(b));
            e_mov_reg(b, 0, rd, rn);
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 2);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 2);
            e_msr_nzcv(b, REG_X15);
            patch_b(b, p_exit, buf_off(b));
            return;
        }
        e_lsr_imm(b, 0, REG_X17, REG_X15, 5);
        uint32_t p_ge32 = emit_cbz_placeholder(b, 0, REG_X17, 1);
        e_asrv(b, rd, rn, REG_X15);
        uint32_t p_asr_done = emit_b_placeholder(b);
        patch_bcond(b, p_ge32, buf_off(b));
        e_asr_imm(b, rd, rn, 31);
        patch_b(b, p_asr_done, buf_off(b));
    } else { /* ROR */
        e_rorv(b, rd, rn, REG_X15);
        if (keep_cv) {
            e_lsr_imm(b, 0, REG_X17, rd, 31);
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 1);
            e_bfi(b, 0, REG_X15, REG_X17, 29, 1);
            e_msr_nzcv(b, REG_X15);
            uint32_t p_exit = emit_b_placeholder(b);
            patch_bcond(b, p_zero, buf_off(b));
            e_mov_reg(b, 0, rd, rn);
            e_ands_zr(b, rd);
            e_mrs_nzcv(b, REG_X15);
            e_ubfx(b, REG_X16, REG_X16, 28, 2);
            e_bfi(b, 0, REG_X15, REG_X16, 28, 2);
            e_msr_nzcv(b, REG_X15);
            patch_b(b, p_exit, buf_off(b));
            return;
        }
    }

    uint32_t p_end = emit_b_placeholder(b);
    patch_bcond(b, p_zero, buf_off(b));
    e_mov_reg(b, 0, rd, rn);
    patch_b(b, p_end, buf_off(b));
    if (flags && nz_live) e_ands_zr(b, rd);
}

/* Emit fixed immediate shift (for Thumb-16 imm5 and Thumb-32 shifted-reg ALU).
 * Output: w15 = shifted value, w17[0] = carry (if sets_carry != 0).
 * Does NOT clobber NZCV (uses x15/x17 only; reads C from NZCV when RRX). */
static void emit_imm_shift(jit_buf *b, unsigned type, unsigned imm5,
                           unsigned src_reg, int *sets_carry) {
    unsigned n = imm5;
    if (type == 0) { /* LSL */
        if (!n) { e_mov_reg(b, 0, REG_X15, src_reg); *sets_carry = 0; return; }
        e_lsr_imm(b, 0, REG_X17, src_reg, 32u - n);
        e_lsl_imm(b, 0, REG_X15, src_reg, n);
        *sets_carry = 1;
    } else if (type == 1) { /* LSR */
        if (!n) n = 32u;
        e_lsr_imm(b, 0, REG_X17, src_reg, n - 1u);
        if (n == 32u) e_mov_imm32(b, REG_X15, 0);
        else e_lsr_imm(b, 0, REG_X15, src_reg, n);
        *sets_carry = 1;
    } else if (type == 2) { /* ASR */
        if (!n) n = 32u;
        e_lsr_imm(b, 0, REG_X17, src_reg, n == 32u ? 31u : n - 1u);
        e_asr_imm(b, REG_X15, src_reg, n == 32u ? 31u : n);
        *sets_carry = 1;
    } else if (n == 0) { /* RRX */
        e_mrs_nzcv(b, REG_X17); /* old C is bit 29 */
        e_lsr_imm(b, 0, REG_X15, src_reg, 1);
        e_ubfx(b, REG_X16, REG_X17, 29, 1);
        e_bfi(b, 0, REG_X15, REG_X16, 31, 1);
        e_mov_reg(b, 0, REG_X17, src_reg); /* new carry = bit 0 of src */
        *sets_carry = 1;
    } else { /* ROR */
        e_ror_imm(b, REG_X15, src_reg, n);
        e_lsr_imm(b, 0, REG_X17, REG_X15, 31);
        *sets_carry = 1;
    }
}

/* Helper: load guest reg (handling r15 = pc + 4) into dst or return reg id */
static unsigned get_reg_or_pc(jit_buf *b, unsigned r, uint32_t pc4, unsigned scratch) {
    if (r == 15u) { e_mov_imm32(b, scratch, pc4); return scratch; }
    return r;
}

/* Emit LDM/STM/PUSH/POP (whole-span check BEFORE effects!). */
static void emit_multiple(jit_ctx *ctx, const jit_insn *in, uint32_t prefix,
                          unsigned rn, uint32_t list, int load, int decrement, int wb) {
    jit_buf *b = &ctx->b;
    unsigned n = bitcount32(list);
    uint32_t span = n * 4u;

    /* Compute starting guest address into w15 */
    if (decrement) e_sub_imm(b, 0, 0, REG_X15, rn, span, 0);
    else e_mov_reg(b, 0, REG_X15, rn);

    emit_mem_check(ctx, !load, span, in->pc, prefix, in->itstate);

    /* For load with PC, check Thumb bit (bit 0) BEFORE modifying any register! */
    uint32_t pc_word_off = (n - 1u) * 4u;
    if (load && (list & 0x8000u)) {
        e_ldr_uimm(b, 2, REG_X16, REG_X15, pc_word_off);
        uint32_t p_bad_state = emit_tbz_placeholder(b, REG_X16, 0, 0);
        record_bail(ctx, p_bad_state, PATCH_TBZ, in->pc, prefix, in->itstate);
    }

    uint32_t off = 0;
    for (unsigned r = 0; r < 16u; r++) {
        if (!(list & (1u << r))) continue;
        if (load) {
            if (r == 15u) {
                e_ldr_uimm(b, 2, REG_X17, REG_X15, off);
                e_bfc(b, REG_X17, 0, 1); /* strip Thumb bit */
            } else {
                e_ldr_uimm(b, 2, r, REG_X15, off);
            }
        } else {
            unsigned sr = get_reg_or_pc(b, r, in->pc + 4u, REG_X16);
            e_str_uimm(b, 2, sr, REG_X15, off);
        }
        off += 4u;
    }

    if (wb) {
        if (decrement) e_sub_imm(b, 0, 0, rn, rn, span, 0);
        else e_add_imm(b, 0, 0, rn, rn, span, 0);
    }

    if (load && (list & 0x8000u)) {
        e_mov_reg(b, 0, REG_X15, REG_X17);
        emit_block_end_dyn(ctx, prefix + 1u);
    }
}

/* --------------------------------------------------------------------------
 * Thumb-16 Emitter
 * -------------------------------------------------------------------------- */
static void emit_thumb16(jit_ctx *ctx, const jit_insn *in, uint32_t prefix) {
    jit_buf *b = &ctx->b;
    uint32_t h = in->w;
    unsigned rd = h & 7u, rn = (h >> 3) & 7u, rm = (h >> 6) & 7u;
    int flags = !in->itstate;
    int nzl = in->nz_live, cvl = in->cv_live;

    /* Shift imm: LSL/LSR/ASR */
    if ((h & 0xe000u) == 0 && (h & 0x1800u) != 0x1800u) {
        unsigned op = (h >> 11) & 3u, n = (h >> 6) & 31u;
        int sets_c = 0;
        emit_imm_shift(b, op, n, rn, &sets_c);
        e_mov_reg(b, 0, rd, REG_X15);
        if (flags) emit_logic_flags(b, rd, REG_X17, !sets_c, nzl, cvl);
        return;
    }
    /* ADD/SUB reg/imm3 */
    if ((h & 0xf800u) == 0x1800u) {
        int sub = !!(h & 0x200u), imm = !!(h & 0x400u);
        if (imm) {
            if (sub) e_sub_imm(b, 0, flags, rd, rn, rm, 0);
            else e_add_imm(b, 0, flags, rd, rn, rm, 0);
        } else {
            if (sub) e_sub_reg(b, 0, flags, rd, rn, rm, 0, 0);
            else e_add_reg(b, 0, flags, rd, rn, rm, 0, 0);
        }
        return;
    }
    /* MOV/CMP/ADD/SUB imm8 */
    if ((h & 0xe000u) == 0x2000u) {
        rd = (h >> 8) & 7u;
        uint32_t imm = h & 255u;
        switch ((h >> 11) & 3u) {
        case 0: /* MOV */
            e_mov_imm32(b, rd, imm);
            if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl);
            break;
        case 1: e_cmp_imm(b, rd, imm); break;
        case 2: e_add_imm(b, 0, flags, rd, rd, imm, 0); break;
        case 3: e_sub_imm(b, 0, flags, rd, rd, imm, 0); break;
        }
        return;
    }
    /* ALU16 */
    if ((h & 0xfc00u) == 0x4000u) {
        unsigned op = (h >> 6) & 15u;
        switch (op) {
        case 0: e_and_reg(b, 0, rd, rd, rn); if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl); break;
        case 1: e_eor_reg(b, 0, rd, rd, rn); if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl); break;
        case 2: emit_var_shift(b, 0, rd, rd, rn, flags, nzl, cvl); break;
        case 3: emit_var_shift(b, 1, rd, rd, rn, flags, nzl, cvl); break;
        case 4: emit_var_shift(b, 2, rd, rd, rn, flags, nzl, cvl); break;
        case 5: e_adc(b, flags, rd, rd, rn); break;
        case 6: e_sbc(b, flags, rd, rd, rn); break;
        case 7: emit_var_shift(b, 3, rd, rd, rn, flags, nzl, cvl); break;
        case 8: e_and_reg(b, 0, REG_X15, rd, rn); emit_logic_flags(b, REG_X15, 0, 1, nzl, cvl); break;
        case 9: e_sub_reg(b, 0, flags, rd, REG_ZR, rn, 0, 0); break;
        case 10: e_cmp_reg(b, rd, rn); break;
        case 11: e_add_reg(b, 0, 1, REG_ZR, rd, rn, 0, 0); break;
        case 12: e_orr_reg(b, 0, rd, rd, rn); if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl); break;
        case 13: e_madd(b, 0, rd, rd, rn, REG_ZR); if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl); break;
        case 14: e_bic_reg(b, 0, rd, rd, rn); if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl); break;
        default: e_mvn_reg(b, 0, rd, rn); if (flags) emit_logic_flags(b, rd, 0, 1, nzl, cvl); break;
        }
        return;
    }
    /* High-reg ADD/CMP/MOV, BX/BLX */
    if ((h & 0xfc00u) == 0x4400u) {
        rd = (h & 7u) | ((h >> 4) & 8u);
        rm = (h >> 3) & 15u;
        unsigned op = (h >> 8) & 3u;
        if (op == 0) {
            unsigned a = get_reg_or_pc(b, rd, in->pc + 4u, REG_X15);
            unsigned s = get_reg_or_pc(b, rm, in->pc + 4u, REG_X16);
            if (rd == 15u) {
                e_add_reg(b, 0, 0, REG_X15, a, s, 0, 0);
                e_bfc(b, REG_X15, 0, 1);
                emit_block_end_dyn(ctx, prefix + 1u);
            } else {
                e_add_reg(b, 0, 0, rd, a, s, 0, 0);
            }
        } else if (op == 1) {
            unsigned a = get_reg_or_pc(b, rd, in->pc + 4u, REG_X15);
            unsigned s = get_reg_or_pc(b, rm, in->pc + 4u, REG_X16);
            e_cmp_reg(b, a, s);
        } else if (op == 2) {
            unsigned s = get_reg_or_pc(b, rm, in->pc + 4u, REG_X15);
            if (rd == 15u) {
                if (s != REG_X15) e_mov_reg(b, 0, REG_X15, s);
                e_bfc(b, REG_X15, 0, 1);
                emit_block_end_dyn(ctx, prefix + 1u);
            } else {
                e_mov_reg(b, 0, rd, s);
            }
        } else {
            /* BX / BLX: check bit 0 before committing LR */
            uint32_t p_bad = emit_tbz_placeholder(b, rm, 0, 0);
            record_bail(ctx, p_bad, PATCH_TBZ, in->pc, prefix, in->itstate);
            e_mov_reg(b, 0, REG_X15, rm);
            e_bfc(b, REG_X15, 0, 1);
            if (h & 128u) e_mov_imm32(b, 14, (in->pc + 2u) | 1u);
            emit_block_end_dyn(ctx, prefix + 1u);
        }
        return;
    }
    /* LDR literal */
    if ((h & 0xf800u) == 0x4800u) {
        uint32_t addr = ((in->pc + 4u) & ~3u) + (h & 255u) * 4u;
        e_mov_imm32(b, REG_X15, addr);
        if (ctx->jit->fastmem_active && jit_const_readable(ctx->jit, addr, 4u)) {
            e_add_uxtw(b, REG_X15, REG_RDTBL, REG_X15);
            e_ldr_uimm(b, 2, (h >> 8) & 7u, REG_X15, 0);
        } else {
            emit_mem_read_prep(ctx, 4u, in->pc, prefix, in->itstate, 1);
            if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
            e_ldr_uimm(b, 2, (h >> 8) & 7u, REG_X15, 0);
        }
        return;
    }
    /* Load/store register offset */
    if ((h & 0xf000u) == 0x5000u) {
        unsigned op = (h >> 9) & 7u;
        unsigned sz = (op == 1 || op == 5 || op == 7) ? 2u : (op == 2 || op == 3 || op == 6) ? 1u : 4u;
        unsigned sz_l2 = (sz == 4u) ? 2u : (sz == 2u) ? 1u : 0u;
        int load = op >= 3u, sign = (op == 3u || op == 7u);
        e_add_reg(b, 0, 0, REG_X15, rn, rm, 0, 0);
        if (!load && sz == 4u) {
            emit_mem_store32(ctx, rd, in->pc, prefix, in->itstate);
        } else if (load) {
            emit_mem_read_prep(ctx, sz, in->pc, prefix, in->itstate, 1);
            if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
            if (sign) e_ldrs32_uimm(b, sz_l2, rd, REG_X15, 0);
            else e_ldr_uimm(b, sz_l2, rd, REG_X15, 0);
        } else {
            emit_mem_check(ctx, 1, sz, in->pc, prefix, in->itstate);
            e_str_uimm(b, sz_l2, rd, REG_X15, 0);
        }
        return;
    }
    /* Load/store imm5 */
    if ((h & 0xe000u) == 0x6000u || (h & 0xf000u) == 0x8000u) {
        unsigned sz = ((h & 0xf000u) == 0x8000u) ? 2u : (h & 0x1000u) ? 1u : 4u;
        unsigned sz_l2 = (sz == 4u) ? 2u : (sz == 2u) ? 1u : 0u;
        int load = !!(h & 0x800u);
        uint32_t off = ((h >> 6) & 31u) * sz;
        e_add_imm(b, 0, 0, REG_X15, rn, off, 0);
        if (!load && sz == 4u) {
            emit_mem_store32(ctx, rd, in->pc, prefix, in->itstate);
        } else if (load) {
            emit_mem_read_prep(ctx, sz, in->pc, prefix, in->itstate, 1);
            if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
            e_ldr_uimm(b, sz_l2, rd, REG_X15, 0);
        } else {
            emit_mem_check(ctx, 1, sz, in->pc, prefix, in->itstate);
            e_str_uimm(b, sz_l2, rd, REG_X15, 0);
        }
        return;
    }
    /* Load/store SP imm8 */
    if ((h & 0xf000u) == 0x9000u) {
        int load = !!(h & 0x800u);
        uint32_t off = (h & 255u) * 4u;
        e_add_imm(b, 0, 0, REG_X15, 13, off, 0);
        if (load) {
            emit_mem_read_prep(ctx, 4u, in->pc, prefix, in->itstate, 1);
            if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
            e_ldr_uimm(b, 2, (h >> 8) & 7u, REG_X15, 0);
        } else {
            emit_mem_check(ctx, 1, 4u, in->pc, prefix, in->itstate);
            e_str_uimm(b, 2, (h >> 8) & 7u, REG_X15, 0);
        }
        return;
    }
    /* ADR / ADD Rd, SP, #imm */
    if ((h & 0xf000u) == 0xa000u) {
        uint32_t imm = (h & 255u) * 4u;
        if (h & 0x800u) e_add_imm(b, 0, 0, (h >> 8) & 7u, 13, imm, 0);
        else e_mov_imm32(b, (h >> 8) & 7u, ((in->pc + 4u) & ~3u) + imm);
        return;
    }
    /* ADD/SUB SP, #imm7 */
    if ((h & 0xff00u) == 0xb000u) {
        uint32_t imm = (h & 127u) * 4u;
        if (h & 128u) e_sub_imm(b, 0, 0, 13, 13, imm, 0);
        else e_add_imm(b, 0, 0, 13, 13, imm, 0);
        return;
    }
    /* PUSH / POP */
    if ((h & 0xf600u) == 0xb400u) {
        int load = !!(h & 0x800u);
        uint32_t list = (h & 255u) | ((h & 256u) ? (load ? 0x8000u : 0x4000u) : 0u);
        emit_multiple(ctx, in, prefix, 13, list, load, !load, 1);
        return;
    }
    /* STMIA / LDMIA */
    if ((h & 0xf000u) == 0xc000u) {
        int load = !!(h & 0x800u);
        rn = (h >> 8) & 7u;
        int wb = !load || !(h & (1u << rn));
        emit_multiple(ctx, in, prefix, rn, h & 255u, load, 0, wb);
        return;
    }
    /* CBZ / CBNZ */
    if ((h & 0xf500u) == 0xb100u) {
        uint32_t target = in->pc + 4u + ((h >> 3) & 0x40u) + ((h >> 2) & 0x3eu);
        uint32_t p_taken = emit_cbz_placeholder(b, 0, rd, !!(h & 0x800u));
        emit_block_end_branch(ctx, in->pc + 2u, prefix + 1u, 0);
        patch_bcond(b, p_taken, buf_off(b));
        emit_block_end_branch(ctx, target, prefix + 1u, target == in->pc);
        return;
    }
    /* B.cond */
    if ((h & 0xf000u) == 0xd000u) {
        unsigned cc = (h >> 8) & 15u;
        int32_t off = (int32_t)(int8_t)(h & 255u) * 2;
        uint32_t target = in->pc + 4u + (uint32_t)off;
        uint32_t p_taken = emit_bcond_placeholder(b, cc);
        emit_block_end_branch(ctx, in->pc + 2u, prefix + 1u, 0);
        patch_bcond(b, p_taken, buf_off(b));
        emit_block_end_branch(ctx, target, prefix + 1u, target == in->pc);
        return;
    }
    /* B unconditional */
    if ((h & 0xf800u) == 0xe000u) {
        int32_t imm = ((int32_t)(h & 2047u) << 21) >> 20;
        uint32_t target = in->pc + 4u + (uint32_t)imm;
        emit_block_end_branch(ctx, target, prefix + 1u, target == in->pc);
        return;
    }
    /* SXTH/SXTB/UXTH/UXTB */
    if ((h & 0xff00u) == 0xb200u) {
        switch ((h >> 6) & 3u) {
        case 0: e_sxth(b, rd, rn); break;
        case 1: e_sxtb(b, rd, rn); break;
        case 2: e_uxth(b, rd, rn); break;
        default: e_uxtb(b, rd, rn); break;
        }
        return;
    }
    /* REV / REV16 / REVSH */
    if ((h & 0xff00u) == 0xba00u) {
        switch ((h >> 6) & 3u) {
        case 0: e_rev32(b, rd, rn); break;
        case 1: e_rev16(b, rd, rn); break;
        default: e_rev16(b, REG_X15, rn); e_sxth(b, rd, REG_X15); break;
        }
        return;
    }
    /* CPSID / CPSIE */
    if ((h & 0xffecu) == 0xb660u && (h & 3u)) {
        e_ldr_uimm(b, 2, REG_X15, REG_ARCH, OFF_ARCH_IPSR);
        uint32_t p_handler = emit_cbz_placeholder(b, 0, REG_X15, 1);
        e_ldr_uimm(b, 2, REG_X15, REG_ARCH, OFF_ARCH_CONTROL);
        uint32_t p_skip = emit_tbz_placeholder(b, REG_X15, 0, 1);
        patch_bcond(b, p_handler, buf_off(b));
        unsigned val = (h >> 4) & 1u;
        if (val) e_movz(b, 0, REG_X16, 1, 0);
        unsigned src = val ? REG_X16 : REG_ZR;
        if (h & 2u) e_str_uimm(b, 2, src, REG_ARCH, OFF_ARCH_PRIMASK);
        if (h & 1u) e_str_uimm(b, 2, src, REG_ARCH, OFF_ARCH_FAULTMASK);
        patch_tbz(b, p_skip, buf_off(b));
        return;
    }
    /* NOP */
}

/* --------------------------------------------------------------------------
 * Block-local single-precision VFP register cache (host s16..s31)
 *
 * Compile-time map guest s[r] -> host slot. Values are loaded lazily on read;
 * writes stay in the host register (dirty) until flushed. All cache code is
 * emitted on straight-line paths only (never inside IT members).
 * -------------------------------------------------------------------------- */
#define VC_HOST(slot) (16u + (unsigned)(slot))

static void vc_reset(jit_ctx *ctx) {
    memset(ctx->vc_slot_of, -1, sizeof(ctx->vc_slot_of));
    memset(ctx->vc_guest_of, -1, sizeof(ctx->vc_guest_of));
    memset(ctx->vc_dirty, 0, sizeof(ctx->vc_dirty));
    ctx->vc_pin = 0;
    ctx->vc_next = 0;
    ctx->vc_on = 1;
}

/* Write back every dirty slot to cpu->s (slots stay cached, now clean). */
static void vc_flush(jit_ctx *ctx) {
    for (unsigned slot = 0; slot < M8_JIT_VC_SLOTS; slot++) {
        if (!ctx->vc_dirty[slot]) continue;
        e_str_s_uimm(&ctx->b, VC_HOST(slot), REG_CPU,
                     OFF_CPU_S((unsigned)ctx->vc_guest_of[slot]));
        ctx->vc_dirty[slot] = 0;
    }
}

/* Forget the cached copy of s[r]; the caller has made memory authoritative. */
static void vc_drop(jit_ctx *ctx, unsigned r) {
    if (r >= 32u || ctx->vc_slot_of[r] < 0) return;
    unsigned slot = (unsigned)ctx->vc_slot_of[r];
    ctx->vc_slot_of[r] = -1;
    ctx->vc_guest_of[slot] = -1;
    ctx->vc_dirty[slot] = 0;
    ctx->vc_pin &= ~(1u << slot);
}

/* Callers flush first: dropping never discards a dirty value. */
static void vc_drop_all(jit_ctx *ctx) {
    for (unsigned r = 0; r < 32u; r++) vc_drop(ctx, r);
}

static unsigned vc_alloc(jit_ctx *ctx) {
    for (unsigned slot = 0; slot < M8_JIT_VC_SLOTS; slot++) {
        if (ctx->vc_guest_of[slot] < 0) return slot;
    }
    for (unsigned k = 0; k < M8_JIT_VC_SLOTS; k++) {
        unsigned slot = (ctx->vc_next + k) & (M8_JIT_VC_SLOTS - 1u);
        if (ctx->vc_pin & (1u << slot)) continue;
        unsigned g = (unsigned)ctx->vc_guest_of[slot];
        if (ctx->vc_dirty[slot]) {
            e_str_s_uimm(&ctx->b, VC_HOST(slot), REG_CPU, OFF_CPU_S(g));
        }
        vc_drop(ctx, g);
        ctx->vc_next = (slot + 1u) & (M8_JIT_VC_SLOTS - 1u);
        return slot;
    }
    /* Unreachable: at most 4 slots are pinned by one instruction. */
    ctx->b.overflow = 1;
    return 0;
}

static unsigned vc_map(jit_ctx *ctx, unsigned r, int load) {
    if (ctx->vc_slot_of[r] >= 0) {
        unsigned slot = (unsigned)ctx->vc_slot_of[r];
        ctx->vc_pin |= 1u << slot;
        return slot;
    }
    unsigned slot = vc_alloc(ctx);
    if (load) e_ldr_s_uimm(&ctx->b, VC_HOST(slot), REG_CPU, OFF_CPU_S(r));
    ctx->vc_slot_of[r] = (int8_t)slot;
    ctx->vc_guest_of[slot] = (int8_t)r;
    ctx->vc_dirty[slot] = 0;
    ctx->vc_pin |= 1u << slot;
    return slot;
}

/* Host s-register holding guest s[r] (loaded on first use). */
static unsigned vc_read(jit_ctx *ctx, unsigned r) {
    return VC_HOST(vc_map(ctx, r, 1));
}

/* Host s-register to receive a new value of guest s[r]; the emitted op that
 * follows must write it unconditionally. */
static unsigned vc_def(jit_ctx *ctx, unsigned r) {
    unsigned slot = vc_map(ctx, r, 0);
    ctx->vc_dirty[slot] = 1;
    return VC_HOST(slot);
}

/* Operand helpers. `vc` selects cached single-precision access; otherwise
 * cpu->s memory is used (flushed beforehand) and cached copies of written
 * words are dropped. Indices are single-precision word indices. */
static unsigned vf_src(jit_ctx *ctx, int vc, int dp, unsigned scratch, unsigned idx) {
    if (vc && !dp) return vc_read(ctx, idx);
    e_fp_load(&ctx->b, dp, scratch, REG_CPU, OFF_CPU_S(idx));
    return scratch;
}
static unsigned vf_dst(jit_ctx *ctx, int vc, int dp, unsigned scratch, unsigned idx) {
    if (vc && !dp) return vc_def(ctx, idx);
    return scratch;
}
static void vf_commit(jit_ctx *ctx, int vc, int dp, unsigned host, unsigned idx) {
    if (vc && !dp) return;
    e_fp_store(&ctx->b, dp, host, REG_CPU, OFF_CPU_S(idx));
    vc_drop(ctx, idx);
    if (dp) vc_drop(ctx, idx + 1u);
}
static void vf_read_gpr(jit_ctx *ctx, int vc, unsigned rt, unsigned idx) {
    if (vc) e_fmov_w_s(&ctx->b, rt, vc_read(ctx, idx));
    else e_ldr_uimm(&ctx->b, 2, rt, REG_CPU, OFF_CPU_S(idx));
}
static void vf_write_gpr(jit_ctx *ctx, int vc, unsigned idx, unsigned rt) {
    if (vc) {
        e_fmov_s_w(&ctx->b, vc_def(ctx, idx), rt);
    } else {
        e_str_uimm(&ctx->b, 2, rt, REG_CPU, OFF_CPU_S(idx));
        vc_drop(ctx, idx);
    }
}

static int jit_is_vfp_word(uint32_t w) {
    return (((w >> 24) & 0xfeu) == 0xecu || (w >> 24) == 0xeeu || (w >> 24) == 0xfeu) &&
           (((w >> 8) & 15u) == 10u || ((w >> 8) & 15u) == 11u);
}

/* Whether emitting `in` now may record a bail site (exit before effects). */
static int jit_insn_may_bail(const jit_ctx *ctx, const jit_insn *in) {
    if (!in->can_bail) return 0;
    if (in->width != 4u || !jit_is_vfp_word(in->w)) return 1;
    if (!ctx->fpca_checked) return 1; /* FPCA gate */
    uint32_t w = in->w;
    if ((w & 0xffe00fd0u) == 0xec400a10u || (w & 0xffe00fd0u) == 0xec400b10u) return 0;
    return (w >> 24) == 0xecu || (w >> 24) == 0xedu; /* VLDR/VSTR/VLDM/VSTM bounds */
}

/* --------------------------------------------------------------------------
 * VFP Emitter (s[0..31] in cpu->s, gated on arch->control & 4)
 * -------------------------------------------------------------------------- */
static unsigned vfp_reg(uint32_t w, int dp, unsigned which) {
    unsigned d = (w >> 12) & 15u, n = (w >> 16) & 15u, m = w & 15u;
    if (dp) { d |= (w >> 18) & 16u; n |= (w >> 3) & 16u; m |= (w >> 1) & 16u; }
    else { d = d * 2u + ((w >> 22) & 1u); n = n * 2u + ((w >> 7) & 1u); m = m * 2u + ((w >> 5) & 1u); }
    return which == 0 ? d : which == 1 ? n : m;
}

static void emit_vfp(jit_ctx *ctx, const jit_insn *in, uint32_t prefix) {
    jit_buf *b = &ctx->b;
    uint32_t w = in->w;
    int dp = ((w >> 8) & 15u) == 11u;
    unsigned d = vfp_reg(w, dp, 0), n = vfp_reg(w, dp, 1), m = vfp_reg(w, dp, 2);
    /* Word-access cache eligibility (straight-line, outside IT). */
    int vcw = ctx->vc_on && !in->itstate;
    ctx->vc_pin = 0;

    /* Gate ALL VFP instructions on arch->control & 4 (FPCA).
     * Once verified unconditionally (outside IT), skip for the rest of the
     * block because MSR CONTROL is never emitted mid-block. */
    if (!ctx->fpca_checked) {
        e_ldr_uimm(b, 2, REG_X15, REG_ARCH, OFF_ARCH_CONTROL);
        uint32_t p_fpca = emit_tbz_placeholder(b, REG_X15, 2, 0);
        record_bail(ctx, p_fpca, PATCH_TBZ, in->pc, prefix, in->itstate);
        if (!in->itstate) ctx->fpca_checked = 1;
    }

    /* VMRS / VMSR */
    if ((w & 0xffe00fffu) == 0xeee00a10u) {
        unsigned rt = (w >> 12) & 15u;
        if (w & (1u << 20)) {
            emit_fpsr_sync(b, 1);
            e_ldr_uimm(b, 2, REG_X15, REG_CPU, OFF_CPU_FPSCR);
            if (rt == 15u) e_msr_nzcv(b, REG_X15);
            else e_mov_reg(b, 0, rt, REG_X15);
        } else {
            /* VMSR FPSCR, Rt: mask 0xf7c0009f, clear FPSR, update FPCR[25:22] */
            e_mov_imm32(b, REG_X16, 0xf7c0009fu);
            e_and_reg(b, 0, REG_X15, rt, REG_X16);
            e_str_uimm(b, 2, REG_X15, REG_CPU, OFF_CPU_FPSCR);
            e_msr_fpsr(b, REG_ZR);
            e_mrs_fpcr(b, REG_X16);
            e_bfc(b, REG_X16, 22, 4);
            e_ubfx(b, REG_X15, REG_X15, 22, 4);
            e_bfi(b, 1, REG_X16, REG_X15, 22, 4);
            e_msr_fpcr(b, REG_X16);
        }
        return;
    }
    /* VMOV S <-> R */
    if ((w & 0xffe00f7fu) == 0xee000a10u) {
        unsigned s = ((w >> 16) & 15u) * 2u + ((w >> 7) & 1u), rt = (w >> 12) & 15u;
        if (w & (1u << 20)) vf_read_gpr(ctx, vcw, rt, s);
        else vf_write_gpr(ctx, vcw, s, rt);
        return;
    }
    /* VMOV D[i] <-> R */
    if ((w & 0xffc00f7fu) == 0xee000b10u) {
        unsigned dn = ((w >> 16) & 15u) | ((w >> 3) & 16u), rt = (w >> 12) & 15u;
        unsigned idx = dn * 2u + ((w >> 21) & 1u);
        if (w & (1u << 20)) vf_read_gpr(ctx, vcw, rt, idx);
        else vf_write_gpr(ctx, vcw, idx, rt);
        return;
    }
    /* VMOV 2xR <-> 2xS / D */
    if ((w & 0xffe00fd0u) == 0xec400a10u || (w & 0xffe00fd0u) == 0xec400b10u) {
        unsigned rt = (w >> 12) & 15u, rt2 = (w >> 16) & 15u, idx = dp ? m * 2u : m;
        if (w & (1u << 20)) {
            vf_read_gpr(ctx, vcw, rt, idx);
            vf_read_gpr(ctx, vcw, rt2, idx + 1u);
        } else {
            vf_write_gpr(ctx, vcw, idx, rt);
            vf_write_gpr(ctx, vcw, idx + 1u, rt2);
        }
        return;
    }
    /* VLDR / VSTR / VLDM / VSTM / VPUSH / VPOP */
    if ((w >> 24) == 0xecu || (w >> 24) == 0xedu) {
        int p = (w >> 24) & 1, u = (w >> 23) & 1, wb = (w >> 21) & 1, load = (w >> 20) & 1;
        unsigned rn = (w >> 16) & 15u, imm = w & 255u, first = dp ? d * 2u : d;
        unsigned count = (p && !wb) ? (dp ? 2u : 1u) : imm;
        int single = vcw && count == 1u && !dp;
        uint32_t off = imm * 4u;
        /* Bail-capable: the block loop already flushed; keep memory exact. */
        vc_flush(ctx);
        int vfp_const = 0;
        if (rn == 15u) {
            uint32_t base = (in->pc + 4u) & ~3u;
            uint32_t addr = u ? base + off : base - off;
            e_mov_imm32(b, REG_X15, addr);
            if (load && ctx->jit->fastmem_active && jit_const_readable(ctx->jit, addr, count * 4u))
                vfp_const = 1;
        } else if (p && !wb) {
            if (u) e_add_imm(b, 0, 0, REG_X15, rn, off, 0);
            else e_sub_imm(b, 0, 0, REG_X15, rn, off, 0);
        } else if (u) {
            e_mov_reg(b, 0, REG_X15, rn);
        } else {
            e_sub_imm(b, 0, 0, REG_X15, rn, off, 0);
        }
        if (vfp_const) {
            e_add_uxtw(b, REG_X15, REG_RDTBL, REG_X15);
            if (single) {
                e_ldr_s_uimm(b, vc_def(ctx, first), REG_X15, 0);
            } else {
                for (unsigned i = 0; i < count; i++) {
                    e_ldr_uimm(b, 2, REG_X16, REG_X15, i * 4u);
                    e_str_uimm(b, 2, REG_X16, REG_CPU, OFF_CPU_S(first + i));
                    vc_drop(ctx, first + i);
                }
            }
        } else if (single && load) {
            emit_mem_read_prep(ctx, 4u, in->pc, prefix, in->itstate, 1);
            unsigned sd = vc_def(ctx, first);
            if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
            e_ldr_s_uimm(b, sd, REG_X15, 0);
        } else {
            emit_mem_check(ctx, !load, count * 4u, in->pc, prefix, in->itstate);
            if (single) {
                e_str_s_uimm(b, vc_read(ctx, first), REG_X15, 0);
            } else {
                for (unsigned i = 0; i < count; i++) {
                    if (load) {
                        e_ldr_uimm(b, 2, REG_X16, REG_X15, i * 4u);
                        e_str_uimm(b, 2, REG_X16, REG_CPU, OFF_CPU_S(first + i));
                        vc_drop(ctx, first + i);
                    } else {
                        e_ldr_uimm(b, 2, REG_X16, REG_CPU, OFF_CPU_S(first + i));
                        e_str_uimm(b, 2, REG_X16, REG_X15, i * 4u);
                    }
                }
            }
        }
        if (wb) {
            if (u) e_add_imm(b, 0, 0, rn, rn, off, 0);
            else e_sub_imm(b, 0, 0, rn, rn, off, 0);
        }
        return;
    }

    unsigned major = (w >> 20) & 11u, sub = (w >> 16) & 15u;
    int bit6 = !!(w & 64u);
    unsigned di = dp ? d * 2u : d;
    unsigned ni = dp ? n * 2u : n;
    unsigned mi = dp ? m * 2u : m;
    /* Data ops: cache only pure single-precision forms. Double-precision and
     * F32<->F64 conversions run from memory after a full write-back. */
    int f64cvt = (w >> 24) != 0xfeu && major == 11u && bit6 && sub == 7u && (w & 128u);
    int vc = vcw && !dp && !f64cvt;
    if (!vc) vc_flush(ctx);

    /* ARMv8-M / FPv5: VSEL, VMAXNM, VMINNM, VRINT[ANPM], VCVT[ANPM] */
    if ((w >> 24) == 0xfeu) {
        if (!(w & (1u << 23)) && !bit6) {
            static const unsigned vsel_cc[4] = { CC_EQ, CC_VS, CC_GE, CC_GT };
            unsigned hn = vf_src(ctx, vc, dp, 0, ni);
            unsigned hm = vf_src(ctx, vc, dp, 1, mi);
            unsigned hd = vf_dst(ctx, vc, dp, 0, di);
            e_fcsel(b, dp, hd, hn, hm, vsel_cc[(w >> 20) & 3u]);
            vf_commit(ctx, vc, dp, hd, di);
            return;
        }
        if (major == 8u) {
            unsigned hn = vf_src(ctx, vc, dp, 0, ni);
            unsigned hm = vf_src(ctx, vc, dp, 1, mi);
            unsigned hd = vf_dst(ctx, vc, dp, 0, di);
            if (bit6) e_fminnm(b, dp, hd, hn, hm);
            else e_fmaxnm(b, dp, hd, hn, hm);
            vf_commit(ctx, vc, dp, hd, di);
            emit_fpsr_sync(b, 0);
            return;
        }
        if (major == 11u && bit6) {
            static const unsigned rmodes[4] = { 4, 0, 1, 2 }; /* A, N, P, M */
            unsigned rmode = rmodes[sub & 3u];
            if (sub >= 8u && sub <= 11u && !(w & 128u)) {
                unsigned hm = vf_src(ctx, vc, dp, 0, mi);
                unsigned hd = vf_dst(ctx, vc, dp, 0, di);
                e_frint(b, dp, rmode, hd, hm);
                vf_commit(ctx, vc, dp, hd, di);
                return;
            }
            if (sub >= 12u) {
                unsigned sd_idx = vfp_reg(w, 0, 0);
                int uns = !(w & 128u);
                unsigned hm = vf_src(ctx, vc, dp, 0, mi);
                e_fcvt_rmode(b, dp, rmode, uns, REG_X15, hm);
                vf_write_gpr(ctx, vc, sd_idx, REG_X15);
                emit_fpsr_sync(b, 0);
                return;
            }
        }
        return;
    }

    /* Arithmetic & FMA */
    if (major <= 3u || major == 8u || major == 9u || major == 10u) {
        unsigned hn = vf_src(ctx, vc, dp, 0, ni);
        unsigned hm = vf_src(ctx, vc, dp, 1, mi);
        unsigned hd;
        if (major <= 1u) {
            /* Unfused VMLA/VMLS/VNMLA/VNMLS matching thumb-interpreter.c:450 */
            unsigned hacc = vf_src(ctx, vc, dp, 2, di);
            e_fmul(b, dp, 0, hn, hm);
            if (bit6) e_fneg(b, dp, 0, 0);
            if (major == 1u) { e_fneg(b, dp, 2, hacc); hacc = 2; }
            hd = vf_dst(ctx, vc, dp, 0, di);
            e_fadd(b, dp, hd, hacc, 0);
        } else if (major == 2u) {
            hd = vf_dst(ctx, vc, dp, 0, di);
            if (bit6) e_fnmul(b, dp, hd, hn, hm);
            else e_fmul(b, dp, hd, hn, hm);
        } else if (major == 3u) {
            hd = vf_dst(ctx, vc, dp, 0, di);
            if (bit6) e_fsub(b, dp, hd, hn, hm);
            else e_fadd(b, dp, hd, hn, hm);
        } else if (major == 8u) {
            hd = vf_dst(ctx, vc, dp, 0, di);
            e_fdiv(b, dp, hd, hn, hm);
        } else {
            /* Fused VFMA/VFMS/VFNMA/VFNMS matching thumb-interpreter.c:453 */
            unsigned hacc = vf_src(ctx, vc, dp, 2, di);
            hd = vf_dst(ctx, vc, dp, 0, di);
            if (major == 10u) {
                if (!bit6) e_fmadd(b, dp, hd, hn, hm, hacc);  /* +d + n*m */
                else e_fmsub(b, dp, hd, hn, hm, hacc);        /* +d - n*m */
            } else { /* major == 9u */
                if (!bit6) e_fnmsub(b, dp, hd, hn, hm, hacc); /* -d + n*m */
                else e_fnmadd(b, dp, hd, hn, hm, hacc);       /* -d - n*m */
            }
        }
        vf_commit(ctx, vc, dp, hd, di);
        emit_fpsr_sync(b, 0);
        return;
    }

    /* VMOV immediate */
    if (!(w & 0xe0u)) {
        unsigned imm = ((w >> 12) & 0xf0u) | (w & 15u);
        if (dp) {
            uint64_t r = (uint64_t)((imm & 128u ? 0x8000u : 0u) |
                         (imm & 64u ? 0x3fc0u : 0x4000u) | (imm & 63u)) << 48;
            e_mov_imm64(b, REG_X15, r);
            e_fmov_d_x(b, 0, REG_X15);
            e_stur_d(b, 0, REG_CPU, (int32_t)OFF_CPU_S(di));
            vc_drop(ctx, di);
            vc_drop(ctx, di + 1u);
        } else {
            uint32_t r = ((imm & 128u ? 0x8000u : 0u) |
                         (imm & 64u ? 0x3e00u : 0x4000u) | ((imm & 63u) << 3)) << 16;
            e_mov_imm32(b, REG_X15, r);
            vf_write_gpr(ctx, vc, di, REG_X15);
        }
        return;
    }

    if (sub == 0u) {
        /* VMOV / VABS */
        unsigned hm = vf_src(ctx, vc, dp, 0, mi);
        unsigned hd = vf_dst(ctx, vc, dp, 0, di);
        if (w & 128u) e_fabs(b, dp, hd, hm);
        else if (hd != hm) e_fmov_reg(b, dp, hd, hm);
        vf_commit(ctx, vc, dp, hd, di);
        return;
    }
    if (sub == 1u) {
        /* VNEG / VSQRT */
        unsigned hm = vf_src(ctx, vc, dp, 0, mi);
        unsigned hd = vf_dst(ctx, vc, dp, 0, di);
        if (w & 128u) { e_fsqrt(b, dp, hd, hm); vf_commit(ctx, vc, dp, hd, di); emit_fpsr_sync(b, 0); }
        else { e_fneg(b, dp, hd, hm); vf_commit(ctx, vc, dp, hd, di); }
        return;
    }
    if (sub == 4u || sub == 5u) {
        /* VCMP / VCMPE: preserve integer host NZCV! */
        e_mrs_nzcv(b, REG_X16);
        unsigned hd = vf_src(ctx, vc, dp, 0, di);
        unsigned hm = (sub == 4u) ? vf_src(ctx, vc, dp, 1, mi) : 1u;
        e_fcmp(b, dp, hd, hm, sub == 5u, !!(w & 128u));
        e_mrs_nzcv(b, REG_X17);
        e_ldr_uimm(b, 2, REG_X15, REG_CPU, OFF_CPU_FPSCR);
        e_ubfx(b, REG_X17, REG_X17, 28, 4);
        e_bfi(b, 0, REG_X15, REG_X17, 28, 4);
        e_str_uimm(b, 2, REG_X15, REG_CPU, OFF_CPU_FPSCR);
        e_msr_nzcv(b, REG_X16);
        emit_fpsr_sync(b, 0);
        return;
    }
    if (sub == 6u || (sub == 7u && !(w & 128u))) {
        /* VRINTZ / VRINTR / VRINTX */
        unsigned rmode = (sub == 6u && (w & 128u)) ? 3u : (sub == 7u ? 6u : 7u);
        unsigned hm = vf_src(ctx, vc, dp, 0, mi);
        unsigned hd = vf_dst(ctx, vc, dp, 0, di);
        e_frint(b, dp, rmode, hd, hm);
        vf_commit(ctx, vc, dp, hd, di);
        emit_fpsr_sync(b, 0);
        return;
    }
    if (sub == 7u) {
        /* VCVT.F64.F32 / VCVT.F32.F64 (uncached: flushed above) */
        unsigned dest = vfp_reg(w, !dp, 0);
        unsigned dest_idx = !dp ? dest * 2u : dest;
        e_fp_load(b, dp, 0, REG_CPU, OFF_CPU_S(mi));
        if (dp) e_fcvt_s_d(b, 0, 0);
        else e_fcvt_d_s(b, 0, 0);
        vf_commit(ctx, 0, !dp, 0, dest_idx);
        emit_fpsr_sync(b, 0);
        return;
    }
    if (sub == 8u) {
        /* VCVT.F32/F64.S32/U32 */
        vf_read_gpr(ctx, vc, REG_X15, vfp_reg(w, 0, 2));
        unsigned hd = vf_dst(ctx, vc, dp, 0, di);
        if (w & 128u) e_scvtf(b, dp, hd, REG_X15);
        else e_ucvtf(b, dp, hd, REG_X15);
        vf_commit(ctx, vc, dp, hd, di);
        emit_fpsr_sync(b, 0);
        return;
    }
    if (sub == 12u || sub == 13u) {
        /* VCVT[R].U32/S32.F32/F64 */
        unsigned dest_idx = vfp_reg(w, 0, 0);
        unsigned hm = vf_src(ctx, vc, dp, 0, mi);
        unsigned src = hm;
        if (!(w & 128u)) {
            /* Respect FPSCR.RMode (already loaded in host FPCR) and raise IXC */
            e_frint(b, dp, 6u, 0, hm);
            src = 0;
        }
        if (sub == 12u) e_fcvtzu(b, dp, REG_X15, src);
        else e_fcvtzs(b, dp, REG_X15, src);
        vf_write_gpr(ctx, vc, dest_idx, REG_X15);
        emit_fpsr_sync(b, 0);
        return;
    }
    if (sub == 10u || sub == 11u || sub == 14u || sub == 15u) {
        /* Fixed-point VCVT (32-bit float<->fixed, 16-bit fixed->float). */
        unsigned bits = (w & 128u) ? 32u : 16u;
        unsigned imm = (w & 15u) * 2u + ((w >> 5) & 1u);
        unsigned frac = bits - imm;
        int uns = !!(sub & 1u);
        if (sub & 4u) {
            unsigned hd = vf_src(ctx, vc, dp, 0, di);
            if (frac == 0u) {
                if (uns) e_fcvtzu(b, dp, REG_X15, hd);
                else e_fcvtzs(b, dp, REG_X15, hd);
            } else {
                if (uns) e_fcvtzu_fix(b, dp, REG_X15, hd, frac);
                else e_fcvtzs_fix(b, dp, REG_X15, hd, frac);
            }
            if (!dp) {
                vf_write_gpr(ctx, vc, di, REG_X15);
            } else {
                if (!uns) e_sxtw(b, REG_X15, REG_X15);
                e_fmov_d_x(b, 0, REG_X15);
                vf_commit(ctx, vc, 1, 0, di);
            }
            emit_fpsr_sync(b, 0);
        } else {
            if (!dp) vf_read_gpr(ctx, vc, REG_X15, di);
            else e_ldr_uimm(b, 2, REG_X15, REG_CPU, OFF_CPU_S(di));
            if (bits == 16u) {
                if (uns) e_uxth(b, REG_X15, REG_X15);
                else e_sxth(b, REG_X15, REG_X15);
            }
            unsigned hd = vf_dst(ctx, vc, dp, 0, di);
            if (frac == 0u) {
                if (uns) e_ucvtf(b, dp, hd, REG_X15);
                else e_scvtf(b, dp, hd, REG_X15);
            } else {
                if (uns) e_ucvtf_fix(b, dp, hd, REG_X15, frac);
                else e_scvtf_fix(b, dp, hd, REG_X15, frac);
            }
            vf_commit(ctx, vc, dp, hd, di);
            emit_fpsr_sync(b, 0);
        }
        return;
    }
}

/* --------------------------------------------------------------------------
 * Thumb-32 Emitter
 * -------------------------------------------------------------------------- */
static void emit_data32_op(jit_buf *b, unsigned op, unsigned rd, unsigned rn,
                           unsigned b_reg, unsigned carry_reg, int carry_from_old,
                           int flags, int nz_live, int cv_live) {
    int test = (rd == 15u);
    unsigned out = test ? REG_X15 : rd;
    switch (op) {
    case 0: e_and_reg(b, 0, out, rn, b_reg); break;
    case 1: e_bic_reg(b, 0, out, rn, b_reg); break;
    case 2: if (rn == 15u) e_mov_reg(b, 0, out, b_reg); else e_orr_reg(b, 0, out, rn, b_reg); break;
    case 3: if (rn == 15u) e_mvn_reg(b, 0, out, b_reg); else e_orn_reg(b, 0, out, rn, b_reg); break;
    case 4: e_eor_reg(b, 0, out, rn, b_reg); break;
    case 8: e_add_reg(b, 0, flags, out, rn, b_reg, 0, 0); return;
    case 10: e_adc(b, flags, out, rn, b_reg); return;
    case 11: e_sbc(b, flags, out, rn, b_reg); return;
    case 13: e_sub_reg(b, 0, flags, out, rn, b_reg, 0, 0); return;
    case 14: e_sub_reg(b, 0, flags, out, b_reg, rn, 0, 0); return;
    default: return;
    }
    if (flags) emit_logic_flags(b, out, carry_reg, carry_from_old, nz_live, cv_live);
}

/* Set Q flag (bit 27 of w24) if signed 64-bit value in xReg overflows int32_t.
 * Clobbers x17. Does NOT touch NZCV. */
static void emit_q_check(jit_buf *b, unsigned xreg) {
    e_sxtw(b, REG_X17, xreg);
    e_eor_reg(b, 1, REG_X17, REG_X17, xreg);
    uint32_t p_ok = emit_cbz_placeholder(b, 1, REG_X17, 0);
    e_mov_imm32(b, REG_X17, 0x08000000u);
    e_orr_reg(b, 0, REG_XPSR, REG_XPSR, REG_X17);
    patch_bcond(b, p_ok, buf_off(b));
}

static void emit_thumb32(jit_ctx *ctx, const jit_insn *in, uint32_t prefix) {
    jit_buf *b = &ctx->b;
    uint32_t w = in->w, h = w >> 16, l = w & 65535u;
    unsigned rn = h & 15u, rd = (l >> 8) & 15u, rm = l & 15u, rt = l >> 12;
    int nzl = in->nz_live, cvl = in->cv_live;

    /* VFP */
    if ((((w >> 24) & 0xfeu) == 0xecu || (w >> 24) == 0xeeu || (w >> 24) == 0xfeu) &&
        (((w >> 8) & 15u) == 10u || ((w >> 8) & 15u) == 11u)) {
        emit_vfp(ctx, in, prefix);
        return;
    }
    /* NOP */
    if (w == 0xf3af8000u) return;
    /* CLREX */
    if ((w & 0xfffffff0u) == 0xf3bf8f20u) {
        e_str_uimm(b, 2, REG_ZR, REG_ARCH, OFF_ARCH_EXCL_VALID);
        return;
    }
    /* DSB / DMB / ISB */
    if ((w & 0xfffffff0u) == 0xf3bf8f40u || (w & 0xfffffff0u) == 0xf3bf8f50u ||
        (w & 0xfffffff0u) == 0xf3bf8f60u) {
        return;
    }

    /* Branches: B.cond.W, B.W, BL.W */
    if ((h & 0xf800u) == 0xf000u && (l & 0x8000u)) {
        unsigned s = (h >> 10) & 1u, j1 = (l >> 13) & 1u, j2 = (l >> 11) & 1u;
        if ((l & 0xd000u) == 0x8000u) {
            unsigned cond = (h >> 6) & 15u;
            uint32_t raw = (s << 20) | (j2 << 19) | (j1 << 18) | ((h & 63u) << 12) | ((l & 2047u) << 1);
            int32_t off = ((int32_t)raw << 11) >> 11;
            uint32_t target = in->pc + 4u + (uint32_t)off;
            uint32_t p_taken = emit_bcond_placeholder(b, cond);
            emit_block_end_branch(ctx, in->pc + 4u, prefix + 1u, 0);
            patch_bcond(b, p_taken, buf_off(b));
            emit_block_end_branch(ctx, target, prefix + 1u, target == in->pc);
            return;
        }
        uint32_t raw = (s << 24) | ((!(j1 ^ s)) << 23) | ((!(j2 ^ s)) << 22) |
                       ((h & 1023u) << 12) | ((l & 2047u) << 1);
        int32_t off = ((int32_t)raw << 7) >> 7;
        uint32_t target = in->pc + 4u + (uint32_t)off;
        if (l & 0x4000u) e_mov_imm32(b, 14, (in->pc + 4u) | 1u);
        emit_block_end_branch(ctx, target, prefix + 1u, target == in->pc);
        return;
    }

    /* Shifted-reg ALU / PKHBT / PKHTB */
    if ((h & 0xfe00u) == 0xea00u && !(l & 0x8000u)) {
        unsigned op = (h >> 5) & 15u, type = (l >> 4) & 3u;
        unsigned n = ((l >> 12) & 7u) * 4u + ((l >> 6) & 3u);
        int sets_c = 0;
        emit_imm_shift(b, type, n, rm, &sets_c);
        if (op == 6u) { /* PKHBT / PKHTB */
            if (type == 2u) {
                e_mov_reg(b, 0, rd, rn);
                e_bfi(b, 0, rd, REG_X15, 0, 16);
            } else {
                e_mov_reg(b, 0, rd, rn);
                e_lsr_imm(b, 0, REG_X15, REG_X15, 16);
                e_bfi(b, 0, rd, REG_X15, 16, 16);
            }
            return;
        }
        emit_data32_op(b, op, rd, rn, REG_X15, REG_X17, !sets_c, !!(h & 16u), nzl, cvl);
        return;
    }

    /* Modified-imm ALU */
    if ((h & 0xfa00u) == 0xf000u && !(l & 0x8000u)) {
        unsigned imm = ((h >> 10) & 1u) * 2048u + ((l >> 12) & 7u) * 256u + (l & 255u);
        int sets_c = 0;
        uint32_t cval = 0;
        uint32_t val = expand_mod_imm(imm, &sets_c, &cval);
        e_mov_imm32(b, REG_X15, val);
        if (sets_c) e_mov_imm32(b, REG_X17, cval);
        emit_data32_op(b, (h >> 5) & 15u, rd, rn, REG_X15, REG_X17, !sets_c, !!(h & 16u), nzl, cvl);
        return;
    }

    /* ADDW / SUBW / ADR.W */
    if (((h & 0xfbf0u) == 0xf200u || (h & 0xfbf0u) == 0xf2a0u) && !(l & 0x8000u)) {
        uint32_t imm = ((h >> 10) & 1u) * 2048u + ((l >> 12) & 7u) * 256u + (l & 255u);
        int sub = !!(h & 128u);
        if (rn == 15u) {
            uint32_t base = (in->pc + 4u) & ~3u;
            e_mov_imm32(b, rd, sub ? base - imm : base + imm);
        } else {
            if (sub) e_sub_imm(b, 0, 0, rd, rn, imm, 0);
            else e_add_imm(b, 0, 0, rd, rn, imm, 0);
        }
        return;
    }

    /* MOVW / MOVT */
    if (((h & 0xfbf0u) == 0xf240u || (h & 0xfbf0u) == 0xf2c0u) && !(l & 0x8000u)) {
        uint16_t imm = (uint16_t)((h & 15u) * 4096u + ((h >> 10) & 1u) * 2048u +
                                  ((l >> 12) & 7u) * 256u + (l & 255u));
        if (h & 128u) e_movk(b, 0, rd, imm, 1);
        else e_movz(b, 0, rd, imm, 0);
        return;
    }

    /* SBFX / UBFX / BFI / BFC */
    if (((h & 0xfbf0u) == 0xf340u || (h & 0xfbf0u) == 0xf3c0u || (h & 0xfbf0u) == 0xf360u) && !(l & 0x8020u)) {
        unsigned pos = ((l >> 12) & 7u) * 4u + ((l >> 6) & 3u), n = (l & 31u) + 1u;
        if ((h & 0xfbf0u) == 0xf360u) {
            unsigned width = n - pos;
            if (rn == 15u) e_bfc(b, rd, pos, width);
            else e_bfi(b, 0, rd, rn, pos, width);
        } else if (h & 128u) {
            e_ubfx(b, rd, rn, pos, n);
        } else {
            e_sbfx(b, rd, rn, pos, n);
        }
        return;
    }

    /* SSAT / USAT */
    if (((h & 0xfbd0u) == 0xf300u || (h & 0xfbd0u) == 0xf380u) && !(l & 0x8020u)) {
        int uns = !!(h & 128u);
        unsigned n = (l & 31u) + (uns ? 0u : 1u);
        unsigned shift = ((l >> 12) & 7u) * 4u + ((l >> 6) & 3u);
        /* Shift source into w15 */
        if (shift == 0) e_mov_reg(b, 0, REG_X15, rn);
        else if (h & 32u) e_asr_imm(b, REG_X15, rn, shift);
        else e_lsl_imm(b, 0, REG_X15, rn, shift);

        /* Always preserve host NZCV around cmp in SSAT/USAT */
        e_mrs_nzcv(b, REG_X16);
        if (uns) {
            uint32_t hi = (1u << n) - 1u;
            /* Check < 0 */
            uint32_t p_neg = emit_tbz_placeholder(b, REG_X15, 31, 1);
            e_mov_imm32(b, REG_X17, hi);
            e_cmp_reg(b, REG_X15, REG_X17);
            uint32_t p_hi = emit_bcond_placeholder(b, CC_HI);
            e_mov_reg(b, 0, rd, REG_X15);
            uint32_t p_done = emit_b_placeholder(b);

            patch_tbz(b, p_neg, buf_off(b));
            e_mov_imm32(b, rd, 0);
            e_mov_imm32(b, REG_X17, 0x08000000u);
            e_orr_reg(b, 0, REG_XPSR, REG_XPSR, REG_X17);
            uint32_t p_done2 = emit_b_placeholder(b);

            patch_bcond(b, p_hi, buf_off(b));
            e_mov_reg(b, 0, rd, REG_X17);
            e_mov_imm32(b, REG_X17, 0x08000000u);
            e_orr_reg(b, 0, REG_XPSR, REG_XPSR, REG_X17);

            uint32_t end = buf_off(b);
            patch_b(b, p_done, end);
            patch_b(b, p_done2, end);
        } else if (n == 32u) {
            e_mov_reg(b, 0, rd, REG_X15);
        } else {
            int32_t hi = (int32_t)((1u << (n - 1u)) - 1u);
            int32_t lo = -hi - 1;
            e_mov_imm32(b, REG_X17, (uint32_t)lo);
            e_cmp_reg(b, REG_X15, REG_X17);
            uint32_t p_lt = emit_bcond_placeholder(b, CC_LT);
            e_mov_imm32(b, REG_X17, (uint32_t)hi);
            e_cmp_reg(b, REG_X15, REG_X17);
            uint32_t p_gt = emit_bcond_placeholder(b, CC_GT);
            e_mov_reg(b, 0, rd, REG_X15);
            uint32_t p_done = emit_b_placeholder(b);

            patch_bcond(b, p_lt, buf_off(b));
            e_mov_imm32(b, rd, (uint32_t)lo);
            e_mov_imm32(b, REG_X17, 0x08000000u);
            e_orr_reg(b, 0, REG_XPSR, REG_XPSR, REG_X17);
            uint32_t p_done2 = emit_b_placeholder(b);

            patch_bcond(b, p_gt, buf_off(b));
            e_mov_imm32(b, rd, (uint32_t)hi);
            e_mov_imm32(b, REG_X17, 0x08000000u);
            e_orr_reg(b, 0, REG_XPSR, REG_XPSR, REG_X17);

            uint32_t end = buf_off(b);
            patch_b(b, p_done, end);
            patch_b(b, p_done2, end);
        }
        e_msr_nzcv(b, REG_X16);
        return;
    }

    /* Single loads/stores */
    if ((h & 0xfe00u) == 0xf800u) {
        unsigned op = (h >> 4) & 31u, kind = (op >> 1) & 3u;
        int load = op & 1, sign = !!(op & 16u);
        unsigned sz = kind == 0u ? 1u : kind == 1u ? 2u : 4u;
        if (rt == 15u && sz != 4u) return; /* PLD/PLI hint = NOP */

        int wb = 0, pre = 1, up = 1, t32_const = 0;
        uint32_t imm_off = 0;
        if (rn == 15u) {
            uint32_t base = (in->pc + 4u) & ~3u;
            uint32_t addr = (h & 128u) ? base + (l & 4095u) : base - (l & 4095u);
            e_mov_imm32(b, REG_X15, addr);
            if (load && ctx->jit->fastmem_active && jit_const_readable(ctx->jit, addr, sz))
                t32_const = 1;
        } else if (h & 128u) {
            imm_off = l & 4095u;
            e_add_imm(b, 0, 0, REG_X15, rn, imm_off, 0);
        } else if (l & 0x800u) {
            pre = !!((l >> 10) & 1u);
            up = !!((l >> 9) & 1u);
            wb = !!(l & 256u);
            imm_off = l & 255u;
            if (pre) {
                if (up) e_add_imm(b, 0, 0, REG_X15, rn, imm_off, 0);
                else e_sub_imm(b, 0, 0, REG_X15, rn, imm_off, 0);
            } else {
                e_mov_reg(b, 0, REG_X15, rn);
            }
        } else {
            e_add_reg(b, 0, 0, REG_X15, rn, rm, 0, (l >> 4) & 3u);
        }

        if (!load && sz == 4u && !wb) {
            emit_mem_store32(ctx, rt, in->pc, prefix, in->itstate);
            return;
        }

        if (load) {
            if (t32_const) {
                e_add_uxtw(b, REG_X15, REG_RDTBL, REG_X15);
            } else {
                emit_mem_read_prep(ctx, sz, in->pc, prefix, in->itstate, 1);
                if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
            }
        } else {
            emit_mem_check(ctx, 1, sz, in->pc, prefix, in->itstate);
        }

        if (load) {
            if (rt == 15u) {
                e_ldr_uimm(b, 2, REG_X16, REG_X15, 0);
                uint32_t p_bad = emit_tbz_placeholder(b, REG_X16, 0, 0);
                record_bail(ctx, p_bad, PATCH_TBZ, in->pc, prefix, in->itstate);
                if (wb) {
                    if (up) e_add_imm(b, 0, 0, rn, rn, imm_off, 0);
                    else e_sub_imm(b, 0, 0, rn, rn, imm_off, 0);
                }
                e_mov_reg(b, 0, REG_X15, REG_X16);
                e_bfc(b, REG_X15, 0, 1);
                emit_block_end_dyn(ctx, prefix + 1u);
            } else {
                if (sign) e_ldrs32_uimm(b, kind, REG_X16, REG_X15, 0);
                else e_ldr_uimm(b, kind, REG_X16, REG_X15, 0);
                if (wb) {
                    if (up) e_add_imm(b, 0, 0, rn, rn, imm_off, 0);
                    else e_sub_imm(b, 0, 0, rn, rn, imm_off, 0);
                }
                e_mov_reg(b, 0, rt, REG_X16);
            }
        } else {
            unsigned sr = get_reg_or_pc(b, rt, in->pc + 4u, REG_X16);
            e_str_uimm(b, kind, sr, REG_X15, 0);
            if (wb) {
                if (up) e_add_imm(b, 0, 0, rn, rn, imm_off, 0);
                else e_sub_imm(b, 0, 0, rn, rn, imm_off, 0);
            }
        }
        return;
    }

    /* LDM / STM */
    if ((h & 0xffc0u) == 0xe880u || (h & 0xffc0u) == 0xe900u) {
        emit_multiple(ctx, in, prefix, rn, l, !!(h & 16u), !!(h & 256u), !!(h & 32u));
        return;
    }

    /* LDRD / STRD (whole-span 8-byte check before effects!) */
    if ((h & 0xfe40u) == 0xe840u && (h & 0x120u)) {
        int load = !!(h & 16u), p = !!(h & 256u), u = !!(h & 128u), wb = !!(h & 32u);
        unsigned rt2 = (l >> 8) & 15u;
        uint32_t off = (l & 255u) * 4u;
        int ldrd_const = 0;
        if (rn == 15u) {
            uint32_t base = (in->pc + 4u) & ~3u;
            uint32_t addr = u ? base + off : base - off;
            e_mov_imm32(b, REG_X15, addr);
            if (load && ctx->jit->fastmem_active && jit_const_readable(ctx->jit, addr, 8u))
                ldrd_const = 1;
        } else if (p) {
            if (u) e_add_imm(b, 0, 0, REG_X15, rn, off, 0);
            else e_sub_imm(b, 0, 0, REG_X15, rn, off, 0);
        } else {
            e_mov_reg(b, 0, REG_X15, rn);
        }
        if (ldrd_const) {
            e_add_uxtw(b, REG_X15, REG_RDTBL, REG_X15);
        } else {
            emit_mem_check(ctx, !load, 8u, in->pc, prefix, in->itstate);
        }
        if (load) {
            e_ldr_uimm(b, 2, rt, REG_X15, 0);
            e_ldr_uimm(b, 2, rt2, REG_X15, 4);
        } else {
            e_str_uimm(b, 2, rt, REG_X15, 0);
            e_str_uimm(b, 2, rt2, REG_X15, 4);
        }
        if (wb) {
            if (u) e_add_imm(b, 0, 0, rn, rn, off, 0);
            else e_sub_imm(b, 0, 0, rn, rn, off, 0);
        }
        return;
    }

    /* LDREX / STREX / LDREXB / LDREXH / STREXB / STREXH */
    if (((h & 0xfff0u) == 0xe850u && (l & 0xf00u) == 0xf00u) ||
        ((h & 0xfff0u) == 0xe8d0u && ((l & 0xfffu) == 0xf4fu || (l & 0xfffu) == 0xf5fu))) {
        int is_word = (h & 0xfff0u) == 0xe850u;
        unsigned size = is_word ? 4u : ((l & 16u) ? 2u : 1u);
        unsigned sz_l2 = (size == 4u) ? 2u : ((size == 2u) ? 1u : 0u);
        uint32_t imm = is_word ? (l & 255u) * 4u : 0u;
        if (imm) e_add_imm(b, 0, 0, REG_X15, rn, imm, 0);
        else e_mov_reg(b, 0, REG_X15, rn);
        if (size >= 2u) {
            uint32_t p_un0 = emit_tbz_placeholder(b, REG_X15, 0, 1);
            record_bail(ctx, p_un0, PATCH_TBNZ, in->pc, prefix, in->itstate);
        }
        if (size == 4u) {
            uint32_t p_un1 = emit_tbz_placeholder(b, REG_X15, 1, 1);
            record_bail(ctx, p_un1, PATCH_TBNZ, in->pc, prefix, in->itstate);
        }
        emit_mem_read_prep(ctx, size, in->pc, prefix, in->itstate, 1);
        if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
        e_ldr_uimm(b, sz_l2, REG_X16, REG_X15, 0);
        if (imm) e_add_imm(b, 0, 0, REG_X15, rn, imm, 0);
        else e_mov_reg(b, 0, REG_X15, rn);
        e_str_uimm(b, 2, REG_X15, REG_ARCH, OFF_ARCH_EXCL_ADDR);
        e_str_uimm(b, 2, REG_X16, REG_ARCH, OFF_ARCH_EXCL_VAL);
        e_movz(b, 0, REG_X17, 1, 0);
        e_str_uimm(b, 2, REG_X17, REG_ARCH, OFF_ARCH_EXCL_VALID);
        e_mov_reg(b, 0, rt, REG_X16);
        return;
    }
    if ((h & 0xfff0u) == 0xe840u ||
        ((h & 0xfff0u) == 0xe8c0u && ((l & 0xff0u) == 0xf40u || (l & 0xff0u) == 0xf50u))) {
        int is_word = (h & 0xfff0u) == 0xe840u;
        unsigned size = is_word ? 4u : ((l & 16u) ? 2u : 1u);
        unsigned sz_l2 = (size == 4u) ? 2u : ((size == 2u) ? 1u : 0u);
        unsigned dest = is_word ? rd : rm;
        uint32_t imm = is_word ? (l & 255u) * 4u : 0u;
        if (imm) e_add_imm(b, 0, 0, REG_X15, rn, imm, 0);
        else e_mov_reg(b, 0, REG_X15, rn);
        e_ldr_uimm(b, 2, REG_X16, REG_ARCH, OFF_ARCH_EXCL_VALID);
        uint32_t p_fail1 = emit_cbz_placeholder(b, 0, REG_X16, 0);
        e_ldr_uimm(b, 2, REG_X16, REG_ARCH, OFF_ARCH_EXCL_ADDR);
        e_eor_reg(b, 0, REG_X16, REG_X16, REG_X15);
        uint32_t p_fail2 = emit_cbz_placeholder(b, 0, REG_X16, 1);
        if (size >= 2u) {
            uint32_t p_un0 = emit_tbz_placeholder(b, REG_X15, 0, 1);
            record_bail(ctx, p_un0, PATCH_TBNZ, in->pc, prefix, in->itstate);
        }
        if (size == 4u) {
            uint32_t p_un1 = emit_tbz_placeholder(b, REG_X15, 1, 1);
            record_bail(ctx, p_un1, PATCH_TBNZ, in->pc, prefix, in->itstate);
        }
        emit_mem_check(ctx, 1, size, in->pc, prefix, in->itstate);
        e_ldr_uimm(b, sz_l2, REG_X16, REG_X15, 0);
        e_ldr_uimm(b, 2, REG_X17, REG_ARCH, OFF_ARCH_EXCL_VAL);
        e_eor_reg(b, 0, REG_X16, REG_X16, REG_X17);
        uint32_t p_fail3 = emit_cbz_placeholder(b, 0, REG_X16, 1);
        e_str_uimm(b, sz_l2, rt, REG_X15, 0);
        e_movz(b, 0, dest, 0, 0);
        e_str_uimm(b, 2, REG_ZR, REG_ARCH, OFF_ARCH_EXCL_VALID);
        uint32_t p_done = emit_b_placeholder(b);
        uint32_t fail_off = buf_off(b);
        patch_bcond(b, p_fail1, fail_off);
        patch_bcond(b, p_fail2, fail_off);
        patch_bcond(b, p_fail3, fail_off);
        e_movz(b, 0, dest, 1, 0);
        e_str_uimm(b, 2, REG_ZR, REG_ARCH, OFF_ARCH_EXCL_VALID);
        patch_b(b, p_done, buf_off(b));
        return;
    }

    /* TBB / TBH */
    if ((h & 0xfff0u) == 0xe8d0u && (l & 0xffe0u) == 0xf000u) {
        int is_half = !!(l & 16u);
        unsigned base_reg = get_reg_or_pc(b, rn, in->pc + 4u, REG_X16);
        e_add_reg(b, 0, 0, REG_X15, base_reg, rm, 0, is_half ? 1u : 0u);
        emit_mem_read_prep(ctx, is_half ? 2u : 1u, in->pc, prefix, in->itstate, 1);
        if (ctx->jit->fastmem_active) record_fault(ctx, buf_off(b), in->pc, prefix, in->itstate);
        e_ldr_uimm(b, is_half ? 1u : 0u, REG_X15, REG_X15, 0);
        e_mov_imm32(b, REG_X16, in->pc + 4u);
        e_add_reg(b, 0, 0, REG_X15, REG_X16, REG_X15, 0, 1);
        emit_block_end_dyn(ctx, prefix + 1u);
        return;
    }

    /* Register shifts (LSL/LSR/ASR/ROR.W) */
    if ((h & 0xff80u) == 0xfa00u && (l & 0xf0f0u) == 0xf000u) {
        emit_var_shift(b, (h >> 5) & 3u, rd, rn, rm, !!(h & 16u), nzl, cvl);
        return;
    }

    /* SXT* / UXT* / SXTA* / UXTA* */
    if ((h & 0xff80u) == 0xfa00u && (l & 0xf0c0u) == 0xf080u) {
        unsigned op = (h >> 4) & 7u, rot = ((l >> 4) & 3u) * 8u;
        if (rot) e_ror_imm(b, REG_X15, rm, rot);
        else e_mov_reg(b, 0, REG_X15, rm);
        if (op == 2u || op == 3u) {
            /* SXTB16 / UXTB16 / SXTAB16 / UXTAB16 */
            if (op == 2u) { e_sxtb(b, REG_X16, REG_X15); e_sbfx(b, REG_X17, REG_X15, 16, 8); }
            else { e_uxtb(b, REG_X16, REG_X15); e_ubfx(b, REG_X17, REG_X15, 16, 8); }
            if (rn != 15u) {
                e_add_reg(b, 0, 0, REG_X16, rn, REG_X16, 0, 0);
                e_lsr_imm(b, 0, REG_X15, rn, 16);
                e_add_reg(b, 0, 0, REG_X17, REG_X15, REG_X17, 0, 0);
            }
            e_uxth(b, rd, REG_X16);
            e_bfi(b, 0, rd, REG_X17, 16, 16);
        } else {
            switch (op) {
            case 0: e_sxth(b, REG_X15, REG_X15); break;
            case 1: e_uxth(b, REG_X15, REG_X15); break;
            case 4: e_sxtb(b, REG_X15, REG_X15); break;
            default: e_uxtb(b, REG_X15, REG_X15); break;
            }
            if (rn == 15u) e_mov_reg(b, 0, rd, REG_X15);
            else e_add_reg(b, 0, 0, rd, rn, REG_X15, 0, 0);
        }
        return;
    }

    /* REV / REV16 / RBIT / REVSH */
    if ((h & 0xfff0u) == 0xfa90u && (l & 0xf0c0u) == 0xf080u) {
        switch ((l >> 4) & 3u) {
        case 0: e_rev32(b, rd, rm); break;
        case 1: e_rev16(b, rd, rm); break;
        case 2: e_rbit(b, rd, rm); break;
        default: e_rev16(b, REG_X15, rm); e_sxth(b, rd, REG_X15); break;
        }
        return;
    }

    /* CLZ */
    if ((h & 0xfff0u) == 0xfab0u && (l & 0xf0f0u) == 0xf080u) {
        e_clz(b, rd, rm);
        return;
    }

    /* MUL / MLA / MLS */
    if ((h & 0xfff0u) == 0xfb00u && (l & 0xe0u) == 0) {
        if (rt == 15u) e_madd(b, 0, rd, rn, rm, REG_ZR);
        else if (l & 16u) e_msub(b, 0, rd, rn, rm, rt);
        else e_madd(b, 0, rd, rn, rm, rt);
        return;
    }

    /* SDIV / UDIV (ARM64 matches Cortex-M4 on /0 and INT_MIN/-1) */
    if (((h & 0xfff0u) == 0xfb90u || (h & 0xfff0u) == 0xfbb0u) && (l & 0xf0f0u) == 0xf0f0u) {
        if (h & 32u) e_udiv(b, rd, rn, rm);
        else e_sdiv(b, rd, rn, rm);
        return;
    }

    /* SMULL / UMULL / SMLAL / UMLAL */
    if ((h & 0xff80u) == 0xfb80u && !(l & 0xf0u)) {
        unsigned op = (h >> 4) & 7u;
        int uns = !!(op & 2u), acc = !!(op & 4u);
        if (acc) {
            e_mov_reg(b, 0, REG_X16, rt);
            e_bfi(b, 1, REG_X16, rd, 32, 32);
        }
        unsigned ra = acc ? REG_X16 : REG_ZR;
        if (uns) e_umaddl(b, REG_X15, rn, rm, ra);
        else e_smaddl(b, REG_X15, rn, rm, ra);
        e_mov_reg(b, 0, rt, REG_X15);
        e_lsr_imm(b, 1, rd, REG_X15, 32);
        return;
    }

    /* DSP multiplies */
    if ((h & 0xff80u) == 0xfb00u) {
        unsigned op = (h >> 4) & 7u, sub = (l >> 4) & 15u;
        if (op == 1u && sub <= 3u) {
            /* SMULBB..TT / SMLABB..TT */
            if (sub & 2u) e_sbfx(b, REG_X15, rn, 16, 16); else e_sxth(b, REG_X15, rn);
            if (sub & 1u) e_sbfx(b, REG_X16, rm, 16, 16); else e_sxth(b, REG_X16, rm);
            if (rt == 15u) {
                e_madd(b, 0, rd, REG_X15, REG_X16, REG_ZR);
            } else {
                e_sxtw(b, REG_X17, rt);
                e_smaddl(b, REG_X16, REG_X15, REG_X16, REG_X17);
                emit_q_check(b, REG_X16);
                e_mov_reg(b, 0, rd, REG_X16);
            }
            return;
        }
        if (op == 3u && sub <= 1u) {
            /* SMULWB/WT / SMLAWB/WT */
            if (sub) e_sbfx(b, REG_X15, rm, 16, 16); else e_sxth(b, REG_X15, rm);
            e_smaddl(b, REG_X16, rn, REG_X15, REG_ZR);
            e_lsr_imm(b, 1, REG_X16, REG_X16, 16);
            if (rt == 15u) {
                e_mov_reg(b, 0, rd, REG_X16);
            } else {
                e_sxtw(b, REG_X16, REG_X16);
                e_sxtw(b, REG_X17, rt);
                e_add_reg(b, 1, 0, REG_X16, REG_X16, REG_X17, 0, 0);
                emit_q_check(b, REG_X16);
                e_mov_reg(b, 0, rd, REG_X16);
            }
            return;
        }
        if ((op == 5u || op == 6u) && sub <= 1u) {
            /* SMMUL[R] / SMMLA[R] / SMMLS[R] */
            e_smaddl(b, REG_X15, rn, rm, REG_ZR);
            if (rt != 15u) {
                e_lsl_imm(b, 1, REG_X16, rt, 32);
                if (op == 6u) e_sub_reg(b, 1, 0, REG_X15, REG_X16, REG_X15, 0, 0);
                else e_add_reg(b, 1, 0, REG_X15, REG_X16, REG_X15, 0, 0);
            }
            if (sub) {
                e_mov_imm32(b, REG_X16, 0x80000000u);
                e_add_reg(b, 1, 0, REG_X15, REG_X15, REG_X16, 0, 0);
            }
            e_lsr_imm(b, 1, rd, REG_X15, 32);
            return;
        }
    }
}

/* --------------------------------------------------------------------------
 * Block Compilation
 * -------------------------------------------------------------------------- */
/* Patch every pending link slot waiting for `pc` (now compiled into the main
 * arena at `code` with `n` guest instructions) into a direct guarded branch. */
static void jit_resolve_links(m8_jit *jit, uint32_t pc, void *code, uint32_t n) {
    uint32_t k = 0;
    while (k < jit->npending) {
        jit_pending_link *pl = &jit->pending_links[k];
        if (pl->target_pc != pc) { k++; continue; }
        uint32_t off = pl->patch_off;
        uint32_t b_insn = 0;
        if (n >= 1u && n <= 4095u && pl->miss_off == off + 12u &&
            (size_t)off + 16u <= jit->code_used) {
            uint32_t *p = (uint32_t *)(jit->arena + off);
            if (jit_enc_link_b(p + 2, code, &b_insn)) {
                jit_write_begin(jit, off, 12u);
                p[0] = jit_enc_link_sub(n);
                p[1] = jit_enc_link_tbnz();
                p[2] = b_insn;
                jit_write_end(jit, off, 12u, 12u);
            }
        }
        jit->pending_links[k] = jit->pending_links[--jit->npending];
    }
}

static void *jit_compile_block(m8_jit *jit, uint32_t pc, uint32_t max_insns, int use_tail) {
    if (pc >= 0xf0000000u || (pc & 1u) || m8_jit_is_hook_pc(jit, pc)) return NULL;

    jit_ctx ctx;
    size_t start_off, max_len;
    if (use_tail) {
        start_off = M8_JIT_TAIL_OFFSET;
        max_len = M8_JIT_TAIL_SIZE;
    } else {
        if (jit->arena_size - jit->code_used < M8_JIT_FLUSH_RESERVE ||
            (jit->fastmem_active && jit->nfaults + M8_JIT_MAX_BAILS > M8_JIT_MAX_FAULTS)) {
            m8_jit_invalidate_all(jit);
        }
        start_off = jit->code_used;
        max_len = M8_JIT_FLUSH_RESERVE;
        if (start_off + max_len > jit->arena_size) max_len = jit->arena_size - start_off;
    }

    jit_write_begin(jit, start_off, max_len);

    size_t written = 0;
    uint32_t cap = max_insns;
    int compiled = 0;
    for (;;) {
        ctx.jit = jit;
        ctx.nbails = 0;
        ctx.nfaults = 0;
        ctx.nhi_reads = 0;
        ctx.nnvic_writes = 0;
        ctx.fpca_checked = 0;
        ctx.use_tail = use_tail;
        ctx.npend = 0;
        vc_reset(&ctx);
        if (!jit_decode_block(&ctx, pc, cap)) break;

        ctx.b.base = (uint32_t *)(jit->arena + start_off);
        ctx.b.cur = ctx.b.base;
        ctx.b.end = (uint32_t *)(jit->arena + start_off + max_len);
        ctx.b.overflow = 0;

        uint32_t i = 0;
        int ended = 0;
        while (i < ctx.insn_count) {
            const jit_insn *in = &ctx.insns[i];
            if (in->is_it_hdr) {
                /* Conditional members: write back and disable the VFP cache. */
                vc_flush(&ctx);
                vc_drop_all(&ctx);
                ctx.vc_on = 0;
                i++;
                while (i < ctx.insn_count && ctx.insns[i].itstate) {
                    const jit_insn *mi = &ctx.insns[i];
                    unsigned cc = mi->itstate >> 4;
                    uint32_t p_skip = emit_bcond_placeholder(&ctx.b, cc ^ 1u);
                    if (mi->width == 2u) emit_thumb16(&ctx, mi, i);
                    else emit_thumb32(&ctx, mi, i);
                    patch_bcond(&ctx.b, p_skip, buf_off(&ctx.b));
                    if (mi->is_branch && i + 1u == ctx.insn_count) {
                        emit_block_end_branch(&ctx, mi->pc + mi->width, i + 1u, 0);
                        ended = 1;
                    }
                    i++;
                }
                ctx.vc_on = 1;
                continue;
            }
            /* Bail-before-effects and block exits see exact cpu->s. */
            if (in->is_branch || jit_insn_may_bail(&ctx, in)) vc_flush(&ctx);
            if (in->width == 2u) emit_thumb16(&ctx, in, i);
            else emit_thumb32(&ctx, in, i);
            if (in->is_branch) { ended = 1; i++; break; }
            i++;
        }

        if (!ended) {
            vc_flush(&ctx);
            const jit_insn *last = &ctx.insns[ctx.insn_count - 1u];
            emit_block_end_branch(&ctx, last->pc + last->width, ctx.insn_count, 0);
        }

        /* Emit cold high-address read stubs (DWT / NVIC ISER) */
        for (uint32_t k = 0; k < ctx.nhi_reads; k++) {
            uint32_t stub_off = buf_off(&ctx.b);
            patch_tbz(&ctx.b, ctx.hi_reads[k].patch_off, stub_off);
            e_movz(&ctx.b, 0, REG_X16, ctx.hi_reads[k].span, 0);
            e_ldr_uimm(&ctx.b, 3, REG_X17, REG_JIT, OFF_JIT_HI_READ);
            e_blr(&ctx.b, REG_X17);
            uint32_t p_fail = emit_cbz_placeholder(&ctx.b, 1, REG_X15, 0);
            record_bail(&ctx, p_fail, PATCH_CBZ, ctx.hi_reads[k].pc,
                        ctx.hi_reads[k].prefix_count, ctx.hi_reads[k].itstate);
            uint32_t p_res = emit_b_placeholder(&ctx.b);
            patch_b(&ctx.b, p_res, ctx.hi_reads[k].resume_off);
        }

        /* Emit cold 32-bit NVIC ISER/ICER write stubs */
        for (uint32_t k = 0; k < ctx.nnvic_writes; k++) {
            uint32_t stub_off = buf_off(&ctx.b);
            patch_any(&ctx.b, ctx.nvic_writes[k].patch_off, stub_off, ctx.nvic_writes[k].kind);
            if (jit->fastmem_active) {
                uint32_t p_lo = emit_tbz_placeholder(&ctx.b, REG_X15, 31, 0);
                record_bail(&ctx, p_lo, PATCH_TBZ, ctx.nvic_writes[k].pc,
                            ctx.nvic_writes[k].prefix_count, ctx.nvic_writes[k].itstate);
            }
            e_mov_reg(&ctx.b, 0, REG_X16, ctx.nvic_writes[k].val_reg);
            e_ldr_uimm(&ctx.b, 3, REG_X17, REG_JIT, OFF_JIT_NVIC_WRITE);
            e_blr(&ctx.b, REG_X17);
            uint32_t p_fail = emit_cbz_placeholder(&ctx.b, 0, REG_X17, 0);
            record_bail(&ctx, p_fail, PATCH_CBZ, ctx.nvic_writes[k].pc,
                        ctx.nvic_writes[k].prefix_count, ctx.nvic_writes[k].itstate);
            uint32_t p_done = emit_b_placeholder(&ctx.b);
            patch_b(&ctx.b, p_done, ctx.nvic_writes[k].done_off);
        }

        /* Emit bail-before-effects stubs (O(1) coalesce consecutive sites for same insn) */
        uint32_t last_stub_off = UINT32_MAX;
        uint32_t last_pc = 0, last_prefix = 0;
        uint8_t last_it = 0;
        for (uint32_t k = 0; k < ctx.nbails; k++) {
            jit_bail_site *s = &ctx.bails[k];
            uint32_t stub_off;
            if (last_stub_off != UINT32_MAX &&
                last_pc == s->pc &&
                last_prefix == s->prefix_count &&
                last_it == s->itstate) {
                stub_off = last_stub_off;
            } else {
                stub_off = buf_off(&ctx.b);
                if (s->prefix_count) {
                    e_sub_imm(&ctx.b, 0, 0, REG_BUDGET, REG_BUDGET, s->prefix_count, 0);
                    e_add_imm(&ctx.b, 1, 0, REG_EXEC, REG_EXEC, s->prefix_count, 0);
                }
                if (s->itstate) {
                    e_mov_imm32(&ctx.b, REG_X15, s->itstate);
                    e_str_uimm(&ctx.b, 2, REG_X15, REG_ARCH, OFF_ARCH_ITSTATE);
                    e_mov_imm32(&ctx.b, REG_X16, 0x0600fc00u);
                    e_bic_reg(&ctx.b, 0, REG_XPSR, REG_XPSR, REG_X16);
                    uint32_t it_bits = m8_native_it_bits(s->itstate);
                    e_mov_imm32(&ctx.b, REG_X16, it_bits);
                    e_orr_reg(&ctx.b, 0, REG_XPSR, REG_XPSR, REG_X16);
                }
                e_mov_imm32(&ctx.b, REG_X15, s->pc);
                e_ldr_uimm(&ctx.b, 3, REG_X16, REG_JIT, OFF_JIT_EXIT_FB);
                e_br(&ctx.b, REG_X16);
                last_stub_off = stub_off;
                last_pc = s->pc;
                last_prefix = s->prefix_count;
                last_it = s->itstate;
            }
            patch_any(&ctx.b, s->patch_off, stub_off, s->kind);
        }

        /* Emit/coalesce bail stubs for fastmem faulting loads */
        for (uint32_t k = 0; k < ctx.nfaults; k++) {
            jit_ctx_fault *f = &ctx.faults[k];
            uint32_t stub_off;
            if (last_stub_off != UINT32_MAX &&
                last_pc == f->pc &&
                last_prefix == f->prefix_count &&
                last_it == f->itstate) {
                stub_off = last_stub_off;
            } else {
                stub_off = buf_off(&ctx.b);
                if (f->prefix_count) {
                    e_sub_imm(&ctx.b, 0, 0, REG_BUDGET, REG_BUDGET, f->prefix_count, 0);
                    e_add_imm(&ctx.b, 1, 0, REG_EXEC, REG_EXEC, f->prefix_count, 0);
                }
                if (f->itstate) {
                    e_mov_imm32(&ctx.b, REG_X15, f->itstate);
                    e_str_uimm(&ctx.b, 2, REG_X15, REG_ARCH, OFF_ARCH_ITSTATE);
                    e_mov_imm32(&ctx.b, REG_X16, 0x0600fc00u);
                    e_bic_reg(&ctx.b, 0, REG_XPSR, REG_XPSR, REG_X16);
                    uint32_t it_bits = m8_native_it_bits(f->itstate);
                    e_mov_imm32(&ctx.b, REG_X16, it_bits);
                    e_orr_reg(&ctx.b, 0, REG_XPSR, REG_XPSR, REG_X16);
                }
                e_mov_imm32(&ctx.b, REG_X15, f->pc);
                e_ldr_uimm(&ctx.b, 3, REG_X16, REG_JIT, OFF_JIT_EXIT_FB);
                e_br(&ctx.b, REG_X16);
                last_stub_off = stub_off;
                last_pc = f->pc;
                last_prefix = f->prefix_count;
                last_it = f->itstate;
            }
            f->bail_rel_off = stub_off;
        }

        written = jit_align_up((size_t)buf_off(&ctx.b), 16u);
        if (!ctx.b.overflow && start_off + written <= jit->arena_size) {
            compiled = 1;
            break;
        }
        /* Retry with halved block length instead of falling back to interpreter */
        if (cap <= 1u) break;
        cap >>= 1;
    }

    if (!compiled) {
        jit_write_end(jit, start_off, 0, max_len);
        return NULL;
    }

    jit_write_end(jit, start_off, written, max_len);
    void *code = jit->arena + start_off;
    if (use_tail) {
        jit->ntail_faults = ctx.nfaults;
        for (uint32_t k = 0; k < ctx.nfaults; k++) {
            jit->tail_faults[k] = (jit_fault_entry){
                .fault_off = (uint32_t)start_off + ctx.faults[k].fault_rel_off,
                .bail_off = (uint32_t)start_off + ctx.faults[k].bail_rel_off,
                .guest_pc = ctx.faults[k].pc
            };
        }
    } else {
        if (jit->fastmem_active && jit->faults) {
            for (uint32_t k = 0; k < ctx.nfaults && jit->nfaults < M8_JIT_MAX_FAULTS; k++) {
                jit->faults[jit->nfaults++] = (jit_fault_entry){
                    .fault_off = (uint32_t)start_off + ctx.faults[k].fault_rel_off,
                    .bail_off = (uint32_t)start_off + ctx.faults[k].bail_rel_off,
                    .guest_pc = ctx.faults[k].pc
                };
            }
        }
        jit->code_used = start_off + written;
        uint32_t slot = jit_dispatch_hash(pc);
        jit->dispatch_tbl[slot].pc = pc;
        jit->dispatch_tbl[slot].pad = ctx.insn_count;
        jit->dispatch_tbl[slot].code = code;
        const jit_insn *last_in = &ctx.insns[ctx.insn_count - 1u];
        uint32_t end_pc = last_in->pc + last_in->width;
        for (uint32_t pg = pc & ~0xfffu; pg < end_pc; pg += 0x1000u) {
            jit_mark_page(jit, pg);
        }
        jit_resolve_links(jit, pc, code, ctx.insn_count);
        for (uint32_t k = 0; k < ctx.npend && jit->npending < M8_JIT_MAX_PENDING; k++) {
            uint32_t abs_off = (uint32_t)start_off + ctx.pend[k].patch_off;
            jit->pending_links[jit->npending++] = (jit_pending_link){
                .target_pc = ctx.pend[k].target_pc,
                .patch_off = abs_off,
                .miss_off = abs_off + 12u
            };
        }
        jit->stats.blocks_compiled++;
        jit->stats.code_bytes = jit->code_used - jit->trampoline_end;
    }
    return code;
}

/* --------------------------------------------------------------------------
 * Fastmem Signal Handler (SIGSEGV / SIGBUS)
 * -------------------------------------------------------------------------- */
static _Thread_local m8_jit *g_active_jit = NULL;
static pthread_once_t g_fault_once = PTHREAD_ONCE_INIT;
static struct sigaction g_prev_sigsegv;
#if defined(__APPLE__)
static struct sigaction g_prev_sigbus;
#endif

static const jit_fault_entry *jit_find_fault(const jit_fault_entry *tbl, uint32_t n, uint32_t off) {
    uint32_t lo = 0, hi = n;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t m = tbl[mid].fault_off;
        if (m == off) return &tbl[mid];
        if (m < off) lo = mid + 1u;
        else hi = mid;
    }
    return NULL;
}

static void jit_chain_signal(int sig, siginfo_t *info, void *uctx) {
    struct sigaction *prev = &g_prev_sigsegv;
#if defined(__APPLE__)
    if (sig == SIGBUS) prev = &g_prev_sigbus;
#endif
    if (prev->sa_flags & SA_SIGINFO) {
        if (prev->sa_sigaction) prev->sa_sigaction(sig, info, uctx);
        return;
    }
    if (prev->sa_handler == SIG_IGN) return;
    if (prev->sa_handler != SIG_DFL && prev->sa_handler != NULL) {
        prev->sa_handler(sig);
        return;
    }
    sigaction(sig, prev, NULL);
    raise(sig);
}

static void jit_fault_handler(int sig, siginfo_t *info, void *uctx) {
    m8_jit *jit = g_active_jit;
    if (jit && jit->fastmem_active && info && uctx) {
        ucontext_t *uc = (ucontext_t *)uctx;
#if defined(__APPLE__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext->__ss.__pc;
#elif defined(__linux__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
#endif
        uintptr_t arena_s = (uintptr_t)jit->arena;
        uintptr_t arena_e = arena_s + jit->arena_size;
        uintptr_t fault_a = (uintptr_t)info->si_addr;
        uintptr_t res_s = (uintptr_t)jit->fastmem_res;
        uintptr_t res_e = res_s + jit->fastmem_res_size;
        if (pc >= arena_s && pc < arena_e && fault_a >= res_s && fault_a < res_e) {
            uint32_t off = (uint32_t)(pc - arena_s);
            const jit_fault_entry *e = (off < jit->trampoline_end)
                ? jit_find_fault(jit->tail_faults, jit->ntail_faults, off)
                : jit_find_fault(jit->faults, jit->nfaults, off);
            if (e) {
                if (fault_a >= jit->fastmem_base) {
                    uint64_t gaddr = (uint64_t)(fault_a - jit->fastmem_base);
                    if (gaddr >= 0x40000000ULL && gaddr < 0x60000000ULL) {
                        jit->pending_mmio_pc = e->guest_pc;
                    }
                }
                jit->stats.fastmem_faults++;
#if defined(__APPLE__)
                uc->uc_mcontext->__ss.__pc = arena_s + e->bail_off;
#elif defined(__linux__)
                uc->uc_mcontext.pc = arena_s + e->bail_off;
#endif
                return;
            }
        }
    }
    jit_chain_signal(sig, info, uctx);
}

static void jit_install_fault_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = jit_fault_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, &g_prev_sigsegv);
#if defined(__APPLE__)
    sigaction(SIGBUS, &sa, &g_prev_sigbus);
#endif
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */
m8_jit *m8_jit_create(const m8_mem *mem, const m8_firmware_profile *profile) {
    if (!mem) return NULL;
    m8_jit *jit = calloc(1, sizeof(*jit));
    if (!jit) return NULL;

    jit->arena_size = M8_JIT_ARENA_SIZE;
    long ps = sysconf(_SC_PAGESIZE);
    jit->page_size = (ps > 0) ? (size_t)ps : 4096u;

#if defined(__APPLE__)
    jit->arena = mmap(NULL, jit->arena_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_JIT, -1, 0);
#elif defined(__linux__)
    jit->arena = mmap(NULL, jit->arena_size, PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (jit->arena == MAP_FAILED) {
        jit->arena = mmap(NULL, jit->arena_size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        jit->wx_fallback = 1;
    }
#endif
    if (jit->arena == MAP_FAILED || !jit->arena) {
        free(jit);
        return NULL;
    }

    jit->read_tbl_ptr = (uintptr_t)jit->read_tbl;
    jit->mem_base_ptr = jit->read_tbl_ptr;
    jit->write_tbl_ptr = (uintptr_t)jit->write_tbl;
    jit->dispatch_tbl_ptr = (uintptr_t)jit->dispatch_tbl;
    jit->pending_mmio_pc = UINT32_MAX;
    memset(jit->mmio_pcs, 0xff, sizeof(jit->mmio_pcs));

    jit_fill_region(jit->read_tbl, &mem->itcm);
    jit_fill_region(jit->read_tbl, &mem->dtcm);
    jit_fill_region(jit->read_tbl, &mem->ocram);
    jit_fill_region(jit->read_tbl, &mem->flash);

    jit_fill_region(jit->write_tbl, &mem->dtcm);
    jit_fill_region(jit->write_tbl, &mem->ocram);

    if (profile) {
        jit->profile = *profile;
        jit->has_profile = 1;
    }

    if (jit_build_trampolines(jit) != 0) {
        munmap(jit->arena, jit->arena_size);
        free(jit);
        return NULL;
    }
    return jit;
}

void m8_jit_set_fastmem(m8_jit *jit, uint8_t *mem_offset, void *res_base, size_t res_size) {
    if (!jit || !mem_offset || !res_base || !res_size) return;
    if (!jit->faults) {
        jit->faults = malloc(M8_JIT_MAX_FAULTS * sizeof(*jit->faults));
        if (!jit->faults) return;
    }
    pthread_once(&g_fault_once, jit_install_fault_handlers);
    jit->fastmem_base = (uintptr_t)mem_offset;
    jit->mem_base_ptr = (uintptr_t)mem_offset;
    jit->fastmem_res = res_base;
    jit->fastmem_res_size = res_size;
    jit->fastmem_active = 1;
    jit->stats.fastmem_active = 1;
    if (jit->code_used > jit->trampoline_end) {
        m8_jit_invalidate_all(jit);
    }
}

void m8_jit_set_fast_io(m8_jit *jit, uint8_t *dwt, uint32_t *nvic_iser, const uint32_t *nvic_ispr) {
    if (!jit) return;
    jit->dwt_host = (uintptr_t)dwt;
    jit->nvic_iser_host = (uintptr_t)nvic_iser;
    jit->nvic_ispr_host = (uintptr_t)nvic_ispr;
}

void m8_jit_destroy(m8_jit *jit) {
    if (!jit) return;
    free(jit->faults);
    if (jit->arena && jit->arena != MAP_FAILED) {
        munmap(jit->arena, jit->arena_size);
    }
    free(jit);
}

void m8_jit_invalidate_all(m8_jit *jit) {
    if (!jit) return;
    memset(jit->dispatch_tbl, 0, sizeof(jit->dispatch_tbl));
    memset(jit->itcm_pages, 0, sizeof(jit->itcm_pages));
    memset(jit->flash_pages, 0, sizeof(jit->flash_pages));
    jit->other_code_used = 0;
    jit->npending = 0;
    jit->nfaults = 0;
    jit->ntail_faults = 0;
    jit->code_used = jit->trampoline_end;
    jit->stats.cache_flushes++;
    jit->stats.code_bytes = 0;
}

void m8_jit_invalidate_range(m8_jit *jit, uint32_t addr, size_t size) {
    if (!jit || size == 0) return;
    uint64_t start = addr;
    uint64_t end = start + (uint64_t)size;
    if (end <= start) end = UINT64_C(0x100000000);

    int hit = 0;
    /* ITCM: 0x00000000 .. 0x00080000 */
    if (start < 0x80000u && end > 0u) {
        uint64_t s = start;
        uint64_t e = end > 0x80000u ? 0x80000u : end;
        hit |= jit_bitmap_hit(jit->itcm_pages, (uint32_t)(s >> 12), (uint32_t)((e - 1u) >> 12));
    }
    /* Flash: 0x60000000 .. 0x60800000 */
    if (!hit && start < 0x60800000u && end > 0x60000000u) {
        uint64_t s = start < 0x60000000u ? 0u : start - 0x60000000u;
        uint64_t e = (end > 0x60800000u ? 0x60800000u : end) - 0x60000000u;
        hit |= jit_bitmap_hit(jit->flash_pages, (uint32_t)(s >> 12), (uint32_t)((e - 1u) >> 12));
    }
    /* Other executable memory (e.g. DTCM/OCRAM code in tests) */
    if (!hit && jit->other_code_used) {
        int only_itcm = (end <= 0x80000u);
        int only_flash = (start >= 0x60000000u && end <= 0x60800000u);
        if (!only_itcm && !only_flash) hit = 1;
    }
    if (hit) m8_jit_invalidate_all(jit);
}

int m8_jit_run(m8_jit *jit, m8_cpu *cpu, m8_native_arch *arch,
               uint32_t budget, uint64_t *executed_out) {
    if (executed_out) *executed_out = 0;
    if (!jit || !cpu || !arch || !jit->arena) return M8_JIT_EXIT_FALLBACK;

    jit->stats.jit_entries++;

    uint32_t pc = cpu->r[15];
    if (budget == 0 || pc >= 0xf0000000u || m8_jit_is_hook_pc(jit, pc)) {
        return M8_JIT_EXIT_BUDGET;
    }
    if (arch->itstate != 0 || (pc & 1u)) {
        jit->stats.fallback_exits++;
        return M8_JIT_EXIT_FALLBACK;
    }

    jit->run_budget = (int32_t)budget;
    jit->run_executed = 0;

    jit_enter_fn enter = (jit_enter_fn)jit->enter_trampoline;
    int rc = M8_JIT_EXIT_BUDGET;

    for (;;) {
        pc = cpu->r[15];
        if (jit->run_budget <= 0 || pc >= 0xf0000000u || m8_jit_is_hook_pc(jit, pc)) {
            rc = M8_JIT_EXIT_BUDGET;
            break;
        }
        if (arch->itstate != 0 || (pc & 1u)) {
            rc = M8_JIT_EXIT_FALLBACK;
            break;
        }

        uint32_t slot = jit_dispatch_hash(pc);
        void *code = NULL;
        if (jit->dispatch_tbl[slot].pc == pc && jit->dispatch_tbl[slot].code &&
            jit->dispatch_tbl[slot].pad <= (uint32_t)jit->run_budget) {
            code = jit->dispatch_tbl[slot].code;
        } else if ((uint32_t)jit->run_budget >= M8_JIT_MAX_INSNS) {
            code = jit_compile_block(jit, pc, M8_JIT_MAX_INSNS, 0);
            if (!code) {
                rc = M8_JIT_EXIT_FALLBACK;
                break;
            }
        } else {
            /* Exact-budget tail execution in scratch slot (no cache pollution) */
            code = jit_compile_block(jit, pc, (uint32_t)jit->run_budget, 1);
            if (!code) {
                rc = M8_JIT_EXIT_FALLBACK;
                break;
            }
        }

        jit->pending_mmio_pc = UINT32_MAX;
        g_active_jit = jit;
        int exit_code = enter(jit, cpu, arch, code);
        g_active_jit = NULL;
        if (jit->pending_mmio_pc != UINT32_MAX) {
            uint32_t mpc = jit->pending_mmio_pc;
            jit->pending_mmio_pc = UINT32_MAX;
            if (jit_mark_mmio_pc(jit, mpc)) {
                m8_jit_invalidate_all(jit);
            }
        }
        if (exit_code == M8_JIT_EXIT_INTERNAL_MISS) {
            continue;
        }
        rc = (exit_code == M8_JIT_EXIT_BUDGET) ? M8_JIT_EXIT_BUDGET : M8_JIT_EXIT_FALLBACK;
        break;
    }

    if (executed_out) *executed_out = jit->run_executed;
    if (rc == M8_JIT_EXIT_FALLBACK) jit->stats.fallback_exits++;
    return rc;
}

void m8_jit_get_stats(const m8_jit *jit, m8_jit_stats *out) {
    if (!out) return;
    if (jit) *out = jit->stats;
    else memset(out, 0, sizeof(*out));
}

#endif /* M8_JIT_ENABLED */
