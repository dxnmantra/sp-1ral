/*
 * sp-1ll's USB device (usb.c): the console's CDC ACM, a UAC1 audio function (one stereo
 * input, 48 kHz 16-bit, adaptive) and USB-MIDI 1.0 in, on the stock udc_nrf.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SP1LL_USB_H_
#define SP1LL_USB_H_

#include <stdbool.h>
#include <stdint.h>

/* At boot (the console comes up with it). 0 or a negative errno (the app runs on without). */
int sp1ll_usb_start(void);
/* The control tick: receive the stream's packets only while the engine admitted it (armed);
 * otherwise the ISO OUT endpoint has no buffer and the SOF interrupt is off, so the driver
 * never wakes for the stream. Returns whether the host's stream is open (alternate 1).
 */
bool sp1ll_usb_poll(bool armed);

struct sp1ll_usb_stats {
	uint32_t pkts, bad, midi; /* ISO OUT packets taken, odd-sized ones, MIDI event packets */
	uint8_t alt;              /* the audio interface's alternate */
	bool rx;                  /* receiving */
	int16_t vol;              /* Feature Unit volume, 1/256 dB */
	bool mute;
	bool con;                 /* the host holds the console's port open (DTR), and is plugged */
};
extern struct sp1ll_usb_stats sp1ll_usb;

/* main.c (the usbd thread): a packet's frames; the Feature Unit's gain (Q16, 65536 = 0 dB,
 * 0 = muted).
 */
void sp1ll_usb_audio(const int16_t *pcm, unsigned frames);
void sp1ll_usb_gain(uint32_t q16);
/* main.c (the usbd thread): a MIDI clock / transport byte, or 0xF2 with its position (16ths). */
void sp1ll_usb_midi(uint8_t st, uint16_t pos);

#endif /* SP1LL_USB_H_ */
