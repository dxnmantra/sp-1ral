# SPDX-License-Identifier: Apache-2.0
# sp1-sim test app: build with -b native_sim/native/64 -S sp1-sim -S sim-test-keys.
# sim-test-keys (snippets/ here) must come after sp1-sim, which defines the node it enables.
cmake_minimum_required(VERSION 3.20.0)
list(APPEND SNIPPET_ROOT ${CMAKE_CURRENT_LIST_DIR})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_sim_test)

target_sources(app PRIVATE src/main.c)
