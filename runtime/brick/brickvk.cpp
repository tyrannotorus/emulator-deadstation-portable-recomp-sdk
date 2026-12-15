// The handheld's Vulkan for Nakagawa's GE (gpu_sdl3vk/ge_gpu.c): its three calls into an SDL3 window (sdl3vk.h) answered by the
// presenter (video.h, panel.h: fb0's pages, no window). The device is the presenter's. A GE frame was drawn by its own pass
// straight into the next page (sdl3vk_pages, sdl3vk_present_page: the page handed to the panel as it is), or is drawn onto the next
// page from the GE's image (sdl3vk_present_view_ex), the PSP's picture letterboxed until the game draws the screen's shape itself
// (Vert+: brick_vplus_rows). A frame the GE didn't draw (gegpu_present: not resident) comes as pixels (brick_video_frame).
#include "video.h"
#include "log.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <linux/fb.h>
#include <sys/ioctl.h>
#include <unistd.h>

extern "C" {
#include "gpu_sdl3vk/sdl3vk.h"
}

namespace
{

Video video;
bool started = false;

// the fence of the last page drawn from a GE image (sdl3vk_wait_image)
vk::Fence lastFence;

// two frames already waiting for the panel (it runs a hair slower than the game): this one given up rather than the renderer, and
// so the game, held for it
bool givenUp()
{
	video.submitDrain();
	if (video.panel().waiting() < 2)
		return false;
	static unsigned long given;
	timespec t {};
	clock_gettime(CLOCK_MONOTONIC, &t);
	DS_LOG("brick video: a frame given up, two waiting for the panel (%lu so far, at %.1f s)", ++given, (double)t.tv_sec + t.tv_nsec * 1e-9);
	return true;
}

// the game's picture as large as the page holds it, in its middle (letterboxed or pillarboxed). The GE draws it at that size
// (brick_render_scale): shown 1:1
void letterbox(uint32_t w, uint32_t h)
{
	const vk::Extent2D page = video.panel().extent();
	uint32_t dw = page.width, dh = (uint32_t)((uint64_t)page.width * h / w);
	if (dh > page.height)
		dh = page.height, dw = (uint32_t)((uint64_t)page.height * w / h);
	video.setPicture((page.width - dw) / 2, (page.height - dh) / 2, dw, dh);
}

}	// namespace

// the scale the GE draws the game's picture at (gegpu_init): the size it is shown at, so the picture is drawn at the screen's own
// resolution (Vert+'s 480 x 360 at 32 / 15 on the Brick's 1024 x 768 and at 4 / 3 on an RG40XXH's 640 x 480, its 480 x 320 at
// 3 / 2 on an RG SP's 720 x 480: brick_vplus_rows). A picture of guest_w x guest_h guest pixels fills the page as far as it can
// (letterbox) at num / den device pixels a guest pixel: the smaller of the two axes' scales, the picture never cut
extern "C" int brick_render_scale(uint32_t guest_w, uint32_t guest_h, uint32_t *num, uint32_t *den)
{
	if (!video.ready() || guest_w == 0 || guest_h == 0)
		return 0;
	const vk::Extent2D page = video.panel().extent();
	if ((uint64_t)page.width * guest_h <= (uint64_t)page.height * guest_w)
		*num = page.width, *den = guest_w;
	else
		*num = page.height, *den = guest_h;
	DS_LOG("brick video: the GE draws the picture at the screen's resolution: %u x %u guest pixels at %u / %u", guest_w, guest_h,
			*num, *den);
	return 1;
}

// Vert+'s rows for this screen (ge.c's sr_vplus_rows: a module's rows capped by these): the rows above and below the PSP's 272 that
// make its 480 columns, shown at the screen's width, as tall as the screen, so the GE's frame fills a page and is drawn straight
// into it (ge_gpu.c's pages_init). Never more than most (the module's rows for a 4:3 screen), never below 0. The Brick's 1024 x 768 and an RG40XXH's 640 x 480: 44
// (480 x 360); an RG SP's 720 x 480: 24 (480 x 320). Read from fb0's mode where the presenter isn't up yet: the same either way.
extern "C" int brick_vplus_rows(int most)
{
	uint32_t w = 0, h = 0;
	if (video.ready())
	{
		const vk::Extent2D page = video.panel().extent();
		w = page.width, h = page.height;
	}
	else if (const int fd = open("/dev/fb0", O_RDONLY | O_CLOEXEC); fd >= 0)
	{
		fb_var_screeninfo mode {};
		if (ioctl(fd, FBIOGET_VSCREENINFO, &mode) == 0)
			w = mode.xres, h = mode.yres;
		close(fd);
	}
	if (w == 0 || h == 0)
	{
		DS_LOG("brick video: Vert+: the screen's size unknown: %d rows, as for 4:3", most);
		return most;
	}
	const int rows = std::clamp(((int)((uint64_t)h * 480u / w) - 272) / 2, 0, std::max(most, 0));
	DS_LOG("brick video: Vert+: %d rows above and below the PSP's 272 on the screen's %u x %u (480 x %d)", rows, w, h, 272 + 2 * rows);
	return rows;
}

extern "C" int brick_video_init(void)
{
	if (started)
		return video.ready();
	started = true;
	std::string error;
	if (!video.init(true, true, error, 1024, 512))
	{
		DS_LOG("brick video: %s", error.c_str());
		video.term();	// NextUI's mode and page again, whatever was made
		return 0;
	}
	// the panel as near the PSP's rate as it goes (the Brick's: 788 lines a frame, about 59.93 Hz; an H700's: its dots a line,
	// within 1%); the game keeps its own clock (59.94), and when two frames already wait the next is given up rather than holding
	// the game. Restored at exit (Panel::term), and by Deadstation Portable's launch.sh should the module crash.
	video.panel().matchRate(788u);
	// the screen's submissions on their own thread (the driver's kernel calls off the GE's); the GE's submissions drain these
	// first (brick_submit_drain), so the queue keeps their order
	video.setAsyncSubmit(true);
	const Video::Device d = video.gpuDevice();
	{
		// what the GE's renderer may use on this GPU, once in the log
		const vk::PhysicalDeviceFeatures f = d.physicalDevice.getFeatures();
		const auto ds = [&](vk::Format fmt) {
			return (bool)(d.physicalDevice.getFormatProperties(fmt).optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment);
		};
		DS_LOG("brick video: %s; dualSrcBlend %d, logicOp %d, D16S8 %d, D24S8 %d, D32S8 %d, S8 %d",
				d.physicalDevice.getProperties().deviceName.data(), f.dualSrcBlend, f.logicOp, ds(vk::Format::eD16UnormS8Uint),
				ds(vk::Format::eD24UnormS8Uint), ds(vk::Format::eD32SfloatS8Uint), ds(vk::Format::eS8Uint));
		std::string exts;
		for (const vk::ExtensionProperties& e : d.physicalDevice.enumerateDeviceExtensionProperties())
			exts += std::string(" ") + e.extensionName.data();
		DS_LOG("brick video: device extensions:%s", exts.c_str());
	}
	return 1;
}

// at exit, after the GE has let go of the device (gegpu_shutdown): ours, then the presenter (left to the static destructors, the
// device went with the GE's objects still in it and exit hung)
// the GE's submissions on the screen's submit thread, in order with the screen's own (vkQueueSubmit's driver work off the GE's)
extern "C" void brick_submit_async(VkCommandBuffer cmd, VkFence fence)
{
	const vk::CommandBuffer c(cmd);
	video.submit(&c, 1, vk::Fence(fence), Video::SUBMIT_GE);
}

// the GE's submissions the submit thread has made, in order: a fence is polled only once its submission
// is made (the renderer frees its T&L ring from the fences)
extern "C" uint64_t brick_ge_submitted(void)
{
	return video.geSubmittedCount();
}

extern "C" void brick_submit_drain(void)
{
	if (video.ready())
		video.submitDrain();
}

extern "C" void brick_video_term(void)
{
	if (!video.ready())
		return;
	video.submitDrain();
	video.gpuDevice().device.waitIdle();
	lastFence = nullptr;
	video.term();
}

// a frame the GE didn't draw: pixels (RGB565 or XRGB8888)
extern "C" void brick_video_frame(const void *data, unsigned width, unsigned height, size_t pitch, int xrgb8888)
{
	if (!video.ready())
		return;
	letterbox(width, height);
	video.frame(data, width, height, pitch, xrgb8888 ? Video::Format::XRGB8888 : Video::Format::RGB565);
}

// the device has dual-source blending on (patches/nakagawa/0005)
extern "C" int brick_dual_src_blend(void)
{
	return video.ready() && video.dualSrcBlend();
}

// the device has depth clamp on (patches/nakagawa/0010)
extern "C" int brick_depth_clamp(void)
{
	return video.ready() && video.depthClampOn();
}

// the device has raster-order colour attachment access on (patches/nakagawa/0009)
extern "C" int brick_raster_order(void)
{
	return video.ready() && video.rasterOrderAccess();
}

extern "C" int sdl3vk_get_vk(Sdl3VkInfo *out)
{
	if (!video.ready() || out == nullptr)
		return 0;
	const Video::Device d = video.gpuDevice();
	std::memset(out, 0, sizeof(*out));
	out->instance = (void *)(VkInstance)video.vkInstance();
	out->physical = (void *)(VkPhysicalDevice)d.physicalDevice;
	out->device = (void *)(VkDevice)d.device;
	out->queue = (void *)(VkQueue)d.queue;
	out->queue_family = d.queueFamily;
	out->denorm_preserve_f32 = 0;
	out->get_instance_proc_addr = (void *)video.getInstanceProcAddr();
	return 1;
}

// the GE's shown picture, the top-left srcw x srch of its imgw x imgh image, drawn into the page from the image itself: in
// SHADER_READ_ONLY_OPTIMAL (where its render pass leaves it: no transition),
// the GE's barrier before it on this queue (sdl3vk.h). The GE draws that image again only after this page's draw is queued (the
// page is taken here, before the renderer goes on), and its next render pass's barrier waits for the draw's reads.
extern "C" int sdl3vk_present_view_ex(void *vk_view, int imgw, int imgh, int srcw, int srch)
{
	if (!video.ready() || vk_view == nullptr || srcw <= 0 || srch <= 0 || imgw < srcw || imgh < srch)
		return 0;
	if (givenUp())
		return 1;
	letterbox((uint32_t)srcw, (uint32_t)srch);
	lastFence = video.frameImage(vk::ImageView((VkImageView)vk_view), (uint32_t)imgw, (uint32_t)imgh, 0, 0, (uint32_t)srcw,
			(uint32_t)srch, nullptr, vk::ImageLayout::eShaderReadOnlyOptimal);
	return 1;
}

extern "C" int sdl3vk_pages(int width, int height, void **images, void **views, int max)
{
	if (!video.ready() || width <= 0 || height <= 0 || video.pageForFrame((uint32_t)width, (uint32_t)height) < 0)
		return 0;
	const int n = std::min((int)video.pageTotal(), max);
	for (int i = 0; i < n; i++)
	{
		images[i] = (void *)(VkImage)video.pageImage((uint32_t)i);
		views[i] = (void *)(VkImageView)video.pageView((uint32_t)i);
	}
	return n;
}

extern "C" int sdl3vk_page_next(void)
{
	return video.nextPage();
}

// the GE's pass drew the frame into the next page: handed to the panel as it is, no pass of ours
extern "C" int sdl3vk_present_page(int page, int width, int height)
{
	if (!video.ready() || page < 0 || width <= 0 || height <= 0 || video.pageForFrame((uint32_t)width, (uint32_t)height) != page)
		return 0;
	if (givenUp())
		return 1;
	lastFence = video.framePage(nullptr);
	return 1;
}

extern "C" int sdl3vk_present_image(void *vk_image)
{
	(void)vk_image;
	return 0;
}

// a GE image about to go: nothing of ours reads it once the last page drawn from one is done
extern "C" int sdl3vk_wait_image(void *vk_image)
{
	(void)vk_image;
	if (!video.ready())
		return 1;
	video.submitDrain();
	if (lastFence)
		(void)video.gpuDevice().device.waitForFences(lastFence, true, UINT64_MAX);
	return 1;
}
