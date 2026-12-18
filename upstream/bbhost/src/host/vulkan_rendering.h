#pragma once

#include <vulkan/vulkan.h>
#include <cstdint>

namespace gpu {
// Dynamic-rendering commands are core in 1.3 and KHR entry points in 1.2.
extern PFN_vkCmdBeginRendering cmd_begin_rendering;
extern PFN_vkCmdEndRendering cmd_end_rendering;
extern std::uint32_t rendering_api_version;
}
