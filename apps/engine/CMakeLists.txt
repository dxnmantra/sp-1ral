# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_engine)

target_sources(app PRIVATE src/main.c src/lmod.c)

# Lua 5.4 (sprl.yaml project "lua", sdk/THIRD_PARTY.md, D-040). The checkout has no
# zephyr/module.yml; it is compiled from a configure-time copy in the build dir, because
# lua.h includes "luaconf.h" from its own directory and two small patches are applied:
#  - luaconf.h: LUA_32BITS 1 (single-precision FPU, DP-12), a lower C-call limit, no
#    stdio/locale; the string-hash seed and sort pivot come from k_cycle_get_32() (lmathlib's
#    default math.randomseed still calls time(NULL));
#  - lstrlib.c: match() calls sprl_lua_match_step() with the remaining subject and pattern
#    lengths (pattern budget, DP-04, W2-03).
# A patch whose anchor is missing stops the build: re-check them when the pin moves.
set(SPRL_LUA_DIR ${ZEPHYR_BASE}/../modules/lib/lua CACHE PATH "Lua 5.4 source checkout")
file(STRINGS ${SPRL_LUA_DIR}/lua.h lua_minor REGEX "define LUA_VERSION_MINOR[ \t]+\"4\"")
if(NOT lua_minor)
  message(FATAL_ERROR "No Lua 5.4 at ${SPRL_LUA_DIR}: run `sprl update lua` (or pass -DSPRL_LUA_DIR)")
endif()

set(lua ${CMAKE_CURRENT_BINARY_DIR}/lua)
# Core + base/string/table/math/utf8 only: no io, os, package, debug, coroutine (DP-03).
set(lua_names lapi lcode lctype ldebug ldo ldump lfunc lgc llex lmem lobject lopcodes
  lparser lstate lstring ltable ltm lundump lvm lzio lauxlib lbaselib lstrlib ltablib
  lmathlib lutf8lib)
file(GLOB lua_hdrs ${SPRL_LUA_DIR}/*.h)
file(COPY ${lua_hdrs} DESTINATION ${lua})
set(lua_srcs)
foreach(n ${lua_names})
  if(NOT n STREQUAL "lstrlib")
    configure_file(${SPRL_LUA_DIR}/${n}.c ${lua}/${n}.c COPYONLY)
  endif()
  list(APPEND lua_srcs ${lua}/${n}.c)
endforeach()

function(lua_patch file anchor replacement)
  file(READ ${SPRL_LUA_DIR}/${file} text)
  string(FIND "${text}" "${anchor}" at)
  if(at EQUAL -1)
    message(FATAL_ERROR "Lua patch anchor not found in ${file}: ${anchor}")
  endif()
  string(REPLACE "${anchor}" "${replacement}" text "${text}")
  file(WRITE ${lua}/${file} "${text}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SPRL_LUA_DIR}/${file})
endfunction()

lua_patch(luaconf.h "#define LUA_32BITS\t0" "#define LUA_32BITS\t1
/* sp-1ral engine (apps/engine/CMakeLists.txt) */
#define LUAI_MAXCCALLS\t\t24  /* C stack: nested C calls + parser depth (DP-04, D-040) */
#define MAXCCALLS\t\t64  /* lstrlib match() recursion depth */
#define lua_getlocaledecpoint()\t('.')
unsigned int sprl_lua_seed (void);  /* apps/engine/src/lmod.c */
#define luai_makeseed(L)\tsprl_lua_seed()
#define l_randomizePivot()\tsprl_lua_seed()
#if defined(lauxlib_c)  /* no files: luaL_loadfilex (dofile/loadfile, removed) opens none */
#define fopen(f,m)\t((void)(f), (FILE *)NULL)
#define freopen(f,m,s)\t((void)(f), (FILE *)NULL)
#endif
#define lua_writestring(s,l)\t((void)(s), (void)(l))
#define lua_writeline()\t\t((void)0)
#define lua_writestringerror(s,p)\t((void)(s), (void)(p))")
lua_patch(lstrlib.c "static const char *match (MatchState *ms, const char *s, const char *p) {
  if (l_unlikely(ms->matchdepth-- == 0))"
  "void sprl_lua_match_step (lua_State *L, size_t ls, size_t lp);  /* apps/engine/src/lmod.c */
static const char *match (MatchState *ms, const char *s, const char *p) {
  sprl_lua_match_step(ms->L, (size_t)(ms->src_end - s), (size_t)(ms->p_end - p));
  if (l_unlikely(ms->matchdepth-- == 0))")

target_sources(app PRIVATE ${lua_srcs})
target_include_directories(app PRIVATE ${lua})

if(NOT CONFIG_SPRL_EMMC_WRITE)
  # No mod storage on the device yet (IP-20): sp1 carries one built-in mod, started from the
  # menu (Track 1), so the image measures the whole engine (D-040) and M1 has a mod to run.
  set(mod_dir ${CMAKE_CURRENT_LIST_DIR}/../../mods/examples/button-piano)
  set(mod_tool ${CMAKE_CURRENT_LIST_DIR}/../../tools/sprl_mod.py)
  set(builtin ${CMAKE_CURRENT_BINARY_DIR}/builtin.sprlmod)
  file(GLOB mod_files ${mod_dir}/*)
  add_custom_command(OUTPUT ${builtin}
    COMMAND ${PYTHON_EXECUTABLE} ${mod_tool} pack ${mod_dir} -o ${builtin}
    DEPENDS ${mod_files} ${mod_tool})
  generate_inc_file_for_target(app ${builtin} ${ZEPHYR_BINARY_DIR}/include/generated/builtin_mod.inc)
endif()
