#include "VideoHandler.hpp"

#include <cstdlib>

#include <godot_cpp/classes/mesh_instance3d.hpp>

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_opengl.h>
#include <SDL3/SDL_video.h>
#elif defined(__ANDROID__)
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#endif

#include "Wrapper.hpp"
#include "Debug.hpp"
#ifdef _WIN32
#include "D3D11Context.hpp"
#include "D3D12Context.hpp"
#endif

#include "PixelSwizzle.hpp"
#include "ReadbackMode.hpp"
#include <godot_cpp/classes/engine.hpp>
#include <cstring>
#if defined(_WIN32)
#include <io.h>
#define xenu_close_fd _close
#else
#include <unistd.h>
#define xenu_close_fd close
#endif

#include <gfx/scaler/pixconv.h>

#include <atomic>
#include <chrono>
#include <utility>

using namespace godot;

namespace Xenu
{
// Out of line: the unique_ptr members hold types this header only forward
// declares, so the destructor has to be emitted where they are complete.
VideoHandler::VideoHandler() = default;
VideoHandler::~VideoHandler() = default;

void VideoHandler::RefreshCallback(const void* data, uint32_t width, uint32_t height, size_t pitch)
{
    auto instance = Wrapper::GetCurrentThreadWrapper();
    if (!instance)
    {
        LogError("RefreshCallback: Null Instance.");
        return;
    }

    // set_signal_semaphore is consumed by the next video_refresh and must be
    // signalled even for a duplicated/empty frame. Returning here without a
    // queue submission can leave the core waiting forever before its next run.
    //
    // A duplicated frame means "show the last one", and every hardware readback
    // returns the frame BEFORE the one it copies, so the last one is still in
    // flight: hand it over now rather than leave the picture a frame behind for
    // as long as the core dupes.
    if (!data || width == 0 || height == 0)
    {
        if (!instance->IsNetplayReplayVideoMuted())
        {
            instance->m_video_handler->m_frame_luma.PushRepeat();
        }
        instance->m_video_handler->FinishInFlightFrame(instance, true);
        return;
    }

    // Rollback replay: skip texture uploads for intermediate replayed frames
    // (only the final frame of the replay refreshes the screen). The frame in
    // flight is from before the rollback: never show it.
    if (instance->IsNetplayReplayVideoMuted())
    {
        instance->m_video_handler->FinishInFlightFrame(instance, false);
        return;
    }

    // R.O.B. (FrameLuma.hpp): every shown frame's brightness, while watched.
    {
        VideoHandler* vh = instance->m_video_handler.get();
        if (vh->m_frame_luma.IsArmed())
        {
            if (data == RETRO_HW_FRAME_BUFFER_VALID)
            {
                // A hardware frame is on the GPU; nothing reads it here. No
                // core R.O.B. works with renders this way (the NES cores are
                // software), so say so once rather than guess.
                if (!vh->m_frame_luma_hw_logged)
                {
                    vh->m_frame_luma_hw_logged = true;
                    LogWarning("FrameLuma: hardware-rendered frames are not measured");
                }
                vh->m_frame_luma.Push(-1.0f);
            }
            else
            {
                Xenu::FrameLumaFormat fmt;
                switch (vh->m_pixel_format)
                {
                case RETRO_PIXEL_FORMAT_XRGB8888:
                    fmt = Xenu::FrameLumaFormat::XRGB8888;
                    break;
                case RETRO_PIXEL_FORMAT_RGB565:
                    fmt = Xenu::FrameLumaFormat::RGB565;
                    break;
                default:
                    fmt = Xenu::FrameLumaFormat::XRGB1555;
                    break;
                }
                vh->m_frame_luma.Push(Xenu::FrameMeanLuma(data, fmt, width, height, pitch));
            }
        }
    }

    PackedByteArray pixel_data;

#if defined(_WIN32) || defined(__ANDROID__) || defined(__linux__) || defined(__APPLE__)
    if (data == RETRO_HW_FRAME_BUFFER_VALID)
    {
        // pixel_data is NOT sized here: every reader below (Vulkan, D3D11/12,
        // GlReadback) sizes it itself, and only when it copies a frame out. A
        // frame shown from the shared ring needs no buffer at all, and sizing a
        // whole frame's worth here every refresh cost the emulation thread for
        // nothing.

        // Every hardware path below copies THIS frame and returns the one
        // before it (ReadbackMode.hpp), so the size to upload is the returned
        // frame's, not this refresh's. False is "nothing to show": a dropped
        // frame, or the first refresh. pixel_data is then empty, so keep the
        // last good frame instead.
        uint32_t shown_w = width, shown_h = height;
        if (instance->m_video_handler->m_vulkan_ctx)
        {
            // Imports a delivered ring (or asks for one) before the copy, so the
            // copy can go straight into it.
            VideoHandler* vh = instance->m_video_handler.get();
            vh->SharedRingForFrame(instance, width, height);
            int ring_slot = -1;
            if (!vh->m_vulkan_ctx->ReadbackToPixels(width, height, pixel_data, shown_w, shown_h, &vh->m_transfer_stats,
                                                    ring_slot))
            {
                return;
            }
            if (ring_slot >= 0)
            {
                vh->ShowShared(instance, vh->CurrentSharedRing(), ring_slot, shown_w, shown_h);
                return;
            }
            width = shown_w;
            height = shown_h;
        }
#ifdef _WIN32
        else if (instance->m_video_handler->m_d3d11_ctx || instance->m_video_handler->m_d3d12_ctx)
        {
            // D3D owns the shared memory here (SharedRingForD3D); the frame is
            // copied on the GPU into one of its slots, which Godot imported.
            VideoHandler* vh = instance->m_video_handler.get();
            vh->SharedRingForD3D(instance, width, height);
            int ring_slot = -1;
            const bool got = vh->m_d3d11_ctx
                                 ? vh->m_d3d11_ctx->ReadbackToPixels(width, height, pixel_data, shown_w, shown_h,
                                                                     &vh->m_transfer_stats, ring_slot)
                                 : vh->m_d3d12_ctx->ReadbackToPixels(width, height, pixel_data, shown_w, shown_h,
                                                                     &vh->m_transfer_stats, ring_slot);
            if (!got)
            {
                return;
            }
            if (ring_slot >= 0)
            {
                vh->ShowShared(instance, vh->CurrentSharedRing(), ring_slot, shown_w, shown_h);
                return;
            }
            width = shown_w;
            height = shown_h;
        }
#endif
        else
        {
#ifdef __APPLE__
            LogError("Hardware frame arrived without a Vulkan context on macOS.");
            return;
#else
            // OpenGL path: GlReadback reads the framebuffer we handed the core.
            //
            // Deliberately NOT followed by a buffer swap. get_current_framebuffer()
            // hands the core FBO 0, the back buffer of a hidden, never-presented
            // window that exists only to own the GL context. Swapping it would
            // rotate front/back under the core, so it would draw each frame into
            // the buffer holding the frame before last. A core that repaints
            // every pixel would not notice; ScummVM updates only dirty
            // rectangles, so its picture would alternate between two half-stale
            // images.
            //
            // It reads FBO 0, not whichever one the core left bound (GLideN64
            // returns with one of its own current, which came out upside down).
            //
            // Asynchronous where the context allows: the read of THIS frame is
            // queued and the previous frame's is returned, so the emulation
            // thread no longer waits for the GPU to finish every frame (on the
            // Quest's tiler that wait was the frame's whole GPU time). False is
            // "nothing to show yet" -- keep the last texture.
            //
            // With a shared ring (SharedFrameRing.hpp) the frame is blitted on
            // the GPU into a texture Godot samples, and never comes to the CPU.
            VideoHandler* vh = instance->m_video_handler.get();
            const std::shared_ptr<SharedFrameRing> ring = vh->SharedRingForFrame(instance, width, height);
            int ring_slot = -1;
            if (!vh->m_gl_readback.Read(
                    width, height,
                    vh->m_hw_context_type == RETRO_HW_CONTEXT_OPENGLES2 ||
                        (vh->m_hw_context_type == RETRO_HW_CONTEXT_OPENGLES_VERSION && vh->m_hw_version_major < 3),
                    pixel_data, shown_w, shown_h, &vh->m_transfer_stats, ring.get(), ring_slot))
            {
                return;
            }
            if (ring_slot >= 0)
            {
                vh->ShowShared(instance, ring, ring_slot, shown_w, shown_h);
                return;
            }
            width = shown_w;
            height = shown_h;
#endif
        }

        // Vulkan/D3D images are top-down; GL framebuffers are bottom-up.
        instance->m_video_handler->QueueFrame(instance, pixel_data, width, height,
                                              instance->m_video_handler->HwFrameNeedsFlip());

        return;
    }
#endif

    switch (instance->m_video_handler->m_pixel_format)
    {
    case RETRO_PIXEL_FORMAT_XRGB8888:
    {
        pixel_data.resize(width * height * 4);

        uint8_t* dst = pixel_data.ptrw();

        Xrgb8888ToRgba8(dst, data, width, height, static_cast<size_t>(width) * 4, pitch);

        instance->m_video_handler->QueueFrame(instance, pixel_data, width, height, false);
    }
    break;
    case RETRO_PIXEL_FORMAT_RGB565:
    {
        pixel_data.resize(width * height * 4);

        const uint16_t* src = static_cast<const uint16_t*>(data);
        uint8_t* dst = pixel_data.ptrw();

        conv_rgb565_abgr8888(dst, src, width, height, width * 4, pitch);

        instance->m_video_handler->QueueFrame(instance, pixel_data, width, height, false);
    }
    break;
    case RETRO_PIXEL_FORMAT_0RGB1555:
    {
        pixel_data.resize(width * height * 4);

        uint8_t* dst = pixel_data.ptrw();

        Xrgb1555ToRgba8(dst, data, width, height, static_cast<size_t>(width) * 4, pitch);

        instance->m_video_handler->QueueFrame(instance, pixel_data, width, height, false);
    }
    break;
    case RETRO_PIXEL_FORMAT_UNKNOWN:
    default:
        LogError("Unhandled pixel format: " + std::to_string(instance->m_video_handler->m_pixel_format));
        return;
    }
}

bool VideoHandler::HwFrameNeedsFlip() const
{
    if (m_vulkan_ctx)
    {
        return false;
    }
#ifdef _WIN32
    if (m_d3d11_ctx || m_d3d12_ctx)
    {
        return false;
    }
#endif
    return true;
}

void VideoHandler::QueueFrame(Wrapper* wrapper, PackedByteArray pixel_data, uint32_t width, uint32_t height,
                              bool flip_y)
{
    const uint32_t rotation = m_rotation & 3u;
    uint32_t output_width = 0;
    uint32_t output_height = 0;
    RotatedSize(width, height, rotation, &output_width, &output_height);

    if (flip_y || rotation != 0)
    {
        PackedByteArray transformed;
        transformed.resize(static_cast<int64_t>(output_width) * output_height * 4);
        TransformFrame(reinterpret_cast<const uint32_t*>(pixel_data.ptr()), width, height, rotation, flip_y,
                       reinterpret_cast<uint32_t*>(transformed.ptrw()));
        pixel_data = std::move(transformed);
    }

    // These dimensions are emulation-thread-owned. Avoid consulting m_image or
    // m_image_format here: both Godot Refs are created on the main thread.
    if (output_width != m_last_width || output_height != m_last_height)
    {
        m_last_width = output_width;
        m_last_height = output_height;
        EditGeometry(
            [&](VideoGeometry& g)
            {
                g.frame_width = output_width;
                g.frame_height = output_height;
            });
        wrapper->CreateTexture(Image::FORMAT_RGBA8, pixel_data, static_cast<int32_t>(output_width),
                               static_cast<int32_t>(output_height), false);
    }
    else
    {
        wrapper->UpdateTexture(pixel_data, static_cast<int32_t>(output_width), static_cast<int32_t>(output_height),
                               false);
    }
}

const retro_hw_render_interface* VideoHandler::GetHwRenderInterface() const
{
#ifdef _WIN32
    if (m_d3d11_ctx)
    {
        return reinterpret_cast<const retro_hw_render_interface*>(m_d3d11_ctx->GetInterface());
    }
    if (m_d3d12_ctx)
    {
        return reinterpret_cast<const retro_hw_render_interface*>(m_d3d12_ctx->GetInterface());
    }
#endif
    if (m_vulkan_ctx)
    {
        return reinterpret_cast<const retro_hw_render_interface*>(m_vulkan_ctx->GetInterface());
    }
    return nullptr;
}

namespace
{
// Read by GetPreferredHwRender on the emulation thread, written from GDScript
// before StartContent spins that thread up.
std::atomic<retro_hw_context_type> g_preferred_hw_render{RETRO_HW_CONTEXT_VULKAN};
}

void VideoHandler::SetPreferredHwRender(retro_hw_context_type type)
{
    g_preferred_hw_render.store(type, std::memory_order_relaxed);
}

retro_hw_context_type VideoHandler::GetPreferredHwRenderType()
{
    return g_preferred_hw_render.load(std::memory_order_relaxed);
}

uintptr_t VideoHandler::HwRenderGetCurrentFramebuffer()
{
    return 0;
}

retro_proc_address_t VideoHandler::HwRenderGetProcAddress(const char* sym)
{
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    return reinterpret_cast<retro_proc_address_t>(SDL_GL_GetProcAddress(sym));
#elif defined(__ANDROID__)
    return reinterpret_cast<retro_proc_address_t>(eglGetProcAddress(sym));
#else
    return nullptr;
#endif
}

void VideoHandler::Init()
{
    // Nothing to set up for the picture any more. This used to build an emissive
    // material and install it on a mesh the frontend handed over — and, because a
    // material installed once is the last word, everything that later wanted to
    // show or hide a machine had to be sequenced around that single write. The
    // frame goes into m_texture; whoever displays it asks for it.
}

void VideoHandler::DeInit(bool keep_hw_context)
{
    {
        std::lock_guard<std::mutex> lock(m_mailbox->mutex);
        m_display_shared = false;
        m_display_ring.reset();
        if (m_mailbox->ring)
        {
            m_mailbox->ring->Retire();
        }
        m_mailbox->ring.reset();
        if (m_mailbox->offer)
        {
            for (auto& e : m_mailbox->offer->slots)
            {
                if (e.fd >= 0)
                {
                    xenu_close_fd(e.fd);
                }
            }
        }
        m_mailbox->offer.reset();
    }
    if (Engine* engine = Engine::get_singleton())
    {
        SharedFrameRing::Reap(engine->get_frames_drawn());
    }

    if (m_texture.is_valid())
    {
        m_texture.unref();
    }

    if (m_image.is_valid())
    {
        m_image.unref();
    }

    if (!keep_hw_context)
    {
        DestroyHwRenderContext();
    }
}

void VideoHandler::FinishInFlightFrame(Wrapper* wrapper, bool deliver)
{
    PackedByteArray pending;
    uint32_t pending_w = 0, pending_h = 0;
    bool got = false;
    if (m_vulkan_ctx)
    {
        // Always called: it also consumes the core's semaphores and command
        // buffers for this refresh, which must happen even with no image.
        int ring_slot = -1;
        got = m_vulkan_ctx->CompleteFrameWithoutReadback(deliver, pending, pending_w, pending_h, &m_transfer_stats,
                                                         ring_slot);
        if (got && ring_slot >= 0)
        {
            ShowShared(wrapper, CurrentSharedRing(), ring_slot, pending_w, pending_h);
            return;
        }
    }
#ifdef _WIN32
    else if (m_d3d11_ctx || m_d3d12_ctx)
    {
        int ring_slot = -1;
        if (!deliver)
        {
            m_d3d11_ctx ? m_d3d11_ctx->Discard() : m_d3d12_ctx->Discard();
        }
        else
        {
            got = m_d3d11_ctx ? m_d3d11_ctx->TakePending(pending, pending_w, pending_h, &m_transfer_stats, ring_slot)
                              : m_d3d12_ctx->TakePending(pending, pending_w, pending_h, &m_transfer_stats, ring_slot);
        }
        if (got && ring_slot >= 0)
        {
            ShowShared(wrapper, CurrentSharedRing(), ring_slot, pending_w, pending_h);
            return;
        }
    }
#endif
    else if (UsesGlReadback())
    {
        const std::shared_ptr<SharedFrameRing> ring = CurrentSharedRing();
        int ring_slot = -1;
        if (!deliver)
        {
            m_gl_readback.Discard(ring.get());
        }
        else if (m_gl_readback.TakePending(pending, pending_w, pending_h, &m_transfer_stats, ring.get(), ring_slot) &&
                 ring_slot >= 0)
        {
            ShowShared(wrapper, ring, ring_slot, pending_w, pending_h);
            return;
        }
        else
        {
            got = ring_slot < 0 && pending_w > 0 && !pending.is_empty();
        }
    }

    if (got)
    {
        QueueFrame(wrapper, pending, pending_w, pending_h, HwFrameNeedsFlip());
    }
}

std::shared_ptr<SharedFrameRing> VideoHandler::CurrentSharedRing()
{
    std::lock_guard<std::mutex> lock(m_mailbox->mutex);
    return m_mailbox->ring;
}

std::shared_ptr<SharedFrameRing> VideoHandler::SharedRingForFrame(Wrapper* wrapper, uint32_t width, uint32_t height)
{
    if (!m_shared_checked)
    {
        m_shared_checked = true;
        const char* off = std::getenv("XENU_NO_SHARED_FRAMES");
        if (off && off[0] != '\0' && std::strcmp(off, "0") != 0)
        {
            m_shared_disabled = true;
            Log("[SharedFrames] off: XENU_NO_SHARED_FRAMES is set");
        }
        else if (SyncReadbackForced())
        {
            m_shared_disabled = true;
            Log("[SharedFrames] off: XENU_SYNC_READBACK is set");
        }
    }
    // A rotated frame is turned on the CPU (QueueFrame); a blit cannot.
    if (m_shared_disabled || (m_rotation & 3u) != 0)
    {
        return nullptr;
    }
    // The producer: the core's Vulkan device, or the GL context. (D3D11/12
    // keep the host path: Godot's device has no win32 handle type.)
    VulkanContext* vk = m_vulkan_ctx.get();
#ifdef _WIN32
    if (!vk && (m_d3d11_ctx || m_d3d12_ctx))
    {
        return nullptr;
    }
#endif
    if (vk && !vk->CanImportFrames())
    {
        m_shared_disabled = true; // VulkanContext logged why
        return nullptr;
    }
    auto ring_gen = [&]() { return vk ? vk->RingGeneration() : m_gl_readback.RingGeneration(); };
    auto ring_w = [&]() { return vk ? vk->RingWidth() : m_gl_readback.RingWidth(); };
    auto ring_h = [&]() { return vk ? vk->RingHeight() : m_gl_readback.RingHeight(); };

    // Pick up the main thread's answer to the last request.
    std::optional<SharedFrameRing::Offer> offer;
    bool failed = false;
    std::shared_ptr<SharedFrameRing> ring;
    {
        std::lock_guard<std::mutex> lock(m_mailbox->mutex);
        if (m_mailbox->offer)
        {
            offer = std::move(m_mailbox->offer);
            m_mailbox->offer.reset();
            failed = m_mailbox->offer_failed;
        }
        ring = m_mailbox->ring;
    }
    if (offer)
    {
        const uint32_t gen = offer->generation;
        if (gen != m_ring_requested)
        {
            // Built for a size the core has since left: hand it straight back.
            for (auto& e : offer->slots)
            {
                if (e.fd >= 0)
                {
                    xenu_close_fd(e.fd);
                }
            }
            wrapper->RunOnMainThread([this, gen]() { RetireSharedRingOnMain(gen); });
        }
        else if (failed)
        {
            m_shared_disabled = true;
            Log("[SharedFrames] off for this machine: Godot could not build a ring");
            return nullptr;
        }
        else if (!(vk ? vk->ImportRing(ring, *offer) : m_gl_readback.ImportRing(*offer)))
        {
            m_shared_disabled = true;
            wrapper->RunOnMainThread([this, gen]() { RetireSharedRingOnMain(gen); });
            return nullptr;
        }
    }

    // A ring of another size is no use: release it, and ask for one that fits.
    const uint32_t imported = ring_gen();
    if (imported != 0 && (ring_w() != width || ring_h() != height))
    {
        Log("[SharedFrames] frame is now " + std::to_string(width) + "x" + std::to_string(height) + ": retiring ring " +
            std::to_string(imported));
        if (vk)
        {
            vk->ReleaseRing();
        }
        else
        {
            m_gl_readback.ReleaseRing(ring.get());
        }
        wrapper->RunOnMainThread([this, imported]() { RetireSharedRingOnMain(imported); });
    }
    if (ring_gen() == 0 && !(m_ring_requested != 0 && m_ring_req_w == width && m_ring_req_h == height))
    {
        const uint32_t gen = ++m_ring_counter;
        m_ring_requested = gen;
        m_ring_req_w = width;
        m_ring_req_h = height;
        // Built on Godot's render thread (its RenderingDevice takes no other);
        // the mailbox, not `this`, is what the queued work holds on to.
        std::shared_ptr<SharedRingMailbox> mailbox = m_mailbox;
        SharedFrameRing::OnRenderThread(
            [mailbox, gen, width, height]()
            {
                std::string why;
                auto built = std::make_shared<SharedFrameRing>();
                SharedFrameRing::Offer made;
                const bool ok = SharedFrameRing::Supported(why) && built->Build(width, height, gen, made);
                made.generation = gen;
                if (Engine* engine = Engine::get_singleton())
                {
                    built->Tick(engine->get_frames_drawn());
                }
                std::lock_guard<std::mutex> lock(mailbox->mutex);
                if (ok)
                {
                    mailbox->ring = built;
                }
                if (mailbox->offer) // an answer the emulation thread never took
                {
                    for (auto& e : mailbox->offer->slots)
                    {
                        if (e.fd >= 0)
                        {
                            xenu_close_fd(e.fd);
                        }
                    }
                }
                mailbox->offer = made;
                mailbox->offer_failed = !ok;
            });
        return nullptr;
    }

    if (ring_gen() == 0 || !ring || ring->Generation() != ring_gen())
    {
        return nullptr;
    }
    return ring;
}

bool VideoHandler::SharedFramesWanted() const
{
    const char* off = std::getenv("XENU_NO_SHARED_FRAMES");
    if (off && off[0] != '\0' && std::strcmp(off, "0") != 0)
    {
        return false;
    }
    return !SyncReadbackForced();
}

void VideoHandler::SharedRingForD3D(Wrapper* wrapper, uint32_t width, uint32_t height)
{
#ifdef _WIN32
    if (!m_shared_checked)
    {
        m_shared_checked = true;
        if (!SharedFramesWanted())
        {
            m_shared_disabled = true;
            Log("[SharedFrames] off: XENU_NO_SHARED_FRAMES or XENU_SYNC_READBACK is set");
        }
    }
    if (m_shared_disabled || (m_rotation & 3u) != 0)
    {
        return;
    }
    D3D11Context* d11 = m_d3d11_ctx.get();
    D3D12Context* d12 = m_d3d12_ctx.get();
    auto gen = [&]() { return d11 ? d11->RingGeneration() : d12->RingGeneration(); };
    auto w = [&]() { return d11 ? d11->RingWidth() : d12->RingWidth(); };
    auto h = [&]() { return d11 ? d11->RingHeight() : d12->RingHeight(); };
    auto ring_bgra = [&]() { return d11 ? d11->RingBgra() : d12->RingBgra(); };
    // The ring is made for the format the core draws in, so wait for a frame.
    const int family = d11 ? d11->FrameFamily() : d12->FrameFamily();
    if (family < 0 || family > 1)
    {
        return;
    }
    const bool bgra = family == 1;

    // Godot's answer: it imported the slots (ring) or could not.
    std::optional<SharedFrameRing::Offer> answer;
    bool failed = false;
    std::shared_ptr<SharedFrameRing> ring;
    {
        std::lock_guard<std::mutex> lock(m_mailbox->mutex);
        if (m_mailbox->offer)
        {
            answer = m_mailbox->offer;
            m_mailbox->offer.reset();
            failed = m_mailbox->offer_failed;
        }
        ring = m_mailbox->ring;
    }
    if (answer && answer->generation == m_ring_requested)
    {
        if (failed || !ring || ring->Generation() != answer->generation)
        {
            m_shared_disabled = true;
            d11 ? d11->ReleaseRing() : d12->ReleaseRing();
            Log("[SharedFrames] off for this machine: Godot could not import the D3D textures");
            return;
        }
        d11 ? d11->ActivateRing(ring, answer->generation) : d12->ActivateRing(ring, answer->generation);
    }

    // A ring of another size or format: release it, and make one that fits.
    if (gen() != 0 && (w() != width || h() != height || ring_bgra() != bgra))
    {
        const uint32_t old = gen();
        d11 ? d11->ReleaseRing() : d12->ReleaseRing();
        wrapper->RunOnMainThread([this, old]() { RetireSharedRingOnMain(old); });
    }
    if (gen() == 0 &&
        !(m_ring_requested != 0 && m_ring_req_w == width && m_ring_req_h == height && m_ring_req_bgra == bgra))
    {
        std::array<void*, SharedFrameRing::kSlots> handles{};
        const bool made = d11 ? d11->CreateSharedSlots(width, height, bgra, handles)
                              : d12->CreateSharedSlots(width, height, bgra, handles);
        if (!made)
        {
            m_shared_disabled = true;
            Log("[SharedFrames] off for this machine: the D3D device would not share its textures");
            return;
        }
        const uint32_t generation = ++m_ring_counter;
        m_ring_requested = generation;
        m_ring_req_w = width;
        m_ring_req_h = height;
        m_ring_req_bgra = bgra;
        const SharedFrameRing::HandleKind kind =
            d11 ? SharedFrameRing::HandleKind::D3D11Texture : SharedFrameRing::HandleKind::D3D12Resource;
        std::shared_ptr<SharedRingMailbox> mailbox = m_mailbox;
        SharedFrameRing::OnRenderThread(
            [mailbox, generation, width, height, kind, handles, bgra]()
            {
                auto built = std::make_shared<SharedFrameRing>();
                const bool ok = built->BuildFromHandles(width, height, generation, kind, handles, bgra);
                // Importing an NT handle does not take it: close every one here.
                for (void* handle : handles)
                {
                    if (handle)
                    {
                        CloseHandle(static_cast<HANDLE>(handle));
                    }
                }
                if (Engine* engine = Engine::get_singleton())
                {
                    built->Tick(engine->get_frames_drawn());
                }
                SharedFrameRing::Offer answer;
                answer.generation = generation;
                answer.width = width;
                answer.height = height;
                std::lock_guard<std::mutex> lock(mailbox->mutex);
                if (ok)
                {
                    mailbox->ring = built;
                }
                mailbox->offer = answer;
                mailbox->offer_failed = !ok;
            });
    }
#else
    (void)wrapper;
    (void)width;
    (void)height;
#endif
}

void VideoHandler::ShowShared(Wrapper* wrapper, const std::shared_ptr<SharedFrameRing>& ring, int slot, uint32_t width,
                              uint32_t height)
{
    if (width != m_shared_frame_w || height != m_shared_frame_h)
    {
        m_shared_frame_w = width;
        m_shared_frame_h = height;
        EditGeometry(
            [&](VideoGeometry& g)
            {
                g.frame_width = width;
                g.frame_height = height;
            });
    }
    wrapper->RunOnMainThread(
        [this, ring, slot]()
        {
            std::shared_ptr<SharedFrameRing> current;
            {
                std::lock_guard<std::mutex> lock(m_mailbox->mutex);
                current = m_mailbox->ring;
            }
            if (!ring || ring != current)
            {
                if (ring)
                {
                    ring->Abandon(slot);
                }
                return;
            }
            ring->Show(slot);
            m_display_ring = ring;
            m_display_shared = true;
        });
}

void VideoHandler::RetireSharedRingOnMain(uint32_t generation)
{
    std::lock_guard<std::mutex> lock(m_mailbox->mutex);
    if (!m_mailbox->ring || m_mailbox->ring->Generation() != generation)
    {
        return;
    }
    if (m_display_ring == m_mailbox->ring)
    {
        // Back to the host-copied texture until the next ring shows a frame.
        m_display_shared = false;
        m_display_ring.reset();
    }
    m_mailbox->ring->Retire();
    m_mailbox->ring.reset();
}

void VideoHandler::MainTick()
{
    Engine* engine = Engine::get_singleton();
    if (!engine)
    {
        return;
    }
    const uint64_t frames = engine->get_frames_drawn();
    {
        std::lock_guard<std::mutex> lock(m_mailbox->mutex);
        if (m_mailbox->ring)
        {
            m_mailbox->ring->Tick(frames);
        }
    }
    SharedFrameRing::Reap(frames);
}

Ref<Texture2D> VideoHandler::GetTexture() const
{
    if (m_display_shared && m_display_ring)
    {
        Ref<Texture2D> shared = m_display_ring->Texture(m_display_ring->Shown());
        if (shared.is_valid())
        {
            return shared;
        }
    }
    return m_texture;
}

Ref<Image> VideoHandler::GetImage() const
{
    if (m_display_shared && m_display_ring)
    {
        // Never the stale host-copied image behind it: no thumbnail beats a
        // wrong one (it would be the last frame before the ring took over).
        return m_display_ring->ReadBack(m_display_ring->Shown());
    }
    return m_image;
}

bool VideoHandler::UsesGlReadback() const
{
#if defined(__APPLE__)
    return false;
#else
    if (!m_context_reset || m_vulkan_ctx)
    {
        return false;
    }
#ifdef _WIN32
    if (m_d3d11_ctx || m_d3d12_ctx)
    {
        return false;
    }
#endif
    switch (m_hw_context_type)
    {
    case RETRO_HW_CONTEXT_OPENGL:
    case RETRO_HW_CONTEXT_OPENGL_CORE:
    case RETRO_HW_CONTEXT_OPENGLES2:
    case RETRO_HW_CONTEXT_OPENGLES3:
    case RETRO_HW_CONTEXT_OPENGLES_VERSION:
        return true;
    default:
        return false;
    }
#endif
}

bool VideoHandler::GlContextCurrent() const
{
#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    return m_sdl_gl_context && SDL_GL_GetCurrentContext() == m_sdl_gl_context;
#elif defined(__ANDROID__)
    return m_egl_context != EGL_NO_CONTEXT && eglGetCurrentContext() == m_egl_context;
#else
    return false;
#endif
}

void VideoHandler::DestroyHwRenderContext()
{
    // Before the context goes: its buffers and fences die with it, but are
    // freed properly when this thread still has it current.
    m_gl_readback.Release(GlContextCurrent());

    // Destroy Vulkan context before platform-specific GL teardown.
    if (m_vulkan_ctx)
    {
        m_vulkan_ctx->Destroy();
        m_vulkan_ctx.reset();
    }

#ifdef _WIN32
    if (m_d3d11_ctx)
    {
        m_d3d11_ctx->Destroy();
        m_d3d11_ctx.reset();
    }
    if (m_d3d12_ctx)
    {
        m_d3d12_ctx->Destroy();
        m_d3d12_ctx.reset();
    }
#endif

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    if (m_sdl_gl_context)
    {
        SDL_GL_DestroyContext(m_sdl_gl_context);
        m_sdl_gl_context = nullptr;
    }

    if (m_sdl_window)
    {
        SDL_DestroyWindow(m_sdl_window);
        m_sdl_window = nullptr;
    }
#elif defined(__ANDROID__)
    if (m_egl_display != EGL_NO_DISPLAY)
    {
        eglMakeCurrent(m_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

        if (m_egl_context != EGL_NO_CONTEXT)
        {
            eglDestroyContext(m_egl_display, m_egl_context);
            m_egl_context = EGL_NO_CONTEXT;
        }

        if (m_egl_surface != EGL_NO_SURFACE)
        {
            eglDestroySurface(m_egl_display, m_egl_surface);
            m_egl_surface = EGL_NO_SURFACE;
        }

        eglTerminate(m_egl_display);
        m_egl_display = EGL_NO_DISPLAY;
    }
#endif
}

void VideoHandler::NotifyContextDestroy(bool preserve_callback)
{
    // Runs on the emulation thread, before retro_unload_game/retro_deinit,
    // while the GL/Vulkan context is still current on this thread. Matches
    // RetroArch's teardown order so cores can free API objects they own.
    if (m_context_active && m_context_destroy)
    {
        GuardCore("context_destroy", m_context_destroy);
    }
    m_context_active = false;
    if (!preserve_callback)
    {
        m_context_destroy = nullptr;
    }
}

bool VideoHandler::ReinitHwRenderContext(int32_t width, int32_t height)
{
    // Software-rendered cores have no frontend context to rebuild.
    if (!m_context_reset)
    {
        return true;
    }

    // The shared ring dies with the producer's context (its imports are freed
    // in DestroyHwRenderContext). Retire Godot's side too and forget the
    // request, or a rebuilt context of the same size never asks again and the
    // old ring is never freed. A late answer for the old request is then
    // stale (its generation no longer matches) and handed back.
    uint32_t ring_generation = m_gl_readback.RingGeneration();
    if (m_vulkan_ctx)
    {
        ring_generation = m_vulkan_ctx->RingGeneration();
    }
#ifdef _WIN32
    if (m_d3d11_ctx)
    {
        ring_generation = m_d3d11_ctx->RingGeneration();
    }
    if (m_d3d12_ctx)
    {
        ring_generation = m_d3d12_ctx->RingGeneration();
    }
#endif
    NotifyContextDestroy(true);
    DestroyHwRenderContext();
    if (ring_generation != 0 || m_ring_requested != 0)
    {
        Log("[SharedFrames] hardware context rebuilt at " + std::to_string(width) + "x" + std::to_string(height) +
            ": ring " + std::to_string(ring_generation) + " retired, a new one is asked for");
        if (ring_generation != 0)
        {
            if (Wrapper* wrapper = Wrapper::GetCurrentThreadWrapper())
            {
                wrapper->RunOnMainThread([this, ring_generation]() { RetireSharedRingOnMain(ring_generation); });
            }
        }
        m_ring_requested = 0;
    }
    return InitHwRenderContext(width, height);
}

bool VideoHandler::InitHwRenderContext(int32_t width, int32_t height)
{
    if (!m_context_reset)
    {
        Log("Software rendering: core requested no hardware context (" + std::to_string(width) + "x" +
            std::to_string(height) + ")");
        return true;
    }

#ifdef _WIN32
    if (m_hw_context_type == RETRO_HW_CONTEXT_D3D11)
    {
        if (m_d3d11_ctx)
        {
            return true;
        }
        Log("Creating D3D11 context...");
        m_d3d11_ctx = std::make_unique<D3D11Context>();
        uint8_t luid[8] = {};
        const bool share = SharedFramesWanted() && SharedFrameRing::GodotLuid(luid);
        if (!m_d3d11_ctx->Init(share ? luid : nullptr))
        {
            LogError("D3D11Context::Init failed.");
            m_d3d11_ctx.reset();
            return false;
        }
        GuardCore("context_reset", m_context_reset);
        m_context_active = true;
        return true;
    }

    if (m_hw_context_type == RETRO_HW_CONTEXT_D3D12)
    {
        if (m_d3d12_ctx)
        {
            return true;
        }
        Log("Creating D3D12 context...");
        m_d3d12_ctx = std::make_unique<D3D12Context>();
        uint8_t luid[8] = {};
        const bool share = SharedFramesWanted() && SharedFrameRing::GodotLuid(luid);
        if (!m_d3d12_ctx->Init(share ? luid : nullptr))
        {
            LogError("D3D12Context::Init failed.");
            m_d3d12_ctx.reset();
            return false;
        }
        GuardCore("context_reset", m_context_reset);
        m_context_active = true;
        return true;
    }
#endif

    // ---- Vulkan path (both platforms) ----
    if (m_hw_context_type == RETRO_HW_CONTEXT_VULKAN)
    {
        if (m_vulkan_ctx)
        {
            Log("Vulkan context already initialized, skipping.");
            return true;
        }
        Log("Creating Vulkan context...");
        m_vulkan_ctx = std::make_unique<VulkanContext>();
        // The frame size reaches the context now: it sizes the surface a core
        // like Dolphin builds its swapchain from, and therefore the size of the
        // frame it presents back. It used to be dropped here.
        if (!m_vulkan_ctx->Init(m_negotiation_iface, width, height))
        {
            LogError("VulkanContext::Init failed.");
            m_vulkan_ctx.reset();
            return false;
        }
        LogOK("Vulkan context created successfully.");
        GuardCore("context_reset", m_context_reset);
        m_context_active = true;
        return true;
    }

#if defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    Log("Creating OpenGL context...");

    if (!SDL_InitSubSystem(SDL_INIT_VIDEO))
    {
        LogError("Failed to initialize SDL video subsystem: " + std::string(SDL_GetError()));
        return false;
    }

    m_sdl_window = SDL_CreateWindow("Libretro OpenGL Window", width, height, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!m_sdl_window)
    {
        LogError("Failed to create SDL window: " + std::string(SDL_GetError()));
        return false;
    }

    m_sdl_gl_context = SDL_GL_CreateContext(m_sdl_window);
    if (!m_sdl_gl_context)
    {
        LogError("Failed to create SDL OpenGL context: " + std::string(SDL_GetError()));
        SDL_DestroyWindow(m_sdl_window);
        m_sdl_window = nullptr;
        return false;
    }

    LogOK("OpenGL context created successfully.");

    if (!SDL_GL_MakeCurrent(m_sdl_window, m_sdl_gl_context))
    {
        LogError("Failed to make OpenGL context current: " + std::string(SDL_GetError()));
        return false;
    }

    GuardCore("context_reset", m_context_reset);
    m_context_active = true;

    return true;
#elif defined(__ANDROID__)
    Log("Creating OpenGL ES context...");

    m_egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (m_egl_display == EGL_NO_DISPLAY)
    {
        LogError("Failed to get EGL display.");
        return false;
    }

    EGLint major, minor;
    if (!eglInitialize(m_egl_display, &major, &minor))
    {
        LogError("Failed to initialize EGL.");
        m_egl_display = EGL_NO_DISPLAY;
        return false;
    }

    Log("EGL version: " + std::to_string(major) + "." + std::to_string(minor));

    bool use_gles2 = (m_hw_context_type == RETRO_HW_CONTEXT_OPENGLES2);
    EGLint renderable_type = use_gles2 ? EGL_OPENGL_ES2_BIT : 0x00000040; // EGL_OPENGL_ES3_BIT_KHR
    EGLint context_version = use_gles2 ? 2 : 3;

    Log("Requesting GLES " + std::to_string(context_version) + " context");

    const EGLint config_attribs[] = {EGL_SURFACE_TYPE,
                                     EGL_PBUFFER_BIT,
                                     EGL_RENDERABLE_TYPE,
                                     renderable_type,
                                     EGL_RED_SIZE,
                                     8,
                                     EGL_GREEN_SIZE,
                                     8,
                                     EGL_BLUE_SIZE,
                                     8,
                                     EGL_ALPHA_SIZE,
                                     8,
                                     EGL_DEPTH_SIZE,
                                     16,
                                     EGL_STENCIL_SIZE,
                                     8,
                                     EGL_NONE};

    EGLConfig config;
    EGLint num_configs;
    if (!eglChooseConfig(m_egl_display, config_attribs, &config, 1, &num_configs) || num_configs == 0)
    {
        LogError("Failed to choose EGL config.");
        eglTerminate(m_egl_display);
        m_egl_display = EGL_NO_DISPLAY;
        return false;
    }

    const EGLint pbuffer_attribs[] = {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_NONE};

    m_egl_surface = eglCreatePbufferSurface(m_egl_display, config, pbuffer_attribs);
    if (m_egl_surface == EGL_NO_SURFACE)
    {
        LogError("Failed to create EGL pbuffer surface.");
        eglTerminate(m_egl_display);
        m_egl_display = EGL_NO_DISPLAY;
        return false;
    }

    const EGLint context_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, context_version, EGL_NONE};

    m_egl_context = eglCreateContext(m_egl_display, config, EGL_NO_CONTEXT, context_attribs);
    if (m_egl_context == EGL_NO_CONTEXT)
    {
        LogError("Failed to create EGL context.");
        eglDestroySurface(m_egl_display, m_egl_surface);
        m_egl_surface = EGL_NO_SURFACE;
        eglTerminate(m_egl_display);
        m_egl_display = EGL_NO_DISPLAY;
        return false;
    }

    if (!eglMakeCurrent(m_egl_display, m_egl_surface, m_egl_surface, m_egl_context))
    {
        LogError("Failed to make EGL context current.");
        eglDestroyContext(m_egl_display, m_egl_context);
        m_egl_context = EGL_NO_CONTEXT;
        eglDestroySurface(m_egl_display, m_egl_surface);
        m_egl_surface = EGL_NO_SURFACE;
        eglTerminate(m_egl_display);
        m_egl_display = EGL_NO_DISPLAY;
        return false;
    }

    LogOK("OpenGL ES context created successfully.");

    {
        const char* gl_version = reinterpret_cast<const char*>(glGetString(GL_VERSION));
        const char* gl_renderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
        const char* gl_glsl = reinterpret_cast<const char*>(glGetString(GL_SHADING_LANGUAGE_VERSION));
        Log(std::string("GL_VERSION: ") + (gl_version ? gl_version : "(null)"));
        Log(std::string("GL_RENDERER: ") + (gl_renderer ? gl_renderer : "(null)"));
        Log(std::string("GL_SHADING_LANGUAGE_VERSION: ") + (gl_glsl ? gl_glsl : "(null)"));

        EGLint surf_w = 0, surf_h = 0;
        eglQuerySurface(m_egl_display, m_egl_surface, EGL_WIDTH, &surf_w);
        eglQuerySurface(m_egl_display, m_egl_surface, EGL_HEIGHT, &surf_h);
        Log("Pbuffer surface: " + std::to_string(surf_w) + "x" + std::to_string(surf_h) + " (requested " +
            std::to_string(width) + "x" + std::to_string(height) + ")");
    }

    GuardCore("context_reset", m_context_reset);
    m_context_active = true;

    return true;
#else
    LogWarning("Hardware rendering is not supported on this platform.");
    return false;
#endif
}

void VideoHandler::SetImageFormat(Image::Format format)
{
    m_image_format = format;
}

bool VideoHandler::SetRotation(uint32_t rotation)
{
    if (rotation > 3)
    {
        LogError("Invalid libretro rotation: " + std::to_string(rotation));
        return false;
    }
    m_rotation = rotation;
    EditGeometry([&](VideoGeometry& g) { g.rotation = rotation; });
    return true;
}

bool VideoHandler::SetVideoViews(const retro_video_views* map)
{
    if (!map)
    {
        return false;
    }
    if (map->num_views > 0 && !map->views)
    {
        LogWarning("[Views] refused: " + std::to_string(map->num_views) + " views and no array");
        return false;
    }

    std::vector<VideoView> views;
    views.reserve(map->num_views);
    for (unsigned i = 0; i < map->num_views && i < kVideoViewsMax; ++i)
    {
        const retro_video_view& v = map->views[i];
        views.push_back({v.x, v.y, v.width, v.height, v.screen, v.eye, v.aspect_ratio});
    }
    if (map->num_views > kVideoViewsMax || !ValidateVideoViews(views))
    {
        LogWarning("[Views] refused an invalid map of " + std::to_string(map->num_views) + " views");
        return false;
    }

    std::lock_guard<std::mutex> lock(m_geometry_mutex);
    bool same = views.size() == m_views.size();
    for (size_t i = 0; same && i < views.size(); ++i)
    {
        const VideoView& a = views[i];
        const VideoView& b = m_views[i];
        same = a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height && a.screen == b.screen &&
               a.eye == b.eye && a.aspect == b.aspect;
    }
    if (same)
    {
        return true; // the core resends every retro_run; only a change is news
    }

    std::string desc;
    for (const VideoView& v : views)
    {
        desc += " [screen " + std::to_string(v.screen) + " eye " + std::to_string(v.eye) + " " + std::to_string(v.x) +
                "," + std::to_string(v.y) + " " + std::to_string(v.width) + "x" + std::to_string(v.height) + "]";
    }
    LogWarning("[Views] map of " + std::to_string(views.size()) + " views:" + (desc.empty() ? " cleared" : desc));

    m_views = std::move(views);
    m_geometry_serial.fetch_add(1, std::memory_order_release);
    return true;
}

bool VideoHandler::GetVideoViewsStatus(unsigned* status) const
{
    if (!status)
    {
        return false;
    }
    // Presented as screens in the room; no stereo pairs, no head tracking.
    // XENU_NO_VIDEO_VIEWS=1 answers "not presented": a probe's control leg.
    static const bool s_off = []
    {
        const char* v = std::getenv("XENU_NO_VIDEO_VIEWS");
        return v && *v && *v != '0';
    }();
    *status = s_off ? 0u : RETRO_VIDEO_VIEWS_STATUS_PRESENTS;
    return true;
}

std::vector<VideoView> VideoHandler::GetVideoViews() const
{
    std::lock_guard<std::mutex> lock(m_geometry_mutex);
    if (m_views.empty())
    {
        return {};
    }
    if (m_geometry.rotation != 0)
    {
        if (!m_logged_rotated_views)
        {
            m_logged_rotated_views = true;
            LogWarning("[Views] frame is rotated; showing it whole, the map is not rotated per view");
        }
        return {};
    }
    if (!VideoViewsFit(m_views, m_geometry.frame_width, m_geometry.frame_height))
    {
        return {};
    }
    return m_views;
}

VideoGeometry VideoHandler::GetGeometry() const
{
    std::lock_guard<std::mutex> lock(m_geometry_mutex);
    return m_geometry;
}

bool VideoHandler::GetOverscan(bool* overscan)
{
    if (!overscan)
    {
        LogError("Passed null pointer for overscan.");
        return false;
    }

    // bool, as libretro.h declares it: writing an int32 here zeroed the three
    // bytes after a core's flag -- in Beetle Lynx the low byte of its
    // input_state_cb, which became the poll callback and read every button as 0.
    *overscan = false;
    return true;
}

bool VideoHandler::GetCanDupe(bool* can_dupe)
{
    if (!can_dupe)
    {
        LogError("Passed null pointer for can_dupe.");
        return false;
    }

    *can_dupe = true;
    return true;
}

bool VideoHandler::SetPixelFormat(const retro_pixel_format* pixel_format)
{
    if (!pixel_format)
    {
        return false;
    }

    auto pf = *pixel_format;

    switch (pf)
    {
    case RETRO_PIXEL_FORMAT_0RGB1555:
        Log("Using RETRO_PIXEL_FORMAT_0RGB1555");
        break;
    case RETRO_PIXEL_FORMAT_XRGB8888:
        Log("Using RETRO_PIXEL_FORMAT_XRGB8888");
        break;
    case RETRO_PIXEL_FORMAT_RGB565:
        Log("Using RETRO_PIXEL_FORMAT_RGB565");
        break;
    case RETRO_PIXEL_FORMAT_UNKNOWN:
    default:
        LogError("Unhandled pixel format: " + std::to_string(pf));
        return false;
    }

    m_pixel_format = pf;
    return true;
}

bool VideoHandler::SetGeometry(const retro_game_geometry* geometry)
{
    if (!geometry)
    {
        return true;
    }

    // The shape is handed up to GDScript (VideoGeometry / GetVideoGeometry), which
    // is what a screen needs to be the right shape: the frame's pixels are not.
    EditGeometry(
        [&](VideoGeometry& g)
        {
            g.base_width = geometry->base_width;
            g.base_height = geometry->base_height;
            g.core_aspect = geometry->aspect_ratio;
        });

    // A core may re-report unchanged geometry repeatedly (azahar does so when the
    // R button toggles its layout), which produced an identical log each time.
    // Only log when the geometry actually changes.
    if (geometry->base_width != m_last_geom_w || geometry->base_height != m_last_geom_h ||
        geometry->aspect_ratio != m_last_geom_aspect)
    {
        m_last_geom_w = geometry->base_width;
        m_last_geom_h = geometry->base_height;
        m_last_geom_aspect = geometry->aspect_ratio;

        Log(std::to_string(geometry->base_width) + "x" + std::to_string(geometry->base_height) + " @ " +
            std::to_string(geometry->max_width) + "x" + std::to_string(geometry->max_height) +
            " (aspect ratio: " + std::to_string(geometry->aspect_ratio) + ")");
    }

    return true;
}

bool VideoHandler::SetHwRender(retro_hw_render_callback* hw_render_callback)
{
    if (!hw_render_callback)
    {
        LogError("Passed null retro_hw_render_callback");
        return false;
    }

    Log("Setting hardware render callback...");

    Log("Context type: " + std::to_string(hw_render_callback->context_type));

    // Logged, not acted on. Every GL core here declares bottom-left, which is
    // the GL default and what the readback assumes; it is worth printing
    // because a core that ever declares otherwise would make an upside-down
    // picture explainable in one line instead of a rebuild.
    Log(std::string("Declared frame origin: ") + (hw_render_callback->bottom_left_origin ? "bottom-left" : "top-left"));

    bool supported = false;
    switch (hw_render_callback->context_type)
    {
#if defined(__ANDROID__)
    case RETRO_HW_CONTEXT_OPENGLES2:
    case RETRO_HW_CONTEXT_OPENGLES3:
    case RETRO_HW_CONTEXT_OPENGLES_VERSION:
#elif defined(_WIN32) || (defined(__linux__) && !defined(__ANDROID__))
    case RETRO_HW_CONTEXT_OPENGL:
    case RETRO_HW_CONTEXT_OPENGL_CORE:
#endif
#ifdef _WIN32
    case RETRO_HW_CONTEXT_D3D11:
    case RETRO_HW_CONTEXT_D3D12:
#endif
    case RETRO_HW_CONTEXT_VULKAN:
        supported = true;
        break;
    default:
        break;
    }

    if (!supported)
    {
        LogError("Unsupported context type: " + std::to_string(hw_render_callback->context_type));
        return false;
    }

    m_context_reset = hw_render_callback->context_reset;
    m_context_destroy = hw_render_callback->context_destroy;
    m_hw_context_type = hw_render_callback->context_type;
    m_hw_version_major = hw_render_callback->version_major;
    m_hw_version_minor = hw_render_callback->version_minor;

    hw_render_callback->get_current_framebuffer = VideoHandler::HwRenderGetCurrentFramebuffer;
    hw_render_callback->get_proc_address = VideoHandler::HwRenderGetProcAddress;

    // Vulkan context creation is deferred to InitHwRenderContext (called from
    // EmulationThreadLoop after retro_load_game returns).  Cores like Dolphin
    // call SET_HW_RENDER *before* SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE,
    // so the negotiation interface is not yet available here.

    return true;
}

bool VideoHandler::SetSharedContext() const
{
    switch (m_hw_context_type)
    {
    case RETRO_HW_CONTEXT_OPENGL:
    case RETRO_HW_CONTEXT_OPENGL_CORE:
    case RETRO_HW_CONTEXT_OPENGLES2:
    case RETRO_HW_CONTEXT_OPENGLES3:
    case RETRO_HW_CONTEXT_OPENGLES_VERSION:
        Log("Shared context granted for context type: " + std::to_string(m_hw_context_type));
        m_shared_context_granted = true;
        return true;
    default:
        return false;
    }
}

bool VideoHandler::GetPreferredHwRender(retro_hw_context_type* hw_context_type) const
{
    if (!hw_context_type)
    {
        return false;
    }

#ifdef __APPLE__
    // Metal is not a libretro context type. MoltenVK is the native macOS
    // hardware path, so never advertise a preference that this build cannot
    // create even if another platform left a process-wide override behind.
    *hw_context_type = RETRO_HW_CONTEXT_VULKAN;
    return true;
#endif

    // Vulkan unless GDScript asked for something else. Cores that support the
    // answer select it; the rest fall back to their own order via SET_HW_RENDER.
    *hw_context_type = GetPreferredHwRenderType();
    return true;
}

void VideoHandler::CreateTexture(int32_t width, int32_t height, Image::Format image_format, PackedByteArray pixel_data,
                                 bool flip_y)
{
    m_display_shared = false; // a host-copied frame: show it, not the ring
    m_image.instantiate();
    m_image->create(width, height, false, image_format);
    m_image->set_data(width, height, false, image_format, pixel_data);
    if (flip_y)
    {
        m_image->flip_y();
    }

    // A NEW texture object, which is why a display samples GetTexture() per frame
    // rather than holding on to what it got.
    m_texture = ImageTexture::create_from_image(m_image);
}

godot::Dictionary VideoHandler::GetTransferStats() const
{
    Dictionary result;
    result["enabled"] = m_transfer_stats.enabled.load(std::memory_order_relaxed);
    static constexpr const char* names[] = {"readback_total", "readback_wait", "readback_copy", "texture_update"};
    for (int i = 0; i < VideoTransferStats::STAGE_COUNT; ++i)
    {
        const auto& counter = m_transfer_stats.stages[i];
        Dictionary stage;
        stage["calls"] = static_cast<int64_t>(counter.calls.load(std::memory_order_acquire));
        stage["total_ms"] = counter.total_ns.load(std::memory_order_relaxed) / 1e6;
        stage["max_ms"] = counter.max_ns.load(std::memory_order_relaxed) / 1e6;
        result[names[i]] = stage;
    }
    // Hardware frames that stay on the GPU: pictures the core drew, and those no slot was free for, never shown.
    std::lock_guard<std::mutex> lock(m_mailbox->mutex);
    if (m_mailbox->ring)
    {
        Dictionary shared;
        shared["slots"] = SharedFrameRing::kSlots;
        shared["pictures"] = static_cast<int64_t>(m_mailbox->ring->Asked());
        shared["no_slot"] = static_cast<int64_t>(m_mailbox->ring->Refused());
        result["shared_ring"] = shared;
    }
    return result;
}

void VideoHandler::UpdateTexture(PackedByteArray pixel_data, int32_t width, int32_t height, bool flip_y)
{
    if (m_image.is_null())
    {
        return;
    }

    // Judged against the image, using the size these pixels were captured at.
    // A frame queued before a resolution change no longer describes the image
    // it lands on; the CreateTexture behind it in the queue is the one that
    // resizes, so drop this rather than push 640x480 bytes at a 256x240 image.
    if (width != m_image->get_width() || height != m_image->get_height())
    {
        return;
    }

    m_display_shared = false; // a host-copied frame: show it, not the ring
    VideoTransferTimer upload_timer(&m_transfer_stats, VideoTransferStats::TEXTURE_UPDATE);
    m_image->set_data(width, height, false, m_image->get_format(), pixel_data);
    if (flip_y)
    {
        m_image->flip_y();
    }

    if (!m_image->is_empty() && m_texture.is_valid())
    {
        m_texture->update(m_image);
    }
}
}
