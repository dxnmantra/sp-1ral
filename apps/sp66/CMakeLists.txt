# SP-66 (dustMason/sp-66 @ 54555f7) on the sp-1ral SDK. See README.md.
# From firmware/CMakeLists.txt (MIT, Copyright (c) 2026 Jordan Sitkin). sp-1ral changes
# marked "sp-1ral:".
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20.0)

# Board sp1, drivers and safety kit come from the sp-1ral Zephyr module.
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_sp66 LANGUAGES C)

# Zephyr's C compiler targets the SP-1. Run the synthesizer on the build
# host, then compile only its read-only tables into the ARM application.
# sp-1ral: upstream ../src is core/, upstream ../tools is tools/.
find_program(SP66_HOST_CC NAMES cc clang gcc NO_CMAKE_FIND_ROOT_PATH REQUIRED)
set(ds64_src "${CMAKE_CURRENT_SOURCE_DIR}/core")
set(ds64_tools "${CMAKE_CURRENT_SOURCE_DIR}/tools")
set(ds64_generator
    "${ds64_tools}/ds64_bank.c"
    "${ds64_tools}/ds64_bank_tone.c"
    "${ds64_tools}/ds64_bank_noise.c")
set(ds64_tool "${CMAKE_CURRENT_BINARY_DIR}/ds64-bank")
set(ds64_samples "${CMAKE_CURRENT_BINARY_DIR}/ds64_samples.c")
add_custom_command(
    OUTPUT "${ds64_samples}"
    BYPRODUCTS "${ds64_tool}"
    COMMAND "${SP66_HOST_CC}" -O3 -std=c11 -ffp-contract=off
            "-I${ds64_src}" ${ds64_generator} -o "${ds64_tool}" -lm
    COMMAND "${ds64_tool}" "${ds64_samples}.tmp"
    COMMAND "${CMAKE_COMMAND}" -E rename "${ds64_samples}.tmp" "${ds64_samples}"
    DEPENDS ${ds64_generator}
            "${ds64_src}/ds64_bank.h" "${ds64_src}/ds64_voices.h"
            "${ds64_src}/ds64_tone.h" "${ds64_src}/ds64_noise.h"
            "${ds64_src}/ds64_tone.inc" "${ds64_src}/ds64_noise.inc"
    COMMENT "Synthesizing the Drumstar 64 sound bank"
    VERBATIM)

target_include_directories(app PRIVATE core)
target_sources(app PRIVATE
    "${ds64_samples}"
    src/main.c
    src/codecs.c
    src/usb_midi.c
    core/controls.c
    core/ds64.c
    core/ds64_patterns.c
    core/ds64_tone.c
    core/ds64_noise.c
    core/midi.c
    core/mp7.c
    core/mp7_patterns.c
    core/mp7_tone.c
    core/mp7_noise.c
    core/patterns.c
    core/sequencer.c
    core/tr66.c
)
