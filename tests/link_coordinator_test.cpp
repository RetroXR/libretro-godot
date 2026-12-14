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
#include <map>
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
Wrapper* CurrentThreadWrapper() { return g_test_current; }

void Debug::Log_(const std::string&, const char*) {}
void Debug::LogOK_(const std::string&, const char*) {}
void Debug::LogWarning_(const std::string&, const char*) {}
void Debug::LogError_(const std::string& m, const char* c) { std::printf("      [log] %s: %s\n", c, m.c_str()); }
}

using Xenu::LinkCoordinator;
using Xenu::Wrapper;

static int g_failures = 0;
static uintptr_t g_next_fake = 0x10000;

static void Check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        ++g_failures;
}

static Wrapper* Fake() { return reinterpret_cast<Wrapper*>(g_next_fake += 0x10); }

static const uint64_t HZ = 16777216;
static const uint64_t SPAN = 280896;   // a GBA frame
static const uint64_t GRAIN = 4096;

static retro_link_port_t* Attach(Wrapper* w, unsigned port, const char* protocol = "gba-sio", uint64_t hz = HZ)
{
    Xenu::g_test_current = w;
    retro_link_interface iface{};
    iface.interface_version = RETRO_LINK_INTERFACE_VERSION;
    if (!LinkCoordinator::Get().Environment(w, &iface))
        return nullptr;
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

    void Drain()
    {
        auto& c = LinkCoordinator::Get();
        for (;;)
        {
            uint8_t buf[64];
            size_t len = sizeof(buf);
            uint64_t at = 0;
            if (!c.Recv(h, &at, nullptr, buf, &len))
                break;
            got.emplace_back(at, std::vector<uint8_t>(buf, buf + len));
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
                std::this_thread::sleep_for(std::chrono::microseconds(rng() % 100));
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
        threads.emplace_back([m, frames] { for (int f = 0; f < frames; ++f) m->Frame(f); });
    std::thread watch([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done.load())
        {
            if (std::chrono::steady_clock::now() > deadline)
            {
                timed_out = true;
                for (Machine* m : ms)
                    LinkCoordinator::Get().DropOwner(m->w);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    for (auto& t : threads)
        t.join();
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

static std::vector<uint64_t> Pair(bool jitter, std::vector<std::pair<uint64_t, std::vector<uint8_t>>>* got_b,
                                  bool* ok)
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
        *got_b = b.got;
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
        bounded = bounded || g != RETRO_LINK_UNBOUNDED;
    Check(bounded, "the cable bounds them");
    Check(got.size() == 3, "every message arrives once");
    bool landed = got.size() == 3;
    for (auto& m : got)
        landed = landed && m.second.size() == 1 && m.first == m.second[0] * SPAN + GRAIN;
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
        LinkCoordinator::Get().DropOwner(w);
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
    std::thread t([&] { for (int f = 0; f < 8; ++f) a.Frame(f); finished = true; });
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
    auto one = [&](Wrapper* w, retro_link_port_t* h) {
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
    auto two = [&] {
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
            auto adv = [&](uint64_t local, uint64_t req) {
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
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const bool ok = left.load() == 0;
    if (!ok)
        for (Wrapper* w : {hub, x, y})
            LinkCoordinator::Get().DropOwner(w);
    ta.join();
    tb.join();
    tc.join();
    Check(ok, "a console on two wires runs with both peers");
    const link_bus_counts counts = LinkCoordinator::Get().BusCounts(hub);
    Check(counts.left_out == before.left_out && counts.skipped_publish == before.skipped_publish &&
              counts.misplaced_call == before.misplaced_call,
          "no breaches");
    for (Wrapper* w : {hub, x, y})
        LinkCoordinator::Get().DropOwner(w);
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

int main()
{
    TestHandshake();
    TestPair();
    TestSeating();
    TestDropReleases();
    TestMulti();
    TestDomainState();
    TestSlotsReused();
    if (g_failures)
    {
        std::printf("%d FAILED\n", g_failures);
        return 1;
    }
    std::printf("all link coordinator tests passed\n");
    return 0;
}
