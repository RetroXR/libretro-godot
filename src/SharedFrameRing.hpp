#pragma once

#include <godot_cpp/classes/texture2d.hpp>
#include <godot_cpp/classes/texture2drd.hpp>
#include <godot_cpp/variant/rid.hpp>

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace Xenu
{
/// Textures the core's GPU writes the frame into and Godot samples directly:
/// no copy into host memory, no conversion, no upload (performance.md, "What is
/// left of the frame's trip").
///
/// The images live on GODOT's Vulkan device, allocated here with memory that can
/// be exported as an opaque file descriptor (VK_KHR_external_memory_fd, which
/// Godot enables when the device offers it). The producer imports each slot's
/// memory into its own API -- the core's Vulkan device, or GL through
/// GL_EXT_memory_object_fd -- and blits every frame into a free slot. Each slot
/// is wrapped once as a Texture2DRD, and GetTexture() hands out the slot holding
/// the newest frame (callers already re-read it every frame).
///
/// Threads: Build/Show/Retire on the MAIN thread (they touch the RenderingDevice);
/// AcquireFree/MarkPosted on the EMULATION thread. A slot the main thread has shown
/// stays busy until Godot has drawn enough frames after replacing it that the GPU
/// cannot still be sampling it (kFramesInFlightMargin).
class SharedFrameRing
{
public:
    static constexpr int kSlots = 4;

    struct SlotExport
    {
        int      fd         = -1;  ///< owned by whoever receives the offer
        uint64_t alloc_size = 0;
    };
    struct Offer
    {
        uint32_t generation = 0;
        uint32_t width      = 0;
        uint32_t height     = 0;
        std::array<SlotExport, kSlots> slots{};
    };

    ~SharedFrameRing();

    /// Main thread. Whether this process can share frames with Godot at all
    /// (a Vulkan RenderingDevice whose device has external_memory_fd). Asked once;
    /// `why` says what is missing.
    static bool Supported(std::string& why);

    /// Main thread. Allocate the slots at `width` x `height`, wrap them for Godot
    /// and export one descriptor per slot into `offer`.
    bool Build(uint32_t width, uint32_t height, uint32_t generation, Offer& offer);

    /// The other direction, for producers that must own the memory (Windows:
    /// D3D11/D3D12 share a texture only as an NT handle THEY create, which
    /// Vulkan can import but not make). Render thread. Imports one handle per
    /// slot into Godot's device (VK_KHR_external_memory_win32, RetroXR's
    /// engine requests it) and wraps each as before. The handles stay the
    /// caller's to close.
    enum class HandleKind { D3D11Texture, D3D12Resource };
    /// `bgra`: the producer's textures are B8G8R8A8 (a core that draws in BGRA,
    /// flycast's D3D11 for one), which Godot samples natively.
    bool BuildFromHandles(uint32_t width, uint32_t height, uint32_t generation, HandleKind kind,
                          const std::array<void*, kSlots>& handles, bool bgra = false);

    /// Godot's GPU, as a Windows adapter LUID, for a D3D producer to create its
    /// device on the same GPU (sharing works only there). Asks the render
    /// thread and waits for it (at most `timeout_ms`); false when unknown.
    static bool GodotLuid(uint8_t out[8], uint32_t timeout_ms = 2000);

    /// Main thread. `slot` holds a finished frame: it becomes what GetTexture()
    /// shows, and the slot it replaces starts its countdown to being free.
    void Show(int slot);
    godot::Ref<godot::Texture2D> Texture(int slot) const;
    /// Render thread. `slot`'s picture on the CPU, for the rare caller (a
    /// savestate thumbnail). Copied on the GPU into a texture of Godot's own
    /// first: reading the imported image back directly (Texture2DRD::get_image)
    /// returns its memory in the wrong layout, diagonal stripes, measured.
    godot::Ref<godot::Image> ReadBack(int slot) const;
    int Shown() const { return m_shown; }

    /// Main thread, once a frame: what the emulation thread compares slots against.
    void Tick(uint64_t frames_drawn) { m_frames_drawn.store(frames_drawn, std::memory_order_release); }

    /// Emulation thread. A slot nothing is reading and nothing will read, marked
    /// busy before it is returned; -1 when every slot is still in use (the caller
    /// then skips publishing this frame: the screen cannot show it anyway).
    int AcquireFree();
    /// Emulation thread: give back a slot it acquired and never posted.
    void Abandon(int slot);

    /// Main thread. Hand the Godot-side objects to the deferred free list; they
    /// are destroyed once the GPU is done with them.
    void Retire();

    uint32_t Generation() const { return m_generation; }
    uint32_t Width() const { return m_width; }
    uint32_t Height() const { return m_height; }

    /// Main thread: destroy retired slots the GPU can no longer be using.
    static void Reap(uint64_t frames_drawn);

    /// Run `fn` on Godot's render thread: at once when this IS it (a Quest renders
    /// on the main thread), queued otherwise (desktop's separate render thread).
    /// Every RenderingDevice call here must go through it, or the device refuses.
    static void OnRenderThread(std::function<void()> fn);

private:
    struct GodotSlot
    {
        uint64_t image  = 0;  ///< VkImage on Godot's device
        uint64_t memory = 0;  ///< VkDeviceMemory
        godot::RID rd_texture;
        godot::Ref<godot::Texture2DRD> texture;
    };

    void DestroySlots();

    uint32_t m_generation = 0;
    uint32_t m_width      = 0;
    uint32_t m_height     = 0;
    bool     m_bgra       = false;
    std::array<GodotSlot, kSlots> m_slots{};
    int m_shown = -1;
    bool m_built = false;

    static constexpr uint64_t kBusy = ~0ull;
    /// Godot frame number from which a slot is free; kBusy while posted or shown.
    std::array<std::atomic<uint64_t>, kSlots> m_free_from{};
    std::atomic<uint64_t> m_frames_drawn{0};
};
/// What the emulation thread and Godot's threads exchange about a ring, held by
/// shared_ptr so work queued to the render thread never outlives it.
struct SharedRingMailbox
{
    std::mutex mutex;
    /// The current ring: set on the render thread, cleared on the main thread.
    std::shared_ptr<SharedFrameRing> ring;
    /// The answer to the last build request, taken by the emulation thread.
    std::optional<SharedFrameRing::Offer> offer;
    bool offer_failed = false;
};
} // namespace Xenu
