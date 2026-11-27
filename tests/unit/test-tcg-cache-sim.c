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
} CacheFixture;

static bool test_backing(CacheSim *sim, CacheLine *line, void *buf, bool write)
{
    CacheFixture *fixture = container_of(sim, CacheFixture, sim);
    void *ram = fixture->ram + line->paddr;

    assert(line->paddr < sizeof(fixture->ram));
    line->ram_addr = line->paddr;
    if (write) {
        memcpy(ram, buf, TCG_CACHE_LINE_SIZE);
    } else {
        memcpy(buf, ram, TCG_CACHE_LINE_SIZE);
    }
    return true;
}

static void cache_setup(CacheFixture *fixture, const void *unused)
{
    TCGCacheGeometry geometry[TCG_CACHE_LEVELS] = {
        [TCG_CACHE_L1D] = { 1, 1 },
        [TCG_CACHE_L1I] = { 1, 1 },
        [TCG_CACHE_L2] = { 1, 2 },
    };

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

    return g_test_run();
}
