# SPDX-License-Identifier: Apache-2.0
zephyr_library()
zephyr_library_sources(handoff.c tag.c status_pat.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_STATUS status.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_SAFETY safety.c gesture.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_CONSOLE_BOOT concmd.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_STORE store.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_EMMC_WRITE emmc_win.c)

# App tag (CONTRACTS §3a): linked right after the vectors, sealed after the link, so
# zephyr.bin, zephyr.hex and zephyr.elf all carry the final image_size + crc32.
zephyr_linker_sources(ROM_START SORT_KEY 0x2sprl tag.ld)

if(CONFIG_SPRL_SIM)
  # native_sim (CONTRACTS §7): no zephyr.bin to seal; host I/O lives in the bottom file.
  zephyr_library_sources(sim/hw_sim.c sim/bridge.c)
  zephyr_library_sources_ifdef(CONFIG_SPRL_EMMC sim/emmc_sim.c)
  target_sources(native_simulator INTERFACE ${CMAKE_CURRENT_LIST_DIR}/sim/sprl_sim_bottom.c)
else()
  zephyr_library_sources(hw_nrf.c)
  zephyr_library_sources_ifdef(CONFIG_SPRL_EMMC emmc.c)
  set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
    COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../../../tools/sprl_pack.py
            seal ${ZEPHYR_BINARY_DIR}/zephyr.bin)
endif()

add_subdirectory_ifdef(CONFIG_SPRL_DEBUG debug)
