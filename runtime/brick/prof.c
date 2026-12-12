/* (dev) A sampling profiler for the Brick, which has no perf: DSP_PROF=FILE samples the program counter of whichever thread runs
 * on the process's CPU time every millisecond (ITIMER_PROF, SIGPROF), from the first frame to exit, and writes the samples there:
 * a line "base 0x..." (the executable's load address) and one line per sample "pc thread lr". dev/prof.py resolves them against the
 * executable's symbols. */
#define _GNU_SOURCE
#include <execinfo.h>
#include <link.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define PROF_MAX (1u << 21)	/* samples kept: ~35 minutes of one busy core */

static uint64_t *s_pc, *s_lr;	/* the sampled pc and the link register (a leaf's caller: who called memcpy) */
/* DSP_PROF_STACK=1: four more frames a sample from the unwinder (glibc backtrace: .eh_frame, no frame pointers needed), for the
 * chain into a library's own copies */
#define PROF_FRAMES 8
static uint64_t *s_bt;
static int s_stack;
static uint32_t *s_tid;
static volatile uint32_t s_n;
static const char *s_path;
/* DSP_PROF_HZ=N: the game's thread alone, sampled N times a second of wall time (a high-resolution timer aimed at it), not by the
 * process's CPU time (ticks of the kernel's clock: ~100 a second); a sample while it waits (sdl3_shim.c's sleeps) has thread 1 */
static long s_hz;
static pid_t s_game_tid;
extern volatile int brick_game_asleep;
uint32_t sched_current_uid(void) __attribute__((weak));

static void on_prof(int sig, siginfo_t *si, void *ctx)
{
	(void)sig;
	(void)si;
	const uint32_t i = __atomic_fetch_add(&s_n, 1u, __ATOMIC_RELAXED);
	if (i >= PROF_MAX)
		return;
	const ucontext_t *uc = (const ucontext_t *)ctx;
#if defined(__aarch64__)
	s_pc[i] = uc->uc_mcontext.pc;
	s_lr[i] = uc->uc_mcontext.regs[30];
#elif defined(__x86_64__)
	s_pc[i] = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
	s_lr[i] = 0;
#endif
	/* (dev) DSP_PROF_CPU=1: an awake sample's thread is 100 + the core it ran on (the game thread's moves between cores);
	 * DSP_PROF_UID=1: 1000000 + the guest thread the scheduler runs (its uid) */
	static int by_cpu = -1, by_uid = -1;
	if (by_cpu < 0) {
		by_cpu = getenv("DSP_PROF_CPU") != NULL;
		by_uid = getenv("DSP_PROF_UID") != NULL && sched_current_uid != NULL;
	}
	s_tid[i] = s_hz && brick_game_asleep ? 1u
			 : by_uid && s_hz ? 1000000u + sched_current_uid()
			 : by_cpu ? 100u + (uint32_t)sched_getcpu() : (uint32_t)syscall(SYS_gettid);
	if (s_stack && s_bt) {
		void *bt[3 + PROF_FRAMES];
		const int n = backtrace(bt, 3 + PROF_FRAMES);
		/* bt[0] this handler, bt[1] the signal trampoline, bt[2] the interrupted function: its callers from bt[3] */
		for (int k = 0; k < PROF_FRAMES; k++)
			s_bt[(size_t)i * PROF_FRAMES + (size_t)k] = 3 + k < n ? (uint64_t)(uintptr_t)bt[3 + k] : 0u;
	}
}

/* (dev) a frame handed out: a marker among the samples (pc 0, thread 0, the frame's length in ns where the link register goes), so
 * a late frame's samples can be told from the others (scratch: late-frame analysis) */
void brick_prof_frame(uint64_t frame_ns)
{
	if (!s_pc)
		return;
	const uint32_t i = __atomic_fetch_add(&s_n, 1u, __ATOMIC_RELAXED);
	if (i >= PROF_MAX)
		return;
	s_pc[i] = 0;
	s_lr[i] = frame_ns;
	s_tid[i] = 0;
}
static int base_of_exe(struct dl_phdr_info *info, size_t size, void *data)
{
	(void)size;
	if (info->dlpi_name == NULL || info->dlpi_name[0] == '\0') {
		*(uint64_t *)data = (uint64_t)info->dlpi_addr;
		return 1;
	}
	return 0;
}

/* each thread's CPU time (utime + stime, clock ticks) from /proc/self/task: at the start of sampling and at the end, so the report
 * says how busy each thread was over the window (a thread at 100% is the limit; none at 100% means a wait, the GPU's or a lock) */
#include <dirent.h>
#define PROF_TASKS 64
static struct { unsigned tid; unsigned long long ticks; char name[20]; } s_task0[PROF_TASKS], s_task1[PROF_TASKS];
static int s_ntask0, s_ntask1;
static struct timespec s_t0, s_t1;
static int read_tasks(void *out_, int *n)
{
	typeof(s_task0[0]) *out = out_;
	*n = 0;
	DIR *d = opendir("/proc/self/task");
	if (d == NULL)
		return 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL && *n < PROF_TASKS) {
		if (e->d_name[0] == '.')
			continue;
		char path[64], buf[512];
		snprintf(path, sizeof(path), "/proc/self/task/%s/stat", e->d_name);
		FILE *f = fopen(path, "r");
		if (f == NULL)
			continue;
		const size_t len = fread(buf, 1, sizeof(buf) - 1, f);
		fclose(f);
		buf[len] = '\0';
		char *open = strchr(buf, '('), *close = strrchr(buf, ')');
		if (open == NULL || close == NULL)
			continue;
		unsigned long long ut = 0, st = 0;
		/* after ") ": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime */
		if (sscanf(close + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &ut, &st) != 2)
			continue;
		out[*n].tid = (unsigned)atoi(e->d_name);
		out[*n].ticks = ut + st;
		const size_t nl = (size_t)(close - open - 1) < sizeof(out[*n].name) - 1 ? (size_t)(close - open - 1) : sizeof(out[*n].name) - 1;
		memcpy(out[*n].name, open + 1, nl);
		out[*n].name[nl] = '\0';
		(*n)++;
	}
	closedir(d);
	return 1;
}

static void prof_write(void)
{
	struct itimerval off;
	memset(&off, 0, sizeof(off));
	setitimer(ITIMER_PROF, &off, NULL);
	clock_gettime(CLOCK_MONOTONIC, &s_t1);
	read_tasks(s_task1, &s_ntask1);
	const double secs = (double)(s_t1.tv_sec - s_t0.tv_sec) + (double)(s_t1.tv_nsec - s_t0.tv_nsec) * 1e-9;
	const double hz = (double)sysconf(_SC_CLK_TCK);
	if (s_ntask0 > 0 && secs > 0.5)
		for (int i = 0; i < s_ntask1; i++)
			for (int j = 0; j < s_ntask0; j++)
				if (s_task0[j].tid == s_task1[i].tid && s_task1[i].ticks > s_task0[j].ticks)
					fprintf(stderr, "prof: thread %u (%s) busy %.0f%% of the %.1f s sampled\n", s_task1[i].tid, s_task1[i].name,
							100.0 * (double)(s_task1[i].ticks - s_task0[j].ticks) / hz / secs, secs);
	FILE *f = fopen(s_path, "w");
	if (f == NULL) {
		fprintf(stderr, "prof: %s can't be written\n", s_path);
		return;
	}
	uint64_t base = 0;
	dl_iterate_phdr(base_of_exe, &base);
	fprintf(f, "base 0x%llx\n", (unsigned long long)base);
	/* the libraries' mappings, for samples outside the executable: "map start end offset path" */
	FILE *m = fopen("/proc/self/maps", "r");
	if (m != NULL) {
		char line[512];
		while (fgets(line, sizeof(line), m) != NULL) {
			unsigned long long a, b, off;
			char perms[8], path[400] = "";
			if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %399s", &a, &b, perms, &off, path) >= 4 && perms[2] == 'x' && path[0] == '/')
				fprintf(f, "map %llx %llx %llx %s\n", a, b, off, path);
		}
		fclose(m);
	}
	const uint32_t n = s_n < PROF_MAX ? s_n : PROF_MAX;
	for (uint32_t i = 0; i < n; i++)
	{
		fprintf(f, "%llx %u %llx", (unsigned long long)s_pc[i], s_tid[i], (unsigned long long)s_lr[i]);
		for (int k = 0; s_stack && s_bt && k < PROF_FRAMES; k++)
			fprintf(f, " %llx", (unsigned long long)s_bt[(size_t)i * PROF_FRAMES + (size_t)k]);
		fprintf(f, "\n");
	}
	fclose(f);
	fprintf(stderr, "prof: %u samples to %s\n", n, s_path);
}

#include <pthread.h>
#include <time.h>
static unsigned s_after;
void brick_affinity(int core);
static void *prof_later(void *arg)
{
	brick_affinity(0);
	(void)arg;
	sleep(s_after);
	struct itimerval it;
	it.it_interval.tv_sec = 0;
	it.it_interval.tv_usec = 1000;
	it.it_value = it.it_interval;
	clock_gettime(CLOCK_MONOTONIC, &s_t0);
	read_tasks(s_task0, &s_ntask0);
	if (s_hz > 0) {
		struct sigevent sev;
		memset(&sev, 0, sizeof(sev));
		sev.sigev_notify = SIGEV_THREAD_ID;
		sev.sigev_signo = SIGPROF;
		sev._sigev_un._tid = s_game_tid;
		int id = -1;
		if (syscall(SYS_timer_create, CLOCK_MONOTONIC, &sev, &id) != 0) {
			fprintf(stderr, "prof: the game thread's timer can't be made\n");
			return NULL;
		}
		struct itimerspec ts;
		ts.it_interval.tv_sec = 0;
		ts.it_interval.tv_nsec = 1000000000L / s_hz;
		ts.it_value = ts.it_interval;
		syscall(SYS_timer_settime, id, 0, &ts, NULL);
		fprintf(stderr, "prof: sampling the game thread %ld times a second from now\n", s_hz);
		return NULL;
	}
	setitimer(ITIMER_PROF, &it, NULL);
	fprintf(stderr, "prof: sampling from now\n");
	return NULL;
}

/* DSP_PROF_AFTER=seconds: the sampling starts that long after the first frame */
/* (dev) DSP_STREAM_KB=N: a thread copying N KB every 16.7 ms between two 8 MB buffers (DSP_STREAM_READ=1: only reading
 * them), beside the game: what memory traffic costs the game's thread, per MB (the renderer's and the GE worker's) */
static void *dev_stream(void *arg)
{
	const size_t kb = (size_t)(uintptr_t)arg, size = 8u << 20;
	const int read_only = getenv("DSP_STREAM_READ") != NULL;
	uint8_t *a = malloc(size), *b = malloc(size);
	if (a == NULL || b == NULL)
		return NULL;
	memset(a, 1, size);
	memset(b, 2, size);
	size_t at = 0;
	volatile uint64_t sink = 0;
	struct timespec next;
	clock_gettime(CLOCK_MONOTONIC, &next);
	for (;;) {
		size_t left = kb << 10;
		while (left) {
			const size_t n = left < size - at ? left : size - at;
			if (read_only) {
				uint64_t x = 0;
				for (size_t i = 0; i < n; i += 64)
					x += *(const uint64_t *)(a + at + i);
				sink += x;
			} else
				memcpy(b + at, a + at, n);
			at = (at + n) % size;
			left -= n;
		}
		next.tv_nsec += 16683333;
		if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
	}
	return NULL;
}

/* (dev) DSP_PROBE=1: a thread timing, every 10 ms, three dependent chains: 2000 loads at random over 32 MB (main memory), 4000
 * loads at random over 256 KB (the shared L2, past the 32 KB L1) and 16000 adds (the clock): what a CPU sees beside the game, the
 * GE and the GPU, said every 5 s ("PROBE": the mean and the best window of each) */
static uint64_t *probe_cycle(size_t bytes)
{
	const size_t n = bytes / 64;
	uint64_t *buf = aligned_alloc(64, n * 64);
	uint32_t *order = malloc(n * sizeof(*order));
	if (buf == NULL || order == NULL)
		return NULL;
	for (size_t i = 0; i < n; i++)
		order[i] = (uint32_t)i;
	uint64_t r = 0x9E3779B97F4A7C15ull ^ bytes;
	for (size_t i = n - 1; i > 0; i--) {
		r ^= r << 13; r ^= r >> 7; r ^= r << 17;
		const size_t j = (size_t)(r % (i + 1));
		const uint32_t t = order[i]; order[i] = order[j]; order[j] = t;
	}
	for (size_t i = 0; i < n; i++)
		buf[(size_t)order[i] * 8] = order[(i + 1) % n];
	free(order);
	return buf;
}

static uint64_t probe_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void *dev_probe(void *arg)
{
	(void)arg;
	uint64_t *dram = probe_cycle(32u << 20), *l2 = probe_cycle(256u << 10);
	if (dram == NULL || l2 == NULL)
		return NULL;
	size_t at = 0, at2 = 0;
	uint64_t x = 0, from = 0;
	double sum[3] = { 0 }, best[3] = { 1e9, 1e9, 1e9 };
	unsigned windows = 0;
	for (;;) {
		const uint64_t t0 = probe_now();
		for (int k = 0; k < 2000; k++)
			at = (size_t)dram[at * 8];
		const uint64_t t0b = probe_now();
		for (int k = 0; k < 4096; k++)   /* the L2 chain warmed: every line once, untimed */
			at2 = (size_t)l2[at2 * 8];
		const uint64_t t1 = probe_now();
		for (int k = 0; k < 4000; k++)
			at2 = (size_t)l2[at2 * 8];
		const uint64_t t2 = probe_now();
		for (int k = 0; k < 2000; k++)
			__asm__ volatile("add %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\t"
							 "add %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1\n\tadd %0, %0, #1" : "+r"(x));
		const uint64_t t3 = probe_now();
		const double v[3] = { (double)(t0b - t0) / 2000.0, (double)(t2 - t1) / 4000.0, (double)(t3 - t2) / 16000.0 };
		for (int i = 0; i < 3; i++) {
			sum[i] += v[i];
			if (v[i] < best[i]) best[i] = v[i];
		}
		windows++;
		if (!from) from = t3;
		if (t3 - from >= 5000000000ull) {
			fprintf(stderr, "PROBE 5 s: memory %.1f ns a load (best %.1f), L2 %.2f ns (best %.2f), add %.3f ns (best %.3f) [%zu]\n",
					sum[0] / windows, best[0], sum[1] / windows, best[1], sum[2] / windows, best[2], (at ^ at2 ^ x) & 1);
			for (int i = 0; i < 3; i++) { sum[i] = 0; best[i] = 1e9; }
			windows = 0;
			from = t3;
		}
		struct timespec d = { 0, 10000000 };
		nanosleep(&d, NULL);
	}
	return NULL;
}

void brick_prof_start(void)
{
	if (getenv("DSP_PROBE") != NULL) {
		pthread_t t;
		pthread_create(&t, NULL, dev_probe, NULL);
		pthread_detach(t);
	}
	const char *stream = getenv("DSP_STREAM_KB");
	if (stream != NULL && atoi(stream) > 0) {
		pthread_t t;
		pthread_create(&t, NULL, dev_stream, (void *)(uintptr_t)atoi(stream));
		pthread_detach(t);
		fprintf(stderr, "prof: (dev) %s %d KB of memory every 16.7 ms on a thread of its own\n",
				getenv("DSP_STREAM_READ") ? "reading" : "copying", atoi(stream));
	}
	s_path = getenv("DSP_PROF");
	if (s_path == NULL || s_path[0] == '\0')
		return;
	s_pc = calloc(PROF_MAX, sizeof(*s_pc));
	s_lr = calloc(PROF_MAX, sizeof(*s_lr));
	s_stack = getenv("DSP_PROF_STACK") != NULL;
	if (s_stack) {
		s_bt = calloc((size_t)PROF_MAX * PROF_FRAMES, sizeof(*s_bt));
		void *warm[4];
		backtrace(warm, 4);   /* loads the unwinder now, not in the signal handler */
	}
	s_tid = calloc(PROF_MAX, sizeof(*s_tid));
	if (s_pc == NULL || s_lr == NULL || s_tid == NULL)
		return;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_prof;
	sa.sa_flags = SA_SIGINFO | SA_RESTART;
	sigaction(SIGPROF, &sa, NULL);
	atexit(prof_write);
	const char *hz = getenv("DSP_PROF_HZ");
	s_hz = hz ? atol(hz) : 0;
	if (s_hz > 20000) s_hz = 20000;
	s_game_tid = (pid_t)syscall(SYS_gettid);
	const char *after = getenv("DSP_PROF_AFTER");
	s_after = after ? (unsigned)atoi(after) : 0u;
	pthread_t t;
	pthread_create(&t, NULL, prof_later, NULL);
	pthread_detach(t);
	fprintf(stderr, "prof: sampling every 1 ms of CPU time to %s\n", s_path);
}
