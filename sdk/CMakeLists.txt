# SPDX-License-Identifier: Apache-2.0
# sp-1ral SDK (Zephyr module CMake)

zephyr_include_directories(include)

# SAFETY.md: no shell command may write arbitrary memory or flash on the device.
if(CONFIG_BOARD_SP1 AND (CONFIG_DEVMEM_SHELL OR CONFIG_FLASH_SHELL))
  message(FATAL_ERROR "sp1: CONFIG_DEVMEM_SHELL / CONFIG_FLASH_SHELL are forbidden (docs/SAFETY.md)")
endif()

# zephyr/patches.yml must be applied: without it adc_read (adc-keys) can hang forever.
if(CONFIG_NRFX_SAADC)
  file(STRINGS ${ZEPHYR_HAL_NORDIC_MODULE_DIR}/nrfx/drivers/src/nrfx_saadc.c _saadc_fix
       REGEX "volatile nrf_saadc_state_t saadc_state;")
  if(NOT _saadc_fix)
    message(FATAL_ERROR "hal_nordic is missing zephyr/patches/hal_nordic/nrfx-saadc-state-volatile.patch: "
                        "run `sprl update` (or `sprl patch apply`)")
  endif()
endif()

add_subdirectory(drivers)
add_subdirectory_ifdef(CONFIG_SPRL lib/sprl)
