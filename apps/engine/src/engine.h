/*
 * sp-1ral engine: shared between main.c (hardware, storage, loop) and lmod.c (Lua).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef ENGINE_H_
#define ENGINE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <zephyr/toolchain.h>
#include <zephyr/sys/util.h>

/* .sprlmod header (docs/CONTRACTS.md §9), little-endian. */
#define MOD_MAGIC   "SPRLMOD1"
#define MOD_API     1
#define MOD_MAX     32768u /* whole file, header included */
#define PERM_LED    BIT(0)
#define PERM_INPUT  BIT(1)
#define PERM_FADER  BIT(2)
#define PERM_STORE  BIT(3)
#define PERM_ALL    0xFu

struct sprl_mod_hdr {
	char magic[8];
	uint16_t api;
	uint16_t hdr_size;
	uint16_t perms;
	uint8_t icon;
	uint8_t reserved;
	uint32_t manifest_len;
	uint32_t body_len;
	uint8_t sha256[32];
	char name[32];
	uint32_t body_crc;
	uint32_t hdr_crc;
} __packed;

#define ENGINE_LEDS 8 /* index = icon bit: Track1..4, Play1..4 */
#define ENGINE_KEYS 6
extern const char *const engine_key_name[ENGINE_KEYS + 1]; /* NULL-terminated */

/* main.c, for the mod API */
void engine_led(int i, float duty, uint32_t ms);
float engine_fader(int i); /* 0..1, or < 0 on a read error */

/* Mod key-value store (sim only, CONTRACTS §9): 15 entries, key <= 11 bytes, value an
 * integer or a string <= 18 bytes. get: 0 = int, 1 = string, -ENOENT, -ENOTSUP.
 */
#define KV_KEY 12
#define KV_STR 18
int engine_store_get(const char *key, int32_t *i, char *s, size_t *len);
int engine_store_put(const char *key, int type, int32_t i, const char *s, size_t len);

/* lmod.c */
void *mod_prepare(size_t n);       /* fresh heap; a static MOD_MAX buffer for the file */
int mod_start(void *file);         /* file = checked header + body; runs main.lua */
void mod_begin_tick(void);         /* new per-tick instruction + pattern budget */
int mod_input(int key, bool down);
int mod_timers(int64_t now);
void mod_stop(void);
const char *mod_error(void);
size_t mod_heap_peak(void);

#endif /* ENGINE_H_ */
