// SPDX-License-Identifier: GPL-2.0
/*
 * test_sbpipe.c - bộ test cho /dev/sbpipe0 và /dev/sbpipe1
 *
 * Mỗi test chạy trong một tiến trình con riêng có alarm(): driver bị deadlock
 * sẽ thể hiện là một test THẤT BẠI (timeout) chứ không làm treo cả bộ test.
 * Mã thoát: 0 chỉ khi mọi test đều đạt.
 *
 *   ./test_sbpipe              chạy tất cả
 *   ./test_sbpipe T05 S01      chỉ chạy các test được nêu tên
 *   STRESS_SECS=60 BULK_SECS=15 ./test_sbpipe     thời gian stress (giây)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
static const char *const DEVS[2] = { DEV0, DEV1 };
static size_t CAP = 4096;		/* đọc từ /sys/module/sbpipe/parameters */

/* ------------------------------------------------------- hàm hỗ trợ --- */
#define CHECK(cond, ...) do { if (!(cond)) {				\
	fprintf(stderr, "      CHECK FAILED %s:%d: ", __func__, __LINE__);	\
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); return 1; } } while (0)

static long now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void msleep(int ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

static int xopen(const char *path, int flags)
{
	int fd = open(path, flags);
	if (fd < 0) {
		fprintf(stderr, "      open(%s,%#x): %s\n", path, flags, strerror(errno));
		_exit(1);
	}
	return fd;
}

static uint8_t pat(size_t i) { return (uint8_t)(i * 7 + 3); }	/* mẫu dữ liệu dùng để kiểm tra */

/* làm rỗng thiết bị (chạy trước mỗi test; lúc đó không có writer nào đang mở) */
static void drain(const char *path)
{
	char tmp[4096];
	size_t total = 0;
	ssize_t n;
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	if (fd < 0)
		return;
	/* có giới hạn: driver lỗi/hỏng trạng thái có thể trả dữ liệu "ma" vô tận */
	while ((n = read(fd, tmp, sizeof(tmp))) > 0 && total < (4u << 20))
		total += (size_t)n;
	if (total >= (4u << 20))
		fprintf(stderr, "      WARNING: %s never became empty (corrupted state)\n", path);
	close(fd);
}

/* làm đầy thiết bị đến byte cuối cùng qua fd non-blocking; trả về số byte đã ghi */
static size_t fill_nb(int fd)
{
	size_t total = 0;
	uint8_t chunk[64];
	ssize_t r;
	size_t i;

	for (;;) {
		for (i = 0; i < sizeof(chunk); i++)
			chunk[i] = pat(total + i);
		r = write(fd, chunk, sizeof(chunk));
		if (r < 0)
			break;
		total += (size_t)r;
	}
	for (;;) {			/* những byte cuối, ghi từng byte một */
		uint8_t b = pat(total);
		r = write(fd, &b, 1);
		if (r != 1)
			break;
		total++;
	}
	return total;
}

/* read/write chặn chạy ở luồng nền, dùng để quan sát "có đang ngủ không?" */
struct bg {
	int fd, is_write;
	void *buf;
	size_t len;
	atomic_int done;
	ssize_t ret;
	int err;
	pthread_t th;
};

static void *bg_main(void *p)
{
	struct bg *b = p;
	b->ret = b->is_write ? write(b->fd, b->buf, b->len)
			     : read(b->fd, b->buf, b->len);
	b->err = errno;
	atomic_store(&b->done, 1);
	return NULL;
}

static void bg_start(struct bg *b, int fd, int is_write, void *buf, size_t len)
{
	memset(b, 0, sizeof(*b));
	b->fd = fd; b->is_write = is_write; b->buf = buf; b->len = len;
	pthread_create(&b->th, NULL, bg_main, b);
}

static int bg_wait(struct bg *b, int ms)	/* 1 = đã xong trong vòng ms mili-giây */
{
	long end = now_ms() + ms;
	while (now_ms() < end) {
		if (atomic_load(&b->done))
			return 1;
		msleep(5);
	}
	return atomic_load(&b->done);
}

static void bg_join(struct bg *b) { pthread_join(b->th, NULL); }

static int sbpipe_ok_ptr_pair(void **good, void **bad)
{
	/* hai trang: trang đầu đọc/ghi được, trang sau PROT_NONE */
	long pg = sysconf(_SC_PAGESIZE);
	char *m = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED)
		return -1;
	if (mprotect(m + pg, pg, PROT_NONE))
		return -1;
	*good = m;
	*bad = m + pg;
	return 0;
}

/* ------------------------------------------------------ test hành vi --- */

/* R1: read khi có dữ liệu -> tối đa số byte yêu cầu, byte cũ nhất trước */
static int t_read_order(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	char buf[32] = { 0 };

	CHECK(write(w, "0123456789", 10) == 10, "write 10");
	CHECK(read(r, buf, 4) == 4 && !memcmp(buf, "0123", 4), "first read must give oldest 4 bytes");
	memset(buf, 0, sizeof(buf));
	CHECK(read(r, buf, 32) == 6 && !memcmp(buf, "456789", 6),
	      "second read must return the remaining 6 (less than asked, no sleep)");
	return 0;
}

/* R1: byte đã đọc bị xóa khỏi buffer (không bao giờ đọc hai lần) */
static int t_read_removes(void)
{
	int w = xopen(DEV0, O_WRONLY), r1 = xopen(DEV0, O_RDONLY);
	int r2 = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	char buf[16];

	CHECK(write(w, "ABCDEFGH", 8) == 8, "write");
	CHECK(read(r1, buf, 8) == 8, "first reader gets 8");
	CHECK(read(r2, buf, 8) == -1 && errno == EAGAIN, "second reader must find nothing (EAGAIN), got errno %d", errno);
	return 0;
}

/* R1/R4: đúng thứ tự FIFO và đúng số byte qua nhiều lần quấn vòng ring */
static int t_wraparound(void)
{
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK), r = xopen(DEV0, O_RDONLY);
	uint8_t *wb = malloc(CAP), *rb = malloc(CAP);
	size_t wpos = 0, rpos = 0, model = 0, k, i;
	unsigned seed = 12345;
	int round;

	for (round = 0; round < 3000; round++) {
		seed = seed * 1103515245u + 12345u;
		if (model < CAP) {
			k = 1 + (seed >> 8) % (CAP - model);
			for (i = 0; i < k; i++) wb[i] = pat(wpos + i);
			CHECK(write(w, wb, k) == (ssize_t)k, "round %d: write(%zu) with %zu free", round, k, CAP - model);
			wpos += k; model += k;
		}
		seed = seed * 1103515245u + 12345u;
		if (model) {
			k = 1 + (seed >> 8) % model;
			ssize_t n = read(r, rb, k);
			CHECK(n == (ssize_t)k, "round %d: read(%zu) returned %zd", round, k, n);
			for (i = 0; i < k; i++)
				CHECK(rb[i] == pat(rpos + i), "round %d: byte %zu out of order", round, rpos + i);
			rpos += k; model -= k;
		}
	}
	CHECK(wpos > 8 * CAP, "ring should have wrapped many times (%zu bytes moved)", wpos);
	return 0;
}

/* R3: rỗng và không còn writer nào -> read trả 0 ngay */
static int t_eof_no_writer(void)
{
	int r = xopen(DEV0, O_RDONLY);
	char c;
	CHECK(read(r, &c, 1) == 0, "read must return 0 (EOF)");
	CHECK(read(r, &c, 1) == 0, "EOF is repeatable");
	return 0;
}

/* R2 + C2: reader ngủ khi buffer rỗng còn writer; writer (cùng thiết bị)
 * phải lấy được lock để đánh thức reader */
static int t_read_sleeps(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	char buf[16] = { 0 };
	struct bg b;
	long t0;

	bg_start(&b, r, 0, buf, sizeof(buf));
	CHECK(!bg_wait(&b, 300), "read() on empty buffer returned instead of sleeping");
	t0 = now_ms();
	CHECK(write(w, "hello", 5) == 5, "write while reader sleeps");
	CHECK(now_ms() - t0 < 500, "write took too long: lock held by the sleeper?");
	CHECK(bg_wait(&b, 2000), "reader not woken up by write");
	bg_join(&b);
	CHECK(b.ret == 5 && !memcmp(buf, "hello", 5), "reader got %zd bytes", b.ret);
	return 0;
}

/* R3: reader đang ngủ nhận EOF khi writer cuối đóng; có dữ liệu thì trả dữ liệu trước, rồi mới 0 */
static int t_eof_wakeup(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	char buf[8];
	struct bg b;

	CHECK(write(w, "abc", 3) == 3, "write");
	close(w);
	CHECK(read(r, buf, 8) == 3, "buffered data must still be delivered after the writer closed");
	CHECK(read(r, buf, 8) == 0, "then EOF");

	w = xopen(DEV0, O_WRONLY);
	bg_start(&b, r, 0, buf, sizeof(buf));
	CHECK(!bg_wait(&b, 300), "reader should sleep while a writer is open");
	close(w);
	CHECK(bg_wait(&b, 2000), "closing the last writer must wake the reader");
	bg_join(&b);
	CHECK(b.ret == 0, "woken reader must see EOF, got %zd", b.ret);
	return 0;
}

/* R4: write khi còn chỗ trống thì lưu nhiều byte nhất có thể */
static int t_write_partial(void)
{
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK), r = xopen(DEV0, O_RDONLY);
	uint8_t *big = malloc(CAP + 500), *rb = malloc(CAP + 500);
	size_t i;

	for (i = 0; i < CAP + 500; i++) big[i] = pat(i);
	CHECK(write(w, big, CAP + 500) == (ssize_t)CAP, "write(CAP+500) on empty buffer must store CAP bytes");
	CHECK(write(w, big, 100) == -1 && errno == EAGAIN, "full: nonblocking write must give EAGAIN");
	CHECK(read(r, rb, CAP + 500) == (ssize_t)CAP && !memcmp(rb, big, CAP), "content mismatch after full write");

	/* ghi CAP-10 byte, sau đó write 100 byte chỉ được lưu 10 byte */
	CHECK(write(w, big, CAP - 10) == (ssize_t)(CAP - 10), "write CAP-10");
	CHECK(write(w, big + CAP - 10, 100) == 10, "write(100) with 10 free must return 10");
	CHECK(read(r, rb, CAP) == (ssize_t)CAP && !memcmp(rb, big, CAP), "content mismatch after partial write");
	return 0;
}

/* R5: write khi buffer đầy thì ngủ đến khi có reader giải phóng chỗ */
static int t_write_sleeps(void)
{
	int w = xopen(DEV0, O_WRONLY), wnb = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int r = xopen(DEV0, O_RDONLY);
	uint8_t data[100], tmp[64];
	struct bg b;
	size_t i;

	CHECK(fill_nb(wnb) == CAP, "could not fill the buffer to capacity %zu", CAP);
	for (i = 0; i < sizeof(data); i++) data[i] = 0xEE;
	bg_start(&b, w, 1, data, sizeof(data));
	CHECK(!bg_wait(&b, 300), "write() on full buffer returned instead of sleeping");
	CHECK(read(r, tmp, 40) == 40, "reader frees 40 bytes");
	CHECK(bg_wait(&b, 2000), "sleeping writer not woken by read");
	bg_join(&b);
	CHECK(b.ret == 40, "writer should store the 40 free bytes, got %zd", b.ret);
	return 0;
}

/* R6: write <=64 byte là trọn gói hoặc không, kể cả khi thiếu chỗ */
static int t_write_atomic_small(void)
{
	int wnb = xopen(DEV0, O_WRONLY | O_NONBLOCK), w = xopen(DEV0, O_WRONLY);
	int r = xopen(DEV0, O_RDONLY);
	uint8_t data[20], *tmp = malloc(CAP + 64);
	struct bg b;
	size_t i, total;

	memset(data, 0xAB, sizeof(data));
	total = CAP - 10;			/* chừa đúng 10 byte trống */
	for (i = 0; i < total; i += 1) {
		uint8_t c = pat(i);
		CHECK(write(wnb, &c, 1) == 1, "prefill byte %zu", i);
	}
	CHECK(write(wnb, data, 20) == -1 && errno == EAGAIN,
	      "20-byte write with 10 free must be refused (EAGAIN), not split");
	bg_start(&b, w, 1, data, 20);
	CHECK(!bg_wait(&b, 300), "blocking 20-byte write must sleep, not store 10");
	CHECK(read(r, tmp, 5) == 5, "free 5 more (15 free)");
	CHECK(!bg_wait(&b, 300), "still not enough room (15<20): must keep sleeping");
	CHECK(read(r, tmp, 5) == 5, "free 5 more (20 free)");
	CHECK(bg_wait(&b, 2000), "writer not woken when 20 bytes fit");
	bg_join(&b);
	CHECK(b.ret == 20, "all 20 bytes expected, got %zd", b.ret);
	CHECK(read(r, tmp, CAP + 64) == (ssize_t)(total - 10 + 20), "total bytes left in buffer");
	CHECK(!memcmp(tmp + total - 10, data, 20), "the 20 bytes must be contiguous");
	return 0;
}

/* R7: O_NONBLOCK */
static int t_nonblock(void)
{
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int rnb = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	char c = 'x';

	CHECK(read(rnb, &c, 1) == -1 && errno == EAGAIN, "empty + writer open: read must be EAGAIN");
	CHECK(fill_nb(w) == CAP, "fill");
	CHECK(write(w, &c, 1) == -1 && errno == EAGAIN, "full: write must be EAGAIN");
	close(w);
	drain(DEV0);
	CHECK(read(rnb, &c, 1) == 0, "empty + no writer: nonblocking read must give 0, not EAGAIN");
	return 0;
}

/* ---- signal (R8) ---- */
static atomic_int sig_hits;
static void on_usr1(int s) { (void)s; atomic_fetch_add(&sig_hits, 1); }

struct sigsender { pthread_t target; int delay_ms; };
static void *sig_thread(void *p)
{
	struct sigsender *s = p;
	msleep(s->delay_ms);
	pthread_kill(s->target, SIGUSR1);
	return NULL;
}

static void install_usr1(int flags)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr1;
	sa.sa_flags = flags;
	sigaction(SIGUSR1, &sa, NULL);
	atomic_store(&sig_hits, 0);
}

/* R8: signal khi read đang ngủ -> -ERESTARTSYS (thành EINTR nếu không có SA_RESTART) */
static int t_signal_read(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	struct sigsender s = { pthread_self(), 200 };
	pthread_t th;
	char c;
	ssize_t n;

	(void)w;
	install_usr1(0);
	pthread_create(&th, NULL, sig_thread, &s);
	n = read(r, &c, 1);
	pthread_join(th, NULL);
	CHECK(n == -1 && errno == EINTR, "read must fail with EINTR, got %zd errno %d", n, errno);
	CHECK(atomic_load(&sig_hits) == 1, "handler must have run");
	CHECK(write(w, "k", 1) == 1 && read(r, &c, 1) == 1 && c == 'k', "device usable after the signal");
	return 0;
}

/* R8: tương tự cho write đang ngủ trên buffer đầy */
static int t_signal_write(void)
{
	int w = xopen(DEV0, O_WRONLY), wnb = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	int r = xopen(DEV0, O_RDONLY);
	struct sigsender s = { pthread_self(), 200 };
	pthread_t th;
	char c = 'z';
	ssize_t n;

	CHECK(fill_nb(wnb) == CAP, "fill");
	install_usr1(0);
	pthread_create(&th, NULL, sig_thread, &s);
	n = write(w, &c, 1);
	pthread_join(th, NULL);
	CHECK(n == -1 && errno == EINTR, "write must fail with EINTR, got %zd errno %d", n, errno);
	CHECK(read(r, &c, 1) == 1, "device usable after the signal");
	return 0;
}

struct delayed_write { int fd, delay_ms; const char *data; size_t len; };
static void *dw_thread(void *p)
{
	struct delayed_write *d = p;
	msleep(d->delay_ms);
	if (write(d->fd, d->data, d->len) != (ssize_t)d->len)
		fprintf(stderr, "      delayed write failed\n");
	return NULL;
}

/* R8: với SA_RESTART kernel tự gọi lại: chứng tỏ driver trả -ERESTARTSYS */
static int t_signal_restart(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	struct sigsender s = { pthread_self(), 150 };
	struct delayed_write dw = { w, 450, "restart", 7 };
	pthread_t t1, t2;
	char buf[16] = { 0 };
	ssize_t n;

	install_usr1(SA_RESTART);
	pthread_create(&t1, NULL, sig_thread, &s);
	pthread_create(&t2, NULL, dw_thread, &dw);
	n = read(r, buf, sizeof(buf));
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);
	CHECK(atomic_load(&sig_hits) == 1, "handler must have run");
	CHECK(n == 7 && !memcmp(buf, "restart", 7),
	      "read must be transparently restarted and return the data, got %zd errno %d", n, errno);
	return 0;
}

/* ---- con trỏ user không hợp lệ (R9) ---- */
static void *volatile null_ptr;
static int t_efault_read(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	void *good, *bad;
	char buf[32] = { 0 };
	long pg = sysconf(_SC_PAGESIZE);

	CHECK(sbpipe_ok_ptr_pair(&good, &bad) == 0, "mmap");
	CHECK(write(w, "0123456789", 10) == 10, "write");
	CHECK(read(r, bad, 10) == -1 && errno == EFAULT, "PROT_NONE pointer: expected EFAULT, errno %d", errno);
	CHECK(read(r, null_ptr, 10) == -1 && errno == EFAULT, "NULL pointer: expected EFAULT, errno %d", errno);
	/* buffer nằm vắt qua ranh giới vùng hợp lệ/không hợp lệ */
	CHECK(read(r, (char *)good + pg - 4, 10) == -1 && errno == EFAULT, "partly invalid buffer: expected EFAULT");
	CHECK(read(r, buf, sizeof(buf)) == 10 && !memcmp(buf, "0123456789", 10),
	      "all 10 bytes must still be in the buffer after the failed reads");
	return 0;
}

static int t_efault_write(void)
{
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	void *good, *bad;
	char buf[64] = { 0 };
	long pg = sysconf(_SC_PAGESIZE);

	CHECK(sbpipe_ok_ptr_pair(&good, &bad) == 0, "mmap");
	CHECK(read(r, buf, 1) == -1 && errno == EAGAIN, "starts empty");
	CHECK(write(w, bad, 10) == -1 && errno == EFAULT, "PROT_NONE pointer: expected EFAULT, errno %d", errno);
	CHECK(write(w, null_ptr, 100) == -1 && errno == EFAULT, "NULL pointer (100 bytes): expected EFAULT");
	memset((char *)good + pg - 30, 'Q', 30);
	CHECK(write(w, (char *)good + pg - 30, 60) == -1 && errno == EFAULT,
	      "half-valid source buffer: expected EFAULT");
	CHECK(read(r, buf, sizeof(buf)) == -1 && errno == EAGAIN, "no byte may have been stored by failed writes");
	CHECK(write(w, "ABCDE", 5) == 5, "good write after failures");
	CHECK(write(w, bad, 7) == -1 && errno == EFAULT, "EFAULT again with data present");
	CHECK(read(r, buf, sizeof(buf)) == 5 && !memcmp(buf, "ABCDE", 5), "buffer must hold exactly ABCDE");
	return 0;
}

/* ---- poll (R10) ---- */
static short poll_now(int fd, short ev, int tmo)
{
	struct pollfd p = { fd, ev, 0 };
	int n = poll(&p, 1, tmo);
	return n > 0 ? p.revents : 0;
}

static int t_poll_states(void)
{
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	char c = 'p', tmp[8];

	CHECK(!(poll_now(fd, POLLIN, 0) & POLLIN), "empty: must NOT be readable");
	CHECK(poll_now(fd, POLLOUT, 0) & POLLOUT, "empty: must be writable");
	CHECK(write(fd, &c, 1) == 1, "write 1 byte");
	CHECK(poll_now(fd, POLLIN, 0) & POLLIN, "with data: must be readable");
	CHECK(fill_nb(fd) == CAP - 1, "fill");
	CHECK(!(poll_now(fd, POLLOUT, 0) & POLLOUT), "full: must NOT be writable");
	CHECK(poll_now(fd, POLLIN, 0) & POLLIN, "full: must be readable");
	CHECK(read(fd, tmp, 1) == 1, "read 1");
	CHECK(poll_now(fd, POLLOUT, 0) & POLLOUT, "1 byte free: must be writable again");
	return 0;
}

struct pollbg { int fd; short ev; int tmo; atomic_int done; short rev; pthread_t th; };
static void *pollbg_main(void *p)
{
	struct pollbg *b = p;
	b->rev = poll_now(b->fd, b->ev, b->tmo);
	atomic_store(&b->done, 1);
	return NULL;
}
static void pollbg_start(struct pollbg *b, int fd, short ev)
{
	memset(b, 0, sizeof(*b));
	b->fd = fd; b->ev = ev; b->tmo = 5000;
	pthread_create(&b->th, NULL, pollbg_main, b);
}
static int pollbg_wait(struct pollbg *b, int ms)
{
	long end = now_ms() + ms;
	while (now_ms() < end && !atomic_load(&b->done))
		msleep(5);
	return atomic_load(&b->done);
}

/* poll() đang ngủ được đánh thức bởi write / read / writer cuối đóng */
static int t_poll_wakeup(void)
{
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK), r = xopen(DEV0, O_RDONLY);
	struct pollbg b;
	char c = 'x', tmp[8];

	pollbg_start(&b, r, POLLIN);
	CHECK(!pollbg_wait(&b, 300), "poll(POLLIN) on empty buffer must sleep");
	CHECK(write(w, &c, 1) == 1, "write");
	CHECK(pollbg_wait(&b, 2000), "poll(POLLIN) not woken by write");
	pthread_join(b.th, NULL);
	CHECK(b.rev & POLLIN, "revents %#x", b.rev);
	CHECK(read(r, tmp, 8) == 1, "drain");

	CHECK(fill_nb(w) == CAP, "fill");
	pollbg_start(&b, w, POLLOUT);
	CHECK(!pollbg_wait(&b, 300), "poll(POLLOUT) on full buffer must sleep");
	CHECK(read(r, tmp, 1) == 1, "read 1");
	CHECK(pollbg_wait(&b, 2000), "poll(POLLOUT) not woken by read");
	pthread_join(b.th, NULL);
	CHECK(b.rev & POLLOUT, "revents %#x", b.rev);

	drain(DEV0);			/* buffer rỗng, reader poll chờ POLLIN */
	pollbg_start(&b, r, POLLIN);
	CHECK(!pollbg_wait(&b, 300), "reader poll sleeps while writer is open");
	close(w);
	CHECK(pollbg_wait(&b, 2000), "poll not woken by last writer closing");
	pthread_join(b.th, NULL);
	CHECK((b.rev & POLLIN) && (b.rev & POLLHUP), "expected POLLIN|POLLHUP at EOF, revents %#x", b.rev);
	CHECK(read(r, tmp, 8) == 0, "read after EOF poll must return 0");
	return 0;
}

/* Chờ tới khi ít nhất một luồng nền xong (tối đa max_ms), rồi chờ thêm settle_ms
 * để các luồng khác (nếu driver sai) kịp trả về, rồi đếm lại. Không dùng mốc
 * cố định ngắn: trên guest chậm (QEMU không KVM + PROVE_LOCKING) người thắng
 * có thể cần hơn 40 ms mới trả về, và đó không phải lỗi của driver. */
static int settle_count(struct bg *b, int n, int *win, int max_ms, int settle_ms)
{
	long end = now_ms() + max_ms;
	int i, cnt;

	while (now_ms() < end) {
		for (cnt = 0, i = 0; i < n; i++)
			cnt += atomic_load(&b[i].done);
		if (cnt)
			break;
		msleep(5);
	}
	msleep(settle_ms);
	for (cnt = 0, i = 0; i < n; i++)
		if (atomic_load(&b[i].done)) { cnt++; *win = i; }
	return cnt;
}

/* C2 (kiểm tra lại điều kiện sau khi thức), phía reader. Mỗi vòng: NR reader
 * cùng ngủ trên buffer rỗng; một lần write 1 byte đánh thức tất cả nhưng chỉ
 * một reader lấy được byte. Các reader còn lại phải quay về ngủ (không được
 * trả 0 hay trả rỗng). Cửa sổ race hẹp nên lặp nhiều vòng. */
#define RC_ROUNDS 60
#define RC_N 6
static int t_recheck_reader(void)
{
	int round, i;

	for (round = 0; round < RC_ROUNDS; round++) {
		int w = xopen(DEV0, O_WRONLY), r[RC_N], ndone = 0, win = -1;
		char buf[RC_N][8];
		struct bg b[RC_N];

		for (i = 0; i < RC_N; i++) {
			r[i] = xopen(DEV0, O_RDONLY);
			memset(buf[i], 0, 8);
			bg_start(&b[i], r[i], 0, buf[i], 8);
		}
		msleep(100);			/* cho cả 6 reader kịp ngủ */
		CHECK(write(w, "A", 1) == 1, "round %d: write 1 byte", round);
		ndone = settle_count(b, RC_N, &win, 2000, 100);
		CHECK(ndone == 1, "round %d: %d readers returned after a 1-byte write, expected exactly 1 "
		      "(the others must go back to sleep)", round, ndone);
		CHECK(win >= 0 && b[win].ret == 1 && buf[win][0] == 'A', "round %d: winner got %zd bytes", round, b[win].ret);
		close(w);			/* hết writer: các reader còn lại nhận EOF hợp lệ */
		for (i = 0; i < RC_N; i++) {
			CHECK(bg_wait(&b[i], 2000), "round %d: reader %d not woken by EOF", round, i);
			bg_join(&b[i]);
			close(r[i]);
		}
	}
	return 0;
}

/* C2, phía writer. Mỗi vòng: buffer đầy, NW writer (20 byte, ghi nguyên tử)
 * cùng ngủ. Một lần read 20 byte đánh thức tất cả nhưng chỉ đủ chỗ cho một.
 * Các writer còn lại phải ngủ tiếp chứ không được trả về 0 byte. */
#define RW_N 6
static int t_recheck_writer(void)
{
	int round, i, k;

	for (round = 0; round < RC_ROUNDS; round++) {
		int wnb = xopen(DEV0, O_WRONLY | O_NONBLOCK), r = xopen(DEV0, O_RDONLY);
		int w[RW_N], ndone = 0, left, win = -1;
		uint8_t d[RW_N][20], tmp[64];
		struct bg b[RW_N];

		drain(DEV0);
		CHECK(fill_nb(wnb) == CAP, "round %d: fill to capacity", round);
		for (i = 0; i < RW_N; i++) {
			memset(d[i], 0xA0 + i, 20);
			w[i] = xopen(DEV0, O_WRONLY);
			bg_start(&b[i], w[i], 1, d[i], 20);
		}
		msleep(100);			/* cho cả 6 writer kịp ngủ */
		CHECK(read(r, tmp, 20) == 20, "round %d: free 20 bytes", round);
		ndone = settle_count(b, RW_N, &win, 2000, 100);
		for (i = 0; i < RW_N; i++)
			if (atomic_load(&b[i].done))
				CHECK(b[i].ret == 20, "round %d: writer wrote %zd", round, b[i].ret);
		CHECK(ndone == 1, "round %d: %d writers returned with room for only one, expected exactly 1 "
		      "(the others must go back to sleep)", round, ndone);
		for (left = RW_N - 1, k = 0; left > 0 && k < 100; k++) {	/* giải phóng dần cho các writer còn lại */
			CHECK(read(r, tmp, 20) == 20, "round %d: free 20 more bytes", round);
			msleep(50);
			for (ndone = 0, i = 0; i < RW_N; i++)
				ndone += atomic_load(&b[i].done);
			left = RW_N - ndone;
		}
		for (i = 0; i < RW_N; i++) {
			CHECK(bg_wait(&b[i], 2000), "round %d: writer %d never completed", round, i);
			bg_join(&b[i]);
			CHECK(b[i].ret == 20, "round %d: writer %d wrote %zd instead of 20", round, i, b[i].ret);
			close(w[i]);
		}
		close(wnb);
		close(r);
	}
	return 0;
}

/* ---- cấu trúc ---- */
static int t_stream(void)
{
	int i;
	char c;
	for (i = 0; i < 2; i++) {
		int fd = xopen(DEVS[i], O_RDWR | O_NONBLOCK);
		CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE, "%s: lseek(SEEK_SET) errno %d", DEVS[i], errno);
		CHECK(lseek(fd, 0, SEEK_CUR) == -1 && errno == ESPIPE, "%s: lseek(SEEK_CUR)", DEVS[i]);
		CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE, "%s: lseek(SEEK_END)", DEVS[i]);
		CHECK(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE, "%s: pread must be ESPIPE", DEVS[i]);
		close(fd);
	}
	return 0;
}

static int t_nodes(void)
{
	struct stat s0, s1;
	char line[256];
	int found = 0;
	FILE *f;

	CHECK(stat(DEV0, &s0) == 0 && stat(DEV1, &s1) == 0, "device nodes missing");
	CHECK(S_ISCHR(s0.st_mode) && S_ISCHR(s1.st_mode), "must be character devices");
	CHECK(major(s0.st_rdev) == major(s1.st_rdev), "same major expected");
	CHECK(minor(s1.st_rdev) == minor(s0.st_rdev) + 1, "consecutive minors expected");
	CHECK(access("/sys/class/sbpipe/sbpipe0/dev", R_OK) == 0 &&
	      access("/sys/class/sbpipe/sbpipe1/dev", R_OK) == 0, "class devices missing in sysfs");
	f = fopen("/proc/devices", "r");
	CHECK(f != NULL, "/proc/devices");
	while (fgets(line, sizeof(line), f)) {
		unsigned m; char name[64];
		if (sscanf(line, "%u %63s", &m, name) == 2 && !strcmp(name, "sbpipe") && m == major(s0.st_rdev))
			found = 1;
	}
	fclose(f);
	CHECK(found, "major %u not listed as sbpipe in /proc/devices", major(s0.st_rdev));
	fprintf(stderr, "      major=%u minors=%u,%u\n", major(s0.st_rdev), minor(s0.st_rdev), minor(s1.st_rdev));
	return 0;
}

/* hai thiết bị không dùng chung trạng thái */
static int t_isolation(void)
{
	int w0 = xopen(DEV0, O_WRONLY | O_NONBLOCK), r0 = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	int w1 = xopen(DEV1, O_WRONLY | O_NONBLOCK), r1 = xopen(DEV1, O_RDONLY | O_NONBLOCK);
	char buf[16] = { 0 };

	CHECK(write(w0, "ZERO", 4) == 4, "write dev0");
	CHECK(read(r1, buf, 16) == -1 && errno == EAGAIN, "data written to dev0 must not appear on dev1");
	CHECK(fill_nb(w0) == CAP - 4, "fill dev0");
	CHECK(write(w1, "ONE", 3) == 3, "dev1 must be writable while dev0 is full");
	CHECK(read(r1, buf, 16) == 3 && !memcmp(buf, "ONE", 3), "dev1 content");
	close(w1);
	CHECK(read(r1, buf, 16) == 0, "dev1 has no writer: EOF");
	CHECK(read(r0, buf, 4) == 4 && !memcmp(buf, "ZERO", 4), "dev0 still has its own data");
	CHECK(write(w0, "q", 1) == 1, "dev0 has space again after 4 bytes were read");
	return 0;
}

static int t_capacity(void)
{
	int w = xopen(DEV0, O_WRONLY | O_NONBLOCK), w1 = xopen(DEV1, O_WRONLY | O_NONBLOCK);
	size_t c0 = fill_nb(w), c1 = fill_nb(w1);
	CHECK(c0 == CAP && c1 == CAP, "measured capacities %zu / %zu, module parameter says %zu", c0, c1, CAP);
	fprintf(stderr, "      capacity = %zu bytes per device\n", CAP);
	return 0;
}

/* ------------------------------------------------------- test stress --- */
/*
 * S01: 4 writer + 4 reader trên mỗi thiết bị, cả HAI thiết bị chạy cùng lúc.
 * Mỗi lần write là một bản ghi 61 byte (<= 64 nên phải nguyên tử). 61 không
 * chia hết capacity nên bản ghi thường xuyên bị quấn qua cuối ring.
 * Bản ghi = 'S','B', dev, writer, seq(le32), payload..., FNV-1a(le32).
 * Reader đọc đúng 61 byte: nhờ ghi nguyên tử, mỗi lần read phải trả về đúng
 * một bản ghi nguyên vẹn. Bitmap theo từng writer chứng minh mỗi (writer,seq)
 * được đọc đúng một lần.
 */
#define REC	61
#define NW	4
#define NR	4
#define MAXSEQ	(1u << 22)

static uint32_t fnv(const uint8_t *p, size_t n)
{
	uint32_t h = 2166136261u;
	while (n--) { h ^= *p++; h *= 16777619u; }
	return h;
}

struct s1 {
	int dev;
	int wfd[NW], rfd[NR];
	atomic_int stop;
	atomic_ullong wrote[NW];
	atomic_ullong rd, bad_sum, bad_hdr, dup, short_rd, order, rd_err, wr_err;
	uint8_t *seen[NW];
	pthread_t wth[NW], rth[NR];
	int widx[NW], ridx[NR];
};
static struct s1 g1[2];

struct s1arg { struct s1 *g; int idx; };

static void *s1_writer(void *p)
{
	struct s1arg *a = p;
	struct s1 *g = a->g;
	uint8_t rec[REC];
	uint32_t seq, i, h;

	for (seq = 0; seq < MAXSEQ && !atomic_load(&g->stop); seq++) {
		rec[0] = 'S'; rec[1] = 'B'; rec[2] = (uint8_t)g->dev; rec[3] = (uint8_t)a->idx;
		memcpy(rec + 4, &seq, 4);
		for (i = 8; i < REC - 4; i++)
			rec[i] = (uint8_t)(seq * 131 + i * 17 + a->idx * 29);
		h = fnv(rec, REC - 4);
		memcpy(rec + REC - 4, &h, 4);
		if (write(g->wfd[a->idx], rec, REC) != REC) {
			atomic_fetch_add(&g->wr_err, 1);
			break;
		}
		atomic_store(&g->wrote[a->idx], seq + 1);
	}
	close(g->wfd[a->idx]);
	return NULL;
}

static void *s1_reader(void *p)
{
	struct s1arg *a = p;
	struct s1 *g = a->g;
	uint8_t rec[REC];
	int64_t last[NW];
	ssize_t n;
	int i;

	for (i = 0; i < NW; i++) last[i] = -1;
	for (;;) {
		n = read(g->rfd[a->idx], rec, REC);
		if (n == 0)
			break;				/* EOF: hết writer và buffer rỗng */
		if (n < 0) { atomic_fetch_add(&g->rd_err, 1); break; }
		if (n != REC) { atomic_fetch_add(&g->short_rd, 1); continue; }
		uint32_t h, seq;
		memcpy(&h, rec + REC - 4, 4);
		if (h != fnv(rec, REC - 4)) { atomic_fetch_add(&g->bad_sum, 1); continue; }
		if (rec[0] != 'S' || rec[1] != 'B' || rec[2] != g->dev || rec[3] >= NW) {
			atomic_fetch_add(&g->bad_hdr, 1);
			continue;
		}
		memcpy(&seq, rec + 4, 4);
		if (seq >= MAXSEQ) { atomic_fetch_add(&g->bad_hdr, 1); continue; }
		uint8_t bit = 1u << (seq & 7);
		uint8_t old = __atomic_fetch_or(&g->seen[rec[3]][seq >> 3], bit, __ATOMIC_RELAXED);
		if (old & bit)
			atomic_fetch_add(&g->dup, 1);
		if ((int64_t)seq <= last[rec[3]])
			atomic_fetch_add(&g->order, 1);	/* vi phạm thứ tự FIFO của từng writer */
		last[rec[3]] = seq;
		atomic_fetch_add(&g->rd, 1);
	}
	return NULL;
}

static int join_timeout(pthread_t t, int secs)
{
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += secs;
	return pthread_timedjoin_np(t, NULL, &ts);
}

/* in các bộ đếm của một nhóm thiết bị; trả 1 nếu có bất biến bị vi phạm */
static int s1_report(int d, struct s1 *g)
{
	unsigned long long wrote = 0, lost = 0, s;
	int i;

	for (i = 0; i < NW; i++) {
		unsigned long long w = atomic_load(&g->wrote[i]);
		wrote += w;
		for (s = 0; s < w; s++)
			if (!(g->seen[i][s >> 3] & (1u << (s & 7))))
				lost++;
	}
	fprintf(stderr, "      dev%d: wrote=%llu read=%llu lost=%llu dup=%llu bad_checksum=%llu bad_header=%llu short_reads=%llu fifo_viol=%llu rd_err=%llu wr_err=%llu\n",
		d, wrote, (unsigned long long)atomic_load(&g->rd), lost,
		(unsigned long long)atomic_load(&g->dup), (unsigned long long)atomic_load(&g->bad_sum),
		(unsigned long long)atomic_load(&g->bad_hdr), (unsigned long long)atomic_load(&g->short_rd),
		(unsigned long long)atomic_load(&g->order), (unsigned long long)atomic_load(&g->rd_err),
		(unsigned long long)atomic_load(&g->wr_err));
	return wrote == 0 || lost || atomic_load(&g->dup) || atomic_load(&g->bad_sum) ||
	       atomic_load(&g->bad_hdr) || atomic_load(&g->short_rd) || atomic_load(&g->order) ||
	       atomic_load(&g->rd_err) || atomic_load(&g->wr_err) || wrote != atomic_load(&g->rd);
}

static int t_stress_records(void)
{
	struct s1arg wa[2][NW], ra[2][NR];
	int secs = getenv("STRESS_SECS") ? atoi(getenv("STRESS_SECS")) : 60;
	int d, i, fail = 0;

	fprintf(stderr, "      %d s, 2 devices x (%d writers + %d readers), %d-byte records\n", secs, NW, NR, REC);
	for (d = 0; d < 2; d++) {
		struct s1 *g = &g1[d];
		memset(g, 0, sizeof(*g));
		g->dev = d;
		for (i = 0; i < NW; i++) g->seen[i] = calloc(MAXSEQ / 8, 1);
		for (i = 0; i < NW; i++) g->wfd[i] = xopen(DEVS[d], O_WRONLY);	/* mở writer trước để reader không gặp EOF sớm */
		for (i = 0; i < NR; i++) g->rfd[i] = xopen(DEVS[d], O_RDONLY);
	}
	for (d = 0; d < 2; d++) {
		for (i = 0; i < NR; i++) {
			ra[d][i] = (struct s1arg){ &g1[d], i };
			pthread_create(&g1[d].rth[i], NULL, s1_reader, &ra[d][i]);
		}
		for (i = 0; i < NW; i++) {
			wa[d][i] = (struct s1arg){ &g1[d], i };
			pthread_create(&g1[d].wth[i], NULL, s1_writer, &wa[d][i]);
		}
	}
	for (i = 0; i < secs; i++)
		sleep(1);
	for (d = 0; d < 2; d++)
		atomic_store(&g1[d].stop, 1);

	for (d = 0; d < 2; d++) {
		struct s1 *g = &g1[d];
		int hung = 0;

		for (i = 0; i < NW; i++)
			if (join_timeout(g->wth[i], 20)) { fprintf(stderr, "      dev%d writer %d HUNG\n", d, i); hung = 1; }
		if (!hung)
			for (i = 0; i < NR; i++)
				if (join_timeout(g->rth[i], 20)) { fprintf(stderr, "      dev%d reader %d HUNG (never saw EOF)\n", d, i); hung = 1; }
		if (s1_report(d, g) || hung)
			fail = 1;
	}
	CHECK(!fail, "data integrity violated (lost/duplicated/mixed bytes) - see counters above");
	return 0;
}

/*
 * S02: write 65..1500 byte (không nguyên tử: có thể xen kẽ) và read kích thước
 * ngẫu nhiên. Mỗi giá trị byte định danh một (thiết bị, writer); với mỗi giá
 * trị, số byte đọc được phải bằng số byte đã ghi.
 */
struct s2 {
	int dev;
	int wfd[NW], rfd[NR];
	atomic_int stop;
	atomic_ullong written[NW];
	atomic_ullong hist[NR][256];
	pthread_t wth[NW], rth[NR];
};
static struct s2 g2[2];

static void *s2_writer(void *p)
{
	struct s1arg *a = p;			/* dùng lại cấu trúc chứa (idx, con trỏ) */
	struct s2 *g = (struct s2 *)a->g;
	uint8_t buf[1500];
	unsigned seed = 777u + a->idx;
	uint8_t val = (uint8_t)(0x10 * (g->dev + 1) + a->idx + 1);

	memset(buf, val, sizeof(buf));
	while (!atomic_load(&g->stop)) {
		seed = seed * 1103515245u + 12345u;
		size_t len = 65 + (seed >> 8) % 1436;
		ssize_t n = write(g->wfd[a->idx], buf, len);
		if (n < 0)
			break;
		atomic_fetch_add(&g->written[a->idx], (unsigned long long)n);
	}
	close(g->wfd[a->idx]);
	return NULL;
}

static void *s2_reader(void *p)
{
	struct s1arg *a = p;
	struct s2 *g = (struct s2 *)a->g;
	uint8_t buf[2000];
	unsigned seed = 4242u + a->idx;
	ssize_t n, i;

	for (;;) {
		seed = seed * 1103515245u + 12345u;
		n = read(g->rfd[a->idx], buf, 1 + (seed >> 8) % 2000);
		if (n <= 0)
			break;
		for (i = 0; i < n; i++)
			atomic_fetch_add(&g->hist[a->idx][buf[i]], 1);
	}
	return NULL;
}

static int t_stress_bulk(void)
{
	struct s1arg wa[2][NW], ra[2][NR];
	int secs = getenv("BULK_SECS") ? atoi(getenv("BULK_SECS")) : 15;
	int d, i, v, fail = 0;

	fprintf(stderr, "      %d s, 2 devices x (%d writers + %d readers), 65..1500-byte writes\n", secs, NW, NR);
	for (d = 0; d < 2; d++) {
		memset(&g2[d], 0, sizeof(g2[d]));
		g2[d].dev = d;
		for (i = 0; i < NW; i++) g2[d].wfd[i] = xopen(DEVS[d], O_WRONLY);
		for (i = 0; i < NR; i++) g2[d].rfd[i] = xopen(DEVS[d], O_RDONLY);
		for (i = 0; i < NR; i++) {
			ra[d][i] = (struct s1arg){ (struct s1 *)&g2[d], i };
			pthread_create(&g2[d].rth[i], NULL, s2_reader, &ra[d][i]);
		}
		for (i = 0; i < NW; i++) {
			wa[d][i] = (struct s1arg){ (struct s1 *)&g2[d], i };
			pthread_create(&g2[d].wth[i], NULL, s2_writer, &wa[d][i]);
		}
	}
	for (i = 0; i < secs; i++)
		sleep(1);
	for (d = 0; d < 2; d++)
		atomic_store(&g2[d].stop, 1);
	for (d = 0; d < 2; d++) {
		unsigned long long total_w = 0, total_r = 0;
		for (i = 0; i < NW; i++)
			if (join_timeout(g2[d].wth[i], 20)) { fprintf(stderr, "      dev%d writer HUNG\n", d); return 1; }
		for (i = 0; i < NR; i++)
			if (join_timeout(g2[d].rth[i], 20)) { fprintf(stderr, "      dev%d reader HUNG\n", d); return 1; }
		for (v = 0; v < 256; v++) {
			unsigned long long rd = 0, wr = 0;
			for (i = 0; i < NR; i++) rd += atomic_load(&g2[d].hist[i][v]);
			for (i = 0; i < NW; i++)
				if (v == 0x10 * (d + 1) + i + 1) wr = atomic_load(&g2[d].written[i]);
			total_w += wr; total_r += rd;
			if (rd != wr) {
				fprintf(stderr, "      dev%d byte value %#x: written %llu, read %llu\n", d, v, wr, rd);
				fail = 1;
			}
		}
		fprintf(stderr, "      dev%d: bytes written=%llu read=%llu\n", d, total_w, total_r);
		if (total_w == 0)
			fail = 1;
	}
	CHECK(!fail, "byte accounting mismatch (lost / duplicated / foreign bytes)");
	return 0;
}

/* ----------------------------------------------------- chương trình chính --- */
struct test {
	const char *code, *req, *name;
	int (*fn)(void);
	int timeout;
};

static const struct test tests[] = {
	{ "T01", "R1",     "read: oldest first, at most requested",        t_read_order,        30 },
	{ "T02", "R1",     "read removes bytes (no double read)",          t_read_removes,      30 },
	{ "T03", "R1,R4",  "FIFO order across ring wrap-around",           t_wraparound,        60 },
	{ "T04", "R3",     "empty + no writer -> EOF (0)",                 t_eof_no_writer,     30 },
	{ "T05", "R2,C2",  "empty + writer open -> sleep, woken by write", t_read_sleeps,       30 },
	{ "T06", "R3",     "last writer closes -> sleeping reader gets 0", t_eof_wakeup,        30 },
	{ "T07", "R4",     "write stores as many bytes as fit",            t_write_partial,     30 },
	{ "T08", "R5",     "write on full buffer sleeps until read",       t_write_sleeps,      30 },
	{ "T09", "R6",     "write <= 64 bytes is all-or-nothing",          t_write_atomic_small,60 },
	{ "T10", "R7",     "O_NONBLOCK -> EAGAIN (and EOF stays 0)",       t_nonblock,          30 },
	{ "T11", "R8",     "signal during read -> -ERESTARTSYS (EINTR)",   t_signal_read,       30 },
	{ "T12", "R8",     "signal during write -> -ERESTARTSYS (EINTR)",  t_signal_write,      30 },
	{ "T13", "R8",     "SA_RESTART: call restarted transparently",     t_signal_restart,    30 },
	{ "T14", "R9",     "read with bad user pointer -> EFAULT",         t_efault_read,       30 },
	{ "T15", "R9",     "write with bad user pointer -> EFAULT",        t_efault_write,      30 },
	{ "T16", "R10",    "poll(): readable iff data, writable iff room", t_poll_states,       30 },
	{ "T17", "R10",    "poll(): sleeping poll woken by read/write/EOF",t_poll_wakeup,       30 },
	{ "T18", "S4",     "stream: lseek/pread -> ESPIPE",                t_stream,            30 },
	{ "T19", "S2",     "two char devices, same major, sysfs+/proc",    t_nodes,             30 },
	{ "T20", "S3",     "devices share no state",                       t_isolation,         30 },
	{ "T21", "S3",     "capacity parameter honoured",                  t_capacity,          30 },
	{ "T22", "R2,C2",  "woken readers re-check: 1 byte, 1 winner", t_recheck_reader,    120 },
	{ "T23", "R5,C2",  "woken writers re-check: room for 1, 1 winner", t_recheck_writer, 120 },
	{ "S01", "C1,R6",  "stress: 4W+4R x 2 devices, atomic records",    t_stress_records,    0 },
	{ "S02", "C1,R4",  "stress: large writes, byte accounting",        t_stress_bulk,       0 },
};
#define NTESTS ((int)(sizeof(tests) / sizeof(tests[0])))

static int selected(int argc, char **argv, const char *code)
{
	int i;
	if (argc <= 1)
		return 1;
	for (i = 1; i < argc; i++)
		if (!strcmp(argv[i], code))
			return 1;
	return 0;
}

static void read_capacity(void)
{
	FILE *f = fopen("/sys/module/sbpipe/parameters/capacity", "r");
	unsigned long v;
	if (!f || fscanf(f, "%lu", &v) != 1) {
		fprintf(stderr, "cannot read /sys/module/sbpipe/parameters/capacity - is sbpipe loaded?\n");
		exit(2);
	}
	fclose(f);
	CAP = v;
}

int main(int argc, char **argv)
{
	int i, passed = 0, failed = 0;
	int stress_secs = getenv("STRESS_SECS") ? atoi(getenv("STRESS_SECS")) : 60;
	int bulk_secs = getenv("BULK_SECS") ? atoi(getenv("BULK_SECS")) : 15;

	setvbuf(stdout, NULL, _IOLBF, 0);
	read_capacity();
	printf("sbpipe test-suite: capacity=%zu cpus=%ld stress=%ds bulk=%ds\n",
	       CAP, sysconf(_SC_NPROCESSORS_ONLN), stress_secs, bulk_secs);

	for (i = 0; i < NTESTS; i++) {
		const struct test *t = &tests[i];
		int st, tmo;
		pid_t pid;

		if (!selected(argc, argv, t->code))
			continue;
		drain(DEV0);
		drain(DEV1);
		fflush(stdout);
		tmo = t->timeout ? t->timeout :
		      (t->fn == t_stress_records ? stress_secs : bulk_secs) + 90;
		pid = fork();
		if (pid == 0) {
			alarm(tmo);
			_exit(t->fn() ? 1 : 0);
		}
		waitpid(pid, &st, 0);
		if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
			printf("[PASS] %s  %-6s %s\n", t->code, t->req, t->name);
			passed++;
		} else {
			if (WIFSIGNALED(st))
				printf("      killed by signal %d (%s)\n", WTERMSIG(st),
				       WTERMSIG(st) == SIGALRM ? "timeout: deadlock or lost wake-up?" : "crash");
			printf("[FAIL] %s  %-6s %s\n", t->code, t->req, t->name);
			failed++;
		}
	}
	printf("SUMMARY: %d passed, %d failed\n", passed, failed);
	return failed ? 1 : 0;
}
