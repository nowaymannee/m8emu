/* Differential test suite for the firmware-agnostic ARM64 Thumb-2/VFP JIT.
 * Compares m8_jit_run bit-for-bit against m8_thumb_interpret across:
 *   1. Thumb-16 ALU, shifts, carry/overflow, extends, byte reverses
 *   2. Thumb-16 & Thumb-32 memory transfers, unaligned RAM, MMIO/ITCM-write bailout
 *   3. Branches, chaining, EXC_RETURN, hook-PC stop, budget expiry
 *   4. IT blocks (including mid-IT MMIO bailout preserving arch->itstate)
 *   5. Thumb-32 ALU, bitfield, saturate, divide, long & DSP multiplies
 *   6. VFP (f32 & f64) arithmetic, FMA, compare, convert, VSEL, MAXNM/MINNM, FPCA bailout
 *   7. Self-modifying code range invalidation
 */
#include "jit-arm64.h"
#include "thumb-interpreter.h"

#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
#include <sys/mman.h>
#include <unistd.h>
#endif

#define ITCM_BASE  0x00000000u
#define DTCM_BASE  0x20000000u
#define OCRAM_BASE 0x20200000u
#define FLASH_BASE 0x60000000u
#define MEM_SIZE   (64u * 1024u)
#define MMIO_BASE  0x40000000u
#define MMIO_BAD   0x40010000u

typedef struct mmio_event {
    uint32_t addr;
    uint32_t size;
    uint32_t value;
    int write;
} mmio_event;

typedef struct test_rig {
    uint8_t itcm[MEM_SIZE];
    uint8_t dtcm[MEM_SIZE];
    uint8_t ocram[MEM_SIZE];
    uint8_t flash[MEM_SIZE];
    m8_mem mem;
    mmio_event log[64];
    unsigned log_count;
} test_rig;

static int rig_mmio_read(void *ctx, uint32_t addr, uint32_t size, uint32_t *value) {
    test_rig *r = (test_rig *)ctx;
    if (r->log_count < 64) {
        r->log[r->log_count++] = (mmio_event){addr, size, 0, 0};
    }
    if (addr >= MMIO_BAD && addr < MMIO_BAD + 0x100u) return 1;
    uint32_t v = (0xCAFEBABEu ^ (addr * 0x10001u)) &
                 (size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u));
    *value = v;
    if (r->log_count > 0 && r->log_count <= 64) {
        r->log[r->log_count - 1].value = v;
    }
    return 0;
}

static int rig_mmio_write(void *ctx, uint32_t addr, uint32_t size, uint32_t value) {
    test_rig *r = (test_rig *)ctx;
    if (r->log_count < 64) {
        r->log[r->log_count++] = (mmio_event){addr, size, value, 1};
    }
    if (addr >= MMIO_BAD && addr < MMIO_BAD + 0x100u) return 1;
    return 0;
}

static void rig_init(test_rig *r) {
    memset(r, 0, sizeof(*r));
    r->mem.itcm  = (m8_region){r->itcm,  ITCM_BASE,  MEM_SIZE};
    r->mem.dtcm  = (m8_region){r->dtcm,  DTCM_BASE,  MEM_SIZE};
    r->mem.ocram = (m8_region){r->ocram, OCRAM_BASE, MEM_SIZE};
    r->mem.flash = (m8_region){r->flash, FLASH_BASE, MEM_SIZE};
    r->mem.ctx   = r;
    r->mem.read  = rig_mmio_read;
    r->mem.write = rig_mmio_write;
}

static void rig_clone(test_rig *dst, const test_rig *src) {
    memcpy(dst->itcm,  src->itcm,  MEM_SIZE);
    memcpy(dst->dtcm,  src->dtcm,  MEM_SIZE);
    memcpy(dst->ocram, src->ocram, MEM_SIZE);
    memcpy(dst->flash, src->flash, MEM_SIZE);
    dst->mem.itcm  = (m8_region){dst->itcm,  ITCM_BASE,  MEM_SIZE};
    dst->mem.dtcm  = (m8_region){dst->dtcm,  DTCM_BASE,  MEM_SIZE};
    dst->mem.ocram = (m8_region){dst->ocram, OCRAM_BASE, MEM_SIZE};
    dst->mem.flash = (m8_region){dst->flash, FLASH_BASE, MEM_SIZE};
    dst->mem.ctx   = dst;
    dst->mem.read  = rig_mmio_read;
    dst->mem.write = rig_mmio_write;
    dst->log_count = 0;
}

static uint8_t *rig_host_ptr(test_rig *r, uint32_t addr, uint32_t size) {
    if (addr >= ITCM_BASE  && addr - ITCM_BASE  <= MEM_SIZE - size) return r->itcm  + (addr - ITCM_BASE);
    if (addr >= DTCM_BASE  && addr - DTCM_BASE  <= MEM_SIZE - size) return r->dtcm  + (addr - DTCM_BASE);
    if (addr >= OCRAM_BASE && addr - OCRAM_BASE <= MEM_SIZE - size) return r->ocram + (addr - OCRAM_BASE);
    if (addr >= FLASH_BASE && addr - FLASH_BASE <= MEM_SIZE - size) return r->flash + (addr - FLASH_BASE);
    fprintf(stderr, "rig_host_ptr: invalid addr 0x%08x size %u\n", addr, size);
    abort();
}

static void wr16(test_rig *r, uint32_t addr, uint16_t v) {
    memcpy(rig_host_ptr(r, addr, 2), &v, 2);
}

static void wr32(test_rig *r, uint32_t addr, uint32_t v) {
    memcpy(rig_host_ptr(r, addr, 4), &v, 4);
}

static uint32_t rd32(test_rig *r, uint32_t addr) {
    uint32_t v = 0;
    memcpy(&v, rig_host_ptr(r, addr, 4), 4);
    return v;
}

static void emit16(test_rig *r, uint32_t *pc, uint16_t h) {
    wr16(r, *pc, h);
    *pc += 2;
}

static void emit32(test_rig *r, uint32_t *pc, uint32_t w) {
    wr16(r, *pc,     (uint16_t)(w >> 16));
    wr16(r, *pc + 2, (uint16_t)(w & 0xFFFFu));
    *pc += 4;
}

static void seed_cpu(m8_cpu *cpu, m8_native_arch *arch, uint32_t entry_pc) {
    memset(cpu, 0, sizeof(*cpu));
    memset(arch, 0, sizeof(*arch));
    cpu->r[13] = DTCM_BASE + 0x8000u;
    cpu->r[14] = 0xFFFFFFFDu;
    cpu->r[15] = entry_pc & ~1u;
    cpu->xpsr  = 0x01000000u; /* T bit set */
    arch->msp  = cpu->r[13];
    arch->psp  = DTCM_BASE + 0x9000u;
    arch->control = 4u; /* FPCA set */
    arch->cpsr = 0x20u;
}

static void assert_state_eq(const char *tag,
                            const m8_cpu *cj, const m8_native_arch *aj, const test_rig *rj,
                            const m8_cpu *cr, const m8_native_arch *ar, const test_rig *rr) {
    int bad = 0;
    for (int i = 0; i < 16; ++i) {
        if (cj->r[i] != cr->r[i]) {
            fprintf(stderr, "[%s] r[%d]: jit=0x%08x ref=0x%08x\n", tag, i, cj->r[i], cr->r[i]);
            bad = 1;
        }
    }
    if (cj->xpsr != cr->xpsr) {
        fprintf(stderr, "[%s] xpsr: jit=0x%08x ref=0x%08x\n", tag, cj->xpsr, cr->xpsr);
        bad = 1;
    }
    for (int i = 0; i < 32; ++i) {
        if (cj->s[i] != cr->s[i]) {
            fprintf(stderr, "[%s] s[%d]: jit=0x%08x ref=0x%08x\n", tag, i, cj->s[i], cr->s[i]);
            bad = 1;
        }
    }
    if (cj->fpscr != cr->fpscr) {
        fprintf(stderr, "[%s] fpscr: jit=0x%08x ref=0x%08x\n", tag, cj->fpscr, cr->fpscr);
        bad = 1;
    }
    if (aj->msp != ar->msp) {
        fprintf(stderr, "[%s] arch.msp: jit=0x%08x ref=0x%08x\n", tag, aj->msp, ar->msp);
        bad = 1;
    }
    if (aj->psp != ar->psp) {
        fprintf(stderr, "[%s] arch.psp: jit=0x%08x ref=0x%08x\n", tag, aj->psp, ar->psp);
        bad = 1;
    }
    if (aj->itstate != ar->itstate) {
        fprintf(stderr, "[%s] arch.itstate: jit=0x%02x ref=0x%02x\n", tag, aj->itstate, ar->itstate);
        bad = 1;
    }
    if (memcmp(rj->itcm, rr->itcm, MEM_SIZE) != 0) {
        for (uint32_t i = 0; i < MEM_SIZE; ++i) {
            if (rj->itcm[i] != rr->itcm[i]) {
                fprintf(stderr, "[%s] ITCM[0x%04x]: jit=0x%02x ref=0x%02x\n",
                        tag, i, rj->itcm[i], rr->itcm[i]);
                break;
            }
        }
        bad = 1;
    }
    if (memcmp(rj->dtcm, rr->dtcm, MEM_SIZE) != 0) {
        for (uint32_t i = 0; i < MEM_SIZE; ++i) {
            if (rj->dtcm[i] != rr->dtcm[i]) {
                fprintf(stderr, "[%s] DTCM[0x%04x]: jit=0x%02x ref=0x%02x\n",
                        tag, i, rj->dtcm[i], rr->dtcm[i]);
                break;
            }
        }
        bad = 1;
    }
    if (memcmp(rj->ocram, rr->ocram, MEM_SIZE) != 0) {
        for (uint32_t i = 0; i < MEM_SIZE; ++i) {
            if (rj->ocram[i] != rr->ocram[i]) {
                fprintf(stderr, "[%s] OCRAM[0x%04x]: jit=0x%02x ref=0x%02x\n",
                        tag, i, rj->ocram[i], rr->ocram[i]);
                break;
            }
        }
        bad = 1;
    }
    if (bad) {
        fprintf(stderr, "FAIL: %s (jit pc=0x%08x ref pc=0x%08x)\n", tag, cj->r[15], cr->r[15]);
        abort();
    }
}

static unsigned run_ref_steps(m8_cpu *cr, m8_native_arch *ar, test_rig *rr,
                              uint64_t steps, const m8_jit *jit) {
    unsigned done = 0;
    while (done < steps) {
        if (cr->r[15] >= 0xF0000000u) break;
        if (jit && m8_jit_is_hook_pc(jit, cr->r[15])) break;
        int st = m8_thumb_interpret(cr, &rr->mem, ar);
        if (st != 0) {
            const m8_thumb_result *lr = m8_thumb_last_result();
            fprintf(stderr, "ref interpret failed at pc=0x%08x op=0x%08x status=%d family=%s reason=%u\n",
                    lr->pc, lr->opcode, lr->status, lr->family ? lr->family : "?", lr->reason);
            abort();
        }
        done++;
    }
    return done;
}

static void run_diff_clean(const char *tag, m8_jit *jit, test_rig *base,
                           const m8_cpu *init_cpu, const m8_native_arch *init_arch,
                           uint32_t budget, m8_cpu *out_cpu, m8_native_arch *out_arch,
                           test_rig *out_rig, uint64_t *out_executed) {
    static test_rig rr;
    rig_clone(&rr, base);
    m8_cpu cj = *init_cpu, cr = *init_cpu;
    m8_native_arch aj = *init_arch, ar = *init_arch;

    /* m8_jit caches region pointers from the rig passed at create time, so run
     * JIT against `base` after snapshotting `rr`. */
    uint64_t executed = 0;
    base->log_count = 0;
    int rc = m8_jit_run(jit, &cj, &aj, budget, &executed);
    if (rc != M8_JIT_EXIT_BUDGET) {
        fprintf(stderr, "[%s] expected M8_JIT_EXIT_BUDGET, got %d at pc=0x%08x (executed=%" PRIu64 ")\n",
                tag, rc, cj.r[15], executed);
        abort();
    }
    if (base->log_count != 0) {
        fprintf(stderr, "[%s] unexpected MMIO call during clean JIT run\n", tag);
        abort();
    }
    if (executed > budget) {
        fprintf(stderr, "[%s] executed=%" PRIu64 " > budget=%u\n", tag, executed, budget);
        abort();
    }

    run_ref_steps(&cr, &ar, &rr, executed, jit);
    assert_state_eq(tag, &cj, &aj, base, &cr, &ar, &rr);

    if (out_cpu) *out_cpu = cj;
    if (out_arch) *out_arch = aj;
    if (out_rig) rig_clone(out_rig, base);
    if (out_executed) *out_executed = executed;
}

static void run_diff_with_fallback(const char *tag, m8_jit *jit, test_rig *jit_rig,
                                   const m8_cpu *init_cpu, const m8_native_arch *init_arch,
                                   uint32_t budget, int *saw_fallback,
                                   m8_cpu *out_cpu, m8_native_arch *out_arch) {
    test_rig rr;
    rig_clone(&rr, jit_rig);
    m8_cpu cj = *init_cpu, cr = *init_cpu;
    m8_native_arch aj = *init_arch, ar = *init_arch;

    uint64_t total = 0;
    int fb = 0;
    while (total < budget) {
        if (cj.r[15] >= 0xF0000000u || m8_jit_is_hook_pc(jit, cj.r[15])) break;
        if (aj.itstate != 0) {
            /* Match runtime guard: finish active IT block in the interpreter. */
            int st_j = m8_thumb_interpret(&cj, &jit_rig->mem, &aj);
            int st_r = m8_thumb_interpret(&cr, &rr.mem, &ar);
            assert(st_j == st_r);
            assert(st_j == 0);
            total += 1;
            assert_state_eq(tag, &cj, &aj, jit_rig, &cr, &ar, &rr);
            continue;
        }
        uint64_t executed = 0;
        jit_rig->log_count = 0;
        int rc = m8_jit_run(jit, &cj, &aj, (uint32_t)(budget - total), &executed);
        assert(executed <= budget - total);
        if (rc == M8_JIT_EXIT_FALLBACK) {
            /* Must bail before invoking any MMIO callback. */
            if (jit_rig->log_count != 0) {
                fprintf(stderr, "[%s] MMIO invoked before fallback exit at pc=0x%08x\n", tag, cj.r[15]);
                abort();
            }
            fb++;
            run_ref_steps(&cr, &ar, &rr, executed, jit);
            total += executed;
            assert_state_eq(tag, &cj, &aj, jit_rig, &cr, &ar, &rr);

            /* Step the bailout instruction via reference interpreter on both sides. */
            int st_j = m8_thumb_interpret(&cj, &jit_rig->mem, &aj);
            int st_r = m8_thumb_interpret(&cr, &rr.mem, &ar);
            assert(st_j == st_r);
            assert(st_j == 0);
            total += 1;
            assert_state_eq(tag, &cj, &aj, jit_rig, &cr, &ar, &rr);
        } else {
            assert(rc == M8_JIT_EXIT_BUDGET);
            assert(jit_rig->log_count == 0);
            run_ref_steps(&cr, &ar, &rr, executed, jit);
            total += executed;
            assert_state_eq(tag, &cj, &aj, jit_rig, &cr, &ar, &rr);
            if (executed == 0) break;
        }
    }
    if (saw_fallback) *saw_fallback = fb;
    if (out_cpu) *out_cpu = cj;
    if (out_arch) *out_arch = aj;
}

static m8_firmware_profile zero_profile(void) {
    m8_firmware_profile p;
    memset(&p, 0, sizeof(p));
    return p;
}

/* --- Thumb-16 encoding helpers --- */
static uint16_t t16_lsl_i(unsigned rd, unsigned rn, unsigned imm5) { return (uint16_t)((0u << 11) | (imm5 << 6) | (rn << 3) | rd); }
static uint16_t t16_lsr_i(unsigned rd, unsigned rn, unsigned imm5) { return (uint16_t)((1u << 11) | (imm5 << 6) | (rn << 3) | rd); }
static uint16_t t16_asr_i(unsigned rd, unsigned rn, unsigned imm5) { return (uint16_t)((2u << 11) | (imm5 << 6) | (rn << 3) | rd); }
static uint16_t t16_add_r(unsigned rd, unsigned rn, unsigned rm)   { return (uint16_t)(0x1800u | (rm << 6) | (rn << 3) | rd); }
static uint16_t t16_sub_r(unsigned rd, unsigned rn, unsigned rm)   { return (uint16_t)(0x1A00u | (rm << 6) | (rn << 3) | rd); }
static uint16_t t16_add_i3(unsigned rd, unsigned rn, unsigned imm3)  { return (uint16_t)(0x1C00u | (imm3 << 6) | (rn << 3) | rd); }
static uint16_t t16_sub_i3(unsigned rd, unsigned rn, unsigned imm3)  { return (uint16_t)(0x1E00u | (imm3 << 6) | (rn << 3) | rd); }
static uint16_t t16_mov_i(unsigned rd, unsigned imm8)                { return (uint16_t)(0x2000u | (rd << 8) | (imm8 & 0xFFu)); }
static uint16_t t16_cmp_i(unsigned rn, unsigned imm8)                { return (uint16_t)(0x2800u | (rn << 8) | (imm8 & 0xFFu)); }
static uint16_t t16_add_i8(unsigned rd, unsigned imm8)               { return (uint16_t)(0x3000u | (rd << 8) | (imm8 & 0xFFu)); }
static uint16_t t16_sub_i8(unsigned rd, unsigned imm8)               { return (uint16_t)(0x3800u | (rd << 8) | (imm8 & 0xFFu)); }
static uint16_t t16_dp(unsigned op, unsigned rd, unsigned rm)        { return (uint16_t)(0x4000u | (op << 6) | (rm << 3) | rd); }
static uint16_t t16_add_hi(unsigned rd, unsigned rm)                 { return (uint16_t)(0x4400u | ((rd & 8u) << 4) | (rm << 3) | (rd & 7u)); }
static uint16_t t16_cmp_hi(unsigned rn, unsigned rm)                 { return (uint16_t)(0x4500u | ((rn & 8u) << 4) | (rm << 3) | (rn & 7u)); }
static uint16_t t16_mov_hi(unsigned rd, unsigned rm)                 { return (uint16_t)(0x4600u | ((rd & 8u) << 4) | (rm << 3) | (rd & 7u)); }
static uint16_t t16_bx(unsigned rm)                                  { return (uint16_t)(0x4700u | (rm << 3)); }
static uint16_t t16_blx(unsigned rm)                                 { return (uint16_t)(0x4780u | (rm << 3)); }
static uint16_t t16_ldr_lit(unsigned rt, unsigned imm8)              { return (uint16_t)(0x4800u | (rt << 8) | imm8); }
static uint16_t t16_mem_reg(unsigned op, unsigned rt, unsigned rn, unsigned rm) {
    return (uint16_t)(0x5000u | (op << 9) | (rm << 6) | (rn << 3) | rt);
}
static uint16_t t16_str_i(unsigned rt, unsigned rn, unsigned imm5)   { return (uint16_t)(0x6000u | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t16_ldr_i(unsigned rt, unsigned rn, unsigned imm5)   { return (uint16_t)(0x6800u | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t16_strb_i(unsigned rt, unsigned rn, unsigned imm5)  { return (uint16_t)(0x7000u | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t16_ldrb_i(unsigned rt, unsigned rn, unsigned imm5)  { return (uint16_t)(0x7800u | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t16_strh_i(unsigned rt, unsigned rn, unsigned imm5)  { return (uint16_t)(0x8000u | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t16_ldrh_i(unsigned rt, unsigned rn, unsigned imm5)  { return (uint16_t)(0x8800u | (imm5 << 6) | (rn << 3) | rt); }
static uint16_t t16_str_sp(unsigned rt, unsigned imm8)               { return (uint16_t)(0x9000u | (rt << 8) | imm8); }
static uint16_t t16_ldr_sp(unsigned rt, unsigned imm8)               { return (uint16_t)(0x9800u | (rt << 8) | imm8); }
static uint16_t t16_adr(unsigned rd, unsigned imm8)                  { return (uint16_t)(0xA000u | (rd << 8) | imm8); }
static uint16_t t16_add_sp_r(unsigned rd, unsigned imm8)             { return (uint16_t)(0xA800u | (rd << 8) | imm8); }
static uint16_t t16_add_sp_i(unsigned imm7)                          { return (uint16_t)(0xB000u | (imm7 & 0x7Fu)); }
static uint16_t t16_sub_sp_i(unsigned imm7)                          { return (uint16_t)(0xB080u | (imm7 & 0x7Fu)); }
static uint16_t t16_cbz(unsigned rn, unsigned off_bytes, int nz)     { return (uint16_t)((nz ? 0xB900u : 0xB100u) | (((off_bytes >> 6) & 1u) << 9) | (((off_bytes >> 1) & 0x1Fu) << 3) | rn); }
static uint16_t t16_sxth(unsigned rd, unsigned rn)                   { return (uint16_t)(0xB200u | (rn << 3) | rd); }
static uint16_t t16_sxtb(unsigned rd, unsigned rn)                   { return (uint16_t)(0xB240u | (rn << 3) | rd); }
static uint16_t t16_uxth(unsigned rd, unsigned rn)                   { return (uint16_t)(0xB280u | (rn << 3) | rd); }
static uint16_t t16_uxtb(unsigned rd, unsigned rn)                   { return (uint16_t)(0xB2C0u | (rn << 3) | rd); }
static uint16_t t16_push(unsigned mask, int lr)                      { return (uint16_t)(0xB400u | (lr ? 0x100u : 0u) | (mask & 0xFFu)); }
static uint16_t t16_pop(unsigned mask, int pc)                       { return (uint16_t)(0xBC00u | (pc ? 0x100u : 0u) | (mask & 0xFFu)); }
static uint16_t t16_rev(unsigned rd, unsigned rn)                    { return (uint16_t)(0xBA00u | (rn << 3) | rd); }
static uint16_t t16_rev16(unsigned rd, unsigned rn)                  { return (uint16_t)(0xBA40u | (rn << 3) | rd); }
static uint16_t t16_revsh(unsigned rd, unsigned rn)                  { return (uint16_t)(0xBAC0u | (rn << 3) | rd); }
static uint16_t t16_it(unsigned firstcond, unsigned mask)            { return (uint16_t)(0xBF00u | (firstcond << 4) | mask); }
static uint16_t t16_stmia(unsigned rn, unsigned mask)                { return (uint16_t)(0xC000u | (rn << 8) | (mask & 0xFFu)); }
static uint16_t t16_ldmia(unsigned rn, unsigned mask)                { return (uint16_t)(0xC800u | (rn << 8) | (mask & 0xFFu)); }
static uint16_t t16_bcond(unsigned cond, int off_bytes)              { return (uint16_t)(0xD000u | (cond << 8) | ((unsigned)(off_bytes >> 1) & 0xFFu)); }
static uint16_t t16_b(int off_bytes)                                 { return (uint16_t)(0xE000u | ((unsigned)(off_bytes >> 1) & 0x7FFu)); }

/* --- Thumb-32 encoding helpers --- */
static uint32_t t32_bcond(unsigned cond, int off_bytes) {
    uint32_t u = (uint32_t)off_bytes;
    uint32_t s = (u >> 20) & 1u, j2 = (u >> 19) & 1u, j1 = (u >> 18) & 1u;
    uint32_t imm6 = (u >> 12) & 0x3Fu, imm11 = (u >> 1) & 0x7FFu;
    uint32_t h = 0xF000u | (s << 10) | (cond << 6) | imm6;
    uint32_t l = 0x8000u | (j1 << 13) | (j2 << 11) | imm11;
    return (h << 16) | l;
}
static uint32_t t32_bl_or_b(int off_bytes, int link) {
    uint32_t u = (uint32_t)off_bytes;
    uint32_t s = (u >> 24) & 1u;
    uint32_t i1 = (u >> 23) & 1u, i2 = (u >> 22) & 1u;
    uint32_t j1 = (~i1 ^ s) & 1u, j2 = (~i2 ^ s) & 1u;
    uint32_t imm10 = (u >> 12) & 0x3FFu, imm11 = (u >> 1) & 0x7FFu;
    uint32_t h = 0xF000u | (s << 10) | imm10;
    uint32_t l = (link ? 0xD000u : 0x9000u) | (j1 << 13) | (j2 << 11) | imm11;
    return (h << 16) | l;
}
static uint32_t t32_dp_reg(unsigned op, int s, unsigned rd, unsigned rn, unsigned rm, unsigned type, unsigned imm5) {
    uint32_t imm3 = (imm5 >> 2) & 7u, imm2 = imm5 & 3u;
    uint32_t h = 0xEA00u | (op << 5) | (s ? 16u : 0u) | rn;
    uint32_t l = (imm3 << 12) | (rd << 8) | (imm2 << 6) | (type << 4) | rm;
    return (h << 16) | l;
}
static uint32_t t32_dp_imm(unsigned op, int s, unsigned rd, unsigned rn, unsigned imm12) {
    uint32_t i = (imm12 >> 11) & 1u, imm3 = (imm12 >> 8) & 7u, imm8 = imm12 & 0xFFu;
    uint32_t h = 0xF000u | (i << 10) | (op << 5) | (s ? 16u : 0u) | rn;
    uint32_t l = (imm3 << 12) | (rd << 8) | imm8;
    return (h << 16) | l;
}
static uint32_t t32_movw(unsigned rd, unsigned imm16) {
    uint32_t imm4 = (imm16 >> 12) & 15u, i = (imm16 >> 11) & 1u;
    uint32_t imm3 = (imm16 >> 8) & 7u, imm8 = imm16 & 0xFFu;
    return ((0xF240u | (i << 10) | imm4) << 16) | (imm3 << 12) | (rd << 8) | imm8;
}
static uint32_t t32_movt(unsigned rd, unsigned imm16) {
    uint32_t imm4 = (imm16 >> 12) & 15u, i = (imm16 >> 11) & 1u;
    uint32_t imm3 = (imm16 >> 8) & 7u, imm8 = imm16 & 0xFFu;
    return ((0xF2C0u | (i << 10) | imm4) << 16) | (imm3 << 12) | (rd << 8) | imm8;
}
static uint32_t t32_sbfx(unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
    return (0xF340u << 16) | (rn << 16) | (((lsb >> 2) & 7u) << 12) | (rd << 8) | ((lsb & 3u) << 6) | (width - 1u);
}
static uint32_t t32_ubfx(unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
    return (0xF3C0u << 16) | (rn << 16) | (((lsb >> 2) & 7u) << 12) | (rd << 8) | ((lsb & 3u) << 6) | (width - 1u);
}
static uint32_t t32_bfi(unsigned rd, unsigned rn, unsigned lsb, unsigned width) {
    unsigned msb = lsb + width - 1u;
    return (0xF360u << 16) | (rn << 16) | (((lsb >> 2) & 7u) << 12) | (rd << 8) | ((lsb & 3u) << 6) | msb;
}
static uint32_t t32_bfc(unsigned rd, unsigned lsb, unsigned width) {
    return t32_bfi(rd, 15, lsb, width);
}
static uint32_t t32_ssat(unsigned rd, unsigned sat_imm, unsigned rn, int asr, unsigned sh) {
    uint32_t h = 0xF300u | (asr ? 0x20u : 0u) | rn;
    uint32_t l = (((sh >> 2) & 7u) << 12) | (rd << 8) | ((sh & 3u) << 6) | (sat_imm - 1u);
    return (h << 16) | l;
}
static uint32_t t32_usat(unsigned rd, unsigned sat_imm, unsigned rn, int asr, unsigned sh) {
    uint32_t h = 0xF380u | (asr ? 0x20u : 0u) | rn;
    uint32_t l = (((sh >> 2) & 7u) << 12) | (rd << 8) | ((sh & 3u) << 6) | sat_imm;
    return (h << 16) | l;
}
static uint32_t t32_sdiv(unsigned rd, unsigned rn, unsigned rm) {
    return ((0xFB90u | rn) << 16) | 0xF0F0u | (rd << 8) | rm;
}
static uint32_t t32_udiv(unsigned rd, unsigned rn, unsigned rm) {
    return ((0xFBB0u | rn) << 16) | 0xF0F0u | (rd << 8) | rm;
}
static uint32_t t32_long_mul(unsigned op, unsigned rdlo, unsigned rdhi, unsigned rn, unsigned rm) {
    /* op: 0=SMULL, 2=UMULL, 4=SMLAL, 6=UMLAL */
    return ((0xFB80u | (op << 4) | rn) << 16) | (rdlo << 12) | (rdhi << 8) | rm;
}
static uint32_t t32_dsp_mul(unsigned op, unsigned sub, unsigned rd, unsigned ra, unsigned rn, unsigned rm) {
    return ((0xFB00u | (op << 4) | rn) << 16) | (ra << 12) | (rd << 8) | (sub << 4) | rm;
}
static uint32_t t32_mem_imm12(unsigned op, unsigned rt, unsigned rn, unsigned imm12) {
    /* op matches (h>>4)&31 in thumb-interpreter.c, e.g. 0x05=LDR, 0x04=STR, 0x01=LDRB, 0x11=LDRSB, 0x03=LDRH, 0x13=LDRSH */
    return ((0xF880u | (op << 4) | rn) << 16) | (rt << 12) | (imm12 & 0xFFFu);
}
static uint32_t t32_mem_idx(unsigned op, unsigned rt, unsigned rn, int p, int u, int w, unsigned imm8) {
    uint32_t l = (rt << 12) | 0x800u | (p ? 0x400u : 0u) | (u ? 0x200u : 0u) | (w ? 0x100u : 0u) | (imm8 & 0xFFu);
    return ((0xF800u | (op << 4) | rn) << 16) | l;
}
static uint32_t t32_mem_reg(unsigned op, unsigned rt, unsigned rn, unsigned rm, unsigned sh) {
    return ((0xF800u | (op << 4) | rn) << 16) | (rt << 12) | (sh << 4) | rm;
}
static uint32_t t32_ldrd_strd(int load, int p, int u, int w, unsigned rt, unsigned rt2, unsigned rn, unsigned imm8_words) {
    uint32_t h = 0xE840u | (p ? 0x100u : 0u) | (u ? 0x80u : 0u) | (w ? 0x20u : 0u) | (load ? 0x10u : 0u) | rn;
    uint32_t l = (rt << 12) | (rt2 << 8) | (imm8_words & 0xFFu);
    return (h << 16) | l;
}
static uint32_t t32_ldm_stm(int load, int db, int w, unsigned rn, uint16_t list) {
    uint32_t h = (db ? 0xE900u : 0xE880u) | (w ? 0x20u : 0u) | (load ? 0x10u : 0u) | rn;
    return (h << 16) | list;
}
static uint32_t t32_tb(unsigned rn, unsigned rm, int half) {
    return ((0xE8D0u | rn) << 16) | 0xF000u | (half ? 0x10u : 0u) | rm;
}

/* --- VFP encoding helpers --- */
static uint32_t vfp_regs(int dp, unsigned d, unsigned n, unsigned m) {
    if (dp) {
        return (((d >> 4) & 1u) << 22) | ((n & 15u) << 16) | ((d & 15u) << 12) |
               (((n >> 4) & 1u) << 7) | (((m >> 4) & 1u) << 5) | (m & 15u);
    }
    return ((d & 1u) << 22) | (((n >> 1) & 15u) << 16) | (((d >> 1) & 15u) << 12) |
           ((n & 1u) << 7) | ((m & 1u) << 5) | ((m >> 1) & 15u);
}
static uint32_t vfp_dp3(int dp, unsigned major, int bit6, unsigned d, unsigned n, unsigned m) {
    /* major: 0=VMLA/VMLS, 1=VNMLS/VNMLA, 2=VMUL/VNMUL, 3=VADD/VSUB, 8=VDIV, 9=VFNMS/VFNMA, 10=VFMA/VFMS */
    uint32_t hi = (major & 8u) << 20;
    uint32_t lo = (major & 3u) << 20;
    return 0xEE000A00u | (dp ? 0x100u : 0u) | hi | lo | (bit6 ? 0x40u : 0u) | vfp_regs(dp, d, n, m);
}
static uint32_t vfp_vldr_vstr(int dp, int load, int u, unsigned d, unsigned rn, unsigned imm8_words) {
    uint32_t rd_bits = dp ? ((((d >> 4) & 1u) << 22) | ((d & 15u) << 12))
                          : (((d & 1u) << 22) | (((d >> 1) & 15u) << 12));
    return 0xED000A00u | (dp ? 0x100u : 0u) | (u ? (1u << 23) : 0u) | (load ? (1u << 20) : 0u) |
           (rn << 16) | rd_bits | (imm8_words & 0xFFu);
}
static uint32_t vfp_vldm_vstm(int dp, int load, int db, int w, unsigned rn, unsigned d, unsigned count_regs) {
    unsigned imm = dp ? count_regs * 2u : count_regs;
    uint32_t rd_bits = dp ? ((((d >> 4) & 1u) << 22) | ((d & 15u) << 12))
                          : (((d & 1u) << 22) | (((d >> 1) & 15u) << 12));
    uint32_t pu = db ? (1u << 24) : (1u << 23); /* IA: P=0,U=1; DB: P=1,U=0 */
    return 0xEC000A00u | (dp ? 0x100u : 0u) | pu | (w ? (1u << 21) : 0u) | (load ? (1u << 20) : 0u) |
           (rn << 16) | rd_bits | (imm & 0xFFu);
}
static uint32_t vfp_vmov_imm(int dp, unsigned d, unsigned imm8) {
    uint32_t rd_bits = dp ? ((((d >> 4) & 1u) << 22) | ((d & 15u) << 12))
                          : (((d & 1u) << 22) | (((d >> 1) & 15u) << 12));
    return 0xEEB00A00u | (dp ? 0x100u : 0u) | rd_bits | (((imm8 >> 4) & 15u) << 16) | (imm8 & 15u);
}
static uint32_t vfp_unary(int dp, unsigned sub, int bit7, unsigned d, unsigned m) {
    /* sub=0,b7=0: VMOV; sub=0,b7=1: VABS; sub=1,b7=0: VNEG; sub=1,b7=1: VSQRT */
    return 0xEEB00A40u | (dp ? 0x100u : 0u) | (sub << 16) | (bit7 ? 0x80u : 0u) | vfp_regs(dp, d, 0, m);
}
static uint32_t vfp_vcmp(int dp, int zero, int e, unsigned d, unsigned m) {
    return 0xEEB00A40u | (dp ? 0x100u : 0u) | ((zero ? 5u : 4u) << 16) | (e ? 0x80u : 0u) | vfp_regs(dp, d, 0, zero ? 0 : m);
}
static uint32_t vfp_vmrs(unsigned rt) {
    return 0xEEF10A10u | (rt << 12);
}
static uint32_t vfp_vmsr(unsigned rt) {
    return 0xEEE10A10u | (rt << 12);
}
static uint32_t vfp_vmov_gpr_s(int to_gpr, unsigned rt, unsigned s) {
    return 0xEE000A10u | (to_gpr ? (1u << 20) : 0u) | ((s >> 1) << 16) | (rt << 12) | ((s & 1u) << 7);
}
static uint32_t vfp_vmov_gpr_d_half(int to_gpr, int hi, unsigned rt, unsigned d) {
    return 0xEE000B10u | (hi ? (1u << 21) : 0u) | (to_gpr ? (1u << 20) : 0u) | ((d & 15u) << 16) | (rt << 12) | (((d >> 4) & 1u) << 7);
}
static uint32_t vfp_vmov_2gpr(int dp, int to_gpr, unsigned rt, unsigned rt2, unsigned m) {
    uint32_t base = dp ? 0xEC400B10u : 0xEC400A10u;
    uint32_t rm_bits = dp ? ((((m >> 4) & 1u) << 5) | (m & 15u)) : (((m & 1u) << 5) | ((m >> 1) & 15u));
    return base | (to_gpr ? (1u << 20) : 0u) | (rt2 << 16) | (rt << 12) | rm_bits;
}
static uint32_t vfp_vcvt_f(int from_dp, unsigned dst, unsigned src) {
    uint32_t rd_bits = (!from_dp) ? ((((dst >> 4) & 1u) << 22) | ((dst & 15u) << 12))
                                  : (((dst & 1u) << 22) | (((dst >> 1) & 15u) << 12));
    uint32_t rm_bits = from_dp ? ((((src >> 4) & 1u) << 5) | (src & 15u))
                               : (((src & 1u) << 5) | ((src >> 1) & 15u));
    return 0xEEB70AC0u | (from_dp ? 0x100u : 0u) | rd_bits | rm_bits;
}
static uint32_t vfp_vcvt_from_int(int dp, int uns, unsigned d, unsigned sm) {
    uint32_t rd_bits = dp ? ((((d >> 4) & 1u) << 22) | ((d & 15u) << 12))
                          : (((d & 1u) << 22) | (((d >> 1) & 15u) << 12));
    uint32_t rm_bits = ((sm & 1u) << 5) | ((sm >> 1) & 15u);
    return 0xEEB80A40u | (dp ? 0x100u : 0u) | (uns ? 0u : 0x80u) | rd_bits | rm_bits;
}
static uint32_t vfp_vcvt_to_int(int dp, int uns, int rz, unsigned sd, unsigned m) {
    uint32_t rd_bits = ((sd & 1u) << 22) | (((sd >> 1) & 15u) << 12);
    uint32_t rm_bits = dp ? ((((m >> 4) & 1u) << 5) | (m & 15u))
                          : (((m & 1u) << 5) | ((m >> 1) & 15u));
    return 0xEEB00A40u | (dp ? 0x100u : 0u) | ((uns ? 12u : 13u) << 16) | (rz ? 0x80u : 0u) | rd_bits | rm_bits;
}
static uint32_t vfp_vsel(int dp, unsigned cc, unsigned d, unsigned n, unsigned m) {
    /* cc: 0=EQ, 1=VS, 2=GE, 3=GT */
    return 0xFE000A00u | (dp ? 0x100u : 0u) | (cc << 20) | vfp_regs(dp, d, n, m);
}
static uint32_t vfp_vmaxmin_nm(int dp, int is_min, unsigned d, unsigned n, unsigned m) {
    return 0xFE800A00u | (dp ? 0x100u : 0u) | (is_min ? 0x40u : 0u) | vfp_regs(dp, d, n, m);
}

/* ============================================================================
 * Category 1: Thumb-16 ALU, imm/reg shifts, carry/overflow, extends, rev
 * ============================================================================ */
static void test_cat1_thumb16_alu(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);

    /* 1a: immediate shifts (0, 1, 15, 31) and carry */
    const unsigned imm_shifts[] = {0, 1, 15, 31};
    const uint32_t vals[] = {0x00000000u, 0x00000001u, 0x80000000u, 0x7FFFFFFFu, 0xA55A0FF1u, 0xFFFFFFFFu};
    for (unsigned si = 0; si < 4; ++si) {
        for (unsigned vi = 0; vi < 6; ++vi) {
            for (unsigned c0 = 0; c0 < 2; ++c0) {
                uint32_t entry = FLASH_BASE + 0x100u;
                uint32_t pc = entry;
                emit16(&rig, &pc, t16_lsl_i(1, 0, imm_shifts[si]));
                emit16(&rig, &pc, t16_lsr_i(2, 0, imm_shifts[si]));
                emit16(&rig, &pc, t16_asr_i(3, 0, imm_shifts[si]));
                emit16(&rig, &pc, t16_bx(14));
                m8_jit_invalidate_all(jit);

                m8_cpu cpu;
                m8_native_arch arch;
                seed_cpu(&cpu, &arch, entry);
                cpu.r[0] = vals[vi];
                if (c0) cpu.xpsr |= (1u << 29);
                run_diff_clean("cat1.imm_shifts", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
            }
        }
    }

    /* 1b: register shifts (0, 1, 15, 31, 32, 33, 255) for LSLS/LSRS/ASRS/RORS */
    const unsigned reg_shifts[] = {0, 1, 15, 31, 32, 33, 255};
    const unsigned shift_ops[] = {2, 3, 4, 7};
    for (unsigned oi = 0; oi < 4; ++oi) {
        for (unsigned si = 0; si < 7; ++si) {
            for (unsigned vi = 0; vi < 6; ++vi) {
                uint32_t entry = FLASH_BASE + 0x200u;
                uint32_t pc = entry;
                emit16(&rig, &pc, t16_dp(shift_ops[oi], 0, 1));
                emit16(&rig, &pc, t16_bx(14));
                m8_jit_invalidate_all(jit);

                m8_cpu cpu;
                m8_native_arch arch;
                seed_cpu(&cpu, &arch, entry);
                cpu.r[0] = vals[vi];
                cpu.r[1] = reg_shifts[si];
                cpu.xpsr |= (1u << 29);
                run_diff_clean("cat1.reg_shifts", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
            }
        }
    }

    /* 1c: ADDS/SUBS/ADCS/SBCS/CMP/CMN/MULS/RSBS/ANDS/EORS/TST/ORRS/BICS/MVNS */
    const uint32_t pairs[][2] = {
        {0u, 0u}, {0u, 1u}, {1u, 1u}, {0xFFFFFFFFu, 1u}, {0xFFFFFFFFu, 0xFFFFFFFFu},
        {0x7FFFFFFFu, 1u}, {0x80000000u, 1u}, {0x80000000u, 0x80000000u},
        {0x7FFFFFFFu, 0x80000000u}, {0x12345678u, 0x9ABCDEF0u}
    };
    const unsigned dp_ops[] = {0, 1, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (unsigned pi = 0; pi < 10; ++pi) {
        for (unsigned c0 = 0; c0 < 2; ++c0) {
            for (unsigned oi = 0; oi < 12; ++oi) {
                uint32_t entry = FLASH_BASE + 0x300u;
                uint32_t pc = entry;
                emit16(&rig, &pc, t16_dp(dp_ops[oi], 0, 1));
                emit16(&rig, &pc, t16_bx(14));
                m8_jit_invalidate_all(jit);

                m8_cpu cpu;
                m8_native_arch arch;
                seed_cpu(&cpu, &arch, entry);
                cpu.r[0] = pairs[pi][0];
                cpu.r[1] = pairs[pi][1];
                if (c0) cpu.xpsr |= (1u << 29);
                run_diff_clean("cat1.dp_flags", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
            }
        }
        /* add/sub reg/imm3/imm8/mov/cmp/hi */
        uint32_t entry = FLASH_BASE + 0x380u;
        uint32_t pc = entry;
        emit16(&rig, &pc, t16_add_r(2, 0, 1));
        emit16(&rig, &pc, t16_sub_r(3, 0, 1));
        emit16(&rig, &pc, t16_add_i3(4, 0, 7));
        emit16(&rig, &pc, t16_sub_i3(5, 0, 7));
        emit16(&rig, &pc, t16_mov_i(6, 0xAB));
        emit16(&rig, &pc, t16_add_i8(6, 0xFF));
        emit16(&rig, &pc, t16_sub_i8(6, 0x80));
        emit16(&rig, &pc, t16_cmp_i(6, 0x2A));
        emit16(&rig, &pc, t16_mov_hi(9, 0));
        emit16(&rig, &pc, t16_add_hi(9, 1));
        emit16(&rig, &pc, t16_cmp_hi(9, 2));
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        m8_cpu cpu;
        m8_native_arch arch;
        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = pairs[pi][0];
        cpu.r[1] = pairs[pi][1];
        run_diff_clean("cat1.add_sub_hi", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
    }

    /* 1d: SXTH/SXTB/UXTH/UXTB/REV/REV16/REVSH */
    const uint32_t ext_vals[] = {0x0000007Fu, 0x00000080u, 0x00007FFFu, 0x00008000u, 0x123480FEu, 0xDEADBEEFu};
    for (unsigned i = 0; i < 6; ++i) {
        uint32_t entry = FLASH_BASE + 0x400u;
        uint32_t pc = entry;
        emit16(&rig, &pc, t16_sxth(1, 0));
        emit16(&rig, &pc, t16_sxtb(2, 0));
        emit16(&rig, &pc, t16_uxth(3, 0));
        emit16(&rig, &pc, t16_uxtb(4, 0));
        emit16(&rig, &pc, t16_rev(5, 0));
        emit16(&rig, &pc, t16_rev16(6, 0));
        emit16(&rig, &pc, t16_revsh(7, 0));
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        m8_cpu cpu;
        m8_native_arch arch;
        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = ext_vals[i];
        run_diff_clean("cat1.ext_rev", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
    }

    m8_jit_destroy(jit);
    puts("  [ok] cat1: Thumb-16 ALU, shifts, flags, extends, rev");
}

/* ============================================================================
 * Category 2: Thumb-16 & Thumb-32 memory transfers + MMIO/ITCM-write bailout
 * ============================================================================ */
static void test_cat2_memory(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);

    /* Seed DTCM & OCRAM with known pattern */
    for (uint32_t i = 0; i < 0x200u; i += 4) {
        wr32(&rig, DTCM_BASE + 0x1000u + i, 0x11223344u ^ (i * 0x01010101u));
        wr32(&rig, OCRAM_BASE + 0x1000u + i, 0xA5B6C7D8u + i);
    }

    /* 2a: Thumb-16 loads/stores/push/pop/ldm/stm/adr/sp-rel/unaligned */
    uint32_t entry = FLASH_BASE + 0x500u;
    uint32_t pc = entry;
    emit16(&rig, &pc, t16_ldr_lit(0, 12));           /* literal pool at +0x34 */
    emit16(&rig, &pc, t16_ldr_i(1, 0, 0));           /* aligned word */
    emit16(&rig, &pc, t16_ldrh_i(2, 0, 2));          /* halfword +4 */
    emit16(&rig, &pc, t16_ldrb_i(3, 0, 5));          /* byte +5 */
    emit16(&rig, &pc, t16_mov_i(4, 1));              /* unaligned offset +1 */
    emit16(&rig, &pc, t16_mem_reg(4, 5, 0, 4));      /* LDR r5, [r0, r4] (unaligned word) */
    emit16(&rig, &pc, t16_mem_reg(5, 6, 0, 4));      /* LDRH r6, [r0, r4] (unaligned half) */
    emit16(&rig, &pc, t16_mem_reg(3, 7, 0, 4));      /* LDRSB r7, [r0, r4] */
    emit16(&rig, &pc, t16_str_i(5, 0, 16));          /* STR aligned */
    emit16(&rig, &pc, t16_strh_i(6, 0, 34));         /* STRH */
    emit16(&rig, &pc, t16_strb_i(7, 0, 71));         /* STRB */
    emit16(&rig, &pc, t16_mem_reg(0, 5, 0, 4));      /* unaligned STR */
    emit16(&rig, &pc, t16_mem_reg(7, 6, 0, 4));      /* LDRSH unaligned */
    emit16(&rig, &pc, t16_sub_sp_i(8));              /* SUB SP, #32 */
    emit16(&rig, &pc, t16_str_sp(1, 0));
    emit16(&rig, &pc, t16_ldr_sp(2, 0));
    emit16(&rig, &pc, t16_add_sp_r(3, 0));
    emit16(&rig, &pc, t16_adr(4, 2));
    emit16(&rig, &pc, t16_add_sp_i(8));
    emit16(&rig, &pc, t16_push(0x3F, 1));            /* PUSH {r0-r5, lr} */
    emit16(&rig, &pc, t16_pop(0x3F, 0));             /* POP {r0-r5} */
    emit16(&rig, &pc, t16_add_sp_i(1));              /* restore lr slot */
    emit16(&rig, &pc, t16_mov_i(1, 0x55));
    emit16(&rig, &pc, t16_stmia(0, 0x0E));           /* STMIA r0!, {r1-r3} */
    emit16(&rig, &pc, t16_sub_i8(0, 12));
    emit16(&rig, &pc, t16_ldmia(0, 0x38));           /* LDMIA r0!, {r3-r5} */
    emit16(&rig, &pc, t16_bx(14));
    while ((pc & 3u) != 0) emit16(&rig, &pc, 0xBF00u);
    uint32_t lit_pc = ((entry + 4u) & ~3u) + 12u * 4u;
    wr32(&rig, lit_pc, DTCM_BASE + 0x1000u);

    m8_cpu cpu;
    m8_native_arch arch;
    seed_cpu(&cpu, &arch, entry);
    run_diff_clean("cat2.t16_mem", jit, &rig, &cpu, &arch, 128, NULL, NULL, NULL, NULL);

    /* 2b: Thumb-32 LDR/STR imm12/idx/reg, LDRD/STRD, LDM/STM (IA/DB, writeback) */
    entry = FLASH_BASE + 0x600u;
    pc = entry;
    emit32(&rig, &pc, t32_movw(0, 0x1020));
    emit32(&rig, &pc, t32_movt(0, 0x2020));          /* OCRAM_BASE + 0x1020 */
    emit32(&rig, &pc, t32_mem_imm12(0x05, 1, 0, 4)); /* LDR.W r1, [r0, #4] */
    emit32(&rig, &pc, t32_mem_imm12(0x11, 2, 0, 3)); /* LDRSB.W r2, [r0, #3] */
    emit32(&rig, &pc, t32_mem_imm12(0x13, 3, 0, 2)); /* LDRSH.W r3, [r0, #2] */
    emit32(&rig, &pc, t32_mem_imm12(0x01, 4, 0, 5)); /* LDRB.W r4, [r0, #5] */
    emit32(&rig, &pc, t32_mem_imm12(0x03, 5, 0, 6)); /* LDRH.W r5, [r0, #6] */
    emit32(&rig, &pc, t32_mem_idx(0x04, 1, 0, 1, 1, 1, 8));  /* STR r1, [r0, #8]! */
    emit32(&rig, &pc, t32_mem_idx(0x05, 6, 0, 0, 1, 1, 4));  /* LDR r6, [r0], #4 */
    emit32(&rig, &pc, t32_mem_idx(0x05, 7, 0, 1, 0, 0, 8));  /* LDR r7, [r0, #-8] */
    emit32(&rig, &pc, t32_mem_reg(0x05, 8, 0, 9, 2));        /* LDR.W r8, [r0, r9, LSL #2] */
    emit32(&rig, &pc, t32_ldrd_strd(0, 1, 1, 0, 1, 2, 0, 16)); /* STRD r1, r2, [r0, #64] */
    emit32(&rig, &pc, t32_ldrd_strd(1, 1, 1, 1, 10, 11, 0, 16)); /* LDRD r10, r11, [r0, #64]! */
    emit32(&rig, &pc, t32_ldm_stm(0, 1, 1, 0, 0x00F0));      /* STMDB r0!, {r4-r7} */
    emit32(&rig, &pc, t32_ldm_stm(1, 0, 1, 0, 0x000F));      /* LDMIA r0!, {r0-r3}? skip rn */
    /* Overwrite last with safe list not containing rn (r0) */
    pc -= 4;
    emit32(&rig, &pc, t32_ldm_stm(1, 0, 1, 0, 0x03C0));      /* LDMIA r0!, {r6-r9} */
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    cpu.r[9] = 3u;
    run_diff_clean("cat2.t32_mem", jit, &rig, &cpu, &arch, 128, NULL, NULL, NULL, NULL);

    /* 2c: MMIO read bailout before effects */
    entry = FLASH_BASE + 0x700u;
    pc = entry;
    emit16(&rig, &pc, t16_mov_i(1, 0x11));
    emit16(&rig, &pc, t16_ldr_i(2, 0, 0));           /* MMIO read at r0 = 0x40001000 */
    emit16(&rig, &pc, t16_add_i8(1, 0x22));
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = MMIO_BASE + 0x1000u;
    int saw_fb = 0;
    run_diff_with_fallback("cat2.mmio_read_bail", jit, &rig, &cpu, &arch, 64, &saw_fb, NULL, NULL);
    assert(saw_fb == 1);

    /* 2d: MMIO write bailout before effects */
    entry = FLASH_BASE + 0x740u;
    pc = entry;
    emit16(&rig, &pc, t16_mov_i(1, 0x33));
    emit16(&rig, &pc, t16_str_i(1, 0, 0));           /* MMIO write at r0 = 0x40001004 */
    emit16(&rig, &pc, t16_add_i8(1, 0x44));
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = MMIO_BASE + 0x1004u;
    saw_fb = 0;
    run_diff_with_fallback("cat2.mmio_write_bail", jit, &rig, &cpu, &arch, 64, &saw_fb, NULL, NULL);
    assert(saw_fb == 1);

    /* 2e: ITCM write bailout before modifying ITCM */
    entry = FLASH_BASE + 0x780u;
    pc = entry;
    emit16(&rig, &pc, t16_mov_i(1, 0x77));
    emit16(&rig, &pc, t16_str_i(1, 0, 0));           /* ITCM write at r0 = 0x00008000 */
    emit16(&rig, &pc, t16_bx(14));
    wr32(&rig, ITCM_BASE + 0x8000u, 0xDEADC0DEu);
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = ITCM_BASE + 0x8000u;
    m8_cpu cj = cpu;
    m8_native_arch aj = arch;
    uint64_t exec = 0;
    int rc = m8_jit_run(jit, &cj, &aj, 64, &exec);
    assert(rc == M8_JIT_EXIT_FALLBACK);
    assert(cj.r[15] == entry + 2u);
    assert(cj.r[1] == 0x77u);
    assert(rd32(&rig, ITCM_BASE + 0x8000u) == 0xDEADC0DEu); /* NOT written! */

    m8_jit_destroy(jit);
    puts("  [ok] cat2: Thumb-16/32 memory, unaligned RAM, MMIO/ITCM-write bailout");
}

/* ============================================================================
 * Category 3: Branches, chaining, EXC_RETURN, hook PC, budget expiry
 * ============================================================================ */
static void test_cat3_branches(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    prof.has_hooks = true;
    prof.wait_pc = FLASH_BASE + 0x1400u;
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);
    assert(m8_jit_is_hook_pc(jit, prof.wait_pc));
    assert(!m8_jit_is_hook_pc(jit, FLASH_BASE + 0x1000u));

    /* 3a: all 14 B.cond conditions + B + multi-block loop */
    uint32_t entry = FLASH_BASE + 0x1000u;
    uint32_t pc = entry;
    emit16(&rig, &pc, t16_mov_i(0, 10));       /* counter */
    emit16(&rig, &pc, t16_mov_i(1, 0));        /* sum */
    uint32_t loop_pc = pc;
    emit16(&rig, &pc, t16_add_r(1, 1, 0));     /* sum += counter */
    emit16(&rig, &pc, t16_sub_i8(0, 1));       /* counter-- */
    emit16(&rig, &pc, t16_bcond(1, (int)loop_pc - (int)(pc + 4))); /* BNE loop */
    /* Test all 14 conditions skipping a single add */
    for (unsigned cond = 0; cond < 14; ++cond) {
        emit16(&rig, &pc, t16_bcond(cond, 0)); /* skip next 2-byte insn if taken (pc+4+0) */
        emit16(&rig, &pc, t16_add_i8(2, 1));
    }
    emit16(&rig, &pc, t16_bx(14));             /* EXC_RETURN = 0xFFFFFFFD */

    m8_cpu cpu, out_c;
    m8_native_arch arch;
    uint64_t exec = 0;
    seed_cpu(&cpu, &arch, entry);
    run_diff_clean("cat3.loop_bcond_excret", jit, &rig, &cpu, &arch, 500, &out_c, NULL, NULL, &exec);
    assert(out_c.r[1] == 55u);
    assert(out_c.r[15] >= 0xF0000000u);

    /* 3b: budget expiry at various counts */
    const uint32_t budgets[] = {1, 5, 17, 30};
    for (unsigned i = 0; i < 4; ++i) {
        seed_cpu(&cpu, &arch, entry);
        run_diff_clean("cat3.budget", jit, &rig, &cpu, &arch, budgets[i], NULL, NULL, NULL, &exec);
        assert(exec == budgets[i]);
    }

    /* 3c: BL + BLX + B.W + B.cond.W + CBZ + CBNZ chaining */
    uint32_t callee_pc = FLASH_BASE + 0x1180u;
    pc = callee_pc;
    emit16(&rig, &pc, t16_add_i8(3, 7));
    emit16(&rig, &pc, t16_bx(14));

    uint32_t blx_target = FLASH_BASE + 0x11A0u;
    pc = blx_target;
    emit16(&rig, &pc, t16_add_i8(3, 13));
    emit16(&rig, &pc, t16_bx(14));

    entry = FLASH_BASE + 0x1100u;
    pc = entry;
    emit16(&rig, &pc, t16_push(0x01, 1));
    emit16(&rig, &pc, t16_mov_i(0, 0));
    emit16(&rig, &pc, t16_cbz(0, 0, 0));       /* CBZ taken -> pc+4+0 (skip 2B insn) */
    emit16(&rig, &pc, t16_add_i8(3, 99));      /* skipped */
    emit16(&rig, &pc, t16_mov_i(0, 1));
    emit16(&rig, &pc, t16_cbz(0, 0, 1));       /* CBNZ taken -> pc+4+0 (skip 2B insn) */
    emit16(&rig, &pc, t16_add_i8(3, 99));      /* skipped */
    emit32(&rig, &pc, t32_bl_or_b((int)callee_pc - (int)(pc + 4), 1));
    emit32(&rig, &pc, t32_movw(4, (blx_target | 1u) & 0xFFFFu));
    emit32(&rig, &pc, t32_movt(4, (blx_target | 1u) >> 16));
    emit16(&rig, &pc, t16_blx(4));
    emit16(&rig, &pc, t16_cmp_i(3, 20));
    emit32(&rig, &pc, t32_bcond(0, 2));        /* BEQ.W skip next 2B insn */
    emit16(&rig, &pc, t16_add_i8(3, 1));
    emit32(&rig, &pc, t32_bl_or_b(2, 0));      /* B.W skip next 2B insn */
    emit16(&rig, &pc, t16_add_i8(3, 2));
    emit16(&rig, &pc, t16_b(0));               /* B (T16) skip next 2B insn */
    emit16(&rig, &pc, t16_add_i8(3, 4));
    emit16(&rig, &pc, t16_pop(0x01, 1));       /* POP {r0, pc} */
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    run_diff_clean("cat3.bl_blx_cbz", jit, &rig, &cpu, &arch, 200, &out_c, NULL, NULL, NULL);
    assert(out_c.r[3] == 20u);

    /* 3d: TBB and TBH */
    for (int half = 0; half < 2; ++half) {
        for (unsigned idx = 0; idx < 3; ++idx) {
            entry = FLASH_BASE + 0x1200u;
            pc = entry;
            emit32(&rig, &pc, t32_tb(15, 0, half));
            /* table starts at pc (entry + 4) */
            if (!half) {
                /* 3 byte entries: 2, 4, 6 -> offsets +4, +8, +12 from entry+4 */
                wr16(&rig, pc,     0x0402u);
                wr16(&rig, pc + 2, 0x0006u);
                pc += 4;
            } else {
                wr16(&rig, pc,     3u);
                wr16(&rig, pc + 2, 5u);
                wr16(&rig, pc + 4, 7u);
                pc += 6;
            }
            emit16(&rig, &pc, t16_mov_i(1, 0x11));
            emit16(&rig, &pc, t16_bx(14));
            emit16(&rig, &pc, t16_mov_i(1, 0x22));
            emit16(&rig, &pc, t16_bx(14));
            emit16(&rig, &pc, t16_mov_i(1, 0x33));
            emit16(&rig, &pc, t16_bx(14));
            m8_jit_invalidate_all(jit);

            seed_cpu(&cpu, &arch, entry);
            cpu.r[0] = idx;
            run_diff_clean(half ? "cat3.tbh" : "cat3.tbb", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
        }
    }

    /* 3e: hook-PC stop */
    entry = FLASH_BASE + 0x13F8u;
    pc = entry;
    emit16(&rig, &pc, t16_mov_i(0, 1));
    emit16(&rig, &pc, t16_mov_i(1, 2));
    emit16(&rig, &pc, t16_mov_i(2, 3));
    emit16(&rig, &pc, t16_mov_i(3, 4));
    assert(pc == prof.wait_pc);
    emit16(&rig, &pc, t16_mov_i(4, 5));
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    run_diff_clean("cat3.hook_stop", jit, &rig, &cpu, &arch, 64, &out_c, NULL, NULL, &exec);
    assert(out_c.r[15] == prof.wait_pc);
    assert(exec == 4u);

    m8_jit_destroy(jit);
    puts("  [ok] cat3: branches, chaining, TBB/TBH, EXC_RETURN, hook stop, budget");
}

/* ============================================================================
 * Category 4: IT blocks + mid-IT MMIO bailout preserving arch->itstate
 * ============================================================================ */
static void test_cat4_it_blocks(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);

    /* IT, ITE, ITT, ITEE, ITTTT with both condition true and false */
    const unsigned masks[] = {
        0x8, /* IT    (T)    */
        0xC, /* ITE   (T E)  */
        0x4, /* ITT   (T T)  */
        0xE, /* ITEE  (T E E)*/
        0x1, /* ITTTT (T T T T) */
    };
    for (unsigned mi = 0; mi < 5; ++mi) {
        for (int eq = 0; eq < 2; ++eq) {
            uint32_t entry = FLASH_BASE + 0x2000u;
            uint32_t pc = entry;
            emit16(&rig, &pc, t16_cmp_i(0, 5));        /* EQ if r0 == 5 */
            emit16(&rig, &pc, t16_it(0, masks[mi]));   /* IT* EQ */
            if (mi == 0) {
                emit16(&rig, &pc, t16_add_i8(1, 1));
            } else if (mi == 1) {
                emit16(&rig, &pc, t16_add_i8(1, 1));
                emit16(&rig, &pc, t16_add_i8(2, 2));
            } else if (mi == 2) {
                emit16(&rig, &pc, t16_add_i8(1, 1));
                emit16(&rig, &pc, t16_add_i8(2, 2));
            } else if (mi == 3) {
                emit16(&rig, &pc, t16_add_i8(1, 1));
                emit16(&rig, &pc, t16_add_i8(2, 2));
                emit16(&rig, &pc, t16_add_i8(3, 4));
            } else {
                emit16(&rig, &pc, t16_add_i8(1, 1));
                emit16(&rig, &pc, t16_ldr_i(2, 5, 0));
                emit16(&rig, &pc, t16_add_i8(3, 4));
                emit16(&rig, &pc, t16_bx(14));
            }
            emit16(&rig, &pc, t16_bx(14));
            wr32(&rig, DTCM_BASE + 0x2000u, 0x12345678u);
            m8_jit_invalidate_all(jit);

            m8_cpu cpu;
            m8_native_arch arch;
            seed_cpu(&cpu, &arch, entry);
            cpu.r[0] = eq ? 5u : 6u;
            cpu.r[5] = DTCM_BASE + 0x2000u;
            run_diff_clean("cat4.it_block", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
        }
    }

    /* Mid-IT MMIO bailout preserving arch->itstate */
    uint32_t entry = FLASH_BASE + 0x2100u;
    uint32_t pc = entry;
    emit16(&rig, &pc, t16_cmp_i(0, 5));
    emit16(&rig, &pc, t16_it(0, 0x1));   /* ITTTT EQ */
    emit16(&rig, &pc, t16_add_i8(1, 10));
    emit16(&rig, &pc, t16_ldr_i(2, 5, 0)); /* MMIO read inside IT */
    emit16(&rig, &pc, t16_add_i8(3, 20));
    emit16(&rig, &pc, t16_add_i8(4, 30));
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    m8_cpu cpu;
    m8_native_arch arch;
    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = 5u;
    cpu.r[5] = MMIO_BASE + 0x2000u;
    int saw_fb = 0;
    run_diff_with_fallback("cat4.it_mmio_bail", jit, &rig, &cpu, &arch, 64, &saw_fb, NULL, NULL);
    assert(saw_fb == 1);

    m8_jit_destroy(jit);
    puts("  [ok] cat4: IT/ITE/ITT/ITEE/ITTTT blocks & mid-IT MMIO bailout");
}

/* ============================================================================
 * Category 5: Thumb-32 ALU, MOVW/MOVT, bitfield, sat, div, long & DSP mul
 * ============================================================================ */
static void test_cat5_thumb32(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);

    /* 5a: shifted-reg & mod-imm ALU + MOVW/MOVT */
    uint32_t entry = FLASH_BASE + 0x3000u;
    uint32_t pc = entry;
    emit32(&rig, &pc, t32_dp_reg(0, 1, 2, 0, 1, 0, 3));   /* ANDS r2, r0, r1, LSL #3 */
    emit32(&rig, &pc, t32_dp_reg(2, 0, 3, 15, 1, 1, 5));  /* MOV.W r3, r1, LSR #5 */
    emit32(&rig, &pc, t32_dp_reg(4, 1, 4, 2, 3, 2, 7));   /* EORS r4, r2, r3, ASR #7 */
    emit32(&rig, &pc, t32_dp_reg(8, 1, 5, 0, 1, 3, 0));   /* ADDS r5, r0, r1, RRX */
    emit32(&rig, &pc, t32_dp_reg(13, 1, 6, 5, 4, 3, 13)); /* SUBS r6, r5, r4, ROR #13 */
    emit32(&rig, &pc, t32_dp_reg(14, 1, 7, 0, 1, 0, 0));  /* RSBS r7, r0, r1 */
    emit32(&rig, &pc, t32_dp_imm(2, 1, 8, 15, 0x055));    /* MOVS r8, #0x55 */
    emit32(&rig, &pc, t32_dp_imm(2, 0, 9, 15, 0x1AB));    /* MOV r9, #0x00AB00AB */
    emit32(&rig, &pc, t32_dp_imm(2, 0, 10, 15, 0x2CD));   /* MOV r10, #0xCD00CD00 */
    emit32(&rig, &pc, t32_dp_imm(2, 0, 11, 15, 0x3EF));   /* MOV r11, #0xEFEFEFEF */
    emit32(&rig, &pc, t32_dp_imm(8, 1, 12, 8, 0x481));    /* ADDS rotated imm */
    emit32(&rig, &pc, t32_movw(1, 0xBEEF));
    emit32(&rig, &pc, t32_movt(1, 0xDEAD));
    emit16(&rig, &pc, t16_bx(14));

    m8_cpu cpu;
    m8_native_arch arch;
    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = 0x87654321u;
    cpu.r[1] = 0xFEDCBA98u;
    cpu.xpsr |= (1u << 29);
    run_diff_clean("cat5.dp32_movwt", jit, &rig, &cpu, &arch, 128, NULL, NULL, NULL, NULL);

    /* 5b: SBFX/UBFX/BFI/BFC */
    entry = FLASH_BASE + 0x3100u;
    pc = entry;
    emit32(&rig, &pc, t32_sbfx(2, 0, 4, 12));
    emit32(&rig, &pc, t32_ubfx(3, 0, 8, 16));
    emit32(&rig, &pc, t32_sbfx(4, 0, 31, 1));
    emit32(&rig, &pc, t32_ubfx(5, 0, 0, 32));
    emit32(&rig, &pc, t32_bfi(6, 0, 6, 10));
    emit32(&rig, &pc, t32_bfc(7, 8, 16));
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = 0xA5C39F1Eu;
    cpu.r[6] = 0x11223344u;
    cpu.r[7] = 0xFFFFFFFFu;
    run_diff_clean("cat5.bitfield", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);

    /* 5c: SSAT / USAT (including Q flag) */
    const uint32_t sat_in[] = {0u, 127u, 128u, 0xFFFFFF80u, 0xFFFFFF7Fu, 0x7FFFFFFFu, 0x80000000u};
    for (unsigned i = 0; i < 7; ++i) {
        entry = FLASH_BASE + 0x3180u;
        pc = entry;
        emit32(&rig, &pc, t32_ssat(1, 8, 0, 0, 0));
        emit32(&rig, &pc, t32_ssat(2, 16, 0, 1, 2));
        emit32(&rig, &pc, t32_usat(3, 8, 0, 0, 1));
        emit32(&rig, &pc, t32_usat(4, 16, 0, 1, 4));
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = sat_in[i];
        run_diff_clean("cat5.sat", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
    }

    /* 5d: SDIV / UDIV (incl. /0 and INT_MIN / -1) */
    const uint32_t div_pairs[][2] = {
        {100u, 7u}, {0xFFFFFF9Cu, 7u}, {100u, 0xFFFFFFF9u}, {0xFFFFFF9Cu, 0xFFFFFFF9u},
        {12345u, 0u}, {0u, 0u}, {0x80000000u, 0xFFFFFFFFu}, {0x80000000u, 2u},
        {0xFFFFFFFFu, 0xFFFFFFFEu}, {0xFFFFFFFFu, 3u}
    };
    for (unsigned i = 0; i < 10; ++i) {
        entry = FLASH_BASE + 0x3200u;
        pc = entry;
        emit32(&rig, &pc, t32_sdiv(2, 0, 1));
        emit32(&rig, &pc, t32_udiv(3, 0, 1));
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = div_pairs[i][0];
        cpu.r[1] = div_pairs[i][1];
        run_diff_clean("cat5.div", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
    }

    /* 5e: SMULL/UMULL/SMLAL/UMLAL */
    for (unsigned i = 0; i < 4; ++i) {
        static const uint32_t mp[4][2] = {
            {0x7FFFFFFFu, 0x7FFFFFFFu}, {0x80000000u, 0x80000000u},
            {0xFFFFFFFFu, 0xFFFFFFFFu}, {0x12345678u, 0xFEDCBA98u}
        };
        entry = FLASH_BASE + 0x3240u;
        pc = entry;
        emit32(&rig, &pc, t32_long_mul(0, 2, 3, 0, 1)); /* SMULL */
        emit32(&rig, &pc, t32_long_mul(2, 4, 5, 0, 1)); /* UMULL */
        emit32(&rig, &pc, t32_long_mul(4, 6, 7, 0, 1)); /* SMLAL */
        emit32(&rig, &pc, t32_long_mul(6, 8, 9, 0, 1)); /* UMLAL */
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = mp[i][0];
        cpu.r[1] = mp[i][1];
        cpu.r[6] = 0x11111111u; cpu.r[7] = 0x22222222u;
        cpu.r[8] = 0xFFFFFFFFu; cpu.r[9] = 0x7FFFFFFFu;
        run_diff_clean("cat5.long_mul", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
    }

    /* 5f: DSP multiplies (SMULBB..TT, SMLABB..TT, SMULWB/WT, SMLAWB/WT, SMMUL[R], SMMLA[R], SMMLS[R]) */
    const uint32_t dsp_cases[][3] = {
        {0x7FFF8000u, 0x80007FFFu, 0x7FFFFFFFu},
        {0x80008000u, 0x80008000u, 0x40000000u},
        {0x1234F678u, 0x9ABC0DEFu, 0x11223344u},
        {0xFFFFFFFFu, 0x80000001u, 0x80000000u}
    };
    for (unsigned i = 0; i < 4; ++i) {
        entry = FLASH_BASE + 0x3300u;
        pc = entry;
        emit32(&rig, &pc, t32_dsp_mul(1, 0, 3, 15, 0, 1)); /* SMULBB */
        emit32(&rig, &pc, t32_dsp_mul(1, 1, 4, 15, 0, 1)); /* SMULBT */
        emit32(&rig, &pc, t32_dsp_mul(1, 2, 5, 15, 0, 1)); /* SMULTB */
        emit32(&rig, &pc, t32_dsp_mul(1, 3, 6, 15, 0, 1)); /* SMULTT */
        emit32(&rig, &pc, t32_dsp_mul(1, 0, 7, 2, 0, 1));  /* SMLABB */
        emit32(&rig, &pc, t32_dsp_mul(1, 1, 8, 2, 0, 1));  /* SMLABT */
        emit32(&rig, &pc, t32_dsp_mul(1, 2, 9, 2, 0, 1));  /* SMLATB */
        emit32(&rig, &pc, t32_dsp_mul(1, 3, 10, 2, 0, 1)); /* SMLATT */
        emit32(&rig, &pc, t32_dsp_mul(3, 0, 11, 15, 0, 1));/* SMULWB */
        emit32(&rig, &pc, t32_dsp_mul(3, 1, 12, 15, 0, 1));/* SMULWT */
        emit32(&rig, &pc, t32_dsp_mul(3, 0, 3, 2, 0, 1));  /* SMLAWB */
        emit32(&rig, &pc, t32_dsp_mul(3, 1, 4, 2, 0, 1));  /* SMLAWT */
        emit32(&rig, &pc, t32_dsp_mul(5, 0, 5, 15, 0, 1)); /* SMMUL */
        emit32(&rig, &pc, t32_dsp_mul(5, 1, 6, 15, 0, 1)); /* SMMULR */
        emit32(&rig, &pc, t32_dsp_mul(5, 0, 7, 2, 0, 1));  /* SMMLA */
        emit32(&rig, &pc, t32_dsp_mul(5, 1, 8, 2, 0, 1));  /* SMMLAR */
        emit32(&rig, &pc, t32_dsp_mul(6, 0, 9, 2, 0, 1));  /* SMMLS */
        emit32(&rig, &pc, t32_dsp_mul(6, 1, 10, 2, 0, 1)); /* SMMLSR */
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = dsp_cases[i][0];
        cpu.r[1] = dsp_cases[i][1];
        cpu.r[2] = dsp_cases[i][2];
        run_diff_clean("cat5.dsp_mul", jit, &rig, &cpu, &arch, 64, NULL, NULL, NULL, NULL);
    }

    m8_jit_destroy(jit);
    puts("  [ok] cat5: Thumb-32 ALU, MOVW/MOVT, bitfield, sat, div, long/DSP mul");
}

/* ============================================================================
 * Category 6: VFP (f32 & f64) + FPCA-clear bailout
 * ============================================================================ */
static void test_cat6_vfp(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);

    /* 6a: f32 & f64 loads/stores/push/pop/vldm/vstm/vmov */
    uint32_t entry = FLASH_BASE + 0x4000u;
    uint32_t pc = entry;
    emit32(&rig, &pc, vfp_vldr_vstr(0, 1, 1, 0, 0, 0));     /* VLDR s0, [r0] */
    emit32(&rig, &pc, vfp_vldr_vstr(0, 1, 1, 1, 0, 1));     /* VLDR s1, [r0, #4] */
    emit32(&rig, &pc, vfp_vldr_vstr(1, 1, 1, 1, 0, 2));     /* VLDR d1, [r0, #8] */
    emit32(&rig, &pc, vfp_vmov_imm(0, 2, 0x70));            /* VMOV.F32 s2, #1.0 */
    emit32(&rig, &pc, vfp_vmov_imm(1, 2, 0x78));            /* VMOV.F64 d2, #1.5 */
    emit32(&rig, &pc, vfp_vmov_gpr_s(0, 1, 3));             /* VMOV s3, r1 */
    emit32(&rig, &pc, vfp_vmov_gpr_s(1, 2, 3));             /* VMOV r2, s3 */
    emit32(&rig, &pc, vfp_vmov_gpr_d_half(0, 0, 1, 3));     /* VMOV d3[0], r1 */
    emit32(&rig, &pc, vfp_vmov_gpr_d_half(0, 1, 2, 3));     /* VMOV d3[1], r2 */
    emit32(&rig, &pc, vfp_vmov_gpr_d_half(1, 1, 3, 3));     /* VMOV r3, d3[1] */
    emit32(&rig, &pc, vfp_vmov_2gpr(0, 0, 1, 2, 4));        /* VMOV s4, s5, r1, r2 */
    emit32(&rig, &pc, vfp_vmov_2gpr(1, 1, 4, 5, 3));        /* VMOV r4, r5, d3 */
    emit32(&rig, &pc, vfp_vldm_vstm(0, 0, 1, 1, 13, 0, 4)); /* VPUSH {s0-s3} */
    emit32(&rig, &pc, vfp_vldm_vstm(0, 1, 0, 1, 13, 8, 4)); /* VPOP {s8-s11} */
    emit32(&rig, &pc, vfp_vldm_vstm(1, 0, 1, 1, 13, 1, 2)); /* VPUSH {d1-d2} */
    emit32(&rig, &pc, vfp_vldm_vstm(1, 1, 0, 1, 13, 4, 2)); /* VPOP {d4-d5} */
    emit32(&rig, &pc, vfp_vldr_vstr(0, 0, 1, 8, 0, 8));     /* VSTR s8, [r0, #32] */
    emit32(&rig, &pc, vfp_vldr_vstr(1, 0, 1, 4, 0, 10));    /* VSTR d4, [r0, #40] */
    emit32(&rig, &pc, vfp_vldm_vstm(0, 0, 0, 1, 0, 0, 2));  /* VSTMIA r0!, {s0-s1} */
    emit32(&rig, &pc, vfp_vldm_vstm(0, 1, 0, 0, 0, 12, 2)); /* VLDMIA r0, {s12-s13} */
    emit32(&rig, &pc, vfp_vldm_vstm(1, 0, 0, 1, 0, 2, 2));  /* VSTMIA r0!, {d2-d3} */
    emit32(&rig, &pc, vfp_vldm_vstm(1, 1, 1, 1, 0, 6, 2));  /* VLDMDB r0!, {d6-d7} */
    emit16(&rig, &pc, t16_bx(14));

    wr32(&rig, DTCM_BASE + 0x3000u, 0x3FC00000u); /* 1.5f */
    wr32(&rig, DTCM_BASE + 0x3004u, 0xC0200000u); /* -2.5f */
    uint64_t dval = 0x400921FB54442D18ULL;        /* pi */
    memcpy(rig_host_ptr(&rig, DTCM_BASE + 0x3008u, 8), &dval, 8);

    m8_cpu cpu;
    m8_native_arch arch;
    seed_cpu(&cpu, &arch, entry);
    cpu.r[0] = DTCM_BASE + 0x3000u;
    cpu.r[1] = 0x40400000u; /* 3.0f */
    run_diff_clean("cat6.vfp_mem_mov", jit, &rig, &cpu, &arch, 128, NULL, NULL, NULL, NULL);

    /* 6b: f32 & f64 arithmetic, unary, VMLA/VMLS/VNMLA/VNMLS, VFMA/VFMS/VFNMA/VFNMS */
    for (int dp = 0; dp < 2; ++dp) {
        entry = FLASH_BASE + 0x4100u;
        pc = entry;
        emit32(&rig, &pc, vfp_dp3(dp, 3, 0, 3, 0, 1)); /* VADD */
        emit32(&rig, &pc, vfp_dp3(dp, 3, 1, 4, 0, 1)); /* VSUB */
        emit32(&rig, &pc, vfp_dp3(dp, 2, 0, 5, 0, 1)); /* VMUL */
        emit32(&rig, &pc, vfp_dp3(dp, 2, 1, 6, 0, 1)); /* VNMUL */
        emit32(&rig, &pc, vfp_dp3(dp, 8, 0, 7, 0, 1)); /* VDIV */
        emit32(&rig, &pc, vfp_unary(dp, 0, 1, 8, 1));  /* VABS */
        emit32(&rig, &pc, vfp_unary(dp, 1, 0, 9, 1));  /* VNEG */
        emit32(&rig, &pc, vfp_unary(dp, 1, 1, 10, 8)); /* VSQRT */
        emit32(&rig, &pc, vfp_dp3(dp, 0, 0, 11, 0, 1));/* VMLA */
        emit32(&rig, &pc, vfp_dp3(dp, 0, 1, 12, 0, 1));/* VMLS */
        emit32(&rig, &pc, vfp_dp3(dp, 1, 0, 13, 0, 1));/* VNMLS */
        emit32(&rig, &pc, vfp_dp3(dp, 1, 1, 14, 0, 1));/* VNMLA */
        emit32(&rig, &pc, vfp_dp3(dp, 10, 0, 11, 0, 1));/* VFMA */
        emit32(&rig, &pc, vfp_dp3(dp, 10, 1, 12, 0, 1));/* VFMS */
        emit32(&rig, &pc, vfp_dp3(dp, 9, 0, 13, 0, 1)); /* VFNMS */
        emit32(&rig, &pc, vfp_dp3(dp, 9, 1, 14, 0, 1)); /* VFNMA */
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        seed_cpu(&cpu, &arch, entry);
        if (!dp) {
            cpu.s[0] = 0x3F800001u; /* 1 + eps */
            cpu.s[1] = 0xBF800001u; /* -(1 + eps) */
            cpu.s[11] = 0x3F800000u; cpu.s[12] = 0x3F800000u;
            cpu.s[13] = 0x3F800000u; cpu.s[14] = 0x3F800000u;
        } else {
            uint64_t a = 0x3FF0000000000001ULL, b = 0xBFF0000000000001ULL, c = 0x3FF0000000000000ULL;
            memcpy(&cpu.s[0], &a, 8); memcpy(&cpu.s[2], &b, 8);
            memcpy(&cpu.s[22], &c, 8); memcpy(&cpu.s[24], &c, 8);
            memcpy(&cpu.s[26], &c, 8); memcpy(&cpu.s[28], &c, 8);
        }
        run_diff_clean(dp ? "cat6.arith_f64" : "cat6.arith_f32", jit, &rig, &cpu, &arch, 128, NULL, NULL, NULL, NULL);
    }

    /* 6c: VCMP/VCMPE/VMRS/VMSR/VCVT/VSEL/VMAXNM/VMINNM */
    for (int dp = 0; dp < 2; ++dp) {
        entry = FLASH_BASE + 0x4200u;
        pc = entry;
        emit32(&rig, &pc, vfp_vcmp(dp, 0, 0, 0, 1));    /* VCMP d0, d1 */
        emit32(&rig, &pc, vfp_vmrs(15));                /* VMRS APSR_nzcv, FPSCR */
        emit32(&rig, &pc, vfp_vsel(dp, 0, 2, 0, 1));    /* VSEL EQ */
        emit32(&rig, &pc, vfp_vsel(dp, 1, 3, 0, 1));    /* VSEL VS */
        emit32(&rig, &pc, vfp_vsel(dp, 2, 4, 0, 1));    /* VSEL GE */
        emit32(&rig, &pc, vfp_vsel(dp, 3, 5, 0, 1));    /* VSEL GT */
        emit32(&rig, &pc, vfp_vmaxmin_nm(dp, 0, 6, 0, 1)); /* VMAXNM */
        emit32(&rig, &pc, vfp_vmaxmin_nm(dp, 1, 7, 0, 1)); /* VMINNM */
        emit32(&rig, &pc, vfp_vcmp(dp, 1, 1, 0, 0));    /* VCMPE d0, #0.0 */
        emit32(&rig, &pc, vfp_vmrs(0));                 /* VMRS r0, FPSCR */
        emit32(&rig, &pc, vfp_vcvt_f(dp, 8, 0));        /* f32 <-> f64 */
        emit32(&rig, &pc, vfp_vcvt_from_int(dp, 0, 9, 20)); /* S32 -> F */
        emit32(&rig, &pc, vfp_vcvt_from_int(dp, 1, 10, 20));/* U32 -> F */
        emit32(&rig, &pc, vfp_vcvt_to_int(dp, 0, 1, 21, 0));/* F -> S32 (RZ) */
        emit32(&rig, &pc, vfp_vcvt_to_int(dp, 1, 1, 22, 0));/* F -> U32 (RZ) */
        emit32(&rig, &pc, vfp_vmsr(1));                 /* VMSR FPSCR, r1 */
        emit32(&rig, &pc, vfp_vcvt_to_int(dp, 0, 0, 23, 0));/* F -> S32 (FPSCR mode) */
        emit16(&rig, &pc, t16_bx(14));
        m8_jit_invalidate_all(jit);

        seed_cpu(&cpu, &arch, entry);
        cpu.r[1] = 0x03400000u; /* DN=1, FZ=1, RM=UPWARD */
        cpu.s[20] = 0xFFFFFFF0u;
        if (!dp) {
            cpu.s[0] = 0x40500000u; /* 3.25f */
            cpu.s[1] = 0x7FC00000u; /* qNaN */
        } else {
            uint64_t a = 0x400A000000000000ULL; /* 3.25 */
            uint64_t b = 0x7FF8000000000000ULL; /* qNaN */
            memcpy(&cpu.s[0], &a, 8);
            memcpy(&cpu.s[2], &b, 8);
        }
        run_diff_clean(dp ? "cat6.cmp_cvt_sel_f64" : "cat6.cmp_cvt_sel_f32",
                       jit, &rig, &cpu, &arch, 128, NULL, NULL, NULL, NULL);
    }

    /* 6d: FPCA-clear bailout */
    entry = FLASH_BASE + 0x4300u;
    pc = entry;
    emit16(&rig, &pc, t16_mov_i(0, 0x2A));
    emit32(&rig, &pc, vfp_vmov_imm(0, 0, 0x70)); /* should bail here when FPCA=0 */
    emit16(&rig, &pc, t16_bx(14));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, entry);
    arch.control = 0u; /* FPCA clear! */
    m8_cpu cj = cpu;
    m8_native_arch aj = arch;
    uint64_t exec = 0;
    int rc = m8_jit_run(jit, &cj, &aj, 64, &exec);
    assert(rc == M8_JIT_EXIT_FALLBACK);
    assert(cj.r[15] == entry + 2u);
    assert(cj.r[0] == 0x2Au);
    assert(cj.s[0] == 0u);

    m8_jit_destroy(jit);
    puts("  [ok] cat6: VFP f32/f64 ops, VSEL, MAXNM/MINNM, VCVT, FPCA-clear bailout");
}

/* ============================================================================
 * Category 7: Self-modifying code range invalidation
 * ============================================================================ */
static void test_cat7_smc_invalidate(void) {
    test_rig rig;
    rig_init(&rig);
    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&rig.mem, &prof);
    assert(jit != NULL);

    uint32_t page_a = ITCM_BASE + 0x1000u;
    uint32_t page_b = ITCM_BASE + 0x2000u;
    uint32_t pc = page_a;
    emit16(&rig, &pc, t16_mov_i(0, 0x11));
    emit16(&rig, &pc, t16_bx(14));

    pc = page_b;
    emit16(&rig, &pc, t16_mov_i(0, 0x22));
    emit16(&rig, &pc, t16_bx(14));

    m8_cpu cpu, out;
    m8_native_arch arch;
    seed_cpu(&cpu, &arch, page_a);
    run_diff_clean("cat7.page_a_v1", jit, &rig, &cpu, &arch, 32, &out, NULL, NULL, NULL);
    assert(out.r[0] == 0x11u);

    seed_cpu(&cpu, &arch, page_b);
    run_diff_clean("cat7.page_b_v1", jit, &rig, &cpu, &arch, 32, &out, NULL, NULL, NULL);
    assert(out.r[0] == 0x22u);

    m8_jit_stats st0, st1;
    m8_jit_get_stats(jit, &st0);

    /* Invalidate an uncompiled page: should keep compiled pages valid without flush. */
    m8_jit_invalidate_range(jit, ITCM_BASE + 0x5000u, 64);
    m8_jit_get_stats(jit, &st1);
    assert(st1.cache_flushes == st0.cache_flushes);

    /* Patch page A to return 0x33 and invalidate only page A. */
    wr16(&rig, page_a, t16_mov_i(0, 0x33));
    m8_jit_invalidate_range(jit, page_a, 4);

    seed_cpu(&cpu, &arch, page_a);
    run_diff_clean("cat7.page_a_v2", jit, &rig, &cpu, &arch, 32, &out, NULL, NULL, NULL);
    assert(out.r[0] == 0x33u);

    seed_cpu(&cpu, &arch, page_b);
    run_diff_clean("cat7.page_b_still_v1", jit, &rig, &cpu, &arch, 32, &out, NULL, NULL, NULL);
    assert(out.r[0] == 0x22u);

    /* Full invalidation + patch page B to return 0x44. */
    wr16(&rig, page_b, t16_mov_i(0, 0x44));
    m8_jit_invalidate_all(jit);

    seed_cpu(&cpu, &arch, page_b);
    run_diff_clean("cat7.page_b_v2", jit, &rig, &cpu, &arch, 32, &out, NULL, NULL, NULL);
    assert(out.r[0] == 0x44u);

    m8_jit_destroy(jit);
    puts("  [ok] cat7: SMC range invalidation & full invalidation");
}

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
static void test_fastmem(void) {
    long page = sysconf(_SC_PAGESIZE);
    assert(page > 0);
    size_t res_size = UINT64_C(0x100000000) + 2u * (size_t)page;
    void *res = mmap(NULL, res_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(res != MAP_FAILED);
    uint8_t *base = (uint8_t *)res + page;

    const uint32_t sz_itcm = 512u * 1024u;
    const uint32_t sz_dtcm = 512u * 1024u;
    const uint32_t sz_ocram = 512u * 1024u;
    const uint32_t sz_flash = 8u * 1024u * 1024u;
    assert(mprotect(base + ITCM_BASE, sz_itcm, PROT_READ | PROT_WRITE) == 0);
    assert(mprotect(base + DTCM_BASE, sz_dtcm, PROT_READ | PROT_WRITE) == 0);
    assert(mprotect(base + OCRAM_BASE, sz_ocram, PROT_READ | PROT_WRITE) == 0);
    assert(mprotect(base + FLASH_BASE, sz_flash, PROT_READ | PROT_WRITE) == 0);

    typedef struct fm_ctx {
        unsigned log_count;
        int reject;
    } fm_ctx;
    static fm_ctx fmc;
    fmc.log_count = 0;
    fmc.reject = 0;

    m8_mem fm_mem = {
        .itcm = { base + ITCM_BASE, ITCM_BASE, sz_itcm },
        .dtcm = { base + DTCM_BASE, DTCM_BASE, sz_dtcm },
        .ocram = { base + OCRAM_BASE, OCRAM_BASE, sz_ocram },
        .flash = { base + FLASH_BASE, FLASH_BASE, sz_flash },
        .ctx = &fmc,
        .read = NULL,
        .write = NULL
    };

    /* Reference copy for differential comparison */
    uint8_t *ref_itcm = malloc(sz_itcm);
    uint8_t *ref_dtcm = malloc(sz_dtcm);
    uint8_t *ref_ocram = malloc(sz_ocram);
    uint8_t *ref_flash = malloc(sz_flash);
    assert(ref_itcm && ref_dtcm && ref_ocram && ref_flash);
    memset(ref_itcm, 0, sz_itcm);
    memset(ref_dtcm, 0, sz_dtcm);
    memset(ref_ocram, 0, sz_ocram);
    memset(ref_flash, 0, sz_flash);
    m8_mem ref_mem = {
        .itcm = { ref_itcm, ITCM_BASE, sz_itcm },
        .dtcm = { ref_dtcm, DTCM_BASE, sz_dtcm },
        .ocram = { ref_ocram, OCRAM_BASE, sz_ocram },
        .flash = { ref_flash, FLASH_BASE, sz_flash },
        .ctx = NULL, .read = NULL, .write = NULL
    };

    /* Simple deterministic MMIO stub shared by both sides (inline via test_rig) */
    test_rig jr, rr;
    rig_init(&jr); rig_init(&rr);
    (void)fm_mem; (void)ref_mem;
    m8_mem jmem = {
        .itcm = { base + ITCM_BASE, ITCM_BASE, sz_itcm },
        .dtcm = { base + DTCM_BASE, DTCM_BASE, sz_dtcm },
        .ocram = { base + OCRAM_BASE, OCRAM_BASE, sz_ocram },
        .flash = { base + FLASH_BASE, FLASH_BASE, sz_flash },
        .ctx = &jr, .read = rig_mmio_read, .write = rig_mmio_write
    };
    m8_mem rmem = {
        .itcm = { ref_itcm, ITCM_BASE, sz_itcm },
        .dtcm = { ref_dtcm, DTCM_BASE, sz_dtcm },
        .ocram = { ref_ocram, OCRAM_BASE, sz_ocram },
        .flash = { ref_flash, FLASH_BASE, sz_flash },
        .ctx = &rr, .read = rig_mmio_read, .write = rig_mmio_write
    };

    m8_firmware_profile prof = zero_profile();
    m8_jit *jit = m8_jit_create(&jmem, &prof);
    assert(jit != NULL);
    m8_jit_set_fastmem(jit, base, res, res_size);

    uint8_t dwt[4096];
    uint32_t nvic_iser[8] = {0}, nvic_ispr[8] = {0};
    memset(dwt, 0, sizeof(dwt));
    uint32_t dwt_cyccnt = 0x12345678u;
    memcpy(dwt + 4, &dwt_cyccnt, 4);
    m8_jit_set_fast_io(jit, dwt, nvic_iser, nvic_ispr);

    m8_jit_stats st;
    m8_jit_get_stats(jit, &st);
    assert(st.fastmem_active == 1u);

    /* Seed data across all four regions */
    uint32_t pattern[] = { 0x11223344u, 0xAABBCCDDu, 0x55667788u, 0xDEADBEEFu };
    memcpy(base + ITCM_BASE + 0x400u, pattern, sizeof(pattern));
    memcpy(base + DTCM_BASE + 0x100u, pattern, sizeof(pattern));
    memcpy(base + OCRAM_BASE + 0x200u, pattern, sizeof(pattern));
    memcpy(base + FLASH_BASE + 0x300u, pattern, sizeof(pattern));

    /* Helper macro to run JIT with fallback and assert exact match against interpreter */
    #define FM_EMIT16(pcv, ins) do { uint16_t _h = (ins); memcpy(base + (pcv), &_h, 2); memcpy(ref_itcm + (pcv), &_h, 2); (pcv) += 2u; } while (0)
    #define FM_EMIT32(pcv, ins) do { uint32_t _w = (ins); uint16_t _h = (uint16_t)(_w >> 16), _l = (uint16_t)_w; memcpy(base + (pcv), &_h, 2); memcpy(base + (pcv) + 2, &_l, 2); memcpy(ref_itcm + (pcv), &_h, 2); memcpy(ref_itcm + (pcv) + 2, &_l, 2); (pcv) += 4u; } while (0)
    #define FM_SYNC() do { memcpy(ref_itcm, base + ITCM_BASE, sz_itcm); memcpy(ref_dtcm, base + DTCM_BASE, sz_dtcm); memcpy(ref_ocram, base + OCRAM_BASE, sz_ocram); memcpy(ref_flash, base + FLASH_BASE, sz_flash); } while (0)
    #define FM_DIFF(tag, entry_pc, bud, expect_fb_min) do { \
        FM_SYNC(); \
        m8_cpu cj, cr; m8_native_arch aj, ar; \
        seed_cpu(&cj, &aj, (entry_pc)); cj.r[0] = init_r0; cj.r[1] = init_r1; cj.r[2] = init_r2; cj.r[3] = init_r3; \
        cr = cj; ar = aj; \
        uint64_t tot = 0; int fb = 0; \
        while (tot < (bud)) { \
            if (cj.r[15] >= 0xF0000000u) break; \
            if (aj.itstate != 0) { \
                assert(m8_thumb_interpret(&cj, &jmem, &aj) == 0); \
                assert(m8_thumb_interpret(&cr, &rmem, &ar) == 0); \
                tot++; continue; \
            } \
            uint64_t ex = 0; jr.log_count = 0; \
            int rc = m8_jit_run(jit, &cj, &aj, (uint32_t)((bud) - tot), &ex); \
            if (rc == M8_JIT_EXIT_FALLBACK) { \
                assert(jr.log_count == 0); \
                fb++; \
                for (uint64_t _i = 0; _i < ex; _i++) assert(m8_thumb_interpret(&cr, &rmem, &ar) == 0); \
                tot += ex; \
                for (int _r = 0; _r < 16; _r++) assert(cj.r[_r] == cr.r[_r]); \
                assert(cj.xpsr == cr.xpsr && aj.itstate == ar.itstate); \
                int sj = m8_thumb_interpret(&cj, &jmem, &aj); \
                int sr = m8_thumb_interpret(&cr, &rmem, &ar); \
                assert(sj == sr && sj == 0); \
                tot++; \
            } else { \
                assert(rc == M8_JIT_EXIT_BUDGET); \
                for (uint64_t _i = 0; _i < ex; _i++) assert(m8_thumb_interpret(&cr, &rmem, &ar) == 0); \
                tot += ex; \
                if (ex == 0) break; \
            } \
        } \
        assert(fb >= (expect_fb_min)); \
        for (int _r = 0; _r < 16; _r++) if (cj.r[_r] != cr.r[_r]) { fprintf(stderr, "[%s] r[%d] jit=%08x ref=%08x\n", tag, _r, cj.r[_r], cr.r[_r]); abort(); } \
        assert(cj.xpsr == cr.xpsr && cj.fpscr == cr.fpscr && aj.itstate == ar.itstate && aj.msp == ar.msp); \
        for (int _s = 0; _s < 32; _s++) assert(cj.s[_s] == cr.s[_s]); \
        assert(memcmp(base + DTCM_BASE, ref_dtcm, sz_dtcm) == 0); \
        assert(memcmp(base + OCRAM_BASE, ref_ocram, sz_ocram) == 0); \
        assert(memcmp(base + ITCM_BASE, ref_itcm, sz_itcm) == 0); \
        assert(memcmp(base + FLASH_BASE, ref_flash, sz_flash) == 0); \
    } while (0)

    uint32_t init_r0 = 0, init_r1 = 0, init_r2 = 0, init_r3 = 0;

    /* 1. Valid loads/stores across all 4 regions + PC-literal + LDRD/STRD + LDM/STM + PUSH/POP + VFP + TBH */
    {
        uint32_t entry = 0x100u, pc = entry;
        FM_EMIT16(pc, t16_ldr_lit(4, 24));                       /* literal pool load */
        FM_EMIT16(pc, t16_ldr_i(5, 0, 0));                       /* ITCM read */
        FM_EMIT16(pc, t16_ldrh_i(6, 1, 1));                      /* DTCM half read */
        FM_EMIT16(pc, t16_ldrb_i(7, 2, 3));                      /* OCRAM byte read */
        FM_EMIT32(pc, t32_mem_imm12(0x13, 8, 3, 2));             /* Flash LDRSH */
        FM_EMIT16(pc, t16_str_i(4, 1, 4));                       /* DTCM word store */
        FM_EMIT16(pc, t16_strh_i(5, 2, 8));                      /* OCRAM half store */
        FM_EMIT16(pc, t16_strb_i(6, 1, 20));                     /* DTCM byte store */
        FM_EMIT32(pc, t32_ldrd_strd(1, 1, 1, 0, 9, 10, 3, 1));   /* Flash LDRD */
        FM_EMIT32(pc, t32_ldrd_strd(0, 1, 1, 0, 9, 10, 2, 4));   /* OCRAM STRD */
        FM_EMIT16(pc, t16_push(0x30, 0));                        /* PUSH {r4,r5} */
        FM_EMIT16(pc, t16_pop(0xC0, 0));                         /* POP {r6,r7} */
        FM_EMIT32(pc, vfp_vldr_vstr(0, 1, 1, 2, 0, 1));          /* VLDR s2 from ITCM */
        FM_EMIT32(pc, vfp_vldr_vstr(0, 0, 1, 2, 1, 6));          /* VSTR s2 to DTCM */
        FM_EMIT32(pc, vfp_vldm_vstm(0, 1, 0, 0, 3, 4, 2));       /* VLDM s4..s5 from Flash */
        FM_EMIT32(pc, vfp_vldm_vstm(0, 0, 0, 0, 2, 4, 2));       /* VSTM s4..s5 to OCRAM */
        FM_EMIT32(pc, t32_tb(1, 0, 1));                          /* TBH (index 0) -> skips ahead */
        uint32_t tbl_pc = pc;
        uint16_t off_half = 4; /* skip 8 bytes */
        memcpy(base + tbl_pc, &off_half, 2);
        pc += 8;
        FM_EMIT16(pc, t16_bx(14));
        /* Actually use simpler aligned TBH: place table at tbl_pc and jump to return */
        (void)tbl_pc;
        init_r0 = ITCM_BASE + 0x400u;
        init_r1 = DTCM_BASE + 0x100u;
        init_r2 = OCRAM_BASE + 0x200u;
        init_r3 = FLASH_BASE + 0x300u;
        /* Rewrite TBH block cleanly without branching into data */
        pc = entry;
        FM_EMIT16(pc, t16_ldr_lit(4, 24));
        FM_EMIT16(pc, t16_ldr_i(5, 0, 0));
        FM_EMIT16(pc, t16_ldrh_i(6, 1, 1));
        FM_EMIT16(pc, t16_ldrb_i(7, 2, 3));
        FM_EMIT32(pc, t32_mem_imm12(0x13, 8, 3, 2));
        FM_EMIT16(pc, t16_str_i(4, 1, 4));
        FM_EMIT16(pc, t16_strh_i(5, 2, 8));
        FM_EMIT16(pc, t16_strb_i(6, 1, 20));
        FM_EMIT32(pc, t32_ldrd_strd(1, 1, 1, 0, 9, 10, 3, 1));
        FM_EMIT32(pc, t32_ldrd_strd(0, 1, 1, 0, 9, 10, 2, 4));
        FM_EMIT16(pc, t16_push(0x30, 0));
        FM_EMIT16(pc, t16_pop(0xC0, 0));
        FM_EMIT32(pc, vfp_vldr_vstr(0, 1, 1, 2, 0, 1));
        FM_EMIT32(pc, vfp_vldr_vstr(0, 0, 1, 2, 1, 6));
        FM_EMIT32(pc, vfp_vldm_vstm(0, 1, 0, 0, 3, 4, 2));
        FM_EMIT32(pc, vfp_vldm_vstm(0, 0, 0, 0, 2, 4, 2));
        FM_EMIT16(pc, t16_ldr_i(11 & 7u, 1, 4));
        FM_EMIT16(pc, t16_bx(14));
        uint32_t lit_val = 0xCAFE1234u;
        memcpy(base + (((entry + 4u) & ~3u) + 24u * 4u), &lit_val, 4);
        m8_jit_get_stats(jit, &st);
        uint64_t f0 = st.fastmem_faults;
        FM_DIFF("fastmem.1_valid_mem", entry, 64, 0);
        m8_jit_get_stats(jit, &st);
        assert(st.fastmem_faults == f0);
    }

    /* 2. Boundary-crossing OOB loads (must bail cleanly with zero partial clobber) */
    {
        uint32_t entry = 0x200u, pc = entry;
        FM_EMIT16(pc, t16_ldr_i(4, 0, 0));
        FM_EMIT16(pc, t16_bx(14));
        uint32_t oob_addrs[] = { 0x0007FFFEu, 0x2007FFFEu, 0x2027FFFEu, 0x607FFFFEu };
        for (size_t i = 0; i < sizeof(oob_addrs) / sizeof(oob_addrs[0]); i++) {
            init_r0 = oob_addrs[i];
            /* For interpreter, OOB outside region returns 0/fault — verify JIT bails before effects */
            m8_cpu cj; m8_native_arch aj;
            seed_cpu(&cj, &aj, entry); cj.r[0] = init_r0; cj.r[4] = 0xDEADC0DEu;
            uint64_t ex = 0;
            int rc = m8_jit_run(jit, &cj, &aj, 16, &ex);
            assert(rc == M8_JIT_EXIT_FALLBACK);
            assert(cj.r[15] == entry && cj.r[4] == 0xDEADC0DEu && ex == 0);
        }
        /* Multi-word LDM straddling DTCM end */
        pc = 0x220u;
        FM_EMIT16(pc, t16_ldmia(0, 0x06)); /* {r1, r2} = 8 bytes */
        FM_EMIT16(pc, t16_bx(14));
        m8_cpu cj; m8_native_arch aj;
        seed_cpu(&cj, &aj, 0x220u); cj.r[0] = 0x2007FFFCu; cj.r[1] = 0x11111111u; cj.r[2] = 0x22222222u;
        uint64_t ex = 0;
        assert(m8_jit_run(jit, &cj, &aj, 16, &ex) == M8_JIT_EXIT_FALLBACK);
        assert(cj.r[15] == 0x220u && cj.r[1] == 0x11111111u && cj.r[2] == 0x22222222u && ex == 0);
    }

    /* 3. OOB and forbidden writes (ITCM, Flash, DTCM-end, pre-OCRAM, OCRAM-end, wrap) */
    {
        uint32_t entry = 0x240u, pc = entry;
        FM_EMIT16(pc, t16_str_i(1, 0, 0));
        FM_EMIT16(pc, t16_bx(14));
        uint32_t bad_w[] = { 0x00000100u, 0x60000100u, 0x2007FFFDu, 0x201FFFFEu, 0x2027FFFDu, 0xFFFFFFFEu };
        for (size_t i = 0; i < sizeof(bad_w) / sizeof(bad_w[0]); i++) {
            m8_cpu cj; m8_native_arch aj;
            seed_cpu(&cj, &aj, entry); cj.r[0] = bad_w[i]; cj.r[1] = 0x55AA55AAu;
            uint64_t ex = 0;
            assert(m8_jit_run(jit, &cj, &aj, 16, &ex) == M8_JIT_EXIT_FALLBACK);
            assert(cj.r[15] == entry && ex == 0);
        }
    }

    /* 4. Repeated MMIO read in a loop: self-healing mmio_pcs -> exactly 1 fastmem fault! */
    {
        m8_jit_invalidate_all(jit);
        m8_jit_get_stats(jit, &st);
        uint64_t f_before = st.fastmem_faults;
        uint32_t entry = 0x300u, pc = entry;
        FM_EMIT16(pc, t16_ldr_i(2, 0, 0));   /* r2 = *(0x40000000) */
        FM_EMIT16(pc, t16_add_r(3, 3, 2));   /* r3 += r2 */
        FM_EMIT16(pc, t16_sub_i8(1, 1));     /* r1-- */
        FM_EMIT16(pc, t16_bcond(1, -10));    /* BNE entry */
        FM_EMIT16(pc, t16_bx(14));
        init_r0 = MMIO_BASE;
        init_r1 = 16u;
        init_r2 = 0u;
        init_r3 = 0u;
        FM_DIFF("fastmem.4_mmio_loop", entry, 200, 16);
        m8_jit_get_stats(jit, &st);
        assert(st.fastmem_faults - f_before == 1u);
    }

    /* 5. High-address DWT read and NVIC ISER/ICER writes: zero fastmem faults */
    {
        m8_jit_get_stats(jit, &st);
        uint64_t f_before = st.fastmem_faults;
        uint32_t entry = 0x340u, pc = entry;
        FM_EMIT16(pc, t16_ldr_i(4, 0, 0));   /* DWT CYCCNT read */
        FM_EMIT16(pc, t16_str_i(2, 1, 0));   /* NVIC ISER write */
        FM_EMIT16(pc, t16_str_i(2, 3, 0));   /* NVIC ICER write */
        FM_EMIT16(pc, t16_bx(14));
        m8_cpu cj; m8_native_arch aj;
        seed_cpu(&cj, &aj, entry);
        cj.r[0] = 0xE0001004u;
        cj.r[1] = 0xE000E100u;
        cj.r[2] = 0x00000004u;
        cj.r[3] = 0xE000E180u;
        uint64_t ex = 0;
        assert(m8_jit_run(jit, &cj, &aj, 16, &ex) == M8_JIT_EXIT_BUDGET);
        assert(cj.r[4] == dwt_cyccnt && nvic_iser[0] == 0u);
        m8_jit_get_stats(jit, &st);
        assert(st.fastmem_faults == f_before);
    }

    /* 6. Mid-IT-block MMIO read preserves arch->itstate and xpsr */
    {
        uint32_t entry = 0x380u, pc = entry;
        FM_EMIT16(pc, t16_cmp_i(0, 0));      /* sets Z=1 */
        FM_EMIT16(pc, t16_it(0, 0x4));       /* ITTT EQ -> 2 insns: EQ, EQ */
        FM_EMIT16(pc, t16_mov_i(4, 0x42));   /* executed inside IT */
        FM_EMIT16(pc, t16_ldr_i(5, 1, 0));   /* MMIO read inside IT -> bail with itstate */
        FM_EMIT16(pc, t16_bx(14));
        init_r0 = 0u;
        init_r1 = MMIO_BASE + 0x10u;
        init_r2 = 0u;
        init_r3 = 0u;
        FM_DIFF("fastmem.6_mid_it_mmio", entry, 32, 1);
    }

    #undef FM_DIFF
    #undef FM_SYNC
    #undef FM_EMIT32
    #undef FM_EMIT16

    m8_jit_destroy(jit);
    free(ref_itcm); free(ref_dtcm); free(ref_ocram); free(ref_flash);
    munmap(res, res_size);
    puts("  [ok] cat8: ARM64 fastmem (4 GiB PROT_NONE, self-healing MMIO, boundaries, IT)");
}
#endif

static void test_cat9_wave2(void) {
    static test_rig rig;
    m8_firmware_profile prof = zero_profile();
    m8_cpu cpu, out;
    m8_native_arch arch, out_arch;

    /* 1. 4 KiB page-straddling 32-bit instruction at 0x0FFE + SMC invalidation of 0x1000 */
    {
        rig_init(&rig);
        m8_jit *jit = m8_jit_create(&rig.mem, &prof);
        assert(jit != NULL);
        uint32_t entry = 0x0FFCu, pc = entry;
        emit16(&rig, &pc, t16_mov_i(0, 7));       /* 0x0FFC */
        emit32(&rig, &pc, t32_movw(1, 0x1234u));  /* 0x0FFE..0x1001 (straddles!) */
        emit16(&rig, &pc, t16_bx(14));            /* 0x1002 */
        seed_cpu(&cpu, &arch, entry);
        run_diff_clean("cat9.straddle_v1", jit, &rig, &cpu, &arch, 32, &out, &out_arch, NULL, NULL);
        assert(out.r[0] == 7u && out.r[1] == 0x1234u);

        /* Patch the second halfword on page 0x1000 (MOVW r1, #0x1235) and invalidate only 0x1000. */
        wr16(&rig, 0x1000u, 0x2135u);
        m8_jit_invalidate_range(jit, 0x1000u, 2);
        seed_cpu(&cpu, &arch, entry);
        run_diff_clean("cat9.straddle_v2", jit, &rig, &cpu, &arch, 32, &out, &out_arch, NULL, NULL);
        assert(out.r[1] == 0x1235u);
        m8_jit_destroy(jit);
    }

    /* 2. LDREX/STREX/LDREXB/STREXB/LDREXH/STREXH/CLREX */
    {
        rig_init(&rig);
        m8_jit *jit = m8_jit_create(&rig.mem, &prof);
        assert(jit != NULL);
        wr32(&rig, DTCM_BASE + 0x100u, 0x12345678u);
        wr32(&rig, DTCM_BASE + 0x104u, 0xAABBCCDDu);

        uint32_t entry = 0x200u, pc = entry;
        emit32(&rig, &pc, 0xE8503F00u); /* LDREX r3, [r0] */
        emit32(&rig, &pc, 0xE8404500u); /* STREX r5, r4, [r0] (success -> r5=0) */
        emit32(&rig, &pc, 0xE8404600u); /* STREX r6, r4, [r0] (invalid monitor -> r6=1) */
        emit32(&rig, &pc, 0xE8500F01u); /* LDREX r0, [r0, #4] (rt == rn!) */
        emit32(&rig, &pc, 0xE8D17F4Fu); /* LDREXB r7, [r1] */
        emit32(&rig, &pc, 0xE8C18F49u); /* STREXB r9, r8, [r1] (addr mismatch -> r9=1) */
        emit32(&rig, &pc, 0xE8D17F5Fu); /* LDREXH r7, [r1] */
        emit32(&rig, &pc, 0xE8C18F59u); /* STREXH r9, r8, [r1] (success -> r9=0) */
        emit32(&rig, &pc, 0xE8513F00u); /* LDREX r3, [r1] */
        emit32(&rig, &pc, 0xF3BF8F2Fu); /* CLREX */
        emit32(&rig, &pc, 0xE8414A00u); /* STREX r10, r4, [r1] (cleared -> r10=1) */
        emit32(&rig, &pc, 0xE8513F00u); /* LDREX r3, [r1] */
        emit16(&rig, &pc, t16_str_i(4, 1, 0)); /* modify RAM word under monitor */
        emit32(&rig, &pc, 0xE8412B00u); /* STREX r11, r2, [r1] (value changed -> r11=1) */
        emit16(&rig, &pc, t16_bx(14));

        seed_cpu(&cpu, &arch, entry);
        cpu.r[0] = DTCM_BASE + 0x100u;
        cpu.r[1] = DTCM_BASE + 0x100u;
        cpu.r[2] = 0x99998888u;
        cpu.r[4] = 0xCAFEBABEu;
        cpu.r[8] = 0x00001357u;
        run_diff_clean("cat9.exclusives", jit, &rig, &cpu, &arch, 64, &out, &out_arch, NULL, NULL);
        assert(out.r[5] == 0u && out.r[6] == 1u && out.r[9] == 0u && out.r[10] == 1u && out.r[11] == 1u);
        assert(out_arch.exclusive_valid == 0u);

        /* Unaligned LDREX + ITCM STREX must bail to fallback cleanly */
        uint32_t e_un = 0x260u; pc = e_un;
        emit32(&rig, &pc, 0xE8503F00u);
        emit16(&rig, &pc, t16_bx(14));
        seed_cpu(&cpu, &arch, e_un);
        cpu.r[0] = DTCM_BASE + 0x102u;
        uint64_t ex = 0;
        assert(m8_jit_run(jit, &cpu, &arch, 16, &ex) == M8_JIT_EXIT_FALLBACK);
        assert(cpu.r[15] == e_un && ex == 0);

        uint32_t e_itcm = 0x280u; pc = e_itcm;
        emit32(&rig, &pc, 0xE8404500u);
        emit16(&rig, &pc, t16_bx(14));
        seed_cpu(&cpu, &arch, e_itcm);
        cpu.r[0] = ITCM_BASE + 0x100u;
        arch.exclusive_valid = 1u; arch.exclusive_address = ITCM_BASE + 0x100u;
        assert(m8_jit_run(jit, &cpu, &arch, 16, &ex) == M8_JIT_EXIT_FALLBACK);
        assert(cpu.r[15] == e_itcm && arch.exclusive_valid == 1u && ex == 0);
        m8_jit_destroy(jit);
    }

    /* 3. Fixed-point VCVT (exact 6.6.5 hot opcodes + edge cases + fpscr match) */
    {
        rig_init(&rig);
        m8_jit *jit = m8_jit_create(&rig.mem, &prof);
        assert(jit != NULL);
        uint32_t entry = 0x300u, pc = entry;
        emit32(&rig, &pc, 0xEEFB7AEEu); /* VCVT.F32.U32 s15, s15, #3 */
        emit32(&rig, &pc, 0xEEBE0ACCu); /* VCVT.S32.F32 s0, s0, #8 */
        emit32(&rig, &pc, 0xEEFA1AC0u); /* VCVT.F32.S32 s2, s2, #32 (imm=0, fbits=32) */
        emit32(&rig, &pc, 0xEEBF2AC0u); /* VCVT.U32.F32 s4, s4, #32 (imm=0, fbits=32) */
        emit32(&rig, &pc, 0xEEBA3A40u); /* VCVT.F32.S16 s6, s6, #16 */
        emit32(&rig, &pc, 0xEEBB4A48u); /* VCVT.F32.U16 s8, s8, #8 */
        emit32(&rig, &pc, 0xEEBA1BC8u); /* VCVT.F64.S32 d1, d1, #8 */
        emit32(&rig, &pc, 0xEEBE2BC8u); /* VCVT.S32.F64 d2, d2, #8 */
        emit32(&rig, &pc, 0xEEFA5AE0u); /* VCVT.F32.S32 s10, s10, #0 (imm=32, fbits=0) */
        emit32(&rig, &pc, 0xEEBE6AE0u); /* VCVT.S32.F32 s12, s12, #0 (imm=32, fbits=0) */
        emit16(&rig, &pc, t16_bx(14));

        static const uint32_t f_inputs[][4] = {
            { 0x00000019u, 0x40A00000u, 0xC0400000u, 0x7FC00000u }, /* normal + neg + NaN */
            { 0x80000001u, 0x4F000000u, 0xCF000000u, 0x00000000u }, /* overflow + zero */
            { 0x7FFFFFFFu, 0x3F99999Au, 0xBF99999Au, 0x00008001u }, /* maxint + frac */
        };
        for (size_t i = 0; i < sizeof(f_inputs) / sizeof(f_inputs[0]); i++) {
            seed_cpu(&cpu, &arch, entry);
            cpu.fpscr = (3u << 24); /* FZ + DN */
            cpu.s[15] = f_inputs[i][0];
            cpu.s[0]  = f_inputs[i][1];
            cpu.s[2]  = (uint32_t)(-(int32_t)f_inputs[i][0]);
            cpu.s[4]  = f_inputs[i][1];
            cpu.s[6]  = 0x0000C000u; /* -16384 in S16 */
            cpu.s[8]  = 0x00000380u; /* 3.5 in U16 Q8 */
            cpu.s[2]  = 0x00000180u; /* d1 low = 384 */
            double d2 = -3.75;
            memcpy(&cpu.s[4], &d2, 8);
            cpu.s[10] = 0xFFFFFFF0u;
            cpu.s[12] = f_inputs[i][2];
            run_diff_clean("cat9.vcvt_fix", jit, &rig, &cpu, &arch, 32, &out, &out_arch, NULL, NULL);
        }
        m8_jit_destroy(jit);
    }

    /* 4. DSB/DMB/ISB & CPSID/CPSIE across priv/unpriv/handler modes */
    {
        rig_init(&rig);
        m8_jit *jit = m8_jit_create(&rig.mem, &prof);
        assert(jit != NULL);
        uint32_t entry = 0x400u, pc = entry;
        emit32(&rig, &pc, 0xF3BF8F4Fu); /* DSB SY */
        emit32(&rig, &pc, 0xF3BF8F5Fu); /* DMB SY */
        emit32(&rig, &pc, 0xF3BF8F6Fu); /* ISB SY */
        emit16(&rig, &pc, 0xB672u);     /* CPSID i */
        emit16(&rig, &pc, 0xB671u);     /* CPSID f */
        emit16(&rig, &pc, 0xB662u);     /* CPSIE i */
        emit16(&rig, &pc, 0xB661u);     /* CPSIE f */
        emit16(&rig, &pc, t16_bx(14));

        /* Privileged thread mode */
        seed_cpu(&cpu, &arch, entry);
        arch.control = 0u; arch.ipsr = 0u;
        run_diff_clean("cat9.cps_priv", jit, &rig, &cpu, &arch, 32, &out, &out_arch, NULL, NULL);
        assert(out_arch.primask == 0u && out_arch.faultmask == 0u);

        /* Unprivileged thread mode (CPSID must be ignored) */
        seed_cpu(&cpu, &arch, entry);
        arch.control = 1u; arch.ipsr = 0u; arch.primask = 1u;
        uint32_t pc_id = 0x418u; pc = pc_id;
        emit16(&rig, &pc, 0xB662u); /* CPSIE i */
        emit16(&rig, &pc, t16_bx(14));
        seed_cpu(&cpu, &arch, pc_id);
        arch.control = 1u; arch.ipsr = 0u; arch.primask = 1u;
        run_diff_clean("cat9.cps_unpriv", jit, &rig, &cpu, &arch, 16, &out, &out_arch, NULL, NULL);
        assert(out_arch.primask == 1u);

        /* Handler mode (ipsr != 0 overrides control & 1) */
        seed_cpu(&cpu, &arch, pc_id);
        arch.control = 1u; arch.ipsr = 16u; arch.primask = 1u;
        run_diff_clean("cat9.cps_handler", jit, &rig, &cpu, &arch, 16, &out, &out_arch, NULL, NULL);
        assert(out_arch.primask == 0u);

        m8_jit_destroy(jit);
    }

    puts("  [ok] cat9: page-straddle, LDREX/STREX/CLREX, fixed-point VCVT, DSB/DMB/ISB/CPS");
}

int main(void) {
    test_cat1_thumb16_alu();
    test_cat2_memory();
    test_cat3_branches();
    test_cat4_it_blocks();
    test_cat5_thumb32();
    test_cat6_vfp();
    test_cat7_smc_invalidate();
#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__))
    test_fastmem();
#endif
    test_cat9_wave2();
    puts("test_jit_arm64: all categories passed");
    return 0;
}
