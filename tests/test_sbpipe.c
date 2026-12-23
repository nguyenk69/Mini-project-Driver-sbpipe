#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define DEFAULT_CAP 4096

#define PKT_SIZE 64
#define NUM_WRITERS 4
#define NUM_READERS 4
#define STRESS_SECONDS 60

struct __attribute__((packed)) test_pkt {
	uint8_t writer_id;
	uint32_t seq;
	uint8_t payload[PKT_SIZE - 6];
	uint8_t checksum;
};

static uint8_t calc_checksum(const struct test_pkt *p)
{
	const uint8_t *b = (const uint8_t *)p;
	uint8_t sum = 0;
	for (size_t i = 0; i < PKT_SIZE - 1; i++)
		sum ^= b[i];
	return sum;
}

static int failed = 0;

static void check(int cond, const char *tc, const char *msg)
{
	if (cond) {
		printf("[PASS] %s: %s\n", tc, msg);
	} else {
		printf("[FAIL] %s: %s (errno=%d: %s)\n", tc, msg, errno,
		       strerror(errno));
		failed++;
	}
}

static void drain_fd(int fd)
{
	char tmp[DEFAULT_CAP];
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	fcntl(fd, F_SETFL, flags);
}

static void test_tc01_two_devices(void)
{
	int fd0 = open(DEV0, O_RDWR | O_NONBLOCK);
	int fd1 = open(DEV1, O_RDWR | O_NONBLOCK);
	char b0[16] = {0}, b1[16] = {0};

	if (fd0 < 0 || fd1 < 0) {
		check(0, "TC01", "Failed to open /dev/sbpipe0 or /dev/sbpipe1");
		return;
	}
	drain_fd(fd0);
	drain_fd(fd1);

	ssize_t w0 = write(fd0, "AAA", 3);
	ssize_t w1 = write(fd1, "BBB", 3);
	ssize_t r0 = read(fd0, b0, sizeof(b0));
	ssize_t r1 = read(fd1, b1, sizeof(b1));

	printf("[DETAIL] TC01: dev0 w=%zd r=%zd data=\"%s\" | dev1 w=%zd r=%zd data=\"%s\"\n",
	       w0, r0, b0, w1, r1, b1);

	check(w0 == 3 && w1 == 3 && r0 == 3 && r1 == 3 &&
		      memcmp(b0, "AAA", 3) == 0 && memcmp(b1, "BBB", 3) == 0,
	      "TC01", "Devices /dev/sbpipe0 and /dev/sbpipe1 are independent");

	close(fd0);
	close(fd1);
}

static void test_tc02_lseek(void)
{
	int fd = open(DEV0, O_RDWR);
	errno = 0;
	off_t ret = lseek(fd, 0, SEEK_SET);
	int saved_errno = errno;

	printf("[DETAIL] TC02: lseek(fd, 0, SEEK_SET) ret=%ld errno=%d (%s)\n",
	       (long)ret, saved_errno, strerror(saved_errno));

	check(ret == -1 && saved_errno == ESPIPE, "TC02",
	      "lseek() returned -1 with errno == ESPIPE");
	close(fd);
}

static void test_tc03_fifo(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);

	char b1[5] = {0}, b2[7] = {0};
	ssize_t w = write(fd, "1234567890", 10);
	ssize_t r1 = read(fd, b1, 4);
	ssize_t r2 = read(fd, b2, 6);

	printf("[DETAIL] TC03: w=%zd | r1=%zd \"%s\" | r2=%zd \"%s\"\n",
	       w, r1, b1, r2, b2);

	check(w == 10 && r1 == 4 && r2 == 6 &&
		      strcmp(b1, "1234") == 0 && strcmp(b2, "567890") == 0,
	      "TC03", "read() returns data in FIFO order");
	close(fd);
}

static void *tc04_writer(void *arg)
{
	int fd = *(int *)arg;
	usleep(500000);
	if (write(fd, "ok", 2) != 2)
		perror("tc04 write");
	return NULL;
}

static void test_tc04_read_block(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	drain_fd(rfd);

	pthread_t th;
	struct timespec t0, t1;
	char buf[8] = {0};

	clock_gettime(CLOCK_MONOTONIC, &t0);
	pthread_create(&th, NULL, tc04_writer, &wfd);
	ssize_t n = read(rfd, buf, sizeof(buf));
	clock_gettime(CLOCK_MONOTONIC, &t1);
	pthread_join(th, NULL);

	double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	printf("[DETAIL] TC04: blocked=%.3fs read=%zd data=\"%s\"\n",
	       elapsed, n, buf);

	check(n == 2 && memcmp(buf, "ok", 2) == 0 && elapsed >= 0.4, "TC04",
	      "read() blocks when buffer is empty with active writer and wakes on data");

	close(rfd);
	close(wfd);
}

static void test_tc05_eof(void)
{
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY);
	drain_fd(rfd);

	char buf[16] = {0};
	ssize_t w = write(wfd, "hi", 2);
	close(wfd);

	ssize_t r1 = read(rfd, buf, sizeof(buf));
	ssize_t r2 = read(rfd, buf, sizeof(buf));

	printf("[DETAIL] TC05: w=%zd | r1=%zd \"%s\" | r2=%zd (EOF)\n",
	       w, r1, buf, r2);

	check(w == 2 && r1 == 2 && r2 == 0, "TC05",
	      "read() returns 0 (EOF) when buffer is empty and no writers remain");
	close(rfd);
}

static void *tc06_reader(void *arg)
{
	int fd = *(int *)arg;
	char tmp[256];
	usleep(500000);
	if (read(fd, tmp, sizeof(tmp)) < 0) {}
	return NULL;
}

static void test_tc06_write_block(void)
{
	int fd = open(DEV0, O_RDWR);
	drain_fd(fd);

	char fill[DEFAULT_CAP];
	memset(fill, 'X', sizeof(fill));
	pthread_t th;
	struct timespec t0, t1;

	ssize_t w1 = write(fd, fill, sizeof(fill));

	clock_gettime(CLOCK_MONOTONIC, &t0);
	pthread_create(&th, NULL, tc06_reader, &fd);
	ssize_t w2 = write(fd, "Z", 1);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	pthread_join(th, NULL);

	double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	printf("[DETAIL] TC06: fill=%zd blocked=%.3fs write=%zd\n",
	       w1, elapsed, w2);

	check(w1 == DEFAULT_CAP && w2 == 1 && elapsed >= 0.4, "TC06",
	      "write() blocks when buffer is full and resumes when space is freed");

	drain_fd(fd);
	close(fd);
}

static void test_tc07_nonblock(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);

	char buf[DEFAULT_CAP];
	memset(buf, 'A', sizeof(buf));

	errno = 0;
	ssize_t r = read(fd, buf, 10);
	int r_errno = errno;
	int r_ok = (r == -1 && r_errno == EAGAIN);

	ssize_t fill_w = write(fd, buf, sizeof(buf));
	errno = 0;
	ssize_t w = write(fd, "B", 1);
	int w_errno = errno;
	int w_ok = (w == -1 && w_errno == EAGAIN);

	printf("[DETAIL] TC07: empty read=%zd (errno=%d: %s) | fill=%zd | full write=%zd (errno=%d: %s)\n",
	       r, r_errno, strerror(r_errno), fill_w, w, w_errno, strerror(w_errno));

	drain_fd(fd);
	close(fd);

	check(r_ok && w_ok, "TC07",
	      "read()/write() with O_NONBLOCK return -EAGAIN when they would block");
}

static volatile sig_atomic_t got_sig = 0;
static void sig_handler(int sig) { (void)sig; got_sig = 1; }

static void *tc_sig_sender(void *arg)
{
	pthread_t target = *(pthread_t *)arg;
	usleep(300000);
	pthread_kill(target, SIGUSR1);
	return NULL;
}

static void test_tc08_signal(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);

	got_sig = 0;
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	drain_fd(rfd);

	pthread_t self = pthread_self(), th;
	char buf[8];

	pthread_create(&th, NULL, tc_sig_sender, &self);
	errno = 0;
	ssize_t n = read(rfd, buf, sizeof(buf));
	int saved_errno = errno;
	pthread_join(th, NULL);

	printf("[DETAIL] TC08: ret=%zd errno=%d (%s) got_sig=%d\n",
	       n, saved_errno, strerror(saved_errno), got_sig);

	check(n == -1 && saved_errno == EINTR && got_sig, "TC08",
	      "sleeping read() interrupted by signal (-ERESTARTSYS -> EINTR)");
	close(rfd);
	close(wfd);
}

static void test_tc09_efault(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);
	char check_buf[8] = {0};

	if (write(fd, "ABC", 3) < 0) {}

	errno = 0;
	ssize_t w = write(fd, (const void *)0x1234, 4);
	int w_errno = errno;
	int w_ok = (w == -1 && w_errno == EFAULT);

	errno = 0;
	ssize_t r = read(fd, (void *)0x1234, 4);
	int r_errno = errno;
	int r_ok = (r == -1 && r_errno == EFAULT);

	ssize_t r2 = read(fd, check_buf, sizeof(check_buf));

	printf("[DETAIL] TC09: write_bad=%zd (errno=%d) | read_bad=%zd (errno=%d) | kept r2=%zd \"%s\"\n",
	       w, w_errno, r, r_errno, r2, check_buf);

	check(w_ok && r_ok && r2 == 3 && memcmp(check_buf, "ABC", 3) == 0,
	      "TC09", "Invalid user pointer returns -EFAULT without corrupting buffer");
	close(fd);
}

static void test_tc10_poll(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);

	struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
	char buf[DEFAULT_CAP];
	memset(buf, 'P', sizeof(buf));

	poll(&pfd, 1, 0);
	short rev_empty = pfd.revents;
	int empty_ok = !(rev_empty & POLLIN) && (rev_empty & POLLOUT);

	if (write(fd, "HELLO", 5) < 0) {}
	poll(&pfd, 1, 0);
	short rev_mid = pfd.revents;
	int mid_ok = (rev_mid & POLLIN) && (rev_mid & POLLOUT);

	if (write(fd, buf, DEFAULT_CAP - 5) < 0) {}
	poll(&pfd, 1, 0);
	short rev_full = pfd.revents;
	int full_ok = (rev_full & POLLIN) && !(rev_full & POLLOUT);

	printf("[DETAIL] TC10: revents empty=0x%x mid=0x%x full=0x%x\n",
	       rev_empty, rev_mid, rev_full);

	drain_fd(fd);
	close(fd);

	check(empty_ok && mid_ok && full_ok, "TC10",
	      "poll() reports POLLIN and POLLOUT accurately for buffer states");
}

static void test_tc13_write_signal(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, NULL);

	got_sig = 0;
	int fd = open(DEV0, O_RDWR);
	drain_fd(fd);

	char fill[DEFAULT_CAP];
	memset(fill, 'S', sizeof(fill));
	if (write(fd, fill, sizeof(fill)) != DEFAULT_CAP) {
		check(0, "TC13", "Failed to fill buffer for write signal test");
		close(fd);
		return;
	}

	pthread_t self = pthread_self(), th;
	pthread_create(&th, NULL, tc_sig_sender, &self);
	errno = 0;
	ssize_t n = write(fd, "X", 1);
	int saved_errno = errno;
	pthread_join(th, NULL);

	printf("[DETAIL] TC13: ret=%zd errno=%d (%s) got_sig=%d\n",
	       n, saved_errno, strerror(saved_errno), got_sig);

	drain_fd(fd);
	close(fd);

	check(n == -1 && saved_errno == EINTR && got_sig, "TC13",
	      "sleeping write() interrupted by signal (-ERESTARTSYS -> EINTR)");
}

static void test_tc14_write_no_reader(void)
{
	struct sigaction sa_ignore, sa_old;
	memset(&sa_ignore, 0, sizeof(sa_ignore));
	sa_ignore.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa_ignore, &sa_old);

	int wfd = open(DEV0, O_WRONLY | O_NONBLOCK);
	if (wfd < 0) {
		check(0, "TC14", "Failed to open DEV0 O_WRONLY");
		sigaction(SIGPIPE, &sa_old, NULL);
		return;
	}

	errno = 0;
	ssize_t n = write(wfd, "A", 1);
	int saved_errno = errno;
	close(wfd);
	sigaction(SIGPIPE, &sa_old, NULL);

	printf("[DETAIL] TC14: write(no reader) ret=%zd errno=%d (%s)\n",
	       n, saved_errno, strerror(saved_errno));

	if (n == 1 || (n == -1 && saved_errno == EPIPE)) {
		check(1, "TC14", "write() with no readers handled safely");
	} else {
		check(0, "TC14", "Unexpected result when writing with no readers");
	}

	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	if (rfd >= 0) {
		drain_fd(rfd);
		close(rfd);
	}
}

static void test_tc15_wrap_around(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);

	uint8_t tx[3000], rx[3000];
	for (size_t i = 0; i < sizeof(tx); i++)
		tx[i] = (uint8_t)(i & 0xFF);

	ssize_t w1 = write(fd, tx, 3000);
	ssize_t r1 = read(fd, rx, 3000);

	uint8_t tx2[2500], rx2[2500];
	for (size_t i = 0; i < sizeof(tx2); i++)
		tx2[i] = (uint8_t)((i * 3 + 7) & 0xFF);

	ssize_t w2 = write(fd, tx2, 2500);
	ssize_t r2 = read(fd, rx2, 2500);
	int cmp = memcmp(tx2, rx2, 2500);

	printf("[DETAIL] TC15: w1=%zd r1=%zd | wrap w2=%zd r2=%zd memcmp=%d\n",
	       w1, r1, w2, r2, cmp);

	drain_fd(fd);
	close(fd);

	check(w1 == 3000 && r1 == 3000 && w2 == 2500 && r2 == 2500 && cmp == 0,
	      "TC15", "Ring buffer wrap-around preserves exact FIFO data");
}

static void test_tc16_zero_count(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);

	char buf[16];
	ssize_t r_empty = read(fd, buf, 0);
	ssize_t w_empty = write(fd, buf, 0);

	char fill[DEFAULT_CAP];
	memset(fill, '0', sizeof(fill));
	if (write(fd, fill, sizeof(fill)) < 0) {}

	ssize_t r_full = read(fd, buf, 0);
	ssize_t w_full = write(fd, buf, 0);

	printf("[DETAIL] TC16: empty(r=%zd, w=%zd) | full(r=%zd, w=%zd)\n",
	       r_empty, w_empty, r_full, w_full);

	drain_fd(fd);
	close(fd);

	check(r_empty == 0 && w_empty == 0 && r_full == 0 && w_full == 0,
	      "TC16", "read()/write() with count == 0 return 0 on empty and full buffer");
}

#define LARGE_LEN 10000
static uint8_t large_tx[LARGE_LEN];
static uint8_t large_rx[LARGE_LEN];

struct large_ctx {
	int wfd;
	int rfd;
	ssize_t total_written;
	ssize_t total_read;
};

static void *tc17_writer(void *arg)
{
	struct large_ctx *ctx = (struct large_ctx *)arg;
	size_t off = 0;
	while (off < LARGE_LEN) {
		ssize_t n = write(ctx->wfd, large_tx + off, LARGE_LEN - off);
		if (n <= 0)
			break;
		off += (size_t)n;
	}
	ctx->total_written = (ssize_t)off;
	close(ctx->wfd);
	return NULL;
}

static void *tc17_reader(void *arg)
{
	struct large_ctx *ctx = (struct large_ctx *)arg;
	size_t off = 0;
	while (off < LARGE_LEN) {
		size_t chunk = (LARGE_LEN - off < 512) ? (LARGE_LEN - off) : 512;
		ssize_t n = read(ctx->rfd, large_rx + off, chunk);
		if (n <= 0)
			break;
		off += (size_t)n;
	}
	ctx->total_read = (ssize_t)off;
	return NULL;
}

static void test_tc17_large_transfer(void)
{
	for (size_t i = 0; i < LARGE_LEN; i++)
		large_tx[i] = (uint8_t)((i * 13 + 5) & 0xFF);
	memset(large_rx, 0, sizeof(large_rx));

	struct large_ctx ctx = {0};
	ctx.rfd = open(DEV0, O_RDONLY);
	ctx.wfd = open(DEV0, O_WRONLY);
	drain_fd(ctx.rfd);

	pthread_t wt, rt;
	pthread_create(&rt, NULL, tc17_reader, &ctx);
	pthread_create(&wt, NULL, tc17_writer, &ctx);
	pthread_join(wt, NULL);
	pthread_join(rt, NULL);
	close(ctx.rfd);

	int cmp = memcmp(large_tx, large_rx, LARGE_LEN);
	printf("[DETAIL] TC17: written=%zd read=%zd memcmp=%d\n",
	       ctx.total_written, ctx.total_read, cmp);

	check(ctx.total_written == LARGE_LEN && ctx.total_read == LARGE_LEN && cmp == 0,
	      "TC17", "Large write (10000B > 4096B) read in 512B chunks matches completely");
}

static void test_tc18_poll_hup(void)
{
	int rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	int wfd = open(DEV0, O_WRONLY);
	drain_fd(rfd);
	close(wfd);

	struct pollfd pfd = { .fd = rfd, .events = POLLIN };
	int pr = poll(&pfd, 1, 100);
	char buf[8];
	ssize_t r = read(rfd, buf, sizeof(buf));
	close(rfd);

	printf("[DETAIL] TC18: poll_ret=%d revents=0x%x (POLLHUP=%d POLLIN=%d) read=%zd\n",
	       pr, pfd.revents, !!(pfd.revents & POLLHUP), !!(pfd.revents & POLLIN), r);

	check(pr > 0 && (pfd.revents & (POLLHUP | POLLIN)) && r == 0,
	      "TC18", "poll() reports POLLHUP/POLLIN when last writer closes and read() returns 0");
}

static void *tc19_reader(void *arg)
{
	int fd = *(int *)arg;
	char buf[16];
	ssize_t n = read(fd, buf, sizeof(buf));
	return (void *)(intptr_t)n;
}

static void test_tc19_wake_all_readers_eof(void)
{
	int rfd = open(DEV0, O_RDONLY);
	int wfd = open(DEV0, O_WRONLY);
	drain_fd(rfd);

	pthread_t th[3];
	void *ret[3];

	for (int i = 0; i < 3; i++)
		pthread_create(&th[i], NULL, tc19_reader, &rfd);

	usleep(300000);
	close(wfd);

	int ok = 1;
	for (int i = 0; i < 3; i++) {
		pthread_join(th[i], &ret[i]);
		if ((intptr_t)ret[i] != 0)
			ok = 0;
	}
	close(rfd);

	printf("[DETAIL] TC19: readers ret=[%ld, %ld, %ld]\n",
	       (long)(intptr_t)ret[0], (long)(intptr_t)ret[1], (long)(intptr_t)ret[2]);

	check(ok, "TC19",
	      "Closing last writer wakes all 3 sleeping readers with EOF (0)");
}

static void test_tc20_null_ptr(void)
{
	int fd = open(DEV0, O_RDWR | O_NONBLOCK);
	drain_fd(fd);
	char check_buf[16] = {0};
	void *volatile null_ptr = NULL;

	if (write(fd, "SAFE", 4) < 0) {}

	errno = 0;
	ssize_t r = read(fd, null_ptr, 16);
	int r_errno = errno;
	int r_ok = (r == -1 && r_errno == EFAULT);

	errno = 0;
	ssize_t w = write(fd, null_ptr, 16);
	int w_errno = errno;
	int w_ok = (w == -1 && w_errno == EFAULT);

	ssize_t r2 = read(fd, check_buf, sizeof(check_buf));
	close(fd);

	printf("[DETAIL] TC20: read_null=%zd (errno=%d) | write_null=%zd (errno=%d) | kept r2=%zd \"%s\"\n",
	       r, r_errno, w, w_errno, r2, check_buf);

	check(r_ok && w_ok && r2 == 4 && memcmp(check_buf, "SAFE", 4) == 0,
	      "TC20", "read()/write() with NULL pointer return -EFAULT without corrupting buffer");
}

static volatile int stop_writing = 0;
static int stress_wfd;
static int stress_rfd;
static pthread_mutex_t stat_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t total_written[NUM_WRITERS];
static uint64_t read_per_writer[NUM_WRITERS];
static uint32_t max_seq[NUM_WRITERS];
static uint64_t total_read_pkts = 0;
static uint64_t bad_checksum = 0;
static uint64_t bad_writer_id = 0;
static uint64_t write_err = 0;

static void *writer_thread(void *arg)
{
	uint8_t id = (uint8_t)(uintptr_t)arg;
	struct test_pkt pkt;
	uint32_t seq = 0;

	while (!stop_writing) {
		pkt.writer_id = id;
		pkt.seq = seq++;
		memset(pkt.payload, (int)(id * 17 + (seq & 0xFF)), sizeof(pkt.payload));
		pkt.checksum = calc_checksum(&pkt);

		ssize_t n = write(stress_wfd, &pkt, PKT_SIZE);
		if (n != PKT_SIZE) {
			fprintf(stderr, "Writer %u failed: n=%zd errno=%d\n", id, n, errno);
			pthread_mutex_lock(&stat_lock);
			write_err++;
			pthread_mutex_unlock(&stat_lock);
			break;
		}
		total_written[id]++;
	}
	return NULL;
}

static void *reader_thread(void *arg)
{
	(void)arg;
	uint8_t buf[PKT_SIZE];
	size_t have = 0;

	while (1) {
		ssize_t n = read(stress_rfd, buf + have, PKT_SIZE - have);
		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		have += (size_t)n;
		if (have == PKT_SIZE) {
			struct test_pkt *p = (struct test_pkt *)buf;
			pthread_mutex_lock(&stat_lock);
			total_read_pkts++;
			if (p->writer_id >= NUM_WRITERS) {
				bad_writer_id++;
			} else if (calc_checksum(p) != p->checksum) {
				bad_checksum++;
			} else {
				read_per_writer[p->writer_id]++;
				if (p->seq > max_seq[p->writer_id])
					max_seq[p->writer_id] = p->seq;
			}
			pthread_mutex_unlock(&stat_lock);
			have = 0;
		}
	}
	return NULL;
}

static void test_tc21_atomic_64_boundary(void)
{
	int fd_w = open(DEV1, O_WRONLY | O_NONBLOCK);
	int fd_r = open(DEV1, O_RDONLY | O_NONBLOCK);
	if (fd_w < 0 || fd_r < 0) {
		check(0, "TC21", "Failed to open /dev/sbpipe1 for atomic boundary test");
		if (fd_w >= 0) close(fd_w);
		if (fd_r >= 0) close(fd_r);
		return;
	}
	drain_fd(fd_r);

	uint8_t buf[DEFAULT_CAP];
	memset(buf, 'A', sizeof(buf));

	ssize_t w1 = write(fd_w, buf, DEFAULT_CAP - 40);
	errno = 0;

	ssize_t w2 = write(fd_w, buf, PKT_SIZE);
	int saved_errno = errno;

	printf("[DETAIL] TC21: prefill=%zd (40B free) | write(64B)=%zd errno=%d (%s)\n",
	       w1, w2, saved_errno, strerror(saved_errno));

	drain_fd(fd_r);
	close(fd_w);
	close(fd_r);

	check(w1 == DEFAULT_CAP - 40 && w2 == -1 && saved_errno == EAGAIN,
	      "TC21", "64B write refused with -EAGAIN when only 40B free (atomic <= 64B)");
}

static void test_tc12_stress(int seconds)
{
	pthread_t wt[NUM_WRITERS], rt[NUM_READERS];
	uint64_t sum_written = 0;
	int per_writer_ok = 1;

	memset(total_written, 0, sizeof(total_written));
	memset(read_per_writer, 0, sizeof(read_per_writer));
	memset(max_seq, 0, sizeof(max_seq));
	total_read_pkts = 0;
	bad_checksum = 0;
	bad_writer_id = 0;
	write_err = 0;
	stop_writing = 0;

	stress_rfd = open(DEV0, O_RDONLY);
	stress_wfd = open(DEV0, O_WRONLY);
	if (stress_rfd < 0 || stress_wfd < 0) {
		check(0, "TC12", "Failed to open /dev/sbpipe0 for stress test");
		return;
	}
	drain_fd(stress_rfd);

	printf("[INFO] TC12: Starting %dW + %dR stress test for %d seconds...\n",
	       NUM_WRITERS, NUM_READERS, seconds);

	for (int i = 0; i < NUM_READERS; i++)
		pthread_create(&rt[i], NULL, reader_thread, NULL);
	for (int i = 0; i < NUM_WRITERS; i++)
		pthread_create(&wt[i], NULL, writer_thread, (void *)(uintptr_t)i);

	sleep(seconds);
	stop_writing = 1;

	for (int i = 0; i < NUM_WRITERS; i++) {
		pthread_join(wt[i], NULL);
		sum_written += total_written[i];
	}
	close(stress_wfd);

	for (int i = 0; i < NUM_READERS; i++)
		pthread_join(rt[i], NULL);
	close(stress_rfd);

	for (int i = 0; i < NUM_WRITERS; i++) {
		if (read_per_writer[i] != total_written[i] ||
		    (total_written[i] > 0 && (uint64_t)max_seq[i] + 1 != total_written[i])) {
			per_writer_ok = 0;
		}
	}

	printf("[INFO] TC12: written=%lu pkts | read=%lu pkts | per_writer_ok=%d | bad_checksum=%lu | bad_id=%lu | write_err=%lu\n",
	       (unsigned long)sum_written, (unsigned long)total_read_pkts,
	       per_writer_ok, (unsigned long)bad_checksum,
	       (unsigned long)bad_writer_id, (unsigned long)write_err);

	check(sum_written == total_read_pkts && per_writer_ok &&
		      bad_checksum == 0 && bad_writer_id == 0 && write_err == 0,
	      "TC12", "4W+4R stress test passed with no loss, duplication, or interleaving");
}

int main(int argc, char *argv[])
{
	int stress_sec = STRESS_SECONDS;
	if (argc >= 2)
		stress_sec = atoi(argv[1]);

	test_tc01_two_devices();
	test_tc02_lseek();
	test_tc03_fifo();
	test_tc04_read_block();
	test_tc05_eof();
	test_tc06_write_block();
	test_tc07_nonblock();
	test_tc08_signal();
	test_tc09_efault();
	test_tc10_poll();
	test_tc13_write_signal();
	test_tc14_write_no_reader();
	test_tc15_wrap_around();
	test_tc16_zero_count();
	test_tc17_large_transfer();
	test_tc18_poll_hup();
	test_tc19_wake_all_readers_eof();
	test_tc20_null_ptr();
	test_tc21_atomic_64_boundary();
	test_tc12_stress(stress_sec);

	printf("\n=== SUMMARY: %d test(s) failed ===\n", failed);
	return failed == 0 ? 0 : 1;
}
