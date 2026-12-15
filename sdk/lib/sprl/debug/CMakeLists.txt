# SPDX-License-Identifier: Apache-2.0
# Debug kit (CONFIG_SPRL_DEBUG, CONTRACTS.md §8).

# SAFETY.md: no shell command may write arbitrary memory or flash, or stop/reboot the
# kit's threads, on sp1 and on sp1-sim (D-035, D-037).
foreach(sym DEVMEM_SHELL FLASH_SHELL KERNEL_SHELL KERNEL_THREAD_SHELL_SUSPEND
            KERNEL_THREAD_SHELL_RESUME KERNEL_THREAD_SHELL_KILL DEVICE_SHELL DATE_SHELL)
  if(CONFIG_${sym})
    message(FATAL_ERROR "CONFIG_SPRL_DEBUG: CONFIG_${sym} is forbidden (docs/SAFETY.md, D-037)")
  endif()
endforeach()

zephyr_library()
zephyr_library_sources(shell.c)
zephyr_library_sources_ifdef(CONFIG_SPRL_DEBUG_COREDUMP dump.c dump_fmt.c)
