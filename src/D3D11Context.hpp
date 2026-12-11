#pragma once

#ifdef _WIN32

#include <libretro.h>
#include <libretro_d3d11.h>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>
#include <memory>

#include "SharedFrameRing.hpp"

namespace Xenu
{
struct VideoTransferStats;


/// Owns the D3D11 device handed to a RETRO_HW_CONTEXT_D3D11 core.
///
/// The D3D11 render interface has no set_texture callback: a core signals its
/// finished frame by binding it as pixel-shader resource slot 0 on the context
/// we gave it and then calling video_refresh with RETRO_HW_FRAME_BUFFER_VALID.
/// So the readback reads back whatever sits in that slot, which is the same
/// contract RetroArch's d3d11 driver implements.
class D3D11Context
{
public:
    /// `adapter_luid`: create the device on that GPU (Godot's, so frames can be
    /// shared with it); null for the system default.
    bool Init(const uint8_t* adapter_luid = nullptr);
    void Destroy();

    /// Copy the core's current frame into a staging texture and return the
    /// PREVIOUS refresh's copy as RGBA8 (ReadbackMode.hpp: one frame late, so
    /// the emulation thread no longer waits for the GPU to finish this frame;
    /// XENU_SYNC_READBACK=1 returns this one). True with `out`/`out_w`/`out_h`
    /// set when there is a frame to show. Runs on the emulation thread, which
    /// is the thread that owns the immediate context.
    ///
    /// With shared slots active (CreateSharedSlots + ActivateRing) and a frame of
    /// their size in an R8G8B8A8 format, the frame is copied on the GPU into a
    /// free ring slot instead and comes back as `out_slot` >= 0 (no host copy).
    bool ReadbackToPixels(uint32_t width, uint32_t height, godot::PackedByteArray& out,
                          uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats, int& out_slot);
    /// A duplicated refresh: the copy still waiting to be shown, if any.
    bool TakePending(godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                     VideoTransferStats* stats, int& out_slot);
    /// A rollback replay: drop the copy waiting to be shown.
    void Discard();

    // ---- Shared frame ring: this device owns the memory (SharedFrameRing) ----
    /// Create one shareable texture per ring slot and an NT handle for each,
    /// for Godot to import. The handles are the caller's to close.
    bool CreateSharedSlots(uint32_t width, uint32_t height, bool bgra,
                           std::array<void*, SharedFrameRing::kSlots>& handles);
    /// The last frame's format family: -1 none seen yet, 0 R8G8B8A8, 1
    /// B8G8R8A8, 2 one a ring cannot take unchanged (host path).
    int FrameFamily() const { return m_frame_family; }
    bool RingBgra() const { return m_shared_bgra; }
    /// Godot imported them as `ring`: copy frames into its slots from now on.
    void ActivateRing(const std::shared_ptr<SharedFrameRing>& ring, uint32_t generation);
    /// Stop using the ring and release the textures (copies into them first finish).
    void ReleaseRing();
    uint32_t RingGeneration() const { return m_ring_generation; }
    uint32_t RingWidth() const { return m_shared_width; }
    uint32_t RingHeight() const { return m_shared_height; }

    retro_hw_render_interface_d3d11* GetInterface()
    {
        return m_initialized ? &m_interface : nullptr;
    }

private:
    /// Two staging textures: a refresh copies into one and reads the other.
    struct Slot
    {
        ID3D11Texture2D* staging    = nullptr;
        uint32_t         tex_width  = 0;
        uint32_t         tex_height = 0;
        DXGI_FORMAT      format     = DXGI_FORMAT_UNKNOWN;
        /// Copied into, not yet shown, and the frame size it was copied for.
        bool             has_pixels = false;
        uint32_t         width      = 0;
        uint32_t         height     = 0;
        /// >= 0: the copy went into that shared-ring slot (`done` says when).
        int              ring_slot  = -1;
        ID3D11Query*     done       = nullptr;
    };

    bool EnsureStaging(Slot& slot, uint32_t width, uint32_t height, DXGI_FORMAT format);
    void DestroyStaging();
    bool CopyOut(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                 VideoTransferStats* stats, int& out_slot);
    /// Wait (bounded) for `query`; false if the GPU did not get there.
    bool WaitQuery(ID3D11Query* query);
    void DropSlot(Slot& slot);

    bool m_initialized = false;

    ID3D11Device*        m_device  = nullptr;
    ID3D11DeviceContext* m_context = nullptr;

    // CPU-readable copy targets, resized on demand.
    std::array<Slot, 2> m_slots{};
    uint32_t m_next = 0;
    bool m_sync_readback = false;

    void* m_d3dcompiler = nullptr;   // HMODULE for d3dcompiler_47.dll

    std::array<ID3D11Texture2D*, SharedFrameRing::kSlots> m_shared{};
    uint32_t m_shared_width = 0;
    uint32_t m_shared_height = 0;
    std::shared_ptr<SharedFrameRing> m_ring_ref;
    uint32_t m_ring_generation = 0;
    bool m_warned_ring_format = false;
    bool m_shared_bgra = false;
    int  m_frame_family = -1;

    // A core that never binds a frame, or binds one in a format we cannot
    // convert, would otherwise log once per frame forever.
    bool m_warned_no_texture = false;
    bool m_warned_format     = false;

    retro_hw_render_interface_d3d11 m_interface{};
};

} // namespace Xenu

#endif // _WIN32
