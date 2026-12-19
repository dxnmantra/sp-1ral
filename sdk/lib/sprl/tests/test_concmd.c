/*
 * Host test for concmd.c: the console boot line takes only its exact form, whole.
 * Run: sdk/lib/sprl/tests/run.sh
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>
#include <zephyr/sys/crc.h>
#include "../concmd.h"

static int fails, checks;
#define CHECK(c)                                                                          \
	do {                                                                              \
		checks++;                                                                 \
		if (!(c)) {                                                               \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);               \
			fails++;                                                          \
		}                                                                         \
	} while (0)

uint32_t crc32_ieee(const uint8_t *data, size_t len)
{
	uint32_t crc = 0xFFFFFFFFu;

	while (len--) {
		crc ^= *data++;
		for (int k = 0; k < 8; k++) {
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
		}
	}
	return ~crc;
}

/* Every slot each byte reports: the last one that is not -1, or -1. */
static int feed(struct z_sprl_con *c, const char *s, size_t n)
{
	int got = -1;

	for (size_t i = 0; i < n; i++) {
		int r = z_sprl_con_feed(c, s[i]);

		if (r >= 0) {
			got = r;
		}
	}
	return got;
}

static int line(const char *s)
{
	struct z_sprl_con c = {0};

	return feed(&c, s, strlen(s));
}

int main(void)
{
	/* the host tool's lines (zlib.crc32, tools/sprl_install.py boot_line) */
	CHECK(line("sprl:boot-slot 0 02757389\n") == 0);
	CHECK(line("\nsprl:boot-slot 0 02757389\n") == 0);
	CHECK(line("sprl:boot-slot 0 02757389\r") == 0);
	CHECK(line("sprl:boot-slot 0 02757389\r\n") == 0);
	CHECK(line("sprl:boot-slot 7 9c11e62a\n") == 7);
	CHECK(line("sprl:boot-slot 63 afee67ea\n") == 63);
	/* every slot, crc made here */
	for (int n = 0; n < 64; n++) {
		char b[40];
		int k = snprintf(b, sizeof(b), "sprl:boot-slot %d", n);

		snprintf(b + k, sizeof(b) - (size_t)k, " %08x\n",
			 (unsigned)crc32_ieee((const uint8_t *)b, (size_t)k));
		CHECK(line(b) == n);
	}

	/* near misses */
	CHECK(line("sprl:boot-slot 0 02757389") == -1);     /* no end of line */
	CHECK(line("sprl:boot-slot 0 02757388\n") == -1);   /* crc off by one */
	CHECK(line("sprl:boot-slot 0 02757389 \n") == -1);  /* trailing space */
	CHECK(line(" sprl:boot-slot 0 02757389\n") == -1);  /* leading space */
	CHECK(line("sprl:boot-slot 0  02757389\n") == -1);  /* two spaces */
	CHECK(line("sprl:boot-slot 0 0275738\n") == -1);    /* 7 hex digits */
	CHECK(line("sprl:boot-slot 0 027573890\n") == -1);  /* 9 hex digits */
	CHECK(line("sprl:boot-slot 0 02757389x\n") == -1);
	CHECK(line("sprl:boot-slot 0 0275738A\n") == -1);   /* upper case */
	CHECK(line("SPRL:boot-slot 0 02757389\n") == -1);
	CHECK(line("sprl:boot-slot 00 02757389\n") == -1);  /* leading zero */
	CHECK(line("sprl:boot-slot 1 02757389\n") == -1);   /* slot 0's crc */
	CHECK(line("sprl:boot-slot 7 02757389\n") == -1);
	CHECK(line("sprl:boot-slot -0 02757389\n") == -1);
	CHECK(line("sprl:boot-slot 02757389\n") == -1);     /* no slot */
	CHECK(line("sprl:boot-slot  02757389\n") == -1);
	CHECK(line("sprl:boot-slot 0\n") == -1);            /* no crc */
	CHECK(line("sprl:boot-slot\n") == -1);
	CHECK(line("sprl:boot-slot 0 \n") == -1);
	CHECK(line("\n\n\r\n") == -1);
	{ /* out of range, even with its own crc */
		const char *b = "sprl:boot-slot 64";
		char s[40];

		snprintf(s, sizeof(s), "%s %08x\n", b,
			 (unsigned)crc32_ieee((const uint8_t *)b, strlen(b)));
		CHECK(line(s) == -1);
		b = "sprl:boot-slot 100";
		snprintf(s, sizeof(s), "%s %08x\n", b,
			 (unsigned)crc32_ieee((const uint8_t *)b, strlen(b)));
		CHECK(line(s) == -1);
	}
	/* junk before it on the same line: the whole line is spoiled */
	CHECK(line("xsprl:boot-slot 0 02757389\n") == -1);
	CHECK(line("hello sprl:boot-slot 0 02757389\n") == -1);
	{ /* a control byte or a high byte anywhere spoils the line, the next one is fine */
		static const char tab[] = "sprl:boot-slot 0\t02757389\nsprl:boot-slot 0 02757389\n";
		static const char nul[] = "sprl:boot-slot 0 0275\0" "7389\n";
		static const char hi[] = "sprl:boot-slot 0 0275\xe9" "7389\n";
		struct z_sprl_con c = {0};
		int r = -1, first = -2;

		for (size_t i = 0; i < sizeof(tab) - 1; i++) {
			r = z_sprl_con_feed(&c, tab[i]);
			if (tab[i] == '\n' && first == -2) {
				first = r;
			}
		}
		CHECK(first == -1 && r == 0);
		c = (struct z_sprl_con){0};
		CHECK(feed(&c, nul, sizeof(nul) - 1) == -1);
		CHECK(feed(&c, hi, sizeof(hi) - 1) == -1);
		CHECK(c.len == 0 && !c.skip);
	}
	{ /* an overlong line (a stray dump with the line inside) and then the line again */
		char s[200];
		struct z_sprl_con c = {0};

		memset(s, 'a', 100);
		strcpy(s + 100, "sprl:boot-slot 0 02757389\n");
		CHECK(feed(&c, s, strlen(s)) == -1);
		CHECK(feed(&c, "sprl:boot-slot 0 02757389\n", 26) == 0);
		/* exactly the buffer: 32 bytes then a byte too many */
		memset(s, 'a', 33);
		s[33] = '\n';
		CHECK(feed(&c, s, 34) == -1 && c.len == 0 && !c.skip);
	}
	{ /* a line split over many feeds, other lines around it */
		static const char s[] = "CPU 12%\r\nsprl:boot-slot 7 9c11e62a\r\nCPU 13%\r\n";
		struct z_sprl_con c = {0};
		int hits = 0, slot = -1;

		for (size_t i = 0; i < sizeof(s) - 1; i++) {
			int r = z_sprl_con_feed(&c, s[i]);

			if (r >= 0) {
				hits++;
				slot = r;
			}
		}
		CHECK(hits == 1 && slot == 7);
	}

	printf("concmd: %d checks, %d failed\n", checks, fails);
	return fails != 0;
}
