#pragma once

#include <array>
#include <cstdint>

#include <godot_cpp/variant/packed_byte_array.hpp>

#include "VideoTransferStats.hpp"

namespace Xenu
{
/// Reads a GL core's frame back for Godot WITHOUT stalling the emulation thread.
///
/// A plain glReadPixels into client memory makes the driver finish every command
/// of the frame before it returns. On a tiler (the Quest's Adreno) that is the
/// whole frame's GPU work, waited for on the emulation thread, every frame: CPU
/// and GPU take turns instead of overlapping. Here each refresh queues the read
/// into a pixel buffer object behind a fence and hands back the PREVIOUS frame's
/// buffer, which has had a whole emulated frame to land. One frame of display
/// latency is the price.
///
/// Every call runs on the emulation thread with the core's context current.
/// Falls back to the synchronous read when the context cannot do it (GLES2, a
/// desktop GL without buffer mapping or sync objects) or when the process has
/// XENU_SYNC_READBACK=1 set (ReadbackMode.hpp), the control leg of a measurement.
/// GL names are kept as plain integers/pointers so no GL header leaks out.
class GlReadback
{
public:
    /// Read this refresh's frame. Returns true with `out`, `out_w`, `out_h` set
    /// when a frame is ready to show (in async mode, the one before this);
    /// false when there is nothing to show yet, and the caller keeps its last.
    bool Read(uint32_t width, uint32_t height, bool gles2_context, godot::PackedByteArray& out,
              uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats);

    /// A duplicated refresh (NULL data) shows the last frame: hand over the one
    /// still in flight, if any, so the picture is not left a frame behind.
    bool TakePending(godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats);

    /// Drop the frame in flight without showing it (a rollback replay is about
    /// to make it stale).
    void Discard();

    /// Free the GL objects (only when `context_current`; they die with their
    /// context otherwise) and forget every name. A new context starts over.
    void Release(bool context_current);

private:
    enum class Mode { Untried, Async, Sync };

    struct Slot
    {
        uint32_t pbo = 0;
        void* fence = nullptr;
        uint64_t capacity = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        bool pending = false;
    };

    void Choose(bool gles2_context);
    bool ReadSync(uint32_t width, uint32_t height, godot::PackedByteArray& out);
    bool Issue(Slot& slot, uint32_t width, uint32_t height);
    bool Collect(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                 VideoTransferStats* stats);
    void DropFence(Slot& slot);

    Mode m_mode = Mode::Untried;
    std::array<Slot, 2> m_slots;
    int m_next = 0;
    uint32_t m_timeouts = 0;
};
} // namespace Xenu
