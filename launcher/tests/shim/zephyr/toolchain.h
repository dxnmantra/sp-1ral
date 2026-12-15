/* Host shim: the two Zephyr macros sprl/abi.h needs. SPDX-License-Identifier: Apache-2.0 */
#pragma once
#define __packed __attribute__((packed))
#define BUILD_ASSERT(cond, ...) _Static_assert(cond, #cond)
