/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Unit tests for the experimental TCG cache hierarchy.
 */
#include "qemu/osdep.h"

#define TCG_CACHE_TEST
#define TCG_CACHE_UNIT_TEST
#include "../../accel/tcg/cache-sim.c"

typedef struct CacheFixture {
    CacheSim sim;
    uint8_t ram[4 * TCG_CACHE_LINE_SIZE];
    bool fail_write;
} CacheFixture;

static bool test_backing(CacheSim *sim, CacheLine *line, void *buf, bool write)
{
    CacheFixture *fixture = container_of(sim, CacheFixture, sim);
    void *ram = fixture->ram + line->paddr;

    assert(line->paddr < sizeof(fixture->ram));
    line->ram_addr = line->paddr;
    if (write) {
        if (fixture->fail_write) {
            return false;
        }
        memcpy(ram, buf, TCG_CACHE_LINE_SIZE);
    } else {
        memcpy(buf, ram, TCG_CACHE_LINE_SIZE);
    }
    return true;
}

static void cache_setup(CacheFixture *fixture, const void *l3)
{
    TCGCacheGeometry geometry[TCG_CACHE_LEVELS] = {
        [TCG_CACHE_L1D] = { 1, 1 },
        [TCG_CACHE_L1I] = { 1, 1 },
        [TCG_CACHE_L2] = { 1, 2 },
    };

    if (l3) {
        geometry[TCG_CACHE_L3] = (TCGCacheGeometry){ 1, 2 };
    }
    fixture->sim.backing = test_backing;
    cache_allocate(&fixture->sim, geometry);
}

static void cache_teardown(CacheFixture *fixture, const void *unused)
{
    for (size_t i = 0; i < TCG_CACHE_LEVELS; i++) {
        g_free(fixture->sim.banks[i].lines);
    }
    g_array_unref(fixture->sim.pending);
}

static uint8_t read_byte(CacheSim *sim, TCGCacheLevel level, hwaddr addr)
{
    uint8_t value;

    g_assert_true(cache_transfer(sim, addr, 0, level, &value, 1, false, true));
    return value;
}

static void test_writeback(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    uint8_t val = 0x35;

    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L1D, &val, 1,
                                 true, true));
    g_assert_cmpuint(fixture->ram[0], ==, 0);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L2, 0), ==, 0);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1D, TCG_CACHE_LINE_SIZE), ==, 0);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L2, 0), ==, val);
    g_assert_cmpuint(fixture->ram[0], ==, 0);
    read_byte(sim, TCG_CACHE_L2, TCG_CACHE_LINE_SIZE);
    read_byte(sim, TCG_CACHE_L2, 2 * TCG_CACHE_LINE_SIZE);
    g_assert_cmpuint(fixture->ram[0], ==, val);
}

static void test_clean_flip(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheBank *bank = &sim->banks[TCG_CACHE_L1D];
    CacheLine *line = cache_get(sim, TCG_CACHE_L1D, 0, 0, true);

    cache_flip_line(sim, TCG_CACHE_L1D, line, 0, 0);
    g_assert_false(line->dirty);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1D, 0), ==, 1);
    read_byte(sim, TCG_CACHE_L1D, TCG_CACHE_LINE_SIZE);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1D, 0), ==, 0);
    g_assert_cmpuint(fixture->ram[0], ==, 0);
    g_assert_cmpuint(bank->writebacks, ==, 0);
}

static void test_split_fetch(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheLine *line = cache_get(sim, TCG_CACHE_L1I, 0, 0, true);
    uint64_t generation = line->code_gen;
    uint8_t val = 6;

    cache_flip_line(sim, TCG_CACHE_L1I, line, 0, 2);
    g_assert_cmpuint(line->code_gen, >, generation);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1I, 0), ==, 4);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1D, 0), ==, 0);
    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L1D, &val, 1,
                                 true, true));
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1I, 0), ==, 4);
    read_byte(sim, TCG_CACHE_L1I, TCG_CACHE_LINE_SIZE);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1I, 0), ==, 0);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L1D, 0), ==, val);
    g_assert_cmpuint(sim->pending->len, ==, 2);
}

static void test_cross_line(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    hwaddr addr = TCG_CACHE_LINE_SIZE - 1;
    uint8_t expected[] = { 0x12, 0x34 };
    uint8_t found[sizeof(expected)];

    g_assert_true(cache_transfer(sim, addr, 0, TCG_CACHE_L1D, expected,
                                 sizeof(expected), true, true));
    g_assert_true(cache_transfer(sim, addr, 0, TCG_CACHE_L1D, found,
                                 sizeof(found), false, false));
    /* The first byte was evicted to L2. The second is still in L1D. */
    g_assert_cmpmem(found, sizeof(found), expected, sizeof(expected));
    g_assert_cmpuint(fixture->ram[addr], ==, 0);
    g_assert_cmpuint(fixture->ram[addr + 1], ==, 0);
}

static void test_l3_writeback(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheBank *l2 = &sim->banks[TCG_CACHE_L2];
    CacheBank *l3 = &sim->banks[TCG_CACHE_L3];
    CacheLine *line;
    uint8_t value = 0x35;

    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L1D, &value, 1,
                                 true, true));
    line = cache_find(&sim->banks[TCG_CACHE_L1D], 0, 0);
    g_assert_true(cache_maintain_line(sim, TCG_CACHE_L1D, line, true, true));
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L2, 0), ==, value);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L3, 0), ==, 0);
    line = cache_find(l2, 0, 0);
    cache_clean(sim, TCG_CACHE_L2, line);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L3, 0), ==, value);
    g_assert_cmpuint(fixture->ram[0], ==, 0);

    read_byte(sim, TCG_CACHE_L3, TCG_CACHE_LINE_SIZE);
    read_byte(sim, TCG_CACHE_L3, 2 * TCG_CACHE_LINE_SIZE);
    g_assert_null(cache_find(l3, 0, 0));
    g_assert_nonnull(cache_find(l2, 0, 0));
    g_assert_cmpuint(fixture->ram[0], ==, value);

    line = cache_get(sim, TCG_CACHE_L3, 0, 0, true);
    cache_flip_line(sim, TCG_CACHE_L3, line, 0, 0);
    g_assert_false(line->dirty);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L3, 0), ==, value ^ 1);
    read_byte(sim, TCG_CACHE_L3, TCG_CACHE_LINE_SIZE);
    read_byte(sim, TCG_CACHE_L3, 2 * TCG_CACHE_LINE_SIZE);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L3, 0), ==, value);
    g_assert_cmpuint(l3->writebacks, ==, 1);
}

static void test_l3_flush_failure(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheBank *l3 = &sim->banks[TCG_CACHE_L3];
    uint8_t value[] = { 0x12, 0x34 };
    uint8_t initial[TCG_CACHE_LINE_SIZE] = { 0 };
    CacheLine *line;

    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L3, value, sizeof(value),
                                 true, true));
    read_byte(sim, TCG_CACHE_L3, TCG_CACHE_LINE_SIZE);

    fixture->fail_write = true;
    g_assert_false(cache_maintain_all(sim, TCG_CACHE_L3, true, true));
    line = cache_find(l3, 0, 0);
    g_assert_nonnull(line);
    g_assert_true(line->dirty);
    g_assert_cmpmem(line->data, sizeof(value), value, sizeof(value));
    g_assert_cmpmem(fixture->ram, sizeof(initial), initial, sizeof(initial));
    g_assert_null(cache_find(l3, TCG_CACHE_LINE_SIZE, 0));

    fixture->fail_write = false;
    g_assert_true(cache_maintain_all(sim, TCG_CACHE_L3, true, true));
    g_assert_null(cache_find(l3, 0, 0));
    g_assert_cmpmem(fixture->ram, sizeof(value), value, sizeof(value));
}

typedef enum InclusiveOperation {
    INCLUSIVE_EVICT = 1,
    INCLUSIVE_ISW,
    INCLUSIVE_CISW,
} InclusiveOperation;

static void test_l2_inclusive(CacheFixture *fixture, const void *opaque)
{
    InclusiveOperation op = GPOINTER_TO_UINT(opaque);
    CacheSim *sim = &fixture->sim;
    CacheBank *l1d = &sim->banks[TCG_CACHE_L1D];
    CacheBank *l2 = &sim->banks[TCG_CACHE_L2];
    CacheBank *l3 = &sim->banks[TCG_CACHE_L3];
    CacheLine *parent;
    uint8_t value = 0x35;

    sim->l2_inclusive_l1d = true;
    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L1D, &value, 1,
                                 true, true));
    cache_flip_line(sim, TCG_CACHE_L1D, cache_find(l1d, 0, 0), 0, 0);
    parent = cache_find(l2, 0, 0);

    /* A parent tagged with a different address space cannot own the child. */
    g_assert_true(cache_maintain_line(sim, TCG_CACHE_L2,
                                    cache_get(sim, TCG_CACHE_L2, 0, 1, true),
                                    false, true));
    g_assert_nonnull(cache_find(l1d, 0, 0));

    if (op == INCLUSIVE_EVICT) {
        read_byte(sim, TCG_CACHE_L2, TCG_CACHE_LINE_SIZE);
        read_byte(sim, TCG_CACHE_L2, 2 * TCG_CACHE_LINE_SIZE);
    } else {
        g_assert_true(cache_maintain_line(sim, TCG_CACHE_L2, parent,
                                         op == INCLUSIVE_CISW, true));
    }
    g_assert_null(cache_find(l1d, 0, 0));
    g_assert_null(cache_find(l2, 0, 0));
    if (op == INCLUSIVE_ISW) {
        g_assert_cmpuint(l1d->writebacks, ==, 0);
        g_assert_cmpuint(read_byte(sim, TCG_CACHE_L3, 0), ==, 0);
        return;
    }
    g_assert_cmpuint(l1d->writebacks, ==, 1);
    g_assert_cmpuint(read_byte(sim, TCG_CACHE_L3, 0), ==, value ^ 1);
    parent = cache_find(l3, 0, 0);
    g_assert_true(parent->has_seu);
    g_assert_true(parent->dirty);
    cache_clean(sim, TCG_CACHE_L3, parent);
    g_assert_cmpuint(fixture->ram[0], ==, value ^ 1);
}

static void test_l2_writeback_failure(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheBank *l1d = &sim->banks[TCG_CACHE_L1D];
    CacheBank *l2 = &sim->banks[TCG_CACHE_L2];
    CacheLine *child;
    CacheLine *parent;
    uint8_t value = 0x35;

    sim->l2_inclusive_l1d = true;
    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L1D, &value, 1,
                                 true, true));
    child = cache_find(l1d, 0, 0);
    cache_flip_line(sim, TCG_CACHE_L1D, child, 0, 0);
    parent = cache_find(l2, 0, 0);
    read_byte(sim, TCG_CACHE_L2, TCG_CACHE_LINE_SIZE);

    fixture->fail_write = true;
    g_assert_null(cache_get(sim, TCG_CACHE_L2, 2 * TCG_CACHE_LINE_SIZE,
                            0, true));
    g_assert_false(cache_maintain_line(sim, TCG_CACHE_L2, parent, true, true));
    g_assert_true(parent->valid && parent->dirty);
    g_assert_true(child->valid && child->dirty && child->has_seu);
    g_assert_cmpuint(child->data[0], ==, value ^ 1);
    g_assert_cmpuint(l1d->writebacks, ==, 0);
    g_assert_cmpuint(fixture->ram[0], ==, 0);

    fixture->fail_write = false;
    g_assert_true(cache_maintain_line(sim, TCG_CACHE_L2, parent, true, true));
    g_assert_false(parent->valid);
    g_assert_false(child->valid);
    g_assert_cmpuint(l1d->writebacks, ==, 1);
    g_assert_cmpuint(fixture->ram[0], ==, value ^ 1);
}

static void test_l2_prng(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheBank *l2 = &sim->banks[TCG_CACHE_L2];
    const unsigned victims[] = { 0, 1, 0, 1, 1, 0 };

    sim->l2_pseudo_random = true;
    for (unsigned run = 0; run < 2; run++) {
        for (unsigned way = 0; way < l2->geometry.ways; way++) {
            CacheLine *line = cache_get(sim, TCG_CACHE_L2,
                                        way * TCG_CACHE_LINE_SIZE, 0, true);

            g_assert_true(line == &l2->lines[way]);
            g_assert_cmphex(sim->prng_state, ==, TCG_CACHE_PRNG_SEED);
        }
        for (unsigned i = 0; i < ARRAY_SIZE(victims); i++) {
            hwaddr addr = (i + 2) % 4 * TCG_CACHE_LINE_SIZE;
            CacheLine *line;

            /*
             * Use a different address space each time to force a miss
             * even when revisiting the same physical address.
             */
            line = cache_get(sim, TCG_CACHE_L2, addr, i + 1, true);
            g_assert_true(line == &l2->lines[victims[i]]);
        }
        cache_reset_banks(sim);
    }
}

static void test_l3_ptw_and_fetch(CacheFixture *fixture, const void *unused)
{
    CacheSim *sim = &fixture->sim;
    CacheBank *l1d = &sim->banks[TCG_CACHE_L1D];
    CacheBank *l2 = &sim->banks[TCG_CACHE_L2];
    CacheLine *line = cache_get(sim, TCG_CACHE_L3, 0, 0, true);
    uint8_t value;

    cache_flip_line(sim, TCG_CACHE_L3, line, 0, 0);
    g_assert_true(cache_transfer(sim, 0, 0, TCG_CACHE_L1D, &value, 1,
                                 false, false));
    g_assert_cmpuint(value, ==, 1);
    value = 9;
    g_assert_true(cache_transfer(sim, 1, 0, TCG_CACHE_L1D, &value, 1,
                                 true, false));
    g_assert_cmpuint(line->data[1], ==, value);
    g_assert_true(line->dirty);
    g_assert_null(cache_find(l1d, 0, 0));
    g_assert_null(cache_find(l2, 0, 0));

    line = cache_get(sim, TCG_CACHE_L1I, 0, 0, true);
    g_assert_true(line->has_seu);
    g_assert_cmpuint(line->data[0], ==, 1);
    g_assert_cmpuint(line->data[1], ==, value);
    g_assert_true(cache_find(l2, 0, 0)->has_seu);
    g_assert_cmpuint(fixture->ram[1], ==, 0);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    g_test_add("/tcg-cache/writeback", CacheFixture, NULL,
               cache_setup, test_writeback, cache_teardown);
    g_test_add("/tcg-cache/clean-flip", CacheFixture, NULL,
               cache_setup, test_clean_flip, cache_teardown);
    g_test_add("/tcg-cache/split-fetch", CacheFixture, NULL,
               cache_setup, test_split_fetch, cache_teardown);

    g_test_add("/tcg-cache/cross-line", CacheFixture, NULL,
               cache_setup, test_cross_line, cache_teardown);

    g_test_add("/tcg-cache/l3/writeback", CacheFixture, GINT_TO_POINTER(1),
               cache_setup, test_l3_writeback, cache_teardown);
    g_test_add("/tcg-cache/l3/flush-failure", CacheFixture, GINT_TO_POINTER(1),
               cache_setup, test_l3_flush_failure, cache_teardown);
    g_test_add("/tcg-cache/l2/inclusive/evict", CacheFixture,
               GUINT_TO_POINTER(INCLUSIVE_EVICT),
               cache_setup, test_l2_inclusive, cache_teardown);
    g_test_add("/tcg-cache/l2/inclusive/isw", CacheFixture,
               GUINT_TO_POINTER(INCLUSIVE_ISW),
               cache_setup, test_l2_inclusive, cache_teardown);
    g_test_add("/tcg-cache/l2/inclusive/cisw", CacheFixture,
               GUINT_TO_POINTER(INCLUSIVE_CISW),
               cache_setup, test_l2_inclusive, cache_teardown);
    g_test_add("/tcg-cache/l2/inclusive/writeback-failure", CacheFixture, NULL,
               cache_setup, test_l2_writeback_failure, cache_teardown);
    g_test_add("/tcg-cache/l2/prng", CacheFixture, NULL,
               cache_setup, test_l2_prng, cache_teardown);
    g_test_add("/tcg-cache/l3/ptw-and-fetch", CacheFixture, GINT_TO_POINTER(1),
               cache_setup, test_l3_ptw_and_fetch, cache_teardown);

    return g_test_run();
}
