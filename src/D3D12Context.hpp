#pragma once

#ifdef _WIN32

#include <libretro.h>
#include <libretro_d3d12.h>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>
#include <memory>

#include "SharedFrameRing.hpp"
#include <mutex>

namespace Xenu
{
struct VideoTransferStats;


/// Owns the D3D12 device handed to a RETRO_HW_CONTEXT_D3D12 core.
///
/// Unlike D3D11, this interface is explicit: the core transitions its frame to
/// `required_state` and calls set_texture with the resource before video_refresh.
/// We ask for COPY_SOURCE so the readback needs no barrier of its own; putting
/// a barrier on a resource the core owns would desync its state tracking.
class D3D12Context
{
public:
    /// `adapter_luid`: create the device on that GPU (Godot's, so frames can be
    /// shared with it); null for the system default.
    bool Init(const uint8_t* adapter_luid = nullptr);
    void Destroy();

    void SetTexture(ID3D12Resource* texture, DXGI_FORMAT format);
    /// Queue the copy of the core's current frame and return the PREVIOUS
    /// refresh's copy as RGBA8 (ReadbackMode.hpp: one frame late, so the
    /// emulation thread no longer waits for the GPU to finish this frame;
    /// XENU_SYNC_READBACK=1 returns this one). True with `out`/`out_w`/`out_h`
    /// set when there is a frame to show.
    ///
    /// With shared slots active (CreateSharedSlots + ActivateRing) and a frame of
    /// their size in an R8G8B8A8 format, the frame is copied on the GPU into a
    /// free ring slot instead and comes back as `out_slot` >= 0 (no host copy).
    bool ReadbackToPixels(uint32_t width, uint32_t height, godot::PackedByteArray& out,
                          uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats, int& out_slot);
    /// A duplicated refresh: the copy still waiting to be shown, if any.
    bool TakePending(godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                     VideoTransferStats* stats, int& out_slot);

    // ---- Shared frame ring: this device owns the memory (SharedFrameRing) ----
    bool CreateSharedSlots(uint32_t width, uint32_t height, bool bgra,
                           std::array<void*, SharedFrameRing::kSlots>& handles);
    /// The last frame's format family: -1 none seen yet, 0 R8G8B8A8, 1
    /// B8G8R8A8, 2 one a ring cannot take unchanged (host path).
    int FrameFamily() const { return m_frame_family; }
    bool RingBgra() const { return m_shared_bgra; }
    void ActivateRing(const std::shared_ptr<SharedFrameRing>& ring, uint32_t generation);
    void ReleaseRing();
    uint32_t RingGeneration() const { return m_ring_generation; }
    uint32_t RingWidth() const { return m_shared_width; }
    uint32_t RingHeight() const { return m_shared_height; }
    /// A rollback replay: drop the copy waiting to be shown.
    void Discard();

    retro_hw_render_interface_d3d12* GetInterface()
    {
        return m_initialized ? &m_interface : nullptr;
    }

    static void s_SetTexture(void* handle, ID3D12Resource* texture, DXGI_FORMAT format);

private:
    /// A refresh records into one slot's allocator and buffer and reads the
    /// other's; each remembers the fence value its copy signals.
    struct Slot
    {
        ID3D12CommandAllocator* alloc         = nullptr;
        ID3D12Resource*         readback      = nullptr;
        uint64_t                readback_size = 0;
        uint64_t                fence_value   = 0;
        /// Copied into, not yet shown, with what it takes to read it.
        bool                    has_pixels    = false;
        uint32_t                width         = 0;
        uint32_t                height        = 0;
        uint32_t                tex_width     = 0;
        uint32_t                num_rows      = 0;
        DXGI_FORMAT             format        = DXGI_FORMAT_UNKNOWN;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
        uint64_t                total_bytes   = 0;
        /// >= 0: the copy went into that shared-ring slot.
        int                     ring_slot     = -1;
    };

    bool EnsureReadbackBuffer(Slot& slot, uint64_t bytes);
    /// False if the GPU has not reached `value` within the timeout (logged).
    bool WaitFence(uint64_t value);
    bool CopyOut(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                 VideoTransferStats* stats, int& out_slot);
    void DropSlot(Slot& slot);

    std::array<ID3D12Resource*, SharedFrameRing::kSlots> m_shared{};
    uint32_t m_shared_width = 0;
    uint32_t m_shared_height = 0;
    std::shared_ptr<SharedFrameRing> m_ring_ref;
    uint32_t m_ring_generation = 0;
    bool m_warned_ring_format = false;
    bool m_shared_bgra = false;
    int  m_frame_family = -1;

    bool m_initialized = false;

    ID3D12Device*              m_device = nullptr;
    ID3D12CommandQueue*        m_queue  = nullptr;
    ID3D12GraphicsCommandList* m_list   = nullptr;
    std::array<Slot, 2>        m_slots{};
    uint32_t                   m_next   = 0;
    bool                       m_sync_readback = false;

    ID3D12Fence* m_fence       = nullptr;
    uint64_t     m_fence_value = 0;
    void*        m_fence_event = nullptr;


    // set_texture runs on the emulation thread and so does the readback, but
    // the core is free to call it from a render thread of its own.
    std::mutex      m_state_mutex;
    ID3D12Resource* m_current_texture = nullptr;
    DXGI_FORMAT     m_current_format  = DXGI_FORMAT_UNKNOWN;

    bool m_warned_no_texture = false;
    bool m_warned_format     = false;

    void* m_d3dcompiler = nullptr;   // HMODULE for d3dcompiler_47.dll

    retro_hw_render_interface_d3d12 m_interface{};
};

} // namespace Xenu

#endif // _WIN32
