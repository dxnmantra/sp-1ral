zephyr_library()
zephyr_library_sources(handoff.c tag.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_SAFETY safety.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_EMMC emmc.c)

# App tag (CONTRACTS §3a, D-025): linked right after the vectors, sealed after the link, so
# zephyr.bin, zephyr.hex and zephyr.elf all carry the final image_size + crc32.
zephyr_linker_sources(ROM_START SORT_KEY 0x2sprl tag.ld)
set_property(GLOBAL APPEND PROPERTY extra_post_build_commands
  COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../../../tools/sprl_pack.py
          seal ${ZEPHYR_BINARY_DIR}/zephyr.bin)
