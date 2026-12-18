# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# Board sp1 + SDK (eMMC driver with the SPIM3 data path, safety kit) come from the sp-1ral
# Zephyr module. Linked at 0x30000 like any app.
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_emmcbench)

target_sources(app PRIVATE src/main.c)
