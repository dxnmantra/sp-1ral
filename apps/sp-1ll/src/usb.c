/*
 * sp-1ll's USB device: the console (the board's CDC ACM node, registered by name as the
 * Zephyr CDC ACM serial backend would), one UAC1 audio function (AudioControl + one streaming
 * interface, alternate 0 no bandwidth, alternate 1 stereo 48 kHz 16-bit adaptive ISO OUT) and
 * a USB-MIDI 1.0 streaming interface on the same AudioControl: audio + MIDI is one function
 * with no IAD (the CDC ACM function keeps its own). A Feature Unit (master mute + volume) sits
 * between the USB terminal and the output terminal: the host's volume keys set the live
 * input's gain. Stock udc_nrf: ISO OUT packets go through its thread and the usbd thread.
 *
 * The stream costs CPU only while it is received: the engine admits it (sp1ll_usb_poll), then
 * ISO OUT buffers are queued and the SOF interrupt is on (the driver marks the ISO endpoint
 * ready at SOF); otherwise neither, and the driver never wakes for the host's packets (the
 * host still plays into the endpoint; nothing is heard). CONFIG_UDC_ENABLE_SOF stays off, so
 * no SOF message reaches the usbd thread. MIDI in: the clock, Start / Continue / Stop and Song
 * Position go to the engine stamped at arrival (sp1ll_usb_midi); notes and CCs are counted only.
 *
 * Descriptors after the USB Audio 1.0 spec (bcdADC 1.00) and the USB-MIDI 1.0 spec, in the
 * shape of apps/sp66/src/usb_midi.c (feldd's MIDI descriptors).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>
#include <soc.h>
#include "usb.h"

enum {
	MIDI_MPS = 64,
	ISO_MPS = 49 * 4, /* 49 stereo frames: a 48 kHz host's longest packet */
	IT_ID = 1, FU_ID = 2, OT_ID = 3,
	JACK_EMB_IN = 1, JACK_EXT_OUT = 2,
	REQ_SET_CUR = 0x01, REQ_GET_CUR = 0x81, REQ_GET_MIN = 0x82, REQ_GET_MAX = 0x83,
	REQ_GET_RES = 0x84,
	CS_MUTE = 0x01, CS_VOLUME = 0x02,
};
#define VOL_MIN (-60 * 256) /* 1/256 dB */
#define VOL_MAX 0
#define VOL_RES 256

struct sp1ll_usb_stats sp1ll_usb;

UDC_BUF_POOL_DEFINE(iso_pool, 2, ISO_MPS, sizeof(struct udc_buf_info), NULL);
UDC_BUF_POOL_DEFINE(midi_pool, 1, MIDI_MPS, sizeof(struct udc_buf_info), NULL);

/* ---- descriptors ---- */

struct ep9 { /* audio class endpoints: the standard 7 bytes + bRefresh, bSynchAddress */
	struct usb_ep_descriptor usb;
	uint8_t refresh, synch;
} __packed;

static struct usb_if_descriptor ac_if = {
	.bLength = sizeof(ac_if), .bDescriptorType = USB_DESC_INTERFACE,
	.bInterfaceClass = USB_BCC_AUDIO, .bInterfaceSubClass = 0x01, /* AudioControl */
};
#define AC_TOTAL (10 + 12 + 10 + 9)
static uint8_t ac_header[] = {
	10, USB_DESC_CS_INTERFACE, 0x01, 0x00, 0x01, /* HEADER, bcdADC 1.00 */
	AC_TOTAL & 0xFF, AC_TOTAL >> 8, 2, 0, 0,     /* wTotalLength, 2 interfaces: AS, MS */
};
static const uint8_t ac_it[] = {
	12, USB_DESC_CS_INTERFACE, 0x02, IT_ID, 0x01, 0x01, /* INPUT_TERMINAL, USB streaming */
	0, 2, 0x03, 0x00, 0, 0,                              /* 2 channels, L + R */
};
static const uint8_t ac_fu[] = {
	10, USB_DESC_CS_INTERFACE, 0x06, FU_ID, IT_ID, 1, /* FEATURE_UNIT, bControlSize 1 */
	0x03, 0x00, 0x00, 0,                              /* master: mute + volume */
};
static const uint8_t ac_ot[] = {
	9, USB_DESC_CS_INTERFACE, 0x03, OT_ID, 0x01, 0x03, 0, FU_ID, 0, /* OUTPUT_TERMINAL, speaker */
};
static struct usb_if_descriptor as_if0 = {
	.bLength = sizeof(as_if0), .bDescriptorType = USB_DESC_INTERFACE,
	.bInterfaceClass = USB_BCC_AUDIO, .bInterfaceSubClass = 0x02, /* AudioStreaming */
};
static struct usb_if_descriptor as_if1 = {
	.bLength = sizeof(as_if1), .bDescriptorType = USB_DESC_INTERFACE, .bAlternateSetting = 1,
	.bNumEndpoints = 1, .bInterfaceClass = USB_BCC_AUDIO, .bInterfaceSubClass = 0x02,
};
static const uint8_t as_general[] = {
	7, USB_DESC_CS_INTERFACE, 0x01, IT_ID, 1, 0x01, 0x00, /* AS_GENERAL, bDelay 1, PCM */
};
static const uint8_t as_format[] = {
	11, USB_DESC_CS_INTERFACE, 0x02, 0x01, 2, 2, 16, 1, /* FORMAT_TYPE I, 2 ch, 16 bit */
	0x80, 0xBB, 0x00,                                   /* 48000 Hz */
};
static struct ep9 iso_ep = {
	.usb = {.bLength = sizeof(iso_ep), .bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x08, .bmAttributes = USB_EP_TYPE_ISO | (2u << 2), /* adaptive */
		.wMaxPacketSize = sys_cpu_to_le16(ISO_MPS), .bInterval = 1},
};
static const uint8_t iso_cs[] = {7, USB_DESC_CS_ENDPOINT, 0x01, 0x00, 0, 0, 0}; /* EP_GENERAL */

static struct usb_if_descriptor ms_if = {
	.bLength = sizeof(ms_if), .bDescriptorType = USB_DESC_INTERFACE, .bNumEndpoints = 1,
	.bInterfaceClass = USB_BCC_AUDIO, .bInterfaceSubClass = 0x03, /* MIDIStreaming */
};
static const uint8_t ms_emb_in[] = {6, USB_DESC_CS_INTERFACE, 0x02, 0x01, JACK_EMB_IN, 0};
static const uint8_t ms_ext_out[] = {
	9, USB_DESC_CS_INTERFACE, 0x03, 0x02, JACK_EXT_OUT, 1, JACK_EMB_IN, 1, 0,
};
static const uint8_t ms_header[] = {
	7, USB_DESC_CS_INTERFACE, 0x01, 0x00, 0x01, 7 + sizeof(ms_emb_in) + sizeof(ms_ext_out), 0,
};
static struct ep9 midi_ep = {
	.usb = {.bLength = sizeof(midi_ep), .bDescriptorType = USB_DESC_ENDPOINT,
		.bEndpointAddress = 0x01, .bmAttributes = USB_EP_TYPE_BULK,
		.wMaxPacketSize = sys_cpu_to_le16(MIDI_MPS)},
};
static const uint8_t midi_cs[] = {5, USB_DESC_CS_ENDPOINT, 0x01, 1, JACK_EMB_IN};

#define D(x) ((const struct usb_desc_header *)&(x))
static const struct usb_desc_header *uac_desc[] = {
	D(ac_if), D(ac_header), D(ac_it), D(ac_fu), D(ac_ot),
	D(as_if0), D(as_if1), D(as_general), D(as_format), D(iso_ep), D(iso_cs),
	D(ms_if), D(ms_header), D(ms_emb_in), D(ms_ext_out), D(midi_ep), D(midi_cs),
	NULL,
};
#undef D

/* ---- state ---- */

static struct usbd_class_data *uac;
static atomic_t open;      /* configured, alternate 1, not suspended */
static atomic_t rx;        /* receiving (admitted) */
static atomic_t midi_rx;
static int16_t vol;        /* 1/256 dB */
static bool mute;

static uint32_t gain_q16(void)
{
	float g = 65536.0f;

	for (int db = vol / 256; db < 0; db++) {
		g *= 0.891250938f; /* -1 dB (the resolution: fractions drop) */
	}
	return mute ? 0u : (uint32_t)g;
}

static void sof_irq(bool on)
{
	if (on) {
		NRF_USBD->INTENSET = USBD_INTENSET_SOF_Msk;
	} else {
		NRF_USBD->INTENCLR = USBD_INTENCLR_SOF_Msk;
	}
}

/* Keep both ISO OUT buffers queued (the pool bounds it). */
static void iso_arm(void)
{
	struct net_buf *b;

	while (atomic_get(&rx) && atomic_get(&open) && (b = net_buf_alloc(&iso_pool, K_NO_WAIT))) {
		udc_get_buf_info(b)->ep = iso_ep.usb.bEndpointAddress;
		if (usbd_ep_enqueue(uac, b)) {
			net_buf_unref(b);
			break;
		}
	}
}

static void midi_arm(void)
{
	struct net_buf *b;

	if (!atomic_get(&midi_rx) || !(b = net_buf_alloc(&midi_pool, K_NO_WAIT))) {
		return;
	}
	udc_get_buf_info(b)->ep = midi_ep.usb.bEndpointAddress;
	if (usbd_ep_enqueue(uac, b)) {
		net_buf_unref(b);
	}
}

static void stream(bool on)
{
	if (atomic_set(&open, on) != on) {
		sp1ll_usb.alt = on;
		if (!on) {
			atomic_clear(&rx);
			sof_irq(false);
		}
	}
}

/* ---- class callbacks (the usbd thread) ---- */

static int uac_request(struct usbd_class_data *c, struct net_buf *b, int err)
{
	uint8_t ep = udc_get_buf_info(b)->ep;

	ARG_UNUSED(c);
	if (ep == iso_ep.usb.bEndpointAddress) {
		if (!err && atomic_get(&rx) && b->len) {
			if (b->len % 4) {
				sp1ll_usb.bad++;
			}
			sp1ll_usb.pkts++;
			sp1ll_usb_audio((const int16_t *)b->data, b->len / 4);
		}
		net_buf_unref(b);
		if (!err) {
			iso_arm();
		}
		return 0;
	}
	if (!err) { /* MIDI: 4-byte event packets; the clock, transport and Song Position taken */
		for (unsigned i = 0; i + 4 <= b->len; i += 4) {
			const uint8_t *p = &b->data[i];
			uint8_t cin = p[0] & 0x0F;

			sp1ll_usb.midi += cin != 0;
			if (cin == 0x0F && p[1] >= 0xF8) { /* a single byte: System Real Time */
				sp1ll_usb_midi(p[1], 0);
			} else if (cin == 0x03 && p[1] == 0xF2) { /* Song Position: 14 bits, 16ths */
				sp1ll_usb_midi(0xF2, (uint16_t)((p[2] & 0x7F) | (p[3] & 0x7F) << 7));
			}
		}
	}
	net_buf_unref(b);
	if (!err) {
		midi_arm();
	}
	return 0;
}

static void uac_update(struct usbd_class_data *c, uint8_t iface, uint8_t alt)
{
	ARG_UNUSED(c);
	if (iface == as_if0.bInterfaceNumber) {
		stream(alt == 1);
	}
}

static void uac_enable(struct usbd_class_data *c)
{
	ARG_UNUSED(c);
	atomic_set(&midi_rx, 1);
	midi_arm();
}

static void uac_disable(struct usbd_class_data *c)
{
	ARG_UNUSED(c);
	atomic_clear(&midi_rx);
	stream(false);
}

static void uac_resumed(struct usbd_class_data *c)
{
	ARG_UNUSED(c);
	atomic_set(&midi_rx, 1);
	midi_arm();
	/* the stream reopens with the host's next SET_INTERFACE */
}

static bool fu_req(const struct usb_setup_packet *s, uint8_t *cs)
{
	*cs = (uint8_t)(s->wValue >> 8);
	return (s->wIndex >> 8) == FU_ID && (s->wIndex & 0xFF) == ac_if.bInterfaceNumber &&
	       (s->wValue & 0xFF) == 0 && (*cs == CS_MUTE || *cs == CS_VOLUME);
}

static struct net_buf *uac_to_host(struct usbd_class_data *c, const struct usb_setup_packet *s)
{
	uint8_t cs;
	int16_t v;

	if (!fu_req(s, &cs)) {
		return NULL;
	}
	if (cs == CS_MUTE) {
		if (s->bRequest != REQ_GET_CUR) {
			return NULL;
		}
		v = mute;
	} else {
		v = s->bRequest == REQ_GET_CUR ? vol : s->bRequest == REQ_GET_MIN ? VOL_MIN
		    : s->bRequest == REQ_GET_MAX ? VOL_MAX : VOL_RES;
		if (s->bRequest < REQ_GET_CUR || s->bRequest > REQ_GET_RES) {
			return NULL;
		}
	}
	uint8_t le[2];
	uint16_t n = MIN(s->wLength, cs == CS_MUTE ? 1u : 2u);
	struct net_buf *b = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c), n);

	if (b == NULL) {
		return NULL;
	}
	sys_put_le16((uint16_t)v, le);
	net_buf_add_mem(b, le, n);
	return b;
}

static int uac_to_dev(struct usbd_class_data *c, const struct usb_setup_packet *s,
		      const struct net_buf *b)
{
	uint8_t cs;

	ARG_UNUSED(c);
	if (!fu_req(s, &cs) || s->bRequest != REQ_SET_CUR || b == NULL) {
		return -ENOTSUP;
	}
	if (cs == CS_MUTE && b->len >= 1) {
		mute = b->data[0] != 0;
	} else if (cs == CS_VOLUME && b->len >= 2) {
		vol = CLAMP((int16_t)sys_get_le16(b->data), VOL_MIN, VOL_MAX);
	} else {
		return -EINVAL;
	}
	sp1ll_usb.vol = vol;
	sp1ll_usb.mute = mute;
	sp1ll_usb_gain(gain_q16());
	return 0;
}

static int uac_init(struct usbd_class_data *c)
{
	uac = c;
	ac_header[8] = as_if0.bInterfaceNumber;
	ac_header[9] = ms_if.bInterfaceNumber;
	return 0;
}

static const void *uac_get_desc(struct usbd_class_data *c, const enum usbd_speed speed)
{
	ARG_UNUSED(c);
	return speed == USBD_SPEED_FS ? uac_desc : NULL;
}

static const struct usbd_class_api uac_api = {
	.request = uac_request,
	.update = uac_update,
	.control_to_host = uac_to_host,
	.control_to_dev = uac_to_dev,
	.enable = uac_enable,
	.disable = uac_disable,
	.suspended = uac_disable,
	.resumed = uac_resumed,
	.init = uac_init,
	.get_desc = uac_get_desc,
};
USBD_DEFINE_CLASS(sp1ll_uac, &uac_api, NULL, NULL);

/* ---- the device ---- */

USBD_DEVICE_DEFINE(sp1ll_usbd, DEVICE_DT_GET(DT_NODELABEL(zephyr_udc0)), CONFIG_SP1LL_USB_VID,
		   CONFIG_SP1LL_USB_PID);
USBD_DESC_LANG_DEFINE(sp1ll_lang);
USBD_DESC_MANUFACTURER_DEFINE(sp1ll_mfr, "Zephyr Project");
USBD_DESC_PRODUCT_DEFINE(sp1ll_product, "sp-1ll");
IF_ENABLED(CONFIG_HWINFO, (USBD_DESC_SERIAL_NUMBER_DEFINE(sp1ll_sn)));
USBD_CONFIGURATION_DEFINE(sp1ll_cfg, 0, 125, NULL); /* bus powered, 250 mA (as the console was) */

static void usb_msg(struct usbd_context *ctx, const struct usbd_msg *m)
{
	ARG_UNUSED(ctx);
	if (m->type == USBD_MSG_VBUS_REMOVED || m->type == USBD_MSG_RESET) {
		stream(false);
		sp1ll_usb.con = false; /* the class keeps the last DTR: gone with the host */
	} else if (m->type == USBD_MSG_CDC_ACM_CONTROL_LINE_STATE) {
		uint32_t dtr = 0;

		(void)uart_line_ctrl_get(m->dev, UART_LINE_CTRL_DTR, &dtr);
		sp1ll_usb.con = dtr;
	}
}

int sp1ll_usb_start(void)
{
	struct usbd_desc_node *const d[] = {
		&sp1ll_lang, &sp1ll_mfr, &sp1ll_product,
		IF_ENABLED(CONFIG_HWINFO, (&sp1ll_sn,))
	};
	int rc = 0;

	atomic_set(&midi_rx, 0);
	for (size_t i = 0; rc == 0 && i < ARRAY_SIZE(d); i++) {
		rc = usbd_add_descriptor(&sp1ll_usbd, d[i]);
	}
	rc = rc ? rc : usbd_add_configuration(&sp1ll_usbd, USBD_SPEED_FS, &sp1ll_cfg);
	rc = rc ? rc : usbd_register_class(&sp1ll_usbd, "cdc_acm_0", USBD_SPEED_FS, 1);
	rc = rc ? rc : usbd_register_class(&sp1ll_usbd, "sp1ll_uac", USBD_SPEED_FS, 1);
	/* the CDC ACM function has an IAD: the composite device class (as the serial backend) */
	rc = rc ? rc : usbd_device_set_code_triple(&sp1ll_usbd, USBD_SPEED_FS,
						    USB_BCC_MISCELLANEOUS, 0x02, 0x01);
	rc = rc ? rc : usbd_device_set_bcd_device(&sp1ll_usbd, CONFIG_SP1LL_USB_BCD);
	rc = rc ? rc : usbd_msg_register_cb(&sp1ll_usbd, usb_msg);
	rc = rc ? rc : usbd_init(&sp1ll_usbd);
	rc = rc ? rc : usbd_enable(&sp1ll_usbd);
	return rc;
}

bool sp1ll_usb_poll(bool armed)
{
	bool want = armed && atomic_get(&open);

	if (want && !atomic_get(&rx)) {
		atomic_set(&rx, 1);
		iso_arm();
		sof_irq(true);
	} else if (!want && atomic_get(&rx)) {
		atomic_clear(&rx);
		sof_irq(false); /* a queued buffer waits; the stack aborts it at alternate 0 */
	}
	sp1ll_usb.rx = atomic_get(&rx);
	return atomic_get(&open);
}
