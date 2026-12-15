/*
 * sp-1ral engine, Lua side: the sandbox (SDK-PLAN P6, review DP-03/DP-04) and the mod API
 * (docs/CONTRACTS.md §9). Mods are trusted content: these limits bound CPU per tick,
 * memory and the library surface, but the VM shares the address space with the safety kit
 * (no MPU/userspace isolation yet), so a VM bug can still reach anything.
 *
 * Limits: text chunks only; whitelisted globals; no __gc finalizers (they run with hooks
 * off); a per-tick budget of TICK_BUDGET units, spent by VM instructions (count hook), by
 * pattern-match steps (patched lstrlib match(), charged by remaining subject x pattern) and
 * by find/load input sizes, plus a TICK_DEADLINE_MS wall-clock deadline checked at the same
 * points (on the device; native_sim time stands still while code runs). An overrun is
 * sticky: pcall/xpcall rethrow it, xpcall's handler is skipped, and the hook fires on every
 * instruction, so a mod cannot catch it and go on. HEAP_BYTES of heap; size caps on
 * string.rep, table.concat, table.move and the pattern functions. What a C library loop can
 * still do without running a VM instruction or match step (e.g. table.insert on a table
 * whose __len says 2^31) is stopped by the watchdog: the engine feeds it only from its loop.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_heap.h>
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
#include "engine.h"

LOG_MODULE_DECLARE(engine);

#define HEAP_BYTES   (64 * 1024) /* hard cap: the Lua allocator has nothing else */
#define TICK_BUDGET  5000        /* units per tick: 1 = one VM instruction (estimate, D-040) */
#define TICK_DEADLINE_MS 50      /* wall clock per tick, device backstop (W2-03) */
#define HOOK_STEP    250
#define MATCH_COST_DIV 64        /* match step: 1 + remaining subject x pattern / 64 units */
#define FIND_COST_DIV  64        /* find/match/gmatch/gsub call: subject x pattern / 64 */
#define LOAD_COST_DIV  16        /* load(): source bytes / 16 */
#define STR_MAX      8192        /* string.rep / table.concat result */
#define PAT_SUBJ_MAX 4096        /* find/match/gmatch/gsub subject */
#define PAT_MAX      256         /* ... and pattern */
#define ELEM_MAX     4096        /* table.concat / table.move range */
#define TIMERS       16
#define FILE_NAME_MAX 32

static lua_State *L;
static struct sys_heap heap;
static uint8_t heap_mem[HEAP_BYTES] __aligned(8);
static uint8_t file_buf[MOD_MAX] __aligned(4); /* outside the heap: a full-size mod fits */
static size_t used, peak;
static int32_t budget;
static uint32_t deadline; /* k_cycle_get_32() */
static bool killed;
static char err[160];
static struct {
	int ref; /* LUA_NOREF = free */
	int64_t due;
	uint32_t period; /* 0 = once */
	uint16_t gen;    /* id = index + 1 + TIMERS * gen: a stale id never hits a reused slot */
} timers[TIMERS];
static int key_ref[ENGINE_KEYS];

/* String-hash seed and table.sort pivot randomness (patched luaconf.h). */
unsigned int sprl_lua_seed(void)
{
	return k_cycle_get_32();
}

/* ---- allocator (hard cap = the heap) ---- */

static void *l_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
	size_t old = ptr ? osize : 0; /* ptr NULL: osize is a type tag */
	void *p;

	ARG_UNUSED(ud);
	if (nsize == 0) {
		sys_heap_free(&heap, ptr);
		used -= old;
		return NULL;
	}
	p = sys_heap_realloc(&heap, ptr, nsize); /* shrinking never fails (in place) */
	if (p) {
		used = used - old + nsize;
		peak = MAX(peak, used);
	}
	return p;
}

/* ---- budgets ---- */

static void hook(lua_State *l, lua_Debug *ar);

static int stop_vm(lua_State *l, const char *why)
{
	if (!killed) {
		snprintf(err, sizeof(err), "%s", why);
	}
	killed = true;
	lua_sethook(l, hook, LUA_MASKCOUNT, 1);
	return luaL_error(l, "%s", why);
}

/* Spend n budget units; stop the VM on overrun or past the tick's deadline. */
static void spend(lua_State *l, uint64_t n, const char *what)
{
	budget -= (int32_t)MIN(n, (uint64_t)INT32_MAX);
	if (killed || budget <= 0) {
		stop_vm(l, what);
	}
	if ((int32_t)(k_cycle_get_32() - deadline) > 0) {
		stop_vm(l, "tick time exceeded");
	}
}

static void hook(lua_State *l, lua_Debug *ar)
{
	ARG_UNUSED(ar);
	spend(l, HOOK_STEP, "instruction budget exceeded");
}

/* Called by the patched lstrlib.c match() on every step (apps/engine/CMakeLists.txt) with
 * the remaining subject and pattern lengths: one step can scan the rest of the subject
 * against a character class as long as the rest of the pattern.
 */
void sprl_lua_match_step(lua_State *l, size_t ls, size_t lp)
{
	spend(l, 1 + (uint64_t)ls * lp / MATCH_COST_DIV, "pattern budget exceeded");
}

void mod_begin_tick(void)
{
	budget = TICK_BUDGET;
	deadline = k_cycle_get_32() + k_ms_to_cyc_ceil32(TICK_DEADLINE_MS);
	if (L && !killed) {
		lua_sethook(L, hook, LUA_MASKCOUNT, HOOK_STEP); /* also resets the count */
	}
}

/* ---- sandboxed base functions ---- */

static int l_pcall(lua_State *l)
{
	int st;

	luaL_checkany(l, 1);
	st = lua_pcall(l, lua_gettop(l) - 1, LUA_MULTRET, 0);
	if (killed) {
		return lua_error(l); /* budget overruns are not catchable */
	}
	luaL_checkstack(l, 1, NULL);
	lua_pushboolean(l, st == LUA_OK);
	lua_insert(l, 1);
	return lua_gettop(l);
}

/* xpcall's handler: the mod's handler (upvalue 1), unless the VM was stopped. A budget
 * error is raised inside the hook, where hooks are off, so the mod's handler would run
 * unbudgeted (W2-01): skip it and pass the message on.
 */
static int xpcall_msgh(lua_State *l)
{
	if (killed) {
		return 1;
	}
	lua_pushvalue(l, lua_upvalueindex(1));
	lua_insert(l, 1);
	lua_call(l, lua_gettop(l) - 1, 1);
	return 1;
}

static int l_xpcall(lua_State *l)
{
	int n = lua_gettop(l), st;

	luaL_checktype(l, 2, LUA_TFUNCTION);
	lua_pushvalue(l, 2);
	lua_pushcclosure(l, xpcall_msgh, 1);
	lua_replace(l, 2);
	lua_pushvalue(l, 1); /* f, msgh, ..., f -> msgh, f, ... */
	lua_copy(l, 2, 1);
	lua_replace(l, 2);
	st = lua_pcall(l, n - 2, LUA_MULTRET, 1);
	if (killed) {
		return lua_error(l);
	}
	lua_pushboolean(l, st == LUA_OK);
	lua_replace(l, 1);
	return lua_gettop(l);
}

/* load(text [, name [, mode [, env]]]): strings only, text only (mode is ignored). */
static int l_load(lua_State *l)
{
	size_t n;
	const char *s = luaL_checklstring(l, 1, &n);
	const char *name = luaL_optstring(l, 2, "=(load)");

	spend(l, n / LOAD_COST_DIV, "instruction budget exceeded"); /* the parser is unmetered */
	if (n && s[0] == LUA_SIGNATURE[0]) {
		luaL_pushfail(l);
		lua_pushliteral(l, "binary chunks are refused");
		return 2;
	}
	if (luaL_loadbufferx(l, s, n, name, "t") != LUA_OK) {
		luaL_pushfail(l);
		lua_insert(l, -2);
		return 2;
	}
	if (!lua_isnone(l, 4)) {
		lua_pushvalue(l, 4);
		if (!lua_setupvalue(l, -2, 1)) {
			lua_pop(l, 1);
		}
	}
	return 1;
}

/* setmetatable without finalizers: a __gc runs with hooks off, i.e. unbudgeted (W2-02).
 * Lua marks an object for finalization only if its metatable has a __gc field (any value)
 * at setmetatable time, so refusing the key here is enough.
 */
static int l_setmetatable(lua_State *l)
{
	lua_settop(l, 2);
	lua_pushliteral(l, "__gc");
	if (lua_type(l, 2) == LUA_TTABLE && lua_rawget(l, 2) != LUA_TNIL) {
		return luaL_error(l, "setmetatable: __gc is not allowed");
	}
	lua_settop(l, 2);
	lua_pushvalue(l, lua_upvalueindex(1));
	lua_insert(l, 1);
	lua_call(l, 2, 1);
	return 1;
}

static int l_collectgarbage(lua_State *l)
{
	luaL_argcheck(l, !strcmp(luaL_optstring(l, 1, "collect"), "count"), 1,
		      "only \"count\" is allowed");
	lua_pushnumber(l, (lua_Number)lua_gc(l, LUA_GCCOUNT) +
				  (lua_Number)lua_gc(l, LUA_GCCOUNTB) / 1024);
	return 1;
}

static int l_log(lua_State *l)
{
	luaL_Buffer b;
	int n = lua_gettop(l);

	luaL_buffinit(l, &b);
	for (int i = 1; i <= n; i++) {
		luaL_tolstring(l, i, NULL);
		luaL_addvalue(&b);
		if (i < n) {
			luaL_addchar(&b, ' ');
		}
	}
	luaL_pushresult(&b);
	LOG_INF("mod: %.120s", lua_tostring(l, -1));
	return 0;
}

/* ---- capped library functions: upvalue 1 = the original ---- */

static int call_orig(lua_State *l)
{
	int n = lua_gettop(l);

	lua_pushvalue(l, lua_upvalueindex(1));
	lua_insert(l, 1);
	lua_call(l, n, LUA_MULTRET);
	return lua_gettop(l);
}

static int rep_cap(lua_State *l)
{
	size_t ls, lsep;
	lua_Integer n;

	luaL_checklstring(l, 1, &ls);
	n = luaL_checkinteger(l, 2);
	luaL_optlstring(l, 3, "", &lsep);
	if (n > 0 && (uint64_t)ls * (uint64_t)n + (uint64_t)lsep * (uint64_t)(n - 1) > STR_MAX) {
		return luaL_error(l, "string.rep: result over %d bytes", STR_MAX);
	}
	return call_orig(l);
}

static int pat_cap(lua_State *l)
{
	size_t ls, lp;

	luaL_checklstring(l, 1, &ls);
	luaL_checklstring(l, 2, &lp);
	if (ls > PAT_SUBJ_MAX || lp > PAT_MAX) {
		return luaL_error(l, "subject over %d or pattern over %d bytes", PAT_SUBJ_MAX,
				  PAT_MAX);
	}
	spend(l, (uint64_t)ls * lp / FIND_COST_DIV, "pattern budget exceeded"); /* plain find */
	return call_orig(l);
}

static int concat_cap(lua_State *l)
{
	size_t lsep, total = 0;
	lua_Integer i, j;
	int64_t n;

	luaL_checktype(l, 1, LUA_TTABLE);
	luaL_optlstring(l, 2, "", &lsep);
	i = luaL_optinteger(l, 3, 1);
	j = lua_isnoneornil(l, 4) ? luaL_len(l, 1) : luaL_checkinteger(l, 4);
	n = (int64_t)j - i + 1;
	if (n > ELEM_MAX) {
		return luaL_error(l, "table.concat: over %d elements", ELEM_MAX);
	}
	for (int64_t k = 0; k < n; k++) {
		size_t len = 16; /* a number's text */

		if (lua_geti(l, 1, (lua_Integer)(i + k)) == LUA_TSTRING) {
			lua_tolstring(l, -1, &len);
		}
		lua_pop(l, 1);
		total += len + lsep;
		if (total > STR_MAX) {
			return luaL_error(l, "table.concat: result over %d bytes", STR_MAX);
		}
	}
	return call_orig(l);
}

static int move_cap(lua_State *l)
{
	lua_Integer f = luaL_checkinteger(l, 2), e = luaL_checkinteger(l, 3);

	if ((int64_t)e - f + 1 > ELEM_MAX) {
		return luaL_error(l, "table.move: over %d elements", ELEM_MAX);
	}
	return call_orig(l);
}

/* ---- mod API ---- */

static int led_arg(lua_State *l)
{
	lua_Integer i = luaL_checkinteger(l, 1);

	luaL_argcheck(l, i >= 1 && i <= ENGINE_LEDS, 1, "LED 1..8");
	return (int)i - 1;
}

static int l_led_set(lua_State *l)
{
	int i = led_arg(l);

	engine_led(i, (float)luaL_checknumber(l, 2), 0);
	return 0;
}

static int l_led_fade(lua_State *l)
{
	int i = led_arg(l);
	float duty = (float)luaL_checknumber(l, 2);
	lua_Integer ms = luaL_checkinteger(l, 3);

	luaL_argcheck(l, ms >= 0 && ms <= 60000, 3, "0..60000 ms");
	engine_led(i, duty, (uint32_t)ms);
	return 0;
}

static int l_input_on(lua_State *l)
{
	int k = luaL_checkoption(l, 1, NULL, engine_key_name);

	if (!lua_isnil(l, 2)) {
		luaL_checktype(l, 2, LUA_TFUNCTION);
	}
	lua_settop(l, 2);
	luaL_unref(l, LUA_REGISTRYINDEX, key_ref[k]);
	key_ref[k] = luaL_ref(l, LUA_REGISTRYINDEX); /* nil: LUA_REFNIL */
	return 0;
}

static int add_timer(lua_State *l, bool every)
{
	lua_Integer ms = luaL_checkinteger(l, 1);

	luaL_argcheck(l, ms >= 1 && ms <= 86400000, 1, "1..86400000 ms");
	luaL_checktype(l, 2, LUA_TFUNCTION);
	lua_settop(l, 2);
	for (int i = 0; i < TIMERS; i++) {
		if (timers[i].ref == LUA_NOREF) {
			timers[i].ref = luaL_ref(l, LUA_REGISTRYINDEX);
			timers[i].due = k_uptime_get() + ms;
			timers[i].period = every ? (uint32_t)ms : 0;
			timers[i].gen = (timers[i].gen + 1) & 0x7FFF;
			lua_pushinteger(l, i + 1 + TIMERS * timers[i].gen);
			return 1;
		}
	}
	return luaL_error(l, "timer: all %d in use", TIMERS);
}

static int l_timer_every(lua_State *l)
{
	return add_timer(l, true);
}

static int l_timer_after(lua_State *l)
{
	return add_timer(l, false);
}

static int l_timer_cancel(lua_State *l)
{
	lua_Integer id = luaL_checkinteger(l, 1);
	int i = id > 0 ? (id - 1) % TIMERS : 0;

	if (id > 0 && timers[i].ref != LUA_NOREF && timers[i].gen == (id - 1) / TIMERS) {
		luaL_unref(l, LUA_REGISTRYINDEX, timers[i].ref);
		timers[i].ref = LUA_NOREF;
	}
	return 0;
}

static int l_fader_get(lua_State *l)
{
	lua_Integer i = luaL_checkinteger(l, 1);
	float v;

	luaL_argcheck(l, i >= 1 && i <= 4, 1, "fader 1..4");
	v = engine_fader((int)i - 1);
	if (v < 0) {
		return luaL_error(l, "fader: read failed");
	}
	lua_pushnumber(l, v);
	return 1;
}

static const char *store_key(lua_State *l)
{
	size_t n;
	const char *k = luaL_checklstring(l, 1, &n);

	luaL_argcheck(l, n >= 1 && n < KV_KEY && strlen(k) == n, 1, "key: 1..11 bytes");
	return k;
}

static int store_rc(lua_State *l, int rc)
{
	if (rc == -ENOTSUP) {
		return luaL_error(l, "store: not available on this build");
	}
	if (rc == -ENOSPC) {
		return luaL_error(l, "store: full");
	}
	return 0;
}

static int l_store_get(lua_State *l)
{
	const char *k = store_key(l);
	char s[KV_STR];
	size_t n;
	int32_t i;
	int t = engine_store_get(k, &i, s, &n);

	if (t == 0) {
		lua_pushinteger(l, i);
	} else if (t == 1) {
		lua_pushlstring(l, s, n);
	} else {
		store_rc(l, t);
		lua_pushnil(l);
	}
	return 1;
}

static int l_store_put(lua_State *l)
{
	const char *k = store_key(l);
	size_t n;
	const char *s;

	switch (lua_type(l, 2)) {
	case LUA_TNONE:
	case LUA_TNIL:
		return store_rc(l, engine_store_put(k, -1, 0, NULL, 0));
	case LUA_TNUMBER:
		return store_rc(l, engine_store_put(k, 0, (int32_t)luaL_checkinteger(l, 2), NULL, 0));
	case LUA_TSTRING:
		s = lua_tolstring(l, 2, &n);
		luaL_argcheck(l, n <= KV_STR, 2, "string over 18 bytes");
		return store_rc(l, engine_store_put(k, 1, 0, s, n));
	default:
		return luaL_typeerror(l, 2, "integer, string or nil");
	}
}

/* ---- state ---- */

static const char *const keep[] = {
	"assert", "error", "getmetatable", "ipairs", "next", "pairs", "rawequal", "rawlen",
	"rawget", "rawset", "select", "setmetatable", "tonumber", "tostring", "type", "_G",
	"_VERSION", "string", "table", "math", "utf8", NULL,
};

static bool listed(const char *s, const char *const *list)
{
	for (; *list; list++) {
		if (!strcmp(s, *list)) {
			return true;
		}
	}
	return false;
}

static void wrap(lua_State *l, const char *lib, const char *fn, lua_CFunction cap)
{
	lua_getfield(l, 2, lib);
	lua_getfield(l, -1, fn);
	lua_pushcclosure(l, cap, 1);
	lua_setfield(l, -2, fn);
	lua_pop(l, 1);
}

static void api(lua_State *l, bool on, const char *name, const luaL_Reg *f)
{
	if (on) {
		lua_newtable(l);
		luaL_setfuncs(l, f, 0);
		lua_setfield(l, 2, name);
	}
}

/* Protected: build the sandbox, the API and `files`, then run main.lua. */
static int setup(lua_State *l)
{
	static const luaL_Reg base_f[] = {{"pcall", l_pcall}, {"xpcall", l_xpcall},
		{"load", l_load}, {"collectgarbage", l_collectgarbage}, {"log", l_log}, {NULL, NULL}};
	static const luaL_Reg led_f[] = {{"set", l_led_set}, {"fade", l_led_fade}, {NULL, NULL}};
	static const luaL_Reg input_f[] = {{"on", l_input_on}, {NULL, NULL}};
	static const luaL_Reg timer_f[] = {{"every", l_timer_every}, {"after", l_timer_after},
		{"cancel", l_timer_cancel}, {NULL, NULL}};
	static const luaL_Reg fader_f[] = {{"get", l_fader_get}, {NULL, NULL}};
	static const luaL_Reg store_f[] = {{"get", l_store_get}, {"put", l_store_put}, {NULL, NULL}};
	const struct sprl_mod_hdr *h = lua_touserdata(l, 1);
	const uint8_t *body = (const uint8_t *)(h + 1);
	const uint8_t *p = body + h->manifest_len, *end = body + h->body_len;
	const char *src = NULL;
	size_t src_len = 0;

	luaL_requiref(l, LUA_GNAME, luaopen_base, 1);
	luaL_requiref(l, LUA_STRLIBNAME, luaopen_string, 1);
	luaL_requiref(l, LUA_TABLIBNAME, luaopen_table, 1);
	luaL_requiref(l, LUA_MATHLIBNAME, luaopen_math, 1);
	luaL_requiref(l, LUA_UTF8LIBNAME, luaopen_utf8, 1);
	lua_settop(l, 1);
	lua_pushglobaltable(l); /* 2 */

	/* Whitelist (DP-03): everything not listed goes (print, warn, dofile, loadfile, ...). */
	lua_pushnil(l);
	while (lua_next(l, 2)) {
		lua_pop(l, 1);
		if (lua_type(l, -1) != LUA_TSTRING || !listed(lua_tostring(l, -1), keep)) {
			lua_pushvalue(l, -1);
			lua_pushnil(l);
			lua_rawset(l, 2); /* clearing a field during next() is allowed */
		}
	}
	lua_pushvalue(l, 2);
	luaL_setfuncs(l, base_f, 0);
	lua_pop(l, 1);
	lua_getfield(l, 2, "string");
	lua_pushnil(l);
	lua_setfield(l, -2, "dump");
	lua_pop(l, 1);
	wrap(l, LUA_GNAME, "setmetatable", l_setmetatable);
	wrap(l, "string", "rep", rep_cap);
	wrap(l, "string", "find", pat_cap);
	wrap(l, "string", "match", pat_cap);
	wrap(l, "string", "gmatch", pat_cap);
	wrap(l, "string", "gsub", pat_cap);
	wrap(l, "table", "concat", concat_cap);
	wrap(l, "table", "move", move_cap);

	api(l, h->perms & PERM_LED, "led", led_f);
	api(l, h->perms & PERM_INPUT, "input", input_f);
	api(l, h->perms & PERM_FADER, "fader", fader_f);
	api(l, h->perms & PERM_STORE, "store", store_f);
	api(l, true, "timer", timer_f);

	/* Files (CONTRACTS §9): main.lua is the chunk, the rest go into `files`. */
	lua_newtable(l);
	while (p < end) {
		uint16_t nl;
		uint32_t sz;

		if (end - p < 8) {
			return luaL_error(l, "bad file table");
		}
		nl = sys_get_le16(p);
		sz = sys_get_le32(p + 4);
		if (nl == 0 || nl > FILE_NAME_MAX || sys_get_le16(p + 2) != 0 ||
		    (size_t)(end - p - 8) < nl || (size_t)(end - p - 8 - nl) < sz) {
			return luaL_error(l, "bad file table");
		}
		p += 8;
		if (nl == 8 && !memcmp(p, "main.lua", 8)) {
			src = (const char *)p + nl;
			src_len = sz;
		} else {
			lua_pushlstring(l, (const char *)p, nl);
			lua_pushlstring(l, (const char *)p + nl, sz);
			lua_rawset(l, -3);
		}
		p += nl + sz;
	}
	lua_setfield(l, 2, "files");
	if (!src) {
		return luaL_error(l, "no main.lua");
	}
	if (src_len && src[0] == LUA_SIGNATURE[0]) {
		return luaL_error(l, "main.lua: binary chunks are refused");
	}
	if (luaL_loadbufferx(l, src, src_len, "=main.lua", "t") != LUA_OK) {
		return lua_error(l);
	}
	lua_call(l, 0, 0);
	return 0;
}

static int panic(lua_State *l)
{
	LOG_ERR("Lua panic: %s", lua_type(l, -1) == LUA_TSTRING ? lua_tostring(l, -1) : "?");
	k_panic(); /* fatal -> reboot; the engine then marks the mod faulted */
	return 0;
}

/* Run the function below nargs arguments; 0, or -1 with mod_error() set. */
static int call(int nargs)
{
	int st = lua_pcall(L, nargs, 0, 0);

	if (st == LUA_OK && !killed) {
		return 0;
	}
	if (st != LUA_OK) {
		snprintf(err, sizeof(err), "%s",
			 lua_type(L, -1) == LUA_TSTRING ? lua_tostring(L, -1) : "non-string error");
	}
	lua_settop(L, 0);
	return -1;
}

void *mod_prepare(size_t n)
{
	sys_heap_init(&heap, heap_mem, sizeof(heap_mem));
	used = peak = 0;
	return n <= sizeof(file_buf) ? file_buf : NULL;
}

int mod_start(void *file)
{
	int rc = -1;

	killed = false;
	err[0] = '\0';
	for (int i = 0; i < TIMERS; i++) {
		timers[i].ref = LUA_NOREF;
	}
	for (int i = 0; i < ENGINE_KEYS; i++) {
		key_ref[i] = LUA_NOREF;
	}
	L = lua_newstate(l_alloc, NULL);
	if (!L) {
		snprintf(err, sizeof(err), "not enough memory");
	} else {
		lua_atpanic(L, panic);
		mod_begin_tick();
		lua_pushcfunction(L, setup);
		lua_pushlightuserdata(L, file);
		rc = call(1);
	}
	return rc;
}

int mod_input(int key, bool down)
{
	if (key_ref[key] < 0) {
		return 0;
	}
	lua_rawgeti(L, LUA_REGISTRYINDEX, key_ref[key]);
	lua_pushboolean(L, down);
	return call(1);
}

int mod_timers(int64_t now)
{
	for (int i = 0; i < TIMERS; i++) {
		if (timers[i].ref == LUA_NOREF || timers[i].due > now) {
			continue;
		}
		lua_rawgeti(L, LUA_REGISTRYINDEX, timers[i].ref);
		if (timers[i].period) {
			timers[i].due += timers[i].period;
			if (timers[i].due <= now) {
				timers[i].due = now + timers[i].period; /* no catch-up burst */
			}
		} else {
			luaL_unref(L, LUA_REGISTRYINDEX, timers[i].ref);
			timers[i].ref = LUA_NOREF;
		}
		if (call(0)) {
			return -1;
		}
	}
	return 0;
}

void mod_stop(void)
{
	if (L) {
		killed = true; /* no finalizers exist (l_setmetatable refuses __gc) */
		lua_sethook(L, hook, LUA_MASKCOUNT, 1);
		lua_close(L);
		L = NULL;
	}
}

const char *mod_error(void)
{
	return err;
}

size_t mod_heap_peak(void)
{
	return peak;
}
