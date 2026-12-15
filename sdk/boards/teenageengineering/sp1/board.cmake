# SPDX-License-Identifier: Apache-2.0
# No flash runners on purpose (SAFETY.md): nrfjprog/jlink/nrfutil can erase or recover the
# whole chip, wiping the TE bootloader. Flash 0x20000 images with tools/te_flash.py.
