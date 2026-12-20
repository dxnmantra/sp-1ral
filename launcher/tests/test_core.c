/*
 * Host test for launcher/src/core.c. Run: launcher/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sprl/status.h>
#include "../src/core.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

static void hex(const char *s, uint8_t *out)
{
	for (int i = 0; i < 32; i++) {
		sscanf(s + 2 * i, "%2hhx", &out[i]);
	}
}

static bool sha_is(const void *d, size_t n, const char *want_hex)
{
	uint8_t got[32], want[32];

	lk_sha256(d, n, got);
	hex(want_hex, want);
	return memcmp(got, want, 32) == 0;
}

static uint8_t big[1000000];

static void test_hashes(void)
{
	CHECK(lk_crc32("123456789", 9) == 0xCBF43926u);
	CHECK(lk_crc32_update(lk_crc32("1234", 4), "56789", 5) == 0xCBF43926u);
	CHECK(lk_crc32("", 0) == 0 && lk_crc32_update(0xCBF43926u, "", 0) == 0xCBF43926u);

	/* FIPS 180-4 / NIST CAVP examples */
	CHECK(sha_is("", 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
	CHECK(sha_is("abc", 3, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	const char *m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"; /* 56 B */

	CHECK(sha_is(m, strlen(m), "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
	const char *m896 = "abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmn"
			   "hijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu"; /* 112 B */

	CHECK(sha_is(m896, strlen(m896),
		     "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1"));
	memset(big, 'a', sizeof(big)); /* one million 'a' */
	CHECK(sha_is(big, sizeof(big),
		     "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
	/* 839,680 B (a near-full app slot) vs Python hashlib */
	for (size_t i = 0; i < 839680; i++) {
		big[i] = (uint8_t)(i * 131 + 7);
	}
	CHECK(sha_is(big, 839680,
		     "f0e41dc8d8939ddf4db1cd8d69377742d15b6b6e16ec3cc4fb3e91bd504a7fc8"));
	/* crc32 vs Python zlib.crc32: whole buffer, an unaligned odd-length run, and streamed
	 * in odd chunks (word path + byte tail at every alignment)
	 */
	CHECK(lk_crc32(big, 839680) == 0x8de63fb7u);
	CHECK(lk_crc32(big + 1, 100003) == 0x7d552134u);
	for (size_t chunk = 1; chunk < 12; chunk++) {
		uint32_t c = 0;

		for (size_t off = 0; off < 100003; off += chunk) {
			c = lk_crc32_update(c, big + 1 + off, 100003 - off < chunk ? 100003 - off : chunk);
		}
		CHECK(c == 0x7d552134u);
	}
	/* streaming in odd chunks == one shot, every tail length around a block */
	for (size_t len = 100; len < 300; len += 7) {
		for (size_t chunk = 1; chunk < 140; chunk += 23) {
			struct lk_sha256 c;
			uint8_t a[32], b[32];

			lk_sha256_init(&c);
			for (size_t off = 0; off < len; off += chunk) {
				lk_sha256_update(&c, big + off, len - off < chunk ? len - off : chunk);
			}
			lk_sha256_final(&c, a);
			lk_sha256(big, len, b);
			CHECK(!memcmp(a, b, 32));
		}
	}
}

static struct sprl_image_header good_header(void)
{
	struct sprl_image_header h;

	memset(&h, 0, sizeof(h));
	memcpy(h.magic, SPRL_IMG_MAGIC, 8);
	h.abi = SPRL_ABI;
	h.hdr_size = SPRL_IMG_HDR_SIZE;
	h.load_addr = SPRL_APP_ADDR;
	h.image_size = 100000;
	strcpy(h.name, "test");
	h.crc32 = lk_crc32(&h, 252);
	return h;
}

static void test_header(void)
{
	struct sprl_image_header h = good_header(), b;

	CHECK(lk_header_ok(&h));
#define RESEAL(stmt)                                                                      \
	b = h;                                                                            \
	stmt;                                                                             \
	b.crc32 = lk_crc32(&b, 252)
#define BAD(stmt)                                                                         \
	RESEAL(stmt);                                                                     \
	CHECK(!lk_header_ok(&b))
#define GOOD(stmt)                                                                        \
	RESEAL(stmt);                                                                     \
	CHECK(lk_header_ok(&b))
	BAD(b.magic[7] = '2');
	BAD(b.abi = 2);
	BAD(b.hdr_size = 512);
	BAD(b.load_addr = 0x20000);
	BAD(b.image_size = 0);
	BAD(b.image_size = 8); /* no room for the two vector words + code */
	GOOD(b.image_size = 9);
	BAD(b.image_size = SPRL_APP_SIZE + 1);
	GOOD(b.image_size = SPRL_APP_SIZE);
	/* Flags and every reserved byte must be 0 */
	BAD(b.flags = 1);
	BAD(b.flags = 0x80000000u);
	BAD(b.reserved[0] = 1);
	BAD(b.reserved[146] = 0x80);
	GOOD(b.led_icon = 0xFF);
	b = h;
	b.name[0] ^= 1; /* corrupted byte, stale crc */
	CHECK(!lk_header_ok(&b));
}

static void test_vectors(void)
{
	uint32_t v[2];

#define VEC(sp, pc, ok)                                                                   \
	v[0] = sp;                                                                        \
	v[1] = pc;                                                                        \
	CHECK(lk_vectors_ok(v, 0x30000, 0x1000) == ok)
	VEC(0x20010000, 0x30101, true);
	VEC(0x2003FF00, 0x30001, true);  /* top of allowed RAM */
	VEC(0x2003FF04, 0x30101, false); /* SP in the handoff block */
	VEC(0x20000000, 0x30101, false);
	VEC(0xFFFFFFFF, 0xFFFFFFFF, false); /* erased */
	VEC(0x20010000, 0x30100, false); /* not Thumb */
	VEC(0x20010000, 0x31001, false); /* past the image */
	VEC(0x20010000, 0x20101, false); /* in the launcher */
}

static uint8_t app[64 * 1024];
static int nfeed;

static void count_feed(void)
{
	nfeed++;
}

/* SDK app tag at 0x100 (CONTRACTS §3a), image_size = size, crc over the image, field = 0. */
static void seal_img(uint8_t *img, uint32_t size)
{
	struct sprl_app_tag t = {SPRL_TAG_MAGIC, SPRL_ABI, sizeof(t), size, 0};

	memcpy(img + SPRL_TAG_OFF, &t, sizeof(t));
	t.crc32 = lk_crc32(img, size);
	memcpy(img + SPRL_TAG_OFF, &t, sizeof(t));
}

static void set_tag(uint8_t *img, uint32_t magic, uint16_t abi, uint16_t size, uint32_t isize)
{
	struct sprl_app_tag t = {magic, abi, size, isize, 0};

	memcpy(img + SPRL_TAG_OFF, &t, sizeof(t));
	t.crc32 = lk_crc32(img, isize < sizeof(app) ? isize : sizeof(app));
	memcpy(img + SPRL_TAG_OFF, &t, sizeof(t));
}

static void test_tag(void)
{
	/* Python parity: the same bytes sealed by tools/sprl_pack.py seal -> crc 0xa9916673 */
	uint8_t img[0x200];
	uint32_t vec[2] = {0x20010000, 0x30101};

	for (uint32_t i = 0; i < sizeof(img); i++) {
		img[i] = (uint8_t)(i * 7 + 3);
	}
	memcpy(img, vec, 8);
	set_tag(img, SPRL_TAG_MAGIC, SPRL_ABI, 16, sizeof(img));
	CHECK(lk_tag_size(img, NULL) == sizeof(img));
	CHECK(!memcmp(img + SPRL_TAG_OFF + 12, "\x73\x66\x91\xa9", 4));

	memset(app, 0x5A, sizeof(app));
	memcpy(app, vec, 8);
	seal_img(app, sizeof(app));
	nfeed = 0;
	CHECK(lk_tag_size(app, count_feed) == sizeof(app));
	CHECK(nfeed >= (int)(sizeof(app) / LK_PAGE)); /* fed per 4 KB of crc */
	CHECK(lk_tag_size(app, NULL) == sizeof(app));
	/* every field checked */
	set_tag(app, SPRL_TAG_MAGIC ^ 1, SPRL_ABI, 16, sizeof(app));
	CHECK(lk_tag_size(app, NULL) == 0);
	set_tag(app, SPRL_TAG_MAGIC, 2, 16, sizeof(app));
	CHECK(lk_tag_size(app, NULL) == 0);
	set_tag(app, SPRL_TAG_MAGIC, SPRL_ABI, 64, sizeof(app)); /* a handoff/lstate-sized header */
	CHECK(lk_tag_size(app, NULL) == 0);
	set_tag(app, SPRL_TAG_MAGIC, SPRL_ABI, 16, 0); /* linked, never sealed */
	CHECK(lk_tag_size(app, NULL) == 0);
	set_tag(app, SPRL_TAG_MAGIC, SPRL_ABI, 16, SPRL_TAG_OFF + 16); /* ends at the tag */
	CHECK(lk_tag_size(app, NULL) == 0);
	set_tag(app, SPRL_TAG_MAGIC, SPRL_ABI, 16, SPRL_TAG_OFF + 17);
	CHECK(lk_tag_size(app, NULL) == SPRL_TAG_OFF + 17);
	CHECK(lk_tag_size(app, NULL) != 0);
	memset(app + SPRL_TAG_OFF + 16, 0, 1); /* the one byte after the tag is covered */
	CHECK(lk_tag_size(app, NULL) == 0);
	/* bad crc: any image byte, the crc field itself; bytes past image_size don't count */
	seal_img(app, sizeof(app) - 100);
	CHECK(lk_tag_size(app, NULL) == sizeof(app) - 100);
	app[sizeof(app) - 1] ^= 1;
	CHECK(lk_tag_size(app, NULL) == sizeof(app) - 100);
	app[sizeof(app) - 101] ^= 1;
	CHECK(lk_tag_size(app, NULL) == 0);
	app[sizeof(app) - 101] ^= 1;
	app[0] ^= 1;
	CHECK(lk_tag_size(app, NULL) == 0);
	app[0] ^= 1;
	app[SPRL_TAG_OFF + 12] ^= 1;
	CHECK(lk_tag_size(app, NULL) == 0);
	app[SPRL_TAG_OFF + 12] ^= 1;
	CHECK(lk_tag_size(app, NULL) == sizeof(app) - 100);
}

/* R3-05a: image_size past the slot is refused before any read past it. img_old is
 * exactly SPRL_APP_SIZE (ASan redzone after it): without the bound the crc loop overruns.
 */
static uint8_t img_old[SPRL_APP_SIZE], img_new[SPRL_APP_SIZE];

static void test_tag_bound(void)
{
	const uint32_t big_sizes[] = {SPRL_APP_SIZE + 1, 0xFFFFFFFFu};

	memset(img_old, 0x5A, sizeof(img_old));
	seal_img(img_old, SPRL_APP_SIZE);
	CHECK(lk_tag_size(img_old, NULL) == SPRL_APP_SIZE); /* the full slot is fine */
	for (size_t i = 0; i < sizeof(big_sizes) / sizeof(big_sizes[0]); i++) {
		set_tag(img_old, SPRL_TAG_MAGIC, SPRL_ABI, 16, big_sizes[i]);
		CHECK(lk_tag_size(img_old, NULL) == 0);
	}
}

/* lk_tag_chk (streamed) == lk_tag_size (mapped) for any chunking */
static void test_tag_chk(void)
{
	static const uint32_t chunks[] = {1, 3, 12, 255, 256, 257, 4096};

	for (int k = 0; k < 3; k++) {
		memset(app, 0x33, sizeof(app));
		seal_img(app, 40000);
		if (k == 1) {
			app[SPRL_TAG_OFF + 13] ^= 1; /* crc field */
		} else if (k == 2) {
			app[SPRL_TAG_OFF + 1] ^= 1; /* magic */
		}
		for (size_t c = 0; c < sizeof(chunks) / sizeof(chunks[0]); c++) {
			struct lk_tag_chk tc = {0};

			for (uint32_t off = 0; off < 40000; off += chunks[c]) {
				lk_tag_chk_update(&tc, app + off,
						  40000 - off < chunks[c] ? 40000 - off : chunks[c]);
			}
			CHECK(lk_tag_chk_ok(&tc, 40000) == (lk_tag_size(app, NULL) == 40000));
			CHECK(lk_tag_chk_ok(&tc, 40000) == (k == 0));
			CHECK(!lk_tag_chk_ok(&tc, 39999)); /* fed length must match */
		}
	}
}

static void test_app_ok(void)
{
	struct sprl_lstate s, erased;
	uint32_t vec[2] = {0x20020000, 0x30201};

	memset(app, 0x5A, sizeof(app));
	memcpy(app, vec, 8);
	seal_img(app, sizeof(app) - 123);
	memset(&s, 0, sizeof(s));
	LK_LSTATE_SIZE(&s) = sizeof(app) - 123;
	lk_lstate_seal(&s);

	CHECK(lk_lstate_ok(&s));
	CHECK(lk_app_ok(&s, app, NULL));
	/* install in progress -> never a jump */
	LK_LSTATE_PENDING(&s) = LK_PENDING;
	lk_lstate_seal(&s);
	CHECK(!lk_app_ok(&s, app, NULL));
	LK_LSTATE_PENDING(&s) = 0;
	lk_lstate_seal(&s);
	/* stale record (bundle flash over an install): lstate size != tag size -> menu */
	LK_LSTATE_SIZE(&s) = sizeof(app) - 124;
	lk_lstate_seal(&s);
	CHECK(!lk_app_ok(&s, app, NULL));
	LK_LSTATE_SIZE(&s) = 0; /* an old size-0 ADOPTED record */
	lk_lstate_seal(&s);
	CHECK(!lk_app_ok(&s, app, NULL));
	LK_LSTATE_SIZE(&s) = sizeof(app) - 123;
	lk_lstate_seal(&s);
	/* reset handler past the tag's image_size (sealed that way) -> no boot */
	seal_img(app, 0x200);
	LK_LSTATE_SIZE(&s) = 0x200;
	lk_lstate_seal(&s);
	CHECK(!lk_app_ok(&s, app, NULL));
	seal_img(app, 0x202);
	LK_LSTATE_SIZE(&s) = 0x202;
	lk_lstate_seal(&s);
	CHECK(lk_app_ok(&s, app, NULL));
	/* corruption after a verified install -> no boot */
	seal_img(app, sizeof(app));
	LK_LSTATE_SIZE(&s) = sizeof(app);
	lk_lstate_seal(&s);
	CHECK(lk_app_ok(&s, app, NULL));
	app[40000] ^= 0x10;
	CHECK(!lk_app_ok(&s, app, NULL));
	app[40000] ^= 0x10;
	/* bad vectors under a good tag -> no boot */
	vec[0] = 0x2003FF04;
	memcpy(app, vec, 8);
	seal_img(app, sizeof(app));
	CHECK(!lk_app_ok(&s, app, NULL));
	vec[0] = 0x20020000;
	memcpy(app, vec, 8);
	seal_img(app, sizeof(app));
	/* erased vector page -> no boot */
	memset(app, 0xFF, 4096);
	CHECK(!lk_app_ok(&s, app, NULL));
	/* No lstate (erased page) and erased vectors -> no boot. */
	memset(&erased, 0xFF, sizeof(erased));
	CHECK(!lk_lstate_ok(&erased));
	CHECK(!lk_app_ok(&erased, app, NULL));
	/* No lstate, valid tag (app flashed another way: bundle, debugger) -> boot. */
	memset(app, 0x5A, 4096);
	memcpy(app, vec, 8);
	seal_img(app, sizeof(app));
	CHECK(lk_app_ok(&erased, app, NULL));
	CHECK(lk_app_ok(NULL, app, NULL));
	/* No lstate + sane vectors but no tag -> no boot */
	memset(app + SPRL_TAG_OFF, 0x5A, sizeof(struct sprl_app_tag));
	CHECK(lk_vectors_ok(vec, SPRL_APP_ADDR, SPRL_APP_SIZE)); /* the old rule said yes */
	CHECK(!lk_app_ok(NULL, app, NULL) && !lk_app_ok(&erased, app, NULL));
	seal_img(app, sizeof(app));
	/* lstate fields: each checked */
	struct sprl_lstate b = s;

	b.abi = 2;
	b.crc32 = lk_crc32(&b, 60) ^ SPRL_LSTATE_CRC_XOR;
	CHECK(!lk_lstate_ok(&b));
	b = s;
	b.size = 128;
	b.crc32 = lk_crc32(&b, 60) ^ SPRL_LSTATE_CRC_XOR;
	CHECK(!lk_lstate_ok(&b));
	b = s;
	b.magic ^= 1;
	b.crc32 = lk_crc32(&b, 60) ^ SPRL_LSTATE_CRC_XOR;
	CHECK(!lk_lstate_ok(&b));
	b = s;
	b.swap_count ^= 1; /* corrupted byte, stale crc */
	CHECK(!lk_lstate_ok(&b));
	/* A block sealed the handoff way (plain crc, same magic) is never an lstate */
	b = s;
	b.crc32 = lk_crc32(&b, 60);
	CHECK(!lk_lstate_ok(&b));
	b.crc32 ^= SPRL_LSTATE_CRC_XOR;
	CHECK(lk_lstate_ok(&b));
}

/* Stock TE firmware is linked at 0x20000 and runs past 0x30000 (~264 KB). Flash the
 * launcher alone over it and 0x30000 is the middle of TE code: a literal pool there can
 * look like a vector table. No tag -> menu, whatever the vectors say.
 */
static void test_stock_leftover(void)
{
	struct lk_inputs in = {0};
	uint32_t slot, w[2] = {0x20007F00, 0x00031235}; /* RAM address + Thumb function ptr */

	for (uint32_t i = 0; i < sizeof(app); i++) {
		app[i] = (uint8_t)(i * 31 + (i >> 7)); /* "code" */
	}
	memcpy(app, w, 8);
	CHECK(lk_vectors_ok(w, SPRL_APP_ADDR, SPRL_APP_SIZE)); /* passes the old check */
	CHECK(!lk_app_ok(NULL, app, NULL));
	in.app_ok = lk_app_ok(NULL, app, NULL);
	in.resetreas = LK_RR_OFF; /* Function wake: 0 alone would be power loss */
	CHECK(lk_decide(&in, &slot) == LK_MENU);
	/* even a stray "SPRL" with the right abi/size there needs the crc too */
	set_tag(app, SPRL_TAG_MAGIC, SPRL_ABI, 16, 0x8000);
	app[0x7FFF] ^= 1;
	CHECK(!lk_app_ok(NULL, app, NULL));
}

static void test_flash_guard(void)
{
	CHECK(!lk_flash_range_ok(0x00000, 0x1000));
	CHECK(!lk_flash_range_ok(0x1F000, 0x1000));
	CHECK(!lk_flash_range_ok(0x20000, 0x1000)); /* launcher */
	CHECK(!lk_flash_range_ok(0x2E000, 0x1000)); /* launcher, last code page */
	CHECK(!lk_flash_range_ok(0x2EFFF, 2));      /* launcher code into lstate */
	CHECK(LK_LSTATE_ADDR == 0x2F000);
	CHECK(lk_flash_range_ok(0x2F000, 0x1000));  /* lstate */
	CHECK(!lk_flash_range_ok(0x2F000, 0x2000)); /* straddles into the slot */
	CHECK(lk_flash_range_ok(0x30000, 0x1000));
	CHECK(lk_flash_range_ok(0xFC000, 0x1000));
	CHECK(!lk_flash_range_ok(0xFC000, 0x1001)); /* into app settings */
	CHECK(!lk_flash_range_ok(0xFD000, 0x1000)); /* app settings */
	CHECK(!lk_flash_range_ok(0xFE000, 0x1000)); /* foreign data before any launcher ran */
	CHECK(!lk_flash_range_ok(0xFE000, 1));
	CHECK(!lk_flash_range_ok(0xFF000, 0x1000)); /* reserved */
	CHECK(!lk_flash_range_ok(0xFFFFF000, 0x2000)); /* wraps */
	CHECK(!lk_flash_range_ok(0x30000, 0));
}

static void test_decide(void)
{
	struct lk_inputs in;
	uint32_t slot;

#define D(want, ...)                                                                      \
	in = (struct lk_inputs){__VA_ARGS__};                                             \
	slot = 99;                                                                        \
	CHECK(lk_decide(&in, &slot) == want)
	const uint32_t SREQ = LK_RR_SREQ, DOG = LK_RR_DOG, LOCKUP = LK_RR_LOCKUP;
	const uint32_t OFF = LK_RR_OFF, VBUS = LK_RR_VBUS, DIF = LK_RR_DIF;
	const uint8_t MENU = SPRL_GPREGRET2_OPEN_MENU, SLOT0 = SPRL_GPREGRET2_BOOT_SLOT;

	/* Power loss (power-on / brownout reset, RESETREAS 0): an app may have been cut off
	 * mid-run -> safe menu, never the app. DIF (debugger) alone counts the same; the
	 * combo still gets the menu (safe: idle powers off).
	 */
	D(LK_MENU_SAFE, .app_ok = true);
	D(LK_MENU_SAFE, .app_ok = false);
	D(LK_MENU_SAFE, .app_ok = true, .menu_combo = true);
	D(LK_MENU_SAFE, .resetreas = DIF, .app_ok = true);
	/* Function wake from SYSTEM_OFF = normal boot */
	D(LK_BOOT_APP, .resetreas = OFF, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = OFF | DIF, .app_ok = true);
	D(LK_MENU, .resetreas = OFF, .app_ok = false);
	D(LK_MENU, .resetreas = OFF, .app_ok = true, .menu_combo = true);
	/* app rebooting itself (SREQ, no code) -> the app again */
	D(LK_BOOT_APP, .resetreas = SREQ, .app_ok = true);
	/* GPREGRET2 after a plain soft reset */
	D(LK_MENU, .resetreas = SREQ, .gpregret2 = MENU, .app_ok = true);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = SLOT0 + 5, .app_ok = true);
	CHECK(slot == 5);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = 0x9F);
	CHECK(slot == 31);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = 0xD0); /* second range */
	CHECK(slot == 32);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = 0xEF);
	CHECK(slot == 63);
	D(LK_INSTALL_SLOT, .resetreas = SREQ | DIF, .gpregret2 = SLOT0); /* debugger on */
	CHECK(slot == 0);
	/* range edges: not slot requests */
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xA0, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xCF, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xF0, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = SLOT0 - 1, .app_ok = true);
	/* encode/decode round trip, every slot; nothing else decodes */
	for (uint32_t n = 0; n < LK_SLOTS; n++) {
		CHECK(sprl_gpregret2_slot(sprl_gpregret2_boot_slot(n)) == (int)n);
	}
	int codes = 0;

	for (uint32_t g = 0; g < 256; g++) {
		codes += sprl_gpregret2_slot((uint8_t)g) >= 0;
	}
	CHECK(codes == (int)LK_SLOTS);
	/* old v1 BOOT_SLOT base 0x60+n and the looper's 'm' (0x6D): not ours */
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0x6D, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0x60, .app_ok = true);
	/* GPREGRET2 ignored without SREQ (power-on / pin reset) */
	D(LK_MENU_SAFE, .resetreas = 0, .gpregret2 = SLOT0 + 1, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = OFF, .gpregret2 = SLOT0 + 1, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = LK_RR_RESETPIN, .gpregret2 = MENU, .app_ok = true);
	/* ... and with SREQ plus anything abnormal: stale SREQ + crash -> crash menu */
	D(LK_MENU_SAFE, .resetreas = SREQ | DOG, .gpregret2 = SLOT0 + 13, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = SREQ | LOCKUP, .gpregret2 = MENU, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ | OFF, .gpregret2 = SLOT0, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ | LK_RR_RESETPIN, .gpregret2 = SLOT0, .app_ok = true);
	/* other firmwares' codes are ignored */
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xA6, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xB2, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xB3, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .gpregret2 = 0xC1, .app_ok = true);
	/* Watchdog / lock-up / SDK fatal -> menu, idle powers off */
	D(LK_MENU_SAFE, .resetreas = DOG, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = LOCKUP, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = DOG | LOCKUP, .app_ok = false);
	D(LK_MENU_SAFE, .resetreas = SREQ, .gpregret2 = SPRL_GPREGRET2_FAULT, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = DOG, .menu_combo = true, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = DOG, .ram_valid = true, .ram_request = SPRL_REQ_BOOT_SLOT,
	  .ram_arg = 1, .app_ok = true);
	/* SDK dead-man (Function held 8 s -> WDT reset): GPREGRET2 reads 0 after a WDT reset
	 * on hardware, Function may still be down; RESETREAS.DOG alone -> safe menu, never the app.
	 * Also with a stale BOOT_SLOT / OPEN_MENU the app left behind.
	 */
	D(LK_MENU_SAFE, .resetreas = DOG, .gpregret2 = 0, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = DOG | OFF, .gpregret2 = 0, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = DOG, .gpregret2 = SLOT0 + 7, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = DOG, .gpregret2 = MENU, .app_ok = true);
	/* The fast path refused LAUNCH (any RESETREAS) -> menu, never relaunch */
	D(LK_MENU_SAFE, .resetreas = SREQ, .gpregret2 = SPRL_GPREGRET2_REFUSED, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = 0, .gpregret2 = SPRL_GPREGRET2_REFUSED, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = SREQ, .gpregret2 = SPRL_GPREGRET2_LAUNCH, .app_ok = true);
	/* USB plug-in from SYSTEM_OFF -> charge standby; Function wake boots */
	D(LK_CHARGE, .resetreas = VBUS, .app_ok = true);
	D(LK_CHARGE, .resetreas = VBUS, .app_ok = true, .menu_combo = true);
	/* ... but a crash during a charge wake wins: DOG/LOCKUP/FAULT before VBUS */
	D(LK_MENU_SAFE, .resetreas = VBUS | DOG, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = VBUS | LOCKUP, .app_ok = true);
	D(LK_MENU_SAFE, .resetreas = VBUS | SREQ, .gpregret2 = SPRL_GPREGRET2_FAULT, .app_ok = true);
	D(LK_BOOT_APP, .resetreas = VBUS | OFF, .app_ok = true);
	D(LK_CHARGE, .resetreas = VBUS | SREQ, .gpregret2 = MENU, .app_ok = true);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = SLOT0 + 2); /* real request */
	/* RAM block, best effort, same soft-reset gate */
	D(LK_MENU, .resetreas = SREQ, .ram_valid = true, .ram_request = SPRL_REQ_OPEN_MENU,
	  .app_ok = true);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .ram_valid = true,
	  .ram_request = SPRL_REQ_BOOT_SLOT, .ram_arg = 3);
	CHECK(slot == 3);
	D(LK_MENU, .resetreas = SREQ, .ram_valid = true, .ram_request = SPRL_REQ_BOOT_SLOT,
	  .ram_arg = 64, .app_ok = true);
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .ram_valid = true,
	  .ram_request = SPRL_REQ_BOOT_SLOT, .ram_arg = 63);
	CHECK(slot == 63);
	D(LK_MENU_SAFE, .resetreas = 0, .ram_valid = true, .ram_request = SPRL_REQ_OPEN_MENU,
	  .app_ok = true); /* stale block after a power-on: power loss rule */
	D(LK_BOOT_APP, .resetreas = OFF, .ram_valid = true, .ram_request = SPRL_REQ_OPEN_MENU,
	  .app_ok = true); /* stale block after a Function wake */
	D(LK_BOOT_APP, .resetreas = SREQ, .ram_valid = false, .ram_request = SPRL_REQ_OPEN_MENU,
	  .app_ok = true);
	D(LK_BOOT_APP, .resetreas = SREQ, .ram_valid = true, .ram_request = SPRL_REQ_NONE,
	  .app_ok = true);
	/* GPREGRET2 wins over the RAM block */
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = SLOT0 + 2, .ram_valid = true,
	  .ram_request = SPRL_REQ_OPEN_MENU);
	CHECK(slot == 2);
	/* explicit request wins over the combo */
	D(LK_INSTALL_SLOT, .resetreas = SREQ, .gpregret2 = SLOT0, .menu_combo = true);
	/* interrupted copy: app_ok false -> menu, never a jump */
	D(LK_MENU, .resetreas = SREQ, .app_ok = false);

	/* codes main consumes vs leaves for other firmwares */
	{
		struct lk_inputs f = {.resetreas = SREQ, .gpregret2 = SPRL_GPREGRET2_FAULT};
		struct lk_inputs e = {.resetreas = SREQ, .gpregret2 = MENU};
		struct lk_inputs d = {.resetreas = DOG, .gpregret2 = SPRL_GPREGRET2_FAULT};

		CHECK(lk_boot_reason(&f) == (SREQ | SPRL_BOOT_FAULT));
		CHECK(lk_boot_reason(&e) == SREQ); /* an exit: no fault bit */
		CHECK(lk_boot_reason(&d) == DOG);  /* FAULT counts with SREQ only (§2a) */
	}
	CHECK(lk_gpregret2_ours(MENU) && lk_gpregret2_ours(SLOT0) && lk_gpregret2_ours(0x9F));
	CHECK(lk_gpregret2_ours(0xD0) && lk_gpregret2_ours(0xEF));
	CHECK(lk_gpregret2_ours(SPRL_GPREGRET2_LAUNCH) && lk_gpregret2_ours(SPRL_GPREGRET2_REFUSED) &&
	      lk_gpregret2_ours(SPRL_GPREGRET2_FAULT));
	CHECK(!lk_gpregret2_ours(0) && !lk_gpregret2_ours(0xA0) && !lk_gpregret2_ours(0xCF) &&
	      !lk_gpregret2_ours(0xF0) && !lk_gpregret2_ours(0x6D));
	/* None of ours collides with a code another firmware writes (CONTRACTS §2a,
	 * incl. the spike's own 0xC0-0xC3) or the DFU magic high bytes 0x7E / 0x1A
	 */
	static const uint8_t foreign[] = {0x3F, 0x41, 0x49, 0x4D, 0x53, 0x6D, 0xA4, 0xA5, 0xA6,
					  0xA7, 0xA8, 0xA9, 0xAA, 0xB0, 0xB1, 0xB2, 0xB3, 0xB4,
					  0xB5, 0xC0, 0xC1, 0xC2, 0xC3, 0x7E, 0x1A};
	for (size_t i = 0; i < sizeof(foreign); i++) {
		CHECK(!lk_gpregret2_ours(foreign[i]));
	}
}

/* ---- install, against a fake flash + fake eMMC ---- */

#define MiB (1024u * 1024u)
static uint8_t fl[MiB];       /* internal flash */
static uint8_t mmc[2 * MiB];  /* eMMC: slot under test at lba 0 */
static uint8_t snap_fl[MiB];
static uint8_t iobuf[LK_IO_BUF];
static int ops, cut_at, reads, read_fail_at, flip_write_at, feeds;
static bool cut, lstate_write_ignored, erase_back_half;

static const uint8_t *f_map(uint32_t a)
{
	return fl + a;
}

static int f_erase(uint32_t a)
{
	CHECK(lk_flash_range_ok(a, LK_PAGE) && a % LK_PAGE == 0);
	if (cut) {
		return -EIO;
	}
	if (ops++ == cut_at) { /* power cut half way through the erase: which half */
		memset(fl + a + (erase_back_half ? LK_PAGE / 2 : 0), 0xFF, LK_PAGE / 2);
		cut = true;
		return -EIO;
	}
	memset(fl + a, 0xFF, LK_PAGE);
	return 0;
}

/* NOR: programming can only clear bits. */
static int f_write(uint32_t a, const void *d, uint32_t len)
{
	const uint8_t *p = d;

	CHECK(lk_flash_range_ok(a, len));
	if (cut) {
		return -EIO;
	}
	if (lstate_write_ignored && a == LK_LSTATE_ADDR) {
		return 0; /* e.g. an ACL/BPROT region: the NVMC silently drops it */
	}
	int n = ops == cut_at ? (int)len / 2 : (int)len;

	for (int i = 0; i < n; i++) {
		fl[a + i] &= p[i];
	}
	if (ops == flip_write_at) {
		fl[a + len - 1] = (uint8_t)~p[len - 1]; /* a byte that didn't take */
	}
	if (ops++ == cut_at) {
		cut = true;
		return -EIO;
	}
	return 0;
}

static int f_read(uint32_t lba, uint8_t *b, uint32_t n)
{
	if (cut || reads++ == read_fail_at) {
		return -EIO;
	}
	memcpy(b, mmc + lba * LK_BLOCK, n * LK_BLOCK);
	return 0;
}

static void f_feed(void)
{
	feeds++;
}

/* progress: calls, last report, any step that wasn't +1 or any total change */
static uint32_t prog_calls, prog_done, prog_total, prog_bad;

static void f_progress(uint32_t done, uint32_t total)
{
	if (done != prog_done + 1 || (prog_calls && total != prog_total) || done > total) {
		prog_bad++;
	}
	prog_calls++;
	prog_done = done;
	prog_total = total;
}

static void prog_reset(void)
{
	prog_calls = prog_done = prog_total = prog_bad = 0;
}

static const struct lk_io fio = {f_map, f_erase, f_write, f_read, f_feed, f_progress};

static void make_image(uint8_t *img, uint32_t size, uint32_t seed)
{
	uint32_t vec[2] = {0x20010000, SPRL_APP_ADDR + 0x201};

	for (uint32_t i = 0; i < size; i++) {
		img[i] = (uint8_t)(i * seed + (i >> 9));
	}
	memcpy(img, vec, 8);
	seal_img(img, size);
}

/* Library slot at lba 0 = header + image. */
static void put_slot(const uint8_t *img, uint32_t size)
{
	struct sprl_image_header h = good_header();

	h.image_size = size;
	lk_sha256(img, size, h.sha256);
	h.crc32 = lk_crc32(&h, 252);
	memset(mmc, 0, sizeof(mmc));
	memcpy(mmc, &h, sizeof(h));
	memcpy(mmc + SPRL_IMG_HDR_SIZE, img, size);
}

/* Flash with the old app installed: lstate (complete) or none (debugger flash). */
static void put_old(uint32_t size, bool with_lstate)
{
	struct sprl_lstate s;

	memset(fl, 0xFF, sizeof(fl));
	memcpy(fl + SPRL_APP_ADDR, img_old, size);
	if (with_lstate) {
		memset(&s, 0, sizeof(s));
		s.selected_slot = 7;
		s.swap_count = 4;
		lk_sha256(img_old, size, s.app_sha256);
		LK_LSTATE_SIZE(&s) = size;
		lk_lstate_seal(&s);
		memcpy(fl + LK_LSTATE_ADDR, &s, sizeof(s));
	}
}

static void reset_faults(void)
{
	ops = reads = feeds = 0;
	cut_at = read_fail_at = flip_write_at = -1;
	cut = lstate_write_ignored = false; /* erase_back_half: set by the caller */
}

#define LSTATE_FL ((const struct sprl_lstate *)(fl + LK_LSTATE_ADDR))
#define APP_FL    (fl + SPRL_APP_ADDR)

/* What the next boot would do with this flash: boot old, boot new, or not boot. Never
 * boot anything else (a half image).
 */
enum boot { B_NONE, B_OLD, B_NEW, B_HALF };
static enum boot boot_result(uint32_t old_size, uint32_t new_size)
{
	if (!lk_app_ok(LSTATE_FL, APP_FL, NULL)) {
		return B_NONE;
	}
	if (!memcmp(APP_FL, img_new, new_size)) {
		return B_NEW;
	}
	if (!memcmp(APP_FL, img_old, old_size)) {
		return B_OLD;
	}
	return B_HALF;
}

static void test_install(void)
{
	const uint32_t OLD = 40000, NEW = 70001; /* NEW: last page partial */
	int clean_ops, clean_reads, r;

	make_image(img_old, OLD, 13);
	make_image(img_new, NEW, 7);
	put_slot(img_new, NEW);

	for (int lst = 0; lst < 2; lst++) {
		/* clean install */
		put_old(OLD, lst);
		reset_faults();
		prog_reset();
		CHECK(lk_install(&fio, 3, 0, iobuf) == 0);
		/* copy progress: one step per page of each pass (hash, copy, verify), 1..54 */
		CHECK(prog_calls == 3 * 18 && prog_done == 3 * 18 && prog_total == 3 * 18 &&
		      prog_bad == 0);
		clean_ops = ops;
		clean_reads = reads;
		CHECK(boot_result(OLD, NEW) == B_NEW);
		CHECK(lk_lstate_ok(LSTATE_FL) && LSTATE_FL->selected_slot == 3 &&
		      LK_LSTATE_PENDING(LSTATE_FL) == 0 && LK_LSTATE_SIZE(LSTATE_FL) == NEW);
		CHECK(LSTATE_FL->swap_count == (lst ? 5u : 1u));
		CHECK(clean_ops == 2 * (2 + 18) + 1); /* lstate x2, 18 pages, page 0 in 2 writes */
		CHECK(feeds >= 18 + 17 + 18); /* verify pass, copy, flash sha: every page */
		/* tail past the image is erased (0xFF), as the boot sha assumes nothing else */
		CHECK(APP_FL[NEW] == 0xFF && APP_FL[18 * LK_PAGE - 1] == 0xFF);

		/* power cut at every erase/write; an interrupted erase leaves either half
		 * of the page erased (the NVMC gives no guarantee either way)
		 */
		int saw_old = 0, saw_none = 0, saw_new = 0, saw_dbl = 0;

		for (int k = 0; k < 2 * clean_ops; k++) {
			erase_back_half = k >= clean_ops;
			put_old(OLD, lst);
			reset_faults();
			cut_at = k % clean_ops;
			CHECK(lk_install(&fio, 3, 0, iobuf) != 0);
			r = boot_result(OLD, NEW);
			CHECK(r != B_HALF);
			saw_old += r == B_OLD;
			saw_none += r == B_NONE;
			saw_new += r == B_NEW;
			/* defence in depth: same flash with the lstate page lost -> the
			 * no-lstate fallback must not find a half image either. Includes the
			 * double fault (a page-0 erase cut that kept the vectors + a
			 * lost lstate): the tag crc catches it.
			 */
			memcpy(snap_fl, fl, sizeof(fl));
			memset(fl + LK_LSTATE_ADDR, 0xFF, LK_PAGE);
			r = boot_result(OLD, NEW);
			CHECK(r != B_HALF);
			saw_dbl += erase_back_half && r == B_NONE &&
				   !memcmp(APP_FL, img_old, LK_PAGE / 2); /* vectors + tag kept */
			memcpy(fl, snap_fl, sizeof(fl));
			/* ... and the retry after the cut always completes */
			reset_faults();
			CHECK(lk_install(&fio, 3, 0, iobuf) == 0 && boot_result(OLD, NEW) == B_NEW);
		}
		CHECK(saw_old > 0 && saw_none > 0 && saw_new > 0); /* all three phases hit */
		CHECK(saw_dbl > 0); /* the double fault was really produced */

		/* eMMC read error at every read */
		for (int k = 0; k < clean_reads; k++) {
			put_old(OLD, lst);
			memcpy(snap_fl, fl, sizeof(fl));
			reset_faults();
			read_fail_at = k;
			CHECK(lk_install(&fio, 3, 0, iobuf) == -EIO);
			r = boot_result(OLD, NEW);
			CHECK(r == B_OLD || r == B_NONE);
			if (k < clean_reads / 2) { /* header + verify pass: flash untouched */
				CHECK(!memcmp(fl, snap_fl, sizeof(fl)) && ops == 0);
			}
		}
	}

	/* Corrupt slot body (header fine) -> refused, the app survives untouched */
	put_old(OLD, true);
	memcpy(snap_fl, fl, sizeof(fl));
	mmc[SPRL_IMG_HDR_SIZE + NEW - 1] ^= 1;
	reset_faults();
	prog_reset();
	CHECK(lk_install(&fio, 3, 0, iobuf) == -EBADMSG);
	CHECK(ops == 0 && !memcmp(fl, snap_fl, sizeof(fl)));
	CHECK(prog_calls == 18 && prog_done == 18 && prog_total == 54 && prog_bad == 0);
	CHECK(lk_err_code(-EBADMSG) == SPRL_ERR_CORRUPT && lk_err_code(-ENOENT) == SPRL_ERR_NOIMAGE &&
	      lk_err_code(-ENOEXEC) == SPRL_ERR_NOTAPP && lk_err_code(-EIO) == SPRL_ERR_IO &&
	      lk_err_code(-EPERM) == SPRL_ERR_IO);
	CHECK(boot_result(OLD, NEW) == B_OLD);
	mmc[SPRL_IMG_HDR_SIZE + 5000] ^= 1;
	mmc[SPRL_IMG_HDR_SIZE + NEW - 1] ^= 1;
	reset_faults();
	CHECK(lk_install(&fio, 3, 0, iobuf) == -EBADMSG && ops == 0);
	put_slot(img_new, NEW);
	/* bad header -> -ENOENT, nothing written */
	mmc[10] ^= 1;
	reset_faults();
	CHECK(lk_install(&fio, 3, 0, iobuf) == -ENOENT && ops == 0);
	put_slot(img_new, NEW);

	/* Lstate write silently dropped -> -EIO, old app not erased */
	put_old(OLD, true);
	reset_faults();
	lstate_write_ignored = true;
	CHECK(lk_install(&fio, 3, 0, iobuf) == -EIO);
	CHECK(!memcmp(APP_FL, img_old, OLD) && boot_result(OLD, NEW) == B_OLD);

	/* a byte that didn't program in an app page -> -EIO, and no boot (PENDING) */
	put_old(OLD, true);
	reset_faults();
	flip_write_at = 4; /* page 1 write */
	CHECK(lk_install(&fio, 3, 0, iobuf) == -EIO && boot_result(OLD, NEW) == B_NONE);

	/* already installed: same slot -> nothing written; other slot -> lstate only */
	put_old(OLD, true);
	reset_faults();
	CHECK(lk_install(&fio, 3, 0, iobuf) == 0);
	reset_faults();
	prog_reset();
	prog_done = 2 * 18; /* the already-installed path reports the verify pass only */
	CHECK(lk_install(&fio, 3, 0, iobuf) == 0 && ops == 0);
	CHECK(prog_calls == 18 && prog_done == 54 && prog_total == 54 && prog_bad == 0);
	reset_faults();
	CHECK(lk_install(&fio, 9, 0, iobuf) == 0 && ops == 2);
	CHECK(LSTATE_FL->selected_slot == 9 && boot_result(OLD, NEW) == B_NEW);
	/* "already installed" needs the flash to really hold it */
	fl[SPRL_APP_ADDR + 3 * LK_PAGE] ^= 1;
	reset_faults();
	CHECK(lk_install(&fio, 9, 0, iobuf) == 0 && ops == 2 * (2 + 18) + 1);
	CHECK(boot_result(OLD, NEW) == B_NEW);
	/* no lstate but the same bytes in flash: still copies (no record to trust) */
	put_old(OLD, false);
	memcpy(APP_FL, img_new, NEW);
	reset_faults();
	CHECK(lk_install(&fio, 3, 0, iobuf) == 0 && ops == 2 * (2 + 18) + 1);

	/* smaller image over a bigger one, page-aligned size */
	make_image(img_old, 3 * LK_PAGE + 10, 5);
	put_old(3 * LK_PAGE + 10, true);
	make_image(img_new, 2 * LK_PAGE, 11);
	put_slot(img_new, 2 * LK_PAGE);
	reset_faults();
	CHECK(lk_install(&fio, 0, 0, iobuf) == 0 && ops == 2 * (2 + 2) + 1);
	CHECK(boot_result(3 * LK_PAGE + 10, 2 * LK_PAGE) == B_NEW);
	/* full-size image */
	make_image(img_new, SPRL_APP_SIZE, 3);
	put_slot(img_new, SPRL_APP_SIZE);
	reset_faults();
	static const uint8_t fe000[4] = {0xF0, 0x07, 0x00, 0x00}; /* found there on U1 */
	memcpy(fl + 0xFE000, fe000, 4);
	CHECK(lk_install(&fio, 31, 0, iobuf) == 0);
	CHECK(boot_result(0, SPRL_APP_SIZE) == B_NEW);
	CHECK(fl[SPRL_SETTINGS_ADDR] == 0xFF); /* nothing past the slot */
	CHECK(!memcmp(fl + 0xFE000, fe000, 4) && fl[0xFE004] == 0xFF); /* 0xFE000 untouched */
	CHECK(LSTATE_FL->selected_slot == 31);                          /* lstate at 0x2F000 */
}

static void set_vec(int i, uint32_t v)
{
	memcpy(APP_FL + 4 * i, &v, 4);
}

/* Stale lstate after a bundle flash -> "boot app slot as-is" = trust the tag */
static void test_adopt(void)
{
	const uint32_t OLD = 40000, NEW = 300000; /* new app far bigger than the old record */
	struct sprl_lstate s;
	uint32_t slot;

	make_image(img_old, OLD, 13);
	make_image(img_new, NEW, 7);
	/* old install recorded, then a bundle flash put another (sealed) app in place: the
	 * lstate size no longer matches the tag -> the launcher refuses it
	 */
	put_old(OLD, true);
	memcpy(APP_FL, img_new, NEW);
	CHECK(lk_tag_size(APP_FL, NULL) == NEW);
	CHECK(!lk_app_ok(LSTATE_FL, APP_FL, NULL));
	reset_faults();
	CHECK(lk_adopt(&fio) == 0 && ops == 2); /* lstate erase + write, app untouched */
	CHECK(feeds >= (int)(NEW / LK_PAGE)); /* crc fed the WDT */
	CHECK(lk_lstate_ok(LSTATE_FL) && LK_LSTATE_SIZE(LSTATE_FL) == NEW); /* tag's size */
	CHECK(LK_LSTATE_PENDING(LSTATE_FL) == 0 && LSTATE_FL->selected_slot == SPRL_SLOT_UNKNOWN);
	static const uint8_t zero[32];

	CHECK(!memcmp(LSTATE_FL->app_sha256, zero, 32));
	CHECK(LSTATE_FL->swap_count == 4); /* kept from the old record */
	CHECK(lk_app_ok(LSTATE_FL, APP_FL, NULL));
	CHECK(!memcmp(APP_FL, img_new, NEW));
	/* adopted + the normal boot decision -> boot */
	struct lk_inputs in = {.resetreas = LK_RR_OFF, .app_ok = lk_app_ok(LSTATE_FL, APP_FL, NULL)};

	CHECK(lk_decide(&in, &slot) == LK_BOOT_APP);
	/* an adopted app corrupted later -> no boot (the tag crc, every boot) */
	APP_FL[NEW / 2] ^= 1;
	CHECK(!lk_app_ok(LSTATE_FL, APP_FL, NULL));
	APP_FL[NEW / 2] ^= 1;
	/* an interrupted install (PENDING) is adoptable too, if the slot holds a tagged app */
	put_old(OLD, true);
	s = *LSTATE_FL;
	LK_LSTATE_PENDING(&s) = LK_PENDING;
	lk_lstate_seal(&s);
	memcpy(fl + LK_LSTATE_ADDR, &s, sizeof(s));
	CHECK(!lk_app_ok(LSTATE_FL, APP_FL, NULL));
	reset_faults();
	CHECK(lk_adopt(&fio) == 0 && lk_app_ok(LSTATE_FL, APP_FL, NULL));
	CHECK(LK_LSTATE_SIZE(LSTATE_FL) == OLD);
	/* refused -> -ENOENT, nothing written: erased page 0, bad vectors under a good tag,
	 * no tag (stock TE leftover / unsealed), bad crc
	 */
	for (int k = 0; k < 6; k++) {
		put_old(OLD, true);
		if (k == 0) {
			memset(APP_FL, 0xFF, LK_PAGE); /* page 0 erased (cut install) */
		} else if (k == 1) {
			set_vec(1, 0x20101); /* reset handler in the launcher */
			seal_img(APP_FL, OLD);
		} else if (k == 2) {
			set_vec(0, 0x2003FF04); /* SP in the handoff block */
			seal_img(APP_FL, OLD);
		} else if (k == 3) {
			memset(APP_FL + SPRL_TAG_OFF, 0, sizeof(struct sprl_app_tag)); /* no tag */
		} else if (k == 4) {
			APP_FL[OLD - 1] ^= 0x80; /* bad crc */
		} else {
			set_vec(1, SPRL_APP_ADDR + OLD + 1); /* reset handler past the image */
			seal_img(APP_FL, OLD);
		}
		memcpy(snap_fl, fl, sizeof(fl));
		reset_faults();
		CHECK(lk_adopt(&fio) == -ENOENT && ops == 0 && !memcmp(fl, snap_fl, sizeof(fl)));
	}
	/* no lstate at all: adopt works, swap_count starts at 0 */
	put_old(OLD, false);
	reset_faults();
	CHECK(lk_adopt(&fio) == 0 && LSTATE_FL->swap_count == 0 &&
	      lk_app_ok(LSTATE_FL, APP_FL, NULL));
	/* lstate write dropped -> -EIO */
	put_old(OLD, true);
	reset_faults();
	lstate_write_ignored = true;
	CHECK(lk_adopt(&fio) == -EIO);
	/* a later install over an adopted lstate does a full copy (sha 0 never matches) */
	put_old(OLD, false);
	reset_faults();
	CHECK(lk_adopt(&fio) == 0);
	memcpy(APP_FL, img_new, NEW); /* even with the same bytes already in flash */
	put_slot(img_new, NEW);
	reset_faults();
	CHECK(lk_install(&fio, 3, 0, iobuf) == 0 && ops > 2);
	CHECK(LK_LSTATE_SIZE(LSTATE_FL) == NEW && LSTATE_FL->selected_slot == 3 &&
	      boot_result(OLD, NEW) == B_NEW);
}

/* A library image without a valid tag is refused before anything is erased */
static void test_install_untagged(void)
{
	const uint32_t OLD = 40000, NEW = 70001;

	make_image(img_old, OLD, 13);
	for (int k = 0; k < 6; k++) {
		make_image(img_new, NEW, 7);
		if (k == 0) {
			memset(img_new + SPRL_TAG_OFF, 0, sizeof(struct sprl_app_tag)); /* none */
		} else if (k == 1) {
			img_new[NEW - 1] ^= 1; /* crc stale (header sha still right) */
		} else if (k == 2) {
			/* tag says NEW - 1, its crc covers all NEW bytes: only the size check
			 * catches it (the boot check would crc NEW - 1 bytes and refuse)
			 */
			struct sprl_app_tag t = {SPRL_TAG_MAGIC, SPRL_ABI, 16, NEW - 1, 0};

			memcpy(img_new + SPRL_TAG_OFF, &t, sizeof(t));
			t.crc32 = lk_crc32(img_new, NEW);
			memcpy(img_new + SPRL_TAG_OFF, &t, sizeof(t));
		} else if (k == 3) {
			set_tag(img_new, SPRL_TAG_MAGIC, SPRL_ABI, 16, 0); /* never sealed */
		} else {
			/* R3-05b: size and crc right, only the fields are wrong (magic, abi) */
			struct sprl_app_tag t = {SPRL_TAG_MAGIC ^ (k == 4), SPRL_ABI + (k == 5), 16,
						 NEW, 0};

			memcpy(img_new + SPRL_TAG_OFF, &t, sizeof(t));
			t.crc32 = lk_crc32(img_new, NEW);
			memcpy(img_new + SPRL_TAG_OFF, &t, sizeof(t));
		}
		put_slot(img_new, NEW);
		put_old(OLD, true);
		memcpy(snap_fl, fl, sizeof(fl));
		reset_faults();
		CHECK(lk_install(&fio, 3, 0, iobuf) == -ENOEXEC);
		CHECK(ops == 0 && !memcmp(fl, snap_fl, sizeof(fl)) && boot_result(OLD, NEW) == B_OLD);
	}
	/* tiny image (tag would lie past image_size): refused, not read out of bounds */
	make_image(img_new, 0x80, 7);
	put_slot(img_new, 0x80);
	put_old(OLD, true);
	reset_faults();
	CHECK(lk_install(&fio, 3, 0, iobuf) == -ENOEXEC && ops == 0);
}

/* menu paging */
static void test_menu(void)
{
	/* wrap at both ends, in-page position kept */
	CHECK(LK_PAGES == 8);
	CHECK(lk_menu_key(63, LK_MK_NEXT) == 7 && lk_menu_key(0, LK_MK_PREV) == 56);
	CHECK(lk_menu_key(5, LK_MK_NEXT) == 13 && lk_menu_key(13, LK_MK_PREV) == 5);
	CHECK(lk_menu_key(31, LK_MK_NEXT) == 39 && lk_menu_key(39, LK_MK_PREV) == 31);
	/* every slot: NEXT x8 and PREV x8 are full circles, NEXT/PREV undo each other,
	 * one page per press, position in the page persists
	 */
	for (uint32_t s = 0; s < LK_SLOTS; s++) {
		uint32_t n = s, p = s;

		for (int i = 0; i < (int)LK_PAGES; i++) {
			uint32_t was = n;

			n = lk_menu_key(n, LK_MK_NEXT);
			p = lk_menu_key(p, LK_MK_PREV);
			CHECK(n < LK_SLOTS && p < LK_SLOTS && n % LK_PAGE_SLOTS == s % LK_PAGE_SLOTS);
			CHECK(n / LK_PAGE_SLOTS == (was / LK_PAGE_SLOTS + 1) % LK_PAGES);
		}
		CHECK(n == s && p == s);
		CHECK(lk_menu_key(lk_menu_key(s, LK_MK_NEXT), LK_MK_PREV) == s);
		/* Track/Play stay on the page (empty page or not: the cursor never looks at
		 * the valid mask, main refuses to install an invalid slot)
		 */
		for (int k = LK_MK_TRACK1; k <= LK_MK_PLAY; k++) {
			uint32_t r = lk_menu_key(s, (enum lk_mkey)k);

			CHECK(r / LK_PAGE_SLOTS == s / LK_PAGE_SLOTS);
		}
	}
	/* Track n = column, row kept; Play flips the row (also when Play is the held key
	 * of the adopt gesture: it never leaves the page). Row 2 = Play1-4 top to bottom
	 * (main.c leds[], sp1.dts labels), so Track n <-> the n-th Play LED from the top.
	 */
	CHECK(lk_menu_key(20, LK_MK_TRACK3) == 22 &&lk_menu_key(17, LK_MK_TRACK4) == 19);
	CHECK(lk_menu_key(18, LK_MK_PLAY) == 22 && lk_menu_key(22, LK_MK_PLAY) == 18);
	/* empty page 3 reachable and walkable from page 0 */
	uint32_t s = lk_menu_key(lk_menu_key(lk_menu_key(1, LK_MK_NEXT), LK_MK_NEXT), LK_MK_NEXT);

	CHECK(s == 25 && lk_menu_key(lk_menu_key(s, LK_MK_TRACK4), LK_MK_PLAY) == 31);
	/* out-of-range sel is folded, never returned */
	CHECK(lk_menu_key(SPRL_SLOT_UNKNOWN, LK_MK_NEXT) < LK_SLOTS);

	/* entry cursor: safe menu after a crash opens on the crashed app's slot
	 * (any page); ADOPTED / no lstate / bad crc -> 0
	 */
	struct sprl_lstate ls;

	memset(&ls, 0, sizeof(ls));
	LK_LSTATE_SIZE(&ls) = 4096;
	ls.selected_slot = 29;
	lk_lstate_seal(&ls);
	CHECK(lk_menu_start(&ls) == 29);
	ls.selected_slot = SPRL_SLOT_UNKNOWN;
	LK_LSTATE_SIZE(&ls) = 8192; /* adopted: tag size, slot unknown */
	lk_lstate_seal(&ls);
	CHECK(lk_lstate_ok(&ls) && lk_menu_start(&ls) == 0);
	ls.selected_slot = LK_SLOTS; /* first out-of-range value */
	lk_lstate_seal(&ls);
	CHECK(lk_menu_start(&ls) == 0);
	ls.selected_slot = 9;
	lk_lstate_seal(&ls);
	ls.crc32 ^= 1;
	CHECK(lk_menu_start(&ls) == 0);
}

/* page LED breathing curve */
static void test_breath(void)
{
	const uint32_t T = LK_BREATH_MS, lo = 125, hi = 1000;

	CHECK(T >= 2000 && T <= 3000); /* slow next to the 500 ms cursor blink */
	CHECK(lk_breath(0, lo, hi) == lo && lk_breath(T / 2, lo, hi) == hi);
	CHECK(lk_breath(T, lo, hi) == lo && lk_breath(5 * T + T / 2, lo, hi) == hi); /* periodic */
	CHECK(lk_breath(0xFFFFFFFFu, 0, 1000) <= 1000);
	CHECK(lk_breath(T / 4, 0, 1000) == 500); /* symmetric curve: midway at the quarter */
	CHECK(lk_breath(7, 300, 300) == 300 && lk_breath(T / 2, 300, 100) == 300); /* flat */
	/* full PWM period range (ns) without overflow */
	CHECK(lk_breath(T / 2, 0, 0xFFFFFFFFu) == 0xFFFFFFFFu);

	uint32_t prev = lk_breath(0, lo, hi);

	for (uint32_t ms = 1; ms <= T; ms++) {
		uint32_t v = lk_breath(ms, lo, hi), d = v > prev ? v - prev : prev - v;

		CHECK(v >= lo && v <= hi);
		/* up the first half, down the second, mirrored */
		CHECK(ms <= T / 2 ? v >= prev : v <= prev);
		CHECK(v == lk_breath(T - ms, lo, hi));
		/* smooth: no step bigger than 1/400 of the swing per ms (25 ms frames: < 7%) */
		CHECK(d * 400 <= hi - lo + 400);
		prev = v;
	}
	/* eases in: the first 5% of the half-period moves under 2% of the swing */
	CHECK(lk_breath(T / 40, 0, 1000) < 20);
}

/* run.sh BUNDLE: the app half of a sprl_bundle.py bundle (offset 0x10000) must boot with
 * no lstate, as on a freshly bundle-flashed device.
 */
static void test_bundle(const char *path)
{
	FILE *f = fopen(path, "rb");
	size_t n;

	CHECK(f != NULL);
	if (f == NULL) {
		return;
	}
	memset(fl, 0xFF, sizeof(fl));
	n = fread(fl + SPRL_LAUNCHER_ADDR, 1, SPRL_LAUNCHER_SIZE + SPRL_APP_SIZE, f);
	fclose(f);
	CHECK(n > SPRL_LAUNCHER_SIZE);
	CHECK(lk_app_ok(LSTATE_FL, APP_FL, NULL)); /* lstate page erased */
	printf("bundle app: tag image_size %u, boots with no lstate: %s\n",
	       (unsigned)lk_tag_size(APP_FL, NULL), lk_app_ok(NULL, APP_FL, NULL) ? "yes" : "NO");
}

int main(int argc, char **argv)
{
	test_hashes();
	test_header();
	test_vectors();
	test_tag();
	test_tag_bound();
	test_tag_chk();
	test_app_ok();
	test_stock_leftover();
	test_flash_guard();
	test_decide();
	test_install();
	test_adopt();
	test_install_untagged();
	test_menu();
	test_breath();
	if (argc > 1) {
		test_bundle(argv[1]);
	}
	printf("%s (%d checks, %d failures)\n", fails ? "FAIL" : "PASS", checks, fails);
	return fails != 0;
}
