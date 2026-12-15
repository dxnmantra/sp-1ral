/*
 * Handoff block, CONTRACTS.md §2. Fixed RAM address, not linked by anyone.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_HANDOFF_H_
#define SPRL_HANDOFF_H_

#include <stdbool.h>
#include <stdint.h>
#include <sprl/abi.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SPRL_HANDOFF ((volatile struct sprl_handoff *)SPRL_HANDOFF_ADDR)

/* crc32_ieee over bytes [0, 60). */
uint32_t sprl_handoff_crc(const struct sprl_handoff *h);

/* Magic, abi, size and crc all match. */
bool sprl_handoff_valid(const struct sprl_handoff *h);

/* Copy the block out. Invalid block -> *out is a fresh empty block, returns false. */
bool sprl_handoff_read(struct sprl_handoff *out);

/* Set magic/abi/size, fix the crc, copy into RAM. */
void sprl_handoff_write(struct sprl_handoff *in);

/* GPREGRET2: primary request channel (D-006). GPREGRET is never touched (D-003). */
uint8_t sprl_gpregret2_get(void);
void sprl_gpregret2_set(uint8_t val);

#ifdef __cplusplus
}
#endif

#endif /* SPRL_HANDOFF_H_ */
