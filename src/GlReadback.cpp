#include "GlReadback.hpp"

#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
#include <SDL3/SDL_opengl.h>
#include <SDL3/SDL_video.h>
#define XENU_GL_DESKTOP 1
#define XENU_GLAPI APIENTRY
#elif defined(__ANDROID__)
#include <GLES3/gl3.h>
#define XENU_GL_ANDROID 1
#define XENU_GLAPI GL_APIENTRY
#endif

#include "Debug.hpp"

using namespace godot;

namespace Xenu
{
#if defined(XENU_GL_DESKTOP) || defined(XENU_GL_ANDROID)
namespace
{
// Spelled out rather than taken from a header: SDL_opengl.h is GL 1.1 plus
// whatever glext it was built with, and these are the same numbers in GL 3 and
// GLES 3 alike.
constexpr unsigned kPixelPackBuffer        = 0x88EB;
constexpr unsigned kPixelPackBufferBinding = 0x88ED;
constexpr unsigned kStreamRead             = 0x88E1;
constexpr unsigned kMapReadBit             = 0x0001;
constexpr unsigned kSyncGpuCommandsComplete = 0x9117;
constexpr unsigned kSyncFlushCommandsBit   = 0x0001;
constexpr unsigned kTimeoutExpired         = 0x911B;
constexpr unsigned kWaitFailed             = 0x911D;
constexpr unsigned kReadFramebuffer        = 0x8CA8;
constexpr unsigned kRgba                   = 0x1908;
constexpr unsigned kUnsignedByte           = 0x1401;

// A frame was queued a whole retro_run ago, so it is normally long finished. A
// wait this long means the GPU is wedged or the context lost; the frame is
// dropped rather than the emulation thread held.
constexpr uint64_t kWaitTimeoutNs = 100ull * 1000ull * 1000ull;

// GLsync is an opaque pointer and every other type here a plain integer of the
// same width, so the table is declared without GL's typedefs.
struct GlFunctions
{
    void (XENU_GLAPI* GenBuffers)(int, unsigned*) = nullptr;
    void (XENU_GLAPI* DeleteBuffers)(int, const unsigned*) = nullptr;
    void (XENU_GLAPI* BindBuffer)(unsigned, unsigned) = nullptr;
    void (XENU_GLAPI* BufferData)(unsigned, std::ptrdiff_t, const void*, unsigned) = nullptr;
    void* (XENU_GLAPI* MapBufferRange)(unsigned, std::ptrdiff_t, std::ptrdiff_t, unsigned) = nullptr;
    unsigned char (XENU_GLAPI* UnmapBuffer)(unsigned) = nullptr;
    void* (XENU_GLAPI* FenceSync)(unsigned, unsigned) = nullptr;
    unsigned (XENU_GLAPI* ClientWaitSync)(void*, unsigned, uint64_t) = nullptr;
    void (XENU_GLAPI* DeleteSync)(void*) = nullptr;
    void (XENU_GLAPI* BindFramebuffer)(unsigned, unsigned) = nullptr;
    void (XENU_GLAPI* ReadPixels)(int, int, int, int, unsigned, unsigned, void*) = nullptr;
    void (XENU_GLAPI* GetIntegerv)(unsigned, int*) = nullptr;
    void (XENU_GLAPI* Flush)() = nullptr;

    bool AsyncComplete() const
    {
        return GenBuffers && DeleteBuffers && BindBuffer && BufferData && MapBufferRange &&
               UnmapBuffer && FenceSync && ClientWaitSync && DeleteSync && ReadPixels &&
               GetIntegerv && Flush;
    }
};

// Per emulation thread: each machine's thread owns its own context, and on WGL
// an entry point is only promised for the context it was looked up under.
thread_local GlFunctions g_gl;

template <typename Fn, typename Src>
void Assign(Fn& slot, Src source)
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

bool SyncForcedByEnvironment()
{
    const char* value = std::getenv("XENU_GL_SYNC_READBACK");
    return value && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

void BindReadFramebuffer()
{
    // Read the framebuffer we HANDED the core (0), not whichever one it left
    // bound: GLideN64 returns from retro_run with one of its own FBOs current.
    // See RefreshCallback. Without the entry point, read what is bound -- the
    // old behaviour, not a black screen.
    if (g_gl.BindFramebuffer)
        g_gl.BindFramebuffer(kReadFramebuffer, 0);
}
} // namespace

void GlReadback::Choose(bool gles2_context)
{
    LoadFunctions();
    std::string why;
    if (SyncForcedByEnvironment())
        why = "XENU_GL_SYNC_READBACK is set";
    else if (gles2_context)
        why = "a GLES2 context has no pixel buffer objects or sync objects";
    else if (!g_gl.AsyncComplete())
        why = "the context lacks buffer mapping or sync objects";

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
        return false;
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
        g_gl.GenBuffers(1, &slot.pbo);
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

bool GlReadback::Collect(Slot& slot, PackedByteArray& out, uint32_t& out_w, uint32_t& out_h,
                         VideoTransferStats* stats)
{
    slot.pending = false;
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
            LogWarning(std::string("[GLReadback] frame dropped: fence ") +
                       (waited == kTimeoutExpired ? "not signalled within 100 ms" : "wait failed") +
                       " (" + std::to_string(m_timeouts) + " so far)");
        return false;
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
            LogWarning("[GLReadback] glMapBufferRange failed; frame dropped");
    }
    g_gl.BindBuffer(kPixelPackBuffer, static_cast<unsigned>(previous_pack));
    return ok;
}

void GlReadback::DropFence(Slot& slot)
{
    if (slot.fence && g_gl.DeleteSync)
        g_gl.DeleteSync(slot.fence);
    slot.fence = nullptr;
}

bool GlReadback::Read(uint32_t width, uint32_t height, bool gles2_context, PackedByteArray& out,
                      uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats)
{
    VideoTransferTimer total_timer(stats, VideoTransferStats::READBACK_TOTAL);
    if (m_mode == Mode::Untried)
        Choose(gles2_context);

    if (m_mode == Mode::Async)
    {
        Slot& current = m_slots[m_next];
        Slot& previous = m_slots[m_next ^ 1];
        // Never pending here: the slot was collected or dropped a refresh ago.
        if (current.pending)
        {
            DropFence(current);
            current.pending = false;
        }
        if (Issue(current, width, height))
        {
            m_next ^= 1;
            return previous.pending && Collect(previous, out, out_w, out_h, stats);
        }
        // Issue logged why. Show this frame the old way and stay that way.
        Release(true);
        m_mode = Mode::Sync;
    }

    out_w = width;
    out_h = height;
    return ReadSync(width, height, out);
}

bool GlReadback::TakePending(PackedByteArray& out, uint32_t& out_w, uint32_t& out_h, VideoTransferStats* stats)
{
    if (m_mode != Mode::Async)
        return false;
    for (Slot& slot : m_slots)
        if (slot.pending)
            return Collect(slot, out, out_w, out_h, stats);
    return false;
}

void GlReadback::Discard()
{
    for (Slot& slot : m_slots)
    {
        if (slot.pending)
        {
            DropFence(slot);
            slot.pending = false;
        }
    }
}

void GlReadback::Release(bool context_current)
{
    for (Slot& slot : m_slots)
    {
        if (context_current)
        {
            DropFence(slot);
            if (slot.pbo && g_gl.DeleteBuffers)
                g_gl.DeleteBuffers(1, &slot.pbo);
        }
        slot = Slot{};
    }
    m_next = 0;
    // A new context is asked afresh. (Read's own fallback sets Sync after this.)
    m_mode = Mode::Untried;
}

#else // no GL on this platform (macOS: GL cores are not offered)

bool GlReadback::Read(uint32_t, uint32_t, bool, PackedByteArray&, uint32_t&, uint32_t&, VideoTransferStats*) { return false; }
bool GlReadback::TakePending(PackedByteArray&, uint32_t&, uint32_t&, VideoTransferStats*) { return false; }
void GlReadback::Discard() {}
void GlReadback::Release(bool) {}

#endif
} // namespace Xenu
