#pragma once

#include <array>
#include <cstdint>

#include <godot_cpp/variant/packed_byte_array.hpp>

#include "SharedFrameRing.hpp"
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
    /// Read this refresh's frame. Returns true with `out_w`, `out_h` set when a
    /// frame is ready to show (in async mode, the one before this); false when
    /// there is nothing to show yet, and the caller keeps its last. The frame is
    /// either pixels in `out` (`out_slot` -1), or, with `ring` imported and the
    /// frame its size, a slot of the shared ring the GPU blitted it into
    /// (`out_slot` >= 0, already top-down: no flip needed).
    bool Read(uint32_t width, uint32_t height, bool gles2_context, godot::PackedByteArray& out, uint32_t& out_w,
              uint32_t& out_h, VideoTransferStats* stats, SharedFrameRing* ring, int& out_slot);

    /// A duplicated refresh (NULL data) shows the last frame: hand over the one
    /// still in flight, if any, so the picture is not left a frame behind.
    bool TakePending(godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats,
                     SharedFrameRing* ring, int& out_slot);

    /// Import a shared ring's memory (GL_EXT_memory_object_fd) and make a
    /// framebuffer of each slot. Takes the descriptors in `offer` (closed on
    /// failure). False when the context cannot: the caller stops asking.
    bool ImportRing(SharedFrameRing::Offer& offer);
    /// Drop the imported ring (after its blits have finished). Context current.
    void ReleaseRing(SharedFrameRing* ring);
    uint32_t RingGeneration() const { return m_ring_generation; }
    uint32_t RingWidth() const { return m_ring_width; }
    uint32_t RingHeight() const { return m_ring_height; }

    /// Drop the frame in flight without showing it (a rollback replay is about
    /// to make it stale); a ring slot it was blitted into is given back.
    void Discard(SharedFrameRing* ring);

    /// Free the GL objects (only when `context_current`; they die with their
    /// context otherwise) and forget every name. A new context starts over.
    void Release(bool context_current);

  private:
    enum class Mode
    {
        Untried,
        Async,
        Sync
    };

    struct Slot
    {
        uint32_t pbo = 0;
        void* fence = nullptr;
        uint64_t capacity = 0;
        uint32_t width = 0;
        uint32_t height = 0;
        bool pending = false;
        /// >= 0: this issue was a blit into that shared-ring slot, not a read.
        int ring_slot = -1;
    };
    struct RingTarget
    {
        uint32_t memory = 0; ///< GL memory object
        uint32_t texture = 0;
        uint32_t framebuffer = 0;
    };

    void Choose(bool gles2_context);
    bool ReadSync(uint32_t width, uint32_t height, godot::PackedByteArray& out);
    bool Issue(Slot& slot, uint32_t width, uint32_t height);
    bool Collect(Slot& slot, godot::PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats,
                 SharedFrameRing* ring, int& out_slot);
    /// Blit FBO 0 into a free slot of the ring behind a fence. False when no slot
    /// is free (this frame is not published) or the blit failed (`failed` set).
    bool IssueShared(Slot& slot, SharedFrameRing& ring, uint32_t width, uint32_t height, bool& failed);
    void DropFence(Slot& slot);
    void DropIssue(Slot& slot, SharedFrameRing* ring);

    Mode m_mode = Mode::Untried;
    std::array<Slot, 2> m_slots;
    int m_next = 0;
    uint32_t m_timeouts = 0;

    std::array<RingTarget, SharedFrameRing::kSlots> m_ring{};
    uint32_t m_ring_generation = 0; ///< 0: none imported
    uint32_t m_ring_width = 0;
    uint32_t m_ring_height = 0;
};
} // namespace Xenu
