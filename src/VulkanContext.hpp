#pragma once

#include <vulkan/vulkan.h>
#include <libretro_vulkan.h>
#include "SharedFrameRing.hpp"
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

namespace Xenu
{

struct VideoTransferStats;

class VulkanContext
{
public:
    /// `frame_w`/`frame_h` are the frame size the core declared. They matter
    /// because a core that needs a surface (Dolphin) builds its swapchain to fit
    /// it and presents a frame of that size, so the surface has to be the size we
    /// intend to read back rather than an arbitrary one. See the window creation
    /// in Init().
    ~VulkanContext();

    bool Init(retro_hw_render_context_negotiation_interface_vulkan* negotiation,
              int32_t frame_w, int32_t frame_h);
    /// Safe to call at any point, including on a half-built context after Init()
    /// returned false: it tears down whatever exists rather than gating on
    /// success, because a failed Init still leaves an instance, a surface and a
    /// platform window behind.
    void Destroy();

    void SetImage(const retro_vulkan_image* image, uint32_t num_semaphores,
                  const VkSemaphore* semaphores, uint32_t src_queue_family);
    /// Consume the synchronization associated with one video_refresh call when
    /// there is no image to read back (frame duping, muted replay, or a dropped
    /// frame). This still submits core-provided command buffers, waits the
    /// set_image semaphores once, returns queue-family ownership, and signals
    /// the semaphore requested by set_signal_semaphore.
    ///
    /// The copy of the frame BEFORE may still be waiting to be shown: with
    /// `deliver` it is returned (true, `out`/`out_w`/`out_h` set), so a duped
    /// frame shows the latest picture; without (a rollback replay) it is dropped.
    bool CompleteFrameWithoutReadback(bool deliver, godot::PackedByteArray& out,
                                      uint32_t& out_w, uint32_t& out_h,
                                      VideoTransferStats* stats, int& out_slot);
    /// Queue the copy of this refresh's image and return the PREVIOUS refresh's
    /// copy, which has had a whole emulated frame to finish: the emulation thread
    /// no longer waits for the GPU to complete the frame it just drew. One frame
    /// of display latency is the price; XENU_SYNC_READBACK=1 returns this frame
    /// instead (ReadbackMode.hpp). True with `out`/`out_w`/`out_h` set when a
    /// frame is ready; false when there is none (the first refresh, no image
    /// published, a format we cannot convert, a timed-out submit) and the
    /// caller keeps its last texture.
    ///
    /// With a shared ring imported (ImportRing) and a frame of its size in a
    /// format it can take, the image is copied on the GPU into a free ring slot
    /// instead, and the frame comes back as that slot (`out_slot` >= 0, `out`
    /// untouched): no host memory at all. Otherwise `out_slot` is -1.
    [[nodiscard]] bool ReadbackToPixels(uint32_t width, uint32_t height, godot::PackedByteArray& out,
                                        uint32_t& out_w, uint32_t& out_h,
                                        VideoTransferStats* stats, int& out_slot);

    /// The device was created with what importing Godot's frame images needs.
    bool CanImportFrames() const { return m_can_import_frames; }
    /// Import the ring's images (takes the descriptors in `offer`; closed on
    /// failure). Emulation thread.
    bool ImportRing(const std::shared_ptr<SharedFrameRing>& ring, SharedFrameRing::Offer& offer);
    /// Drop the imported ring once nothing in flight writes it.
    void ReleaseRing();
    uint32_t RingGeneration() const { return m_ring_generation; }
    uint32_t RingWidth() const { return m_ring_width; }
    uint32_t RingHeight() const { return m_ring_height; }

    retro_hw_render_interface_vulkan* GetInterface()
    {
        return m_initialized ? &m_interface : nullptr;
    }

    // Static callback trampolines for retro_hw_render_interface_vulkan
    static void     s_SetImage(void* handle, const retro_vulkan_image* image,
                               uint32_t n_sems, const VkSemaphore* sems, uint32_t src_family);
    static uint32_t s_GetSyncIndex(void* handle);
    static uint32_t s_GetSyncIndexMask(void* handle);
    static void     s_SetCommandBuffers(void* handle, uint32_t num_cmd, const VkCommandBuffer* cmd);
    static void     s_WaitSyncIndex(void* handle);
    static void     s_LockQueue(void* handle);
    static void     s_UnlockQueue(void* handle);
    static void     s_SetSignalSemaphore(void* handle, VkSemaphore semaphore);

private:
    struct FrameWork
    {
        std::vector<VkSemaphore>     wait_semaphores;
        std::vector<VkCommandBuffer> command_buffers;
        VkSemaphore                 signal_semaphore = VK_NULL_HANDLE;
        bool                        newly_published  = false;
        /// The core registered a NULL image for this frame - it is asking for a
        /// blanked field, not failing to publish one. See ReadbackToPixels.
        bool                        image_retracted  = false;
    };

    /// One per sync index. A refresh records and submits into the slot of the
    /// current index, then reads back the OTHER slot (the previous refresh) and
    /// moves the index on. So by the time a core runs a frame at index i, the
    /// work the frontend last submitted at i has been waited for: RetroArch's
    /// guarantee (it waits in acquire before retro_run), which cores that never
    /// call wait_sync_index rely on.
    struct Slot
    {
        VkCommandBuffer cmd          = VK_NULL_HANDLE;
        /// Created signalled: wait_sync_index waits on it before anything was
        /// ever submitted, and an unsignalled fence would hang that wait.
        VkFence         fence        = VK_NULL_HANDLE;
        /// A submit with `fence` is in flight; cmd, fence and staging buffer
        /// must not be reused until WaitSlotLocked says it has finished.
        bool            pending      = false;
        VkBuffer        staging_buf  = VK_NULL_HANDLE;
        VkDeviceMemory  staging_mem  = VK_NULL_HANDLE;
        VkDeviceSize    staging_size = 0;
        /// The submit copied a frame into the staging buffer, not yet shown.
        bool            has_pixels   = false;
        uint32_t        width        = 0;
        uint32_t        height       = 0;
        VkFormat        format       = VK_FORMAT_UNDEFINED;
        /// >= 0: the submit copied into that shared-ring slot, not the staging buffer.
        int             ring_slot    = -1;
    };
    static constexpr uint32_t kSlotCount = 2;

    bool CreateStagingBuffer(Slot& slot, VkDeviceSize size);
    void DestroyStagingBuffer(Slot& slot);
    /// Requires m_fence_mutex. Read `slot`'s staging buffer into `out`
    /// (converting to RGBA8) once its submit has finished.
    bool CopyOutLocked(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w,
                       uint32_t& out_h, VideoTransferStats* stats, int& out_slot);
    /// A slot's frame will never be shown: give its ring slot back, if any.
    void DropPixelsLocked(Slot& slot);
    /// Requires m_fence_mutex. After this refresh's submit into `current`: hand
    /// over the frame to show (the other slot's, or `current`'s own when
    /// readbacks are synchronous, or none without `deliver`), make sure the
    /// other slot's work has finished, and advance the sync index.
    bool FinishRefreshLocked(Slot& current, bool deliver, godot::PackedByteArray& out,
                             uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats, int& out_slot);
    bool FindMemoryType(uint32_t type_filter, VkMemoryPropertyFlags properties,
                        uint32_t& memory_type);

    FrameWork TakeFrameWork(VkImage& image, VkFormat& format,
                            VkImageLayout& layout,
                            VkImageSubresourceRange& range,
                            uint32_t& src_queue_family);
    bool SubmitFrameCompletionLocked(FrameWork&& work, VkImage image,
                                     VkImageLayout layout,
                                     const VkImageSubresourceRange& range,
                                     uint32_t src_queue_family,
                                     Slot& slot, bool detached = false);

    /// Requires m_fence_mutex held. True when no submit is outstanding on `slot`,
    /// so its fence, command buffer and staging buffer are safe to reuse.
    /// False means one is STILL RUNNING and the caller must leave all three
    /// alone; `slot.pending` stays set so the next attempt waits again rather
    /// than resetting objects the GPU is reading. Also reaps the detached
    /// recovery fences.
    [[nodiscard]] bool WaitSlotLocked(Slot& slot);

    /// Ask the driver what actually killed the device, via VK_EXT_device_fault.
    /// A bare VK_ERROR_DEVICE_LOST says only "something died"; this returns the
    /// driver's own description plus the addresses or instruction pointers that
    /// were live at the fault. Safe to call when the extension is absent: it
    /// resolves vkGetDeviceFaultInfoEXT and says so if that comes back null.
    void DumpDeviceFault();
    /// The device is lost for good, so the same fault would otherwise be printed
    /// on every dropped frame.
    bool m_fault_reported = false;

    bool m_initialized = false;

    VkInstance       m_instance     = VK_NULL_HANDLE;
    VkPhysicalDevice m_gpu          = VK_NULL_HANDLE;
    VkDevice         m_device       = VK_NULL_HANDLE;
    VkQueue          m_queue        = VK_NULL_HANDLE;
    uint32_t         m_queue_family = 0;
    VkCommandPool    m_cmd_pool     = VK_NULL_HANDLE;
    std::array<Slot, kSlotCount> m_slots{};
    /// What get_sync_index answers. Moves on at the end of every video_refresh;
    /// read by the core from any thread.
    std::atomic<uint32_t> m_sync_index{0};
    /// XENU_SYNC_READBACK, read at Init.
    bool m_sync_readback = false;

    // ---- Shared frame ring (SharedFrameRing.hpp) ----
    bool m_can_import_frames = false;
    struct RingImage
    {
        VkImage        image  = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
    };
    std::array<RingImage, SharedFrameRing::kSlots> m_ring_images{};
    /// Held so a slot can be given back (Abandon) whatever the caller passes.
    std::shared_ptr<SharedFrameRing> m_ring_ref;
    uint32_t m_ring_generation = 0;
    uint32_t m_ring_width      = 0;
    uint32_t m_ring_height     = 0;
    int64_t  m_warned_ring_format = -1;
    /// Fences for timeout-recovery submissions. Those submissions cannot use
    /// a slot's fence because it still belongs to the timed-out readback.
    std::vector<VkFence> m_completion_fences;

    // Guards every m_fence reset/submit/wait as one unit. Resetting a fence
    // while another thread sits in vkWaitForFences on it is undefined, and
    // Adreno drops the wakeup, so the waiter never returns.
    // Lock order is m_fence_mutex -> m_queue_mutex, never the reverse.
    std::mutex m_fence_mutex;

    // Guards the current image state below. Both SetImage and ReadbackToPixels
    // normally run on the emulation thread (ReadbackToPixels is called from
    // inside video_refresh), but libretro_vulkan.h explicitly allows a core to
    // build and submit command buffers from any thread, and Dolphin does spawn
    // its own, so these are genuinely shared.
    // Leaf lock: never acquire another mutex while holding it, or it deadlocks
    // against SetImage's queue submit. Order is m_fence_mutex -> m_state_mutex
    // -> m_queue_mutex.
    std::mutex m_state_mutex;

    // Current image state (populated by SetImage)
    VkImage                 m_current_vk_image         = VK_NULL_HANDLE;
    VkFormat                m_current_format           = VK_FORMAT_UNDEFINED;
    VkImageLayout           m_current_layout           = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageSubresourceRange m_current_subresource_range{};
    /// The queue family that owns the image, per set_image. Anything other than
    /// this context's own family or VK_QUEUE_FAMILY_IGNORED means the core
    /// released ownership to us and ReadbackToPixels owes it a matching acquire
    /// and a release back (libretro_vulkan.h: "the frontend will always release
    /// ownership back to src_queue_family").
    uint32_t                m_src_queue_family         = VK_QUEUE_FAMILY_IGNORED;
    std::vector<VkSemaphore>     m_wait_semaphores;
    std::vector<VkCommandBuffer> m_pending_command_buffers;
    bool                         m_new_image_pending = false;
    /// Set by SetImage(nullptr), cleared when a real image arrives. A PS2 whose
    /// PCRTC has nothing to merge blanks the field this way (LRPS2's
    /// GSDeviceVK::PresentRect), so it is ordinary traffic rather than a fault.
    bool                         m_image_retracted   = false;
    VkSemaphore             m_signal_semaphore         = VK_NULL_HANDLE;

    VkSurfaceKHR m_surface = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT m_debug_messenger = VK_NULL_HANDLE;

    /// The frame size the core declared, which is also the size of the surface we
    /// make for it on the platforms that build one. See Init().
    ///
    /// NOT inside the _WIN32 block below, even though only Windows sizes a window
    /// with it: Init() and ReadbackToPixels are compiled for every platform, so a
    /// member they touch has to exist for every platform.
    int32_t m_frame_w = 640;
    int32_t m_frame_h = 480;
    /// The format already reported as unconvertible, so the warning fires once
    /// per format rather than once per frame. Signed because VK_FORMAT_UNDEFINED
    /// is 0 and would otherwise read as "already warned".
    mutable int64_t m_warned_format = -1;
    bool m_logged_src_queue_family    = false;
    /// A refresh with no image the core never retracted is a protocol error, and
    /// worth exactly one line rather than one per frame.
    bool m_logged_no_image            = false;
#ifdef _WIN32
    void* m_hidden_hwnd = nullptr;
#endif
#ifdef __ANDROID__
    void* m_mediandk       = nullptr;  // libmediandk.so handle
    void* m_android_reader = nullptr;  // AImageReader* backing m_surface
#endif
#ifdef __APPLE__
    void* m_metal_layer = nullptr;  // retained CAMetalLayer backing m_surface
#endif

    std::mutex m_queue_mutex;

    retro_hw_render_context_negotiation_interface_vulkan* m_negotiation = nullptr;
    /// Set once we have actually called one of the negotiation create entry
    /// points, which is the condition libretro_vulkan.h attaches to
    /// destroy_device: it must run even when creation failed, but must not run
    /// for a core we never asked to create anything.
    bool m_negotiation_engaged = false;
    retro_hw_render_interface_vulkan m_interface{};
};

} // namespace Xenu
