# SPDX-License-Identifier: Apache-2.0
# WP3 gate (D-038): run with -batch against Renode's GDB server (emu/sp1.resc).
set pagination off
set confirm off
target remote :3333
# 1. main
break main
continue
bt
# 2. first LED write: menu() entry, all LEDs on while the library is scanned
break leds_show
break launch
break sprl_poweroff
continue
bt
finish
# 3. post-scan menu loop: selection blink (needs RTC time to pass PAGE_FLASH_MS)
delete 2
break leds_show if sel != 255
continue
bt
info registers pc
