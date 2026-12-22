/*
 * sp1-sim host side (native_simulator "bottom", host libc): sim dir, handoff.bin,
 * emmc.img and the bridge's Unix socket (docs/CONTRACTS.md §7).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _GNU_SOURCE /* accept4 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <nsi_tasks.h>
#include <nsi_tracing.h>
#include "sprl_sim_bottom.h"

#define HELLO "{\"hello\":\"sprl-sim\",\"proto\":1}\n"

static int fds[2] = {-1, -1};
static int lsock = -1, client = -1;
static char sock_path[SPRL_SIM_SOCK_MAX + 1];
/* --sprl-wait: bytes read while waiting for the first line, handed out by the next recv */
static char early[4096];
static long early_n;

static int open_file(const char *dir, const char *name, unsigned long long size)
{
	char p[4096];
	struct stat st;
	int fd;

	snprintf(p, sizeof(p), "%s/%s", dir, name);
	fd = open(p, O_RDWR | O_CREAT, 0644);
	if (fd < 0 || fstat(fd, &st) || ((unsigned long long)st.st_size != size &&
					  ftruncate(fd, (off_t)size))) {
		nsi_print_error_and_exit("sprl-sim: %s: %s\n", p, strerror(errno));
	}
	return fd;
}

static void drop_client(void)
{
	close(client);
	client = -1;
}

/* A live sim never blocks: a client that doesn't keep up (socket buffer full) is dropped.
 * A run started with --sprl-wait is a scripted one whose client must see every line, the exit
 * too: it waits up to PATIENT_MS of host time for the reader first (sim time stands still).
 */
#define PATIENT_MS 10000
static int patient;

static void send_all(const char *buf, unsigned long len)
{
	while (len && client >= 0) {
		ssize_t n = send(client, buf, len, MSG_NOSIGNAL | MSG_DONTWAIT);

		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && errno == EAGAIN && patient) {
			struct pollfd p = {.fd = client, .events = POLLOUT};
			int r = poll(&p, 1, PATIENT_MS);

			if (r > 0 || (r < 0 && errno == EINTR)) {
				continue;
			}
			errno = EAGAIN;
		}
		if (n <= 0) {
			nsi_print_warning("sprl-sim: bridge client %s, dropped\n",
					  n < 0 && errno == EAGAIN ? "not reading" : "gone");
			drop_client();
			return;
		}
		buf += n;
		len -= (unsigned long)n;
	}
}

/* One client: a new connection replaces the old one. */
static void take_client(int fd)
{
	if (client >= 0) {
		drop_client();
	}
	client = fd;
	send_all(HELLO, sizeof(HELLO) - 1);
}

void sprl_sim_bottom_open(const char *dir, int wait)
{
	struct sockaddr_un sa = {.sun_family = AF_UNIX};

	/* Checked before anything is created. */
	if (snprintf(sock_path, sizeof(sock_path), "%s/bridge.sock", dir) >
	    SPRL_SIM_SOCK_MAX) {
		nsi_print_error_and_exit("sprl-sim: socket path %s/bridge.sock is over %d "
					 "bytes; use a shorter --sprl-dir\n",
					 dir, SPRL_SIM_SOCK_MAX);
	}
	if (mkdir(dir, 0755) && errno != EEXIST) {
		nsi_print_error_and_exit("sprl-sim: mkdir %s: %s\n", dir, strerror(errno));
	}
	fds[SPRL_SIM_F_HANDOFF] = open_file(dir, "handoff.bin", SPRL_SIM_HANDOFF_LEN);
	fds[SPRL_SIM_F_EMMC] =
		open_file(dir, "emmc.img", (unsigned long long)SPRL_SIM_EMMC_BLOCKS * 512u);

	strcpy(sa.sun_path, sock_path);
	unlink(sock_path);
	lsock = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (lsock < 0 || bind(lsock, (struct sockaddr *)&sa, sizeof(sa)) || listen(lsock, 1)) {
		nsi_print_error_and_exit("sprl-sim: %s: %s\n", sock_path, strerror(errno));
	}
	if (!wait) {
		return;
	}
	patient = 1;
	struct pollfd p = {.fd = lsock, .events = POLLIN};
	int fd;

	while (poll(&p, 1, -1) < 0 && errno == EINTR) {
	}
	fd = accept4(lsock, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0) {
		nsi_print_error_and_exit("sprl-sim: accept: %s\n", strerror(errno));
	}
	take_client(fd);
	p.fd = fd;
	while (client >= 0 && !memchr(early, '\n', (size_t)early_n) &&
	       early_n < (long)sizeof(early)) {
		ssize_t n = poll(&p, 1, -1) < 0
				    ? -1
				    : recv(client, early + early_n, sizeof(early) - (size_t)early_n, 0);

		if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
			break;
		}
		early_n += n > 0 ? n : 0;
	}
	if (client < 0 || !memchr(early, '\n', (size_t)early_n)) {
		nsi_print_error_and_exit("sprl-sim: client left before its first line\n");
	}
}

long sprl_sim_bottom_recv(char *buf, unsigned long len)
{
	int fd = accept4(lsock, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	ssize_t n;

	if (fd >= 0) {
		take_client(fd);
		return -1; /* new client: the caller drops its partial line */
	}
	if (early_n) {
		n = early_n < (long)len ? early_n : (long)len;
		memcpy(buf, early, (size_t)n);
		memmove(early, early + n, (size_t)(early_n - n));
		early_n -= n;
		return n;
	}
	if (client < 0) {
		return 0;
	}
	n = recv(client, buf, len, MSG_DONTWAIT);
	if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
		drop_client();
	}
	return n > 0 ? n : 0;
}

void sprl_sim_bottom_send(const char *buf, unsigned long len)
{
	send_all(buf, len);
}

int sprl_sim_bottom_pio(int f, unsigned long long off, void *buf, unsigned long len,
			int write)
{
	ssize_t n = write ? pwrite(fds[f], buf, len, (off_t)off)
			  : pread(fds[f], buf, len, (off_t)off);

	if (n < 0 || (write && (unsigned long)n != len)) {
		return -1;
	}
	if (!write) {
		memset((char *)buf + n, 0, len - (unsigned long)n);
	}
	return 0;
}

/* --sprl-audio=wav: audio.wav, 48 kHz 16-bit stereo; the size fields follow every write, so a
 * killed sim still leaves a valid file.
 */
static int wav_fd = -1;
static unsigned long long wav_bytes;

static void wav_sizes(void)
{
	unsigned char b[4];
	unsigned long long v[2] = {36 + wav_bytes, wav_bytes};
	off_t at[2] = {4, 40};

	for (int i = 0; i < 2; i++) {
		for (int k = 0; k < 4; k++) {
			b[k] = (unsigned char)(v[i] >> (8 * k));
		}
		(void)!pwrite(wav_fd, b, 4, at[i]);
	}
}

void sprl_sim_bottom_audio_open(const char *dir)
{
	static const unsigned char hdr[44] = {
		'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0,
		1, 0, 2, 0, 0x80, 0xbb, 0, 0, 0x00, 0xee, 0x02, 0, 4, 0, 16, 0,
		'd', 'a', 't', 'a', 0, 0, 0, 0};
	char p[4096];

	snprintf(p, sizeof(p), "%s/audio.wav", dir);
	wav_fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (wav_fd < 0 || pwrite(wav_fd, hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr)) {
		nsi_print_error_and_exit("sprl-sim: %s: %s\n", p, strerror(errno));
	}
}

void sprl_sim_bottom_audio(const short *lr, unsigned long frames)
{
	if (wav_fd < 0) {
		return;
	}
	if (pwrite(wav_fd, lr, frames * 4, (off_t)(44 + wav_bytes)) == (ssize_t)(frames * 4)) {
		wav_bytes += frames * 4;
		wav_sizes();
	}
}

static void sprl_sim_bottom_close(void)
{
	if (lsock >= 0) {
		close(lsock);
		unlink(sock_path);
	}
}
NSI_TASK(sprl_sim_bottom_close, ON_EXIT_POST, 100);
