#ifndef M8_JIT_ARM64_H
#define M8_JIT_ARM64_H
#include "native_step.h"
#include "firmware_profile.h"
#include <stddef.h>
#include <stdint.h>

typedef struct m8_jit m8_jit;

enum m8_jit_exit {
    M8_JIT_EXIT_BUDGET   = 0, /* budget exhausted, hook PC, or EXC_RETURN (>= 0xf0000000) */
    M8_JIT_EXIT_FALLBACK = 1  /* slow memory (MMIO/ITCM-write/fault) or unhandled/special insn at cpu->r[15] */
};

typedef struct m8_jit_stats {
    uint64_t blocks_compiled;
    uint64_t code_bytes;
    uint64_t cache_flushes;
    uint64_t jit_entries;
    uint64_t fallback_exits;
    uint64_t fastmem_faults;
    uint32_t fastmem_active;
} m8_jit_stats;

m8_jit *m8_jit_create(const m8_mem *mem, const m8_firmware_profile *profile);
void    m8_jit_set_fastmem(m8_jit *jit, uint8_t *mem_offset, void *res_base, size_t res_size);
void    m8_jit_set_fast_io(m8_jit *jit, uint8_t *dwt, uint32_t *nvic_iser, const uint32_t *nvic_ispr);
void    m8_jit_destroy(m8_jit *jit);
void    m8_jit_invalidate_all(m8_jit *jit);
void    m8_jit_invalidate_range(m8_jit *jit, uint32_t addr, size_t size);
int     m8_jit_is_hook_pc(const m8_jit *jit, uint32_t pc);
int     m8_jit_run(m8_jit *jit, m8_cpu *cpu, m8_native_arch *arch,
                   uint32_t budget, uint64_t *executed_out);
void    m8_jit_get_stats(const m8_jit *jit, m8_jit_stats *out);
#endif
