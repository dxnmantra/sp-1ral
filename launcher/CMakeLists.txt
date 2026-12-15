# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# Board sp1 + SDK come from the sp-1ral Zephyr module. boards/sp1.overlay links this
# image into launcher_partition (0x20000, 64 KB).
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_launcher)

# eMMC driver: SDK (CONFIG_SPRL_EMMC, sdk/lib/sprl/emmc.c); the launcher only reads.
target_sources(app PRIVATE src/main.c src/core.c src/fastpath.S)
