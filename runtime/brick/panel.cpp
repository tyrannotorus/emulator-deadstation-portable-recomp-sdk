#include "panel.h"
#include "device.h"
#include "log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <numeric>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace
{
constexpr uint32_t FirstPage = 16;		// the Brick, in NextUI's mode: its pages before, ours from there
constexpr uint32_t NextUiPages = 2;		// an H700's: NextUI's own, then Deadstation Portable's menu over the game in them

// Allwinner's dma-buf export of the framebuffer's memory
struct FbDmabuf
{
	uint32_t fd;
	uint32_t flags;
};
constexpr unsigned long FBIOGET_DMABUF = _IOR('F', 0x21, FbDmabuf);

uint32_t roundUp(uint32_t n, uint32_t to) { return (n + to - 1) / to * to; }
}

bool Panel::init(vk::Device device, bool native, std::string& error, uint32_t smallWidth)
{
	this->device = device;
	h700 = brick_device() == BRICK_DEVICE_H700;
	fd = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (fd < 0)
	{
		error = std::string("/dev/fb0: ") + strerror(errno);
		return false;
	}
	fb_fix_screeninfo fix{};
	if (ioctl(fd, FBIOGET_VSCREENINFO, &var) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0)
	{
		error = "fb0: no screen info";
		return false;
	}
	if (var.bits_per_pixel != 32 || var.red.offset != 16 || var.green.offset != 8 || var.blue.offset != 0)
	{
		error = "fb0 is not BGRA8";
		return false;
	}
	void *map = mmap(nullptr, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (map != MAP_FAILED)
	{
		mapped = (uint8_t *)map;
		mappedSize = fix.smem_len;
	}
	else
		DS_LOG("panel: fb0 not mapped: %s", strerror(errno));
	const double line = var.xres + var.left_margin + var.right_margin + var.hsync_len;
	const double rows = var.yres + var.upper_margin + var.lower_margin + var.vsync_len;
	const double hz = var.pixclock != 0 ? 1e12 / (var.pixclock * line * rows) : 60.0;
	refresh = hz >= 30 && hz <= 120 ? (float)hz : 60.f;

	// the Brick: smallWidth at 4:3 (640 x 480 unless told), scaled by the display engine, unless native. An H700: the screen's
	// own size, NextUI's, its mode's height raised to all of fb0's pages, NextUI's page still on the screen
	mode = var;
	const uint32_t smallHeight = smallWidth * 3 / 4;
	if (h700)
	{
		mode.yres_virtual = fix.line_length != 0 ? fix.smem_len / fix.line_length : var.yres_virtual;
		if (ioctl(fd, FBIOPUT_VSCREENINFO, &mode) != 0 || ioctl(fd, FBIOGET_VSCREENINFO, &mode) != 0
				|| ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0 || mode.xres != var.xres || mode.yres != var.yres)
		{
			error = "fb0's height cannot reach its pages";
			restoreMode();
			return false;
		}
	}
	else if (!native && var.xres >= smallWidth && var.yres >= smallHeight)
	{
		mode.xres = smallWidth;
		mode.yres = smallHeight;
		mode.xres_virtual = smallWidth;
		mode.xoffset = mode.yoffset = 0;
		if (ioctl(fd, FBIOPUT_VSCREENINFO, &mode) != 0 || ioctl(fd, FBIOGET_VSCREENINFO, &mode) != 0
				|| ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0 || mode.xres != smallWidth || mode.yres != smallHeight)
		{
			DS_LOG("fb0 cannot be %u x %u, the panel's size then", smallWidth, smallHeight);
			restoreMode();
			mode = var;
			ioctl(fd, FBIOGET_FSCREENINFO, &fix);
		}
	}
	lineLength = fix.line_length;
	firstRow = FirstPage * var.yres;
	pageRows = mode.yres;
	pages = MaxPages;
	const uint32_t imageWidth = fix.line_length / 4;
	// as wide as fb0's lines: frames are drawn in its first mode.xres columns
	vk::ExternalMemoryImageCreateInfo external(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT);
	const vk::ImageCreateInfo imageCreateInfo(vk::ImageCreateFlags(), vk::ImageType::e2D, format(), vk::Extent3D(imageWidth, mode.yres, 1), 1, 1,
			vk::SampleCountFlagBits::e1, vk::ImageTiling::eLinear, vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eInputAttachment |
			vk::ImageUsageFlagBits::eTransferSrc,
			vk::SharingMode::eExclusive, nullptr, vk::ImageLayout::eUndefined, &external);
	vk::DeviceSize imageBytes = 0;
	if (h700)
	{
		// (an RG28XX's screen is mounted portrait: its picture would be on its side)
		if (var.xres < var.yres)
		{
			char text[96];
			snprintf(text, sizeof(text), "the screen is portrait (%u x %u): not supported", var.xres, var.yres);
			error = text;
			restoreMode();
			return false;
		}
		if (fix.line_length == 0 || fix.line_length % 4 != 0 || imageWidth < mode.xres)
		{
			error = "fb0's lines cannot be an image's";
			restoreMode();
			return false;
		}
		// each page's first row where an image can be bound: the driver's alignment (4096 bytes: 8 rows of 640 x 480; an RG SP's
		// 480 rows of 720 are not a multiple of it) a whole number of lines
		vk::MemoryRequirements req;
		{
			vk::UniqueImage probe = device.createImageUnique(imageCreateInfo);
			req = device.getImageMemoryRequirements(*probe);
		}
		imageBytes = req.size;
		const uint32_t rowAlign = req.alignment > 1 ? (uint32_t)(req.alignment / std::gcd<vk::DeviceSize>(req.alignment, fix.line_length)) : 1;
		pageRows = roundUp(mode.yres, rowAlign);
		// the frames after NextUI's two pages, as many as fit (three at least); Deadstation Portable's menu is in those two where
		// fb0 holds five pages of the screen's size or more, and borrows pages from the frames' where it holds fewer (none here)
		const uint32_t fbRows = fix.smem_len / fix.line_length;
		const uint32_t held = (uint32_t)(fix.smem_len / ((size_t)fix.line_length * var.yres));
		firstRow = roundUp(NextUiPages * var.yres, rowAlign);
		const uint32_t fit = fbRows >= firstRow + mode.yres ? (fbRows - firstRow - mode.yres) / pageRows + 1 : 0;
		pages = std::min(fit, MaxPages);
		DS_LOG("panel: fb0 %u x %u (virtual %u x %u), %u bytes a line, %u bytes, images aligned to %u bytes: %u pages of the screen, "
				"frames %u rows apart from row %u", var.xres, var.yres, mode.xres_virtual, mode.yres_virtual, fix.line_length, fix.smem_len,
				(uint32_t)req.alignment, held, pageRows, firstRow);
		if (held < NextUiPages + 3 || pages < 3)
		{
			char text[160];
			snprintf(text, sizeof(text), "fb0 has too few pages: %u of %u x %u (%u bytes, %u a line), 5 needed", held, var.xres, var.yres,
					fix.smem_len, fix.line_length);
			error = text;
			restoreMode();
			return false;
		}
	}
	const uint32_t rowsUsed = rowOf(pages - 1) + mode.yres;
	// to the last page's image's end as the driver sizes it (rounded up to its alignment: past an RG SP's last row)
	const vk::DeviceSize size = std::max((vk::DeviceSize)fix.line_length * rowsUsed, (vk::DeviceSize)fix.line_length * rowOf(pages - 1) + imageBytes);
	if (fix.line_length % 4 != 0 || imageWidth < mode.xres || size > fix.smem_len || mode.yres_virtual < rowsUsed)
	{
		error = "fb0 has too few pages";
		restoreMode();
		return false;
	}

	FbDmabuf dmabuf{};
	if (ioctl(fd, FBIOGET_DMABUF, &dmabuf) != 0)
	{
		error = std::string("fb0: no dma-buf (") + strerror(errno) + ")";
		restoreMode();
		return false;
	}
	vk::MemoryFdPropertiesKHR fdProperties = device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, (int)dmabuf.fd);
	if (fdProperties.memoryTypeBits == 0)
	{
		::close((int)dmabuf.fd);
		error = "fb0's dma-buf: no memory type";
		restoreMode();
		return false;
	}
	const uint32_t type = __builtin_ctz(fdProperties.memoryTypeBits);
	vk::ImportMemoryFdInfoKHR import(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, (int)dmabuf.fd);	// the memory's once imported
	memory = device.allocateMemoryUnique(vk::MemoryAllocateInfo(size, type, &import));
	for (uint32_t i = 0; i < pages; i++)
	{
		images.push_back(device.createImageUnique(imageCreateInfo));
		const vk::SubresourceLayout layout = device.getImageSubresourceLayout(*images.back(), vk::ImageSubresource(vk::ImageAspectFlagBits::eColor, 0, 0));
		const vk::MemoryRequirements req = device.getImageMemoryRequirements(*images.back());
		const vk::DeviceSize offset = (vk::DeviceSize)fix.line_length * rowOf(i);
		if (layout.rowPitch != fix.line_length || layout.offset != 0 || !(req.memoryTypeBits & (1u << type))
				|| offset % req.alignment != 0 || offset + req.size > size)
		{
			char text[200];
			snprintf(text, sizeof(text), "fb0's pages cannot be images: page %u at %llu bytes (%llu aligned), %llu a row (fb0's %u), %llu bytes of %llu",
					i, (unsigned long long)offset, (unsigned long long)req.alignment, (unsigned long long)layout.rowPitch, fix.line_length,
					(unsigned long long)(offset + req.size), (unsigned long long)size);
			error = text;
			images.clear();
			memory.reset();
			restoreMode();
			return false;
		}
		device.bindImageMemory(*images.back(), *memory, offset);
		views.push_back(device.createImageViewUnique(vk::ImageViewCreateInfo(vk::ImageViewCreateFlags(), *images.back(), vk::ImageViewType::e2D,
				format(), vk::ComponentMapping(), vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1))));
	}
	DS_LOG("panel %d x %d on %d x %d, %.2f Hz, fb0 rows %d to %d, %u pages", mode.xres, mode.yres, var.xres, var.yres, refresh,
			firstRow, rowsUsed - 1, pages);
	// NextUI's mode and picture until the first frame
	if (mode.xres != var.xres || mode.yres != var.yres)
	{
		fb_var_screeninfo v = var;
		ioctl(fd, FBIOPUT_VSCREENINFO, &v);
		v = var;
		ioctl(fd, FBIOPAN_DISPLAY, &v);
		modeAtFrame = true;
	}
	stopping = false;
	shownPage = -1;
	queuedCount = shownCount = 0;
	thread = std::thread([this] { showLoop(); });
	return true;
}

// The Brick's panel refreshes at about 60.23 Hz (784 lines a frame). While a module runs, the DSI controller's frame is longer,
// close to the console's rate (788 lines: about 59.93 Hz, a PSP's 59.94). The display driver offers no way to it
// (DISP_LCD_SET_FPS fails). Deadstation Portable's launch.sh restores it, should a module crash.
static constexpr uintptr_t DsiBase = 0x06504000;	// DSI0 (the display node's reg)
static constexpr uint32_t DsiFrameReg = 0x1c;		// lines a frame << 16 | lines shown
static constexpr uint32_t BrickFrame = (784u << 16) | 768u;

// An H700's LCD controller (TCON_LCD0) times the panel in dots of the pixel clock. While a module runs the dots a line are as
// close to a PSP's rate as a quarter of the front porch and 1% of the line allow. Lines a frame are left alone: some panels
// (an RG SP's) show no picture with fewer. As Deadstation Portable's own panel.cpp, whose launch.sh restores it should a
// module crash.
static constexpr uintptr_t TconBase = 0x06511000;
static constexpr uint32_t TconLineReg = 0x4c;		// (dots a line - 1) << 16 | back porch and sync - 1
static constexpr uint32_t TconFrameReg = 0x50;		// lines a frame x 2 << 16 | back porch and sync - 1
static constexpr uint32_t TconTotal = 0x1fffu << 16;
static constexpr double PspRate = 60000.0 / 1001.0;

static volatile uint32_t *mapRegs(uintptr_t base, int& memFd, void *& map)
{
	memFd = open("/dev/mem", O_RDWR | O_SYNC);
	if (memFd < 0)
		return nullptr;
	map = mmap(nullptr, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, memFd, base);
	if (map == MAP_FAILED)
	{
		::close(memFd);
		return nullptr;
	}
	return (volatile uint32_t *)map;
}

static void unmapRegs(int memFd, void *map)
{
	munmap(map, 0x1000);
	::close(memFd);
}

// fb0's dots a line and lines a frame, its timing's own
static uint32_t fbDots(const fb_var_screeninfo& v) { return v.xres + v.left_margin + v.right_margin + v.hsync_len; }
static uint32_t fbLines(const fb_var_screeninfo& v) { return v.yres + v.upper_margin + v.lower_margin + v.vsync_len; }
// how far from fb0's dots a line matchH700Rate goes
static int dotsRange(const fb_var_screeninfo& v) { return std::min((int)v.right_margin / 4, (int)fbDots(v) / 100); }

bool Panel::matchRate(uint32_t lines)
{
	return h700 ? matchH700Rate() : matchBrickRate(lines);
}

bool Panel::matchBrickRate(uint32_t lines)
{
	// the lines a frame the caller asks for (788: about 59.93 Hz)
	const uint32_t GameFrame = (lines << 16) | 768u;
	int memFd;
	void *map;
	volatile uint32_t *regs = mapRegs(DsiBase, memFd, map);
	if (regs == nullptr)
	{
		DS_LOG("panel: the DSI's timing can't be reached: %s", strerror(errno));
		return false;
	}
	volatile uint32_t *frame = regs + DsiFrameReg / 4;
	const uint32_t found = *frame;
	// the Brick's own timing, or a longer one a killed run left
	const bool brick = (found & 0xffff) == 768 && (found >> 16) >= 784 && (found >> 16) <= 790;
	if (brick)
	{
		*frame = GameFrame;
		gameFrame = GameFrame;
		rateChanged = true;
		refresh *= 784.f / (float)lines;
		DS_LOG("panel: %u lines a frame (was %u): about %.3f Hz", lines, found >> 16, refresh);
	}
	else
		DS_LOG("panel: the DSI's frame is %08x, not the Brick's: left as it is", found);
	unmapRegs(memFd, map);
	return brick;
}

bool Panel::matchH700Rate()
{
	// fb0's timing is the panel's own, but not always its pixel clock: the clock from the rate measured, by pans to the page on
	// the screen, each waiting for a vblank (FBIO_WAITFORVSYNC returns at once here)
	const uint32_t dots = fbDots(var), lines = fbLines(var);
	double measured = 0.0;
	{
		fb_var_screeninfo v {};
		constexpr int Frames = 24;
		bool ok = ioctl(fd, FBIOGET_VSCREENINFO, &v) == 0 && ioctl(fd, FBIOPAN_DISPLAY, &v) == 0;
		const auto start = std::chrono::steady_clock::now();
		for (int i = 0; ok && i < Frames; i++)
			ok = ioctl(fd, FBIOPAN_DISPLAY, &v) == 0;
		const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
		if (ok && seconds > 0)
			measured = Frames / seconds;
	}
	if (measured < 30.0 || measured > 120.0)
	{
		DS_LOG("panel: its rate not measured (%.2f Hz): left as it is", measured);
		return false;
	}
	int memFd;
	void *map;
	volatile uint32_t *regs = mapRegs(TconBase, memFd, map);
	if (regs == nullptr)
	{
		DS_LOG("panel: the LCD controller's timing can't be reached: %s", strerror(errno));
		return false;
	}
	// the rate measured is the panel's at the timing it has now: fb0's, or a run's left unrestored
	refresh = (float)measured;
	const uint32_t lineFound = regs[TconLineReg / 4], frameFound = regs[TconFrameReg / 4];
	const uint32_t nowDots = ((lineFound >> 16) & 0x1fff) + 1, nowLines = ((frameFound >> 16) & 0x1fff) / 2;
	const double clock = measured * nowDots * nowLines;
	uint32_t bestDots = dots;
	double bestOff = std::abs(clock / ((double)dots * lines) - PspRate);
	const int range = dotsRange(var);
	for (int d = -range; d <= range; d++)
	{
		const double off = std::abs(clock / ((double)(dots + d) * lines) - PspRate);
		if (off < bestOff - 1e-6 || (off < bestOff + 1e-6 && std::abs(d) < std::abs((int)bestDots - (int)dots)))
		{
			bestOff = off;
			bestDots = dots + d;
		}
	}
	const uint32_t lineOwn = (lineFound & ~TconTotal) | ((dots - 1) << 16);
	const uint32_t lineSet = (lineFound & ~TconTotal) | ((bestDots - 1) << 16);
	bool ok = true;
	if (nowLines != lines || (nowDots != dots && std::abs((int)nowDots - (int)dots) > range))
	{
		DS_LOG("panel: the LCD controller's timing (%08x %08x) is not fb0's %u x %u dots: the panel's rate left as it is",
				lineFound, frameFound, dots, lines);
		ok = false;
	}
	else if (bestOff > 0.05)
	{
		// (fb0's own dots again, should a run have left others)
		if (lineFound != lineOwn)
			regs[TconLineReg / 4] = lineOwn;
		refresh = (float)(clock / ((double)dots * lines));
		DS_LOG("panel: %u x %u dots, %.3f Hz, left as it is: a PSP's %.3f Hz is out of reach", dots, lines, refresh, PspRate);
		ok = false;
	}
	else if (lineFound != lineSet)
		regs[TconLineReg / 4] = lineSet;
	unmapRegs(memFd, map);
	if (!ok)
		return false;
	// fb0's own timing back at the end: from what a run left unrestored too
	if (lineSet != lineOwn)
	{
		tconChanged = true;
		tconOwn = lineOwn;
		tconSet = lineSet;
	}
	refresh = (float)(clock / ((double)bestDots * lines));
	DS_LOG("panel: %u x %u dots a frame (fb0's %u x %u, %.3f Hz measured, %.0f kHz): %.4f Hz, a PSP's %.4f Hz",
			bestDots, lines, dots, lines, measured, clock / 1000.0, (double)refresh, PspRate);
	return true;
}

void Panel::term()
{
	if (thread.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(mutex);
			stopping = true;
		}
		changed.notify_all();
		thread.join();
	}
	if (rateChanged)
	{
		int memFd;
		void *map;
		if (volatile uint32_t *regs = mapRegs(DsiBase, memFd, map))
		{
			if (regs[DsiFrameReg / 4] == gameFrame)
				regs[DsiFrameReg / 4] = BrickFrame;
			unmapRegs(memFd, map);
		}
		else
			DS_LOG("panel: the DSI's timing can't be restored: %s", strerror(errno));
		rateChanged = false;
	}
	if (tconChanged)
	{
		int memFd;
		void *map;
		if (volatile uint32_t *regs = mapRegs(TconBase, memFd, map))
		{
			if (regs[TconLineReg / 4] == tconSet)
				regs[TconLineReg / 4] = tconOwn;
			unmapRegs(memFd, map);
		}
		else
			DS_LOG("panel: the LCD controller's timing can't be restored: %s", strerror(errno));
		tconChanged = false;
	}
	views.clear();
	images.clear();
	if (fd >= 0)
	{
		restoreMode();		// NextUI's mode and page again
		if (mapped != nullptr)
			munmap(mapped, mappedSize);
		mapped = nullptr;
		::close(fd);
		fd = -1;
	}
	memory.reset();
}

uint64_t Panel::waiting()
{
	std::lock_guard<std::mutex> lock(mutex);
	return queuedCount - shownCount;
}

void Panel::waitWritable(uint32_t)
{
	std::unique_lock<std::mutex> lock(mutex);
	changed.wait(lock, [this] { return queuedCount - shownCount < 2; });
}

void Panel::waitDrawn(uint32_t page)
{
	std::unique_lock<std::mutex> lock(mutex);
	changed.wait(lock, [this, page] { return drawnFor[page] == queuedFor[page]; });
}

void Panel::queue(uint32_t page, vk::Fence fence)
{
	{
		std::lock_guard<std::mutex> lock(mutex);
		frames.push_back({ page, fence });
		queuedCount++;
		queuedFor[page]++;
	}
	changed.notify_all();
}

void Panel::drain()
{
	std::unique_lock<std::mutex> lock(mutex);
	changed.wait(lock, [this] { return shownCount == queuedCount; });
}

extern "C" void brick_affinity(int core);
void Panel::showLoop()
{
	brick_affinity(0);
	pthread_setname_np(pthread_self(), "ds-panel");
	std::unique_lock<std::mutex> lock(mutex);
	while (true)
	{
		changed.wait(lock, [this] { return stopping || !frames.empty(); });
		if (frames.empty())
			break;
		Frame frame = frames.front();
		lock.unlock();
		const auto from = std::chrono::steady_clock::now();
		vk::Result res = device.waitForFences(frame.fence, true, UINT64_MAX);
		if (res != vk::Result::eSuccess)
			DS_LOG("panel: waitForFences failed %d", (int)res);
		{
			std::lock_guard<std::mutex> drawn(mutex);
			drawnFor[frame.page]++;
		}
		changed.notify_all();
		const auto fenced = std::chrono::steady_clock::now();
		// (tests: a frame much brighter or darker than the last, as the panel will show it, wherever that came from: a flash, if it's for a frame)
		static const bool watching = getenv("DEADSTATION_PERF") != nullptr;
		if (watching && mapped != nullptr)
		{
			static float lastLight = -1.f;
			uint32_t sum = 0;
			const uint32_t pageRow = rowOf(frame.page);
			for (uint32_t row = 1; row < 9; row++)
				for (uint32_t column = 1; column < 9; column++)
				{
					const uint8_t *px = mapped + (size_t)lineLength * (pageRow + mode.yres * row / 9) + (size_t)(mode.xres * column / 9) * 4;
					sum += ((uint32_t)px[0] + px[1] + px[2]) * (px[3] == 255 ? 1u : 0u);
				}
			const float light = (float)sum / (64.f * 3.f);
			if (lastLight >= 0.f && std::fabs(light - lastLight) > std::max(10.f, lastLight * 0.3f))
			{
				timespec up {};
				clock_gettime(CLOCK_BOOTTIME, &up);
				DS_LOG("panel: light %.0f to %.0f at uptime %.3f, page %u", lastLight, light, (double)up.tv_sec + up.tv_nsec * 1e-9, frame.page);
			}
			lastLight = light;
		}
		// (dev) DSP_BANDWATCH=1: a frame whose band of rows below (or above) the PSP's (Vert+'s 44 of 360 on a 768-row panel: rows
		// 674-767, 0-93) is black while the PSP's row beside it is not, in the log with the time
		static const bool bandWatch = getenv("DSP_BANDWATCH") != nullptr;
		if (bandWatch && mapped != nullptr && mode.yres == 768)
		{
			const uint32_t pageRow = rowOf(frame.page);
			auto rowLight = [&](uint32_t y) {
				uint32_t sum = 0;
				const uint8_t *r = mapped + (size_t)lineLength * (pageRow + y);
				for (uint32_t x = 4; x < mode.xres; x += 8)
					sum += (uint32_t)r[x * 4] + r[x * 4 + 1] + r[x * 4 + 2];
				return sum;
			};
			const uint32_t below = rowLight(720), pspBottom = rowLight(668), above = rowLight(46), pspTop = rowLight(100);
			const bool low = below < 256 && pspBottom > 4096, high = above < 256 && pspTop > 4096;
			if (low || high)
			{
				timespec now {};
				clock_gettime(CLOCK_MONOTONIC, &now);
				DS_LOG("panel: BANDWATCH a black band %s at %lld ms (rows: band %u, PSP %u)", low ? "below" : "above",
						(long long)now.tv_sec * 1000 + now.tv_nsec / 1000000, low ? below : above, low ? pspBottom : pspTop);
			}
		}
		drawCorners(frame.page);
		if (modeAtFrame.exchange(false))
			frameMode(frame.page);
		pan(frame.page);
		const auto panned = std::chrono::steady_clock::now();
		const double fenceMs = std::chrono::duration<double>(fenced - from).count() * 1000.0, flipMs = std::chrono::duration<double>(panned - fenced).count() * 1000.0;
		if (fenceMs > 50.0 || flipMs > 50.0)
			DS_LOG("panel: a slow frame: waiting for the GPU %.0f ms, the flip %.0f ms", fenceMs, flipMs);
		shownPage = (int)frame.page;
		{	// the panel's real period, from flips one refresh apart (a pan returns just after the vblank it waited for)
			const double nominal = 1e9 / (double)refresh;
			// what the player saw, in the log every 5 s: new frames flipped, and refreshes that showed the frame before again
			// (a gap between flips of more than a refresh and a half; frames given up never reach the panel)
			static unsigned flips, repeats;
			static std::chrono::steady_clock::time_point countFrom;
			if (havePan)
			{
				const double dt = std::chrono::duration<double, std::nano>(panned - lastPan).count();
				if (dt > 0.85 * nominal && dt < 1.15 * nominal)
					periodEst = periodEst > 0.0 ? periodEst + (dt - periodEst) / 64.0 : dt;
				if (dt > 1.5 * nominal && dt < 1e9)
					repeats += (unsigned)std::lround(dt / nominal) - 1u;
			}
			else
				countFrom = panned;
			flips++;
			const double span = std::chrono::duration<double>(panned - countFrom).count();
			if (span >= 5.0)
			{
				DS_LOG("panel: %u new frames in %.2f s (%.1f a second), %u refreshes showed the frame before again", flips, span,
						flips / span, repeats);
				flips = repeats = 0;
				countFrom = panned;
			}
			lastPan = panned;
			havePan = true;
		}
		lock.lock();
		frames.pop_front();
		shownCount++;
		if (periodEst > 0.0)
		{	// the period measured, in the log every minute
			static auto said = std::chrono::steady_clock::now();
			if (panned - said > std::chrono::seconds(60))
			{
				said = panned;
				DS_LOG("panel: its period %.0f ns (%.3f Hz), %zu waiting", periodEst, 1e9 / periodEst, frames.size());
			}
		}
		changed.notify_all();
	}
}

void Panel::setCorners(std::vector<Corner> corners)
{
	if (mapped == nullptr && !corners.empty())
		DS_LOG("panel: fb0 is not mapped: no counter or messages on the screen");
	std::vector<uint32_t> pixels;
	std::vector<CornerRun> runs;
	for (const Corner& corner : corners)
	{
		const int top = (int)mode.yres - corner.bottom - corner.height;
		if (top < 0 || corner.width > (int)mode.xres)
			continue;
		for (int y = 0; y < corner.height; y++)
		{
			const uint32_t *row = &corner.pixels[(size_t)y * corner.width];
			for (int x = 0; x < corner.width; )
			{
				if ((row[x] & 0xffffff) == Corner::Box)
				{
					x++;
					continue;
				}
				int end = x;
				while (end < corner.width && (row[end] & 0xffffff) != Corner::Box)
					end++;
				runs.push_back({ (size_t)lineLength * (top + y) + (size_t)x * 4, (uint32_t)pixels.size(), (uint32_t)(end - x) });
				pixels.insert(pixels.end(), row + x, row + end);
				x = end;
			}
		}
	}
	std::lock_guard<std::mutex> lock(cornersMutex);
	cornerPixels = std::move(pixels);
	cornerRuns = std::move(runs);
}

uint64_t Panel::framesShown()
{
	std::lock_guard<std::mutex> lock(mutex);
	return shownCount;
}

// the frame's fence has signalled and nothing shows this page yet
void Panel::drawCorners(uint32_t page)
{
	std::lock_guard<std::mutex> lock(cornersMutex);
	if (mapped == nullptr)
		return;
	uint8_t *start = mapped + (size_t)lineLength * rowOf(page);
	for (const CornerRun& run : cornerRuns)
		memcpy(start + run.offset, &cornerPixels[run.source], (size_t)run.count * 4);
}

bool Panel::readShown(std::vector<uint8_t>& rgb, int& width, int& height)
{
	const int page = shownPage;
	if (fd < 0 || page < 0)
		return false;
	width = mode.xres;
	height = mode.yres;
	std::vector<uint8_t> row(lineLength);
	rgb.resize((size_t)width * height * 3);
	// (the display blends by each pixel's alpha, over black: what's not opaque here isn't what's on the panel, whatever these colours say)
	size_t notOpaque = 0;
	for (int y = 0; y < height; y++)
	{
		const off_t offset = (off_t)lineLength * (rowOf((uint32_t)page) + y);
		if (mapped != nullptr)
			memcpy(row.data(), mapped + offset, (size_t)width * 4);
		else if (pread(fd, row.data(), lineLength, offset) != (ssize_t)lineLength)
			return false;
		uint8_t *out = &rgb[(size_t)y * width * 3];
		for (int x = 0; x < width; x++)
		{
			out[x * 3] = row[x * 4 + 2];
			out[x * 3 + 1] = row[x * 4 + 1];
			out[x * 3 + 2] = row[x * 4];
			notOpaque += row[x * 4 + 3] != 255;
		}
	}
	DS_LOG("panel: a picture of the page shown: %.2f%% of it not opaque", 100.0 * (double)notOpaque / ((double)width * height));
	return true;
}

// the frames' mode (from NextUI's), at page
void Panel::frameMode(uint32_t page)
{
	fb_var_screeninfo v = mode;
	v.xoffset = 0;
	v.yoffset = rowOf(page);
	fb_fix_screeninfo fix{};
	if ((mode.xres != var.xres || mode.yres != var.yres)
			&& (ioctl(fd, FBIOPUT_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &fix) != 0 || fix.line_length != lineLength))
		DS_LOG("panel: fb0 not in the frames' mode");
}

void Panel::restoreMode()
{
	fb_var_screeninfo v = var;
	// one of NextUI's own two pages on the screen (Deadstation Portable's menu over the game, on an H700): it stays up as the game
	// ends under it, rather than the page found at the start, which held the menu's picture before (the Brick's menu is in pages
	// of its own: as before)
	fb_var_screeninfo now{};
	if (ioctl(fd, FBIOGET_VSCREENINFO, &now) == 0 && now.yres == var.yres && now.yoffset < NextUiPages * var.yres
			&& now.yoffset + var.yres <= var.yres_virtual)
		v.yoffset = now.yoffset;
	if (mode.xres != var.xres || mode.yres != var.yres || mode.yres_virtual != var.yres_virtual)
	{
		fb_var_screeninfo put = v;
		ioctl(fd, FBIOPUT_VSCREENINFO, &put);
		mode = var;
	}
	ioctl(fd, FBIOPAN_DISPLAY, &v);
}

void Panel::pan(uint32_t page)
{
	fb_var_screeninfo v = mode;
	v.xoffset = 0;
	v.yoffset = rowOf(page);
	if (ioctl(fd, FBIOPAN_DISPLAY, &v) != 0)
	{
		static bool told;
		if (!told)
			DS_LOG("panel: FBIOPAN_DISPLAY failed: %s", strerror(errno));
		told = true;
	}
}
