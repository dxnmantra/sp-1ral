# SPDX-License-Identifier: Apache-2.0
# sp-1ral SDK (Zephyr module CMake)

zephyr_include_directories(include)

# SAFETY.md: no shell command may write arbitrary memory or flash on the device.
if(CONFIG_BOARD_SP1 AND (CONFIG_DEVMEM_SHELL OR CONFIG_FLASH_SHELL))
  message(FATAL_ERROR "sp1: CONFIG_DEVMEM_SHELL / CONFIG_FLASH_SHELL are forbidden (docs/SAFETY.md)")
endif()

add_subdirectory(drivers)
add_subdirectory_ifdef(CONFIG_SPRL lib/sprl)
