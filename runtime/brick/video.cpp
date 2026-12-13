#include "video.h"
#include "log.h"

#include "frame_frag.h"
#include "frame_exact_frag.h"
#include "frame_vert.h"

#include "device.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>

// the GE renderer's functions, from this driver (vk_fns.h)
extern "C" int brick_vk_load(void *instance, void *device, void *get_instance_proc_addr);

VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE

namespace
{
struct FramePush
{
	float uvOffset[2];
	float uvScale[2];
	float uvMin[2];
	float uvMax[2];
};
}

uint32_t Video::memoryType(uint32_t bits, vk::MemoryPropertyFlags flags) const
{
	const vk::PhysicalDeviceMemoryProperties props = physicalDevice.getMemoryProperties();
	for (uint32_t i = 0; i < props.memoryTypeCount; i++)
		if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & flags) == flags)
			return i;
	throw std::runtime_error("no memory type");
}

vk::UniquePipeline Video::makePipeline(const uint32_t *vert, size_t vertSize, const uint32_t *frag, size_t fragSize,
		vk::PipelineLayout layout, vk::PrimitiveTopology topology)
{
	const vk::Extent2D extent = screen.extent();
	vk::UniqueShaderModule v = device->createShaderModuleUnique(vk::ShaderModuleCreateInfo(vk::ShaderModuleCreateFlags(), vertSize, vert));
	vk::UniqueShaderModule f = device->createShaderModuleUnique(vk::ShaderModuleCreateInfo(vk::ShaderModuleCreateFlags(), fragSize, frag));
	vk::PipelineShaderStageCreateInfo stages[] = {
		{ vk::PipelineShaderStageCreateFlags(), vk::ShaderStageFlagBits::eVertex, *v, "main" },
		{ vk::PipelineShaderStageCreateFlags(), vk::ShaderStageFlagBits::eFragment, *f, "main" },
	};
	vk::PipelineVertexInputStateCreateInfo vertexInput;
	vk::PipelineInputAssemblyStateCreateInfo inputAssembly(vk::PipelineInputAssemblyStateCreateFlags(), topology);
	vk::Viewport viewport(0.f, 0.f, (float)extent.width, (float)extent.height, 0.f, 1.f);
	vk::Rect2D scissor({ 0, 0 }, extent);
	vk::PipelineViewportStateCreateInfo viewportState(vk::PipelineViewportStateCreateFlags(), viewport, scissor);
	vk::PipelineRasterizationStateCreateInfo raster(vk::PipelineRasterizationStateCreateFlags(), false, false, vk::PolygonMode::eFill,
			vk::CullModeFlagBits::eNone, vk::FrontFace::eCounterClockwise, false, 0.f, 0.f, 0.f, 1.f);
	vk::PipelineMultisampleStateCreateInfo multisample;
	vk::PipelineColorBlendAttachmentState blendAttachment;
	blendAttachment.colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG | vk::ColorComponentFlagBits::eB
			| vk::ColorComponentFlagBits::eA;
	vk::PipelineColorBlendStateCreateInfo blend(vk::PipelineColorBlendStateCreateFlags(), false, vk::LogicOp::eCopy, blendAttachment);
	vk::PipelineDepthStencilStateCreateInfo depth;	// off
	// (the picture's place on the page set with each draw: setPicture)
	const vk::DynamicState dynamics[] = { vk::DynamicState::eViewport, vk::DynamicState::eScissor };
	vk::PipelineDynamicStateCreateInfo dynamic(vk::PipelineDynamicStateCreateFlags(), dynamics);
	vk::GraphicsPipelineCreateInfo info(vk::PipelineCreateFlags(), stages, &vertexInput, &inputAssembly, nullptr, &viewportState,
			&raster, &multisample, layered ? &depth : nullptr, &blend, &dynamic, layout, *renderPass, 0);
	return device->createGraphicsPipelineUnique(nullptr, info).value;
}

bool Video::init(bool native, bool smooth, std::string& error, uint32_t maxWidth, uint32_t maxHeight, bool layered, uint32_t smallWidth)
{
	TexWidth = maxWidth;
	TexHeight = maxHeight;
	this->layered = layered;
	try
	{
		// the driver: the one Deadstation Portable names (an H700's, which has no Vulkan loader: the driver's own library,
		// spoken to as a loader would), else the system's loader (the Brick's libvulkan.so.1)
		PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
		const char *driver = getenv("DEADSTATION_PORTABLE_VULKAN_DRIVER");
		if (driver != nullptr && driver[0] != '\0')
		{
			void *lib = dlopen(driver, RTLD_NOW | RTLD_LOCAL);
			if (lib == nullptr)
			{
				error = std::string("Vulkan: ") + dlerror();
				return false;
			}
			using Negotiate = VkResult (VKAPI_PTR *)(uint32_t *);
			const auto negotiate = reinterpret_cast<Negotiate>(dlsym(lib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
			getInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vk_icdGetInstanceProcAddr"));
			uint32_t version = 5;
			if (negotiate == nullptr || getInstanceProcAddr == nullptr || negotiate(&version) != VK_SUCCESS)
			{
				error = std::string("Vulkan: ") + driver + " is not a Vulkan driver";
				return false;
			}
			DS_LOG("Vulkan: %s, driver interface %u", driver, version);
		}
		else if (brick_device() == BRICK_DEVICE_H700)
		{
			error = "Vulkan: Deadstation Portable named no driver (DEADSTATION_PORTABLE_VULKAN_DRIVER)";
			return false;
		}
		else
		{
			static vk::detail::DynamicLoader loader;
			getInstanceProcAddr = loader.getProcAddress<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
			if (getInstanceProcAddr == nullptr)
			{
				error = "no vkGetInstanceProcAddr";
				return false;
			}
		}
		VULKAN_HPP_DEFAULT_DISPATCHER.init(getInstanceProcAddr);
		instanceProcAddr = getInstanceProcAddr;
		vk::ApplicationInfo app("Deadstation", 1, "Deadstation", 1, VK_API_VERSION_1_1);
		instance = vk::createInstanceUnique(vk::InstanceCreateInfo(vk::InstanceCreateFlags(), &app));
		VULKAN_HPP_DEFAULT_DISPATCHER.init(*instance);
		const auto devices = instance->enumeratePhysicalDevices();
		if (devices.empty())
		{
			error = "no Vulkan device";
			return false;
		}
		physicalDevice = devices.front();
		const vk::PhysicalDeviceProperties props = physicalDevice.getProperties();
		DS_LOG("Vulkan %d.%d.%d, %s", VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion),
				VK_API_VERSION_PATCH(props.apiVersion), props.deviceName.data());

		const auto families = physicalDevice.getQueueFamilyProperties();
		queueFamily = (uint32_t)(std::find_if(families.begin(), families.end(),
				[](const vk::QueueFamilyProperties& f) { return bool(f.queueFlags & vk::QueueFlagBits::eGraphics); }) - families.begin());
		if (queueFamily == families.size())
		{
			error = "no graphics queue";
			return false;
		}
		const float priority = 1.f;
		vk::DeviceQueueCreateInfo queueInfo(vk::DeviceQueueCreateFlags(), queueFamily, 1, &priority);
		// (the PSP SDK) raster-order access to the colour attachment where the GPU has it (the GE8300): the GE's renderer reads the
		// destination as an input attachment with no barrier between draws (patches/nakagawa/0009)
		bool rasterOrderable = false;
		for (const vk::ExtensionProperties& e : physicalDevice.enumerateDeviceExtensionProperties())
			if (std::string(e.extensionName.data()) == VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME)
				rasterOrderable = true;
		vk::PhysicalDeviceRasterizationOrderAttachmentAccessFeaturesEXT orderFeatures;
		if (rasterOrderable)
		{
			vk::PhysicalDeviceFeatures2 query;
			query.pNext = &orderFeatures;
			physicalDevice.getFeatures2(&query);
			rasterOrderable = orderFeatures.rasterizationOrderColorAttachmentAccess;
			orderFeatures.rasterizationOrderDepthAttachmentAccess = false;
			orderFeatures.rasterizationOrderStencilAttachmentAccess = false;
		}
		// (the PSP SDK) depth test, depth write, depth function and culling set per draw: the GE's renderer's general pipelines, made
		// before the game starts, draw every state with them while a state's own pipeline is compiled in the background
		bool dynamicState = false;
		for (const vk::ExtensionProperties& e : physicalDevice.enumerateDeviceExtensionProperties())
			if (std::string(e.extensionName.data()) == VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)
				dynamicState = true;
		vk::PhysicalDeviceExtendedDynamicStateFeaturesEXT dynamicFeatures;
		if (dynamicState)
		{
			vk::PhysicalDeviceFeatures2 query;
			query.pNext = &dynamicFeatures;
			physicalDevice.getFeatures2(&query);
			dynamicState = dynamicFeatures.extendedDynamicState;
		}
		if (!dynamicState)
		{
			error = "Vulkan: the GPU has no extended dynamic state";
			return false;
		}
		// (the PSP SDK) 16-bit arithmetic and 16-bit shader inputs and outputs: the GE's renderer draws its pixels in half precision
		// (psp.frag's native path; a Mali-G31 runs relaxed-precision code at 32 bits). The GE8300 and the RG40XXH's Mali have both.
		bool float16 = false;
		for (const vk::ExtensionProperties& e : physicalDevice.enumerateDeviceExtensionProperties())
			if (std::string(e.extensionName.data()) == VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME)
				float16 = true;
		vk::PhysicalDeviceShaderFloat16Int8Features float16Features;
		vk::PhysicalDevice16BitStorageFeatures storage16Features;
		if (float16)
		{
			vk::PhysicalDeviceFeatures2 query;
			query.pNext = &float16Features;
			float16Features.pNext = &storage16Features;
			physicalDevice.getFeatures2(&query);
			float16 = float16Features.shaderFloat16 && storage16Features.storageInputOutput16;
		}
		if (!float16)
		{
			error = "Vulkan: the GPU has no 16-bit shader arithmetic";
			return false;
		}
		float16Features = vk::PhysicalDeviceShaderFloat16Int8Features();
		float16Features.shaderFloat16 = true;
		storage16Features = vk::PhysicalDevice16BitStorageFeatures();
		storage16Features.storageInputOutput16 = true;
		const char *extensions[] = { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
				VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_KHR_SHADER_FLOAT16_INT8_EXTENSION_NAME,
				VK_EXT_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_EXTENSION_NAME };
		// (the PSP SDK) dual-source blending where the GPU has it: the GE's renderer blends the PSP's constant stencils and 16-bit
		// targets in fixed function with it (patches/nakagawa/0005)
		vk::PhysicalDeviceFeatures features;
		features.dualSrcBlend = physicalDevice.getFeatures().dualSrcBlend;
		features.logicOp = physicalDevice.getFeatures().logicOp;
		if (getenv("DSP_OCCQ"))	// (dev) the GE's per-draw pixel counts (ge_gpu.c OCCQ)
			features.occlusionQueryPrecise = physicalDevice.getFeatures().occlusionQueryPrecise;	// the PSP's logic op (patches/nakagawa/0006)

		dualSrc = features.dualSrcBlend;
		rasterOrder = rasterOrderable;
		vk::DeviceCreateInfo deviceInfo(vk::DeviceCreateFlags(), queueInfo, nullptr,
				vk::ArrayProxyNoTemporaries<const char *const>(rasterOrderable ? 5u : 4u, extensions), &features);
		storage16Features.pNext = nullptr;
		float16Features.pNext = &storage16Features;
		dynamicFeatures.pNext = &float16Features;
		deviceInfo.pNext = &dynamicFeatures;
		if (rasterOrderable)
		{
			orderFeatures.pNext = nullptr;
			storage16Features.pNext = &orderFeatures;
		}
		device = physicalDevice.createDeviceUnique(deviceInfo);
		VULKAN_HPP_DEFAULT_DISPATCHER.init(*device);
		if (!brick_vk_load((void *)(VkInstance)*instance, (void *)(VkDevice)*device, (void *)getInstanceProcAddr))
		{
			error = "Vulkan: the driver lacks a function the GE's renderer calls";
			return false;
		}
		queue = device->getQueue(queueFamily, 0);

		if (!screen.init(*device, native, error, smallWidth))
			return false;
		pageCount = screen.pageCount();
		const vk::Extent2D extent = screen.extent();

		// into a page, written out for the display engine to read once the fence has signalled
		vk::AttachmentDescription attachment(vk::AttachmentDescriptionFlags(), Panel::format(), vk::SampleCountFlagBits::e1,
				vk::AttachmentLoadOp::eDontCare, vk::AttachmentStoreOp::eStore, vk::AttachmentLoadOp::eDontCare, vk::AttachmentStoreOp::eDontCare,
				vk::ImageLayout::eUndefined, vk::ImageLayout::eGeneral);
		vk::AttachmentReference colorRef(0, vk::ImageLayout::eColorAttachmentOptimal);
		vk::SubpassDescription subpass(vk::SubpassDescriptionFlags(), vk::PipelineBindPoint::eGraphics, nullptr, colorRef);
		vk::SubpassDependency dependency(0, vk::SubpassExternal, vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eHost,
				vk::AccessFlagBits::eColorAttachmentWrite, vk::AccessFlagBits::eHostRead);
		if (layered)
		{
			// a depth attachment for the layer (with a stencil, where it casts shadows), cleared each frame and never kept
			for (vk::Format f : { vk::Format::eD24UnormS8Uint, vk::Format::eD32SfloatS8Uint, vk::Format::eD16Unorm, vk::Format::eX8D24UnormPack32,
						vk::Format::eD32Sfloat })
				if (physicalDevice.getFormatProperties(f).optimalTilingFeatures & vk::FormatFeatureFlagBits::eDepthStencilAttachment)
				{
					depthFormat = f;
					break;
				}
			if (depthFormat == vk::Format::eUndefined)
			{
				error = "no depth format";
				return false;
			}
			vk::AttachmentDescription attachments[2] = { attachment,
				{ vk::AttachmentDescriptionFlags(), depthFormat, vk::SampleCountFlagBits::e1, vk::AttachmentLoadOp::eClear,
					vk::AttachmentStoreOp::eDontCare, vk::AttachmentLoadOp::eClear, vk::AttachmentStoreOp::eDontCare,
					vk::ImageLayout::eUndefined, vk::ImageLayout::eDepthStencilAttachmentOptimal } };
			vk::AttachmentReference depthRef(1, vk::ImageLayout::eDepthStencilAttachmentOptimal);
			vk::SubpassDescription withDepth(vk::SubpassDescriptionFlags(), vk::PipelineBindPoint::eGraphics, nullptr, colorRef, nullptr,
					&depthRef);
			renderPass = device->createRenderPassUnique(vk::RenderPassCreateInfo(vk::RenderPassCreateFlags(), attachments, withDepth,
					dependency));
		}
		else
			renderPass = device->createRenderPassUnique(vk::RenderPassCreateInfo(vk::RenderPassCreateFlags(), attachment, subpass, dependency));

		vk::DescriptorSetLayoutBinding binding(0, vk::DescriptorType::eCombinedImageSampler, 1, vk::ShaderStageFlagBits::eFragment);
		setLayout = device->createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo(vk::DescriptorSetLayoutCreateFlags(), binding));
		vk::PushConstantRange framePush(vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof(FramePush));
		pipelineLayout = device->createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo(vk::PipelineLayoutCreateFlags(), *setLayout, framePush));
		pipeline = makePipeline(frame_vert, sizeof(frame_vert), frame_frag, sizeof(frame_frag), *pipelineLayout, vk::PrimitiveTopology::eTriangleList);
		exactPipeline = makePipeline(frame_vert, sizeof(frame_vert), frame_exact_frag, sizeof(frame_exact_frag), *pipelineLayout, vk::PrimitiveTopology::eTriangleList);

		const vk::Filter filter = smooth ? vk::Filter::eLinear : vk::Filter::eNearest;
		sampler = device->createSamplerUnique(vk::SamplerCreateInfo(vk::SamplerCreateFlags(), filter, filter,
				vk::SamplerMipmapMode::eNearest, vk::SamplerAddressMode::eClampToEdge, vk::SamplerAddressMode::eClampToEdge,
				vk::SamplerAddressMode::eClampToEdge));
		vk::DescriptorPoolSize poolSize(vk::DescriptorType::eCombinedImageSampler, 2 * pageCount);
		descriptorPool = device->createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo(vk::DescriptorPoolCreateFlags(), 2 * pageCount, poolSize));
		commandPool = device->createCommandPoolUnique(vk::CommandPoolCreateInfo(vk::CommandPoolCreateFlagBits::eResetCommandBuffer, queueFamily));
		if (getenv("DEADSTATION_PERF") != nullptr && physicalDevice.getQueueFamilyProperties()[queueFamily].timestampValidBits > 0)
		{
			timestampPeriod = physicalDevice.getProperties().limits.timestampPeriod;
			timestamps = device->createQueryPoolUnique(vk::QueryPoolCreateInfo(vk::QueryPoolCreateFlags(), vk::QueryType::eTimestamp,
					pageCount * 3));
		}

		std::vector<vk::DescriptorSetLayout> layouts(2 * pageCount, *setLayout);
		const auto sets = device->allocateDescriptorSets(vk::DescriptorSetAllocateInfo(*descriptorPool, layouts));
		auto commands = device->allocateCommandBuffersUnique(vk::CommandBufferAllocateInfo(*commandPool, vk::CommandBufferLevel::ePrimary, pageCount));
		const vk::DeviceSize stagingSize = (vk::DeviceSize)TexWidth * TexHeight * 4;
		for (uint32_t i = 0; i < pageCount; i++)
		{
			Page& p = pages[i];
			p.set = sets[i];
			p.externalSet = sets[pageCount + i];
			p.externalView = VK_NULL_HANDLE;
			p.commands = std::move(commands[i]);
			p.fence = device->createFenceUnique(vk::FenceCreateInfo(vk::FenceCreateFlagBits::eSignaled));
			vk::ImageView view = screen.view(i);
			if (layered)
			{
				p.depth = device->createImageUnique(vk::ImageCreateInfo(vk::ImageCreateFlags(), vk::ImageType::e2D, depthFormat,
						vk::Extent3D(extent.width, extent.height, 1), 1, 1, vk::SampleCountFlagBits::e1, vk::ImageTiling::eOptimal,
						vk::ImageUsageFlagBits::eDepthStencilAttachment));
				const vk::MemoryRequirements dreq = device->getImageMemoryRequirements(*p.depth);
				p.depthMemory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(dreq.size,
						memoryType(dreq.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal)));
				device->bindImageMemory(*p.depth, *p.depthMemory, 0);
				p.depthView = device->createImageViewUnique(vk::ImageViewCreateInfo(vk::ImageViewCreateFlags(), *p.depth, vk::ImageViewType::e2D,
						depthFormat, vk::ComponentMapping(), vk::ImageSubresourceRange(depthFormat == vk::Format::eD24UnormS8Uint ||
						depthFormat == vk::Format::eD32SfloatS8Uint ? vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil :
						vk::ImageAspectFlagBits::eDepth, 0, 1, 0, 1)));
				vk::ImageView views[2] = { view, *p.depthView };
				p.framebuffer = device->createFramebufferUnique(vk::FramebufferCreateInfo(vk::FramebufferCreateFlags(), *renderPass, views,
						extent.width, extent.height, 1));
			}
			else
				p.framebuffer = device->createFramebufferUnique(vk::FramebufferCreateInfo(vk::FramebufferCreateFlags(), *renderPass, view,
						extent.width, extent.height, 1));
			p.staging = device->createBufferUnique(vk::BufferCreateInfo(vk::BufferCreateFlags(), stagingSize, vk::BufferUsageFlagBits::eTransferSrc));
			const vk::MemoryRequirements req = device->getBufferMemoryRequirements(*p.staging);
			p.stagingMemory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(req.size,
					memoryType(req.memoryTypeBits, vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent)));
			device->bindBufferMemory(*p.staging, *p.stagingMemory, 0);
			p.mapped = (uint8_t *)device->mapMemory(*p.stagingMemory, 0, stagingSize);
		}
		if (const char *e = getenv("DSP_PRESENT_PRIVATE"); e != nullptr && !layered)
		{
			const bool linear = e[0] == '2';
			devImage = device->createImageUnique(vk::ImageCreateInfo(vk::ImageCreateFlags(), vk::ImageType::e2D, Panel::format(),
					vk::Extent3D(extent.width, extent.height, 1), 1, 1, vk::SampleCountFlagBits::e1,
					linear ? vk::ImageTiling::eLinear : vk::ImageTiling::eOptimal, vk::ImageUsageFlagBits::eColorAttachment));
			const vk::MemoryRequirements req = device->getImageMemoryRequirements(*devImage);
			devMemory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(req.size, memoryType(req.memoryTypeBits,
					vk::MemoryPropertyFlagBits::eDeviceLocal)));
			device->bindImageMemory(*devImage, *devMemory, 0);
			devView = device->createImageViewUnique(vk::ImageViewCreateInfo(vk::ImageViewCreateFlags(), *devImage, vk::ImageViewType::e2D,
					Panel::format(), vk::ComponentMapping(), vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1)));
			const vk::ImageView v = *devView;
			devFramebuffer = device->createFramebufferUnique(vk::FramebufferCreateInfo(vk::FramebufferCreateFlags(), *renderPass, v,
					extent.width, extent.height, 1));
			DS_LOG("video: (dev) the present into a %s image of its own, %llu bytes", linear ? "linear" : "optimal", (unsigned long long)req.size);
		}
		texturesMade = false;
		makeTextures(lastFormat);
		next = 0;
		isReady = true;
		return true;
	}
	catch (const std::exception& e)
	{
		error = std::string("Vulkan: ") + e.what();
		return false;
	}
}

// the pages' textures in the core's pixel format (made again if it changes)
void Video::makeTextures(Format format)
{
	if (texturesMade)
		device->waitIdle();
	const vk::Format vkFormat = format == Format::RGB565 ? vk::Format::eR5G6B5UnormPack16 : vk::Format::eB8G8R8A8Unorm;
	for (uint32_t i = 0; i < pageCount; i++)
	{
		Page& p = pages[i];
		p.textureView.reset();
		p.texture.reset();
		p.textureMemory.reset();
		p.texture = device->createImageUnique(vk::ImageCreateInfo(vk::ImageCreateFlags(), vk::ImageType::e2D, vkFormat,
				vk::Extent3D(TexWidth, TexHeight, 1), 1, 1, vk::SampleCountFlagBits::e1, vk::ImageTiling::eOptimal,
				vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eSampled));
		const vk::MemoryRequirements req = device->getImageMemoryRequirements(*p.texture);
		p.textureMemory = device->allocateMemoryUnique(vk::MemoryAllocateInfo(req.size,
				memoryType(req.memoryTypeBits, vk::MemoryPropertyFlagBits::eDeviceLocal)));
		device->bindImageMemory(*p.texture, *p.textureMemory, 0);
		p.textureView = device->createImageViewUnique(vk::ImageViewCreateInfo(vk::ImageViewCreateFlags(), *p.texture, vk::ImageViewType::e2D,
				vkFormat, vk::ComponentMapping(), vk::ImageSubresourceRange(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1)));
		p.textureReady = false;
		vk::DescriptorImageInfo imageInfo(*sampler, *p.textureView, vk::ImageLayout::eShaderReadOnlyOptimal);
		device->updateDescriptorSets(vk::WriteDescriptorSet(p.set, 0, 0, vk::DescriptorType::eCombinedImageSampler, imageInfo), nullptr);
	}
	textureFormat = format;
	texturesMade = true;
}

void Video::frame(const void *data, unsigned width, unsigned height, size_t pitch, Format format)
{
	if (!isReady || data == nullptr || width == 0 || height == 0)
		return;
	width = std::min(width, TexWidth);
	height = std::min(height, TexHeight);
	// kept, tightly packed: the menu's backdrop, a save state's picture, the frame again
	const size_t bpp = format == Format::RGB565 ? 2 : 4;
	const size_t row = width * bpp;
	last.resize(row * height);
	for (unsigned y = 0; y < height; y++)
		memcpy(last.data() + y * row, (const uint8_t *)data + y * pitch, row);
	lastWidth = width;
	lastHeight = height;
	lastFormat = format;
	draw(width, height, format, true);
}

void Video::again()
{
	if (isReady && !last.empty())
		draw(lastWidth, lastHeight, lastFormat, true);
}

/* one queue, two submitting threads (this one's and the GE worker's, nakagawa ge_gpu.c): each submission under this lock */
static std::mutex queueLock;
extern "C" void brick_queue_lock(void) { queueLock.lock(); }
extern "C" void brick_queue_unlock(void) { queueLock.unlock(); }

void Video::submitNow(const SubmitJob& job)
{
	const auto from = std::chrono::steady_clock::now();
	std::lock_guard<std::mutex> queued(queueLock);
	queue.submit(vk::SubmitInfo(nullptr, nullptr, vk::ArrayProxyNoTemporaries<const vk::CommandBuffer>(job.count, job.cmds)), job.fence);
	const double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
	if (took > 0.05)
		DS_LOG("video: a submission took %.0f ms", took * 1000.0);
	if (job.page >= 0)
		screen.queue((uint32_t)job.page, job.fence);
	else if (job.page == SUBMIT_GE)
		geSubmitted.fetch_add(1, std::memory_order_release);
	std::lock_guard<std::mutex> lock(submitMutex);
	submitting += took;
}

extern "C" void brick_affinity(int core);
void Video::submitLoop()
{
	brick_affinity(0);
	for (;;)
	{
		SubmitJob job;
		{
			std::unique_lock<std::mutex> lock(submitMutex);
			submitChanged.wait(lock, [this] { return submitStop || !submitJobs.empty(); });
			if (submitJobs.empty())
				return;
			job = submitJobs.front();
		}
		submitNow(job);
		{
			std::lock_guard<std::mutex> lock(submitMutex);
			submitJobs.pop_front();
		}
		submitChanged.notify_all();
	}
}

void Video::submit(const vk::CommandBuffer *cmds, uint32_t count, vk::Fence fence, int page)
{
	SubmitJob job = { { cmds[0], count > 1 ? cmds[1] : vk::CommandBuffer() }, count, fence, page };
	if (!asyncSubmit)
	{
		submitNow(job);
		return;
	}
	{
		std::lock_guard<std::mutex> lock(submitMutex);
		if (!submitThread.joinable())
		{
			submitStop = false;
			submitThread = std::thread([this] { submitLoop(); });
		}
		submitJobs.push_back(job);
	}
	submitChanged.notify_all();
}

void Video::waitPageDrawn(uint32_t page)
{
	submitDrain();
	screen.waitDrawn(page);
}

void Video::submitDrain()
{
	std::unique_lock<std::mutex> lock(submitMutex);
	submitChanged.wait(lock, [this] { return submitJobs.empty(); });
}

double Video::takeSubmitting()
{
	std::lock_guard<std::mutex> lock(submitMutex);
	const double s = submitting;
	submitting = 0;
	return s;
}

vk::Fence Video::frameImage(vk::ImageView view, uint32_t imageWidth, uint32_t imageHeight, uint32_t x, uint32_t y,
		uint32_t width, uint32_t height, vk::CommandBuffer before, vk::ImageLayout layout)
{
	if (!isReady)
		return nullptr;
	External e = { view, imageWidth, imageHeight, x, y };
	e.layout = layout;
	return draw(width, height, textureFormat, false, &e, before);
}

int Video::pageForFrame(uint32_t width, uint32_t height) const
{
	const vk::Extent2D extent = screen.extent();
	if (!isReady || layer != nullptr || width != extent.width || height != extent.height)
		return -1;
	return (int)next;
}

vk::Fence Video::framePage(vk::CommandBuffer before)
{
	if (!isReady)
		return nullptr;
	const vk::Extent2D extent = screen.extent();
	External e {};
	e.imageWidth = extent.width, e.imageHeight = extent.height, e.drawnThere = true;
	return draw(extent.width, extent.height, textureFormat, false, &e, before);
}

vk::Fence Video::draw(unsigned width, unsigned height, Format format, bool upload, const External *external,
		vk::CommandBuffer before)
{
	if (external == nullptr && format != textureFormat)
		makeTextures(format);
	const uint32_t i = next;
	next = (next + 1) % pageCount;
	lastPageGiven = i;
	Page& p = pages[i];
	const auto waitFrom = std::chrono::steady_clock::now();
	// the frames handed to the submit thread first (the panel counts only those queued to it)
	submitDrain();
	screen.waitWritable(i);
	screen.waitDrawn(i);
	waited += std::chrono::duration<double>(std::chrono::steady_clock::now() - waitFrom).count();
	if (p.timed)
	{
		uint64_t t[3];
		if (device->getQueryPoolResults(*timestamps, i * 3, 3, sizeof(t), t, sizeof(uint64_t), vk::QueryResultFlagBits::e64) ==
				vk::Result::eSuccess)
		{
			gpuLayer += (double)(t[1] - t[0]) * timestampPeriod * 1e-9;
			gpuPage += (double)(t[2] - t[1]) * timestampPeriod * 1e-9;
		}
		p.timed = false;
	}
	device->resetFences(*p.fence);

	const size_t bpp = format == Format::RGB565 ? 2 : 4;
	if (upload && external == nullptr)
		memcpy(p.mapped, last.data(), (size_t)width * height * bpp);

	vk::CommandBuffer cmd = *p.commands;
	cmd.begin(vk::CommandBufferBeginInfo(vk::CommandBufferUsageFlagBits::eOneTimeSubmit));
	const bool timed = timestamps && pagesSeen++ % TimedEvery == 0;
	if (timed)
	{
		cmd.resetQueryPool(*timestamps, i * 3, 3);
		// bottom of the pipe: after the work submitted before it (the module's commands), not while it runs
		cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timestamps, i * 3);
	}
	const vk::ImageSubresourceRange range(vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1);
	if (external != nullptr && external->drawnThere)
	{
		// (the module's pass has drawn the page: nothing but its writes out to memory, for the panel)
		const vk::MemoryBarrier written(vk::AccessFlagBits::eColorAttachmentWrite, vk::AccessFlagBits::eMemoryRead);
		cmd.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput, vk::PipelineStageFlagBits::eBottomOfPipe, vk::DependencyFlags(), written, nullptr, nullptr);
		if (timed)
		{
			cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timestamps, i * 3 + 1);
			cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timestamps, i * 3 + 2);
			p.timed = true;
		}
		cmd.end();
		if (before)
		{
			const vk::CommandBuffer both[2] = { before, cmd };
			submit(both, 2, *p.fence, (int)i);
		}
		else
			submit(&cmd, 1, *p.fence, (int)i);
		return *p.fence;
	}
	const auto toTransfer = [&](vk::Image image, bool ready) {
		vk::ImageMemoryBarrier b(ready ? vk::AccessFlagBits::eShaderRead : vk::AccessFlags(), vk::AccessFlagBits::eTransferWrite,
				ready ? vk::ImageLayout::eShaderReadOnlyOptimal : vk::ImageLayout::eUndefined, vk::ImageLayout::eTransferDstOptimal,
				VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, range);
		cmd.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTopOfPipe, vk::PipelineStageFlagBits::eTransfer,
				vk::DependencyFlags(), nullptr, nullptr, b);
	};
	const auto toShader = [&](vk::Image image) {
		vk::ImageMemoryBarrier b(vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eShaderRead, vk::ImageLayout::eTransferDstOptimal,
				vk::ImageLayout::eShaderReadOnlyOptimal, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, image, range);
		cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eFragmentShader, vk::DependencyFlags(),
				nullptr, nullptr, b);
	};
	vk::DescriptorSet set = p.set;
	FramePush fp = { { 0, 0 }, { (float)width / TexWidth, (float)height / TexHeight }, { 0, 0 },
			{ (width - 0.5f) / TexWidth, (height - 0.5f) / TexHeight } };
	if (external == nullptr)
	{
		toTransfer(*p.texture, p.textureReady);
		vk::BufferImageCopy copy(0, width, height, vk::ImageSubresourceLayers(vk::ImageAspectFlagBits::eColor, 0, 0, 1), { 0, 0, 0 }, { width, height, 1 });
		cmd.copyBufferToImage(*p.staging, *p.texture, vk::ImageLayout::eTransferDstOptimal, copy);
		toShader(*p.texture);
		p.textureReady = true;
	}
	else
	{
		if (p.externalView != (VkImageView)external->view || p.externalLayout != external->layout)
		{
			vk::DescriptorImageInfo info(*sampler, external->view, external->layout);
			device->updateDescriptorSets(vk::WriteDescriptorSet(p.externalSet, 0, 0, vk::DescriptorType::eCombinedImageSampler, info), nullptr);
			p.externalView = external->view;
			p.externalLayout = external->layout;
		}
		set = p.externalSet;
		const float iw = (float)external->imageWidth, ih = (float)external->imageHeight;
		fp = { { external->x / iw, external->y / ih }, { width / iw, height / ih }, { (external->x + 0.5f) / iw, (external->y + 0.5f) / ih },
				{ (external->x + width - 0.5f) / iw, (external->y + height - 0.5f) / ih } };
	}

	const vk::Extent2D extent = screen.extent();
	if (layer != nullptr)
		layer->prepare(cmd, i);
	if (timed)
		cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timestamps, i * 3 + 1);
	const vk::ClearValue clears[2] = { vk::ClearColorValue(), vk::ClearDepthStencilValue(1.f, 0) };
	static const bool dev_nopresent = getenv("DSP_NOPRESENT") != nullptr;   // (dev) the page not drawn: the present's GPU cost
	if (dev_nopresent && layer == nullptr && external != nullptr)
	{
		cmd.end();
		if (before)
		{
			const vk::CommandBuffer both[2] = { before, cmd };
			submit(both, 2, *p.fence, (int)i);
		}
		else
			submit(&cmd, 1, *p.fence, (int)i);
		return *p.fence;
	}
	cmd.beginRenderPass(vk::RenderPassBeginInfo(*renderPass, devFramebuffer && external != nullptr ? *devFramebuffer : *p.framebuffer,
			vk::Rect2D({ 0, 0 }, extent), layered ? 2u : 0u, clears),
			vk::SubpassContents::eInline);
	const bool whole = picture.extent.width == 0 || picture.extent.height == 0;
	const vk::Rect2D r = whole ? vk::Rect2D({ 0, 0 }, extent) : picture;
	// (a part of an image the picture's own size: pixel for pixel, each page pixel its texel, 2-3 ms of this GPU's on every frame
	// otherwise)
	const bool exact = external != nullptr && width == r.extent.width && height == r.extent.height &&
			external->x + width <= external->imageWidth && external->y + height <= external->imageHeight;
	cmd.bindPipeline(vk::PipelineBindPoint::eGraphics, exact ? *exactPipeline : *pipeline);
	{
		// (a picture smaller than the page: the rest black, not what the page's memory held, a page loaded as don't-care)
		if (!whole)
		{
			const vk::ClearAttachment black(vk::ImageAspectFlagBits::eColor, 0, vk::ClearColorValue(std::array<float, 4> { 0.f, 0.f, 0.f, 1.f }));
			cmd.clearAttachments(black, vk::ClearRect(vk::Rect2D({ 0, 0 }, extent), 0, 1));
		}
		cmd.setViewport(0, vk::Viewport((float)r.offset.x, (float)r.offset.y, (float)r.extent.width, (float)r.extent.height, 0.f, 1.f));
		cmd.setScissor(0, r);
		static const bool dev_tiny = getenv("DSP_PRESENT_TINY") != nullptr;   // (dev) one pixel drawn, the page still stored
		if (dev_tiny)
			cmd.setScissor(0, vk::Rect2D({ 0, 0 }, { 1, 1 }));
	}
	cmd.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, *pipelineLayout, 0, set, nullptr);
	if (exact)
	{
		// frame_exact.frag: the texel is the page pixel moved by uvMin (whole numbers: the part's corner less the picture's)
		FramePush ep = fp;
		ep.uvMin[0] = (float)external->x - (float)r.offset.x;
		ep.uvMin[1] = (float)external->y - (float)r.offset.y;
		cmd.pushConstants(*pipelineLayout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof(ep), &ep);
	}
	else
		cmd.pushConstants(*pipelineLayout, vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment, 0, sizeof(fp), &fp);
	cmd.draw(3, 1, 0, 0);
	if (layer != nullptr)
		layer->draw(cmd, i, set, { { fp.uvScale[0], fp.uvScale[1] }, { fp.uvMax[0], fp.uvMax[1] }, { fp.uvOffset[0], fp.uvOffset[1] },
				{ fp.uvMin[0], fp.uvMin[1] } });
	cmd.endRenderPass();
	if (timed)
	{
		cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timestamps, i * 3 + 2);
		p.timed = true;
	}
	cmd.end();
	if (before)
	{
		const vk::CommandBuffer both[2] = { before, cmd };
		submit(both, 2, *p.fence, (int)i);
	}
	else
		submit(&cmd, 1, *p.fence, (int)i);
	return *p.fence;
}

VideoLayer::Target Video::layerTarget() const
{
	return { physicalDevice, *device, *renderPass, *setLayout, screen.extent(), pageCount };
}

bool Video::lastFrame(std::vector<uint8_t>& rgb, int& width, int& height) const
{
	if (last.empty())
		return false;
	width = (int)lastWidth;
	height = (int)lastHeight;
	rgb.resize((size_t)width * height * 3);
	uint8_t *out = rgb.data();
	if (lastFormat == Format::RGB565)
	{
		const uint16_t *in = (const uint16_t *)last.data();
		for (size_t i = 0; i < (size_t)width * height; i++, out += 3)
		{
			const uint16_t v = in[i];
			out[0] = (uint8_t)(((v >> 11) & 31) * 255 / 31);
			out[1] = (uint8_t)(((v >> 5) & 63) * 255 / 63);
			out[2] = (uint8_t)((v & 31) * 255 / 31);
		}
	}
	else
	{
		const uint32_t *in = (const uint32_t *)last.data();
		for (size_t i = 0; i < (size_t)width * height; i++, out += 3)
		{
			out[0] = (uint8_t)(in[i] >> 16);
			out[1] = (uint8_t)(in[i] >> 8);
			out[2] = (uint8_t)in[i];
		}
	}
	return true;
}

void Video::term()
{
	if (!device)
		return;
	isReady = false;
	if (submitThread.joinable())
	{
		{
			std::lock_guard<std::mutex> lock(submitMutex);
			submitStop = true;
		}
		submitChanged.notify_all();
		submitThread.join();
	}
	screen.drain();
	device->waitIdle();
	screen.term();
	for (Page& p : pages)
	{
		if (p.mapped != nullptr)
			device->unmapMemory(*p.stagingMemory);
		p = Page();
	}
	timestamps.reset();
	commandPool.reset();
	descriptorPool.reset();
	sampler.reset();
	exactPipeline.reset();
	pipeline.reset();
	pipelineLayout.reset();
	setLayout.reset();
	renderPass.reset();
	device.reset();
	instance.reset();
}
