/*
 * From dustMason/sp-66 @ 54555f7, firmware/src/codecs.h (MIT, Copyright (c) 2026
 * Jordan Sitkin), copied unchanged from apps/sp66/src/. sp-1ral: sp1_feed_watchdog()
 * removed (see codecs.c). Notices: apps/sp-1ll/NOTICE and licenses/.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef TR66_CODECS_H
#define TR66_CODECS_H

#include <stdbool.h>

int sp1_codecs_power_on(void);
int sp1_codecs_start(void);
void sp1_codecs_power_off(void);
void sp1_codecs_poll_jack(void);
bool sp1_headphones(void);

#endif
