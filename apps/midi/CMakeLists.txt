# sp1-midi (ericlewis/sp1-midi @ 43f5eae) on the sp-1ral SDK. See README.md.
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.20.0)

# Board sp1, drivers and safety kit come from the sp-1ral Zephyr module.
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sprl_midi)

target_sources(app PRIVATE
    src/main.cpp
    src/AppStateMachine.cpp
    src/MidiController.cpp
    src/Leds.cpp
    src/PowerManager.cpp
)
target_include_directories(app PRIVATE
    src
    include
    ${ZEPHYR_BASE}/lib/midi2   # ump_stream_responder.h
)

# C++17, no exceptions/RTTI (as upstream).
target_compile_features(app PRIVATE cxx_std_17)
target_compile_options(app PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>)
