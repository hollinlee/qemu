/*
 * Tiny Code Generator for QEMU
 *
 * Copyright (c) 2008 Fabrice Bellard
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
#include "qemu/osdep.h"
#include "qemu/host-utils.h"
#include "exec/cpu-common.h"
#include "exec/helper-proto-common.h"
#include "accel/tcg/cpu-loop.h"
#include "accel/tcg/getpc.h"

#define HELPER_H  "accel/tcg/tcg-runtime.h"
#include "exec/helper-info.c.inc"
#undef  HELPER_H

#ifndef CONFIG_USER_ONLY
#include "accel/tcg/cache-sim.h"
#include "exec/translation-block.h"

void HELPER(tcg_cache_tb_exec)(CPUArchState *env, void *opaque, uint64_t pc,
                               uint64_t expected_gen)
{
    CPUState *cpu = env_cpu(env);
    TranslationBlock *tb = opaque;
    uintptr_t ra = GETPC();
    uint64_t generation = tcg_cache_code(cpu, pc, NULL, 1, ra);

    tcg_cache_invalidate_pending(cpu);
    if (tb_cflags(tb) & CF_INVALID) {
        cpu_restore_state(cpu, ra);
        cpu_loop_exit_noexc(cpu);
    }
    if (generation != expected_gen) {
        tb_page_addr_t start = tb_page_addr0(tb);

        tb_invalidate_phys_range(cpu, start, start + tb->size - 1);
        cpu_restore_state(cpu, ra);
        cpu_loop_exit_noexc(cpu);
    }
}

void HELPER(tcg_cache_insn_tick)(CPUArchState *env, uint64_t pc)
{
    CPUState *cpu = env_cpu(env);

    if (tcg_cache_tick(cpu, pc)) {
        cpu_restore_state(cpu, GETPC());
        cpu_loop_exit_noexc(cpu);
    }
}
#else
void HELPER(tcg_cache_tb_exec)(CPUArchState *env, void *opaque, uint64_t pc,
                               uint64_t expected_gen)
{
    g_assert_not_reached();
}

void HELPER(tcg_cache_insn_tick)(CPUArchState *env, uint64_t pc)
{
    g_assert_not_reached();
}
#endif

uint64_t HELPER(muluh_i64)(uint64_t arg1, uint64_t arg2)
{
    uint64_t l, h;
    mulu64(&l, &h, arg1, arg2);
    return h;
}

int64_t HELPER(mulsh_i64)(int64_t arg1, int64_t arg2)
{
    uint64_t l, h;
    muls64(&l, &h, arg1, arg2);
    return h;
}

uint32_t HELPER(clz_i32)(uint32_t arg, uint32_t zero_val)
{
    return arg ? clz32(arg) : zero_val;
}

uint32_t HELPER(ctz_i32)(uint32_t arg, uint32_t zero_val)
{
    return arg ? ctz32(arg) : zero_val;
}

uint64_t HELPER(clz_i64)(uint64_t arg, uint64_t zero_val)
{
    return arg ? clz64(arg) : zero_val;
}

uint64_t HELPER(ctz_i64)(uint64_t arg, uint64_t zero_val)
{
    return arg ? ctz64(arg) : zero_val;
}

uint32_t HELPER(clrsb_i32)(uint32_t arg)
{
    return clrsb32(arg);
}

uint64_t HELPER(clrsb_i64)(uint64_t arg)
{
    return clrsb64(arg);
}

uint32_t HELPER(ctpop_i32)(uint32_t arg)
{
    return ctpop32(arg);
}

uint64_t HELPER(ctpop_i64)(uint64_t arg)
{
    return ctpop64(arg);
}

void HELPER(exit_atomic)(CPUArchState *env)
{
    cpu_loop_exit_atomic(env_cpu(env), GETPC());
}
