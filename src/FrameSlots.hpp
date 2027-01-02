#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace Xenu
{
/// Which of a ring's pictures may be written into: SharedFrameRing's bookkeeping, kept apart from it so that it
/// is tested without Godot (tests/frame_slots_test.cpp).
///
/// Show/Tick on the MAIN thread, Acquire on the EMULATION thread, Abandon on either.
template <int N> class FrameSlots
{
  public:
    static constexpr int kCount = N;

    /// Nothing posted, nothing shown, nothing counted.
    void Reset()
    {
        for (std::atomic<uint64_t>& from : m_free_from)
        {
            from.store(0, std::memory_order_release);
        }
        m_shown = -1;
        m_asked.store(0, std::memory_order_relaxed);
        m_refused.store(0, std::memory_order_relaxed);
    }

    /// The display's frame count, once a frame, before that frame's Show.
    void Tick(uint64_t frames_drawn) { m_frames_drawn.store(frames_drawn, std::memory_order_release); }
    uint64_t FramesDrawn() const { return m_frames_drawn.load(std::memory_order_acquire); }

    /// A slot nothing is reading and nothing will read, busy from here on; -1 when there is none.
    int Acquire()
    {
        m_asked.fetch_add(1, std::memory_order_relaxed);
        const uint64_t now = FramesDrawn();
        for (int i = 0; i < N; ++i)
        {
            uint64_t from = m_free_from[i].load(std::memory_order_acquire);
            if (from != kBusy && now >= from &&
                m_free_from[i].compare_exchange_strong(from, kBusy, std::memory_order_acq_rel))
            {
                return i;
            }
        }
        m_refused.fetch_add(1, std::memory_order_relaxed);
        return -1;
    }

    /// Give back a slot that was never shown.
    void Abandon(int slot)
    {
        if (slot >= 0 && slot < N)
        {
            m_free_from[slot].store(0, std::memory_order_release);
        }
    }

    /// `slot` is the picture now. The one before it is free once `margin` more frames have been drawn, or at once
    /// when this same frame had put it up: nothing was drawn with it.
    void Show(int slot, uint64_t margin)
    {
        if (slot < 0 || slot >= N)
        {
            return;
        }
        const uint64_t now = FramesDrawn();
        const int previous = m_shown;
        const bool drawn = m_shown_at != now;
        m_shown = slot;
        m_shown_at = now;
        m_free_from[slot].store(kBusy, std::memory_order_release);
        if (previous >= 0 && previous != slot)
        {
            m_free_from[previous].store(drawn ? now + margin : 0, std::memory_order_release);
        }
    }

    int Shown() const { return m_shown; }

    /// Pictures a slot was asked for, and those that got none and were never seen.
    uint64_t Asked() const { return m_asked.load(std::memory_order_relaxed); }
    uint64_t Refused() const { return m_refused.load(std::memory_order_relaxed); }

  private:
    static constexpr uint64_t kBusy = ~0ull;
    /// Frame count from which a slot is free; kBusy while written, posted or shown.
    std::array<std::atomic<uint64_t>, N> m_free_from{};
    std::atomic<uint64_t> m_frames_drawn{0};
    std::atomic<uint64_t> m_asked{0};
    std::atomic<uint64_t> m_refused{0};
    int m_shown = -1;
    uint64_t m_shown_at = 0;
};
} // namespace Xenu
