/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* The bits set in a range of a bit array, and what a bit pool says of a range, against a count
 * made bit by bit: every range of arrays that end before, on and after the end of a word. */

#include "spdk/stdinc.h"

#include "spdk_internal/cunit.h"
#include "common/lib/test_env.c"

#include "util/bit_array.c"

static const uint32_t g_capacities[] = { 0, 1, 63, 64, 65, 128, 130 };

/* Every third bit, all, none, the ends of the words */
static bool
bit_is_set(uint32_t pattern, uint32_t bit)
{
	switch (pattern) {
	case 0:
		return bit % 3 == 0;
	case 1:
		return true;
	case 2:
		return false;
	default:
		return bit % 64 == 0 || bit % 64 == 63;
	}
}

static void
test_ranges(void)
{
	struct spdk_bit_array *ba;
	struct spdk_bit_pool *pool;
	uint32_t i, pattern, bits, bit, start, count, expected, first_clear;

	for (i = 0; i < 4 * SPDK_COUNTOF(g_capacities); i++) {
		bits = g_capacities[i / 4];
		pattern = i % 4;
		ba = spdk_bit_array_create(bits);
		SPDK_CU_ASSERT_FATAL(ba != NULL);
		for (bit = 0; bit < bits; bit++) {
			if (bit_is_set(pattern, bit)) {
				CU_ASSERT(spdk_bit_array_set(ba, bit) == 0);
			}
		}
		/* the pool takes the array */
		pool = spdk_bit_pool_create_from_array(ba);
		SPDK_CU_ASSERT_FATAL(pool != NULL);
		for (start = 0; start < bits + 2; start++) {
			for (count = 0, expected = 0; count < bits + 2; count++) {
				CU_ASSERT(spdk_bit_array_count_set_in_range(ba, start, count) == expected);
				CU_ASSERT(spdk_bit_pool_count_allocated_in_range(pool, start, count) ==
					  expected);
				bit = start + count;
				expected += bit < bits && bit_is_set(pattern, bit);
			}
			CU_ASSERT(spdk_bit_array_count_set_in_range(ba, start, UINT32_MAX) == expected);

			for (bit = start; bit < bits && bit_is_set(pattern, bit); bit++) {
			}
			first_clear = bit < bits ? bit : UINT32_MAX;
			CU_ASSERT(spdk_bit_pool_find_first_free_from(pool, start) == first_clear);
		}
		CU_ASSERT(spdk_bit_array_count_set_in_range(ba, UINT32_MAX, UINT32_MAX) == 0);
		spdk_bit_pool_free(&pool);
	}
}

int
main(int argc, char **argv)
{
	CU_pSuite suite;
	unsigned int num_failures;

	CU_initialize_registry();
	suite = CU_add_suite("bit_array_ranges", NULL, NULL);
	CU_ADD_TEST(suite, test_ranges);

	num_failures = spdk_ut_run_tests(argc, argv, NULL);
	CU_cleanup_registry();
	return num_failures;
}
