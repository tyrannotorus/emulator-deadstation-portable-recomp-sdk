/* The handheld's screen and pad for Nakagawa's runtime (the Brick's, an H700's: device.h): its gui.c (the portable variant) stays,
 * and the calls the rest of the runtime makes into it are taken here (the link's --wrap): a presented PSP framebuffer goes to the
 * screen (brickvk.cpp: the GE's GPU target, or the guest's VRAM as pixels when the GE didn't draw it), the buttons and the nub come
 * from the pad (evdev), and SIGTERM quits. */
#include "recomp.h"
#include "gpu_sdl3vk/ge_gpu.h"
#include "device.h"
#include <math.h>
#include <stdlib.h>
#include <time.h>

#include <dirent.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

int __real_gui_on(void);

static atomic_uint s_buttons;
static atomic_uint s_nub = 128u | 128u << 8;	/* the PSP's analog nub: x | y << 8, 128 the middle, y down */
static atomic_int s_quit;
static uint16_t s_cpu_frame[480 * 272];

int brick_video_init(void);
void brick_video_term(void);
void brick_prof_start(void);
void ge_worker_stop(void);
void ge_worker_set_presenter(void (*present)(uint32_t fb, int fmt, uint32_t stride));
static void brick_present_now(uint32_t fbaddr, int fmt, uint32_t stride);
void brick_video_frame(const void *data, unsigned width, unsigned height, size_t pitch, int xrgb8888);

/* PSP buttons (pspctrl.h) */
enum { P_SELECT = 0x1, P_START = 0x8, P_UP = 0x10, P_RIGHT = 0x20, P_DOWN = 0x40, P_LEFT = 0x80, P_L = 0x100, P_R = 0x200,
	P_TRIANGLE = 0x1000, P_CIRCLE = 0x2000, P_CROSS = 0x4000, P_SQUARE = 0x8000 };

/* A handheld's pad, buttons by their evdev codes as labelled on the device (NextUI's own CODE_*; Deadstation Portable's
 * ui/src/host.cpp has the same table), the d-pad on the hat */
struct handheld {
	const char *pad;	/* its input device, by name */
	int a, b, x, y, l1, r1, select, start, l3, r3;
	int l2, r2;		/* L2 and R2 as keys, or -1: */
	int l2_axis, r2_axis;	/* as axes, positive while pressed, or -1 */
	int stick_x, stick_y;	/* the left stick's axes (right and down positive), or -1 for none */
};
/* the Brick: trimui_inputd's pad, its L3 and R3 labelled FN1 and FN2 */
static const struct handheld s_brick = { "TRIMUI Player1", BTN_EAST, BTN_SOUTH, BTN_WEST, BTN_NORTH, BTN_TL, BTN_TR, BTN_SELECT,
	BTN_START, BTN_THUMBL, BTN_THUMBR, -1, -1, ABS_Z, ABS_RZ, -1, -1 };
/* an H700 handheld: the gpio pad's codes are named other than its buttons (BTN_SOUTH is A, BTN_C Y, BTN_SELECT L2...); the
 * left stick, where it has one (an RG40XXH's), on the same device */
static const struct handheld s_h700 = { "ANBERNIC-keys", BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_C, BTN_WEST, BTN_Z, BTN_TL, BTN_TR,
	BTN_TR2, BTN_MODE, BTN_SELECT, BTN_START, -1, -1, ABS_Z, ABS_RX };

static int open_pad(const char *wanted)
{
	DIR *dir = opendir("/sys/class/input");
	struct dirent *e;
	while (dir && (e = readdir(dir))) {
		if (strncmp(e->d_name, "event", 5) != 0)
			continue;
		char path[300], name[64] = "";
		snprintf(path, sizeof path, "/sys/class/input/%s/device/name", e->d_name);
		FILE *f = fopen(path, "r");
		if (!f)
			continue;
		if (!fgets(name, sizeof name, f))
			name[0] = '\0';
		fclose(f);
		name[strcspn(name, "\n")] = '\0';
		if (strcmp(name, wanted) == 0) {
			snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
			closedir(dir);
			return open(path, O_RDONLY);
		}
	}
	if (dir)
		closedir(dir);
	return -1;
}

/* The pad's inputs by the labels on the handheld (Deadstation Portable's names: its host.cpp pressedInput; L3 and R3 are the
 * Brick's FN1 and FN2) and the PSP buttons each gives. Deadstation says which inputs a PSP button is on (control.<key> = inputs, comma separated, or NONE: module.cfg's control
 * lines, the player's from its Controls page), at the start and at once while the game plays (brick_control_set) */
enum { IN_A, IN_B, IN_X, IN_Y, IN_L1, IN_R1, IN_L2, IN_R2, IN_SELECT, IN_START, IN_FN1, IN_FN2, IN_UP, IN_DOWN, IN_LEFT, IN_RIGHT,
	IN_COUNT };
static const char *const s_input_names[IN_COUNT] = { "A", "B", "X", "Y", "L1", "R1", "L2", "R2", "SELECT", "START", "FN1", "FN2",
	"UP", "DOWN", "LEFT", "RIGHT" };
/* the PSP's buttons by module.cfg's keys */
static const struct { const char *key; unsigned bit; } s_psp_keys[] = {
	{ "dpad_up", P_UP }, { "dpad_down", P_DOWN }, { "dpad_left", P_LEFT }, { "dpad_right", P_RIGHT }, { "cross", P_CROSS },
	{ "circle", P_CIRCLE }, { "square", P_SQUARE }, { "triangle", P_TRIANGLE }, { "l", P_L }, { "r", P_R }, { "select", P_SELECT },
	{ "start", P_START } };
/* each input's PSP buttons: as a PSP's places, Cross at the bottom (B), Circle on the right (A), Triangle at the top (X), Square on
 * the left (Y), until Deadstation says otherwise */
static _Atomic unsigned s_input_bits[IN_COUNT] = {
	[IN_A] = P_CIRCLE, [IN_B] = P_CROSS, [IN_X] = P_TRIANGLE, [IN_Y] = P_SQUARE, [IN_L1] = P_L, [IN_R1] = P_R,
	[IN_SELECT] = P_SELECT, [IN_START] = P_START, [IN_UP] = P_UP, [IN_DOWN] = P_DOWN, [IN_LEFT] = P_LEFT, [IN_RIGHT] = P_RIGHT };

/* control.<key> = <inputs>: the PSP button off every input, then on those named; an unknown key or input said in the log */
void brick_control_set(const char *key, const char *inputs)
{
	unsigned bit = 0;
	for (size_t i = 0; i < sizeof s_psp_keys / sizeof s_psp_keys[0]; i++)
		if (strcmp(key, s_psp_keys[i].key) == 0)
			bit = s_psp_keys[i].bit;
	if (!bit) {
		fprintf(stderr, "brick: control.%s: not a PSP button: left as it is\n", key);
		return;
	}
	unsigned on = 0;	/* the inputs named (bits by IN_) */
	char list[128];
	snprintf(list, sizeof list, "%s", inputs);
	for (char *save = NULL, *name = strtok_r(list, ", ", &save); name; name = strtok_r(NULL, ", ", &save)) {
		if (strcmp(name, "NONE") == 0)
			continue;
		int found = -1;
		for (int i = 0; i < IN_COUNT; i++)
			if (strcmp(name, s_input_names[i]) == 0)
				found = i;
		/* L3 and R3 by either name: an H700's labels, the Brick's FN1 and FN2 */
		if (strcmp(name, "L3") == 0)
			found = IN_FN1;
		else if (strcmp(name, "R3") == 0)
			found = IN_FN2;
		if (found < 0)
			fprintf(stderr, "brick: control.%s: no input \"%s\" on this handheld: not bound\n", key, name);
		else
			on |= 1u << found;
	}
	for (int i = 0; i < IN_COUNT; i++) {
		const unsigned was = atomic_load(&s_input_bits[i]);
		atomic_store(&s_input_bits[i], (on >> i) & 1u ? was | bit : was & ~bit);
	}
	fprintf(stderr, "brick: control.%s on %s\n", key, inputs);
}

void brick_affinity(int core);
void brick_game_thread_is_this(void);   /* sdl3_shim.c: its sleeps counted (DSP_HLETIME) */
/* an axis's reach either side of its middle, by the device; 0 without it */
static float axis_reach(int fd, int code)
{
	struct input_absinfo info;
	if (code < 0 || ioctl(fd, EVIOCGABS(code), &info) != 0)
		return 0.0f;
	const int lo = info.minimum < 0 ? -info.minimum : info.minimum, hi = info.maximum < 0 ? -info.maximum : info.maximum;
	return (float)(lo > hi ? lo : hi);
}

/* The stick as the nub, as Deadstation Portable's emulator plays it (PPSSPP's defaults: ConvertAnalogStick): a dead zone of 0.15
 * on the larger axis, then 1.1 times, so a stick short of its reach still reaches the nub's edge. x and y -1 to 1, down positive. */
static unsigned stick_as_nub(float x, float y)
{
	const float dead = 0.15f, sensitivity = 1.1f;
	const float norm = fmaxf(fabsf(x), fabsf(y));
	if (norm <= dead)
		x = y = 0.0f;
	else {
		const float mapped = fminf((norm - dead) / (1.0f - dead) * sensitivity, 1.0f);
		x = x / norm * mapped;
		y = y / norm * mapped;
	}
	const float nx = ceilf(x * 127.5f + 127.5f), ny = ceilf(y * 127.5f + 127.5f);
	return (unsigned)fminf(fmaxf(nx, 0.0f), 255.0f) | (unsigned)fminf(fmaxf(ny, 0.0f), 255.0f) << 8;
}

static void *pad_thread(void *arg)
{
	brick_affinity(0);
	const struct handheld *h = arg;
	int fd = open_pad(h->pad);
	if (fd < 0) {
		fprintf(stderr, "brick: no pad (%s)\n", h->pad);
		return NULL;
	}
	const float reach_x = axis_reach(fd, h->stick_x), reach_y = axis_reach(fd, h->stick_y);
	const int stick = reach_x > 0.0f && reach_y > 0.0f;
	fprintf(stderr, "brick: pad %s%s\n", h->pad, stick ? ", its left stick the nub" : "");
	int stick_x = 0, stick_y = 0;
	unsigned held = 0;	/* the inputs down (bits by IN_) */
	struct input_event ev;
	while (read(fd, &ev, sizeof ev) == sizeof ev) {
		if (ev.type == EV_KEY) {
			const int c = ev.code;
			const int in = c == h->a ? IN_A : c == h->b ? IN_B : c == h->x ? IN_X : c == h->y ? IN_Y : c == h->l1 ? IN_L1
					: c == h->r1 ? IN_R1 : c == h->l2 ? IN_L2 : c == h->r2 ? IN_R2 : c == h->select ? IN_SELECT
					: c == h->start ? IN_START : c == h->l3 ? IN_FN1 : c == h->r3 ? IN_FN2 : -1;
			if (in >= 0)
				held = ev.value ? held | 1u << in : held & ~(1u << in);
		} else if (ev.type == EV_ABS && ev.code == ABS_HAT0X) {
			held = (held & ~(1u << IN_LEFT | 1u << IN_RIGHT)) | (ev.value < 0 ? 1u << IN_LEFT : ev.value > 0 ? 1u << IN_RIGHT : 0u);
		} else if (ev.type == EV_ABS && ev.code == ABS_HAT0Y) {
			held = (held & ~(1u << IN_UP | 1u << IN_DOWN)) | (ev.value < 0 ? 1u << IN_UP : ev.value > 0 ? 1u << IN_DOWN : 0u);
		} else if (ev.type == EV_ABS && (ev.code == h->l2_axis || ev.code == h->r2_axis)) {
			const unsigned b = 1u << (ev.code == h->l2_axis ? IN_L2 : IN_R2);
			held = ev.value > 0 ? held | b : held & ~b;
		} else if (ev.type == EV_ABS && stick && (ev.code == h->stick_x || ev.code == h->stick_y)) {
			if (ev.code == h->stick_x)
				stick_x = ev.value;
			else
				stick_y = ev.value;
			const float x = fminf(fmaxf((float)stick_x / reach_x, -1.0f), 1.0f), y = fminf(fmaxf((float)stick_y / reach_y, -1.0f), 1.0f);
			const unsigned nub = stick_as_nub(x, y);
			static int padlog = -1;	/* (dev) DSP_PADLOG=1 */
			if (padlog < 0)
				padlog = getenv("DSP_PADLOG") != NULL;
			if (padlog && nub != atomic_load(&s_nub))
				fprintf(stderr, "brick: stick %d %d: nub %u %u\n", stick_x, stick_y, nub & 255u, nub >> 8);
			atomic_store(&s_nub, nub);
			continue;
		}
		unsigned buttons = 0;
		for (int i = 0; i < IN_COUNT; i++)
			if (held >> i & 1u)
				buttons |= atomic_load(&s_input_bits[i]);
		static int padlog = -1;	/* (dev) DSP_PADLOG=1: what the game gets, at each change */
		if (padlog < 0)
			padlog = getenv("DSP_PADLOG") != NULL;
		if (padlog && buttons != atomic_load(&s_buttons))
			fprintf(stderr, "brick: pad inputs 0x%04x: PSP buttons 0x%04x\n", held, buttons);
		atomic_store(&s_buttons, buttons);
	}
	return NULL;
}

static void on_term(int sig)
{
	(void)sig;
	atomic_store(&s_quit, 1);
}

/* a module's own end: the game quits as at Deadstation's quit, then the process ends with `code` (Deadstation shows "exit code N"
 * and offers its emulator core) */
static int s_exit_code;
void brick_quit_with(int code)
{
	s_exit_code = code;
	atomic_store(&s_quit, 1);
}

static int s_gpu;

/* the GE's Vulkan objects gone before the presenter's device */
static void brick_exit(void)
{
	ge_worker_stop();	/* the GE's thread first: it records into the renderer */
	if (s_gpu)
		gegpu_shutdown();
	s_gpu = 0;
	brick_video_term();
	fprintf(stderr, "brick: screen closed\n");
	if (s_exit_code) {
		fprintf(stderr, "brick: exit code %d\n", s_exit_code);
		fflush(stderr);
		_exit(s_exit_code);
	}
}

static void brick_init(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	/* a handheld this plays on, a screen: else the module ends here, its reason in the log, and Deadstation Portable says so */
	const int device = brick_device();
	if (device == BRICK_DEVICE_NONE) {
		const char *platform = getenv("PLATFORM");
		fprintf(stderr, "brick: PLATFORM=%s is not a handheld this plays on (tg5040, h700)\n", platform ? platform : "(none)");
		fflush(stderr);
		_exit(4);
	}
	brick_affinity(2);	/* the game's thread (affinity.c) */
	brick_game_thread_is_this();
	brick_prof_start();
	signal(SIGTERM, on_term);
	pthread_t t;
	pthread_create(&t, NULL, pad_thread, (void *)(device == BRICK_DEVICE_H700 ? &s_h700 : &s_brick));
	pthread_detach(t);
	if (!brick_video_init()) {
		fprintf(stderr, "brick: no screen (Vulkan, fb0): the module ends\n");
		fflush(stderr);
		_exit(4);
	}
	/* the GE drawn by the GPU (ge_gpu.c), unless DEADSTATION_RECOMP_SOFTWARE_GE is set (the runtime's own rasterizer, dev); a GPU
	 * renderer that does not start ends the module, its reason in the log, rather than the CPU drawing in its place */
	const char *soft = getenv("DEADSTATION_RECOMP_SOFTWARE_GE");
	const int software = soft && soft[0] && strcmp(soft, "0") != 0;
	s_gpu = !software && gegpu_init();
	if (!software && !s_gpu) {
		fprintf(stderr, "brick: the GE's GPU renderer did not start (the reason above): the module ends\n");
		fflush(stderr);
		brick_video_term();
		_exit(4);
	}
	ge_worker_set_presenter(brick_present_now);
	atexit(brick_exit);
	fprintf(stderr, "brick: screen ready, the GE on the %s\n", s_gpu ? "GPU" : "CPU");
}

int __wrap_gui_on(void)
{
	brick_init();
	return 1;
}

/* a PSP framebuffer word as RGB565 */
static inline uint16_t psp_to_565(uint32_t fb, int fmt, uint32_t stride, int x, int y)
{
	uint32_t r, g, b;
	if (fmt == 3) {
		uint32_t p = sr_r32(fb + (y * stride + x) * 4u);
		r = (p & 0xff) >> 3; g = ((p >> 8) & 0xff) >> 2; b = ((p >> 16) & 0xff) >> 3;
	} else {
		uint32_t p = sr_r16(fb + (y * stride + x) * 2u);
		if (fmt == 0) return (uint16_t)(((p & 31) << 11) | (p & (63 << 5)) | ((p >> 11) & 31));
		if (fmt == 1) { r = p & 31; g = ((p >> 5) & 31) << 1; b = (p >> 10) & 31; }
		else { r = (p & 15) << 1; g = ((p >> 4) & 15) << 2; b = ((p >> 8) & 15) << 1; }
	}
	return (uint16_t)((r << 11) | (g << 5) | b);
}

/* frames shown each second, in the log every 5 s: how many the GE drew, how many came as pixels */
static void count_present(int gpu)
{
	static uint64_t from;
	static unsigned n_gpu, n_cpu;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	if (from == 0)
		from = now;
	if (gpu) n_gpu++; else n_cpu++;
	if (now - from >= 5000000000ull) {
		const double secs = (double)(now - from) * 1e-9;
		fprintf(stderr, "brick: %.1f frames/s shown (GE %.1f, pixels %.1f)\n", (n_gpu + n_cpu) / secs, n_gpu / secs, n_cpu / secs);
		from = now;
		n_gpu = n_cpu = 0;
	}
}

int ge_worker_on(void);
void ge_worker_present(uint32_t fb, int fmt, uint32_t stride);
void ge_worker_set_presenter(void (*present)(uint32_t fb, int fmt, uint32_t stride));
void ge_worker_stop(void);

/* a frame to the screen: on the GE worker's thread (runtime/ge_worker.c), after the lists before it */
static void brick_present_now(uint32_t fbaddr, int fmt, uint32_t stride)
{
	if (s_gpu) {
		const int res = gegpu_present(fbaddr, fmt, stride);
		if (res == GEGPU_PRESENT_SHOWN) {
			count_present(1);
			return;
		}
		if (res == GEGPU_PRESENT_TARGET_FAILED) {
			GeGpuFbDescriptor d = { fbaddr, (uint32_t)fmt, stride, 480, 272 };
			if (gegpu_sync_guest_fb(&d) == GEGPU_SYNC_FAILED)
				return;
		}
	}
	for (int y = 0; y < 272; y++)
		for (int x = 0; x < 480; x++)
			s_cpu_frame[y * 480 + x] = psp_to_565(fbaddr, fmt, stride, x, y);
	brick_video_frame(s_cpu_frame, 480, 272, 480 * 2, 0);
	count_present(0);
}

void brick_host_frame(void);
int brick_host_quit(void);
/* the module's own (src/), optional: once a frame on the game's thread, before the frame goes to the screen */
__attribute__((weak)) void sdk_module_frame(void);

/* (dev) DSP_HLETIME=1: the game's frames as its thread hands them out: every 5 s, how many, how many later than 18 and 25 ms after the
 * one before, the longest, and the time spent handing them to the GE worker (it waits when the screen is behind) */
uint64_t ge_worker_waited_ns(void);
int brick_game_sleeps(char *out, size_t n, uint64_t *total_ns);
/* the calling thread's time on a core (ns); the Brick's kernel has no schedstat, so the time waiting for a core is not apart */
static uint64_t thread_cpu_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
void hle_dev_frame_end(uint64_t frame_ns);
void brick_prof_frame(uint64_t frame_ns);
static void frame_timing(uint64_t handoff_ns)
{
	static int on = -1;
	static uint64_t last, from, longest, handoff, ge_waited, run0;
	static unsigned n, late18, late25, late_ge;
	if (on < 0) on = getenv("DSP_HLETIME") != NULL;
	if (!on) return;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const uint64_t now = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
	if (last) {
		const uint64_t d = now - last;
		n++;
		late18 += d > 18000000ull;
		late25 += d > 25000000ull;
		/* a late frame the game spent more than 3 ms of waiting for the GE in: the GE's; else the game's own */
		const uint64_t w = ge_worker_waited_ns();
		ge_waited += w;
		late_ge += d > 18000000ull && w > 3000000ull;
		hle_dev_frame_end(d);
		brick_prof_frame(d);
		if (d > longest) longest = d;
	}
	last = now;
	handoff += handoff_ns;
	if (!from) {
		from = now;
		run0 = thread_cpu_ns();
	}
	if (now - from >= 5000000000ull) {
		fprintf(stderr, "FRAMES 5 s: %u frames, %u later than 18 ms (%u waiting for the GE), %u than 25 ms, longest %.1f ms; handing them out %.0f ms\n",
				n, late18, late_ge, late25, (double)longest * 1e-6, (double)handoff * 1e-6);
		/* the game's thread's wall time: on a core, asleep (by the caller), waiting for the GE, the rest (waiting for a core, or
		 * blocked in the kernel otherwise: a lock, a file) */
		uint64_t slept = 0;
		char sites[512];
		sites[0] = '\0';
		brick_game_sleeps(sites, sizeof sites, &slept);
		const uint64_t run1 = thread_cpu_ns();
		const double wall = (double)(now - from) * 1e-6, run = (double)(run1 - run0) * 1e-6;
		fprintf(stderr, "GAMETHREAD %.0f ms: running %.0f, asleep %.0f, GE waits %.0f, the rest %.0f (waiting for a core, or blocked "
				"otherwise); asleep at%s; guest returns past their caller so far %llu\n", wall, run, (double)slept * 1e-6,
				(double)ge_waited * 1e-6, wall - run - (double)slept * 1e-6 - (double)ge_waited * 1e-6, sites,
				(unsigned long long)sr_aot_return_unwind_count());
		run0 = run1;
		from = now;
		n = late18 = late25 = late_ge = 0;
		longest = handoff = ge_waited = 0;
	}
}

/* (dev) DSP_FREEZE=FIRST,STEP,COUNT[,SECONDS[,PAIR]]: the game held for SECONDS (2) at game frames FIRST, FIRST + STEP, ... (and
 * PAIR frames after each), the picture on the screen meanwhile, /tmp/recomp-frozen naming the frame while it is held (a run's
 * script takes its picture then). DSP_FRAMELOG=1: the frame count in the log each second. */
static uint64_t now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static void dev_freeze(void)
{
	static int init, n_left, secs = 2, pair, paired;
	static unsigned frame, next, step, log_on;
	frame++;
	if (!init) {
		init = 1;
		const char *e = getenv("DSP_FREEZE");
		if (e && sscanf(e, "%u,%u,%d,%d,%d", &next, &step, &n_left, &secs, &pair) < 3)
			n_left = 0;
		log_on = getenv("DSP_FRAMELOG") != NULL;
	}
	if (log_on && frame % 60u == 0u)
		fprintf(stderr, "recomp: frame %u at %llu ms\n", frame, (unsigned long long)now_ms());
	if (n_left <= 0 || frame != next + (paired ? (unsigned)pair : 0u))
		return;
	fprintf(stderr, "recomp: held frame %u\n", frame);
	FILE *f = fopen("/tmp/recomp-frozen", "w");
	if (f) {
		fprintf(f, "%u\n", frame);
		fclose(f);
	}
	const uint64_t until = now_ms() + (uint64_t)secs * 1000u;
	while (now_ms() < until) {
		struct timespec t = { 0, 20000000 };
		nanosleep(&t, NULL);
	}
	remove("/tmp/recomp-frozen");
	if (pair > 0 && !paired) {
		paired = 1;
		return;
	}
	paired = 0;
	n_left--;
	next += step;
}

int __wrap_gui_present(uint32_t fbaddr, int fmt, uint32_t stride)
{
	brick_init();
	dev_freeze();
	if (sdk_module_frame)
		sdk_module_frame();
	brick_host_frame();	/* hosted: ready after the first frame, held here while Deadstation's menu is up */
	struct timespec h0, h1;
	clock_gettime(CLOCK_MONOTONIC, &h0);
	if (ge_worker_on())
		ge_worker_present(fbaddr, fmt, stride);
	else
		brick_present_now(fbaddr, fmt, stride);
	clock_gettime(CLOCK_MONOTONIC, &h1);
	frame_timing((uint64_t)(h1.tv_sec - h0.tv_sec) * 1000000000ull + (uint64_t)(h1.tv_nsec - h0.tv_nsec));
	return 1;
}

uint32_t __wrap_gui_buttons(void) { return atomic_load(&s_buttons); }
void __wrap_gui_analog(uint8_t *lx, uint8_t *ly)
{
	const unsigned nub = atomic_load(&s_nub);
	if (lx) *lx = (uint8_t)(nub & 255u);
	if (ly) *ly = (uint8_t)(nub >> 8);
}
int __wrap_gui_pad_present(void) { return 1; }
int __wrap_gui_quit_requested(void) { return atomic_load(&s_quit) || brick_host_quit(); }
int __wrap_gui_stop_requested(void) { return atomic_load(&s_quit) || brick_host_quit(); }
