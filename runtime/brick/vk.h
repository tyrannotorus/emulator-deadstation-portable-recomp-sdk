// Vulkan through vulkan.hpp, its functions loaded at run time from the driver (video.cpp holds the dispatcher's storage): the
// Brick's libvulkan.so.1, or the driver Deadstation Portable names. No prototypes: the GE renderer's functions of those names
// are pointers (vk_fns.h).
#pragma once
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#include <vulkan/vulkan.hpp>
