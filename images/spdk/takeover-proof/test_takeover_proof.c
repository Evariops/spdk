/* SPDX-License-Identifier: BSD-3-Clause
 * Copyright (c) 2026 Evariops.
 *
 * The takeover proof, run whole over a stand-in for spdk_tgt and for the kernel's ublk driver: a
 * proof that says "ok" of a broken image is worth less than none. Each phase runs in a process of
 * its own, as in its container; what spdk_tgt and the kernel hold is in memory they all share.
 *
 *   gcc -O1 -g -Wall -Wextra -Werror -o test_takeover_proof test_takeover_proof.c && ./test_takeover_proof
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define DISK_BYTES (16u << 20)
#define ID_A 1048064u
#define ID_B 1048065u
#define IDENTITY_A 0x5052304641ull
#define IDENTITY_B 0x5052304642ull

/* A device the kernel holds: served by a process, or quiesced. */
struct dev {
	int present;
	unsigned id;
	unsigned long long identity;
	unsigned long long bytes;
	pid_t server;	/* 0: quiesced */
	int volume;	/* the lvol, or -1: a null bdev */
};

static struct shared {
	struct dev devs[2];
	uint8_t volumes[2][DISK_BYTES];
	pid_t tgt;
	int tgts;	/* how many were started */
	int core, nice;
	/* What is broken, and in which phase. */
	char phase[16];
	int cross;		/* A and B are served from each other's lvol */
	int flush_fails;
	int write_fails;
	int exit_status;	/* of a SIGTERM */
	int no_quiesce_answer;
	int dies_on_write;
	int driver_zero_copy, disk_zero_copy;
	int cuts_escapes;	/* its answers come in two parts, cut inside an escape */
} *S;

static int g_checks, g_failures;
static char g_tmp[64];

#define CHECK(c) do { \
	g_checks++; \
	if (!(c)) { \
		g_failures++; \
		printf("  %s:%d: %s\n", __FILE__, __LINE__, #c); \
	} \
} while (0)

/* ── the kernel ───────────────────────────────────────────────────────────────────────── */

static struct dev *
dev_find(unsigned id)
{
	int i;

	for (i = 0; i < 2; i++) {
		if (S->devs[i].present && S->devs[i].id == id) {
			return &S->devs[i];
		}
	}
	return NULL;
}

/* A process killed and not reaped yet serves nothing. */
static int
running(pid_t pid)
{
	char path[64], state = 'Z';
	FILE *f;

	if (pid <= 0) {
		return 0;
	}
	snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
	f = fopen(path, "r");
	if (f == NULL) {
		return 0;
	}
	if (fscanf(f, "%*d (%*[^)]) %c", &state) != 1) {
		state = 'Z';
	}
	fclose(f);
	return state != 'Z' && state != 'X';
}

static int g_dev_of_fd[64];

static int
t_access(const char *path, int mode)
{
	unsigned id;

	if (strcmp(path, "/dev/ublk-control") == 0) {
		return 0;
	}
	if (sscanf(path, "/sys/class/ublk-char/ublkc%u", &id) == 1) {
		return dev_find(id) != NULL ? 0 : -1;
	}
	return access(path, mode);
}

static int
t_stat(const char *path, struct stat *st)
{
	unsigned id;

	if (sscanf(path, "/dev/ublkb%u", &id) == 1) {
		st->st_mode = S_IFBLK;
		return dev_find(id) != NULL ? 0 : -1;
	}
	return stat(path, st);
}

static FILE *
t_fopen(const char *path, const char *mode)
{
	static char size[32];
	unsigned id;

	if (sscanf(path, "/sys/block/ublkb%u/size", &id) == 1) {
		if (dev_find(id) == NULL) {
			return NULL;
		}
		snprintf(size, sizeof(size), "%llu\n", dev_find(id)->bytes / 512);
		return fmemopen(size, strlen(size), "r");
	}
	return fopen(path, mode);
}

static int
t_open(const char *path, int flags, ...)
{
	unsigned id;
	va_list ap;
	int mode, fd;

	va_start(ap, flags);
	mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
	va_end(ap);
	if (sscanf(path, "/dev/ublkb%u", &id) != 1) {
		return open(path, flags, mode);
	}
	if (dev_find(id) == NULL) {
		errno = ENOENT;
		return -1;
	}
	fd = open("/dev/null", O_RDWR);
	g_dev_of_fd[fd] = (int)id;
	return fd;
}

/* A request waits, whatever the caller does, for a server; it fails once the device is gone. */
static struct dev *
served(int fd)
{
	struct dev *dev;

	while ((dev = dev_find((unsigned)g_dev_of_fd[fd])) != NULL) {
		if (running(dev->server)) {
			return dev;
		}
		usleep(1000);
	}
	errno = EIO;
	return NULL;
}

static int
broken(void)
{
	return strcmp(S->phase, S->phase[0] ? getenv("T_PHASE") : "") == 0;
}

static ssize_t
t_pwrite(int fd, const void *buf, size_t len, off_t off)
{
	struct dev *dev = served(fd);

	if (dev == NULL || (broken() && S->write_fails)) {
		errno = EIO;
		return -1;
	}
	if (broken() && S->dies_on_write && off >= (4 << 20)) {
		S->dies_on_write = 0;
		kill(dev->server, SIGKILL);
		while (running(dev->server)) {
			usleep(1000);
		}
		if (served(fd) == NULL) {
			return -1;
		}
	}
	if (dev->volume >= 0) {
		memcpy(S->volumes[dev->volume] + off, buf, len);
	}
	return (ssize_t)len;
}

static ssize_t
t_pread(int fd, void *buf, size_t len, off_t off)
{
	struct dev *dev = served(fd);

	if (dev == NULL) {
		return -1;
	}
	if (dev->volume >= 0) {
		memcpy(buf, S->volumes[dev->volume] + off, len);
	} else {
		memset(buf, 0, len);
	}
	return (ssize_t)len;
}

static int
t_fdatasync(int fd)
{
	if (served(fd) == NULL || (broken() && S->flush_fails)) {
		errno = EIO;
		return -1;
	}
	return 0;
}

/* ── spdk_tgt ─────────────────────────────────────────────────────────────────────────── */

static unsigned long long
number(const char *req, const char *key)
{
	const char *p = strstr(req, key);

	return p != NULL ? strtoull(strchr(p + strlen(key), ':') + 1, NULL, 10) : 0;
}

static int
has(const char *req, const char *what)
{
	return strstr(req, what) != NULL;
}

static int
tgt_answer(const char *req, char *result, size_t len)
{
	unsigned id = (unsigned)number(req, "\"ublk_id\"");
	unsigned long long identity = number(req, "\"identity\"");
	struct dev *dev = dev_find(id);
	int i;

	snprintf(result, len, "true");
	if (has(req, "\"ublk_start_disk\"")) {
		if (dev != NULL) {
			return -EEXIST;
		}
		for (i = 0; S->devs[i].present; i++) {}
		S->devs[i] = (struct dev) {
			.present = 1, .id = id, .identity = identity, .bytes = DISK_BYTES, .server = getpid(),
			.volume = has(req, "proof/a") ? 0 : 1
		};
	} else if (has(req, "\"ublk_recover_disk\"")) {
		if (dev == NULL) {
			return -ENODEV;
		}
		if (running(dev->server)) {
			return -EBUSY;
		}
		if (identity != 0 && dev->identity != 0 && identity != dev->identity) {
			return -EEXIST;
		}
		dev->volume = has(req, "proof/a") ? 0 : has(req, "proof/b") ? 1 : -1;
		if (broken() && S->cross && dev->volume >= 0) {
			dev->volume = !dev->volume;
		}
		dev->server = getpid();
	} else if (has(req, "\"ublk_quiesce_disk\"")) {
		if (dev == NULL || dev->server != getpid()) {
			return -ENODEV;
		}
		if (broken() && S->no_quiesce_answer) {
			for (;;) {
				pause();
			}
		}
		dev->server = 0;
	} else if (has(req, "\"ublk_stop_disk\"")) {
		if (dev == NULL || dev->server != getpid()) {
			return -ENODEV;
		}
		memset(dev, 0, sizeof(*dev));
	} else if (has(req, "\"ublk_get_disks\"")) {
		snprintf(result, len, "[{\"zero_copy\": {\"enabled\": %s}}]", S->disk_zero_copy ? "true" : "false");
	} else if (has(req, "\"ublk_get_target\"")) {
		snprintf(result, len, "{\"features_found\": [%s]}", S->driver_zero_copy ? "\"support_zero_copy\"" : "");
	} else if (has(req, "\"bdev_get_bdevs\"")) {
		return -ENODEV;
	}
	return 0;
}

static void
tgt_sigterm(int sig)
{
	(void)sig;
	_exit(broken() ? S->exit_status : 0);
}

static void __attribute__((noreturn))
tgt_main(const char *mask, const char *sock)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	char req[4096], result[256], answer[512];
	int lfd, fd, rc;
	ssize_t got;

	signal(SIGTERM, tgt_sigterm);
	S->tgt = getpid();
	S->tgts++;
	S->core = atoi(mask + 1);
	S->nice = getpriority(PRIO_PROCESS, 0);
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
	lfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lfd, 4) != 0) {
		_exit(3);
	}
	for (;;) {
		char *cut;

		fd = accept(lfd, NULL, NULL);
		while ((got = read(fd, req, sizeof(req) - 1)) > 0) {
			req[got] = '\0';
			rc = tgt_answer(req, result, sizeof(result));
			if (rc == 0) {
				snprintf(answer, sizeof(answer), "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":%s}",
					 number(req, "\"id\""), result);
			} else {
				snprintf(answer, sizeof(answer), "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"error\":"
					 "{\"code\":%d,\"message\":\"no\"}}", number(req, "\"id\""), rc);
			}
			if (S->cuts_escapes) {
				answer[strlen(answer) - 1] = '\0';
				strcat(answer, ",\"note\":\"a \\\" quoted\"}");
				cut = strrchr(answer, '\\') + 1;
				if (write(fd, answer, cut - answer) < 0) {
					break;
				}
				usleep(5000);
				memmove(answer, cut, strlen(cut) + 1);
			}
			if (write(fd, answer, strlen(answer)) < 0) {
				break;
			}
		}
		close(fd);
	}
}

static int
t_execl(const char *path, ...)
{
	const char *arg, *mask = "[0]", *sock = NULL;
	va_list ap;

	(void)path; /* va_start does not use it in C23, gcc 15's default */
	va_start(ap, path);
	while ((arg = va_arg(ap, const char *)) != NULL) {
		if (strcmp(arg, "-m") == 0) {
			mask = va_arg(ap, const char *);
		} else if (strcmp(arg, "-r") == 0) {
			sock = va_arg(ap, const char *);
		}
	}
	va_end(ap);
	tgt_main(mask, sock);
}

/* ── the proof ────────────────────────────────────────────────────────────────────────── */

#define RPC_TIMEOUT_MS 1000
#define IO_TIMEOUT_MS 2000

#define main proof_main
#define access(p, m) t_access(p, m)
#define stat(p, s) t_stat(p, s)
#define fopen(p, m) t_fopen(p, m)
#define open(...) t_open(__VA_ARGS__)
#define pread(f, b, l, o) t_pread(f, b, l, o)
#define pwrite(f, b, l, o) t_pwrite(f, b, l, o)
#define fdatasync(f) t_fdatasync(f)
#define execl(...) t_execl(__VA_ARGS__)
#include "spdk-takeover-proof.c"
#undef main
#undef access
#undef stat
#undef fopen
#undef open
#undef pread
#undef pwrite
#undef fdatasync
#undef execl

static char g_said[4096];

/* Runs a phase; returns its exit status, or -1 when it did not end within 20 s. Its report is in
 * g_said. */
static int
phase_with(const char *name, const char *option)
{
	char dir[80], rep[128];
	char *argv[] = { "proof", (char *)name, "--dir", dir, "--report", rep, (char *)option, "0", NULL };
	/* "--core" takes the value 0. */
	int argc = option == NULL ? 6 : strcmp(option, "--core") == 0 ? 8 : 7, status, i;
	FILE *f;
	pid_t pid;

	snprintf(dir, sizeof(dir), "%s/proof", g_tmp);
	snprintf(rep, sizeof(rep), "%s/%s.json", g_tmp, name);
	mkdir(dir, 0755);
	unlink(rep);
	fflush(stdout);
	pid = fork();
	if (pid == 0) {
		setenv("T_PHASE", name, 1);
		if (freopen("/dev/null", "w", stderr) == NULL) {
			_exit(9);
		}
		exit(proof_main(argc, argv));
	}
	g_said[0] = '\0';
	for (i = 0; i < 2000 && waitpid(pid, &status, WNOHANG) == 0; i++) {
		usleep(10000);
	}
	f = fopen(rep, "r");
	if (f != NULL) {
		g_said[fread(g_said, 1, sizeof(g_said) - 1, f)] = '\0';
		fclose(f);
	}
	if (i == 2000) {
		kill(pid, SIGKILL);
		waitpid(pid, &status, 0);
		if (running(S->tgt)) {
			kill(S->tgt, SIGKILL);
		}
		return -1;
	}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -2;
}

static int
phase(const char *name)
{
	return phase_with(name, NULL);
}

static int
said(const char *what)
{
	return strstr(g_said, what) != NULL;
}

/* A new node: nothing in the kernel, nothing in the shared directory, nothing broken. */
static void
setup(void)
{
	char cmd[128];

	memset(S, 0, sizeof(*S));
	snprintf(cmd, sizeof(cmd), "rm -rf %s/proof", g_tmp);
	if (system(cmd) != 0) {
		exit(2);
	}
}

/* The next phase of this name meets what the test breaks. */
static void
break_in(const char *name)
{
	snprintf(S->phase, sizeof(S->phase), "%s", name);
}

/* ── tests ────────────────────────────────────────────────────────────────────────────── */

static void
test_a_good_image(void)
{
	setup();
	CHECK(phase("clean") == 0);
	CHECK(phase("start") == 0);
	CHECK(phase("create") == 0 && said("\"ok\""));
	CHECK(dev_find(ID_A) != NULL && dev_find(ID_A)->server == 0);
	CHECK(phase("takeover") == 0 && said("\"ok\""));
	CHECK(dev_find(ID_A) != NULL && dev_find(ID_B) != NULL);
	CHECK(phase("return") == 0 && said("\"ok\""));
	CHECK(dev_find(ID_A) == NULL && dev_find(ID_B) == NULL);
	CHECK(!running(S->tgt));
}

/* Each disk served from the other's lvol: what the identities (0064) are there to prevent. */
static void
test_crossed_disks(void)
{
	setup();
	CHECK(phase("create") == 0);
	CHECK(phase("takeover") == 0);
	break_in("return");
	S->cross = 1;
	CHECK(phase("return") == 1 && said("does not hold what was written there"));
}

/* The previous image cannot flush the disks the new one made: every fsync would fail there. */
static void
test_return_that_cannot_flush(void)
{
	setup();
	CHECK(phase("create") == 0);
	CHECK(phase("takeover") == 0);
	break_in("return");
	S->flush_fails = 1;
	CHECK(phase("return") == 1 && said("flush"));
}

/* An image that crashes as it stops is refused; the one in place is only reported, since it is
 * what the node is to leave. */
static void
test_crash_at_the_stop(void)
{
	setup();
	break_in("create");
	S->exit_status = 139;
	CHECK(phase("create") == 0 && said("139"));
	break_in("takeover");
	CHECK(phase("takeover") == 1 && said("139"));
}

/* No create phase ran in the directory: there is nothing to take over, and nothing was proven. */
static void
test_takeover_of_nothing(void)
{
	setup();
	CHECK(phase("takeover") == 1 && said("create"));
	CHECK(S->tgts == 0);
}

static void
test_zero_copy_not_enabled(void)
{
	setup();
	S->driver_zero_copy = 1;
	CHECK(phase("create") == 0);
	CHECK(phase_with("takeover", "--zero-copy") == 1 && said("zero copy"));

	setup();
	CHECK(phase("create") == 0);
	CHECK(phase_with("takeover", "--zero-copy") == 0 && said("zero copy"));

	setup();
	S->driver_zero_copy = S->disk_zero_copy = 1;
	CHECK(phase("create") == 0);
	CHECK(phase_with("takeover", "--zero-copy") == 0 && said("zero copy enabled"));
}

/* A disk of another: left quiesced under the proof's id, its server restarting. */
static struct dev *
foreign(unsigned id, unsigned long long identity, unsigned long long bytes)
{
	struct dev *dev = S->devs[0].present ? &S->devs[1] : &S->devs[0];

	*dev = (struct dev) {
		.present = 1, .id = id, .identity = identity, .bytes = bytes, .volume = 1
	};
	return dev;
}

static int
untouched(struct dev *dev)
{
	return dev->present && dev->server == 0 && dev->volume == 1;
}

/* The proof takes back and stops its own disks only: stopping a disk takes it from its consumer. */
static void
test_a_foreign_disk(void)
{
	struct dev *dev;

	setup();
	dev = foreign(ID_A, 99, DISK_BYTES);
	CHECK(phase("create") == 1 && said("1048064"));
	CHECK(untouched(dev));
	CHECK(phase("clean") == 1 && said("1048064"));
	CHECK(untouched(dev));

	/* One without an identity, of another size. */
	setup();
	dev = foreign(ID_A, 0, 4 * DISK_BYTES);
	CHECK(phase("clean") == 1);
	CHECK(untouched(dev));

	/* Under the second id, met once the first disk is the proof's: that one is stopped. */
	setup();
	CHECK(phase("create") == 0);
	dev = foreign(ID_B, 0, DISK_BYTES);
	CHECK(phase("takeover") == 1 && said("1048065"));
	CHECK(untouched(dev));
	CHECK(dev_find(ID_A) == NULL);
}

/* What a failed phase, or an earlier proof, left to the kernel is taken back. */
static void
test_the_proofs_own_disks(void)
{
	setup();
	CHECK(phase("create") == 0);
	CHECK(phase("clean") == 0 && said("left from an earlier proof"));
	CHECK(dev_find(ID_A) == NULL);

	setup();
	break_in("create");
	S->write_fails = 1;
	CHECK(phase("create") == 1);
	CHECK(dev_find(ID_A) == NULL);

	/* Failed once its target had stopped: another is started for them. */
	setup();
	CHECK(phase("create") == 0);
	break_in("takeover");
	S->exit_status = 139;
	CHECK(phase("takeover") == 1 && said("139"));
	CHECK(dev_find(ID_A) == NULL && dev_find(ID_B) == NULL);
	CHECK(!running(S->tgt));
}

/* The kernel holds the requests of a disk whose server died, and whoever waits for one cannot be
 * killed: the proof has to end all the same, and to end the disk for that. */
static void
test_a_target_that_dies_during_io(void)
{
	setup();
	CHECK(phase("create") == 0);
	break_in("takeover");
	S->dies_on_write = 1;
	CHECK(phase("takeover") == 1 && said("died"));
	CHECK(dev_find(ID_A) == NULL);
	CHECK(!running(S->tgt));
}

static void
test_a_target_that_does_not_answer(void)
{
	setup();
	break_in("create");
	S->no_quiesce_answer = 1;
	CHECK(phase("create") == 1 && said("ublk_quiesce_disk"));
	CHECK(dev_find(ID_A) == NULL);
	CHECK(!running(S->tgt));
}

/* An answer comes in as many reads as the socket makes of it. */
static void
test_an_answer_cut_inside_an_escape(void)
{
	setup();
	S->cuts_escapes = 1;
	CHECK(phase("create") == 0);
	CHECK(phase("takeover") == 0);
	CHECK(phase("return") == 0);
}

/* A reactor polls its core without a pause: not the first one, where an spdk_tgt in service has its
 * own by default, and behind whatever else runs there. */
static void
test_the_core_it_takes(void)
{
	cpu_set_t cpus;
	int cpu, last = 0;

	CHECK(sched_getaffinity(0, sizeof(cpus), &cpus) == 0);
	for (cpu = 0; cpu < 128; cpu++) {
		last = CPU_ISSET(cpu, &cpus) ? cpu : last;
	}
	setup();
	CHECK(phase("start") == 0);
	CHECK(S->core == last);
	CHECK(S->nice >= 10);
	CHECK(phase_with("start", "--core") == 0);
	CHECK(S->core == 0);
}

int
main(void)
{
	static const struct {
		const char *name;
		void (*fn)(void);
	} tests[] = {
		{ "a_good_image", test_a_good_image },
		{ "crossed_disks", test_crossed_disks },
		{ "return_that_cannot_flush", test_return_that_cannot_flush },
		{ "crash_at_the_stop", test_crash_at_the_stop },
		{ "takeover_of_nothing", test_takeover_of_nothing },
		{ "zero_copy_not_enabled", test_zero_copy_not_enabled },
		{ "a_foreign_disk", test_a_foreign_disk },
		{ "the_proofs_own_disks", test_the_proofs_own_disks },
		{ "a_target_that_dies_during_io", test_a_target_that_dies_during_io },
		{ "a_target_that_does_not_answer", test_a_target_that_does_not_answer },
		{ "an_answer_cut_inside_an_escape", test_an_answer_cut_inside_an_escape },
		{ "the_core_it_takes", test_the_core_it_takes },
	};
	char cmd[128];
	size_t i;

	S = mmap(NULL, sizeof(*S), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	snprintf(g_tmp, sizeof(g_tmp), "/tmp/test-takeover-proof.XXXXXX");
	if (S == MAP_FAILED || mkdtemp(g_tmp) == NULL) {
		return 2;
	}
	for (i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		int before = g_failures;

		tests[i].fn();
		printf("%s %s\n", g_failures == before ? "ok  " : "FAIL", tests[i].name);
	}
	printf("%d checks, %d failed\n", g_checks, g_failures);
	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_tmp);
	if (system(cmd) != 0) {
		return 2;
	}
	return g_failures != 0;
}
