/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Experimental single-core TCG cache hierarchy.
 */
#include "qemu/osdep.h"
#include "accel/tcg/cache-sim.h"
#ifndef TCG_CACHE_UNIT_TEST
#include "accel/tcg/cpu-ops.h"
#include "accel/tcg/cpu-mmu-index.h"
#include "accel/tcg/probe.h"
#include "exec/cputlb.h"
#include "exec/target_page.h"
#include "exec/tb-flush.h"
#include "exec/tlb-flags.h"
#include "exec/translation-block.h"
#include "hw/core/cpu.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/rcu.h"
#include "qemu/units.h"
#include "system/memory.h"
#include "system/physmem.h"
#endif

#define TCG_CACHE_PRNG_SEED UINT64_C(0x9e3779b97f4a7c15)

typedef struct CacheLine {
    uint64_t paddr;
    uint64_t lru_gen;
    uint64_t code_gen;
    uint32_t asidx;
    bool valid;
    bool dirty;
    bool has_seu;
    uint8_t data[TCG_CACHE_LINE_SIZE] QEMU_ALIGNED(16);
    uint64_t ram_addr;
} CacheLine;

typedef struct CacheBank {
    TCGCacheGeometry geometry;
    TCGCacheGeometry restored;
    uint32_t count;
    CacheLine *lines;
    uint64_t hits;
    uint64_t misses;
    uint64_t evictions;
    uint64_t writebacks;
    uint64_t flips;
} CacheBank;

typedef struct CacheSim {
    CacheBank banks[TCG_CACHE_LEVELS];
    uint64_t generation;
    uint64_t insns;
    uint64_t pc_hits;
    uint64_t counted_pc;
    uint64_t injections;
    uint64_t prng_state;
    bool l2_inclusive_l1d;
    bool l2_pseudo_random;
    bool restored_l2_inclusive_l1d;
    bool restored_l2_pseudo_random;
    bool armed;
    bool retry_insn;
    CPUState *cpu;
    GArray *pending;
    bool (*backing)(struct CacheSim *sim, CacheLine *line, void *buf,
                    bool write);
} CacheSim;

static hwaddr cache_base(hwaddr addr)
{
    return QEMU_ALIGN_DOWN(addr, TCG_CACHE_LINE_SIZE);
}

static CacheLine *cache_set(CacheBank *bank, hwaddr base)
{
    size_t set = base / TCG_CACHE_LINE_SIZE % bank->geometry.sets;

    return bank->lines + set * bank->geometry.ways;
}

static bool cache_bank_enabled(const CacheBank *bank)
{
    return bank->count > 0;
}

static CacheLine *cache_find(CacheBank *bank, hwaddr base, uint32_t asidx)
{
    CacheLine *set;

    if (!cache_bank_enabled(bank)) {
        return NULL;
    }
    set = cache_set(bank, base);
    for (size_t i = 0; i < bank->geometry.ways; i++) {
        if (set[i].valid && set[i].paddr == base && set[i].asidx == asidx) {
            return &set[i];
        }
    }
    return NULL;
}

static void cache_invalidate_code(CacheSim *sim, CacheLine *line)
{
    g_array_append_val(sim->pending, line->ram_addr);
}

static void cache_allocate(CacheSim *sim,
                           TCGCacheGeometry geometry[TCG_CACHE_LEVELS])
{
    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        CacheBank *bank = &sim->banks[i];

        bank->geometry = geometry[i];
        bank->count = geometry[i].sets * geometry[i].ways;
        bank->lines = g_new0(CacheLine, bank->count);
    }
    sim->pending = g_array_new(false, false, sizeof(uint64_t));
    sim->prng_state = TCG_CACHE_PRNG_SEED;
}

static TCGCacheLevel cache_lower_level(const CacheSim *sim, TCGCacheLevel level)
{
    switch (level) {
    case TCG_CACHE_L1D:
    case TCG_CACHE_L1I:
        return TCG_CACHE_L2;
    case TCG_CACHE_L2:
        if (cache_bank_enabled(&sim->banks[TCG_CACHE_L3])) {
            return TCG_CACHE_L3;
        }
        break;
    default:
        break;
    }
    return TCG_CACHE_LEVELS; /* RAM */
}

static CacheLine *cache_get(CacheSim *sim, TCGCacheLevel level, hwaddr base,
                            uint32_t asidx, bool allocate);

static void cache_merge_dirty(CacheLine *dest, const CacheLine *source)
{
    memcpy(dest->data, source->data, sizeof(dest->data));
    dest->dirty = true;
    dest->has_seu = source->has_seu;
}

static void cache_clean(CacheSim *sim, TCGCacheLevel level, CacheLine *line)
{
    CacheBank *bank = &sim->banks[level];
    TCGCacheLevel lower_level = cache_lower_level(sim, level);

    if (!line->dirty) {
        return;
    }
    if (lower_level == TCG_CACHE_LEVELS) {
        if (!sim->backing(sim, line, line->data, true)) {
            return;
        }
    } else {
        CacheLine *lower = cache_get(sim, lower_level, line->paddr,
                                     line->asidx, true);
        if (!lower) {
            return;
        }
        cache_merge_dirty(lower, line);
    }
    line->dirty = false;
    bank->writebacks++;
}

static void cache_drop(CacheSim *sim, TCGCacheLevel level, CacheLine *line)
{
    if (level == TCG_CACHE_L1I && line->has_seu) {
        cache_invalidate_code(sim, line);
    }
    line->valid = false;
    line->dirty = false;
    line->has_seu = false;
}

static CacheLine *cache_inclusive_child(CacheSim *sim, TCGCacheLevel level,
                                        CacheLine *line, bool clean)
{
    CacheLine *child;

    if (level != TCG_CACHE_L2 || !sim->l2_inclusive_l1d) {
        return NULL;
    }
    child = cache_find(&sim->banks[TCG_CACHE_L1D], line->paddr, line->asidx);
    if (clean && child && child->dirty) {
        cache_merge_dirty(line, child);
    }
    return child;
}

static void cache_drop_inclusive_child(CacheSim *sim, CacheLine *child,
                                       bool cleaned)
{
    if (child) {
        if (cleaned && child->dirty) {
            sim->banks[TCG_CACHE_L1D].writebacks++;
        }
        cache_drop(sim, TCG_CACHE_L1D, child);
    }
}

static CacheLine *cache_pick_victim(CacheSim *sim, TCGCacheLevel level,
                                    hwaddr base)
{
    CacheBank *bank = &sim->banks[level];
    CacheLine *set = cache_set(bank, base);
    CacheLine *victim = set;

    for (size_t i = 0; i < bank->geometry.ways; i++) {
        if (!set[i].valid) {
            return &set[i];
        }
        if (set[i].lru_gen < victim->lru_gen) {
            victim = &set[i];
        }
    }
    if (level == TCG_CACHE_L2 && sim->l2_pseudo_random) {
        uint64_t state = sim->prng_state;

        /* xorshift64* */
        state ^= state >> 12;
        state ^= state << 25;
        state ^= state >> 27;
        sim->prng_state = state;
        return &set[(state * UINT64_C(2685821657736338717)) %
                    bank->geometry.ways];
    }
    return victim;
}

static CacheLine *cache_get(CacheSim *sim, TCGCacheLevel level, hwaddr base,
                            uint32_t asidx, bool allocate)
{
    CacheBank *bank = &sim->banks[level];
    CacheLine fresh = { .paddr = base, .asidx = asidx, .valid = true };
    TCGCacheLevel lower_level = cache_lower_level(sim, level);
    CacheLine *child = NULL;
    CacheLine *line;

    if (!cache_bank_enabled(bank)) {
        return NULL;
    }
    line = cache_find(bank, base, asidx);
    if (line) {
        bank->hits++;
        line->lru_gen = ++sim->generation;
        return line;
    }
    if (!allocate) {
        return NULL;
    }
    bank->misses++;

    line = cache_pick_victim(sim, level, base);
    if (line->valid) {
        /* Keep the dirty child until both writeback and fill succeed. */
        child = cache_inclusive_child(sim, level, line, true);
        cache_clean(sim, level, line);
        if (line->dirty) {
            return NULL;
        }
    }

    if (lower_level == TCG_CACHE_LEVELS) {
        if (!sim->backing(sim, &fresh, fresh.data, false)) {
            return NULL;
        }
    } else {
        CacheLine *lower = cache_get(sim, lower_level, base, asidx, true);

        if (!lower) {
            return NULL;
        }
        memcpy(fresh.data, lower->data, sizeof(fresh.data));
        fresh.ram_addr = lower->ram_addr;
        fresh.has_seu = lower->has_seu;
    }

    if (line->valid) {
        cache_drop_inclusive_child(sim, child, true);
        bank->evictions++;
        cache_drop(sim, level, line);
    }
    fresh.lru_gen = ++sim->generation;
    fresh.code_gen = fresh.lru_gen;
    *line = fresh;
    return line;
}

static bool cache_transfer(CacheSim *sim, hwaddr paddr, uint32_t asidx,
                           TCGCacheLevel level, void *buf, size_t len,
                           bool write, bool allocate)
{
    uint8_t *bytes = buf;

    while (len) {
        hwaddr base = cache_base(paddr);
        size_t offset = paddr - base;
        size_t n = MIN(len, TCG_CACHE_LINE_SIZE - offset);
        CacheLine *line = cache_get(sim, level, base, asidx, allocate);

        if (!line && level == TCG_CACHE_L1D && !allocate) {
            for (TCGCacheLevel lower = cache_lower_level(sim, level);
                 !line && lower != TCG_CACHE_LEVELS;
                 lower = cache_lower_level(sim, lower)) {
                line = cache_get(sim, lower, base, asidx, false);
            }
        }
        if (!line) {
            return false;
        }
        if (write) {
            memcpy(line->data + offset, bytes, n);
            line->dirty = true;
        } else {
            memcpy(bytes, line->data + offset, n);
        }
        paddr += n;
        bytes += n;
        len -= n;
    }
    return true;
}

static void cache_flip_line(CacheSim *sim, TCGCacheLevel level, CacheLine *line,
                            unsigned byte, unsigned bit)
{
    line->data[byte] ^= 1u << bit;
    line->has_seu = true;
    line->code_gen = ++sim->generation;
    sim->banks[level].flips++;
    sim->injections++;
    if (level == TCG_CACHE_L1I) {
        cache_invalidate_code(sim, line);
    }
}

static bool cache_maintain_line(CacheSim *sim, TCGCacheLevel level,
                                CacheLine *line, bool clean, bool invalidate)
{
    CacheLine *child = NULL;

    if (!line || !line->valid) {
        return true;
    }
    if (invalidate) {
        child = cache_inclusive_child(sim, level, line, clean);
    }
    if (clean) {
        cache_clean(sim, level, line);
        if (line->dirty) {
            return false;
        }
    }
    if (invalidate) {
        cache_drop_inclusive_child(sim, child, clean);
        if (level == TCG_CACHE_L1I && !line->has_seu) {
            cache_invalidate_code(sim, line);
        }
        cache_drop(sim, level, line);
    }
    return true;
}

static bool cache_maintain_all(CacheSim *sim, TCGCacheLevel level,
                               bool clean, bool invalidate)
{
    CacheBank *bank = &sim->banks[level];
    bool ok = true;

    for (size_t i = 0; i < bank->count; i++) {
        ok &= cache_maintain_line(sim, level, &bank->lines[i], clean,
                                  invalidate);
    }
    return ok;
}

static void cache_reset_banks(CacheSim *sim)
{
    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        CacheBank *bank = &sim->banks[i];

        if (bank->count) {
            memset(bank->lines, 0, bank->count * sizeof(*bank->lines));
        }
        bank->hits = bank->misses = bank->evictions = bank->writebacks = 0;
        bank->flips = 0;
    }
    sim->prng_state = TCG_CACHE_PRNG_SEED;
}

#ifndef TCG_CACHE_UNIT_TEST
static const char *const cache_names[] = { "l1d", "l1i", "l2", "l3" };

bool tcg_cache_sim_active;
static CacheSim cache;
static TCGCacheConfig trigger;
static TCGCacheLevel trigger_level;
static bool d2000_profile;

const char *tcg_cache_level_name(TCGCacheLevel level)
{
    return cache_names[level];
}

bool tcg_cache_parse_level(const char *name, TCGCacheLevel *level, Error **errp)
{
    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        if (!g_ascii_strcasecmp(name, cache_names[i])) {
            *level = i;
            return true;
        }
    }
    error_setg(errp, "Unknown cache '%s'", name);
    return false;
}

bool tcg_cache_configure(const TCGCacheConfig *config, Error **errp)
{
    const char *profile = config->profile ?: TCG_CACHE_DEFAULT_PROFILE;
    bool by_insn = config->insn != TCG_CACHE_SEU_UNSET;
    bool by_pc = config->pc != TCG_CACHE_SEU_UNSET;
    bool has_address = config->paddr != TCG_CACHE_SEU_UNSET;
    bool has_set = config->set != TCG_CACHE_SEU_UNSET;
    bool has_way = config->way != TCG_CACHE_SEU_UNSET;

    if ((by_insn && by_pc) ||
        ((by_insn || by_pc) && !config->enabled) ||
        !config->insn || !config->pc_occ ||
        config->byte >= TCG_CACHE_LINE_SIZE || config->bit >= 8 ||
        has_set != has_way || (has_address && has_set)) {
        error_setg(errp, "Invalid TCG cache SEU configuration");
        return false;
    }
    trigger_level = TCG_CACHE_L1I;
    if (config->target &&
        !tcg_cache_parse_level(config->target, &trigger_level, errp)) {
        return false;
    }
    d2000_profile = strcmp(profile, "d2000") == 0;
    if (!d2000_profile && strcmp(profile, TCG_CACHE_DEFAULT_PROFILE)) {
        error_setg(errp, "Unknown TCG cache profile '%s'", profile);
        return false;
    }
    trigger = *config;
    trigger.target = NULL;
    trigger.profile = NULL;
    tcg_cache_sim_active = config->enabled;
    return true;
}

void tcg_cache_profile_defaults(TCGCacheLevel level, uint64_t *sets,
                                uint64_t *ways)
{
    static const struct {
        unsigned size;
        unsigned ways;
    } d2000[TCG_CACHE_LEVELS] = {
        [TCG_CACHE_L1D] = { 32 * KiB, 4 },
        [TCG_CACHE_L1I] = { 32 * KiB, 2 },
        [TCG_CACHE_L2] = { 2 * MiB, 16 },
        [TCG_CACHE_L3] = { 4 * MiB, 16 },
    };

    if (d2000_profile) {
        *ways = d2000[level].ways;
        *sets = d2000[level].size / (TCG_CACHE_LINE_SIZE * *ways);
    }
}

void tcg_cache_geometry_override(TCGCacheLevel level, uint64_t *sets,
                                 uint64_t *ways)
{
    if (level == TCG_CACHE_L3 ? trigger.l3_sets_set : trigger.sets[level]) {
        *sets = trigger.sets[level];
    }
    if (level == TCG_CACHE_L3 ? trigger.l3_ways_set : trigger.ways[level]) {
        *ways = trigger.ways[level];
    }
}

static bool cache_backing(CacheSim *sim, CacheLine *line, void *buf, bool write)
{
    AddressSpace *as = cpu_get_address_space(sim->cpu, line->asidx);
    hwaddr len = TCG_CACHE_LINE_SIZE;
    hwaddr offset;
    MemoryRegion *mr;
    void *host;

    if (!as) {
        return false;
    }
    WITH_RCU_READ_LOCK_GUARD();
    mr = address_space_translate(as, line->paddr, &offset, &len, write,
                                 MEMTXATTRS_UNSPECIFIED);
    if (len < TCG_CACHE_LINE_SIZE || !memory_region_is_ram(mr) ||
        memory_region_is_ram_device(mr) || memory_region_is_rom(mr)) {
        return false;
    }

    line->ram_addr = memory_region_get_ram_addr(mr) + offset;
    if (!buf) {
        return true;
    }
    host = memory_region_get_ram_ptr(mr) + offset;
    if (write) {
        memcpy(host, buf, TCG_CACHE_LINE_SIZE);
        /*
         * A fill can evict this line while the translator holds TB page
         * locks. Defer code invalidation until those locks are released.
         */
        cache_invalidate_code(sim, line);
        physical_memory_set_dirty_range(line->ram_addr, TCG_CACHE_LINE_SIZE,
            memory_region_get_dirty_log_mask(mr) & DIRTY_CLIENTS_NOCODE);
    } else {
        memcpy(buf, host, TCG_CACHE_LINE_SIZE);
    }
    return true;
}

static const VMStateDescription vmstate_cache_geometry = {
    .name = "tcg-cache-geometry",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(sets, TCGCacheGeometry),
        VMSTATE_UINT32(ways, TCGCacheGeometry),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_cache_line = {
    .name = "tcg-cache-line",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(paddr, CacheLine),
        VMSTATE_UINT64(lru_gen, CacheLine),
        VMSTATE_UINT64(code_gen, CacheLine),
        VMSTATE_UINT32(asidx, CacheLine),
        VMSTATE_BOOL(valid, CacheLine),
        VMSTATE_BOOL(dirty, CacheLine),
        VMSTATE_BOOL(has_seu, CacheLine),
        VMSTATE_UINT8_ARRAY(data, CacheLine, TCG_CACHE_LINE_SIZE),
        VMSTATE_END_OF_LIST()
    },
};

static bool cache_geometry_matches(void *opaque, int version_id)
{
    CacheBank *bank = opaque;

    return bank->restored.sets == bank->geometry.sets &&
           bank->restored.ways == bank->geometry.ways;
}

static const VMStateDescription vmstate_cache_bank = {
    .name = "tcg-cache-bank",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT(restored, CacheBank, 1, vmstate_cache_geometry,
                       TCGCacheGeometry),
        VMSTATE_VALIDATE("cache geometry", cache_geometry_matches),
        VMSTATE_UINT64(hits, CacheBank),
        VMSTATE_UINT64(misses, CacheBank),
        VMSTATE_UINT64(evictions, CacheBank),
        VMSTATE_UINT64(writebacks, CacheBank),
        VMSTATE_UINT64(flips, CacheBank),
        VMSTATE_STRUCT_VARRAY_POINTER_UINT32(lines, CacheBank, count,
                                            vmstate_cache_line, CacheLine),
        VMSTATE_END_OF_LIST()
    },
};

static int cache_pre_save(void *opaque)
{
    CacheSim *sim = opaque;

    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        sim->banks[i].restored = sim->banks[i].geometry;
    }
    sim->restored_l2_inclusive_l1d = sim->l2_inclusive_l1d;
    sim->restored_l2_pseudo_random = sim->l2_pseudo_random;
    return 0;
}

static bool cache_trigger_pending(const CacheSim *sim)
{
    return (trigger.insn != TCG_CACHE_SEU_UNSET && trigger.insn > sim->insns) ||
           (trigger.pc != TCG_CACHE_SEU_UNSET && trigger.pc_occ > sim->pc_hits);
}

static int cache_post_load(void *opaque, int version_id)
{
    CacheSim *sim = opaque;

    if (version_id == 1) {
        if (cache_bank_enabled(&sim->banks[TCG_CACHE_L3]) ||
            sim->l2_inclusive_l1d || sim->l2_pseudo_random) {
            return -EINVAL;
        }
        sim->prng_state = TCG_CACHE_PRNG_SEED;
    } else if (sim->restored_l2_inclusive_l1d != sim->l2_inclusive_l1d ||
               sim->restored_l2_pseudo_random != sim->l2_pseudo_random ||
               (sim->l2_pseudo_random && !sim->prng_state)) {
        return -EINVAL;
    }

    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        CacheBank *bank = &sim->banks[i];

        for (size_t j = 0; j < bank->count; j++) {
            CacheLine *line = &bank->lines[j];

            if (!line->valid) {
                continue;
            }
            if (line->asidx > sim->cpu->cc->max_as ||
                line->paddr != cache_base(line->paddr) ||
                cache_set(bank, line->paddr) !=
                &bank->lines[j - j % bank->geometry.ways] ||
                (i == TCG_CACHE_L1I && line->dirty) ||
                !sim->backing(sim, line, NULL, false)) {
                return -EINVAL;
            }
        }
    }
    g_array_set_size(sim->pending, 0);
    if (sim->counted_pc != trigger.pc) {
        sim->pc_hits = 0;
        sim->counted_pc = trigger.pc;
    }
    sim->armed = cache_trigger_pending(sim);
    /* Complete the instruction-count adjustment for older snapshots. */
    if (sim->retry_insn) {
        if (!sim->insns) {
            return -EINVAL;
        }
        sim->insns--;
        sim->retry_insn = false;
    }
    /*
     * A load into an already stopped VM can skip RUN_STATE_RESTORE_VM
     * notifications. Discard TBs compiled with the previous trigger state.
     */
    tb_flush__exclusive_or_serial();
    return 0;
}

static const VMStateDescription vmstate_cache = {
    .name = "tcg-cache-sim",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_save = cache_pre_save,
    .post_load = cache_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(generation, CacheSim),
        VMSTATE_UINT64(insns, CacheSim),
        VMSTATE_UINT64(pc_hits, CacheSim),
        VMSTATE_UINT64(counted_pc, CacheSim),
        VMSTATE_UINT64(injections, CacheSim),
        VMSTATE_BOOL(retry_insn, CacheSim),
        VMSTATE_UNUSED(sizeof(uint64_t)), /* legacy retry PC */
        VMSTATE_STRUCT_SUB_ARRAY(banks, CacheSim, 0, 3, 1,
                                 vmstate_cache_bank, CacheBank),
        VMSTATE_STRUCT(banks[TCG_CACHE_L3], CacheSim, 2,
                       vmstate_cache_bank, CacheBank),
        VMSTATE_UINT64_V(prng_state, CacheSim, 2),
        VMSTATE_BOOL_V(restored_l2_inclusive_l1d, CacheSim, 2),
        VMSTATE_BOOL_V(restored_l2_pseudo_random, CacheSim, 2),
        VMSTATE_END_OF_LIST()
    },
};

bool tcg_cache_init(CPUState *cpu, TCGCacheGeometry geometry[TCG_CACHE_LEVELS],
                    Error **errp)
{
    TCGCacheGeometry *selected = &geometry[trigger_level];

    if (!selected->sets) {
        error_setg(errp, "SEU target '%s' is disabled",
                   cache_names[trigger_level]);
        return false;
    }
    if (trigger.set != TCG_CACHE_SEU_UNSET &&
        (trigger.set >= selected->sets || trigger.way >= selected->ways)) {
        error_setg(errp, "SEU set or way exceeds the selected cache geometry");
        return false;
    }
    cache_allocate(&cache, geometry);
    cache.l2_inclusive_l1d = d2000_profile;
    cache.l2_pseudo_random = d2000_profile;
    cache.cpu = cpu;
    cache.backing = cache_backing;
    cache.counted_pc = trigger.pc;
    cache.armed = cache_trigger_pending(&cache);
    if (vmstate_register(NULL, 0, &vmstate_cache, &cache) < 0) {
        error_setg(errp, "Could not register TCG cache VMState");
        return false;
    }
    return true;
}

void tcg_cache_reset(CPUState *cpu)
{
    bool was_armed = cache.armed;

    if (cache.cpu != cpu) {
        return;
    }

    cache_reset_banks(&cache);
    g_array_set_size(cache.pending, 0);
    cache.insns = cache.pc_hits = cache.injections = 0;
    cache.counted_pc = trigger.pc;
    cache.armed = cache_trigger_pending(&cache);
    if (cache.armed && !was_armed) {
        queue_tb_flush(cpu);
    }
}

bool tcg_cache_access(CPUState *cpu, hwaddr paddr, MemTxAttrs attrs,
                      TCGCacheLevel level, void *buf, size_t len, bool write,
                      bool allocate)
{
    return cache_transfer(&cache, paddr, cpu_asidx_from_attrs(cpu, attrs),
                          level, buf, len, write, allocate);
}

static bool cacheable_tlb(CPUState *cpu, CPUTLBEntryFull *full,
                          MMUAccessType type)
{
    return memory_region_is_ram(full->section->mr) &&
           !memory_region_is_ram_device(full->section->mr) &&
           !full->section->readonly &&
           cpu->cc->tcg_ops->cache_sim_cacheable(cpu, full, type);
}

bool tcg_cache_access_tlb(CPUState *cpu, CPUTLBEntryFull *full, vaddr addr,
                          MMUAccessType type, void *buf, size_t len)
{
    if (!cacheable_tlb(cpu, full, type)) {
        return false;
    }
    return tcg_cache_access(cpu, full->phys_addr + (addr & ~TARGET_PAGE_MASK),
                            full->attrs, type == MMU_INST_FETCH ?
                            TCG_CACHE_L1I : TCG_CACHE_L1D, buf, len,
                            type == MMU_DATA_STORE, true);
}

void *tcg_cache_atomic_ptr(CPUState *cpu, CPUTLBEntryFull *full, vaddr addr,
                           bool **dirty)
{
    hwaddr paddr = full->phys_addr + (addr & ~TARGET_PAGE_MASK);
    CacheLine *line;

    if (!cacheable_tlb(cpu, full, MMU_DATA_STORE)) {
        return NULL;
    }
    line = cache_get(&cache, TCG_CACHE_L1D, cache_base(paddr),
                     cpu_asidx_from_attrs(cpu, full->attrs), true);
    if (!line) {
        return NULL;
    }
    *dirty = &line->dirty;
    return line->data + (paddr - line->paddr);
}

uint64_t tcg_cache_code(CPUState *cpu, vaddr pc, void *buf, size_t len,
                        uintptr_t ra)
{
    CPUTLBEntryFull *full;
    void *host;
    hwaddr paddr;
    CacheLine *line;
    uint32_t asidx;
    int flags = probe_access_full(cpu_env(cpu), pc, len, MMU_INST_FETCH,
                                  cpu_mmu_index(cpu, true), false, &host,
                                  &full, ra);

    if ((flags & TLB_MMIO) || !cacheable_tlb(cpu, full, MMU_INST_FETCH)) {
        return 0;
    }
    paddr = full->phys_addr + (pc & ~TARGET_PAGE_MASK);
    asidx = cpu_asidx_from_attrs(cpu, full->attrs);
    line = ra ? NULL :
           cache_find(&cache.banks[TCG_CACHE_L1I], cache_base(paddr), asidx);
    if (!line) {
        line = cache_get(&cache, TCG_CACHE_L1I, cache_base(paddr), asidx, true);
    }
    if (!line) {
        return 0;
    }
    if (buf) {
        memcpy(buf, line->data + (paddr - line->paddr), len);
    }
    return line->code_gen;
}

void tcg_cache_invalidate_pending(CPUState *cpu)
{
    for (size_t i = 0; i < cache.pending->len; i++) {
        uint64_t addr = g_array_index(cache.pending, uint64_t, i);

        tb_invalidate_phys_range(cpu, addr, addr + TCG_CACHE_LINE_SIZE - 1);
    }
    g_array_set_size(cache.pending, 0);
}

bool tcg_cache_needs_ticks(void)
{
    return cache.armed;
}

uint64_t *tcg_cache_insn_counter(void)
{
    return &cache.insns;
}

static bool cache_resolve_paddr(hwaddr paddr, CacheLine *resolved, Error **errp)
{
    hwaddr base = cache_base(paddr);
    int resident_asidx = -1;
    bool found_ram = false;

    /*
     * Prefer the unique address space with a resident line in any bank.
     * With no resident line, accept a single RAM backing (including aliases).
     */
    for (int asidx = 0; asidx <= cache.cpu->cc->max_as; asidx++) {
        for (size_t level = 0; level < TCG_CACHE_LEVELS; level++) {
            if (cache_find(&cache.banks[level], base, asidx)) {
                if (resident_asidx >= 0) {
                    goto ambiguous;
                }
                resident_asidx = asidx;
                break;
            }
        }
    }
    if (resident_asidx >= 0) {
        *resolved = (CacheLine) { .paddr = base, .asidx = resident_asidx };
        found_ram = cache.backing(&cache, resolved, NULL, false);
    } else {
        for (int asidx = 0; asidx <= cache.cpu->cc->max_as; asidx++) {
            CacheLine candidate = { .paddr = base, .asidx = asidx };

            if (!cache.backing(&cache, &candidate, NULL, false)) {
                continue;
            }
            if (!found_ram) {
                *resolved = candidate;
                found_ram = true;
            } else if (candidate.ram_addr != resolved->ram_addr) {
                goto ambiguous;
            }
        }
    }
    if (!found_ram) {
        error_setg(errp, "Address 0x%" HWADDR_PRIx " is not cacheable RAM",
                   paddr);
    }
    return found_ram;

ambiguous:
    error_setg(errp, "Address 0x%" HWADDR_PRIx
               " is ambiguous across CPU address spaces", paddr);
    return false;
}

bool tcg_cache_tick(CPUState *cpu, vaddr pc)
{
    CacheBank *bank = &cache.banks[trigger_level];
    CacheLine *line = NULL;
    CPUTLBEntryFull *full;
    void *host;
    hwaddr paddr;
    uint32_t asidx;

    cache.insns++;
    if (!cache.armed) {
        return false;
    }

    if (trigger.pc != TCG_CACHE_SEU_UNSET && pc == trigger.pc) {
        cache.pc_hits++;
    }
    if (trigger.pc != TCG_CACHE_SEU_UNSET ?
         pc != trigger.pc || cache.pc_hits != trigger.pc_occ :
         cache.insns != trigger.insn) {
        return false;
    }
    cache.armed = false;
    /* Retire armed TBs after leaving generated code. */
    queue_tb_flush(cpu);

    if (trigger.set != TCG_CACHE_SEU_UNSET) {
        line = &bank->lines[trigger.set * bank->geometry.ways + trigger.way];
    } else if (trigger.paddr != TCG_CACHE_SEU_UNSET) {
        CacheLine resolved;
        Error *err = NULL;

        if (!cache_resolve_paddr(trigger.paddr, &resolved, &err)) {
            error_report_err(err);
            return false;
        }
        line = cache_find(bank, resolved.paddr, resolved.asidx);
    } else {
        probe_access_full(cpu_env(cpu), pc, 0, MMU_INST_FETCH,
                          cpu_mmu_index(cpu, true), true, &host, &full, 0);
        if (full) {
            paddr = full->phys_addr + (pc & ~TARGET_PAGE_MASK);
            asidx = cpu_asidx_from_attrs(cpu, full->attrs);
            line = cache_find(bank, cache_base(paddr), asidx);
        }
    }

    if (!line || !line->valid) {
        return false;
    }
    cache_flip_line(&cache, trigger_level, line, trigger.byte, trigger.bit);
    tcg_cache_invalidate_pending(cpu);
    if (trigger_level == TCG_CACHE_L1I) {
        /* The restarted instruction will count itself on execution. */
        cache.insns--;
        return true;
    }
    return false;
}

bool tcg_cache_flip(CPUState *cpu, TCGCacheLevel level, hwaddr paddr,
                    uint64_t byte, uint64_t bit, Error **errp)
{
    CacheLine resolved;
    CacheLine *line;

    if (byte >= TCG_CACHE_LINE_SIZE || bit >= 8) {
        error_setg(errp, "Cache byte or bit is out of range");
        return false;
    }
    if (!cache_bank_enabled(&cache.banks[level])) {
        error_setg(errp, "Cache '%s' is disabled", cache_names[level]);
        return false;
    }
    if (!cache_resolve_paddr(paddr, &resolved, errp)) {
        return false;
    }
    line = cache_find(&cache.banks[level], resolved.paddr, resolved.asidx);
    if (!line) {
        error_setg(errp, "Address 0x%" HWADDR_PRIx " is not resident in %s",
                   paddr, cache_names[level]);
        return false;
    }
    cache_flip_line(&cache, level, line, byte, bit);
    tcg_cache_invalidate_pending(cpu);
    return true;
}

static void cache_print_bytes(GString *out, const uint8_t *data)
{
    for (size_t i = 0; i < TCG_CACHE_LINE_SIZE; i++) {
        g_string_append_printf(out, "%02x", data[i]);
    }
    g_string_append_c(out, '\n');
}

void tcg_cache_query(GString *out)
{
    g_string_append_printf(out, "insns=%" PRIu64 " injections=%" PRIu64 "\n",
                           cache.insns, cache.injections);
    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        CacheBank *bank = &cache.banks[i];

        if (!cache_bank_enabled(bank)) {
            continue;
        }
        g_string_append_printf(out,
            "%s sets=%u ways=%u line-size=%d hits=%" PRIu64
            " misses=%" PRIu64 " evictions=%" PRIu64 " writebacks=%" PRIu64
            " flips=%" PRIu64 "\n",
            cache_names[i], bank->geometry.sets, bank->geometry.ways,
            TCG_CACHE_LINE_SIZE, bank->hits, bank->misses, bank->evictions,
            bank->writebacks, bank->flips);
    }
}

bool tcg_cache_inspect(CPUState *cpu, hwaddr paddr, GString *out, Error **errp)
{
    CacheLine resolved;

    if (!cache_resolve_paddr(paddr, &resolved, errp)) {
        return false;
    }
    if (!cache.backing(&cache, &resolved, resolved.data, false)) {
        error_setg(errp, "Address 0x%" HWADDR_PRIx " is not cacheable RAM",
                   paddr);
        return false;
    }
    g_string_append_printf(out, "paddr=0x%" HWADDR_PRIx "\n", resolved.paddr);
    g_string_append(out, "ram data=");
    cache_print_bytes(out, resolved.data);
    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        CacheBank *bank = &cache.banks[i];
        CacheLine *line;

        if (!cache_bank_enabled(bank)) {
            continue;
        }
        line = cache_find(bank, resolved.paddr, resolved.asidx);
        if (line) {
            g_string_append_printf(out, "%s valid=1 dirty=%d has-seu=%d data=",
                                   cache_names[i], line->dirty, line->has_seu);
            cache_print_bytes(out, line->data);
        } else {
            g_string_append_printf(out, "%s valid=0\n", cache_names[i]);
        }
    }
    return true;
}

void tcg_cache_maintain(CPUState *cpu, TCGCacheLevel level, hwaddr paddr,
                        MemTxAttrs attrs, bool clean, bool invalidate, bool poc)
{
    hwaddr base = cache_base(paddr);
    uint32_t asidx = cpu_asidx_from_attrs(cpu, attrs);
    TCGCacheLevel current = level;

    do {
        CacheLine *line = cache_find(&cache.banks[current], base, asidx);

        if (!cache_maintain_line(&cache, current, line, clean, invalidate) ||
            !poc || level != TCG_CACHE_L1D) {
            break;
        }
        current = cache_lower_level(&cache, current);
    } while (current != TCG_CACHE_LEVELS);
    tcg_cache_invalidate_pending(cpu);
}

void tcg_cache_maintain_setway(CPUState *cpu, TCGCacheLevel level,
                               uint32_t set, uint32_t way,
                               bool clean, bool invalidate)
{
    CacheBank *bank = &cache.banks[level];

    if (set < bank->geometry.sets && way < bank->geometry.ways) {
        cache_maintain_line(&cache, level,
                            &bank->lines[set * bank->geometry.ways + way],
                            clean, invalidate);
        tcg_cache_invalidate_pending(cpu);
    }
}

bool tcg_cache_maintain_all(CPUState *cpu, TCGCacheLevel level,
                            bool clean, bool invalidate)
{
    bool ok = cache_maintain_all(&cache, level, clean, invalidate);

    tcg_cache_invalidate_pending(cpu);
    return ok;
}
#endif
