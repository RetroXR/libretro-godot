// Standalone harness for LinkCoordinator (link interface v1). Build and run
// with tests/run_tests.py.
//
// Stubs the per-thread wrapper lookup and the logger, so the bus runs with no
// Godot and no core. Machines are fake, never-dereferenced Wrapper pointers.
// Each "core" here keeps the v1 rules: a frame-start advance, advances that ask
// no further than the frame's end, a frame-end publish, all inside
// FrameStart/FrameEnd as the emulation thread brackets retro_run.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <mutex>
#include <set>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Debug.hpp"
#include "LinkCoordinator.hpp"

namespace Xenu
{
thread_local Wrapper* g_test_current = nullptr;
Wrapper* CurrentThreadWrapper()
{
    return g_test_current;
}
void SwitchThreadWrapper(Wrapper* w)
{
    g_test_current = w;
}

void Debug::Log_(const std::string&, const char*) {}
void Debug::LogOK_(const std::string&, const char*) {}
void Debug::LogWarning_(const std::string&, const char*) {}
void Debug::LogError_(const std::string& m, const char* c)
{
    std::printf("      [log] %s: %s\n", c, m.c_str());
}
}

using Xenu::LinkCoordinator;
using Xenu::Wrapper;

static int g_failures = 0;
static uintptr_t g_next_fake = 0x10000;

static void Check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        ++g_failures;
    }
}

static Wrapper* Fake()
{
    return reinterpret_cast<Wrapper*>(g_next_fake += 0x10);
}

static const uint64_t HZ = 16777216;
static const uint64_t SPAN = 280896; // a GBA frame
static const uint64_t GRAIN = 4096;

static retro_link_port_t* Attach(Wrapper* w, unsigned port, const char* protocol = "gba-sio", uint64_t hz = HZ)
{
    Xenu::g_test_current = w;
    retro_link_interface iface{};
    iface.interface_version = RETRO_LINK_INTERFACE_VERSION;
    if (!LinkCoordinator::Get().Environment(w, &iface))
    {
        return nullptr;
    }
    return iface.attach(port, protocol, hz);
}

/// One console's frames on one port: the grants it got, in order.
struct Machine
{
    Wrapper* w = nullptr;
    retro_link_port_t* h = nullptr;
    uint64_t tick = 0;
    std::vector<uint64_t> grants;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> got;
    // Sends one byte, stamped at the promise, on these frames.
    std::vector<int> send_on;
    std::mt19937 rng;
    bool jitter = false;
    // Sends only to answer: one byte back for each message it is handed.
    bool answers = false;

    void Drain()
    {
        auto& c = LinkCoordinator::Get();
        for (;;)
        {
            uint8_t buf[64];
            size_t len = sizeof(buf);
            uint64_t at = 0;
            if (!c.Recv(h, &at, nullptr, buf, &len))
            {
                break;
            }
            got.emplace_back(at, std::vector<uint8_t>(buf, buf + len));
            if (answers)
            {
                const uint8_t b = static_cast<uint8_t>(buf[0] + 100);
                c.Send(h, std::max(tick + GRAIN, at), RETRO_LINK_BROADCAST, &b, 1);
            }
        }
    }

    void Frame(int index)
    {
        auto& c = LinkCoordinator::Get();
        Xenu::g_test_current = w;
        c.FrameStart(w);
        const uint64_t end = tick + SPAN;
        grants.push_back(c.Advance(h, tick, tick + GRAIN, tick, nullptr));
        Drain();
        bool sent = false;
        while (tick < end)
        {
            if (jitter && rng() % 8 == 0)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % 100));
            }
            if (!sent && std::find(send_on.begin(), send_on.end(), index) != send_on.end())
            {
                const uint8_t b = static_cast<uint8_t>(index);
                c.Send(h, tick + GRAIN, RETRO_LINK_BROADCAST, &b, 1);
                sent = true;
            }
            const uint64_t want = std::min(tick + GRAIN, end);
            const uint64_t g = c.Advance(h, tick, tick + GRAIN, want, nullptr);
            grants.push_back(g);
            Drain();
            tick = (g == RETRO_LINK_UNBOUNDED) ? want : std::min(std::max(g, tick), end);
        }
        c.Advance(h, end, end + GRAIN, end, nullptr);
        Drain();
        c.FrameEnd(w);
    }
};

static bool RunAll(std::vector<Machine*> ms, int frames)
{
    std::atomic<bool> done{false};
    bool timed_out = false;
    std::vector<std::thread> threads;
    for (Machine* m : ms)
    {
        threads.emplace_back(
            [m, frames]
            {
                for (int f = 0; f < frames; ++f)
                {
                    m->Frame(f);
                }
            });
    }
    std::thread watch(
        [&]
        {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (!done.load())
            {
                if (std::chrono::steady_clock::now() > deadline)
                {
                    timed_out = true;
                    for (Machine* m : ms)
                    {
                        LinkCoordinator::Get().DropOwner(m->w);
                    }
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    for (auto& t : threads)
    {
        t.join();
    }
    done = true;
    watch.join();
    return !timed_out;
}

static void TestHandshake()
{
    std::printf("T1 handshake and a port on its own\n");
    Wrapper* a = Fake();
    retro_link_port_info info{0, "gba-sio", "Link port", HZ, 4, RETRO_LINK_PORT_SHARED_MEDIUM, 0};
    const retro_link_port_info* list[] = {&info, nullptr};
    retro_link_interface iface{};
    iface.interface_version = 7;
    iface.ports = list;
    Xenu::g_test_current = a;
    Check(LinkCoordinator::Get().Environment(a, &iface), "env 109 answers");
    Check(iface.interface_version == RETRO_LINK_INTERFACE_VERSION, "version is lowered to ours");
    Check(iface.send_msg && iface.recv_msg && iface.advance_multi && iface.peek, "every v1 function is set");
    Check(iface.attach(0, "gba-sio", HZ / 2) == nullptr, "an attach the list does not name is refused");
    retro_link_port_t* h = iface.attach(0, "gba-sio", HZ);
    Check(h != nullptr, "an attach the list names succeeds");
    Check(iface.attach(0, "gba-sio", HZ) == h, "re-attaching gives the same handle");
    unsigned n = 9;
    Check(iface.peers(h, &n) == -1 && n == 0, "cabled to nothing");
    LinkCoordinator::Get().FrameStart(a);
    Check(iface.advance(h, 0, GRAIN, GRAIN, nullptr) == RETRO_LINK_UNBOUNDED, "unbounded with nothing cabled");
    LinkCoordinator::Get().FrameEnd(a);
    LinkCoordinator::Get().DropOwner(a);
    Check(iface.peers(h, &n) == -1, "a dropped machine's handle answers as not attached");
}

static std::vector<uint64_t> Pair(bool jitter, std::vector<std::pair<uint64_t, std::vector<uint8_t>>>* got_b, bool* ok)
{
    Machine a, b;
    a.w = Fake();
    b.w = Fake();
    a.h = Attach(a.w, 0);
    b.h = Attach(b.w, 0);
    LinkCoordinator::Get().Connect(a.w, 0, b.w, 0);
    a.jitter = b.jitter = jitter;
    a.rng.seed(1);
    b.rng.seed(2);
    a.send_on = {3, 4, 10};
    *ok = RunAll({&a, &b}, 16);
    if (got_b)
    {
        *got_b = b.got;
    }
    std::vector<uint64_t> all = a.grants;
    all.insert(all.end(), b.grants.begin(), b.grants.end());
    LinkCoordinator::Get().DropOwner(a.w);
    LinkCoordinator::Get().DropOwner(b.w);
    return all;
}

static void TestPair()
{
    std::printf("T2 two cabled machines, frame by frame\n");
    bool ok = false;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> got;
    const std::vector<uint64_t> base = Pair(false, &got, &ok);
    Check(ok, "no deadlock");
    bool bounded = false;
    for (uint64_t g : base)
    {
        bounded = bounded || g != RETRO_LINK_UNBOUNDED;
    }
    Check(bounded, "the cable bounds them");
    Check(got.size() == 3, "every message arrives once");
    bool landed = got.size() == 3;
    for (auto& m : got)
    {
        landed = landed && m.second.size() == 1 && m.first == m.second[0] * SPAN + GRAIN;
    }
    Check(landed, "each lands at the tick it was stamped");

    bool same = true;
    for (int run = 0; run < 8 && same; ++run)
    {
        bool r_ok = false;
        same = Pair(true, nullptr, &r_ok) == base && r_ok;
    }
    Check(same, "8 jittered runs give the same grants");
}

static void TestSeating()
{
    std::printf("T3 bus indexes follow the room's seating\n");
    Wrapper* a = Fake();
    Wrapper* b = Fake();
    Wrapper* c = Fake();
    retro_link_port_t* ha = Attach(a, 0);
    retro_link_port_t* hb = Attach(b, 0);
    retro_link_port_t* hc = Attach(c, 0);
    // Seated c, a, b: c holds the purple end.
    Check(LinkCoordinator::Get().ConnectGroup({{c, 0}, {a, 0}, {b, 0}}), "a chain of three");
    // Membership is seen at each console's edge.
    for (Wrapper* w : {a, b, c})
    {
        LinkCoordinator::Get().FrameStart(w);
        LinkCoordinator::Get().FrameEnd(w);
    }
    unsigned n = 0;
    const int ic = LinkCoordinator::Get().Peers(hc, &n);
    const int ia = LinkCoordinator::Get().Peers(ha, nullptr);
    const int ib = LinkCoordinator::Get().Peers(hb, nullptr);
    Check(n == 3, "three on the bus");
    Check(ic == 0 && ia == 1 && ib == 2, "player order is the seating, not the order they started");
    for (Wrapper* w : {a, b, c})
    {
        LinkCoordinator::Get().DropOwner(w);
    }
}

static void TestDropReleases()
{
    std::printf("T4 a machine switched off lets its peer go\n");
    Machine a, b;
    a.w = Fake();
    b.w = Fake();
    a.h = Attach(a.w, 0);
    b.h = Attach(b.w, 0);
    LinkCoordinator::Get().Connect(a.w, 0, b.w, 0);
    std::atomic<bool> finished{false};
    std::thread t(
        [&]
        {
            for (int f = 0; f < 8; ++f)
            {
                a.Frame(f);
            }
            finished = true;
        });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    Check(!finished.load(), "alone it waits for the other machine");
    LinkCoordinator::Get().DropOwner(b.w);
    t.join();
    Check(finished.load(), "and runs on once that machine is gone");
    LinkCoordinator::Get().DropOwner(a.w);
}

static void TestMulti()
{
    std::printf("T5 advance_multi across two wires\n");
    Wrapper* hub = Fake();
    Wrapper* x = Fake();
    Wrapper* y = Fake();
    retro_link_port_t* h0 = Attach(hub, 0, "gb-sio", 8388608);
    retro_link_port_t* h1 = Attach(hub, 1, "gbc-ir", 8388608);
    retro_link_port_t* hx = Attach(x, 0, "gb-sio", 8388608);
    retro_link_port_t* hy = Attach(y, 1, "gbc-ir", 8388608);
    LinkCoordinator::Get().Connect(hub, 0, x, 0);
    LinkCoordinator::Get().Connect(hub, 1, y, 1);
    const link_bus_counts before = LinkCoordinator::Get().BusCounts(hub);
    const uint64_t span = 140448;
    std::atomic<int> left{3};
    auto one = [&](Wrapper* w, retro_link_port_t* h)
    {
        Xenu::g_test_current = w;
        uint64_t t = 0;
        for (int f = 0; f < 6; ++f)
        {
            LinkCoordinator::Get().FrameStart(w);
            const uint64_t end = t + span;
            LinkCoordinator::Get().Advance(h, t, t + 2048, t, nullptr);
            while (t < end)
            {
                const uint64_t want = std::min(t + 2048, end);
                const uint64_t g = LinkCoordinator::Get().Advance(h, t, t + 2048, want, nullptr);
                t = g == RETRO_LINK_UNBOUNDED ? want : std::min(std::max(g, t), end);
            }
            LinkCoordinator::Get().Advance(h, end, end + 2048, end, nullptr);
            LinkCoordinator::Get().FrameEnd(w);
        }
        --left;
    };
    auto two = [&]
    {
        Xenu::g_test_current = hub;
        uint64_t t = 0;
        for (int f = 0; f < 6; ++f)
        {
            LinkCoordinator::Get().FrameStart(hub);
            const uint64_t end = t + span;
            retro_link_wait w0{}, w1{};
            w0.handle = h0;
            w1.handle = h1;
            retro_link_wait* list[] = {&w0, &w1};
            auto adv = [&](uint64_t local, uint64_t req)
            {
                w0.local_tick = w1.local_tick = local;
                w0.safe_tick = w1.safe_tick = local + 2048;
                w0.request_tick = w1.request_tick = req;
                w0.wake_flags = w1.wake_flags = RETRO_LINK_WAKE_NONE;
                LinkCoordinator::Get().AdvanceMulti(list, 2);
                return std::min(w0.grant, w1.grant);
            };
            adv(t, t);
            while (t < end)
            {
                const uint64_t want = std::min(t + 2048, end);
                const uint64_t g = adv(t, want);
                t = g == RETRO_LINK_UNBOUNDED ? want : std::min(std::max(g, t), end);
            }
            adv(end, end);
            LinkCoordinator::Get().FrameEnd(hub);
        }
        --left;
    };
    std::thread ta(one, x, hx), tb(one, y, hy), tc(two);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (left.load() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool ok = left.load() == 0;
    if (!ok)
    {
        for (Wrapper* w : {hub, x, y})
        {
            LinkCoordinator::Get().DropOwner(w);
        }
    }
    ta.join();
    tb.join();
    tc.join();
    Check(ok, "a console on two wires runs with both peers");
    const link_bus_counts counts = LinkCoordinator::Get().BusCounts(hub);
    Check(counts.left_out == before.left_out && counts.skipped_publish == before.skipped_publish &&
              counts.misplaced_call == before.misplaced_call,
          "no breaches");
    for (Wrapper* w : {hub, x, y})
    {
        LinkCoordinator::Get().DropOwner(w);
    }
}

static void TestDomainState()
{
    std::printf("T6 a netplay group's bus saves and loads\n");
    int key = 0;
    Machine a, b;
    a.w = Fake();
    b.w = Fake();
    LinkCoordinator::Get().SetDomain(a.w, &key);
    LinkCoordinator::Get().SetDomain(b.w, &key);
    a.h = Attach(a.w, 0);
    b.h = Attach(b.w, 0);
    LinkCoordinator::Get().Connect(a.w, 0, b.w, 0);
    a.send_on = {2};
    Check(RunAll({&a, &b}, 2), "two frames");
    std::vector<uint8_t> blob;
    Check(LinkCoordinator::Get().SaveDomain(&key, blob) && !blob.empty(), "saved at a common edge");
    const uint64_t ta = a.tick, tb = b.tick;
    Check(RunAll({&a, &b}, 3), "ran on");
    const size_t got_before = b.got.size();
    Check(LinkCoordinator::Get().LoadDomain(&key, blob), "loaded");
    a.tick = ta;
    b.tick = tb;
    b.got.clear();
    // Frame 2 again: the message sent in it arrives again.
    a.send_on = {0};
    Check(RunAll({&a, &b}, 1), "ran the frame again");
    Check(got_before == 1 && b.got.size() == 1, "the replayed frame carries its message");
    LinkCoordinator::Get().DropOwner(a.w);
    LinkCoordinator::Get().DropOwner(b.w);
}

static void TestSlotsReused()
{
    std::printf("T7 console slots come back\n");
    bool all = true;
    for (unsigned i = 0; i < LinkCoordinator::DOMAIN_CONSOLES * 2; ++i)
    {
        Wrapper* w = Fake();
        all = all && Attach(w, 0) != nullptr;
        LinkCoordinator::Get().DropOwner(w);
    }
    Check(all, "twice as many machines as slots, one after another");
}

// ── Co-scheduling ───────────────────────────────────────────────────────────

/// A machine whose frames go through RunFrame, as the emulation thread's do,
/// on any number of ports: a hub (a GameCube with four GBAs) advances them all.
struct CoMachine
{
    Wrapper* w = nullptr;
    LinkCoordinator::Affinity affinity = LinkCoordinator::Affinity::Free;
    std::vector<retro_link_port_t*> hs;
    uint64_t tick = 0;
    int frame = 0;
    int frames = 0;
    std::vector<uint64_t> grants;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> got;
    std::vector<int> send_on;
    std::vector<std::thread::id> ran_on; ///< the thread each frame ran on
    std::thread::id own;                 ///< its emulation thread
    std::mt19937 rng;
    bool jitter = false;
    bool wrapper_ok = true; ///< CurrentThreadWrapper was this machine throughout
    std::atomic<bool> stop{false};
    std::atomic<bool> finished{false};

    void Drain()
    {
        for (retro_link_port_t* h : hs)
        {
            for (;;)
            {
                uint8_t buf[64];
                size_t len = sizeof(buf);
                uint64_t at = 0;
                if (!LinkCoordinator::Get().Recv(h, &at, nullptr, buf, &len))
                {
                    break;
                }
                got.emplace_back(at, std::vector<uint8_t>(buf, buf + len));
            }
        }
    }

    uint64_t Adv(uint64_t local, uint64_t req)
    {
        std::vector<retro_link_wait> ws(hs.size());
        std::vector<retro_link_wait*> list;
        for (size_t i = 0; i < hs.size(); ++i)
        {
            ws[i].handle = hs[i];
            ws[i].local_tick = local;
            ws[i].safe_tick = local + GRAIN;
            ws[i].request_tick = req;
            ws[i].wake_flags = RETRO_LINK_WAKE_NONE;
            list.push_back(&ws[i]);
        }
        LinkCoordinator::Get().AdvanceMulti(list.data(), static_cast<unsigned>(list.size()));
        wrapper_ok = wrapper_ok && Xenu::CurrentThreadWrapper() == w;
        uint64_t g = RETRO_LINK_UNBOUNDED;
        for (auto& e : ws)
        {
            g = std::min(g, e.grant);
        }
        return g;
    }

    /// Ports to attach inside the first frame, as Dolphin does, rather than before.
    std::vector<unsigned> attach_in_frame;

    void Body()
    {
        wrapper_ok = wrapper_ok && Xenu::CurrentThreadWrapper() == w;
        for (unsigned port : attach_in_frame)
        {
            hs.push_back(Attach(w, port));
        }
        attach_in_frame.clear();
        ran_on.push_back(std::this_thread::get_id());
        const uint64_t end = tick + SPAN;
        grants.push_back(Adv(tick, tick));
        Drain();
        bool sent = false;
        while (tick < end)
        {
            // A busy stretch, not a sleep: co-scheduled, every machine's frame
            // shares one thread, and a sleep of a few microseconds is a
            // millisecond or more on Windows.
            if (jitter && rng() % 8 == 0)
            {
                const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(rng() % 100);
                while (std::chrono::steady_clock::now() < until)
                {
                }
            }
            if (!sent && std::find(send_on.begin(), send_on.end(), frame) != send_on.end())
            {
                const uint8_t b = static_cast<uint8_t>(frame);
                for (retro_link_port_t* h : hs)
                {
                    LinkCoordinator::Get().Send(h, tick + GRAIN, RETRO_LINK_BROADCAST, &b, 1);
                }
                sent = true;
            }
            const uint64_t want = std::min(tick + GRAIN, end);
            const uint64_t g = Adv(tick, want);
            grants.push_back(g);
            Drain();
            tick = (g == RETRO_LINK_UNBOUNDED) ? want : std::min(std::max(g, tick), end);
        }
        Adv(end, end);
        Drain();
        ++frame;
    }

    static void Run(void* user) { static_cast<CoMachine*>(user)->Body(); }

    /// The emulation thread: its own pacing between frames, the frame through
    /// RunFrame, and LeaveCosched on the way out.
    int start_delay_us = 0; ///< host time before the machine is switched on

    void Loop()
    {
        if (start_delay_us)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(start_delay_us));
        }
        Xenu::g_test_current = w;
        own = std::this_thread::get_id();
        while (frame < frames && !stop.load())
        {
            if (jitter && rng() % 4 == 0)
            {
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % 200));
            }
            LinkCoordinator::Get().RunFrame(w, &CoMachine::Run, this, affinity);
        }
        LinkCoordinator::Get().LeaveCosched(w);
        finished = true;
    }
};

/// Fails the run rather than hanging it.
struct Watchdog
{
    std::atomic<bool> done{false};
    std::thread t;
    explicit Watchdog(const char* what, int seconds = 20)
        : t(
              [this, what, seconds]
              {
                  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
                  while (!done.load())
                  {
                      if (std::chrono::steady_clock::now() > deadline)
                      {
                          std::printf("  FAIL  hung: %s\n", what);
                          std::fflush(stdout);
                          std::_Exit(3);
                      }
                      std::this_thread::sleep_for(std::chrono::milliseconds(5));
                  }
              })
    {
    }
    ~Watchdog()
    {
        done = true;
        t.join();
    }
};

/// n machines in a star: machine 0 has a port per peer, each peer one port.
/// Machine 0 is Bound when `hub_bound` (a GameCube), and leads.
static std::vector<std::unique_ptr<CoMachine>> MakeStar(unsigned n, bool hub_bound, bool jitter, int frames,
                                                        unsigned seed)
{
    std::vector<std::unique_ptr<CoMachine>> ms;
    for (unsigned i = 0; i < n; ++i)
    {
        ms.push_back(std::make_unique<CoMachine>());
        CoMachine& m = *ms.back();
        m.w = Fake();
        m.frames = frames;
        m.jitter = jitter;
        m.rng.seed(seed * 31 + i);
        m.affinity = (i == 0 && hub_bound) ? LinkCoordinator::Affinity::Bound : LinkCoordinator::Affinity::Free;
    }
    for (unsigned i = 1; i < n; ++i)
    {
        ms[0]->hs.push_back(Attach(ms[0]->w, i - 1));
        ms[i]->hs.push_back(Attach(ms[i]->w, 0));
        LinkCoordinator::Get().Connect(ms[0]->w, i - 1, ms[i]->w, 0);
    }
    ms[0]->send_on = {3, 9, 20};
    for (unsigned i = 1; i < n; ++i)
    {
        ms[i]->send_on = {static_cast<int>(2 + i), 15};
    }
    return ms;
}

struct StarResult
{
    std::vector<std::vector<uint64_t>> grants;
    std::vector<std::vector<std::pair<uint64_t, std::vector<uint8_t>>>> got;
    bool wrapper_ok = true;
    bool members_on_leader = true; ///< every member's last frames ran on the leader's thread
    bool leader_on_own = true;     ///< every leader frame ran on its own thread
    uint64_t switches = 0;
    uint64_t parks = 0;
};

static StarResult RunStar(unsigned n, bool hub_bound, bool jitter, bool cosched, int frames, unsigned seed)
{
    LinkCoordinator::Get().SetCoschedEnabled(cosched);
    LinkCoordinator::Get().ResetCounters();
    auto ms = MakeStar(n, hub_bound, jitter, frames, seed);
    {
        Watchdog dog("a co-scheduled star");
        std::vector<std::thread> ts;
        for (auto& m : ms)
        {
            ts.emplace_back([&m] { m->Loop(); });
        }
        for (auto& t : ts)
        {
            t.join();
        }
    }
    StarResult r;
    // The leader: the Bound hub, else the lowest bus index, which is machine 0
    // too (it attached first).
    const std::thread::id leader = ms[0]->own;
    for (unsigned i = 0; i < n; ++i)
    {
        CoMachine& m = *ms[i];
        r.grants.push_back(m.grants);
        r.got.push_back(m.got);
        r.wrapper_ok = r.wrapper_ok && m.wrapper_ok;
        if (i == 0)
        {
            for (auto id : m.ran_on)
            {
                r.leader_on_own = r.leader_on_own && id == m.own;
            }
        }
        else if (m.ran_on.size() > 4)
        {
            for (size_t f = m.ran_on.size() - 4; f < m.ran_on.size() - 1; ++f)
            {
                r.members_on_leader = r.members_on_leader && m.ran_on[f] == leader;
            }
        }
    }
    const auto counters = LinkCoordinator::Get().CountersSnapshot();
    r.switches = counters.co_switches;
    r.parks = counters.co_parks;
    for (auto& m : ms)
    {
        LinkCoordinator::Get().DropOwner(m->w);
    }
    LinkCoordinator::Get().SetCoschedEnabled(true);
    return r;
}

static void TestCoschedStar(unsigned n, bool hub_bound, const char* title)
{
    std::printf("%s\n", title);
    const int frames = 40;
    const StarResult threads = RunStar(n, hub_bound, false, false, frames, 1);
    Check(threads.switches == 0, "with co-scheduling off, nothing switches");
    const StarResult co = RunStar(n, hub_bound, false, true, frames, 1);
    Check(co.switches > 0 && co.parks > 0, "co-scheduled: members switch and park on the leader's thread");
    Check(co.members_on_leader, "every member's frames run on the leader's thread");
    Check(co.leader_on_own, "the leader's frames run on its own thread");
    Check(co.wrapper_ok, "CurrentThreadWrapper is the running machine on every switch");
    bool bounded = false;
    for (uint64_t g : co.grants[0])
    {
        bounded = bounded || g != RETRO_LINK_UNBOUNDED;
    }
    Check(bounded, "the cables bound them");
    Check(co.grants == threads.grants, "the same grants as one thread per machine");
    Check(co.got == threads.got, "the same messages, at the same ticks");
    size_t msgs = 0;
    for (auto& g : co.got)
    {
        msgs += g.size();
    }
    Check(msgs > 0, "messages arrive");
    bool same = true;
    for (unsigned run = 0; run < 6 && same; ++run)
    {
        const StarResult j = RunStar(n, hub_bound, true, true, frames, 100 + run);
        same = j.grants == threads.grants && j.got == threads.got && j.wrapper_ok;
    }
    Check(same, "6 jittered co-scheduled runs give the same grants and messages");
}

/// Stops machine `victim` part way, as StopEmulationThread does: its loop is
/// told to stop, then its ports are dropped. Everyone else runs to the end.
static void TestCoschedTeardown(unsigned n, unsigned victim, const char* title)
{
    std::printf("%s\n", title);
    LinkCoordinator::Get().ResetCounters();
    auto ms = MakeStar(n, true, true, 400, 7 + victim);
    bool ok = true;
    {
        Watchdog dog(title);
        std::vector<std::thread> ts;
        for (auto& m : ms)
        {
            ts.emplace_back([&m] { m->Loop(); });
        }
        // Mid-run, and very likely mid-frame.
        while (ms[victim]->frame < 30)
        {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        ms[victim]->stop = true;
        LinkCoordinator::Get().DropOwner(ms[victim]->w);
        ts[victim].join();
        ok = ok && ms[victim]->finished.load();
        for (size_t i = 0; i < ts.size(); ++i)
        {
            if (i != victim)
            {
                ts[i].join();
            }
        }
    }
    const auto counters = LinkCoordinator::Get().CountersSnapshot();
    Check(ok && counters.co_switches > 0, "the stopped machine's thread leaves");
    bool rest = true;
    for (unsigned i = 0; i < n; ++i)
    {
        if (i != victim)
        {
            rest = rest && ms[i]->frame == ms[i]->frames && ms[i]->wrapper_ok;
        }
    }
    Check(rest, "every other machine runs all its frames");
    for (auto& m : ms)
    {
        LinkCoordinator::Get().DropOwner(m->w);
    }
}

static void TestCoschedStopAll()
{
    std::printf("T12 a co-scheduled group stopped all at once, mid-frame\n");
    auto ms = MakeStar(5, true, true, 100000, 99);
    Watchdog dog("stop all");
    std::vector<std::thread> ts;
    for (auto& m : ms)
    {
        ts.emplace_back([&m] { m->Loop(); });
    }
    while (ms[3]->frame < 20)
    {
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    // In the order the room happens to stop them.
    for (unsigned i : {2u, 0u, 4u, 1u, 3u})
    {
        ms[i]->stop = true;
        LinkCoordinator::Get().DropOwner(ms[i]->w);
    }
    for (auto& t : ts)
    {
        t.join();
    }
    bool all = true;
    for (auto& m : ms)
    {
        all = all && m->finished.load();
    }
    Check(all, "every thread leaves");
}

static void TestCoschedTwoBound()
{
    std::printf("T13 two machines bound to their own threads are not co-scheduled\n");
    LinkCoordinator::Get().ResetCounters();
    auto ms = MakeStar(2, true, false, 20, 3);
    ms[1]->affinity = LinkCoordinator::Affinity::Bound;
    {
        Watchdog dog("two bound");
        std::vector<std::thread> ts;
        for (auto& m : ms)
        {
            ts.emplace_back([&m] { m->Loop(); });
        }
        for (auto& t : ts)
        {
            t.join();
        }
    }
    const auto counters = LinkCoordinator::Get().CountersSnapshot();
    Check(counters.groups == 0 && counters.co_switches == 0, "each runs on its own thread");
    Check(ms[0]->frame == 20 && ms[1]->frame == 20, "and both run");
    for (auto& m : ms)
    {
        LinkCoordinator::Get().DropOwner(m->w);
    }
}

/// A hub that attaches inside its first frame (as Dolphin does) and four
/// machines that attach before theirs, switched on at staggered host times.
static StarResult RunStaggered(bool barrier, unsigned seed)
{
    LinkCoordinator::Get().SetPowerOnBarrier(barrier);
    std::mt19937 rng(seed);
    const unsigned n = 5;
    const int frames = 30;
    std::vector<std::unique_ptr<CoMachine>> ms;
    for (unsigned i = 0; i < n; ++i)
    {
        ms.push_back(std::make_unique<CoMachine>());
        CoMachine& m = *ms.back();
        m.w = Fake();
        // The hub's first frame, in which it attaches, is before its place on
        // the bus: one more, so it reaches the others' last edge.
        m.frames = i == 0 ? frames + 1 : frames;
        m.rng.seed(seed * 7 + i);
        m.affinity = i == 0 ? LinkCoordinator::Affinity::Bound : LinkCoordinator::Affinity::Free;
        // The hub comes up last, as Dolphin does, after the others may have run.
        m.start_delay_us = i == 0 ? 20000 + static_cast<int>(rng() % 20000) : static_cast<int>(rng() % 5000);
    }
    // The room's cables, before anything runs; the hub's ports attach later.
    for (unsigned i = 1; i < n; ++i)
    {
        ms[i]->hs.push_back(Attach(ms[i]->w, 0));
        LinkCoordinator::Get().Connect(ms[0]->w, i - 1, ms[i]->w, 0);
        ms[0]->attach_in_frame.push_back(i - 1);
    }
    ms[0]->send_on = {3, 9, 20};
    for (unsigned i = 1; i < n; ++i)
    {
        ms[i]->send_on = {static_cast<int>(2 + i), 15};
    }
    {
        Watchdog dog("staggered power-on");
        std::vector<std::thread> ts;
        // Without the barrier the machines' bus times differ in length: each is
        // switched off when it is done, so none waits on one that has stopped.
        for (auto& m : ms)
        {
            ts.emplace_back(
                [&m, barrier]
                {
                    m->Loop();
                    if (!barrier)
                    {
                        LinkCoordinator::Get().DropOwner(m->w);
                    }
                });
        }
        for (auto& t : ts)
        {
            t.join();
        }
    }
    StarResult r;
    for (auto& m : ms)
    {
        r.grants.push_back(m->grants);
        r.got.push_back(m->got);
        LinkCoordinator::Get().DropOwner(m->w);
    }
    LinkCoordinator::Get().SetPowerOnBarrier(true);
    return r;
}

static void TestPowerOnBarrier()
{
    std::printf("T14 cabled machines switched on at staggered host times start together\n");
    const StarResult first = RunStaggered(true, 1);
    bool bounded = false;
    for (uint64_t g : first.grants[1])
    {
        bounded = bounded || g != RETRO_LINK_UNBOUNDED;
    }
    Check(bounded, "the hub bounds the others from their first frame");
    bool same = true;
    for (unsigned run = 2; run < 8 && same; ++run)
    {
        const StarResult r = RunStaggered(true, run);
        same = r.grants == first.grants && r.got == first.got;
    }
    Check(same, "6 more staggered starts give the same grants and messages");
    bool differs = false;
    for (unsigned run = 1; run < 4 && !differs; ++run)
    {
        const StarResult r = RunStaggered(false, run);
        differs = r.grants != first.grants || r.got != first.got;
    }
    Check(differs, "without the barrier, a staggered start changes them");
}

static void TestPowerOnPeerNeverAttaches()
{
    std::printf("T15 a cabled peer that never attaches holds a machine only so long\n");
    CoMachine a;
    a.w = Fake();
    a.frames = 3;
    Wrapper* ghost = Fake();
    a.hs.push_back(Attach(a.w, 0));
    // Cabled to a machine whose core never takes the link interface.
    LinkCoordinator::Get().Connect(a.w, 0, ghost, 0);
    {
        Watchdog dog("peer never attaches", 30);
        std::thread t([&a] { a.Loop(); });
        t.join();
    }
    Check(a.frame == 3, "it starts anyway, after the hold limit");
    LinkCoordinator::Get().DropOwner(a.w);
    LinkCoordinator::Get().DropOwner(ghost);

    CoMachine b;
    b.w = Fake();
    b.frames = 3;
    Wrapper* gone = Fake();
    b.hs.push_back(Attach(b.w, 0));
    LinkCoordinator::Get().Connect(b.w, 0, gone, 0);
    LinkCoordinator::Get().DropOwner(gone);
    const auto t0 = std::chrono::steady_clock::now();
    {
        Watchdog dog("peer gone", 30);
        std::thread t([&b] { b.Loop(); });
        t.join();
    }
    const auto ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    Check(b.frame == 3 && ms < 200, "a peer that is gone is not waited for");
    LinkCoordinator::Get().DropOwner(b.w);
}

/// Attaches as the real cores do: a GameCube lead joins two ports and no more,
/// so a cable left over from a machine that is gone keeps the next one off.
static retro_link_port_t* AttachLimited(Wrapper* w, unsigned port, const char* protocol)
{
    retro_link_port_info joy[4];
    const retro_link_port_info* list[5] = {};
    unsigned n = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        joy[i] = retro_link_port_info{};
        joy[i].port = i;
        joy[i].protocol_id = "gba-joy";
        joy[i].clock_rate = HZ;
        joy[i].max_ports = 2;
        list[n++] = &joy[i];
    }
    Xenu::g_test_current = w;
    retro_link_interface iface{};
    iface.interface_version = RETRO_LINK_INTERFACE_VERSION;
    iface.ports = list;
    if (!LinkCoordinator::Get().Environment(w, &iface))
    {
        return nullptr;
    }
    return iface.attach(port, protocol, HZ);
}

/// The room's calls for four GBAs on a GameCube, machines switched off and on:
/// a power change pulls each of its cables and puts it back (GcGbaCable), before
/// the core attaches on its own thread.
struct Room
{
    static constexpr unsigned GBAS = 4;
    static constexpr unsigned JOY = 1; // a GBA's port for a GameCube lead
    Wrapper* w[GBAS + 1];
    std::unique_ptr<CoMachine> m[GBAS + 1];
    std::thread t[GBAS + 1];

    Room()
    {
        for (auto& e : w)
        {
            e = Fake();
        }
    }
    void Recable(unsigned i)
    {
        auto& c = LinkCoordinator::Get();
        for (unsigned g = 1; g <= GBAS; ++g)
        {
            if (i == 0 || i == g)
            {
                c.Disconnect(w[0], g - 1);
                c.Disconnect(w[g], JOY);
                c.Connect(w[0], g - 1, w[g], JOY);
            }
        }
    }
    void On(unsigned i)
    {
        m[i] = std::make_unique<CoMachine>();
        CoMachine& e = *m[i];
        e.w = w[i];
        e.frames = 1 << 30;
        e.affinity = i == 0 ? LinkCoordinator::Affinity::Bound : LinkCoordinator::Affinity::Free;
        Recable(i);
        t[i] = std::thread(
            [&e, i]
            {
                if (i == 0)
                {
                    for (unsigned g = 0; g < GBAS; ++g)
                    {
                        e.hs.push_back(AttachLimited(e.w, g, "gba-joy"));
                    }
                }
                else
                {
                    e.hs.push_back(AttachLimited(e.w, JOY, "gba-joy"));
                }
                e.Loop();
                LinkCoordinator::Get().DropOwner(e.w); // retro_unload_game
            });
    }
    void Off(unsigned i, bool recable_first)
    {
        m[i]->stop = true;
        LinkCoordinator::Get().DropOwner(w[i]);
        if (recable_first)
        {
            Recable(i); // the room moves before the thread has left
        }
        t[i].join();
        if (!recable_first)
        {
            Recable(i);
        }
    }
    /// Every GBA's frames come to run on the GameCube's thread.
    bool Grouped(int ms)
    {
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < until)
        {
            unsigned in = 0;
            for (unsigned g = 1; g <= GBAS; ++g)
            {
                in += LinkCoordinator::Get().LeaderOf(w[g]) == w[0];
            }
            if (in == GBAS)
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (unsigned g = 1; g <= GBAS; ++g)
        {
            unsigned a = 0, b = 0;
            LinkCoordinator::Get().PeersFor(w[0], g - 1, &a);
            LinkCoordinator::Get().PeersFor(w[g], JOY, &b);
            std::printf("      GBA %u: %s, frame %d, %u and %u peers\n", g,
                        LinkCoordinator::Get().LeaderOf(w[g]) == w[0] ? "grouped" : "ALONE", m[g]->frame, a, b);
        }
        return false;
    }
};

/// Two GBAs come back on each other's console index: each is cabled to its own
/// GameCube port, and none to the other's.
static void TestSlotsSwapped()
{
    std::printf("T0 two machines switched off come back on each other's index\n");
    auto& c = LinkCoordinator::Get();
    Wrapper* hub = Fake();
    Wrapper* a = Fake();
    Wrapper* b = Fake();
    for (unsigned p = 0; p < 2; ++p)
    {
        AttachLimited(hub, p, "gba-joy");
    }
    for (Wrapper* w : {a, b})
    {
        AttachLimited(w, 1, "gba-joy");
    }
    c.Connect(hub, 0, a, 1);
    c.Connect(hub, 1, b, 1);
    const auto edges = [&](std::vector<Wrapper*> ws)
    {
        for (int f = 0; f < 3; ++f)
        {
            for (Wrapper* w : ws)
            {
                c.FrameStart(w);
                c.FrameEnd(w);
            }
        }
    };
    const auto cabled = [&](Wrapper* w, unsigned hub_port)
    {
        unsigned x = 0, y = 0;
        c.PeersFor(w, 1, &x);
        c.PeersFor(hub, hub_port, &y);
        return x == 2 && y == 2;
    };
    edges({hub, a, b});
    Check(cabled(a, 0) && cabled(b, 1), "cabled at first");
    c.DropOwner(a);
    c.DropOwner(b);
    edges({hub});
    AttachLimited(b, 1, "gba-joy"); // the lowest index free, which was a's
    c.Connect(hub, 1, b, 1);
    edges({hub, b});
    unsigned n = 0;
    c.PeersFor(hub, 0, &n);
    Check(cabled(b, 1), "the first one back is on its own GameCube port");
    Check(n < 2, "and not on the other's");
    AttachLimited(a, 1, "gba-joy");
    c.Connect(hub, 0, a, 1);
    edges({hub, a, b});
    Check(cabled(a, 0) && cabled(b, 1), "both are back on their own ports");
    for (Wrapper* w : {hub, a, b})
    {
        c.DropOwner(w);
    }
}

static void TestPowerCycledRoom()
{
    std::printf("T16 four GBAs on a GameCube, switched off and on, all share its thread again\n");
    Watchdog dog("a power-cycled room", 120);
    for (bool recable_first : {false, true})
    {
        Room r;
        for (unsigned g = 1; g <= 4; ++g)
        {
            r.On(g);
        }
        r.On(0);
        Check(r.Grouped(5000), "GBAs first, then the GameCube");
        for (unsigned g = 1; g <= 4; ++g)
        {
            r.Off(g, recable_first);
        }
        for (unsigned g = 1; g <= 4; ++g)
        {
            r.On(g);
        }
        Check(r.Grouped(5000), "GBAs switched off and on under a running GameCube");
        r.Off(0, recable_first);
        r.On(0);
        Check(r.Grouped(5000), "the GameCube switched off and on");
        for (unsigned i : {2u, 3u, 1u, 4u, 0u})
        {
            r.Off(i, recable_first);
        }
        r.On(0);
        for (unsigned g = 1; g <= 4; ++g)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            r.On(g);
        }
        Check(r.Grouped(5000), "the GameCube first, then each GBA");
        for (unsigned i = 0; i <= 4; ++i)
        {
            r.Off(i, recable_first);
        }
    }
}

// ── A port that only answers (RETRO_LINK_PORT_REPLY_ONLY) ───────────────────

struct Asked
{
    bool ok = false;
    bool alone = false;           // the asker ran on while the other stood still
    std::vector<uint64_t> grants; // the asker's
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> questions, answers;
};

/// A machine that asks on three frames and one that only answers, with the
/// flag that says so or without it.
static Asked AskAndAnswer(bool flag, bool jitter, bool then_alone = false)
{
    Asked out;
    Machine a, b;
    Machine* const both[] = {&a, &b};
    for (Machine* m : both)
    {
        m->w = Fake();
        const unsigned flags = flag && m == &b ? RETRO_LINK_PORT_REPLY_ONLY : 0;
        retro_link_port_info info{0, "gba-joy", "GameCube cable", HZ, 2, flags, 0};
        const retro_link_port_info* list[] = {&info, nullptr};
        retro_link_interface iface{};
        iface.interface_version = RETRO_LINK_INTERFACE_VERSION;
        iface.ports = list;
        Xenu::g_test_current = m->w;
        if (LinkCoordinator::Get().Environment(m->w, &iface))
        {
            m->h = iface.attach(0, "gba-joy", HZ);
        }
        m->jitter = jitter;
        m->rng.seed(m == &a ? 1 : 2);
    }
    LinkCoordinator::Get().Connect(a.w, 0, b.w, 0);
    a.send_on = {3, 4, 10};
    b.answers = true;
    out.ok = a.h && b.h && RunAll({&a, &b}, 16);
    out.grants = a.grants;
    out.questions = b.got;
    out.answers = a.got;
    a.send_on.clear();
    out.alone = then_alone && out.ok && RunAll({&a}, 3);
    LinkCoordinator::Get().DropOwner(a.w);
    LinkCoordinator::Get().DropOwner(b.w);
    return out;
}

static void TestReplyOnly()
{
    std::printf("T17 a port that only answers holds its peer back only when asked\n");
    const Asked plain = AskAndAnswer(false, false);
    const Asked flagged = AskAndAnswer(true, false, true);
    Check(plain.ok && flagged.ok, "no deadlock");
    Check(plain.questions.size() == 3 && plain.answers.size() == 3, "three questions, three answers");
    Check(flagged.questions == plain.questions && flagged.answers == plain.answers,
          "the flag changes no message and no landing tick");
    Check(flagged.grants == plain.grants, "nor any grant");
    Check(flagged.alone, "owed nothing, the asker runs on while the other stands still");
    bool same = true;
    for (int run = 0; run < 8 && same; ++run)
    {
        const Asked r = AskAndAnswer(true, true);
        same = r.ok && r.grants == flagged.grants && r.questions == flagged.questions && r.answers == flagged.answers;
    }
    Check(same, "8 jittered runs give the same grants and messages");
}

/// Four machines co-scheduled, the hub leading. In each frame the hub waits for
/// machine 3 alone, while machines 1 and 2 could run their whole frames.
static void TestLeaderGoesOnFirst()
{
    std::printf("T18 the leader goes on once the machine it waits for has run\n");
    auto& lc = LinkCoordinator::Get();
    struct Entry
    {
        CoMachine* m = nullptr;
        int id = 0;
        std::vector<std::set<int>>* frames = nullptr; ///< who ran while the hub waited, by frame
        std::mutex* lock = nullptr;
        std::atomic<bool>* waiting = nullptr;
        std::atomic<int> asked{0}; ///< frames its thread has asked for
        std::vector<Entry>* all = nullptr;
    };
    auto ms = MakeStar(4, true, false, 24, 5);
    std::vector<std::set<int>> ran;
    std::mutex lock;
    std::atomic<bool> waiting{false};
    std::vector<Entry> es(4);
    for (int i = 0; i < 4; ++i)
    {
        es[i].m = ms[i].get();
        es[i].id = i;
        es[i].frames = &ran;
        es[i].lock = &lock;
        es[i].waiting = &waiting;
        es[i].all = &es;
    }
    auto member = [](void* user)
    {
        Entry& e = *static_cast<Entry*>(user);
        CoMachine& m = *e.m;
        // It is running: at its frame's start, and each time an advance returns.
        auto note = [&e]
        {
            if (e.waiting->load())
            {
                std::lock_guard<std::mutex> hold(*e.lock);
                e.frames->back().insert(e.id);
            }
        };
        note();
        const uint64_t end = m.tick + SPAN;
        while (m.tick < end)
        {
            const uint64_t want = std::min(m.tick + GRAIN, end);
            const uint64_t g = m.Adv(m.tick, want);
            note();
            m.Drain();
            m.tick = (g == RETRO_LINK_UNBOUNDED) ? want : std::min(std::max(g, m.tick), end);
        }
        m.Adv(end, end);
        note();
        m.Drain();
        ++m.frame;
    };
    auto hub = [](void* user)
    {
        Entry& e = *static_cast<Entry*>(user);
        CoMachine& m = *e.m;
        auto& c = LinkCoordinator::Get();
        m.Adv(m.tick, m.tick);
        // The others' threads ask for their frames first, or it gives up on them.
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
        for (int i = 1; i < 4; ++i)
        {
            while ((*e.all)[i].asked.load() <= m.frame && std::chrono::steady_clock::now() < until)
            {
                std::this_thread::yield();
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1)); // from asking to being seen
        const uint64_t end = m.tick + SPAN;
        for (int p = 0; p < 2; ++p)
        {
            c.Advance(m.hs[p], m.tick, end + GRAIN, m.tick, nullptr);
        }
        {
            std::lock_guard<std::mutex> hold(*e.lock);
            e.frames->emplace_back();
        }
        e.waiting->store(true);
        c.Advance(m.hs[2], m.tick, m.tick + 8 * GRAIN, m.tick + 4 * GRAIN, nullptr);
        e.waiting->store(false);
        c.Advance(m.hs[2], m.tick, end + GRAIN, m.tick, nullptr);
        while (m.tick < end)
        {
            const uint64_t g = m.Adv(m.tick, end);
            m.Drain();
            m.tick = std::min(std::max(g, m.tick), end);
        }
        m.Adv(end, end);
        m.Drain();
        ++m.frame;
    };
    {
        Watchdog dog("leader first");
        std::vector<std::thread> ts;
        for (int i = 0; i < 4; ++i)
        {
            ts.emplace_back(
                [&, i]
                {
                    CoMachine& m = *ms[i];
                    Xenu::g_test_current = m.w;
                    while (m.frame < m.frames)
                    {
                        ++es[i].asked;
                        lc.RunFrame(m.w,
                                    i ? static_cast<LinkCoordinator::RunFn>(member)
                                      : static_cast<LinkCoordinator::RunFn>(hub),
                                    &es[i], m.affinity);
                    }
                    lc.LeaveCosched(m.w);
                });
        }
        for (auto& t : ts)
        {
            t.join();
        }
    }
    // Most frames, not all: the first ones run ungrouped, and a machine whose
    // thread is seen late is missing. In bus order, 1 and 2 are in nearly every one.
    int only = 0;
    for (const auto& f : ran)
    {
        only += f == std::set<int>{3};
    }
    Check(ran.size() == 24 && only >= 10, "neither machine that could have run is run first");
    for (auto& m : ms)
    {
        lc.DropOwner(m->w);
    }
}

/// A port's bus index and a message's sender follow the seating through a pull
/// and a new order, asked over and over between the changes.
static void TestReseating()
{
    std::printf("T19 a new seating is seen at once\n");
    auto& lc = LinkCoordinator::Get();
    std::vector<Wrapper*> ws{Fake(), Fake(), Fake()};
    std::vector<retro_link_port_t*> hs;
    for (Wrapper* w : ws)
    {
        hs.push_back(Attach(w, 0));
    }
    auto edges = [&]
    {
        for (Wrapper* w : ws)
        {
            lc.FrameStart(w);
            lc.FrameEnd(w);
        }
    };
    auto seats = [&]
    {
        std::vector<int> s;
        for (int again = 0; again < 3; ++again)
        {
            s.clear();
            for (retro_link_port_t* h : hs)
            {
                s.push_back(lc.Peers(h, nullptr));
            }
        }
        return s;
    };
    bool ok = true;
    const std::vector<std::vector<int>> orders{{0, 1, 2}, {2, 0, 1}, {1, 2, 0}, {2, 1, 0}};
    for (const auto& order : orders)
    {
        for (Wrapper* w : ws)
        {
            lc.Disconnect(w, 0);
        }
        edges();
        for (int s : seats())
        {
            ok = ok && s <= 0; // alone, whatever it was before
        }
        ok = ok && lc.ConnectGroup({{ws[order[0]], 0}, {ws[order[1]], 0}, {ws[order[2]], 0}});
        edges();
        const std::vector<int> got = seats();
        for (int seat = 0; seat < 3; ++seat)
        {
            ok = ok && got[order[seat]] == seat;
        }
    }
    Check(ok, "each order the room seats is the order the machines see");
    // The last machine leaves and another takes its slot, seated first.
    lc.DropOwner(ws[2]);
    ws[2] = Fake();
    hs[2] = Attach(ws[2], 0);
    for (int i = 0; i < 2; ++i)
    {
        lc.Disconnect(ws[i], 0);
    }
    edges();
    ok = lc.ConnectGroup({{ws[2], 0}, {ws[0], 0}, {ws[1], 0}});
    edges();
    const std::vector<int> got = seats();
    Check(ok && got[2] == 0 && got[0] == 1 && got[1] == 2, "and so for a machine on a used slot");
    for (Wrapper* w : ws)
    {
        lc.DropOwner(w);
    }
}

int main()
{
    TestSlotsSwapped(); // first: on a bus no other test has used
    TestHandshake();
    TestPair();
    TestSeating();
    TestDropReleases();
    TestMulti();
    TestDomainState();
    TestSlotsReused();
    TestCoschedStar(2, false, "T8 two machines co-scheduled");
    TestCoschedStar(5, true, "T9 a hub and four co-scheduled on its thread");
    TestCoschedTeardown(5, 2, "T10 a member stopped mid-frame");
    TestCoschedTeardown(5, 0, "T11 the leader stopped mid-frame");
    TestCoschedStopAll();
    TestCoschedTwoBound();
    TestPowerOnBarrier();
    TestPowerOnPeerNeverAttaches();
    TestPowerCycledRoom();
    TestReplyOnly();
    TestLeaderGoesOnFirst();
    TestReseating();
    if (g_failures)
    {
        std::printf("%d FAILED\n", g_failures);
        return 1;
    }
    std::printf("all link coordinator tests passed\n");
    return 0;
}
