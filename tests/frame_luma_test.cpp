#include "FrameLuma.hpp"
#include <cassert>
#include <cmath>
#include <iostream>
#include <vector>

using namespace Xenu;

static bool near(float a, float b)
{
    return std::fabs(a - b) < 0.01f;
}

int main()
{
    // XRGB8888: black, white, and the NES's $2A green (about 0x4C, 0xDC, 0x48).
    const uint32_t w = 256, h = 240;
    std::vector<uint32_t> px(w * h, 0x00000000u);
    assert(near(FrameMeanLuma(px.data(), FrameLumaFormat::XRGB8888, w, h, w * 4), 0.0f));
    std::fill(px.begin(), px.end(), 0x00FFFFFFu);
    assert(near(FrameMeanLuma(px.data(), FrameLumaFormat::XRGB8888, w, h, w * 4), 1.0f));
    std::fill(px.begin(), px.end(), 0x004CDC48u);
    const float green = FrameMeanLuma(px.data(), FrameLumaFormat::XRGB8888, w, h, w * 4);
    assert(green > 0.5f && green < 0.7f);

    // A pitch wider than the row: the padding (white) must never be read.
    const uint32_t pitch_px = w + 32;
    std::vector<uint32_t> padded(pitch_px * h, 0x00FFFFFFu);
    for (uint32_t y = 0; y < h; ++y)
    {
        for (uint32_t x = 0; x < w; ++x)
        {
            padded[y * pitch_px + x] = 0;
        }
    }
    assert(near(FrameMeanLuma(padded.data(), FrameLumaFormat::XRGB8888, w, h, pitch_px * 4), 0.0f));

    // Half the screen bright: the mean is half (the grid spans the picture).
    std::fill(px.begin(), px.end(), 0u);
    for (uint32_t y = 0; y < h / 2; ++y)
    {
        for (uint32_t x = 0; x < w; ++x)
        {
            px[y * w + x] = 0x00FFFFFFu;
        }
    }
    assert(near(FrameMeanLuma(px.data(), FrameLumaFormat::XRGB8888, w, h, w * 4), 0.5f));

    // RGB565 and 1555 white.
    std::vector<uint16_t> p16(w * h, 0xFFFF);
    assert(near(FrameMeanLuma(p16.data(), FrameLumaFormat::RGB565, w, h, w * 2), 1.0f));
    std::fill(p16.begin(), p16.end(), 0x7FFF);
    assert(near(FrameMeanLuma(p16.data(), FrameLumaFormat::XRGB1555, w, h, w * 2), 1.0f));
    assert(FrameMeanLuma(nullptr, FrameLumaFormat::RGB565, w, h, w * 2) < 0.0f);

    // The ring: nothing queued while unarmed; repeats carry the last value;
    // overflow drops the oldest.
    FrameLumaRing ring;
    ring.Push(0.5f);
    assert(ring.Take().empty());
    ring.SetArmed(true);
    ring.Push(0.1f);
    ring.PushRepeat();
    ring.Push(0.9f);
    auto got = ring.Take();
    assert(got.size() == 3 && near(got[0], 0.1f) && near(got[1], 0.1f) && near(got[2], 0.9f));
    assert(ring.Take().empty());
    for (size_t i = 0; i < FrameLumaRing::CAPACITY + 5; ++i)
    {
        ring.Push(static_cast<float>(i));
    }
    got = ring.Take();
    assert(got.size() == FrameLumaRing::CAPACITY && got.front() == 5.0f);
    assert(ring.Dropped() == 5);
    ring.SetArmed(false);
    ring.Push(1.0f);
    assert(ring.Take().empty());

    std::cout << "frame luma: formats, pitch, half screen, ring repeat/overflow passed\n";
}
