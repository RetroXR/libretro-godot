#pragma once

#ifdef _WIN32

#include <libretro.h>
#include <libretro_d3d11.h>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <array>
#include <cstdint>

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
    bool Init();
    void Destroy();

    /// Copy the core's current frame into a staging texture and return the
    /// PREVIOUS refresh's copy as RGBA8 (ReadbackMode.hpp: one frame late, so
    /// the emulation thread no longer waits for the GPU to finish this frame;
    /// XENU_SYNC_READBACK=1 returns this one). True with `out`/`out_w`/`out_h`
    /// set when there is a frame to show. Runs on the emulation thread, which
    /// is the thread that owns the immediate context.
    bool ReadbackToPixels(uint32_t width, uint32_t height, godot::PackedByteArray& out,
                          uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats);
    /// A duplicated refresh: the copy still waiting to be shown, if any.
    bool TakePending(godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                     VideoTransferStats* stats);
    /// A rollback replay: drop the copy waiting to be shown.
    void Discard();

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
    };

    bool EnsureStaging(Slot& slot, uint32_t width, uint32_t height, DXGI_FORMAT format);
    void DestroyStaging();
    bool CopyOut(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                 VideoTransferStats* stats);

    bool m_initialized = false;

    ID3D11Device*        m_device  = nullptr;
    ID3D11DeviceContext* m_context = nullptr;

    // CPU-readable copy targets, resized on demand.
    std::array<Slot, 2> m_slots{};
    uint32_t m_next = 0;
    bool m_sync_readback = false;

    void* m_d3dcompiler = nullptr;   // HMODULE for d3dcompiler_47.dll

    // A core that never binds a frame, or binds one in a format we cannot
    // convert, would otherwise log once per frame forever.
    bool m_warned_no_texture = false;
    bool m_warned_format     = false;

    retro_hw_render_interface_d3d11 m_interface{};
};

} // namespace Xenu

#endif // _WIN32
