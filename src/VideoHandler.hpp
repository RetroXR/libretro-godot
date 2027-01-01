#pragma once

#include <godot_cpp/classes/image_texture.hpp>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
#include <SDL3/SDL_video.h>
#elif defined(__ANDROID__)
#include <EGL/egl.h>
#endif

#include <libretro.h>
#include "VideoGeometry.hpp"
#include "VideoViews.hpp"
#include "VulkanContext.hpp"
#include "VideoTransferStats.hpp"
#include "FrameLuma.hpp"
#include "GlReadback.hpp"
#include "SharedFrameRing.hpp"

#include <optional>
#include <godot_cpp/variant/dictionary.hpp>

namespace Xenu
{
class Wrapper;
// Held by pointer only, so <d3d11.h>/<d3d12.h> stay out of this header, along
// with the windows.h macros they drag in (one of which renames GetSystemDirectory).
class D3D11Context;
class D3D12Context;

class VideoHandler
{
  public:
    VideoHandler();
    ~VideoHandler();

    static void RefreshCallback(const void* data, uint32_t width, uint32_t height, size_t pitch);
    static uintptr_t HwRenderGetCurrentFramebuffer();
    static retro_proc_address_t HwRenderGetProcAddress(const char* sym);

    void Init();
    /// `keep_hw_context`: for a core that failed, which still holds objects in the context and may have a thread
    /// drawing with it.
    void DeInit(bool keep_hw_context = false);

    bool InitHwRenderContext(int32_t width, int32_t height);
    /// Replace an active hardware context for SET_SYSTEM_AV_INFO. The caller
    /// owns transaction rollback because it must stage the matching AV-info
    /// object before each context_reset callback.
    bool ReinitHwRenderContext(int32_t width, int32_t height);
    bool UsesHardwareRendering() const { return m_context_reset != nullptr; }
    /// The core's picture, for a display that SAMPLES it instead of being painted
    /// into. Null until the first frame has produced a texture.
    ///
    /// Main-thread only, and safe without a lock for that reason: CreateTexture and
    /// UpdateTexture both run on the main thread as queued ThreadCommands, so a
    /// reader on that thread cannot see a half-swapped texture. The identity changes
    /// whenever the core changes resolution — CreateTexture makes a NEW ImageTexture
    /// — so a caller must re-read it rather than cache it.
    ///
    /// With a shared frame ring (SharedFrameRing.hpp) this is the ring's
    /// Texture2DRD holding the newest frame: a different object from frame to
    /// frame, which callers already allow for by re-reading it.
    godot::Ref<godot::Texture2D> GetTexture() const;

    /// The same frame, CPU-side: the buffer the texture was uploaded FROM, so
    /// reading it costs no GPU readback and stalls no pipeline. Main-thread only
    /// for the same reason GetTexture() is.
    ///
    /// The emulation thread keeps writing into this Image, so anything that
    /// outlives the current frame — an encode, a worker task — must take a
    /// duplicate() rather than hold the reference.
    ///
    /// A frame shown through the shared ring has no CPU copy: this reads the
    /// ring's texture back (a GPU sync, so for the rare caller -- a savestate's
    /// thumbnail -- not a per-frame one).
    godot::Ref<godot::Image> GetImage() const;

    /// Main thread, once a frame: tells the shared ring how far Godot has drawn
    /// and frees retired ring images the GPU is done with.
    void MainTick();

    void SetImageFormat(godot::Image::Format format);
    void CreateTexture(int32_t width, int32_t height, godot::Image::Format image_format,
                       godot::PackedByteArray pixel_data, bool flip_y);
    void UpdateTexture(godot::PackedByteArray pixel_data, int32_t width, int32_t height, bool flip_y);

    // Cumulative CPU wall times for transfer stages. Readback wait/copy are
    // subsets of readback_total; texture_update measures the CPU API call, not
    // GPU upload completion. Snapshot fields may straddle an in-flight sample.
    void SetTransferProfiling(bool enabled) { m_transfer_stats.enabled.store(enabled, std::memory_order_relaxed); }
    godot::Dictionary GetTransferStats() const;

    /// Each emulated frame's mean brightness while armed (FrameLuma.hpp):
    /// R.O.B. reads the game's flashes from it. Software frames only.
    Xenu::FrameLumaRing& FrameLuma() { return m_frame_luma; }

    /// The picture's current shape, safe to read from any thread. The emulation
    /// thread writes it (SetGeometry, SetRotation, and each frame whose output
    /// size changed); the main thread reads a copy. DisplayAspect() turns it
    /// into the shape the picture is to be SEEN in.
    VideoGeometry GetGeometry() const;

    /// Bumped every time GetGeometry() would answer differently, so a screen can
    /// ask one integer per frame and only fetch the copy when it moved.
    uint32_t GetGeometrySerial() const { return m_geometry_serial.load(std::memory_order_acquire); }

    /// RETRO_ENVIRONMENT_SET_VIDEO_VIEWS / GET_VIDEO_VIEWS_STATUS. The map is
    /// kept beside the geometry (same mutex, same serial), so a screen that
    /// already watches the serial sees a new map too.
    bool SetVideoViews(const retro_video_views* views);
    bool GetVideoViewsStatus(unsigned* status) const;
    /// The views that fit the latest frame, or none: a frame some view does not
    /// fit, and a rotated frame (each view would rotate on its own), are shown
    /// whole.
    std::vector<VideoView> GetVideoViews() const;

    bool SetRotation(uint32_t rotation);
    bool GetOverscan(bool* overscan);
    bool GetCanDupe(bool* can_dupe);
    bool SetPixelFormat(const retro_pixel_format* pixel_format);
    bool SetGeometry(const retro_game_geometry* geometry);
    bool SetHwRender(retro_hw_render_callback* hw_render_callback);
    bool GetPreferredHwRender(retro_hw_context_type* hw_context_type) const;

    /// The core wants to create further contexts that share objects with ours —
    /// Dolphin's async shader compiler does, and refusing costs it the compiler
    /// worker thread entirely. Only answered for the GL context types, where a
    /// context is a legal share parent; a shared Vulkan context means something
    /// else and is not offered. Asked after SetHwRender, so the type is known.
    bool SetSharedContext() const;

    // For the debug snapshot, read on the emulation thread that writes them.
    retro_pixel_format GetPixelFormat() const { return m_pixel_format; }
    retro_hw_context_type GetHwContextType() const { return m_hw_context_type; }
    unsigned GetHwVersionMajor() const { return m_hw_version_major; }
    unsigned GetHwVersionMinor() const { return m_hw_version_minor; }
    bool GetSharedContextGranted() const { return m_shared_context_granted; }

    /// Invoke the core's context_destroy callback. Must run on the emulation
    /// thread before retro_unload_game (RetroArch's ordering), since Vulkan cores
    /// like paraLLEl-RDP free all their VkDevice objects only in this callback.
    void NotifyContextDestroy(bool preserve_callback = false);

    void SetNegotiationInterface(retro_hw_render_context_negotiation_interface_vulkan* iface)
    {
        m_negotiation_iface = iface;
    }

    retro_hw_render_interface_vulkan* GetVulkanInterface()
    {
        return m_vulkan_ctx ? m_vulkan_ctx->GetInterface() : nullptr;
    }

    /// Whether a hardware-rendered frame arrives bottom-up and has to be
    /// flipped for Godot. True only for GL, whose framebuffers are bottom-left
    /// origin; Vulkan and both D3D APIs are already top-down.
    ///
    /// This is only correct as long as the readback reads the framebuffer the
    /// frontend handed the core -- see the bind in RefreshCallback. A picture
    /// that comes out upside down on GL is that binding, not this rule.
    bool HwFrameNeedsFlip() const;

    /// The render interface for whichever hardware context this core got, as
    /// the opaque type RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE hands back.
    /// Every retro_hw_render_interface_* begins with type + version, so the
    /// core validates it before touching anything API-specific.
    const retro_hw_render_interface* GetHwRenderInterface() const;

    /// What GET_PREFERRED_HW_RENDER answers. Cores that support several APIs
    /// pick this one first, so it decides whether a core takes its Vulkan,
    /// D3D11 or D3D12 path.
    static void SetPreferredHwRender(retro_hw_context_type type);
    static retro_hw_context_type GetPreferredHwRenderType();

  private:
    VideoTransferStats m_transfer_stats;
    Xenu::FrameLumaRing m_frame_luma;
    bool m_frame_luma_hw_logged = false;
    // Emulation-thread only, like the GL context it reads from.
    GlReadback m_gl_readback;

    /// A GL core's frame is read through m_gl_readback (no Vulkan/D3D context).
    bool UsesGlReadback() const;

    // ---- Shared frame ring (SharedFrameRing.hpp) ----
    /// Emulation thread: the ring a frame of this size can be blitted into, or
    /// null (none yet, being built, or sharing unavailable). Requests a ring at
    /// this size from the main thread, imports a delivered one, and retires one
    /// that no longer fits.
    std::shared_ptr<SharedFrameRing> SharedRingForFrame(Wrapper* wrapper, uint32_t width, uint32_t height);
    /// Emulation thread: `slot` of `ring` holds a finished frame; show it.
    void ShowShared(Wrapper* wrapper, const std::shared_ptr<SharedFrameRing>& ring, int slot, uint32_t width,
                    uint32_t height);
    std::shared_ptr<SharedFrameRing> CurrentSharedRing();
    /// Emulation thread, D3D11/D3D12 (Windows): the producer owns the shared
    /// memory, so it makes the slots and Godot imports their NT handles. Makes,
    /// activates and retires the ring as SharedRingForFrame does for Vulkan/GL.
    void SharedRingForD3D(Wrapper* wrapper, uint32_t width, uint32_t height);
    /// Not switched off by XENU_NO_SHARED_FRAMES or XENU_SYNC_READBACK.
    bool SharedFramesWanted() const;
    /// Main thread: retire the ring of `generation` if it is still the current one.
    void RetireSharedRingOnMain(uint32_t generation);

    std::shared_ptr<SharedRingMailbox> m_mailbox = std::make_shared<SharedRingMailbox>();
    // Emulation thread only.
    uint32_t m_ring_requested = 0;
    uint32_t m_ring_req_w = 0;
    uint32_t m_ring_req_h = 0;
    bool m_ring_req_bgra = false;
    uint32_t m_ring_counter = 0;
    bool m_shared_disabled = false;
    bool m_shared_checked = false;
    uint32_t m_shared_frame_w = 0;
    uint32_t m_shared_frame_h = 0;
    // Main thread only: what GetTexture() shows.
    bool m_display_shared = false;
    std::shared_ptr<SharedFrameRing> m_display_ring;
    /// A refresh with no new frame (`deliver`: a dupe, show the copy still in
    /// flight; otherwise a muted rollback replay, drop it). Every hardware
    /// readback returns the frame before the one it copies, so there may be one.
    void FinishInFlightFrame(Wrapper* wrapper, bool deliver);
    /// Whether this thread has OUR GL context current, so GL objects may be freed.
    bool GlContextCurrent() const;
    // Size of the frame the emulation thread produced last. Emulation-thread
    // state: it decides there whether a frame needs a new texture or fits the
    // existing one. The main thread must not read it to size a queued frame:
    // by the time a queued frame executes, this has already moved on.
    uint32_t m_last_width = 0;
    uint32_t m_last_height = 0;
    godot::Image::Format m_image_format;
    godot::Ref<godot::Image> m_image = nullptr;
    godot::Ref<godot::ImageTexture> m_texture = nullptr;
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    SDL_Window* m_sdl_window = nullptr;
    SDL_GLContext m_sdl_gl_context = nullptr;
#elif defined(__ANDROID__)
    EGLDisplay m_egl_display = EGL_NO_DISPLAY;
    EGLContext m_egl_context = EGL_NO_CONTEXT;
    EGLSurface m_egl_surface = EGL_NO_SURFACE;
#endif

    std::unique_ptr<VulkanContext> m_vulkan_ctx;
#ifdef _WIN32
    std::unique_ptr<D3D11Context> m_d3d11_ctx;
    std::unique_ptr<D3D12Context> m_d3d12_ctx;
#endif
    retro_hw_render_context_negotiation_interface_vulkan* m_negotiation_iface = nullptr;

    uint32_t m_rotation = 0;
    retro_hw_context_reset_t m_context_reset = nullptr;
    // Libretro specifies 0RGB1555 until a core explicitly negotiates another
    // format. Cores are not required to call SET_PIXEL_FORMAT.
    retro_pixel_format m_pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
    retro_hw_context_reset_t m_context_destroy = nullptr;
    retro_hw_context_type m_hw_context_type = RETRO_HW_CONTEXT_NONE;
    unsigned m_hw_version_major = 0;
    unsigned m_hw_version_minor = 0;
    /// SetSharedContext is const (the env call reads no state) but the answer
    /// is worth reporting, so the flag it leaves is mutable.
    mutable bool m_shared_context_granted = false;
    bool m_context_active = false;

    // Last geometry seen by SetGeometry, so a core that re-reports the SAME
    // geometry (azahar does this on some inputs) doesn't spam an identical log.
    unsigned m_last_geom_w = 0;
    unsigned m_last_geom_h = 0;
    float m_last_geom_aspect = 0.0f;

    // Guarded by its own mutex: the writer is the emulation thread, the reader
    // the main thread, and the struct is several fields wide.
    mutable std::mutex m_geometry_mutex;
    VideoGeometry m_geometry;
    std::vector<VideoView> m_views;
    mutable bool m_logged_rotated_views = false;
    std::atomic<uint32_t> m_geometry_serial{0};

    /// Apply `edit` to the geometry and bump the serial if it changed anything.
    template <typename Edit> void EditGeometry(Edit&& edit);

    void QueueFrame(Wrapper* wrapper, godot::PackedByteArray pixel_data, uint32_t width, uint32_t height, bool flip_y);
    void DestroyHwRenderContext();
};

template <typename Edit> void VideoHandler::EditGeometry(Edit&& edit)
{
    std::lock_guard<std::mutex> lock(m_geometry_mutex);
    const VideoGeometry before = m_geometry;
    edit(m_geometry);
    const VideoGeometry& g = m_geometry;
    if (g.base_width != before.base_width || g.base_height != before.base_height ||
        g.core_aspect != before.core_aspect || g.rotation != before.rotation || g.frame_width != before.frame_width ||
        g.frame_height != before.frame_height)
    {
        m_geometry_serial.fetch_add(1, std::memory_order_release);
    }
}

}
