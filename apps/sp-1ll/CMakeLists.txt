# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# sp-1ll: board sp1, or native_sim/native/64 -S sp1-sim -S sp1ll-sim (snippets/ here, after
# sp1-sim, which defines the node it enables); + the SDK (eMMC SPIM3 reads, safety kit).
list(APPEND SNIPPET_ROOT ${CMAKE_CURRENT_LIST_DIR})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_sp1ll LANGUAGES C)

# The engine is portable C (also built by engine/tests/run.sh): no fused multiply-add, so
# every target renders the same samples.
set(engine engine/engine.c engine/fx.c engine/song.c engine/adpcm.c)
set_source_files_properties(${engine} PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
target_include_directories(app PRIVATE engine)
target_sources(app PRIVATE src/main.c ${engine})
if(NOT CONFIG_ARCH_POSIX)
  target_sources(app PRIVATE src/codecs.c)
  zephyr_linker_sources(SECTIONS ram_gate.ld)
endif()
