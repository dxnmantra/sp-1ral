/*
 * sp-1ral SDK: sp1-sim only (CONFIG_SPRL_SIM, CONTRACTS.md §7). Nothing here exists on the SP-1.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_SIM_H_
#define SPRL_SIM_H_
#include <stdint.h>

/* The audio sink: with --sprl-audio=wav, appends `frames` interleaved 16-bit stereo frames
 * (48 kHz) to <sim dir>/audio.wav; without it, does nothing. An app calls it with what it
 * would send to I2S, so sim tests can check the rendered audio.
 */
void sprl_sim_audio(const int16_t *lr, uint32_t frames);

#endif /* SPRL_SIM_H_ */
