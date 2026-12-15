# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# Board sp1 + SDK (eMMC driver, safety kit) come from the sp-1ral Zephyr module.
# Build with -S sp1-standalone (0x20000); main.c BUILD_ASSERTs it.
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_spike)

target_sources(app PRIVATE src/main.c src/t0.S)
# T1: marker page right after the vector table.
zephyr_linker_sources(ROM_START src/first_page.ld)
# T1: marker page at the image end, after the .data load image (R3-03).
zephyr_linker_sources(SECTIONS SORT_KEY zzz_last src/last_page.ld)
