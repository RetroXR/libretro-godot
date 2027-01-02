#include "SharedFrameRing.hpp"

#include "Debug.hpp"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/project_settings.hpp>
#include <godot_cpp/classes/rd_texture_format.hpp>
#include <godot_cpp/classes/rd_texture_view.hpp>
#include <godot_cpp/classes/rendering_device.hpp>
#include <godot_cpp/classes/rendering_server.hpp>
#include <godot_cpp/variant/callable_method_pointer.hpp>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#if !defined(__APPLE__)
#if defined(_WIN32)
#define VK_USE_PLATFORM_WIN32_KHR 1
#include <windows.h>
#endif
#include <vulkan/vulkan.h>
#endif

#include <chrono>
#include <condition_variable>
#include <cstring>

using namespace godot;

namespace Xenu
{
#if !defined(__APPLE__)
namespace
{
struct GodotVk
{
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR get_memory_fd = nullptr;
#if defined(_WIN32)
    PFN_vkGetMemoryWin32HandlePropertiesKHR get_win32_props = nullptr;
#endif
    bool luid_valid = false;
    uint8_t luid[8] = {};
};

// Godot's device is created once and outlives every machine, so it is looked up
// once. Main thread only.
bool g_probed = false;
bool g_supported = false;
std::string g_why;
GodotVk g_vk;

/// Frames Godot may still have in flight after the one that last drew a slot,
/// plus one for the frame being recorded when it was replaced.
uint64_t FramesInFlightMargin()
{
    int64_t queue = 2;
    if (ProjectSettings* ps = ProjectSettings::get_singleton())
    {
        const Variant v = ps->get_setting("rendering/rendering_device/vsync/frame_queue_size", 2);
        if (v.get_type() == Variant::INT)
        {
            queue = static_cast<int64_t>(v);
        }
    }
    return static_cast<uint64_t>(queue < 1 ? 1 : queue) + 2;
}

struct Dead
{
    VkDevice device;
    VkImage image;
    VkDeviceMemory memory;
    uint64_t free_at;
};
std::mutex g_dead_mutex;
std::vector<Dead> g_dead;

std::mutex g_rt_mutex;
std::vector<std::function<void()>> g_rt_queue;

void DrainRenderThreadQueue()
{
    std::vector<std::function<void()>> work;
    {
        std::lock_guard<std::mutex> lock(g_rt_mutex);
        work.swap(g_rt_queue);
    }
    for (auto& fn : work)
    {
        fn();
    }
}

} // namespace

bool SharedFrameRing::Supported(std::string& why)
{
    if (g_probed)
    {
        why = g_why;
        return g_supported;
    }
    g_probed = true;

    RenderingServer* rs = RenderingServer::get_singleton();
    RenderingDevice* rd = rs ? rs->get_rendering_device() : nullptr;
    if (!rd)
    {
        g_why = "no RenderingDevice (the Compatibility renderer)";
    }
    else
    {
        g_vk.instance = reinterpret_cast<VkInstance>(
            rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_TOPMOST_OBJECT, RID(), 0));
        g_vk.gpu = reinterpret_cast<VkPhysicalDevice>(
            rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_PHYSICAL_DEVICE, RID(), 0));
        g_vk.device = reinterpret_cast<VkDevice>(
            rd->get_driver_resource(RenderingDevice::DRIVER_RESOURCE_LOGICAL_DEVICE, RID(), 0));
        // Only the device and its GPU are used; the instance is logged.
        if (!g_vk.device || !g_vk.gpu)
        {
            g_why = std::string("Godot's RenderingDevice gave no Vulkan ") +
                    (!g_vk.device ? "device" : "physical device") + " (instance " +
                    (g_vk.instance ? "present" : "absent") + ")";
        }
        else
        {
            // Resolves only when the extension was enabled on Godot's device.
            g_vk.get_memory_fd =
                reinterpret_cast<PFN_vkGetMemoryFdKHR>(vkGetDeviceProcAddr(g_vk.device, "vkGetMemoryFdKHR"));

            VkPhysicalDeviceIDProperties id_props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
            VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            props2.pNext = &id_props;
            vkGetPhysicalDeviceProperties2(g_vk.gpu, &props2);
            g_vk.luid_valid = id_props.deviceLUIDValid == VK_TRUE;
            std::memcpy(g_vk.luid, id_props.deviceLUID, sizeof(g_vk.luid));
#if defined(_WIN32)
            // Windows imports producers' NT handles (BuildFromHandles); the fd
            // export path does not exist there.
            g_vk.get_win32_props = reinterpret_cast<PFN_vkGetMemoryWin32HandlePropertiesKHR>(
                vkGetDeviceProcAddr(g_vk.device, "vkGetMemoryWin32HandlePropertiesKHR"));
            if (!g_vk.get_win32_props)
            {
                g_why = "Godot's Vulkan device has no VK_KHR_external_memory_win32 (an engine without RetroXR's patch)";
            }
#else
            if (!g_vk.get_memory_fd)
            {
                g_why = "Godot's Vulkan device has no VK_KHR_external_memory_fd";
            }
#endif
        }
    }
    g_supported = g_why.empty();
    Log(g_supported ? std::string("[SharedFrames] Godot's Vulkan device can share frames")
                    : "[SharedFrames] frames go through host memory: " + g_why);
    why = g_why;
    return g_supported;
}

SharedFrameRing::~SharedFrameRing()
{
    if (m_built)
    {
        Retire();
    }
}

bool SharedFrameRing::Build(uint32_t width, uint32_t height, uint32_t generation, Offer& offer)
{
    std::string why;
    if (!Supported(why) || width == 0 || height == 0)
    {
        return false;
    }
    if (!g_vk.get_memory_fd)
    {
        Log("[SharedFrames] this device cannot export descriptors (Windows imports the producer's handles instead)");
        return false;
    }
    RenderingDevice* rd = RenderingServer::get_singleton()->get_rendering_device();

    m_generation = generation;
    m_width = width;
    m_height = height;
    offer = Offer{};
    offer.generation = generation;
    offer.width = width;
    offer.height = height;

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(g_vk.gpu, &mem_props);

    for (int i = 0; i < kSlots; ++i)
    {
        GodotSlot& slot = m_slots[i];

        // UNORM and its sRGB twin: Godot samples a colour texture through an
        // sRGB view (TextureStorage::texture_rd_initialize), which a Vulkan image
        // allows only when created MUTABLE with both formats listed. The producer
        // must create its import with exactly this description.
        const VkFormat formats[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
        VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        list.viewFormatCount = 2;
        list.pViewFormats = formats;
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.pNext = &list;
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &external;
        ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = VK_FORMAT_R8G8B8A8_UNORM;
        ici.extent = {width, height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(g_vk.device, &ici, nullptr, &image) != VK_SUCCESS)
        {
            LogError("[SharedFrames] vkCreateImage failed");
            DestroySlots();
            return false;
        }

        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(g_vk.device, image, &req);
        uint32_t type = UINT32_MAX;
        for (uint32_t t = 0; t < mem_props.memoryTypeCount; ++t)
        {
            if ((req.memoryTypeBits & (1u << t)) &&
                (mem_props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            {
                type = t;
                break;
            }
        }
        if (type == UINT32_MAX)
        {
            LogError("[SharedFrames] no device-local memory type for the frame image");
            vkDestroyImage(g_vk.device, image, nullptr);
            DestroySlots();
            return false;
        }

        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = image;
        VkExportMemoryAllocateInfo export_info{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
        export_info.pNext = &dedicated;
        export_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &export_info;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type;

        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (vkAllocateMemory(g_vk.device, &mai, nullptr, &memory) != VK_SUCCESS ||
            vkBindImageMemory(g_vk.device, image, memory, 0) != VK_SUCCESS)
        {
            LogError("[SharedFrames] could not allocate exportable memory for the frame image");
            if (memory)
            {
                vkFreeMemory(g_vk.device, memory, nullptr);
            }
            vkDestroyImage(g_vk.device, image, nullptr);
            DestroySlots();
            return false;
        }
        slot.image = reinterpret_cast<uint64_t>(image);
        slot.memory = reinterpret_cast<uint64_t>(memory);

        VkMemoryGetFdInfoKHR get_fd{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
        get_fd.memory = memory;
        get_fd.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        int fd = -1;
        if (g_vk.get_memory_fd(g_vk.device, &get_fd, &fd) != VK_SUCCESS || fd < 0)
        {
            LogError("[SharedFrames] vkGetMemoryFdKHR failed");
            DestroySlots();
            return false;
        }
        offer.slots[i].fd = fd;
        offer.slots[i].alloc_size = req.size;

        slot.rd_texture = rd->texture_create_from_extension(
            RenderingDevice::TEXTURE_TYPE_2D, RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM,
            RenderingDevice::TEXTURE_SAMPLES_1,
            RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT, slot.image,
            width, height, 1, 1);
        if (!slot.rd_texture.is_valid())
        {
            LogError("[SharedFrames] texture_create_from_extension failed");
            DestroySlots();
            return false;
        }
        slot.texture.instantiate();
        slot.texture->set_texture_rd_rid(slot.rd_texture);
    }

    m_frames.Reset();
    m_built = true;
    Log("[SharedFrames] ring " + std::to_string(generation) + ": " + std::to_string(kSlots) + " slots of " +
        std::to_string(width) + "x" + std::to_string(height) + " on Godot's device");
    return true;
}

void SharedFrameRing::Show(int slot)
{
    if (slot < 0 || slot >= kSlots || !m_built)
    {
        return;
    }
    m_frames.Show(slot, FramesInFlightMargin());
}

Ref<Texture2D> SharedFrameRing::Texture(int slot) const
{
    if (slot < 0 || slot >= kSlots || !m_built)
    {
        return Ref<Texture2D>();
    }
    return m_slots[slot].texture;
}

bool SharedFrameRing::BuildFromHandles(uint32_t width, uint32_t height, uint32_t generation, HandleKind kind,
                                       const std::array<void*, kSlots>& handles, bool bgra)
{
#if defined(_WIN32)
    std::string why;
    if (!Supported(why) || width == 0 || height == 0)
    {
        return false;
    }
    RenderingDevice* rd = RenderingServer::get_singleton()->get_rendering_device();
    m_generation = generation;
    m_width = width;
    m_height = height;
    m_bgra = bgra;
    const VkFormat unorm = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
    const VkFormat srgb = bgra ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_R8G8B8A8_SRGB;
    const VkExternalMemoryHandleTypeFlagBits type = kind == HandleKind::D3D12Resource
                                                        ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT
                                                        : VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(g_vk.gpu, &mem_props);
    for (int i = 0; i < kSlots; ++i)
    {
        GodotSlot& slot = m_slots[i];
        // The producer made a TYPELESS texture of this family; Godot views it
        // as UNORM and sRGB, as the images Build makes.
        const VkFormat formats[2] = {unorm, srgb};
        VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
        list.viewFormatCount = 2;
        list.pViewFormats = formats;
        VkExternalMemoryImageCreateInfo external{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
        external.pNext = &list;
        external.handleTypes = type;
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.pNext = &external;
        ici.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = unorm;
        ici.extent = {width, height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(g_vk.device, &ici, nullptr, &image) != VK_SUCCESS)
        {
            LogError("[SharedFrames] vkCreateImage for an imported slot failed");
            DestroySlots();
            return false;
        }
        slot.image = reinterpret_cast<uint64_t>(image);

        VkMemoryWin32HandlePropertiesKHR handle_props{VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
        if (g_vk.get_win32_props(g_vk.device, type, handles[i], &handle_props) != VK_SUCCESS)
        {
            LogError("[SharedFrames] vkGetMemoryWin32HandlePropertiesKHR refused slot " + std::to_string(i));
            DestroySlots();
            return false;
        }
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(g_vk.device, image, &req);
        uint32_t type_index = UINT32_MAX;
        const uint32_t bits = req.memoryTypeBits & handle_props.memoryTypeBits;
        for (uint32_t t = 0; t < mem_props.memoryTypeCount; ++t)
        {
            if ((bits & (1u << t)) && (mem_props.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
            {
                type_index = t;
                break;
            }
        }
        if (type_index == UINT32_MAX)
        {
            for (uint32_t t = 0; t < mem_props.memoryTypeCount; ++t)
            {
                if (bits & (1u << t))
                {
                    type_index = t;
                    break;
                }
            }
        }
        if (type_index == UINT32_MAX)
        {
            LogError("[SharedFrames] no memory type can import slot " + std::to_string(i));
            DestroySlots();
            return false;
        }
        VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
        dedicated.image = image;
        VkImportMemoryWin32HandleInfoKHR import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
        import.pNext = &dedicated;
        import.handleType = type;
        import.handle = handles[i];
        VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.pNext = &import;
        mai.allocationSize = req.size;
        mai.memoryTypeIndex = type_index;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        if (vkAllocateMemory(g_vk.device, &mai, nullptr, &memory) != VK_SUCCESS ||
            vkBindImageMemory(g_vk.device, image, memory, 0) != VK_SUCCESS)
        {
            LogError("[SharedFrames] importing slot " + std::to_string(i) + " failed");
            if (memory)
            {
                vkFreeMemory(g_vk.device, memory, nullptr);
            }
            DestroySlots();
            return false;
        }
        slot.memory = reinterpret_cast<uint64_t>(memory);

        slot.rd_texture = rd->texture_create_from_extension(
            RenderingDevice::TEXTURE_TYPE_2D,
            bgra ? RenderingDevice::DATA_FORMAT_B8G8R8A8_UNORM : RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM,
            RenderingDevice::TEXTURE_SAMPLES_1,
            RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT, slot.image,
            width, height, 1, 1);
        if (!slot.rd_texture.is_valid())
        {
            LogError("[SharedFrames] texture_create_from_extension failed");
            DestroySlots();
            return false;
        }
        slot.texture.instantiate();
        slot.texture->set_texture_rd_rid(slot.rd_texture);
    }
    m_frames.Reset();
    m_built = true;
    Log("[SharedFrames] ring " + std::to_string(generation) + ": " + std::to_string(kSlots) + " " +
        (kind == HandleKind::D3D12Resource ? "D3D12 resources" : "D3D11 textures") + (bgra ? " (BGRA)" : "") + " of " +
        std::to_string(width) + "x" + std::to_string(height) + " imported into Godot's device");
    return true;
#else
    (void)width;
    (void)height;
    (void)generation;
    (void)kind;
    (void)handles;
    return false;
#endif
}

bool SharedFrameRing::GodotLuid(uint8_t out[8], uint32_t timeout_ms)
{
    struct State
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        bool valid = false;
        uint8_t luid[8] = {};
    };
    auto state = std::make_shared<State>();
    OnRenderThread(
        [state]()
        {
            std::string why;
            const bool ok = Supported(why) && g_vk.luid_valid;
            std::lock_guard<std::mutex> lock(state->mutex);
            state->valid = ok;
            std::memcpy(state->luid, g_vk.luid, sizeof(state->luid));
            state->done = true;
            state->cv.notify_all();
        });
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&]() { return state->done; }))
    {
        LogWarning("[SharedFrames] Godot's GPU not known within " + std::to_string(timeout_ms) + " ms");
        return false;
    }
    if (state->valid)
    {
        std::memcpy(out, state->luid, 8);
    }
    return state->valid;
}

Ref<Image> SharedFrameRing::ReadBack(int slot) const
{
    if (slot < 0 || slot >= kSlots || !m_built || !m_slots[slot].rd_texture.is_valid())
    {
        return Ref<Image>();
    }

    // On the render thread, through call_on_render_thread, then waited for. (On a
    // Quest is_on_render_thread() answers false on the main thread, measured: it
    // renders on a thread of its own, so asking first refused every readback.)
    // The shared state keeps the queued work safe whatever happens to this call.
    struct State
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
        Ref<Image> image;
    };
    auto state = std::make_shared<State>();
    const RID src = m_slots[slot].rd_texture;
    const uint32_t width = m_width, height = m_height;
    const bool bgra = m_bgra;
    OnRenderThread(
        [state, src, width, height, slot, bgra]()
        {
            // Marked done however this ends, so the caller never waits out its timeout.
            struct Done
            {
                State* s;
                ~Done()
                {
                    std::lock_guard<std::mutex> lock(s->mutex);
                    s->done = true;
                    s->cv.notify_all();
                }
            } done{state.get()};
            RenderingServer* rs = RenderingServer::get_singleton();
            RenderingDevice* rd = rs ? rs->get_rendering_device() : nullptr;
            if (!rd)
            {
                return;
            }
            Ref<RDTextureFormat> tf;
            tf.instantiate();
            tf->set_format(bgra ? RenderingDevice::DATA_FORMAT_B8G8R8A8_UNORM
                                : RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM);
            tf->set_width(width);
            tf->set_height(height);
            tf->set_usage_bits(RenderingDevice::TEXTURE_USAGE_CAN_COPY_TO_BIT |
                               RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT |
                               RenderingDevice::TEXTURE_USAGE_SAMPLING_BIT);
            Ref<RDTextureView> view;
            view.instantiate();
            const RID copy = rd->texture_create(tf, view);
            if (!copy.is_valid())
            {
                LogWarning("[SharedFrames] readback: texture_create failed");
                return;
            }
            const Error copied =
                rd->texture_copy(src, copy, Vector3(), Vector3(), Vector3(width, height, 1), 0, 0, 0, 0);
            PackedByteArray data = rd->texture_get_data(copy, 0);
            rd->free_rid(copy);
            if (bgra)
            {
                uint8_t* p = data.ptrw();
                for (int64_t i = 0; i + 3 < data.size(); i += 4)
                {
                    std::swap(p[i], p[i + 2]);
                }
            }
            uint64_t sum = 0;
            for (int64_t i = 0; i < data.size(); i += 97)
            {
                sum += data[i];
            }
            Log("[SharedFrames] readback of slot " + std::to_string(slot) + ": copy " +
                std::to_string(static_cast<int>(copied)) + ", " + std::to_string(data.size()) + " bytes, sample sum " +
                std::to_string(sum));
            if (copied == OK && data.size() >= static_cast<int64_t>(width) * height * 4)
            {
                Ref<Image> image = Image::create_from_data(static_cast<int32_t>(width), static_cast<int32_t>(height),
                                                           false, Image::FORMAT_RGBA8, data);
                std::lock_guard<std::mutex> lock(state->mutex);
                state->image = image;
            }
        });
    // Queued (a Quest's render thread is its own too, measured): get the queue
    // moving, then wait for THIS readback's own signal. force_sync() alone is
    // not a wait there: it flushes on the calling thread, and returned at once
    // while the render thread was mid-flush (LittleBigPlanet, measured: the
    // readback finished 1 ms after the caller had given up). A savestate's
    // thumbnail is worth one stall; nothing per-frame comes through here.
    if (RenderingServer* rs = RenderingServer::get_singleton())
    {
        rs->force_sync();
    }
    std::unique_lock<std::mutex> lock(state->mutex);
    if (!state->cv.wait_for(lock, std::chrono::milliseconds(1000), [&]() { return state->done; }))
    {
        LogWarning("[SharedFrames] readback did not finish within 1 s: no picture this time");
        return Ref<Image>();
    }
    return state->image;
}

int SharedFrameRing::AcquireFree()
{
    const int slot = m_frames.Acquire();
    LogRefusals();
    return slot;
}

/// Every 10 s, if one picture in twenty or more had no slot. A core that runs faster than the display is meant to
/// lose some, so the line gives its rate too.
void SharedFrameRing::LogRefusals()
{
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - m_refusals_from).count();
    if (seconds < 10.0)
    {
        return;
    }
    const uint64_t asked = Asked() - m_refusals_asked;
    const uint64_t refused = Refused() - m_refusals_refused;
    if (m_refusals_from.time_since_epoch().count() != 0 && refused * 20 >= asked && refused > 0)
    {
        LogWarning("[SharedFrames] ring " + std::to_string(m_generation) + ": " + std::to_string(refused) + " of " +
                   std::to_string(asked) + " pictures never shown in " + std::to_string(static_cast<int>(seconds)) +
                   " s, none of " + std::to_string(kSlots) + " slots free (the core drew " +
                   std::to_string(static_cast<int>(static_cast<double>(asked) / seconds + 0.5)) + " a second)");
    }
    m_refusals_from = now;
    m_refusals_asked = Asked();
    m_refusals_refused = Refused();
}

void SharedFrameRing::Abandon(int slot)
{
    m_frames.Abandon(slot);
}

void SharedFrameRing::DestroySlots()
{
    const uint64_t free_at = m_frames.FramesDrawn() + FramesInFlightMargin() + 1;
    std::lock_guard<std::mutex> lock(g_dead_mutex);
    for (GodotSlot& slot : m_slots)
    {
        // Detach first: a material still holding the Texture2DRD then samples
        // Godot's default texture, not a freed one ("not a valid texture").
        if (slot.texture.is_valid())
        {
            slot.texture->set_texture_rd_rid(RID());
        }
        slot.texture.unref();
        if (slot.rd_texture.is_valid())
        {
            const RID rid = slot.rd_texture; // Godot defers the free past its frames
            OnRenderThread(
                [rid]()
                {
                    RenderingServer* rs = RenderingServer::get_singleton();
                    if (RenderingDevice* rd = rs ? rs->get_rendering_device() : nullptr)
                    {
                        rd->free_rid(rid);
                    }
                });
        }
        if (slot.image || slot.memory)
        {
            g_dead.push_back({g_vk.device, reinterpret_cast<VkImage>(slot.image),
                              reinterpret_cast<VkDeviceMemory>(slot.memory), free_at});
        }
        slot = GodotSlot{};
    }
    m_built = false;
}

void SharedFrameRing::Retire()
{
    if (!m_built)
    {
        return;
    }
    Log("[SharedFrames] ring " + std::to_string(m_generation) + " retired");
    DestroySlots();
}

void SharedFrameRing::OnRenderThread(std::function<void()> fn)
{
    RenderingServer* rs = RenderingServer::get_singleton();
    if (!rs || !fn)
    {
        return;
    }
    if (rs->is_on_render_thread())
    {
        fn();
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_rt_mutex);
        g_rt_queue.push_back(std::move(fn));
    }
    rs->call_on_render_thread(callable_mp_static(&DrainRenderThreadQueue));
}

void SharedFrameRing::Reap(uint64_t frames_drawn)
{
    std::lock_guard<std::mutex> lock(g_dead_mutex);
    for (auto it = g_dead.begin(); it != g_dead.end();)
    {
        if (frames_drawn < it->free_at)
        {
            ++it;
            continue;
        }
        if (it->image)
        {
            vkDestroyImage(it->device, it->image, nullptr);
        }
        if (it->memory)
        {
            vkFreeMemory(it->device, it->memory, nullptr);
        }
        it = g_dead.erase(it);
    }
}

#else // __APPLE__: no Vulkan loader linked, frames go through host memory.

bool SharedFrameRing::Supported(std::string& why)
{
    why = "not built for this platform";
    return false;
}
SharedFrameRing::~SharedFrameRing() = default;
bool SharedFrameRing::Build(uint32_t, uint32_t, uint32_t, Offer&)
{
    return false;
}
void SharedFrameRing::Show(int) {}
godot::Ref<godot::Texture2D> SharedFrameRing::Texture(int) const
{
    return godot::Ref<godot::Texture2D>();
}
godot::Ref<godot::Image> SharedFrameRing::ReadBack(int) const
{
    return godot::Ref<godot::Image>();
}
bool SharedFrameRing::BuildFromHandles(uint32_t, uint32_t, uint32_t, HandleKind, const std::array<void*, kSlots>&, bool)
{
    return false;
}
bool SharedFrameRing::GodotLuid(uint8_t[8], uint32_t)
{
    return false;
}
int SharedFrameRing::AcquireFree()
{
    return -1;
}
void SharedFrameRing::Abandon(int) {}
void SharedFrameRing::DestroySlots() {}
void SharedFrameRing::Retire() {}
void SharedFrameRing::Reap(uint64_t) {}
void SharedFrameRing::OnRenderThread(std::function<void()>) {}

#endif
} // namespace Xenu
