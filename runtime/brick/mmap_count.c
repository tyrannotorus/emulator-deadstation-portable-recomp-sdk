/* (dev) DSP_MMAPCOUNT=1: every mmap, munmap, mprotect, madvise and mremap the process makes (the GPU driver's among them) counted
 * by call, thread and calling site, with the bytes and the time spent; the 12 most frequent said every 4 s ("MMAPCOUNT"). A change
 * to the process's page tables flushes TLB entries on every core, the game's thread's too: this says how often that happens.
 * The executable exports these (cmake: -Wl,--export-dynamic-symbol), so the driver's calls come here; the real ones are the next
 * in the lookup order. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define SLOTS 256
enum { K_MMAP, K_MUNMAP, K_MPROTECT, K_MADVISE, K_MREMAP };
static const char *const k_name[] = { "mmap", "munmap", "mprotect", "madvise", "mremap" };
static struct {
	uint64_t calls, bytes, ns;
	uintptr_t site;
	uint32_t tid;
	int kind;
} s_slot[SLOTS];
static pthread_mutex_t s_m = PTHREAD_MUTEX_INITIALIZER;
static int s_on = -1;
static uint64_t s_since;

static int on(void)
{
	if (s_on < 0) {
		const char *e = getenv("DSP_MMAPCOUNT");
		s_on = e && e[0] == '1';
	}
	return s_on;
}

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

/* the first return address up the frame chain that is the executable's own (non-PIE: below 0x10000000) */
static uintptr_t our_site(void)
{
	void **fp = (void **)__builtin_frame_address(0);
	for (int d = 0; d < 24 && fp; d++) {
		void **next = (void **)fp[0];
		const uintptr_t ret = (uintptr_t)fp[1];
		if (d > 1 && ret >= 0x400000u && ret < 0x10000000u)
			return ret;
		if (next <= fp || (uintptr_t)next - (uintptr_t)fp > (1u << 20))
			break;
		fp = next;
	}
	return 0;
}

static void say(uint64_t t)
{
	if (!s_since) {
		s_since = t;
		return;
	}
	if (t - s_since < 4000000000ull)
		return;
	const double secs = (double)(t - s_since) * 1e-9;
	char line[3072];
	int o = snprintf(line, sizeof(line), "MMAPCOUNT a second:");
	for (int r = 0; r < 12 && o < (int)sizeof(line) - 160; r++) {
		int best = -1;
		for (int i = 0; i < SLOTS; i++)
			if (s_slot[i].calls && (best < 0 || s_slot[i].calls > s_slot[best].calls))
				best = i;
		if (best < 0)
			break;
		char comm[32] = "?";
		char path[64];
		snprintf(path, sizeof(path), "/proc/self/task/%u/comm", s_slot[best].tid);
		FILE *f = fopen(path, "r");
		if (f) {
			if (fgets(comm, sizeof(comm), f))
				comm[strcspn(comm, "\n")] = '\0';
			fclose(f);
		}
		o += snprintf(line + o, sizeof(line) - (size_t)o, " [%s tid %u (%s) from 0x%llx: %.1f calls, %.0f KB, %.2f ms]",
					  k_name[s_slot[best].kind], s_slot[best].tid, comm, (unsigned long long)s_slot[best].site,
					  (double)s_slot[best].calls / secs, (double)s_slot[best].bytes / 1024.0 / secs, (double)s_slot[best].ns * 1e-6 / secs);
		s_slot[best].calls = 0;
	}
	fprintf(stderr, "%s\n", line);
	memset(s_slot, 0, sizeof(s_slot));
	s_since = t;
}

static void note(int kind, uint64_t bytes, uint64_t ns, uintptr_t site)
{
	const uint32_t tid = (uint32_t)syscall(SYS_gettid);
	const uint64_t key = ((uint64_t)site << 8) ^ (uint64_t)kind ^ ((uint64_t)tid << 40);
	pthread_mutex_lock(&s_m);
	uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 56);
	for (int probe = 0; probe < SLOTS; probe++, h = (h + 1u) & (SLOTS - 1u)) {
		if ((s_slot[h].calls && s_slot[h].site == site && s_slot[h].tid == tid && s_slot[h].kind == kind) || s_slot[h].calls == 0) {
			s_slot[h].site = site;
			s_slot[h].tid = tid;
			s_slot[h].kind = kind;
			s_slot[h].calls++;
			s_slot[h].bytes += bytes;
			s_slot[h].ns += ns;
			break;
		}
	}
	say(now_ns());
	pthread_mutex_unlock(&s_m);
}

void *mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	static void *(*real)(void *, size_t, int, int, int, off_t);
	if (!real)
		real = (void *(*)(void *, size_t, int, int, int, off_t))dlsym(RTLD_NEXT, "mmap");
	if (!on())
		return real(addr, len, prot, flags, fd, off);
	const uintptr_t site = our_site();
	const uint64_t t0 = now_ns();
	void *r = real(addr, len, prot, flags, fd, off);
	note(K_MMAP, len, now_ns() - t0, site);
	return r;
}

void *mmap64(void *addr, size_t len, int prot, int flags, int fd, off_t off) __attribute__((alias("mmap")));

int munmap(void *addr, size_t len)
{
	static int (*real)(void *, size_t);
	if (!real)
		real = (int (*)(void *, size_t))dlsym(RTLD_NEXT, "munmap");
	if (!on())
		return real(addr, len);
	const uintptr_t site = our_site();
	const uint64_t t0 = now_ns();
	const int r = real(addr, len);
	note(K_MUNMAP, len, now_ns() - t0, site);
	return r;
}

int mprotect(void *addr, size_t len, int prot)
{
	static int (*real)(void *, size_t, int);
	if (!real)
		real = (int (*)(void *, size_t, int))dlsym(RTLD_NEXT, "mprotect");
	if (!on())
		return real(addr, len, prot);
	const uintptr_t site = our_site();
	const uint64_t t0 = now_ns();
	const int r = real(addr, len, prot);
	note(K_MPROTECT, len, now_ns() - t0, site);
	return r;
}

int madvise(void *addr, size_t len, int advice)
{
	static int (*real)(void *, size_t, int);
	if (!real)
		real = (int (*)(void *, size_t, int))dlsym(RTLD_NEXT, "madvise");
	if (!on())
		return real(addr, len, advice);
	const uintptr_t site = our_site();
	const uint64_t t0 = now_ns();
	const int r = real(addr, len, advice);
	note(K_MADVISE, len, now_ns() - t0, site);
	return r;
}

void *mremap(void *old, size_t old_len, size_t new_len, int flags, ...)
{
	static void *(*real)(void *, size_t, size_t, int, ...);
	if (!real)
		real = (void *(*)(void *, size_t, size_t, int, ...))dlsym(RTLD_NEXT, "mremap");
	void *new_addr = NULL;
	if (flags & MREMAP_FIXED) {
		va_list ap;
		va_start(ap, flags);
		new_addr = va_arg(ap, void *);
		va_end(ap);
	}
	if (!on())
		return real(old, old_len, new_len, flags, new_addr);
	const uintptr_t site = our_site();
	const uint64_t t0 = now_ns();
	void *r = real(old, old_len, new_len, flags, new_addr);
	note(K_MREMAP, new_len, now_ns() - t0, site);
	return r;
}
