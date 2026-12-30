#pragma once

// How bright each emulated frame is, frame by frame.
//
// Nintendo's R.O.B. is told what to do by the picture itself: one bit per
// vertical sync, a black screen a 0 and a bright one a 1. Reading that back
// from the texture the room draws does not work: the room draws at 72 or 90 Hz
// and reads a texture back late, so frames are skipped or seen twice and bits
// with them. So the brightness is taken here, on the emulation thread, from
// every frame the core hands over, and queued for the main thread to drain.
//
// Header-only and Godot-free so tests/frame_luma_test.cpp can hold it.

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <vector>

namespace Xenu
{

/// Pixel layouts a software frame can arrive in (libretro's retro_pixel_format
/// values, restated so this header needs no libretro.h).
enum class FrameLumaFormat : int
{
    XRGB1555 = 0,
    XRGB8888 = 1,
    RGB565 = 2,
};

/// Mean luma (Rec. 601 weights, 0..1) of a software frame, from a grid of
/// GRID_W x GRID_H samples spread over the whole picture. R.O.B.'s flashes fill
/// the screen, so a sparse grid tells a black frame from a bright one at a few
/// hundred reads a frame. Returns -1 for a frame it cannot read.
inline float FrameMeanLuma(const void* data, FrameLumaFormat format, uint32_t width, uint32_t height, size_t pitch)
{
    constexpr uint32_t GRID_W = 24;
    constexpr uint32_t GRID_H = 18;
    if (!data || width == 0 || height == 0 || pitch == 0)
    {
        return -1.0f;
    }
    const uint8_t* base = static_cast<const uint8_t*>(data);
    double sum = 0.0;
    uint32_t n = 0;
    for (uint32_t gy = 0; gy < GRID_H; ++gy)
    {
        // Sample at the middle of each grid cell.
        const uint32_t y = static_cast<uint32_t>((static_cast<uint64_t>(gy) * 2 + 1) * height / (GRID_H * 2));
        const uint8_t* row = base + static_cast<size_t>(y) * pitch;
        for (uint32_t gx = 0; gx < GRID_W; ++gx)
        {
            const uint32_t x = static_cast<uint32_t>((static_cast<uint64_t>(gx) * 2 + 1) * width / (GRID_W * 2));
            float r, g, b;
            switch (format)
            {
            case FrameLumaFormat::XRGB8888:
            {
                const uint32_t p = reinterpret_cast<const uint32_t*>(row)[x];
                r = ((p >> 16) & 0xFF) / 255.0f;
                g = ((p >> 8) & 0xFF) / 255.0f;
                b = (p & 0xFF) / 255.0f;
                break;
            }
            case FrameLumaFormat::RGB565:
            {
                const uint16_t p = reinterpret_cast<const uint16_t*>(row)[x];
                r = ((p >> 11) & 0x1F) / 31.0f;
                g = ((p >> 5) & 0x3F) / 63.0f;
                b = (p & 0x1F) / 31.0f;
                break;
            }
            case FrameLumaFormat::XRGB1555:
            {
                const uint16_t p = reinterpret_cast<const uint16_t*>(row)[x];
                r = ((p >> 10) & 0x1F) / 31.0f;
                g = ((p >> 5) & 0x1F) / 31.0f;
                b = (p & 0x1F) / 31.0f;
                break;
            }
            default:
                return -1.0f;
            }
            sum += 0.299 * r + 0.587 * g + 0.114 * b;
            ++n;
        }
    }
    return n ? static_cast<float>(sum / n) : -1.0f;
}

/// The queue between the emulation thread (Push, once a frame while armed) and
/// the main thread (Take). Bounded: a watcher that stops draining loses the
/// OLDEST values, never blocks the core.
class FrameLumaRing
{
  public:
    static constexpr size_t CAPACITY = 1024;

    void SetArmed(bool armed)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Idempotent: a watcher re-arms every frame it is looking, and that
        // must not throw away what is queued.
        if (m_armed == armed)
        {
            return;
        }
        m_armed = armed;
        m_values.clear();
        m_last = -1.0f;
    }

    bool IsArmed() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_armed;
    }

    /// A new frame's brightness. A negative value is "unreadable" and is
    /// queued as such, so the frame still counts as a bit time.
    void Push(float luma)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_armed)
        {
            return;
        }
        m_last = luma;
        Append(luma);
    }

    /// A duplicated frame ("show the last one"): the screen still shows the
    /// last picture for this vsync, so it is that picture's brightness again.
    void PushRepeat()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_armed)
        {
            return;
        }
        Append(m_last);
    }

    std::vector<float> Take()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::vector<float> out(m_values.begin(), m_values.end());
        m_values.clear();
        return out;
    }

    uint64_t Dropped() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_dropped;
    }

  private:
    void Append(float luma)
    {
        if (m_values.size() >= CAPACITY)
        {
            m_values.pop_front();
            ++m_dropped;
        }
        m_values.push_back(luma);
    }

    mutable std::mutex m_mutex;
    std::deque<float> m_values;
    float m_last = -1.0f;
    bool m_armed = false;
    uint64_t m_dropped = 0;
};

} // namespace Xenu
