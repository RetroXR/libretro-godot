#include "VulkanContext.hpp"

#include "Debug.hpp"

#ifdef __APPLE__

namespace Xenu
{

VulkanContext::~VulkanContext() = default;

bool VulkanContext::Init(retro_hw_render_context_negotiation_interface_vulkan*,
                         int32_t, int32_t)
{
    LogWarning("Vulkan hardware rendering is unavailable on macOS; using software rendering");
    return false;
}

void VulkanContext::Destroy()
{
    m_initialized = false;
}

void VulkanContext::SetImage(const retro_vulkan_image*, uint32_t,
                             const VkSemaphore*, uint32_t)
{
}

bool VulkanContext::CompleteFrameWithoutReadback(bool, godot::PackedByteArray&,
                                                 uint32_t&, uint32_t&, VideoTransferStats*, int& out_slot)
{
    out_slot = -1;
    return false;
}

bool VulkanContext::ReadbackToPixels(uint32_t, uint32_t, godot::PackedByteArray&,
                                     uint32_t&, uint32_t&, VideoTransferStats*, int& out_slot)
{
    out_slot = -1;
    return false;
}

bool VulkanContext::ImportRing(const std::shared_ptr<SharedFrameRing>&, SharedFrameRing::Offer&)
{
    return false;
}

void VulkanContext::ReleaseRing() {}

} // namespace Xenu

#endif // __APPLE__
