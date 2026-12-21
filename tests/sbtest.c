/* Bộ test sbpipe. Dùng: sbtest [capacity]; STRESS_SECONDS đặt thời gian stress. */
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"

static size_t CAP = 4096;
static int STRESS = 60;

#define CHECK(c) do { if (!(c)) {					\
	printf("    CHECK sai: %s (dòng %d, errno=%d %s)\n",		\
	       #c, __LINE__, errno, strerror(errno));			\
	fflush(stdout); _exit(1); } } while (0)

static void msleep(int ms)
{
	struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
	nanosleep(&t, NULL);
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int xopen(const char *path, int flags)
{
	int fd = open(path, flags);
	CHECK(fd >= 0);
	return fd;
}

static void drain(const char *path)
{
	char b[4096];
	int fd = xopen(path, O_RDONLY | O_NONBLOCK);
	while (read(fd, b, sizeof(b)) > 0)
		;
	close(fd);
}

static void pattern(char *p, size_t n, unsigned seed)
{
	for (size_t i = 0; i < n; i++)
		p[i] = (char)(seed + i * 7 + (i >> 8));
}

static void fill(int wfd, size_t n)
{
	char *p = malloc(n);
	CHECK(p);
	pattern(p, n, 1);
	CHECK(write(wfd, p, n) == (ssize_t)n);
	free(p);
}

/* Một lời gọi read/write chạy trong thread riêng để quan sát việc ngủ. */
struct io {
	int fd, is_write, err;
	char *buf;
	size_t len;
	ssize_t ret;
	atomic_int done;
	pthread_t t;
};

static void *io_fn(void *arg)
{
	struct io *io = arg;
	io->ret = io->is_write ? write(io->fd, io->buf, io->len)
			       : read(io->fd, io->buf, io->len);
	io->err = errno;
	atomic_store(&io->done, 1);
	return NULL;
}

static void io_start(struct io *io, int fd, int is_write, void *buf, size_t len)
{
	io->fd = fd; io->is_write = is_write; io->buf = buf; io->len = len;
	atomic_store(&io->done, 0);
	CHECK(!pthread_create(&io->t, NULL, io_fn, io));
}

static void assert_sleeping(struct io *io)
{
	msleep(300);
	CHECK(!atomic_load(&io->done));
}

static void io_join(struct io *io)
{
	for (int i = 0; i < 300 && !atomic_load(&io->done); i++)
		msleep(10);
	CHECK(atomic_load(&io->done));	/* phải được đánh thức trong 3 s */
	pthread_join(io->t, NULL);
}

static void t_nodes(void)
{
	struct stat a, b;
	CHECK(!stat(DEV0, &a) && !stat(DEV1, &b));
	CHECK(S_ISCHR(a.st_mode) && S_ISCHR(b.st_mode));
	CHECK(major(a.st_rdev) == major(b.st_rdev));
	CHECK(minor(a.st_rdev) != minor(b.st_rdev));
}

static void t_isolation(void)
{
	char b[16];
	int f0 = xopen(DEV0, O_RDWR | O_NONBLOCK);
	int f1 = xopen(DEV1, O_RDWR | O_NONBLOCK);
	CHECK(write(f0, "zero", 4) == 4);
	CHECK(read(f1, b, 16) == -1 && errno == EAGAIN);
	CHECK(write(f1, "one", 3) == 3);
	CHECK(read(f0, b, 16) == 4 && !memcmp(b, "zero", 4));
	CHECK(read(f1, b, 16) == 3 && !memcmp(b, "one", 3));
}

static void t_lseek(void)
{
	char c;
	int fd = xopen(DEV0, O_RDWR);
	CHECK(lseek(fd, 0, SEEK_SET) == -1 && errno == ESPIPE);
	CHECK(lseek(fd, 0, SEEK_CUR) == -1 && errno == ESPIPE);
	CHECK(lseek(fd, 0, SEEK_END) == -1 && errno == ESPIPE);
	CHECK(pread(fd, &c, 1, 0) == -1 && errno == ESPIPE);
	CHECK(pwrite(fd, &c, 1, 0) == -1 && errno == ESPIPE);
}

static void t_fifo(void)
{
	char b[32];
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	CHECK(write(fd, "abcdef", 6) == 6);
	CHECK(write(fd, "ghij", 4) == 4);
	CHECK(read(fd, b, 4) == 4 && !memcmp(b, "abcd", 4));
	CHECK(read(fd, b, 32) == 6 && !memcmp(b, "efghij", 6));
	CHECK(read(fd, b, 32) == -1 && errno == EAGAIN);
	CHECK(read(fd, b, 0) == 0 && write(fd, b, 0) == 0);
}

static void t_wrap(void)
{
	static char in[300], out[300];
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	size_t total = 0;
	srand(1);
	for (unsigned i = 0; total < CAP * 20; i++) {
		size_t n = 1 + rand() % (CAP < 300 ? CAP : 300);
		pattern(in, n, i);
		CHECK(write(fd, in, n) == (ssize_t)n);
		CHECK(read(fd, out, n) == (ssize_t)n);
		CHECK(!memcmp(in, out, n));
		total += n;
	}
}

static void t_block_read(void)
{
	char b[16];
	struct io io;
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	io_start(&io, r, 0, b, sizeof(b));
	assert_sleeping(&io);
	CHECK(write(w, "wake", 4) == 4);
	io_join(&io);
	CHECK(io.ret == 4 && !memcmp(b, "wake", 4));
}

static void t_eof(void)
{
	char b[16];
	struct io io;
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	CHECK(write(w, "last", 4) == 4);
	close(w);
	CHECK(read(r, b, 16) == 4);	/* dữ liệu còn lại vẫn đọc được */
	CHECK(read(r, b, 16) == 0);	/* rồi mới EOF */
	int w1 = xopen(DEV0, O_WRONLY), w2 = xopen(DEV0, O_WRONLY);
	io_start(&io, r, 0, b, sizeof(b));
	close(w1);
	assert_sleeping(&io);		/* vẫn còn một writer */
	close(w2);
	io_join(&io);
	CHECK(io.ret == 0);
}

static void t_partial_write(void)
{
	char *p = calloc(1, CAP * 2);
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	CHECK(p);
	CHECK(write(fd, p, CAP * 2) == (ssize_t)CAP);
	CHECK(read(fd, p, 100) == 100);
	CHECK(write(fd, p, 1000) == 100);	/* > 64 byte: ghi một phần */
}

static void t_block_write(void)
{
	static char more[200];
	char *p = malloc(CAP);
	struct io io;
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	CHECK(p);
	fill(w, CAP);
	io_start(&io, w, 1, more, sizeof(more));
	assert_sleeping(&io);
	CHECK(read(r, p, CAP) == (ssize_t)CAP);
	io_join(&io);
	CHECK(io.ret > 0 && io.ret <= (ssize_t)sizeof(more));
}

static void t_atomic(void)
{
	char rec[64], *p = malloc(CAP);
	struct io io;
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	int wn = xopen(DEV0, O_WRONLY | O_NONBLOCK);
	CHECK(p);
	memset(rec, 'R', sizeof(rec));
	fill(w, CAP - 10);
	CHECK(write(wn, rec, 64) == -1 && errno == EAGAIN);
	io_start(&io, w, 1, rec, 64);
	assert_sleeping(&io);
	CHECK(read(r, p, 53) == 53);	/* trống 63: vẫn chưa đủ */
	assert_sleeping(&io);
	CHECK(read(r, p, 1) == 1);	/* trống 64 */
	io_join(&io);
	CHECK(io.ret == 64);
	CHECK(read(r, p, CAP) == (ssize_t)CAP);
	CHECK(!memcmp(p + CAP - 64, rec, 64));
}

static void t_nonblock(void)
{
	char b[8] = "x";
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	CHECK(read(fd, b, 8) == -1 && errno == EAGAIN);
	fill(fd, CAP);
	CHECK(write(fd, b, 1) == -1 && errno == EAGAIN);
	drain(DEV0);
	/* cờ đặt sau open() cũng phải có tác dụng */
	CHECK(!fcntl(fd, F_SETFL, 0) && !fcntl(fd, F_SETFL, O_NONBLOCK));
	CHECK(read(fd, b, 8) == -1 && errno == EAGAIN);
}

static void on_usr1(int s) { (void)s; }

static void t_signal(void)
{
	struct sigaction sa = { .sa_handler = on_usr1 };  /* không SA_RESTART */
	char b[8] = "abc";
	struct io io;
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY);
	CHECK(!sigaction(SIGUSR1, &sa, NULL));
	io_start(&io, r, 0, b, 8);
	assert_sleeping(&io);
	pthread_kill(io.t, SIGUSR1);
	io_join(&io);
	/* kernel đổi -ERESTARTSYS thành EINTR cho user space */
	CHECK(io.ret == -1 && io.err == EINTR);
	fill(w, CAP);
	io_start(&io, w, 1, b, 8);
	assert_sleeping(&io);
	pthread_kill(io.t, SIGUSR1);
	io_join(&io);
	CHECK(io.ret == -1 && io.err == EINTR);
}

static void t_efault(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *m = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char b[256], want[100];
	char *volatile bad = (char *)1;
	int fd = xopen(DEV0, O_RDWR | O_NONBLOCK);
	CHECK(m != MAP_FAILED && !munmap(m + pg, pg));
	char *edge = m + pg - 10;	/* 10 byte hợp lệ, sau đó unmapped */
	pattern(want, 100, 9);
	CHECK(write(fd, want, 100) == 100);
	CHECK(read(fd, bad, 50) == -1 && errno == EFAULT);
	CHECK(read(fd, edge, 50) == -1 && errno == EFAULT);
	CHECK(write(fd, bad, 50) == -1 && errno == EFAULT);
	CHECK(write(fd, edge, 50) == -1 && errno == EFAULT);
	CHECK(read(fd, b, 256) == 100 && !memcmp(b, want, 100));
	/* đầy ring để dữ liệu vắt qua cuối buffer (copy hai đoạn) */
	size_t len = (CAP / pg + 2) * pg;
	char *big = mmap(NULL, len, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(big != MAP_FAILED && !munmap(big + len - pg, pg));
	char *shortbuf = big + len - pg - (CAP - 1);	/* thiếu đúng 1 byte */
	char *in = malloc(CAP), *out = malloc(CAP);
	CHECK(in && out);
	CHECK(write(fd, "x", 1) == 1 && read(fd, b, 1) == 1);
	CHECK(write(fd, shortbuf, CAP) == -1 && errno == EFAULT);
	CHECK(read(fd, b, 1) == -1 && errno == EAGAIN);	/* vẫn rỗng */
	pattern(in, CAP, 5);
	CHECK(write(fd, in, CAP) == (ssize_t)CAP);
	CHECK(read(fd, shortbuf, CAP) == -1 && errno == EFAULT);
	CHECK(read(fd, out, CAP) == (ssize_t)CAP && !memcmp(in, out, CAP));
}

static short revents(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };
	CHECK(poll(&p, 1, 0) >= 0);
	return p.revents;
}

static void *late_write(void *arg)
{
	msleep(300);
	CHECK(write(*(int *)arg, "p", 1) == 1);
	return NULL;
}

static void t_poll(void)
{
	char b[8];
	pthread_t t;
	int w = xopen(DEV0, O_WRONLY), r = xopen(DEV0, O_RDONLY | O_NONBLOCK);
	CHECK(revents(r) == POLLOUT);
	CHECK(!pthread_create(&t, NULL, late_write, &w));
	struct pollfd p = { .fd = r, .events = POLLIN };
	double t0 = now();
	CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN));
	CHECK(now() - t0 > 0.2 && now() - t0 < 3);
	pthread_join(t, NULL);
	CHECK(revents(r) == (POLLIN | POLLOUT));
	fill(w, CAP - 1);
	CHECK(revents(r) == POLLIN);	/* đầy */
	CHECK(read(r, b, 1) == 1);
	CHECK(revents(r) == (POLLIN | POLLOUT));
	close(w);
	drain(DEV0);
	CHECK(revents(r) & POLLHUP);
	CHECK(!(revents(r) & POLLIN));
}

/* ---------- stress 1: bản ghi 64 byte tự kiểm chứng ---------- */
#define NT 4
#define MAXSEQ (1u << 24)
struct rec { uint32_t magic, writer, seq, sum; unsigned char data[48]; };
_Static_assert(sizeof(struct rec) == 64, "rec");

static atomic_uchar *seen[NT];
static atomic_uint sent[NT];
static atomic_ulong nread, nbad, ndup;
static double deadline;

static uint32_t rec_sum(const struct rec *r)
{
	uint32_t s = r->writer * 31 + r->seq;
	for (int i = 0; i < 48; i++)
		s = s * 33 + r->data[i];
	return s;
}

static void *rec_writer(void *arg)
{
	int id = (long)arg, fd = xopen(DEV0, O_WRONLY);
	struct rec r = { .magic = 0x5b91be, .writer = id };
	uint32_t seq = 0;
	while (now() < deadline && seq < MAXSEQ) {
		r.seq = seq;
		memset(r.data, (int)(seq * 13 + id), sizeof(r.data));
		r.sum = rec_sum(&r);
		CHECK(write(fd, &r, 64) == 64);
		seq++;
	}
	atomic_store(&sent[id], seq);
	close(fd);
	return NULL;
}

static void *rec_reader(void *arg)
{
	int fd = (long)arg;
	struct rec r;
	for (;;) {
		ssize_t n = read(fd, &r, 64);
		if (n == 0)
			break;
		CHECK(n > 0);
		atomic_fetch_add(&nread, 1);
		if (n != 64 || r.magic != 0x5b91be || r.writer >= NT ||
		    r.seq >= MAXSEQ || r.sum != rec_sum(&r)) {
			atomic_fetch_add(&nbad, 1);
			continue;
		}
		unsigned char bit = 1u << (r.seq % 8);
		if (atomic_fetch_or(&seen[r.writer][r.seq / 8], bit) & bit)
			atomic_fetch_add(&ndup, 1);
	}
	return NULL;
}

static void t_stress_records(void)
{
	pthread_t w[NT], r[NT];
	int keep = xopen(DEV0, O_WRONLY);	/* tránh EOF sớm */
	unsigned long lost = 0, total = 0;
	deadline = now() + STRESS;
	for (long i = 0; i < NT; i++) {
		seen[i] = calloc(MAXSEQ / 8, 1);
		CHECK(seen[i]);
		CHECK(!pthread_create(&r[i], NULL, rec_reader,
				      (void *)(long)xopen(DEV0, O_RDONLY)));
	}
	for (long i = 0; i < NT; i++)
		CHECK(!pthread_create(&w[i], NULL, rec_writer, (void *)i));
	for (int i = 0; i < NT; i++)
		pthread_join(w[i], NULL);
	close(keep);
	for (int i = 0; i < NT; i++)
		pthread_join(r[i], NULL);
	for (int i = 0; i < NT; i++) {
		unsigned n = atomic_load(&sent[i]);
		total += n;
		for (unsigned s = 0; s < n; s++)
			if (!(atomic_load(&seen[i][s / 8]) & (1u << (s % 8))))
				lost++;
	}
	printf("    %d s: ghi %lu bản ghi, đọc %lu, mất %lu, trùng %lu, hỏng %lu\n",
	       STRESS, total, atomic_load(&nread), lost,
	       atomic_load(&ndup), atomic_load(&nbad));
	fflush(stdout);
	CHECK(total && !lost && !atomic_load(&ndup) && !atomic_load(&nbad));
	CHECK(atomic_load(&nread) == total);
}

/* ---------- stress 2: kích thước ngẫu nhiên, hai thiết bị ---------- */
static atomic_ulong wrote[2][NT], got[2][NT], foreign;

static void *byte_writer(void *arg)
{
	long id = (long)arg, dev = id / NT, k = id % NT;
	int fd = xopen(dev ? DEV1 : DEV0, O_WRONLY);
	unsigned seed = id + 1;
	static __thread char buf[6000];
	memset(buf, (int)(dev * 16 + k), sizeof(buf));
	while (now() < deadline) {
		ssize_t n = write(fd, buf, 1 + rand_r(&seed) % sizeof(buf));
		CHECK(n > 0);
		atomic_fetch_add(&wrote[dev][k], n);
	}
	close(fd);
	return NULL;
}

struct rarg { int fd, dev; unsigned seed; };

static void *byte_reader(void *arg)
{
	struct rarg *a = arg;
	static __thread unsigned char buf[6000];
	for (;;) {
		ssize_t n = read(a->fd, buf, 1 + rand_r(&a->seed) % sizeof(buf));
		if (n == 0)
			break;
		CHECK(n > 0);
		unsigned long c[NT] = { 0 };
		for (ssize_t i = 0; i < n; i++) {
			if (buf[i] / 16 != a->dev || buf[i] % 16 >= NT)
				atomic_fetch_add(&foreign, 1);
			else
				c[buf[i] % 16]++;
		}
		for (int k = 0; k < NT; k++)
			atomic_fetch_add(&got[a->dev][k], c[k]);
	}
	return NULL;
}

static void t_stress_bytes(void)
{
	pthread_t w[2 * NT], r[2 * NT];
	struct rarg a[2 * NT];
	int keep0 = xopen(DEV0, O_WRONLY), keep1 = xopen(DEV1, O_WRONLY);
	unsigned long total = 0, diff = 0;
	deadline = now() + (STRESS < 10 ? STRESS : 10);
	for (int i = 0; i < 2 * NT; i++) {
		a[i] = (struct rarg){ xopen(i / NT ? DEV1 : DEV0, O_RDONLY),
				      i / NT, 100 + i };
		CHECK(!pthread_create(&r[i], NULL, byte_reader, &a[i]));
	}
	for (long i = 0; i < 2 * NT; i++)
		CHECK(!pthread_create(&w[i], NULL, byte_writer, (void *)i));
	for (int i = 0; i < 2 * NT; i++)
		pthread_join(w[i], NULL);
	close(keep0);
	close(keep1);
	for (int i = 0; i < 2 * NT; i++)
		pthread_join(r[i], NULL);
	for (int d = 0; d < 2; d++)
		for (int k = 0; k < NT; k++) {
			unsigned long x = atomic_load(&wrote[d][k]);
			unsigned long y = atomic_load(&got[d][k]);
			total += x;
			diff += x > y ? x - y : y - x;
		}
	printf("    ghi %lu byte, sai lệch %lu, lẫn thiết bị %lu\n",
	       total, diff, atomic_load(&foreign));
	fflush(stdout);
	CHECK(total && !diff && !atomic_load(&foreign));
}

static const struct { const char *id, *name; void (*fn)(void); } tests[] = {
	{ "TC01", "node_tu_dong", t_nodes },
	{ "TC02", "hai_thiet_bi_doc_lap", t_isolation },
	{ "TC03", "lseek_ESPIPE", t_lseek },
	{ "TC04", "doc_FIFO_va_xoa", t_fifo },
	{ "TC05", "ring_quay_vong", t_wrap },
	{ "TC06", "read_ngu_cho_du_lieu", t_block_read },
	{ "TC07", "read_EOF", t_eof },
	{ "TC08", "write_mot_phan", t_partial_write },
	{ "TC09", "write_ngu_khi_day", t_block_write },
	{ "TC10", "write_64_nguyen_tu", t_atomic },
	{ "TC11", "O_NONBLOCK", t_nonblock },
	{ "TC12", "signal", t_signal },
	{ "TC13", "EFAULT", t_efault },
	{ "TC14", "poll", t_poll },
	{ "TC15", "stress_ban_ghi_4W4R", t_stress_records },
	{ "TC16", "stress_byte_2_thiet_bi", t_stress_bytes },
};

int main(int argc, char **argv)
{
	int failed = 0;
	if (argc > 1)
		CAP = strtoul(argv[1], NULL, 0);
	if (getenv("STRESS_SECONDS"))
		STRESS = atoi(getenv("STRESS_SECONDS"));
	setvbuf(stdout, NULL, _IOLBF, 0);

	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		int st = 0, limit = i >= 14 ? STRESS + 60 : 15;
		pid_t pid = fork();
		if (pid == 0) {		/* mỗi test là một tiến trình riêng */
			setpgid(0, 0);
			drain(DEV0);
			drain(DEV1);
			tests[i].fn();
			_exit(0);
		}
		setpgid(pid, pid);
		double end = now() + limit;
		pid_t done;
		while (!(done = waitpid(pid, &st, WNOHANG)) && now() < end)
			msleep(20);
		if (!done) {
			printf("    quá %d s (treo/deadlock)\n", limit);
			kill(-pid, SIGKILL);
			waitpid(pid, &st, 0);
		}
		int ok = done && WIFEXITED(st) && !WEXITSTATUS(st);
		failed += !ok;
		printf("%s %s %s\n", tests[i].id, ok ? "PASS" : "FAIL",
		       tests[i].name);
	}
	return failed != 0;
}
