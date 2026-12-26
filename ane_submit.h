/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Adapted from Apple-Neural-Engine ab7226d, silicon/guard/submit.h. */
#ifndef ANE_SUBMIT_H
#define ANE_SUBMIT_H

/* A zero owner means a strict job or an uncertain mapping set. */
static inline int ane_can_reuse_domain(u64 mapped_client, u64 client)
{
	return client && mapped_client == client;
}

/* TQ_SIZE1 encodes the first descriptor in words minus one. TM_INFO
 * reserves the low 16 bits for the count. Subsequent descriptors can
 * differ in size, but each needs at least the ten-word H13 header.
 * This checks the envelope only, not the instructions or NextPtr chain.
 */
static inline int ane_check_sizes(u32 count, u32 first, u64 task,
				  u64 command, u64 bootstrap)
{
	if (!count || count > 0xffff || first < 40 || first > 0x40000 ||
	    (first & 3) || first > bootstrap || task > 0xffffffffULL ||
	    first + (u64)(count - 1) * 40 > task ||
	    ((task + ANE_CMD_GRAN - 1) & ~(u64)(ANE_CMD_GRAN - 1)) >= command)
		return -EINVAL;
	return 0;
}
#endif
