/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
typedef uint32_t u32;
typedef uint64_t u64;
#define ANE_CMD_GRAN 16
#include "../ane_submit.h"

int main(void)
{
	assert(!ane_can_reuse_domain(0, 0));
	assert(!ane_can_reuse_domain(0, 17));
	assert(!ane_can_reuse_domain(17, 0));
	assert(!ane_can_reuse_domain(17, 18));
	assert(ane_can_reuse_domain(17, 17));
	assert(!ane_check_sizes(1, 504, 504, 32768, 16384));
	assert(!ane_check_sizes(1, 628, 628, 16384, 16384));
	assert(!ane_check_sizes(4, 504, 2304, 16384, 16384));
	assert(!ane_check_sizes(2, 628, 1144, 16384, 16384));
	assert(ane_check_sizes(0, 504, 504, 32768, 16384));
	assert(ane_check_sizes(1, 503, 504, 32768, 16384));
	assert(ane_check_sizes(2, 504, 543, 32768, 16384));
	assert(ane_check_sizes(1, 504, 504, 32768, 503));
	assert(ane_check_sizes(1, 504, 504, 512, 512));
	assert(ane_check_sizes(65536, 504, 1ULL << 28, 1ULL << 29, 512));
	assert(ane_check_sizes(1, 0x40004, 0x40004, 1ULL << 20, 1ULL << 20));
	assert(ane_check_sizes(1, 504, UINT64_MAX, UINT64_MAX, 512));
	puts("H13 submission envelope: PASS");
}
