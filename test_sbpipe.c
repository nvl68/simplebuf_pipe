/*
 * test_sbpipe.c - Test suite for sbpipe (strictly matching specification).
 *
 * Build:
 *   gcc -static -O2 -Wall -Wextra -pthread -o test_sbpipe test_sbpipe.c
 *
 * Usage:
 *   ./test_sbpipe                 Run TC02, TC04..TC14, TC16 (4W/4R, 60s)
 *   ./test_sbpipe --check-cap N   Verify device capacity is N bytes
 *   ./test_sbpipe --stress-only   Run only TC16 (4W/4R, 10s) for buggy driver
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV0		"/dev/sbpipe0"
#define DEV1		"/dev/sbpipe1"
#define CAP		4096
#define ATOMIC_MAX	64
#define STRESS_WRITERS	4
#define STRESS_READERS	4
#define STRESS_SEC	60
#define BUGGY_SEC	10
#define PKT_MAGIC	0x53425050U
#define MAX_TRACK_WORDS	(1U << 20)

static int g_passed;
static int g_failed;

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = { ms / 1000U, (long)(ms % 1000U) * 1000000L };

	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
}

static void drain_dev(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	char buf[1024];

	if (fd < 0)
		return;
	while (read(fd, buf, sizeof(buf)) > 0)
		;
	close(fd);
}

static int write_exact(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	size_t done = 0;

	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		done += (size_t)n;
	}
	return 0;
}

static int read_exact(int fd, void *buf, size_t len)
{
	uint8_t *p = buf;
	size_t done = 0;

	while (done < len) {
		ssize_t n = read(fd, p + done, len - done);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		done += (size_t)n;
	}
	return 0;
}

#define CHECK(cond, fmt, ...) do {					\
	if (!(cond)) {							\
		fprintf(stderr, "  FAIL: " fmt "\n", ##__VA_ARGS__);	\
		return -1;						\
	}								\
} while (0)

static void run_tc(const char *id, const char *desc, int (*fn)(void))
{
	drain_dev(DEV0);
	drain_dev(DEV1);
	if (fn() == 0) {
		g_passed++;
		printf("[PASS] %s: %s\n", id, desc);
	} else {
		g_failed++;
		printf("[FAIL] %s: %s\n", id, desc);
	}
	fflush(stdout);
}

struct io_arg {
	int fd;
	uint8_t buf[128];
	size_t len;
	ssize_t ret;
	int err;
	uint64_t elapsed;
};

static void *reader_fn(void *p)
{
	struct io_arg *a = p;
	uint64_t t0 = now_ms();

	errno = 0;
	a->ret = read(a->fd, a->buf, a->len);
	a->err = errno;
	a->elapsed = now_ms() - t0;
	return NULL;
}

static void *writer_fn(void *p)
{
	struct io_arg *a = p;
	uint64_t t0 = now_ms();

	errno = 0;
	a->ret = write(a->fd, a->buf, a->len);
	a->err = errno;
	a->elapsed = now_ms() - t0;
	return NULL;
}

/* TC03 helper: verify configured capacity */
static int check_capacity(size_t expected)
{
	int fdw, fdr;
	uint8_t *buf = malloc(expected + 16);
	size_t filled = 0;
	ssize_t n;

	if (!buf)
		return -1;
	memset(buf, 0x5A, expected + 16);
	drain_dev(DEV0);

	fdw = open(DEV0, O_WRONLY | O_NONBLOCK);
	fdr = open(DEV0, O_RDONLY | O_NONBLOCK);
	if (fdw < 0 || fdr < 0)
		goto err;

	while (filled < expected + 16) {
		n = write(fdw, buf + filled, expected + 16 - filled);
		if (n < 0) {
			if (errno == EAGAIN)
				break;
			goto err;
		}
		filled += (size_t)n;
	}

	close(fdw);
	close(fdr);
	drain_dev(DEV0);
	free(buf);
	return (filled == expected) ? 0 : -1;
err:
	if (fdw >= 0)
		close(fdw);
	if (fdr >= 0)
		close(fdr);
	free(buf);
	return -1;
}

/* TC02: two devices are independent */
static int tc02_independent(void)
{
	int w0 = open(DEV0, O_WRONLY);
	int r0 = open(DEV0, O_RDONLY | O_NONBLOCK);
	int w1 = open(DEV1, O_WRONLY);
	int r1 = open(DEV1, O_RDONLY | O_NONBLOCK);
	char buf[16];

	CHECK(w0 >= 0 && r0 >= 0 && w1 >= 0 && r1 >= 0, "open failed");
	CHECK(write(w0, "DEV0", 4) == 4, "write dev0");
	CHECK(read(r1, buf, sizeof(buf)) == -1 && errno == EAGAIN, "dev1 not empty");
	CHECK(write(w1, "DEV1", 4) == 4, "write dev1");
	CHECK(read(r0, buf, sizeof(buf)) == 4 && memcmp(buf, "DEV0", 4) == 0, "dev0");
	CHECK(read(r1, buf, sizeof(buf)) == 4 && memcmp(buf, "DEV1", 4) == 0, "dev1");
	close(w0);
	close(r0);
	close(w1);
	close(r1);
	return 0;
}

/* TC04: stream_open -> lseek returns ESPIPE */
static int tc04_lseek(void)
{
	int fd = open(DEV0, O_RDWR);

	CHECK(fd >= 0, "open failed");
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE, "SEEK_SET");
	CHECK(lseek(fd, 0, SEEK_CUR) == -1 && errno == ESPIPE, "SEEK_CUR");
	CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE, "SEEK_END");
	close(fd);
	return 0;
}

/* TC05: read FIFO, remove after read, ring wrap-around */
static int tc05_read_fifo(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY | O_NONBLOCK);
	uint8_t wbuf[137], rbuf[137];

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	CHECK(write(fdw, "ABCDEFGHIJ", 10) == 10, "write");
	CHECK(read(fdr, rbuf, 4) == 4 && memcmp(rbuf, "ABCD", 4) == 0, "read 1");
	CHECK(read(fdr, rbuf, 6) == 6 && memcmp(rbuf, "EFGHIJ", 6) == 0, "read 2");
	CHECK(read(fdr, rbuf, 1) == -1 && errno == EAGAIN, "not removed");

	for (size_t i = 0; i < 100; i++) {
		for (size_t j = 0; j < sizeof(wbuf); j++)
			wbuf[j] = (uint8_t)(i + j);
		CHECK(write_exact(fdw, wbuf, sizeof(wbuf)) == 0, "wrap write");
		CHECK(read_exact(fdr, rbuf, sizeof(rbuf)) == 0, "wrap read");
		CHECK(memcmp(wbuf, rbuf, sizeof(wbuf)) == 0, "wrap mismatch");
	}
	close(fdw);
	close(fdr);
	return 0;
}

/* TC06: read sleeps when empty and writer open */
static int tc06_read_block(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	struct io_arg a = { .fd = fdr, .len = 16 };
	pthread_t tid;

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	CHECK(pthread_create(&tid, NULL, reader_fn, &a) == 0, "pthread_create");
	sleep_ms(200);
	CHECK(write(fdw, "WAKE", 4) == 4, "write");
	pthread_join(tid, NULL);
	CHECK(a.ret == 4 && memcmp(a.buf, "WAKE", 4) == 0, "data mismatch");
	CHECK(a.elapsed >= 150, "did not sleep");
	close(fdw);
	close(fdr);
	return 0;
}

/* TC07: read returns 0 (EOF) when empty and no writer open */
static int tc07_read_eof(void)
{
	int fdr = open(DEV0, O_RDONLY);
	int fdw;
	char buf[8];
	struct io_arg a;
	pthread_t tid;

	CHECK(fdr >= 0, "open failed");
	CHECK(read(fdr, buf, sizeof(buf)) == 0, "immediate EOF");
	close(fdr);

	fdw = open(DEV0, O_WRONLY);
	fdr = open(DEV0, O_RDONLY);
	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(&a, 0, sizeof(a));
	a.fd = fdr;
	a.len = sizeof(buf);
	CHECK(pthread_create(&tid, NULL, reader_fn, &a) == 0, "pthread_create");
	sleep_ms(150);
	close(fdw);
	pthread_join(tid, NULL);
	CHECK(a.ret == 0 && a.elapsed >= 100, "EOF after writer close");
	close(fdr);
	return 0;
}

/* TC08: write > 64B stores as many bytes as possible */
static int tc08_write_partial(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	uint8_t fill[CAP - 80], big[200], out[CAP];

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(fill, 0x11, sizeof(fill));
	for (size_t i = 0; i < sizeof(big); i++)
		big[i] = (uint8_t)i;
	CHECK(write_exact(fdw, fill, sizeof(fill)) == 0, "prefill");
	CHECK(write(fdw, big, sizeof(big)) == 80, "expected partial 80");
	CHECK(read_exact(fdr, out, sizeof(out)) == 0, "read back");
	CHECK(memcmp(out + sizeof(fill), big, 80) == 0, "payload mismatch");
	close(fdw);
	close(fdr);
	return 0;
}

/* TC09: write sleeps when buffer full */
static int tc09_write_block(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	uint8_t fill[CAP], tmp[64];
	struct io_arg a = { .fd = fdw, .len = 10 };
	pthread_t tid;

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(fill, 0x22, sizeof(fill));
	memcpy(a.buf, "0123456789", 10);
	CHECK(write_exact(fdw, fill, sizeof(fill)) == 0, "fill");
	CHECK(pthread_create(&tid, NULL, writer_fn, &a) == 0, "pthread_create");
	sleep_ms(200);
	CHECK(read_exact(fdr, tmp, sizeof(tmp)) == 0, "drain");
	pthread_join(tid, NULL);
	CHECK(a.ret == 10 && a.elapsed >= 150, "did not sleep/write");
	close(fdw);
	close(fdr);
	return 0;
}

/* TC10: write <= 64B atomic & never interleaved */
struct atomic_arg {
	int id;
	int err;
};

static void *atomic_writer(void *p)
{
	struct atomic_arg *a = p;
	int fd = open(DEV0, O_WRONLY);
	uint8_t buf[ATOMIC_MAX];

	if (fd < 0) {
		a->err = errno;
		return NULL;
	}
	memset(buf, 'A' + a->id, sizeof(buf));
	for (int i = 0; i < 2000; i++) {
		if (write(fd, buf, sizeof(buf)) != ATOMIC_MAX) {
			a->err = errno ? errno : EIO;
			break;
		}
	}
	close(fd);
	return NULL;
}

static int tc10_write_atomic(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	uint8_t fill[CAP - 32], tmp[ATOMIC_MAX];
	struct io_arg a = { .fd = fdw, .len = ATOMIC_MAX };
	pthread_t tid, wt[4];
	struct atomic_arg wa[4] = {0};

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(fill, 0x33, sizeof(fill));
	memset(a.buf, 0x77, ATOMIC_MAX);
	CHECK(write_exact(fdw, fill, sizeof(fill)) == 0, "prefill");
	CHECK(pthread_create(&tid, NULL, writer_fn, &a) == 0, "pthread_create");
	sleep_ms(150);
	CHECK(read_exact(fdr, tmp, 32) == 0, "free 32");
	pthread_join(tid, NULL);
	CHECK(a.ret == ATOMIC_MAX && a.elapsed >= 100, "not atomic block");
	close(fdw);
	close(fdr);

	drain_dev(DEV0);
	fdr = open(DEV0, O_RDONLY);
	CHECK(fdr >= 0, "open reader");
	for (int i = 0; i < 4; i++) {
		wa[i].id = i;
		CHECK(pthread_create(&wt[i], NULL, atomic_writer, &wa[i]) == 0,
		      "pthread_create");
	}
	for (int k = 0; k < 8000; k++) {
		CHECK(read_exact(fdr, tmp, ATOMIC_MAX) == 0, "read chunk");
		for (int b = 1; b < ATOMIC_MAX; b++)
			CHECK(tmp[b] == tmp[0], "interleaved bytes");
	}
	for (int i = 0; i < 4; i++) {
		pthread_join(wt[i], NULL);
		CHECK(wa[i].err == 0, "writer error");
	}
	close(fdr);
	return 0;
}

/* TC11: O_NONBLOCK returns -EAGAIN */
static int tc11_nonblock(void)
{
	int fdw = open(DEV0, O_WRONLY | O_NONBLOCK);
	int fdr = open(DEV0, O_RDONLY | O_NONBLOCK);
	uint8_t fill[CAP], buf[ATOMIC_MAX];

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(fill, 0x44, sizeof(fill));
	memset(buf, 0x55, sizeof(buf));
	CHECK(read(fdr, buf, sizeof(buf)) == -1 && errno == EAGAIN, "read");
	CHECK(write_exact(fdw, fill, CAP - 32) == 0, "prefill");
	CHECK(write(fdw, buf, ATOMIC_MAX) == -1 && errno == EAGAIN, "write 64");
	CHECK(write_exact(fdw, fill, 32) == 0, "fill");
	CHECK(write(fdw, buf, 1) == -1 && errno == EAGAIN, "write full");
	close(fdw);
	close(fdr);
	return 0;
}

/* TC12: signal while sleeping -> -ERESTARTSYS */
static void sig_handler(int sig) { (void)sig; }

static int tc12_signal(void)
{
	struct sigaction sa, old_sa;
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	uint8_t fill[CAP];
	struct io_arg a;
	pthread_t tid;

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(fill, 0x66, sizeof(fill));
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	CHECK(sigaction(SIGUSR1, &sa, &old_sa) == 0, "sigaction");

	memset(&a, 0, sizeof(a));
	a.fd = fdr;
	a.len = 16;
	CHECK(pthread_create(&tid, NULL, reader_fn, &a) == 0, "pthread_create");
	sleep_ms(150);
	pthread_kill(tid, SIGUSR1);
	pthread_join(tid, NULL);
	CHECK(a.ret == -1 && a.err == EINTR, "read EINTR");

	CHECK(write_exact(fdw, fill, sizeof(fill)) == 0, "fill");
	memset(&a, 0, sizeof(a));
	a.fd = fdw;
	a.len = 4;
	CHECK(pthread_create(&tid, NULL, writer_fn, &a) == 0, "pthread_create");
	sleep_ms(150);
	pthread_kill(tid, SIGUSR1);
	pthread_join(tid, NULL);
	CHECK(a.ret == -1 && a.err == EINTR, "write EINTR");
	drain_dev(DEV0);

	/* With SA_RESTART, -ERESTARTSYS restarts the syscall automatically */
	sa.sa_flags = SA_RESTART;
	CHECK(sigaction(SIGUSR1, &sa, NULL) == 0, "sigaction SA_RESTART");
	memset(&a, 0, sizeof(a));
	a.fd = fdr;
	a.len = 16;
	CHECK(pthread_create(&tid, NULL, reader_fn, &a) == 0, "pthread_create");
	sleep_ms(100);
	pthread_kill(tid, SIGUSR1);
	sleep_ms(100);
	CHECK(write(fdw, "OK", 2) == 2, "write OK");
	pthread_join(tid, NULL);
	CHECK(a.ret == 2 && memcmp(a.buf, "OK", 2) == 0, "SA_RESTART");

	sigaction(SIGUSR1, &old_sa, NULL);
	close(fdw);
	close(fdr);
	return 0;
}

/* TC13: invalid user pointer -> -EFAULT, buffer unchanged */
static int tc13_efault(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY | O_NONBLOCK);
	void *volatile bad = NULL;
	char buf[16];

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	CHECK(write(fdw, "HELLO", 5) == 5, "write");
	CHECK(read(fdr, bad, 5) == -1 && errno == EFAULT, "read NULL");
	CHECK(write(fdw, bad, 5) == -1 && errno == EFAULT, "write NULL");
	CHECK(read(fdr, buf, sizeof(buf)) == 5 && memcmp(buf, "HELLO", 5) == 0,
	      "buffer changed");
	close(fdw);
	close(fdr);
	return 0;
}

/* TC14: poll() reports readable when data exists, writable when space exists */
struct poll_arg {
	int fd;
	int ret;
	short revents;
	uint64_t elapsed;
};

static void *poll_fn(void *p)
{
	struct poll_arg *a = p;
	struct pollfd pfd = { .fd = a->fd, .events = POLLIN };
	uint64_t t0 = now_ms();

	a->ret = poll(&pfd, 1, 2000);
	a->revents = pfd.revents;
	a->elapsed = now_ms() - t0;
	return NULL;
}

static int tc14_poll(void)
{
	int fdw = open(DEV0, O_WRONLY);
	int fdr = open(DEV0, O_RDONLY);
	struct pollfd pfd;
	uint8_t fill[CAP];
	struct poll_arg pa = { .fd = fdr };
	pthread_t tid;

	CHECK(fdw >= 0 && fdr >= 0, "open failed");
	memset(fill, 0x88, sizeof(fill));

	pfd = (struct pollfd){ .fd = fdw, .events = POLLIN | POLLOUT };
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLOUT) &&
	      !(pfd.revents & POLLIN), "empty");

	CHECK(write(fdw, "12345", 5) == 5, "write");
	pfd = (struct pollfd){ .fd = fdr, .events = POLLIN | POLLOUT };
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) &&
	      (pfd.revents & POLLOUT), "partial");

	CHECK(write_exact(fdw, fill, CAP - 5) == 0, "fill");
	pfd = (struct pollfd){ .fd = fdw, .events = POLLIN | POLLOUT };
	CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN) &&
	      !(pfd.revents & POLLOUT), "full");

	drain_dev(DEV0);
	CHECK(pthread_create(&tid, NULL, poll_fn, &pa) == 0, "pthread_create");
	sleep_ms(150);
	CHECK(write(fdw, "X", 1) == 1, "write X");
	pthread_join(tid, NULL);
	CHECK(pa.ret == 1 && (pa.revents & POLLIN) && pa.elapsed >= 100,
	      "poll wake");

	close(fdw);
	close(fdr);
	return 0;
}

/* TC16: stress test (4 writers + 4 readers, self-verifying 64B packets) */
struct pkt {
	uint32_t magic;
	uint32_t wid;
	uint64_t seq;
	uint8_t  data[44];
	uint32_t sum;
};
_Static_assert(sizeof(struct pkt) == ATOMIC_MAX, "pkt must be 64 bytes");

static uint32_t fnv1a(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t h = 2166136261U;

	for (size_t i = 0; i < n; i++)
		h = (h ^ b[i]) * 16777619U;
	return h;
}

struct tracker {
	pthread_mutex_t lock;
	uint64_t base, recv, max_seq, dup, oor;
	uint64_t *words;
	size_t cap;
};

static void tracker_add(struct tracker *t, uint64_t seq)
{
	pthread_mutex_lock(&t->lock);
	if (seq < t->base) {
		t->dup++;
		goto out;
	}
	uint64_t off = seq - t->base;
	size_t wi = (size_t)(off >> 6);
	uint64_t bit = 1ULL << (off & 63);

	if (wi >= MAX_TRACK_WORDS) {
		t->oor++;
		goto out;
	}
	if (wi >= t->cap) {
		size_t nc = t->cap ? t->cap : 1024;
		uint64_t *nw;

		while (nc <= wi)
			nc *= 2;
		nw = realloc(t->words, nc * sizeof(uint64_t));
		if (!nw) {
			t->oor++;
			goto out;
		}
		memset(nw + t->cap, 0, (nc - t->cap) * sizeof(uint64_t));
		t->words = nw;
		t->cap = nc;
	}
	if (t->words[wi] & bit) {
		t->dup++;
	} else {
		t->words[wi] |= bit;
		if (t->recv == 0 || seq > t->max_seq)
			t->max_seq = seq;
		t->recv++;
		if (wi == 0 && t->words[0] == UINT64_MAX) {
			size_t s = 0;

			while (s < t->cap && t->words[s] == UINT64_MAX)
				s++;
			memmove(t->words, t->words + s,
				(t->cap - s) * sizeof(uint64_t));
			memset(t->words + (t->cap - s), 0, s * sizeof(uint64_t));
			t->base += (uint64_t)s * 64ULL;
		}
	}
out:
	pthread_mutex_unlock(&t->lock);
}

static int g_duration = STRESS_SEC;

struct stress_ctx {
	atomic_bool stop;
	struct tracker tr[STRESS_WRITERS];
	uint64_t sent[STRESS_WRITERS];
	atomic_uint_fast64_t corrupt, short_rd, io_err;
};

struct sw_arg {
	struct stress_ctx *ctx;
	uint32_t id;
};

static void *stress_w(void *p)
{
	struct sw_arg *a = p;
	int fd = open(DEV0, O_WRONLY);
	struct pkt pkt;
	uint64_t seq = 0;

	if (fd < 0) {
		atomic_fetch_add(&a->ctx->io_err, 1);
		return NULL;
	}
	while (!atomic_load_explicit(&a->ctx->stop, memory_order_relaxed)) {
		pkt.magic = PKT_MAGIC;
		pkt.wid = a->id;
		pkt.seq = seq;
		for (size_t i = 0; i < sizeof(pkt.data); i++)
			pkt.data[i] = (uint8_t)(a->id * 53U + seq * 13U + i);
		pkt.sum = fnv1a(&pkt, offsetof(struct pkt, sum));
		if (write(fd, &pkt, sizeof(pkt)) != (ssize_t)sizeof(pkt)) {
			atomic_fetch_add(&a->ctx->io_err, 1);
			break;
		}
		seq++;
	}
	a->ctx->sent[a->id] = seq;
	close(fd);
	return NULL;
}

static void *stress_r(void *p)
{
	struct stress_ctx *ctx = p;
	int fd = open(DEV0, O_RDONLY);
	struct pkt pkt;

	if (fd < 0) {
		atomic_fetch_add(&ctx->io_err, 1);
		return NULL;
	}
	for (;;) {
		ssize_t n = read(fd, &pkt, sizeof(pkt));

		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			atomic_fetch_add(&ctx->io_err, 1);
			break;
		}
		if (n != (ssize_t)sizeof(pkt)) {
			atomic_fetch_add(&ctx->short_rd, 1);
			continue;
		}
		if (pkt.magic != PKT_MAGIC || pkt.wid >= STRESS_WRITERS ||
		    pkt.sum != fnv1a(&pkt, offsetof(struct pkt, sum))) {
			atomic_fetch_add(&ctx->corrupt, 1);
			continue;
		}
		tracker_add(&ctx->tr[pkt.wid], pkt.seq);
	}
	close(fd);
	return NULL;
}

static int tc16_stress(void)
{
	struct stress_ctx ctx;
	pthread_t wt[STRESS_WRITERS], rt[STRESS_READERS];
	struct sw_arg wa[STRESS_WRITERS];
	int hold_w = open(DEV0, O_WRONLY);
	uint64_t sent = 0, recv = 0, dup = 0, missing = 0, oor = 0;
	int ok = 1;

	CHECK(hold_w >= 0, "open hold_w");
	memset(&ctx, 0, sizeof(ctx));
	atomic_init(&ctx.stop, false);
	for (int i = 0; i < STRESS_WRITERS; i++)
		pthread_mutex_init(&ctx.tr[i].lock, NULL);

	for (int i = 0; i < STRESS_READERS; i++)
		CHECK(pthread_create(&rt[i], NULL, stress_r, &ctx) == 0,
		      "create reader");
	for (int i = 0; i < STRESS_WRITERS; i++) {
		wa[i] = (struct sw_arg){ &ctx, (uint32_t)i };
		CHECK(pthread_create(&wt[i], NULL, stress_w, &wa[i]) == 0,
		      "create writer");
	}

	sleep((unsigned int)g_duration);
	atomic_store(&ctx.stop, true);

	for (int i = 0; i < STRESS_WRITERS; i++)
		pthread_join(wt[i], NULL);
	close(hold_w);
	for (int i = 0; i < STRESS_READERS; i++)
		pthread_join(rt[i], NULL);

	for (int i = 0; i < STRESS_WRITERS; i++) {
		uint64_t s = ctx.sent[i], r = ctx.tr[i].recv;

		sent += s;
		recv += r;
		dup += ctx.tr[i].dup;
		oor += ctx.tr[i].oor;
		if (s > r)
			missing += s - r;
		if (r != s || ctx.tr[i].dup || ctx.tr[i].oor ||
		    (s > 0 && ctx.tr[i].max_seq != s - 1))
			ok = 0;
		free(ctx.tr[i].words);
		pthread_mutex_destroy(&ctx.tr[i].lock);
	}

	printf("  sent=%llu recv=%llu missing=%llu dup=%llu corrupt=%llu short=%llu oor=%llu io_err=%llu\n",
	       (unsigned long long)sent, (unsigned long long)recv,
	       (unsigned long long)missing, (unsigned long long)dup,
	       (unsigned long long)atomic_load(&ctx.corrupt),
	       (unsigned long long)atomic_load(&ctx.short_rd),
	       (unsigned long long)oor,
	       (unsigned long long)atomic_load(&ctx.io_err));

	if (sent == 0 || atomic_load(&ctx.corrupt) ||
	    atomic_load(&ctx.short_rd) || atomic_load(&ctx.io_err))
		ok = 0;
	return ok ? 0 : -1;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "--check-cap") == 0)
		return check_capacity(strtoull(argv[2], NULL, 10)) == 0 ? 0 : 1;

	if (argc == 2 && strcmp(argv[1], "--stress-only") == 0) {
		g_duration = BUGGY_SEC;
		run_tc("TC16", "stress test 4W/4R (10s)", tc16_stress);
		return g_failed == 0 ? 0 : 1;
	}

	run_tc("TC02", "two devices are independent", tc02_independent);
	run_tc("TC04", "stream_open -> lseek returns ESPIPE", tc04_lseek);
	run_tc("TC05", "read FIFO, removes data, wrap-around", tc05_read_fifo);
	run_tc("TC06", "read sleeps when empty and writer open", tc06_read_block);
	run_tc("TC07", "read returns 0 (EOF) when no writer open", tc07_read_eof);
	run_tc("TC08", "write > 64B stores partial space", tc08_write_partial);
	run_tc("TC09", "write sleeps when buffer full", tc09_write_block);
	run_tc("TC10", "write <= 64B atomic, non-interleaving", tc10_write_atomic);
	run_tc("TC11", "O_NONBLOCK returns EAGAIN", tc11_nonblock);
	run_tc("TC12", "signal while sleeping -> -ERESTARTSYS", tc12_signal);
	run_tc("TC13", "invalid user ptr -> EFAULT, buffer unchanged", tc13_efault);
	run_tc("TC14", "poll reports readable and writable", tc14_poll);
	run_tc("TC16", "stress test 4W/4R (60s)", tc16_stress);

	printf("Summary: %d passed, %d failed\n", g_passed, g_failed);
	return g_failed == 0 ? 0 : 1;
}
