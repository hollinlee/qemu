/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Bare-metal Cortex-A53 tests for the experimental TCG caches.
 */
#include "qemu/osdep.h"
#define TCG_CACHE_TEST
#include "accel/tcg/cache-sim.h"
#include "libqtest.h"
#include "migration/savevm.h"
#include "qemu/bitops.h"
#include "qemu/bswap.h"
#include "qemu/units.h"
#include <glib/gstdio.h>
#include "qobject/qdict.h"
#include "target/arm/kvm-consts.h"

#define RAM_BASE UINT64_C(0x40000000)
#define VIRT_GICD_CTLR UINT64_C(0x08000000)
#define CODE (RAM_BASE + 0x2000)
#define VECTORS (CODE + 2 * KiB)
#define MAILBOX (RAM_BASE + 0x4000)
#define ROOT (RAM_BASE + 0x8000)
#define DATA (RAM_BASE + 0xa000)
#define NC_ALIAS UINT64_C(0x80000000)
#define PTW_ALIAS UINT64_C(0xc0000000)
#define FUNCTION (RAM_BASE + 0x10000)
#define ISET_STRIDE (16 * KiB)
#define STXR_DATA (DATA + TCG_CACHE_LINE_SIZE)
#define COMMAND (MAILBOX + sizeof(uint64_t))
#define RESULT (COMMAND + sizeof(uint64_t))
#define AUX (RESULT + sizeof(uint64_t))
#define BLOCK_ACCESS_FLAG (1u << 10)
#define BLOCK_INNER_SHAREABLE (3u << 8)
#define BLOCK_DESCRIPTOR 1u
#define WB_BLOCK (RAM_BASE | BLOCK_ACCESS_FLAG | BLOCK_INNER_SHAREABLE | \
                  BLOCK_DESCRIPTOR)
#define NC_BLOCK (WB_BLOCK | (1u << 2))
#define WRITE_VALUE 0x1234
#define ATOMIC_INITIAL 0x27
#define ATOMIC_NEW 0x83
#define FUNC_ORIGINAL_ADD 0x91000800
#define FUNC_UPDATED_ADD 0x91000c00
#define FUNC_FLIP_BYTE (sizeof(uint32_t) + 1)
#define FUNC_FLIP_BIT 2
#define SCTLR_M (1u << 0)
#define SCTLR_C (1u << 2)
#define SCTLR_I (1u << 12)
#define LDR_X(t, n, offset) (0xf9400000u | (((offset) / 8) << 10) | \
                             ((n) << 5) | (t))
#define STR_X(t, n, offset) (0xf9000000u | (((offset) / 8) << 10) | \
                             ((n) << 5) | (t))
#define BLR(n) (0xd63f0000u | ((n) << 5))
#define ARM_ISB 0xd5033fdfu
#define ARM_RET 0xd65f03c0u
#define ARM_LOOP 0x14000000u

static QTestState *start_guest_with_options(bool enabled, const char *extra,
                                            const char *options)
{
    return qtest_initf("-machine virt -cpu cortex-a53 -smp 1 -m 128M "
                       "-accel tcg,cache-sim=%s%s -S "
                       "-device loader,addr=0x%" PRIx64 ",cpu-num=0 %s",
                       enabled ? "on" : "off", extra, CODE, options);
}

static QTestState *start_guest(bool enabled, const char *extra)
{
    return start_guest_with_options(enabled, extra, "");
}

static void wait_mailbox(QTestState *qts, uint64_t addr, uint64_t expected)
{
    gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;

    while (qtest_readq(qts, addr) != expected) {
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(100);
    }
}

static void test_geometry(const void *opaque)
{
    unsigned expected_ways = GPOINTER_TO_UINT(opaque);
    bool override = expected_ways == 4;
    QTestState *qts = start_guest(expected_ways != 1,
                                  override ? ",l1i-sets=128,l1i-ways=4" : "");
    static const uint32_t guest[] = {
        0xd2800020, /* mov x0, #1 */
        0xd51a0000, /* msr csselr_el1, x0 */
        0xd5033fdf, /* isb */
        0xd5390000, /* mrs x0, ccsidr_el1 */
        0xd2880001, /* mov x1, #0x4000 */
        0xf2a80001, /* movk x1, #0x4000, lsl #16 */
        0xf9000020, /* str x0, [x1] */
        0x14000000, /* b . */
    };
    unsigned expected_sets = 32 * KiB / (TCG_CACHE_LINE_SIZE * expected_ways);

    for (size_t i = 0; i < ARRAY_SIZE(guest); i++) {
        qtest_writel(qts, CODE + sizeof(guest[i]) * i, guest[i]);
    }
    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, (2u << 28) | ((expected_sets - 1) << 13) |
                 ((expected_ways - 1) << 3) | 2);
    qtest_quit(qts);
}

typedef struct GuestCode {
    QTestState *qts;
    uint64_t next;
} GuestCode;

static void insn(GuestCode *code, uint32_t opcode)
{
    qtest_writel(code->qts, code->next, opcode);
    code->next += sizeof(opcode);
}

static void mov(GuestCode *code, unsigned reg, uint64_t immediate)
{
    for (unsigned half = 0; half < 4; half++) {
        unsigned word = (immediate >> (16 * half)) & 0xffff;

        if (!half || word) {
            uint32_t opcode = half ? 0xf2800000 : 0xd2800000;

            insn(code, opcode | (half << 21) | (word << 5) | reg);
        }
    }
}

static void guest_pause(GuestCode *code, unsigned stage)
{
    mov(code, 9, stage);
    insn(code, STR_X(9, 20, 0));
    insn(code, LDR_X(9, 20, COMMAND - MAILBOX));
    insn(code, 0xb4ffffe9); /* cbz x9, previous instruction */
    insn(code, STR_X(31, 20, COMMAND - MAILBOX));
}

static void enable_mmu_and_caches(GuestCode *code, unsigned enable)
{
    qtest_writeq(code->qts, ROOT + sizeof(uint64_t), WB_BLOCK);
    qtest_writeq(code->qts, ROOT + 2 * sizeof(uint64_t), NC_BLOCK);

    mov(code, 0, ROOT);
    insn(code, 0xd5182000); /* msr ttbr0_el1, x0 */
    /* T0SZ=25, WBWA walks, inner shareable, EPD1, 36-bit PA. */
    mov(code, 0, (1ull << 32) | (1u << 23) | (3u << 12) |
                 (1u << 10) | (1u << 8) | 25);
    insn(code, 0xd5182040); /* msr tcr_el1, x0 */
    mov(code, 0, 0x44ff); /* MAIR Attr0 WBWA, Attr1 Normal NC */
    insn(code, 0xd518a200); /* msr mair_el1, x0 */
    insn(code, 0xd5381000); /* mrs x0, sctlr_el1 */
    mov(code, 1, SCTLR_M | SCTLR_C | SCTLR_I);
    insn(code, 0x8a210000); /* bic x0, x0, x1 */
    mov(code, 1, enable);
    insn(code, 0xaa010000); /* orr x0, x0, x1 */
    insn(code, 0xd5181000); /* msr sctlr_el1, x0 */
    insn(code, ARM_ISB);
}

static void prepare_guest(QTestState *qts)
{
    GuestCode code = { qts, CODE };
    GuestCode function = { qts, FUNCTION };

    qtest_writeq(qts, STXR_DATA, ATOMIC_INITIAL);

    insn(&function, 0x91000400); /* add x0, x0, #1 */
    insn(&function, FUNC_ORIGINAL_ADD); /* add x0, x0, #2 */
    insn(&function, ARM_RET);
    qtest_writel(qts, FUNCTION + ISET_STRIDE, ARM_RET);
    qtest_writel(qts, FUNCTION + 2 * ISET_STRIDE, ARM_RET);

    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C | SCTLR_I);

    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    mov(&code, 21, DATA);
    mov(&code, 22, ROOT);
    mov(&code, 23, FUNCTION);
    mov(&code, 25, STXR_DATA);

    mov(&code, 7, WRITE_VALUE);
    insn(&code, STR_X(7, 21, 0));
    guest_pause(&code, 1);

    insn(&code, 0xd50b7b35); /* dc cvau, x21 */
    insn(&code, 0xc85f7f26); /* ldxr x6, [x25] */
    guest_pause(&code, 2);

    mov(&code, 7, ATOMIC_NEW);
    insn(&code, 0xc8057f27); /* stxr w5, x7, [x25] */
    insn(&code, STR_X(5, 20, RESULT - MAILBOX));
    guest_pause(&code, 3);

    insn(&code, 0xc85f7f26); /* ldxr x6, [x25] */
    insn(&code, 0xc8057f27); /* stxr w5, x7, [x25] */
    insn(&code, STR_X(5, 20, RESULT - MAILBOX));

    mov(&code, 0, WB_BLOCK);
    insn(&code, STR_X(0, 22, 3 * sizeof(uint64_t)));
    mov(&code, 1, PTW_ALIAS + (DATA - RAM_BASE));
    insn(&code, LDR_X(0, 1, 0));
    insn(&code, STR_X(0, 20, AUX - MAILBOX));
    guest_pause(&code, 4);

    mov(&code, 0, 0);
    insn(&code, BLR(23));
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    guest_pause(&code, 5);

    mov(&code, 0, 0);
    insn(&code, BLR(23));
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    insn(&code, 0xb94006e0); /* ldr w0, [x23, #4] */
    insn(&code, STR_X(0, 20, AUX - MAILBOX));
    guest_pause(&code, 6);

    insn(&code, 0xd50b7537); /* ic ivau, x23 */
    insn(&code, ARM_ISB);
    mov(&code, 0, 0);
    insn(&code, BLR(23));
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    guest_pause(&code, 7);

    mov(&code, 24, FUNCTION + ISET_STRIDE);
    insn(&code, BLR(24));
    mov(&code, 24, FUNCTION + 2 * ISET_STRIDE);
    insn(&code, BLR(24));
    mov(&code, 0, 0);
    insn(&code, BLR(23));
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    guest_pause(&code, 8);
    insn(&code, ARM_LOOP);
}

static char *query_line(QTestState *qts, uint64_t paddr)
{
    g_autoptr(QDict) reply = qtest_qmp(qts,
        "{'execute':'x-cache-inspect-line','arguments':{'paddr':%" PRIu64 "}}",
        paddr);
    QDict *result = qdict_get_qdict(reply, "return");

    g_assert_nonnull(result);
    return g_strdup(qdict_get_str(result, "human-readable-text"));
}

static void check_line(QTestState *qts, uint64_t paddr, const char *expected)
{
    g_autofree char *result = query_line(qts, paddr);

    g_assert_nonnull(strstr(result, expected));
}

static void assert_cache_flip(QTestState *qts, const char *level,
                              uint64_t paddr, unsigned byte, unsigned bit)
{
    qtest_qmp_assert_success(qts,
        "{'execute':'x-cache-inject-bitflip','arguments':{"
        "'cache':%s,'paddr':%" PRIu64 ",'byte':%u,'bit':%u}}",
        level, paddr, byte, bit);
}

static void next_stage(QTestState *qts, unsigned stage)
{
    qtest_writeq(qts, COMMAND, 1);
    wait_mailbox(qts, MAILBOX, stage);
}

static void open_snapshot_disk(QTestState *qts, const char *path)
{
    qtest_qmp_assert_success(qts,
        "{'execute':'blockdev-add','arguments':{"
        "'node-name':'snapshot-file','driver':'file','filename':%s}}", path);
    qtest_qmp_assert_success(qts,
        "{'execute':'blockdev-create','arguments':{"
        "'job-id':'qcow-create','options':{'driver':'qcow2',"
        "'file':'snapshot-file','size':1048576}}}");
    qtest_qmp_job_wait(qts, "qcow-create");
    qtest_qmp_assert_success(qts,
        "{'execute':'blockdev-add','arguments':{"
        "'node-name':'snapshot-disk','driver':'qcow2','file':'snapshot-file'}}");
}

static void snapshot_job(QTestState *qts, const char *command)
{
    qtest_qmp_assert_success(qts,
        "{'execute':%s,'arguments':{'job-id':'cache-state','tag':'warm',"
        "'vmstate':'snapshot-disk','devices':['snapshot-disk']}}", command);
    qtest_qmp_job_wait(qts, "cache-state");
}

static void test_hierarchy(void)
{
    g_autofree char *args = g_strdup_printf(
        ",seu-pc=0x%" PRIx64 ",seu-pc-occ=2,seu-byte=%zu,seu-bit=%u",
        FUNCTION + sizeof(uint32_t), FUNC_FLIP_BYTE, FUNC_FLIP_BIT);
    QTestState *qts = start_guest(true, args);
    g_autofree char *disk = NULL;
    g_autofree char *dirty = NULL;
    g_autofree char *corrupt = NULL;
    g_autofree char *info = NULL;
    g_autoptr(QDict) query = NULL;
    int fd = g_file_open_tmp("tcg-cache-state-XXXXXX", &disk, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    open_snapshot_disk(qts, disk);
    prepare_guest(qts);
    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, 0);
    check_line(qts, DATA, "l1d valid=1 dirty=1 has-seu=0 data=3412");

    next_stage(qts, 2);
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, 0);
    check_line(qts, DATA, "l2 valid=1 dirty=1 has-seu=0 data=3412");
    assert_cache_flip(qts, "l1d", STXR_DATA, 0, 0);

    next_stage(qts, 3);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 1);
    check_line(qts, STXR_DATA, "l1d valid=1 dirty=0 has-seu=1 data=26");
    g_assert_cmpuint(qtest_readq(qts, STXR_DATA), ==, ATOMIC_INITIAL);

    next_stage(qts, 4);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 0);
    check_line(qts, STXR_DATA, "l1d valid=1 dirty=1 has-seu=1 data=83");
    g_assert_cmpuint(qtest_readq(qts, ROOT + 3 * sizeof(uint64_t)), ==, 0);
    g_assert_cmpuint(qtest_readq(qts, AUX), ==, WRITE_VALUE);

    next_stage(qts, 5);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 3);
    next_stage(qts, 6);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 4);
    g_assert_cmphex(qtest_readq(qts, AUX), ==, FUNC_ORIGINAL_ADD);
    check_line(qts, FUNCTION, "l1i valid=1 dirty=0 has-seu=1");

    qtest_qmp_assert_success(qts, "{'execute':'stop'}");
    query = qtest_qmp(qts, "{'execute':'x-query-cache'}");
    g_assert_nonnull(qdict_get_qdict(query, "return"));
#ifdef CONFIG_HMP
    info = qtest_hmp(qts, "info cache");
    g_assert_nonnull(strstr(info, "l1i sets=256 ways=2"));
#endif
    dirty = query_line(qts, STXR_DATA);
    corrupt = query_line(qts, FUNCTION);
    snapshot_job(qts, "snapshot-save");
    qtest_qmp_assert_success(qts, "{'execute':'x-cache-flush'}");
    g_assert_cmpuint(qtest_readq(qts, STXR_DATA), ==, ATOMIC_NEW);
    check_line(qts, FUNCTION, "l1i valid=0");
    snapshot_job(qts, "snapshot-load");
    check_line(qts, STXR_DATA, dirty);
    check_line(qts, FUNCTION, corrupt);
    g_assert_cmpuint(qtest_readq(qts, STXR_DATA), ==, ATOMIC_INITIAL);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    next_stage(qts, 7);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 3);
    assert_cache_flip(qts, "l1i", FUNCTION, FUNC_FLIP_BYTE, FUNC_FLIP_BIT);
    next_stage(qts, 8);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 3);
    check_line(qts, FUNCTION, "l1i valid=1 dirty=0 has-seu=0");

    qtest_quit(qts);
    g_assert_cmpint(g_unlink(disk), ==, 0);
}

static void test_code_writeback(void)
{
    QTestState *qts = start_guest(true, "");
    GuestCode code = { qts, CODE };
    GuestCode function = { qts, FUNCTION };

    insn(&function, FUNC_ORIGINAL_ADD);
    insn(&function, ARM_RET);
    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C);
    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    mov(&code, 23, FUNCTION);
    mov(&code, 7, FUNC_UPDATED_ADD);
    insn(&code, 0xb90002e7); /* str w7, [x23] */

    /* Warm a translation of the old RAM bytes after the cached store. */
    mov(&code, 0, 0);
    insn(&code, BLR(23));
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    guest_pause(&code, 1);

    insn(&code, 0xd50b7a37); /* dc cvac, x23 */
    insn(&code, ARM_ISB);
    mov(&code, 0, 0);
    insn(&code, BLR(23));
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    guest_pause(&code, 2);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 2);
    g_assert_cmphex(qtest_readl(qts, FUNCTION), ==, FUNC_ORIGINAL_ADD);
    check_line(qts, FUNCTION, "l1i valid=0");
    check_line(qts, FUNCTION, "l1d valid=1 dirty=1");

    next_stage(qts, 2);
    g_assert_cmpuint(qtest_readq(qts, RESULT), ==, 3);
    g_assert_cmphex(qtest_readl(qts, FUNCTION), ==, FUNC_UPDATED_ADD);
    qtest_quit(qts);
}

static void test_one_set(void)
{
    QTestState *qts = start_guest(true, ",l1d-sets=1,l1d-ways=1");
    GuestCode code = { qts, CODE };

    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C);
    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    mov(&code, 21, DATA);
    insn(&code, STR_X(31, 20, 0)); /* warm the mailbox translation */
    mov(&code, 7, WRITE_VALUE);
    insn(&code, STR_X(7, 21, 0));
    insn(&code, 0xd5087a5f); /* dc csw, xzr */
    guest_pause(&code, 1);
    insn(&code, 0xd508765f); /* dc isw, xzr */
    guest_pause(&code, 2);
    insn(&code, STR_X(7, 21, 0));
    insn(&code, 0xd5087e5f); /* dc cisw, xzr */
    guest_pause(&code, 3);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    check_line(qts, DATA, "l1d valid=1 dirty=0");
    check_line(qts, DATA, "l2 valid=1 dirty=1");
    next_stage(qts, 2);
    check_line(qts, DATA, "l1d valid=0");
    next_stage(qts, 3);
    check_line(qts, DATA, "l1d valid=0");
    check_line(qts, DATA, "l2 valid=1 dirty=1");
    qtest_quit(qts);
}

static void test_mmu_off_access_order(void)
{
    const uint64_t fetch_first = FUNCTION;
    const uint64_t data_first = FUNCTION + ISET_STRIDE;
    QTestState *qts = start_guest(true, "");
    GuestCode code = { qts, CODE };

    qtest_writel(qts, fetch_first, ARM_RET);
    qtest_writel(qts, data_first, ARM_RET);
    enable_mmu_and_caches(&code, SCTLR_C | SCTLR_I);
    mov(&code, 20, MAILBOX);
    mov(&code, 7, WRITE_VALUE);

    mov(&code, 23, fetch_first);
    insn(&code, BLR(23));
    insn(&code, STR_X(7, 23, TCG_CACHE_LINE_SIZE));

    mov(&code, 23, data_first);
    insn(&code, STR_X(7, 23, TCG_CACHE_LINE_SIZE));
    insn(&code, BLR(23));
    guest_pause(&code, 1);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    check_line(qts, fetch_first, "l1i valid=1");
    check_line(qts, data_first, "l1i valid=1");
    check_line(qts, fetch_first + TCG_CACHE_LINE_SIZE, "l1d valid=0");
    check_line(qts, data_first + TCG_CACHE_LINE_SIZE, "l1d valid=0");
    g_assert_cmpuint(qtest_readq(qts, fetch_first + TCG_CACHE_LINE_SIZE),
                     ==, WRITE_VALUE);
    g_assert_cmpuint(qtest_readq(qts, data_first + TCG_CACHE_LINE_SIZE),
                     ==, WRITE_VALUE);
    qtest_quit(qts);
}

static void test_mmio_retry(const void *opaque)
{
    bool armed = GPOINTER_TO_UINT(opaque);
    const unsigned insn_count = 9;

    for (unsigned single = 0; single <= 1; single++) {
        g_autofree char *trigger = armed ? g_strdup_printf(
            ",seu-pc=0x%" PRIx64 ",seu-pc-occ=2",
            CODE + 5 * sizeof(uint32_t)) : g_strdup("");
        g_autofree char *args = g_strdup_printf(",one-insn-per-tb=%s%s",
                                              single ? "on" : "off", trigger);
        g_autofree char *expected =
            g_strdup_printf("insns=%u injections=0\n", insn_count);
        QTestState *qts = start_guest_with_options(true, args, "-no-shutdown");
        GuestCode code = { qts, CODE };
        g_autoptr(QDict) reply = NULL;
        QDict *result;
        const char *stats;

        insn(&code, 0xd5381002); /* mrs x2, sctlr_el1 */
        insn(&code, 0xb2740042); /* orr x2, x2, #0x1000 (SCTLR.I) */
        insn(&code, 0xd5181002); /* msr sctlr_el1, x2 */
        insn(&code, ARM_ISB);
        /* movz x1, #0x800, lsl #16 */
        insn(&code, 0xd2a00001 | ((VIRT_GICD_CTLR >> 16) << 5));
        insn(&code, 0xb940003f); /* ldr wzr, [x1] */
        mov(&code, 0, QEMU_PSCI_0_2_FN_SYSTEM_OFF);
        insn(&code, 0xd4000002); /* hvc #0 */
        g_assert_cmpuint(code.next - CODE, ==, insn_count * sizeof(uint32_t));

        qtest_qmp_assert_success(qts, "{'execute':'cont'}");
        qtest_qmp_eventwait(qts, "SHUTDOWN");
        reply = qtest_qmp(qts, "{'execute':'x-query-cache'}");
        result = qdict_get_qdict(reply, "return");
        g_assert_nonnull(result);
        stats = qdict_get_str(result, "human-readable-text");
        g_test_message("one-insn-per-tb=%s: %s", single ? "on" : "off", stats);
        g_assert_true(g_str_has_prefix(stats, expected));
        qtest_quit(qts);
    }
}

static void test_cache_maintenance_abort(void)
{
    /* Same-EL Data Abort, IL=1, CM=1, WnR=1, address-size fault at L0. */
    const uint32_t expected_esr = 0x96000140;
    QTestState *qts = start_guest(true, "");
    GuestCode code = { qts, CODE };
    GuestCode handler = { qts, VECTORS + 0x200 }; /* Current EL using SP_EL1 */

    insn(&handler, 0xd5385200); /* mrs x0, esr_el1 */
    insn(&handler, STR_X(0, 20, 0));
    insn(&handler, 0xd5384020); /* mrs x0, elr_el1 */
    insn(&handler, 0x91001000); /* add x0, x0, #4 */
    insn(&handler, 0xd5184020); /* msr elr_el1, x0 */
    insn(&handler, 0xd69f03e0); /* eret */

    mov(&code, 0, VECTORS);
    insn(&code, 0xd518c000); /* msr vbar_el1, x0 */
    insn(&code, ARM_ISB);
    mov(&code, 1, UINT64_C(1) << 48); /* Outside the Cortex-A53 PA range. */
    mov(&code, 20, RESULT);
    insn(&code, 0xd50b7a21); /* dc cvac, x1 */
    mov(&code, 20, AUX);
    insn(&code, 0xd50b7521); /* ic ivau, x1 */
    mov(&code, 20, MAILBOX);
    mov(&code, 0, 1);
    insn(&code, STR_X(0, 20, 0));
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    g_assert_cmphex(qtest_readq(qts, RESULT), ==, expected_esr);
    g_assert_cmphex(qtest_readq(qts, AUX), ==, expected_esr);
    qtest_quit(qts);
}

typedef struct ProfileGeometry {
    const char *options;
    unsigned l2_size;
    unsigned l3_size;
} ProfileGeometry;

static void test_profile_geometry(const void *opaque)
{
    const ProfileGeometry *profile = opaque;
    QTestState *qts = start_guest(true, profile->options);
    GuestCode code = { qts, CODE };
    const unsigned selectors[] = { 0, 1, 2, 4 };
    const unsigned sizes[] = { 32 * KiB, 32 * KiB, profile->l2_size,
                               profile->l3_size };
    const unsigned ways[] = { 4, 2, 16, 16 };
    const unsigned flags[] = { 7, 2, 7, 7 };
    uint64_t clidr;

    mov(&code, 20, MAILBOX);
    insn(&code, 0xd5390020); /* mrs x0, clidr_el1 */
    insn(&code, STR_X(0, 20, RESULT - MAILBOX));
    for (unsigned i = 0; i < ARRAY_SIZE(selectors); i++) {
        mov(&code, 0, selectors[i]);
        insn(&code, 0xd51a0000); /* msr csselr_el1, x0 */
        insn(&code, ARM_ISB);
        insn(&code, 0xd5390000); /* mrs x0, ccsidr_el1 */
        insn(&code, STR_X(0, 20, AUX - MAILBOX + i * sizeof(uint64_t)));
    }

    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C);
    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    mov(&code, 21, DATA);
    mov(&code, 7, WRITE_VALUE);
    insn(&code, STR_X(7, 21, 0));
    if (!profile->l3_size) {
        /* Level=2 with the same Set/Way bits as the resident L2 line. */
        mov(&code, 0, (2 << 1) | (DATA % (profile->l2_size / ways[2])));
        insn(&code, 0xd5087e40); /* dc cisw, x0 */
    }
    guest_pause(&code, 1);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    clidr = qtest_readq(qts, RESULT);
    g_assert_cmpuint(extract32(clidr, 6, 3), ==, profile->l3_size ? 4 : 0);
    g_assert_cmpuint(extract32(clidr, 24, 3), ==, profile->l3_size ? 3 : 2);
    for (unsigned i = 0; i < ARRAY_SIZE(selectors); i++) {
        uint64_t ccsidr = qtest_readq(qts, AUX + i * sizeof(ccsidr));

        if (!sizes[i]) {
            g_assert_cmphex(ccsidr, ==, 0);
            continue;
        }
        g_assert_cmpuint(16u << extract32(ccsidr, 0, 3), ==,
                         TCG_CACHE_LINE_SIZE);
        g_assert_cmpuint(extract32(ccsidr, 3, 10) + 1, ==, ways[i]);
        g_assert_cmpuint(extract32(ccsidr, 13, 15) + 1, ==,
                         sizes[i] / (ways[i] * TCG_CACHE_LINE_SIZE));
        g_assert_cmpuint(extract32(ccsidr, 28, 4), ==, flags[i]);
    }
    check_line(qts, DATA, "l2 valid=1");
    if (!profile->l3_size) {
        g_autoptr(QDict) reply = qtest_qmp_assert_failure_ref(qts,
            "{'execute':'x-cache-inject-bitflip','arguments':{"
            "'cache':'l3','paddr':%" PRIu64 ",'byte':0,'bit':0}}", DATA);

        g_assert_nonnull(strstr(qdict_get_str(reply, "desc"),
                                "Cache 'l3' is disabled"));
    }
    qtest_quit(qts);
}

static void test_invalid_profile_geometry(const void *opaque)
{
    const char *options = opaque;
    const char *binary = g_getenv("QTEST_QEMU_BINARY");
    g_autofree char *accel = g_strdup_printf("tcg,cache-sim=on,%s", options);
    g_autofree char *directory = g_dir_make_tmp("tcg-cache-invalid-XXXXXX",
                                               NULL);
    g_autofree char *incoming = NULL;
    g_autofree char *stderr_text = NULL;
    const char *args[] = {
        binary, "-machine", "virt", "-cpu", "cortex-a53", "-smp", "1",
        "-accel", accel, "-display", "none", "-nodefaults", "-incoming", NULL,
        NULL,
    };
    int status;

    /*
     * A missing migration file makes the process exit even if realization
     * mistakenly accepts the cache properties.
     */
    g_assert_nonnull(directory);
    incoming = g_strdup_printf("file:%s/missing", directory);
    args[ARRAY_SIZE(args) - 2] = incoming;
    g_assert_true(g_spawn_sync(NULL, (char **)args, NULL, G_SPAWN_SEARCH_PATH,
                               NULL, NULL, NULL, &stderr_text, &status, NULL));
    g_assert_false(g_spawn_check_exit_status(status, NULL));
    g_assert_nonnull(strstr(stderr_text, strstr(options, "seu-target") ?
                            "SEU target 'l3' is disabled" :
                            "Invalid geometry for the l3 cache"));
    g_assert_cmpint(g_rmdir(directory), ==, 0);
}

static void test_l3_maintenance(void)
{
    QTestState *qts = start_guest(true, ",cache-profile=d2000,l2-sets=1,"
                                       "l2-ways=1,l3-sets=16,l3-ways=1");
    GuestCode code = { qts, CODE };
    const uint64_t conflict = DATA + TCG_CACHE_LINE_SIZE;

    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C);
    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    insn(&code, STR_X(31, 20, 0)); /* warm the mailbox translation */
    mov(&code, 21, DATA);
    mov(&code, 22, 1 << 1); /* L2, set=way=0 */
    mov(&code, 23, (2 << 1) | (DATA % (16 * TCG_CACHE_LINE_SIZE)));
    mov(&code, 7, WRITE_VALUE);

    insn(&code, STR_X(7, 21, 0));
    guest_pause(&code, 1);
    insn(&code, 0xd50b7b35); /* dc cvau, x21 */
    guest_pause(&code, 2);
    insn(&code, 0xd50b7a35); /* dc cvac, x21 */
    guest_pause(&code, 3);
    insn(&code, STR_X(7, 21, 0));
    insn(&code, 0xd50b7e35); /* dc civac, x21 */
    guest_pause(&code, 4);

    insn(&code, STR_X(7, 21, 0));
    guest_pause(&code, 5);
    insn(&code, 0xd5087e56); /* dc cisw, x22 */
    guest_pause(&code, 6);
    insn(&code, 0xd5087e57); /* dc cisw, x23 */
    guest_pause(&code, 7);

    insn(&code, STR_X(7, 21, 0));
    guest_pause(&code, 8);
    insn(&code, 0xd5087656); /* dc isw, x22 */
    guest_pause(&code, 9);

    insn(&code, STR_X(7, 21, 0));
    insn(&code, 0xd50b7b35); /* dc cvau, x21 */
    insn(&code, 0xd5087a56); /* dc csw, x22 */
    guest_pause(&code, 10);
    insn(&code, 0xd5087657); /* dc isw, x23 */
    guest_pause(&code, 11);

    insn(&code, STR_X(7, 21, 0));
    guest_pause(&code, 12);
    insn(&code, LDR_X(31, 21, conflict - DATA));
    guest_pause(&code, 13);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    assert_cache_flip(qts, "l1d", DATA, 0, 0);
    next_stage(qts, 2);
    check_line(qts, DATA, "l2 valid=1 dirty=1 has-seu=1 data=3512");
    check_line(qts, DATA, "l3 valid=1 dirty=0 has-seu=0 data=0000");
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, 0);
    next_stage(qts, 3);
    check_line(qts, DATA, "l1d valid=1 dirty=0");
    check_line(qts, DATA, "l2 valid=1 dirty=0");
    check_line(qts, DATA, "l3 valid=1 dirty=0 has-seu=1 data=3512");
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, WRITE_VALUE ^ 1);
    next_stage(qts, 4);
    check_line(qts, DATA, "l1d valid=0");
    check_line(qts, DATA, "l2 valid=0");
    check_line(qts, DATA, "l3 valid=0");
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, WRITE_VALUE);

    next_stage(qts, 5);
    assert_cache_flip(qts, "l1d", DATA, 0, 0);
    next_stage(qts, 6);
    check_line(qts, DATA, "l1d valid=0");
    check_line(qts, DATA, "l2 valid=0");
    check_line(qts, DATA, "l3 valid=1 dirty=1 has-seu=1 data=3512");
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, WRITE_VALUE);
    next_stage(qts, 7);
    check_line(qts, DATA, "l3 valid=0");
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, WRITE_VALUE ^ 1);

    next_stage(qts, 8);
    assert_cache_flip(qts, "l1d", DATA, 0, 1);
    next_stage(qts, 9);
    check_line(qts, DATA, "l1d valid=0");
    check_line(qts, DATA, "l2 valid=0");
    check_line(qts, DATA, "l3 valid=1 dirty=0 has-seu=0 data=3512");

    next_stage(qts, 10);
    check_line(qts, DATA, "l3 valid=1 dirty=1");
    next_stage(qts, 11);
    check_line(qts, DATA, "l3 valid=0");
    check_line(qts, DATA, "l2 valid=1");
    check_line(qts, DATA, "l1d valid=1");
    g_assert_cmpuint(qtest_readq(qts, DATA), ==, WRITE_VALUE ^ 1);

    next_stage(qts, 12);
    assert_cache_flip(qts, "l1d", DATA, 0, 1);
    next_stage(qts, 13);
    check_line(qts, DATA, "l1d valid=0");
    check_line(qts, DATA, "l2 valid=0");
    check_line(qts, DATA, "l3 valid=1 dirty=1 has-seu=1 data=3612");
    check_line(qts, conflict, "l1d valid=1");
    qtest_quit(qts);
}

static void wait_migration(QTestState *qts, const char *expected_error)
{
    gint64 deadline = g_get_monotonic_time() + 10 * G_TIME_SPAN_SECOND;

    for (;;) {
        g_autoptr(QDict) reply = qtest_qmp(qts, "{'execute':'query-migrate'}");
        QDict *result = qdict_get_qdict(reply, "return");
        const char *status = qdict_get_try_str(result, "status");

        if (g_strcmp0(status, "completed") == 0) {
            g_assert_null(expected_error);
            return;
        }
        if (g_strcmp0(status, "failed") == 0) {
            const char *error = qdict_get_str(result, "error-desc");

            g_test_message("%s", error);
            g_assert_nonnull(expected_error);
            g_assert_nonnull(strstr(error, expected_error));
            return;
        }
        g_assert_cmpint(g_get_monotonic_time(), <, deadline);
        g_usleep(1000);
    }
}

static void migrate_cache(QTestState *qts, const char *file)
{
    g_autofree char *uri = g_strdup_printf("file:%s", file);

    qtest_qmp_assert_success(qts, "{'execute':'stop'}");
    qtest_qmp_assert_success(qts,
        "{'execute':'migrate','arguments':{'uri':%s}}", uri);
    wait_migration(qts, NULL);
}

static QTestState *restore_cache(const char *options, const char *file,
                                 const char *expected_error)
{
    QTestState *qts = start_guest_with_options(true, options,
                                              "-incoming defer");
    g_autofree char *uri = g_strdup_printf("file:%s", file);

    qtest_qmp_assert_success(qts, "{'execute':'migrate-incoming',"
        "'arguments':{'uri':%s,'exit-on-error':false}}", uri);
    wait_migration(qts, expected_error);
    return qts;
}

static void check_next_evictions(QTestState *qts, uint64_t base,
                                 unsigned stride)
{
    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    next_stage(qts, 2);
    check_line(qts, base + stride, "l2 valid=0");
    check_line(qts, base + 2 * stride, "l2 valid=1");
    check_line(qts, base + 3 * stride, "l2 valid=1");
    next_stage(qts, 3);
    check_line(qts, base + 2 * stride, "l2 valid=0");
    check_line(qts, base + 3 * stride, "l2 valid=1");
    check_line(qts, base + 4 * stride, "l2 valid=1");
}

static void test_l3_migration(void)
{
    const char *geometry = ",l2-sets=2,l2-ways=2,l3-sets=16,l3-ways=1";
    /* Keep the test lines in L2 set 1 and distinct L3 sets away from ROOT. */
    const uint64_t base = DATA + TCG_CACHE_LINE_SIZE;
    const unsigned stride = 2 * TCG_CACHE_LINE_SIZE;
    g_autofree char *options = g_strconcat(",cache-profile=d2000", geometry,
                                          NULL);
    g_autofree char *file = NULL;
    g_autofree char *warm = NULL;
    QTestState *qts = start_guest(true, options);
    GuestCode code = { qts, CODE };
    int fd = g_file_open_tmp("tcg-cache-l3-migration-XXXXXX", &file, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C);
    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    insn(&code, STR_X(31, 20, 0)); /* warm the mailbox translation */
    mov(&code, 21, base);
    for (unsigned i = 0; i < 3; i++) {
        insn(&code, LDR_X(31, 21, i * stride));
    }
    guest_pause(&code, 1);
    insn(&code, LDR_X(31, 21, 3 * stride));
    guest_pause(&code, 2);
    insn(&code, LDR_X(31, 21, 4 * stride));
    guest_pause(&code, 3);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    check_line(qts, base, "l2 valid=0");
    assert_cache_flip(qts, "l3", base, 0, 0);
    warm = query_line(qts, base);
    migrate_cache(qts, file);
    check_next_evictions(qts, base, stride);
    qtest_quit(qts);

    qts = restore_cache(options, file, NULL);
    check_line(qts, base, warm);
    check_next_evictions(qts, base, stride);
    qtest_quit(qts);

    qts = restore_cache(geometry, file,
                        "post load hook failed for: tcg-cache-sim");
    qtest_quit(qts);
    g_assert_cmpint(g_unlink(file), ==, 0);
}

enum {
    V1_GENERATION = 43,
    V1_INSNS = 41,
    V1_PC_HITS = 29,
    V1_INJECTIONS = 13,
};

static const struct {
    const char *name;
    unsigned sets;
    unsigned ways;
    unsigned hits;
    unsigned misses;
    unsigned evictions;
    unsigned writebacks;
    unsigned flips;
} v1_banks[] = {
    { "l1d", 2, 2, 1, 2, 3, 4, 5 },
    { "l1i", 1, 1, 6, 7, 8, 0, 9 },
    { "l2",  1, 1, 10, 11, 12, 13, 14 },
};

static void append_v1_line(GByteArray *body, uint64_t paddr, uint64_t lru_gen,
                           uint64_t code_gen, bool flipped)
{
    const uint64_t tags[] = {
        cpu_to_be64(paddr), cpu_to_be64(lru_gen), cpu_to_be64(code_gen),
    };
    const uint32_t asidx = 0;
    const uint8_t flags[] = { paddr != 0, flipped, flipped }; /* V, D, SEU */
    uint8_t data[TCG_CACHE_LINE_SIZE] = { 0 };

    if (flipped) {
        stq_le_p(data, WRITE_VALUE ^ 1);
    }
    g_byte_array_append(body, (const uint8_t *)tags, sizeof(tags));
    g_byte_array_append(body, (const uint8_t *)&asidx, sizeof(asidx));
    g_byte_array_append(body, flags, sizeof(flags));
    g_byte_array_append(body, data, sizeof(data));
}

/* Replace the cache section body and preserve the surrounding stream. */
static void make_cache_stream_v1(const char *file)
{
    static const char id[] = "tcg-cache-sim";
    const size_t section_id_offset = 1;
    const size_t name_length_offset = section_id_offset + sizeof(uint32_t);
    const size_t name_offset = name_length_offset + 1;
    const size_t version_offset = name_offset + sizeof(id) - 1 +
                                  sizeof(uint32_t);
    const size_t header_size = version_offset + sizeof(uint32_t);
    const uint64_t globals[] = {
        cpu_to_be64(V1_GENERATION),
        cpu_to_be64(V1_INSNS),
        cpu_to_be64(V1_PC_HITS),
        cpu_to_be64(UINT64_MAX), /* counted_pc when the PC trigger is unset */
        cpu_to_be64(V1_INJECTIONS),
    };
    const uint8_t retry_insn = 1;
    const uint64_t legacy_retry_pc = cpu_to_be64(CODE);
    /* v2 adds the empty L3 bank header, PRNG state, and two policy flags. */
    const size_t v2_suffix = 2 * sizeof(uint32_t) + 6 * sizeof(uint64_t) + 2;
    g_autoptr(GByteArray) body = g_byte_array_new();
    g_autofree char *contents = NULL;
    gsize length;
    size_t footer_offset;

    g_byte_array_append(body, (const uint8_t *)globals, sizeof(globals));
    g_byte_array_append(body, &retry_insn, sizeof(retry_insn));
    g_byte_array_append(body, (const uint8_t *)&legacy_retry_pc,
                        sizeof(legacy_retry_pc));
    for (size_t i = 0; i < ARRAY_SIZE(v1_banks); i++) {
        const uint32_t geometry[] = {
            cpu_to_be32(v1_banks[i].sets), cpu_to_be32(v1_banks[i].ways),
        };
        const uint64_t counters[] = {
            cpu_to_be64(v1_banks[i].hits),
            cpu_to_be64(v1_banks[i].misses),
            cpu_to_be64(v1_banks[i].evictions),
            cpu_to_be64(v1_banks[i].writebacks),
            cpu_to_be64(v1_banks[i].flips),
        };

        g_byte_array_append(body, (const uint8_t *)geometry, sizeof(geometry));
        g_byte_array_append(body, (const uint8_t *)counters, sizeof(counters));
        if (i == TCG_CACHE_L1D) {
            /* Set 0 stays free for post-migration PTW of ROOT (0x40008000). */
            append_v1_line(body, 0, 0, 0, false);
            append_v1_line(body, 0, 0, 0, false);
            /* Set 1: line0 is newer by LRU but older by code generation. */
            append_v1_line(body, DATA + TCG_CACHE_LINE_SIZE, 31, 11, true);
            append_v1_line(body, DATA + 3 * TCG_CACHE_LINE_SIZE, 21, 21, false);
        } else {
            append_v1_line(body, 0, 0, 0, false);
        }
    }

    footer_offset = header_size + body->len + v2_suffix;
    g_assert_true(g_file_get_contents(file, &contents, &length, NULL));
    for (size_t i = 0; i + footer_offset + name_length_offset <= length; i++) {
        uint8_t *section = (uint8_t *)contents + i;
        uint8_t *footer = section + footer_offset;

        if (section[0] != QEMU_VM_SECTION_FULL ||
            section[name_length_offset] != sizeof(id) - 1 ||
            memcmp(section + name_offset, id, sizeof(id) - 1)) {
            continue;
        }
        g_assert_cmpuint(ldl_be_p(section + version_offset), ==, 2);
        g_assert_cmpuint(footer[0], ==, QEMU_VM_SECTION_FOOTER);
        g_assert_cmphex(ldl_be_p(footer + section_id_offset), ==,
                         ldl_be_p(section + section_id_offset));
        stl_be_p(section + version_offset, 1);
        memcpy(section + header_size, body->data, body->len);
        memmove(footer - v2_suffix, footer, length - (i + footer_offset));
        g_assert_true(g_file_set_contents(file, contents, length - v2_suffix,
                                           NULL));
        return;
    }
    g_error("Cache VMState section missing from migration stream");
}

static void test_v1_cache_migration(void)
{
    const char *geometry = ",l1d-sets=2,l1d-ways=2,l1i-sets=1,l1i-ways=1,"
                           "l2-sets=1,l2-ways=1";
    const uint64_t line0 = DATA + TCG_CACHE_LINE_SIZE;
    const uint64_t line1 = DATA + 3 * TCG_CACHE_LINE_SIZE;
    g_autofree char *file = NULL;
    g_autoptr(QDict) reply = NULL;
    g_autofree char *expected = NULL;
    const char *stats;
    QTestState *qts = start_guest(true, geometry);
    GuestCode code = { qts, CODE };
    int fd = g_file_open_tmp("tcg-cache-v1-migration-XXXXXX", &file, NULL);

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    enable_mmu_and_caches(&code, SCTLR_M | SCTLR_C);
    mov(&code, 20, NC_ALIAS + (MAILBOX - RAM_BASE));
    insn(&code, STR_X(31, 20, 0)); /* warm the mailbox translation */
    mov(&code, 21, line0);
    guest_pause(&code, 1);
    insn(&code, LDR_X(7, 21, 4 * TCG_CACHE_LINE_SIZE)); /* L1D set-1 conflict */
    guest_pause(&code, 2);
    insn(&code, 0xd50b7a35); /* dc cvac, x21 */
    guest_pause(&code, 3);
    insn(&code, ARM_LOOP);

    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    wait_mailbox(qts, MAILBOX, 1);
    migrate_cache(qts, file);
    qtest_quit(qts);
    make_cache_stream_v1(file);

    qts = restore_cache(geometry, file, NULL);
    reply = qtest_qmp_assert_success_ref(qts, "{'execute':'x-query-cache'}");
    stats = qdict_get_str(reply, "human-readable-text");
    /* The legacy retry flag causes post-load to subtract one instruction. */
    expected = g_strdup_printf("insns=%u injections=%u\n",
                               V1_INSNS - 1, V1_INJECTIONS);
    g_assert_true(g_str_has_prefix(stats, expected));
    for (size_t i = 0; i < ARRAY_SIZE(v1_banks); i++) {
        g_autofree char *bank = g_strdup_printf(
            "%s sets=%u ways=%u line-size=%d hits=%u misses=%u evictions=%u "
            "writebacks=%u flips=%u\n",
            v1_banks[i].name, v1_banks[i].sets, v1_banks[i].ways,
            TCG_CACHE_LINE_SIZE, v1_banks[i].hits, v1_banks[i].misses,
            v1_banks[i].evictions, v1_banks[i].writebacks, v1_banks[i].flips);

        g_assert_nonnull(strstr(stats, bank));
    }
    check_line(qts, line0, "l1d valid=1 dirty=1 has-seu=1 data=3512");
    check_line(qts, line1, "l1d valid=1 dirty=0 has-seu=0 data=0000");
    qtest_qmp_assert_success(qts, "{'execute':'cont'}");
    next_stage(qts, 2);
    check_line(qts, line1, "l1d valid=0");
    check_line(qts, line0, "l1d valid=1 dirty=1 has-seu=1 data=3512");
    g_assert_cmpuint(qtest_readq(qts, line0), ==, 0);
    next_stage(qts, 3);
    g_assert_cmpuint(qtest_readq(qts, line0), ==, WRITE_VALUE ^ 1);
    qtest_quit(qts);
    g_assert_cmpint(g_unlink(file), ==, 0);
}

int main(int argc, char **argv)
{
    static const ProfileGeometry d2000 = {
        ",cache-profile=d2000", 2 * MiB, 4 * MiB,
    };
    static const ProfileGeometry a53 = { ",l2-sets=0", 1 * MiB, 0 };
    static const ProfileGeometry d2000_no_l3 = {
        ",cache-profile=d2000,l3-sets=0,l3-ways=0", 2 * MiB, 0,
    };

    g_test_init(&argc, &argv, NULL);

    qtest_add_data_func("/tcg-cache/geometry/off", GUINT_TO_POINTER(1),
                        test_geometry);
    qtest_add_data_func("/tcg-cache/geometry/on", GUINT_TO_POINTER(2),
                        test_geometry);
    qtest_add_data_func("/tcg-cache/geometry/override", GUINT_TO_POINTER(4),
                        test_geometry);

    qtest_add_func("/tcg-cache/hierarchy", test_hierarchy);
    qtest_add_func("/tcg-cache/code-writeback", test_code_writeback);
    qtest_add_func("/tcg-cache/geometry/one-set", test_one_set);
    qtest_add_func("/tcg-cache/mmu-off-access-order",
                   test_mmu_off_access_order);
    qtest_add_data_func("/tcg-cache/mmio-retry/counter", GUINT_TO_POINTER(0),
                        test_mmio_retry);
    qtest_add_data_func("/tcg-cache/mmio-retry/trigger", GUINT_TO_POINTER(1),
                        test_mmio_retry);
    qtest_add_func("/tcg-cache/cache-maintenance-abort",
                   test_cache_maintenance_abort);

    qtest_add_data_func("/tcg-cache/profile/d2000", &d2000,
                        test_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/a53-zero-override", &a53,
                        test_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/d2000-no-l3", &d2000_no_l3,
                        test_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/disabled-seu-target",
                        "seu-target=l3",
                        test_invalid_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/partial-l3-a53", "l3-sets=16",
                        test_invalid_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/partial-l3-d2000",
                        "cache-profile=d2000,l3-sets=0",
                        test_invalid_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/max-l3-sets",
                        "cache-profile=d2000,l3-sets=18446744073709551615",
                        test_invalid_profile_geometry);
    qtest_add_data_func("/tcg-cache/profile/negative-l3-ways",
                        "cache-profile=d2000,l3-ways=-1",
                        test_invalid_profile_geometry);
    qtest_add_func("/tcg-cache/l3/maintenance", test_l3_maintenance);
    qtest_add_func("/tcg-cache/l3/migration", test_l3_migration);
    qtest_add_func("/tcg-cache/v1/migration", test_v1_cache_migration);

    return g_test_run();
}
