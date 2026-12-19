# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# sp-1ll: board sp1, or native_sim/native/64 -S sp1-sim; + the SDK (eMMC SPIM3 reads, the app
# store, safety kit).
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_sp1ll LANGUAGES C)

# The engine is portable C (also built by engine/tests/run.sh): no fused multiply-add, so
# every target renders the same samples.
set(engine engine/engine.c engine/chord.c engine/fx.c engine/song.c engine/adpcm.c engine/tune.c
  engine/live.c)
set_source_files_properties(${engine} PROPERTIES COMPILE_OPTIONS "-ffp-contract=off")
target_include_directories(app PRIVATE engine)
target_sources(app PRIVATE src/main.c ${engine})
if(NOT CONFIG_ARCH_POSIX)
  target_sources(app PRIVATE src/codecs.c)
  target_sources_ifdef(CONFIG_SP1LL_USB_AUDIO app PRIVATE src/usb.c)
  zephyr_linker_sources(SECTIONS ram_gate.ld)
endif()
