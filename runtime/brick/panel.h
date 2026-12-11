// The handheld's screen. VK_KHR_display tears on the Brick, so Vulkan renders straight into /dev/fb0: its memory is
// imported as a dma-buf (Allwinner's FBIOGET_DMABUF) and pages of it are linear BGRA8 render targets. A thread pans to each
// frame once its fence signals (FBIOPAN_DISPLAY waits for the vblank). The pages: the Brick's from FirstPage on, in NextUI's
// mode; an H700's after NextUI's own two, where Deadstation Portable draws its menu over the game (its ui/src/host.cpp
// menuPages), fb0's height raised to reach them, each page's first row where the driver can bind an image. NextUI's mode and
// page are restored at the end.
#pragma once
#include "vk.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <linux/fb.h>

class Panel
{
public:
	static constexpr uint32_t MaxPages = 4;

	~Panel() { term(); }
	// false, with the reason in error, without fb0 or its import
	// native: fb0 at the screen's own size (the Brick's 1024 x 768), else the Brick's 640 x 480 scaled by the display engine
	// (an H700's always its own)
	bool init(vk::Device device, bool native, std::string& error, uint32_t smallWidth = 640);
	void term();

	// the frames' pages: MaxPages, or three where fb0 holds no more (an RG SP's)
	uint32_t pageCount() const { return pages; }
	vk::Extent2D extent() const { return { mode.xres, mode.yres }; }
	static constexpr vk::Format format() { return vk::Format::eB8G8R8A8Unorm; }
	vk::ImageView view(uint32_t page) const { return *views[page]; }
	vk::Image image(uint32_t page) const { return *images[page]; }
	float refreshRate() const { return refresh; }
	// the panel as near a PSP's rate as it goes until term: the Brick's DSI at `lines` a frame (788: about 59.93 Hz); an H700's
	// LCD controller's dots a line, within 1% (lines are left alone). False, with the reason in the log, if it can't be
	bool matchRate(uint32_t lines = 788);

	// the frame on the screen as RGB rows, read back from fb0
	bool readShown(std::vector<uint8_t>& rgb, int& width, int& height);

	// before a frame is recorded into page: until it may be written (off the screen) and at most one
	// frame waits to be shown
	void waitWritable(uint32_t page);
	// the GPU done with every frame queued for this page. This thread alone waits on their fences: the driver releases a fence's kernel handle as a wait on it ends, so two threads
	// ending their waits on one fence release it twice (PVRSRV_FENCE_SERVER already freed, in dmesg)
	void waitDrawn(uint32_t page);
	// the frame recorded into page, submitted with fence: shown once the fence has signalled
	void queue(uint32_t page, vk::Fence fence);
	// until every frame queued is shown
	void drain();

	// small pictures copied onto every frame once it is drawn, just before it is shown, at the bottom left: only their text's
	// pixels (not the colour Corner::Box), by the CPU into the page, so that the GPU's frame and its cost are untouched
	struct Corner
	{
		std::vector<uint32_t> pixels;	// BGRA, width x height
		int width = 0, height = 0;
		int bottom = 0;					// its bottom edge, up from the screen's
		static constexpr uint32_t Box = 0x202020;
	};
	void setCorners(std::vector<Corner> corners);
	// the frames shown since init
	uint64_t framesShown();

private:
	void showLoop();
	void drawCorners(uint32_t page);
	void frameMode(uint32_t page);
	void pan(uint32_t page);
	void restoreMode();
	bool matchBrickRate(uint32_t lines);
	bool matchH700Rate();
	// a page's first row in fb0
	uint32_t rowOf(uint32_t page) const { return firstRow + page * pageRows; }

	vk::Device device;
	int fd = -1;
	bool h700 = false;
	// fb0 mapped uncached, as the display reads it: write() and read() go through a cached kernel
	// mapping, which left parts of pictures stale on the screen
	uint8_t *mapped = nullptr;
	size_t mappedSize = 0;
	fb_var_screeninfo var{};		// as found: NextUI's mode and page
	fb_var_screeninfo mode{};		// the frames'
	uint32_t firstRow = 0;			// the first page's
	uint32_t pageRows = 0;			// from one page's first row to the next's
	uint32_t pages = MaxPages;
	uint32_t lineLength = 0;		// fb0's, in bytes
	std::atomic<int> shownPage { -1 };	// the page panned to last
	std::atomic<bool> modeAtFrame { false };	// to the frames' mode with the next frame shown
	float refresh = 60.f;
	bool rateChanged = false;		// matchRate changed the Brick's DSI frame
	uint32_t gameFrame = 0;			// the frame register it set (lines << 16 | lines shown)
	bool tconChanged = false;		// matchRate changed an H700's dots a line
	uint32_t tconOwn = 0, tconSet = 0;	// the LCD controller's line register: fb0's timing, and as matchRate set it
public:
	// frames handed to the panel and not yet shown
	uint64_t waiting();
private:
	bool havePan = false;
	double periodEst = 0.0;			// the panel's period (ns), from flips one refresh apart (the log's)
	std::chrono::steady_clock::time_point lastPan;

	vk::UniqueDeviceMemory memory;
	std::vector<vk::UniqueImage> images;
	std::vector<vk::UniqueImageView> views;

	struct Frame
	{
		uint32_t page;
		vk::Fence fence;
	};
	std::thread thread;
	std::mutex mutex;
	std::condition_variable changed;
	std::deque<Frame> frames;		// queued, not shown yet
	uint64_t queuedCount = 0;
	uint64_t queuedFor[MaxPages] = {}, drawnFor[MaxPages] = {};
	uint64_t shownCount = 0;
	bool stopping = false;
	std::mutex cornersMutex;
	struct CornerRun
	{
		size_t offset;		// in a page, in bytes
		uint32_t source;	// in cornerPixels
		uint32_t count;
	};
	std::vector<uint32_t> cornerPixels;
	std::vector<CornerRun> cornerRuns;
};
