#pragma once

#ifdef _WIN32

#include <libretro.h>
#include <libretro_d3d12.h>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>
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
    bool Init();
    void Destroy();

    void SetTexture(ID3D12Resource* texture, DXGI_FORMAT format);
    /// Queue the copy of the core's current frame and return the PREVIOUS
    /// refresh's copy as RGBA8 (ReadbackMode.hpp: one frame late, so the
    /// emulation thread no longer waits for the GPU to finish this frame;
    /// XENU_SYNC_READBACK=1 returns this one). True with `out`/`out_w`/`out_h`
    /// set when there is a frame to show.
    bool ReadbackToPixels(uint32_t width, uint32_t height, godot::PackedByteArray& out,
                          uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats);
    /// A duplicated refresh: the copy still waiting to be shown, if any.
    bool TakePending(godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                     VideoTransferStats* stats);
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
    };

    bool EnsureReadbackBuffer(Slot& slot, uint64_t bytes);
    /// False if the GPU has not reached `value` within the timeout (logged).
    bool WaitFence(uint64_t value);
    bool CopyOut(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                 VideoTransferStats* stats);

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
