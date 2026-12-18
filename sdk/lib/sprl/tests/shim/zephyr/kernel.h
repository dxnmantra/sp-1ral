/* Host shim: what store.c takes from <zephyr/kernel.h> (test_store.c implements
 * k_uptime_get). SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdint.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
int64_t k_uptime_get(void);
