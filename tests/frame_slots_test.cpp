#include "FrameSlots.hpp"
#include <cstdio>
#include <deque>

using namespace Xenu;

static int g_failures = 0;

static void check(bool ok, const char* what)
{
    std::printf("  %s %s\n", ok ? "ok  " : "FAIL", what);
    g_failures += ok ? 0 : 1;
}

struct Outcome
{
    double lost;  ///< share of the core's pictures that had no slot
    bool rewrote; ///< a slot was handed out while the display could still be reading it
    double shown_a_second;
};

/// A minute of a core and a display, each on its own clock, as the ring is driven: every picture is posted one
/// core frame after its slot was taken (the copy is asynchronous), and the display shows what is posted at the
/// start of its next frame. `kMargin` is SharedFrameRing's FramesInFlightMargin().
template <int N> static Outcome Run(double core_fps, double display_hz)
{
    constexpr uint64_t kMargin = 4;
    FrameSlots<N> slots;
    slots.Reset();
    std::deque<int> posted;
    int copying = -1;
    uint64_t drawn = 0;
    uint64_t last_drawn_with[N] = {};
    bool rewrote = false;
    uint64_t shown = 0;
    const double seconds = 60.0;
    double core_at = 0.0031; // out of step, and drifting through every phase
    double display_at = 0.0;
    while (core_at < seconds || display_at < seconds)
    {
        if (core_at < display_at)
        {
            if (copying >= 0)
            {
                posted.push_back(copying);
            }
            copying = slots.Acquire();
            if (copying >= 0 && last_drawn_with[copying] != 0 && drawn < last_drawn_with[copying] + kMargin - 1)
            {
                rewrote = true;
            }
            core_at += 1.0 / core_fps;
            continue;
        }
        slots.Tick(drawn);
        while (!posted.empty())
        {
            slots.Show(posted.front(), kMargin);
            posted.pop_front();
            if (posted.empty())
            {
                ++shown;
            }
        }
        ++drawn;
        if (slots.Shown() >= 0)
        {
            last_drawn_with[slots.Shown()] = drawn;
        }
        display_at += 1.0 / display_hz;
    }
    return {static_cast<double>(slots.Refused()) / static_cast<double>(slots.Asked()), rewrote, shown / seconds};
}

int main()
{
    // What shipped: half of a 60 fps core's pictures had nowhere to go on a 72 Hz headset.
    const Outcome four = Run<4>(60.0, 72.0);
    std::printf("  4 slots, 60 fps on 72 Hz: %.0f%% lost, %.1f shown a second\n", four.lost * 100.0,
                four.shown_a_second);
    check(four.lost > 0.3, "four slots lose a third or more (the fault, so that this test can see it)");

    const double rates[][2] = {{60.0, 72.0}, {59.94, 72.0}, {50.0, 72.0}, {60.0, 90.0}, {60.0, 120.0},
                               {60.0, 60.0}, {59.83, 60.0}, {30.0, 72.0}, {60.0, 80.0}, {71.9, 72.0}};
    for (const auto& r : rates)
    {
        const Outcome seven = Run<7>(r[0], r[1]);
        char line[128];
        std::snprintf(line, sizeof line, "7 slots, %.2f fps on %.0f Hz: none lost, %.1f shown a second", r[0], r[1],
                      seven.shown_a_second);
        check(seven.lost == 0.0 && !seven.rewrote, line);
    }

    // A display slower than the core (36 Hz, a headset at half rate) cannot show every picture, so what counts is
    // that each of its frames has a new one. Of two pictures in one frame the first was never drawn, and is free at
    // once.
    const Outcome slow = Run<7>(60.0, 36.0);
    std::printf("  7 slots, 60 fps on 36 Hz: %.1f%% had no slot, %.2f shown a second\n", slow.lost * 100.0,
                slow.shown_a_second);
    check(!slow.rewrote && slow.shown_a_second > 35.9, "7 slots, 60 fps on 36 Hz: a new picture every display frame");

    // A core that runs away is meant to lose pictures, and must still never write over one in use.
    const Outcome fast = Run<7>(430.0, 72.0);
    check(!fast.rewrote && fast.shown_a_second > 60.0,
          "a core far faster than the display never writes over one in use");

    // By hand: the margin is honored to the frame, and a slot given back is free at once.
    FrameSlots<2> two;
    two.Reset();
    two.Tick(10);
    const int a = two.Acquire();
    const int b = two.Acquire();
    check(a >= 0 && b >= 0 && a != b && two.Acquire() == -1, "a slot is taken once");
    two.Show(a, 4);
    two.Tick(11);
    two.Show(b, 4);
    two.Tick(14);
    check(two.Acquire() == -1, "a replaced picture is kept for all of its margin");
    two.Tick(15);
    check(two.Acquire() == a, "and free on the frame after");
    two.Abandon(a);
    check(two.Acquire() == a, "a slot given back is free at once");

    std::printf("%s\n", g_failures == 0 ? "PASS" : "FAIL");
    return g_failures == 0 ? 0 : 1;
}
