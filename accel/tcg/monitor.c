/*
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 *  QEMU TCG monitor
 *
 *  Copyright (c) 2003-2005 Fabrice Bellard
 */

#include "qemu/osdep.h"
#include "accel/tcg/cache-sim.h"
#include "hw/core/cpu.h"
#include "qapi/error.h"
#include "qobject/qdict.h"
#include "qapi/type-helpers.h"
#include "qapi/qapi-commands-machine.h"
#include "monitor/monitor.h"
#include "monitor/hmp.h"
#include "system/tcg.h"
#include "tcg/tcg.h"
#include "internal-common.h"

HumanReadableText *qmp_x_query_jit(Error **errp)
{
    g_autoptr(GString) buf = g_string_new("");

    if (!tcg_enabled()) {
        error_setg(errp, "JIT information is only available with accel=tcg");
        return NULL;
    }

    tcg_dump_stats(buf);

    return human_readable_text_from_str(buf);
}

typedef enum CacheCommand {
    CACHE_QUERY,
    CACHE_FLIP,
    CACHE_INSPECT,
    CACHE_FLUSH,
} CacheCommand;

typedef struct CacheCommandArgs {
    CacheCommand command;
    GString *output;
    uint64_t paddr;
    uint64_t byte;
    uint64_t bit;
    TCGCacheLevel level;
    Error *error;
} CacheCommandArgs;

static void cache_command_cpu(CPUState *cpu, run_on_cpu_data data)
{
    CacheCommandArgs *args = data.host_ptr;

    switch (args->command) {
    case CACHE_QUERY:
        tcg_cache_query(args->output);
        break;
    case CACHE_FLIP:
        tcg_cache_flip(cpu, args->level, args->paddr, args->byte, args->bit,
                        &args->error);
        break;
    case CACHE_INSPECT:
        tcg_cache_inspect(cpu, args->paddr, args->output, &args->error);
        break;
    case CACHE_FLUSH: {
        bool ok = tcg_cache_maintain_all(cpu, TCG_CACHE_L1D, true, true);

        ok &= tcg_cache_maintain_all(cpu, TCG_CACHE_L2, true, true);
        ok &= tcg_cache_maintain_all(cpu, TCG_CACHE_L3, true, true);
        ok &= tcg_cache_maintain_all(cpu, TCG_CACHE_L1I, false, true);
        if (!ok) {
            error_setg(&args->error, "Failed to flush simulated cache");
        }
        break;
    }
    }
}

static void cache_command(CacheCommandArgs *args, Error **errp)
{
    if (!tcg_cache_sim_enabled()) {
        error_setg(errp, "TCG cache simulation is disabled");
        return;
    }

    run_on_cpu(first_cpu, cache_command_cpu, RUN_ON_CPU_HOST_PTR(args));
    error_propagate(errp, args->error);
}

static HumanReadableText *cache_command_text(CacheCommandArgs *args,
                                             Error **errp)
{
    g_autoptr(GString) output = g_string_new(NULL);
    Error *error = NULL;

    args->output = output;
    cache_command(args, &error);
    if (error) {
        error_propagate(errp, error);
        return NULL;
    }
    return human_readable_text_from_str(output);
}

HumanReadableText *qmp_x_query_cache(Error **errp)
{
    CacheCommandArgs args = { .command = CACHE_QUERY };

    return cache_command_text(&args, errp);
}

HumanReadableText *qmp_x_cache_inspect_line(uint64_t paddr, Error **errp)
{
    CacheCommandArgs args = { .command = CACHE_INSPECT, .paddr = paddr };

    return cache_command_text(&args, errp);
}

void qmp_x_cache_inject_bitflip(const char *cache, uint64_t paddr,
                                uint64_t byte, uint64_t bit, Error **errp)
{
    CacheCommandArgs args = {
        .command = CACHE_FLIP,
        .paddr = paddr,
        .byte = byte,
        .bit = bit,
    };

    if (tcg_cache_parse_level(cache, &args.level, errp)) {
        cache_command(&args, errp);
    }
}

void qmp_x_cache_flush(Error **errp)
{
    CacheCommandArgs args = { .command = CACHE_FLUSH };

    cache_command(&args, errp);
}

#ifdef CONFIG_HMP
void hmp_cache_bitflip(MonitorHMP *hmp, const QDict *qdict)
{
    Error *err = NULL;

    qmp_x_cache_inject_bitflip(qdict_get_str(qdict, "cache"),
                               qdict_get_uint(qdict, "paddr"),
                               qdict_get_uint(qdict, "byte"),
                               qdict_get_uint(qdict, "bit"), &err);
    hmp_handle_error(hmp, err);
}

void hmp_cache_line(MonitorHMP *hmp, const QDict *qdict)
{
    Error *err = NULL;
    g_autoptr(HumanReadableText) text =
        qmp_x_cache_inspect_line(qdict_get_uint(qdict, "paddr"), &err);

    if (!hmp_handle_error(hmp, err)) {
        monitor_hmp_printf(hmp, "%s", text->human_readable_text);
    }
}

void hmp_cache_flush(MonitorHMP *hmp, const QDict *qdict)
{
    Error *err = NULL;

    qmp_x_cache_flush(&err);
    hmp_handle_error(hmp, err);
}

static void hmp_tcg_register(void)
{
    monitor_register_hmp_info_hrt("jit", qmp_x_query_jit);
    monitor_register_hmp_info_hrt("cache", qmp_x_query_cache);
}

type_init(hmp_tcg_register);
#endif
