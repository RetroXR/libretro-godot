#include "GlReadback.hpp"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>
#if defined(_WIN32)
#include <io.h>
#define xenu_close_fd _close
#else
#include <unistd.h>
#define xenu_close_fd close
#endif

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
#include <SDL3/SDL_opengl.h>
#include <SDL3/SDL_video.h>
#define XENU_GL_DESKTOP 1
#define XENU_GLAPI      APIENTRY
#elif defined(__ANDROID__)
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#define XENU_GL_ANDROID 1
#define XENU_GLAPI      GL_APIENTRY
#endif

#include "Debug.hpp"
#include "ReadbackMode.hpp"

using namespace godot;

namespace Xenu
{
#if defined(XENU_GL_DESKTOP) || defined(XENU_GL_ANDROID)
namespace
{
// Spelled out rather than taken from a header: SDL_opengl.h is GL 1.1 plus
// whatever glext it was built with, and these are the same numbers in GL 3 and
// GLES 3 alike.
constexpr unsigned kPixelPackBuffer = 0x88EB;
constexpr unsigned kPixelPackBufferBinding = 0x88ED;
constexpr unsigned kStreamRead = 0x88E1;
constexpr unsigned kMapReadBit = 0x0001;
constexpr unsigned kSyncGpuCommandsComplete = 0x9117;
constexpr unsigned kSyncFlushCommandsBit = 0x0001;
constexpr unsigned kTimeoutExpired = 0x911B;
constexpr unsigned kWaitFailed = 0x911D;
constexpr unsigned kReadFramebuffer = 0x8CA8;
constexpr unsigned kRgba = 0x1908;
constexpr unsigned kUnsignedByte = 0x1401;
constexpr unsigned kDrawFramebuffer = 0x8CA9;
constexpr unsigned kDrawFramebufferBinding = 0x8CA6;
constexpr unsigned kReadFramebufferBinding = 0x8CAA;
constexpr unsigned kTexture2D = 0x0DE1;
constexpr unsigned kTextureBinding2D = 0x8069;
constexpr unsigned kColorAttachment0 = 0x8CE0;
constexpr unsigned kFramebufferComplete = 0x8CD5;
constexpr unsigned kColorBufferBit = 0x00004000;
constexpr unsigned kNearest = 0x2600;
constexpr unsigned kScissorTest = 0x0C11;
constexpr unsigned kRgba8 = 0x8058;
// GL_EXT_memory_object / _fd
constexpr unsigned kTextureTilingExt = 0x9580;
constexpr unsigned kDedicatedMemoryObject = 0x9581;
constexpr unsigned kOptimalTilingExt = 0x9584;
constexpr unsigned kHandleTypeOpaqueFd = 0x9586;

// A frame was queued a whole retro_run ago, so it is normally long finished. A
// wait this long means the GPU is wedged or the context lost; the frame is
// dropped rather than the emulation thread held.
constexpr uint64_t kWaitTimeoutNs = 100ull * 1000ull * 1000ull;

// GLsync is an opaque pointer and every other type here a plain integer of the
// same width, so the table is declared without GL's typedefs.
struct GlFunctions
{
    void(XENU_GLAPI* GenBuffers)(int, unsigned*) = nullptr;
    void(XENU_GLAPI* DeleteBuffers)(int, const unsigned*) = nullptr;
    void(XENU_GLAPI* BindBuffer)(unsigned, unsigned) = nullptr;
    void(XENU_GLAPI* BufferData)(unsigned, std::ptrdiff_t, const void*, unsigned) = nullptr;
    void*(XENU_GLAPI* MapBufferRange)(unsigned, std::ptrdiff_t, std::ptrdiff_t, unsigned) = nullptr;
    unsigned char(XENU_GLAPI* UnmapBuffer)(unsigned) = nullptr;
    void*(XENU_GLAPI* FenceSync)(unsigned, unsigned) = nullptr;
    unsigned(XENU_GLAPI* ClientWaitSync)(void*, unsigned, uint64_t) = nullptr;
    void(XENU_GLAPI* DeleteSync)(void*) = nullptr;
    void(XENU_GLAPI* BindFramebuffer)(unsigned, unsigned) = nullptr;
    void(XENU_GLAPI* ReadPixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
    void(XENU_GLAPI* GetIntegerv)(unsigned, int*) = nullptr;
    void(XENU_GLAPI* Flush)() = nullptr;

    // The shared-ring path: GL_EXT_memory_object(_fd) and the GLES 3 calls a blit
    // into an imported texture needs. Android only for now.
    void(XENU_GLAPI* CreateMemoryObjects)(int, unsigned*) = nullptr;
    void(XENU_GLAPI* DeleteMemoryObjects)(int, const unsigned*) = nullptr;
    void(XENU_GLAPI* MemoryObjectParameteriv)(unsigned, unsigned, const int*) = nullptr;
    void(XENU_GLAPI* ImportMemoryFd)(unsigned, uint64_t, unsigned, int) = nullptr;
    void(XENU_GLAPI* TexStorageMem2D)(unsigned, int, unsigned, int, int, unsigned, uint64_t) = nullptr;
    void(XENU_GLAPI* GenTextures)(int, unsigned*) = nullptr;
    void(XENU_GLAPI* DeleteTextures)(int, const unsigned*) = nullptr;
    void(XENU_GLAPI* BindTexture)(unsigned, unsigned) = nullptr;
    void(XENU_GLAPI* TexParameteri)(unsigned, unsigned, int) = nullptr;
    void(XENU_GLAPI* GenFramebuffers)(int, unsigned*) = nullptr;
    void(XENU_GLAPI* DeleteFramebuffers)(int, const unsigned*) = nullptr;
    void(XENU_GLAPI* FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int) = nullptr;
    unsigned(XENU_GLAPI* CheckFramebufferStatus)(unsigned) = nullptr;
    void(XENU_GLAPI* BlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned, unsigned) = nullptr;
    unsigned char(XENU_GLAPI* IsEnabled)(unsigned) = nullptr;
    void(XENU_GLAPI* Enable)(unsigned) = nullptr;
    void(XENU_GLAPI* Disable)(unsigned) = nullptr;
    unsigned(XENU_GLAPI* GetError)() = nullptr;

    bool SharedComplete() const
    {
        return CreateMemoryObjects && DeleteMemoryObjects && MemoryObjectParameteriv && ImportMemoryFd &&
               TexStorageMem2D && GenTextures && DeleteTextures && BindTexture && TexParameteri && GenFramebuffers &&
               DeleteFramebuffers && FramebufferTexture2D && CheckFramebufferStatus && BlitFramebuffer && IsEnabled &&
               Enable && Disable && GetError && FenceSync && GetIntegerv;
    }

    bool AsyncComplete() const
    {
        return GenBuffers && DeleteBuffers && BindBuffer && BufferData && MapBufferRange && UnmapBuffer && FenceSync &&
               ClientWaitSync && DeleteSync && ReadPixels && GetIntegerv && Flush;
    }
};

// Per emulation thread: each machine's thread owns its own context, and on WGL
// an entry point is only promised for the context it was looked up under.
thread_local GlFunctions g_gl;

template <typename Fn, typename Src> void Assign(Fn& slot, Src source)
{
    slot = reinterpret_cast<Fn>(reinterpret_cast<void (*)()>(source));
}

void LoadFunctions()
{
    g_gl = GlFunctions{};
#if defined(XENU_GL_ANDROID)
    // GLES 3 exports all of these from libGLESv3; no lookup can miss.
    Assign(g_gl.GenBuffers, &glGenBuffers);
    Assign(g_gl.DeleteBuffers, &glDeleteBuffers);
    Assign(g_gl.BindBuffer, &glBindBuffer);
    Assign(g_gl.BufferData, &glBufferData);
    Assign(g_gl.MapBufferRange, &glMapBufferRange);
    Assign(g_gl.UnmapBuffer, &glUnmapBuffer);
    Assign(g_gl.FenceSync, &glFenceSync);
    Assign(g_gl.ClientWaitSync, &glClientWaitSync);
    Assign(g_gl.DeleteSync, &glDeleteSync);
    Assign(g_gl.BindFramebuffer, &glBindFramebuffer);
    Assign(g_gl.ReadPixels, &glReadPixels);
    Assign(g_gl.GetIntegerv, &glGetIntegerv);
    Assign(g_gl.Flush, &glFlush);
    Assign(g_gl.CreateMemoryObjects, eglGetProcAddress("glCreateMemoryObjectsEXT"));
    Assign(g_gl.DeleteMemoryObjects, eglGetProcAddress("glDeleteMemoryObjectsEXT"));
    Assign(g_gl.MemoryObjectParameteriv, eglGetProcAddress("glMemoryObjectParameterivEXT"));
    Assign(g_gl.ImportMemoryFd, eglGetProcAddress("glImportMemoryFdEXT"));
    Assign(g_gl.TexStorageMem2D, eglGetProcAddress("glTexStorageMem2DEXT"));
    Assign(g_gl.GenTextures, &glGenTextures);
    Assign(g_gl.DeleteTextures, &glDeleteTextures);
    Assign(g_gl.BindTexture, &glBindTexture);
    Assign(g_gl.TexParameteri, &glTexParameteri);
    Assign(g_gl.GenFramebuffers, &glGenFramebuffers);
    Assign(g_gl.DeleteFramebuffers, &glDeleteFramebuffers);
    Assign(g_gl.FramebufferTexture2D, &glFramebufferTexture2D);
    Assign(g_gl.CheckFramebufferStatus, &glCheckFramebufferStatus);
    Assign(g_gl.BlitFramebuffer, &glBlitFramebuffer);
    Assign(g_gl.IsEnabled, &glIsEnabled);
    Assign(g_gl.Enable, &glEnable);
    Assign(g_gl.Disable, &glDisable);
    Assign(g_gl.GetError, &glGetError);
#else
    // GL 1.1 entry points are exported by opengl32/libGL directly (wgl will
    // not return them); the rest come from the context.
    Assign(g_gl.ReadPixels, &glReadPixels);
    Assign(g_gl.GetIntegerv, &glGetIntegerv);
    Assign(g_gl.Flush, &glFlush);
    Assign(g_gl.GenBuffers, SDL_GL_GetProcAddress("glGenBuffers"));
    Assign(g_gl.DeleteBuffers, SDL_GL_GetProcAddress("glDeleteBuffers"));
    Assign(g_gl.BindBuffer, SDL_GL_GetProcAddress("glBindBuffer"));
    Assign(g_gl.BufferData, SDL_GL_GetProcAddress("glBufferData"));
    Assign(g_gl.MapBufferRange, SDL_GL_GetProcAddress("glMapBufferRange"));
    Assign(g_gl.UnmapBuffer, SDL_GL_GetProcAddress("glUnmapBuffer"));
    Assign(g_gl.FenceSync, SDL_GL_GetProcAddress("glFenceSync"));
    Assign(g_gl.ClientWaitSync, SDL_GL_GetProcAddress("glClientWaitSync"));
    Assign(g_gl.DeleteSync, SDL_GL_GetProcAddress("glDeleteSync"));
    Assign(g_gl.BindFramebuffer, SDL_GL_GetProcAddress("glBindFramebuffer"));
#endif
}

void BindReadFramebuffer()
{
    // Read the framebuffer we HANDED the core (0), not whichever one it left
    // bound: GLideN64 returns from retro_run with one of its own FBOs current.
    // See RefreshCallback. Without the entry point, read what is bound -- the
    // old behaviour, not a black screen.
    if (g_gl.BindFramebuffer)
    {
        g_gl.BindFramebuffer(kReadFramebuffer, 0);
    }
}
} // namespace

void GlReadback::Choose(bool gles2_context)
{
    LoadFunctions();
    std::string why;
    if (SyncReadbackForced())
    {
        why = "XENU_SYNC_READBACK is set";
    }
    else if (gles2_context)
    {
        why = "a GLES2 context has no pixel buffer objects or sync objects";
    }
    else if (!g_gl.AsyncComplete())
    {
        why = "the context lacks buffer mapping or sync objects";
    }

    if (why.empty())
    {
        m_mode = Mode::Async;
        Log("[GLReadback] async: frames read through 2 pixel buffers behind fences, shown one frame late");
    }
    else
    {
        m_mode = Mode::Sync;
        Log("[GLReadback] synchronous glReadPixels: " + why);
    }
}

bool GlReadback::ReadSync(uint32_t width, uint32_t height, PackedByteArray& out)
{
    if (!g_gl.ReadPixels)
    {
        return false;
    }
    out.resize(static_cast<int64_t>(width) * height * 4);
    BindReadFramebuffer();
    g_gl.ReadPixels(0, 0, static_cast<int>(width), static_cast<int>(height), kRgba, kUnsignedByte, out.ptrw());
    return true;
}

bool GlReadback::Issue(Slot& slot, uint32_t width, uint32_t height)
{
    int previous_pack = 0;
    g_gl.GetIntegerv(kPixelPackBufferBinding, &previous_pack);

    if (slot.pbo == 0)
    {
        g_gl.GenBuffers(1, &slot.pbo);
    }
    if (slot.pbo == 0)
    {
        LogWarning("[GLReadback] glGenBuffers gave no buffer; falling back to synchronous reads");
        return false;
    }

    const uint64_t needed = static_cast<uint64_t>(width) * height * 4u;
    g_gl.BindBuffer(kPixelPackBuffer, slot.pbo);
    if (slot.capacity < needed)
    {
        g_gl.BufferData(kPixelPackBuffer, static_cast<std::ptrdiff_t>(needed), nullptr, kStreamRead);
        slot.capacity = needed;
    }
    BindReadFramebuffer();
    // With a pack buffer bound the last argument is an offset into it, and the
    // call returns as soon as the copy is queued.
    g_gl.ReadPixels(0, 0, static_cast<int>(width), static_cast<int>(height), kRgba, kUnsignedByte, nullptr);
    slot.fence = g_gl.FenceSync(kSyncGpuCommandsComplete, 0);
    // Submit now so the copy starts while the core emulates the next frame,
    // rather than whenever the driver next decides to flush.
    g_gl.Flush();
    g_gl.BindBuffer(kPixelPackBuffer, static_cast<unsigned>(previous_pack));

    if (!slot.fence)
    {
        LogWarning("[GLReadback] glFenceSync failed; falling back to synchronous reads");
        return false;
    }
    slot.width = width;
    slot.height = height;
    slot.pending = true;
    return true;
}

bool GlReadback::Collect(Slot& slot, PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats,
                         SharedFrameRing* ring, int& out_slot)
{
    slot.pending = false;
    const int ring_slot = slot.ring_slot;
    slot.ring_slot = -1;
    unsigned waited;
    {
        VideoTransferTimer wait_timer(stats, VideoTransferStats::READBACK_WAIT);
        waited = g_gl.ClientWaitSync(slot.fence, kSyncFlushCommandsBit, kWaitTimeoutNs);
    }
    DropFence(slot);
    if (waited == kTimeoutExpired || waited == kWaitFailed)
    {
        // Rate-limited: a wedged GPU would otherwise log every frame.
        ++m_timeouts;
        if (m_timeouts <= 3 || (m_timeouts % 600) == 0)
        {
            LogWarning(std::string("[GLReadback] frame dropped: fence ") +
                       (waited == kTimeoutExpired ? "not signalled within 100 ms" : "wait failed") + " (" +
                       std::to_string(m_timeouts) + " so far)");
        }
        if (ring_slot >= 0 && ring)
        {
            ring->Abandon(ring_slot);
        }
        return false;
    }

    if (ring_slot >= 0)
    {
        // The blit into the ring has landed: Godot may sample that slot now.
        out_slot = ring_slot;
        out_w = slot.width;
        out_h = slot.height;
        return true;
    }

    VideoTransferTimer copy_timer(stats, VideoTransferStats::READBACK_COPY);
    const uint64_t size = static_cast<uint64_t>(slot.width) * slot.height * 4u;
    int previous_pack = 0;
    g_gl.GetIntegerv(kPixelPackBufferBinding, &previous_pack);
    g_gl.BindBuffer(kPixelPackBuffer, slot.pbo);
    const void* mapped = g_gl.MapBufferRange(kPixelPackBuffer, 0, static_cast<std::ptrdiff_t>(size), kMapReadBit);
    bool ok = false;
    if (mapped)
    {
        out.resize(static_cast<int64_t>(size));
        std::memcpy(out.ptrw(), mapped, static_cast<size_t>(size));
        g_gl.UnmapBuffer(kPixelPackBuffer);
        out_w = slot.width;
        out_h = slot.height;
        ok = true;
    }
    else
    {
        ++m_timeouts;
        if (m_timeouts <= 3)
        {
            LogWarning("[GLReadback] glMapBufferRange failed; frame dropped");
        }
    }
    g_gl.BindBuffer(kPixelPackBuffer, static_cast<unsigned>(previous_pack));
    return ok;
}

void GlReadback::DropFence(Slot& slot)
{
    if (slot.fence && g_gl.DeleteSync)
    {
        g_gl.DeleteSync(slot.fence);
    }
    slot.fence = nullptr;
}

void GlReadback::DropIssue(Slot& slot, SharedFrameRing* ring)
{
    DropFence(slot);
    if (slot.ring_slot >= 0 && ring)
    {
        ring->Abandon(slot.ring_slot);
    }
    slot.ring_slot = -1;
    slot.pending = false;
}

bool GlReadback::ImportRing(SharedFrameRing::Offer& offer)
{
    auto close_all = [&offer]()
    {
        for (auto& e : offer.slots)
        {
            if (e.fd >= 0)
            {
                xenu_close_fd(e.fd);
            }
            e.fd = -1;
        }
    };
#if defined(XENU_GL_ANDROID)
    if (m_mode == Mode::Untried)
    {
        LoadFunctions();
    }
    if (!g_gl.SharedComplete())
    {
        Log("[GLReadback] no GL_EXT_memory_object_fd in this context: frames go through host memory");
        close_all();
        return false;
    }
    int prev_tex = 0, prev_draw = 0;
    g_gl.GetIntegerv(kTextureBinding2D, &prev_tex);
    g_gl.GetIntegerv(kDrawFramebufferBinding, &prev_draw);
    while (g_gl.GetError() != 0)
    {
    }

    bool ok = true;
    for (int i = 0; i < SharedFrameRing::kSlots && ok; ++i)
    {
        RingTarget& t = m_ring[i];
        g_gl.CreateMemoryObjects(1, &t.memory);
        const int dedicated = 1; // Build allocates each slot dedicated
        g_gl.MemoryObjectParameteriv(t.memory, kDedicatedMemoryObject, &dedicated);
        g_gl.ImportMemoryFd(t.memory, offer.slots[i].alloc_size, kHandleTypeOpaqueFd, offer.slots[i].fd);
        if (g_gl.GetError() != 0)
        {
            LogWarning("[GLReadback] glImportMemoryFdEXT failed for slot " + std::to_string(i));
            ok = false;
            break;
        }
        offer.slots[i].fd = -1; // GL owns it now

        g_gl.GenTextures(1, &t.texture);
        g_gl.BindTexture(kTexture2D, t.texture);
        g_gl.TexParameteri(kTexture2D, kTextureTilingExt, static_cast<int>(kOptimalTilingExt));
        g_gl.TexStorageMem2D(kTexture2D, 1, kRgba8, static_cast<int>(offer.width), static_cast<int>(offer.height),
                             t.memory, 0);
        g_gl.GenFramebuffers(1, &t.framebuffer);
        g_gl.BindFramebuffer(kDrawFramebuffer, t.framebuffer);
        g_gl.FramebufferTexture2D(kDrawFramebuffer, kColorAttachment0, kTexture2D, t.texture, 0);
        const unsigned status = g_gl.CheckFramebufferStatus(kDrawFramebuffer);
        const unsigned err = g_gl.GetError();
        if (status != kFramebufferComplete || err != 0)
        {
            LogWarning("[GLReadback] ring slot " + std::to_string(i) + " is no framebuffer (status 0x" +
                       std::to_string(status) + ", error " + std::to_string(err) + ")");
            ok = false;
        }
    }
    g_gl.BindTexture(kTexture2D, static_cast<unsigned>(prev_tex));
    g_gl.BindFramebuffer(kDrawFramebuffer, static_cast<unsigned>(prev_draw));
    close_all();
    if (!ok)
    {
        ReleaseRing(nullptr);
        return false;
    }
    m_ring_generation = offer.generation;
    m_ring_width = offer.width;
    m_ring_height = offer.height;
    Log("[GLReadback] shared ring " + std::to_string(offer.generation) +
        " imported: frames are blitted "
        "into Godot's textures, no host copy");
    return true;
#else
    close_all();
    return false;
#endif
}

void GlReadback::ReleaseRing(SharedFrameRing* ring)
{
    // Blits into the ring must have finished before its memory goes.
    for (Slot& slot : m_slots)
    {
        if (slot.ring_slot >= 0)
        {
            if (slot.fence && g_gl.ClientWaitSync)
            {
                g_gl.ClientWaitSync(slot.fence, kSyncFlushCommandsBit, kWaitTimeoutNs);
            }
            DropIssue(slot, ring);
        }
    }
    for (RingTarget& t : m_ring)
    {
        if (t.framebuffer && g_gl.DeleteFramebuffers)
        {
            g_gl.DeleteFramebuffers(1, &t.framebuffer);
        }
        if (t.texture && g_gl.DeleteTextures)
        {
            g_gl.DeleteTextures(1, &t.texture);
        }
        if (t.memory && g_gl.DeleteMemoryObjects)
        {
            g_gl.DeleteMemoryObjects(1, &t.memory);
        }
        t = RingTarget{};
    }
    if (m_ring_generation)
    {
        Log("[GLReadback] shared ring " + std::to_string(m_ring_generation) + " released");
    }
    m_ring_generation = 0;
    m_ring_width = m_ring_height = 0;
}

bool GlReadback::IssueShared(Slot& slot, SharedFrameRing& ring, uint32_t width, uint32_t height, bool& failed)
{
    failed = false;
    const int target = ring.AcquireFree();
    if (target < 0)
    {
        return false; // every slot still in use: this frame is not published
    }

    int prev_read = 0, prev_draw = 0;
    g_gl.GetIntegerv(kReadFramebufferBinding, &prev_read);
    g_gl.GetIntegerv(kDrawFramebufferBinding, &prev_draw);
    const bool scissor = g_gl.IsEnabled(kScissorTest) != 0;
    if (scissor)
    {
        g_gl.Disable(kScissorTest); // a blit honours the scissor box
    }

    BindReadFramebuffer();
    g_gl.BindFramebuffer(kDrawFramebuffer, m_ring[target].framebuffer);
    // GL's rows run bottom-up; Godot samples top-down, so the blit flips.
    const int w = static_cast<int>(width), h = static_cast<int>(height);
    g_gl.BlitFramebuffer(0, 0, w, h, 0, h, w, 0, kColorBufferBit, kNearest);
    slot.fence = g_gl.FenceSync(kSyncGpuCommandsComplete, 0);
    g_gl.Flush();

    if (scissor)
    {
        g_gl.Enable(kScissorTest);
    }
    g_gl.BindFramebuffer(kReadFramebuffer, static_cast<unsigned>(prev_read));
    g_gl.BindFramebuffer(kDrawFramebuffer, static_cast<unsigned>(prev_draw));

    if (!slot.fence)
    {
        LogWarning("[GLReadback] glFenceSync failed on a ring blit");
        ring.Abandon(target);
        failed = true;
        return false;
    }
    slot.ring_slot = target;
    slot.width = width;
    slot.height = height;
    slot.pending = true;
    return true;
}

bool GlReadback::Read(uint32_t width, uint32_t height, bool gles2_context, PackedByteArray& out, uint32_t& out_w,
                      uint32_t& out_h, VideoTransferStats* stats, SharedFrameRing* ring, int& out_slot)
{
    VideoTransferTimer total_timer(stats, VideoTransferStats::READBACK_TOTAL);
    out_slot = -1;
    if (m_mode == Mode::Untried)
    {
        Choose(gles2_context);
    }

    if (m_mode == Mode::Async)
    {
        Slot& current = m_slots[m_next];
        Slot& previous = m_slots[m_next ^ 1];
        // Never pending here: the slot was collected or dropped a refresh ago.
        if (current.pending)
        {
            DropIssue(current, ring);
        }

        const bool shared = ring && m_ring_generation != 0 && m_ring_generation == ring->Generation() &&
                            width == m_ring_width && height == m_ring_height;
        bool issued;
        if (shared)
        {
            bool failed = false;
            issued = IssueShared(current, *ring, width, height, failed);
            if (failed)
            {
                ReleaseRing(ring); // back to host copies; logged
            }
        }
        else
        {
            issued = Issue(current, width, height);
            if (!issued)
            {
                // Issue logged why. Show this frame the old way and stay that way.
                Release(true);
                m_mode = Mode::Sync;
                out_w = width;
                out_h = height;
                return ReadSync(width, height, out);
            }
        }
        // A frame not published (no free ring slot) still lets the previous one
        // be shown; the slot that would have held it stays idle.
        m_next ^= 1;
        return previous.pending && Collect(previous, out, out_w, out_h, stats, ring, out_slot);
    }

    out_w = width;
    out_h = height;
    return ReadSync(width, height, out);
}

bool GlReadback::TakePending(PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats,
                             SharedFrameRing* ring, int& out_slot)
{
    out_slot = -1;
    if (m_mode != Mode::Async)
    {
        return false;
    }
    for (Slot& slot : m_slots)
    {
        if (slot.pending)
        {
            return Collect(slot, out, out_w, out_h, stats, ring, out_slot);
        }
    }
    return false;
}

void GlReadback::Discard(SharedFrameRing* ring)
{
    for (Slot& slot : m_slots)
    {
        if (slot.pending)
        {
            DropIssue(slot, ring);
        }
    }
}

void GlReadback::Release(bool context_current)
{
    if (context_current)
    {
        ReleaseRing(nullptr);
    }
    for (Slot& slot : m_slots)
    {
        if (context_current)
        {
            DropFence(slot);
            if (slot.pbo && g_gl.DeleteBuffers)
            {
                g_gl.DeleteBuffers(1, &slot.pbo);
            }
        }
        slot = Slot{};
    }
    for (RingTarget& t : m_ring)
    {
        t = RingTarget{};
    }
    m_ring_generation = 0;
    m_next = 0;
    // A new context is asked afresh. (Read's own fallback sets Sync after this.)
    m_mode = Mode::Untried;
}

#else // no GL on this platform (macOS: GL cores are not offered)

bool GlReadback::Read(uint32_t, uint32_t, bool, PackedByteArray&, uint32_t&, uint32_t&, VideoTransferStats*,
                      SharedFrameRing*, int& out_slot)
{
    out_slot = -1;
    return false;
}
bool GlReadback::TakePending(PackedByteArray&, uint32_t&, uint32_t&, VideoTransferStats*, SharedFrameRing*,
                             int& out_slot)
{
    out_slot = -1;
    return false;
}
bool GlReadback::ImportRing(SharedFrameRing::Offer&)
{
    return false;
}
void GlReadback::ReleaseRing(SharedFrameRing*) {}
void GlReadback::Discard(SharedFrameRing*) {}
void GlReadback::Release(bool) {}

#endif
} // namespace Xenu
