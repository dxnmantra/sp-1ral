/*
 * sp1-sim host side (native_simulator "bottom"): the sim dir, its files and the bridge
 * socket (docs/CONTRACTS.md §7). Plain C types only: built against the host libc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SPRL_SIM_BOTTOM_H_
#define SPRL_SIM_BOTTOM_H_

#define SPRL_SIM_F_HANDOFF   0 /* handoff.bin: 256 B RAM block + 1 B GPREGRET2 */
#define SPRL_SIM_F_EMMC      1 /* emmc.img: sparse, SPRL_SIM_EMMC_BLOCKS x 512 B */
#define SPRL_SIM_HANDOFF_LEN 257
#define SPRL_SIM_EMMC_BLOCKS 7733248u /* SEC_COUNT of the SP-1 eMMC (CONTRACTS §4) */
#define SPRL_SIM_SOCK_MAX    100      /* longest bridge socket path */

/* Create/open the sim dir, its files and the bridge socket; exits on failure.
 * wait != 0: block until a client connects and sends its first line.
 */
void sprl_sim_bottom_open(const char *dir, int wait);
/* Bytes received from the bridge client, or -1 when a new client replaced the old one
 * (drop any partial line, then call again). Sends never block: a client that doesn't
 * read is dropped.
 */
long sprl_sim_bottom_recv(char *buf, unsigned long len);
void sprl_sim_bottom_send(const char *buf, unsigned long len);
/* Read (write = 0) or write `len` bytes at `off` of file `f`. Reads past EOF give 0s.
 * 0 or -1.
 */
int sprl_sim_bottom_pio(int f, unsigned long long off, void *buf, unsigned long len,
			int write);

/* --sprl-audio=wav: create <dir>/audio.wav; then append interleaved 16-bit stereo frames
 * (little-endian host). Without the option, audio() does nothing.
 */
void sprl_sim_bottom_audio_open(const char *dir);
void sprl_sim_bottom_audio(const short *lr, unsigned long frames);

#endif /* SPRL_SIM_BOTTOM_H_ */
