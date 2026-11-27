/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental single-core TCG cache hierarchy.
 */
#ifndef ACCEL_TCG_CACHE_SIM_H
#define ACCEL_TCG_CACHE_SIM_H

#include "exec/hwaddr.h"
#include "exec/memattrs.h"
#include "exec/mmu-access-type.h"
#include "exec/vaddr.h"

#define TCG_CACHE_LINE_SIZE 64
#define TCG_CACHE_SEU_UNSET UINT64_MAX
#define TCG_CACHE_DEFAULT_PROFILE "cortex-a53"

typedef enum TCGCacheLevel {
    TCG_CACHE_L1D,
    TCG_CACHE_L1I,
    TCG_CACHE_L2,
    TCG_CACHE_L3,
    TCG_CACHE_LEVELS,
} TCGCacheLevel;

typedef struct TCGCacheGeometry {
    uint32_t sets;
    uint32_t ways;
} TCGCacheGeometry;

typedef struct TCGCacheConfig {
    bool enabled;
    uint64_t insn;
    uint64_t pc;
    uint64_t pc_occ;
    uint64_t paddr;
    uint64_t set;
    uint64_t way;
    uint64_t byte;
    uint64_t bit;
    uint64_t sets[TCG_CACHE_LEVELS];
    uint64_t ways[TCG_CACHE_LEVELS];
    bool l3_sets_set;
    bool l3_ways_set;
    char *target;
    char *profile;
} TCGCacheConfig;

#ifndef TCG_CACHE_TEST
#if defined(CONFIG_TCG) && !defined(CONFIG_USER_ONLY)
extern bool tcg_cache_sim_active;

static inline bool tcg_cache_sim_enabled(void)
{
    return unlikely(tcg_cache_sim_active);
}
#else
static inline bool tcg_cache_sim_enabled(void)
{
    return false;
}
#endif
#endif

bool tcg_cache_init(CPUState *cpu, TCGCacheGeometry geometry[TCG_CACHE_LEVELS],
                    Error **errp);
void tcg_cache_reset(CPUState *cpu);
bool tcg_cache_configure(const TCGCacheConfig *config, Error **errp);
void tcg_cache_profile_defaults(TCGCacheLevel level, uint64_t *sets,
                                uint64_t *ways);
void tcg_cache_geometry_override(TCGCacheLevel level, uint64_t *sets,
                                 uint64_t *ways);

bool tcg_cache_access(CPUState *cpu, hwaddr paddr, MemTxAttrs attrs,
                      TCGCacheLevel level, void *buf, size_t len, bool write,
                      bool allocate);
bool tcg_cache_access_tlb(CPUState *cpu, CPUTLBEntryFull *full, vaddr addr,
                          MMUAccessType type, void *buf, size_t len);
void *tcg_cache_atomic_ptr(CPUState *cpu, CPUTLBEntryFull *full, vaddr addr,
                           bool **dirty);
uint64_t tcg_cache_code(CPUState *cpu, vaddr pc, void *buf, size_t len,
                        uintptr_t ra);
void tcg_cache_invalidate_pending(CPUState *cpu);
bool tcg_cache_needs_ticks(void);
uint64_t *tcg_cache_insn_counter(void);
bool tcg_cache_tick(CPUState *cpu, vaddr pc);

const char *tcg_cache_level_name(TCGCacheLevel level);
bool tcg_cache_parse_level(const char *name, TCGCacheLevel *level,
                           Error **errp);
bool tcg_cache_flip(CPUState *cpu, TCGCacheLevel level, hwaddr paddr,
                    uint64_t byte, uint64_t bit, Error **errp);
void tcg_cache_query(GString *out);
bool tcg_cache_inspect(CPUState *cpu, hwaddr paddr, GString *out, Error **errp);
void tcg_cache_maintain(CPUState *cpu, TCGCacheLevel level, hwaddr paddr,
                        MemTxAttrs attrs, bool clean, bool invalidate,
                        bool poc);
void tcg_cache_maintain_setway(CPUState *cpu, TCGCacheLevel level,
                               uint32_t set, uint32_t way,
                               bool clean, bool invalidate);
bool tcg_cache_maintain_all(CPUState *cpu, TCGCacheLevel level,
                            bool clean, bool invalidate);

#endif
