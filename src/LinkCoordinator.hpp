#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "LinkInterface.hpp"
#include "SinkClock.hpp"
#include "link/link_bus.h"

namespace Xenu
{
class Wrapper;

/// The instance running on the calling thread, or null. Defined in Wrapper.cpp.
Wrapper* CurrentThreadWrapper();
/// Sets it: a co-scheduled console's frame runs on its leader's thread.
void SwitchThreadWrapper(Wrapper* wrapper);

/// The frontend side of the link interface (v1), for every core in the process.
///
/// Each core instance is a console of a domain: the room, or a netplay rollback
/// group (a key given before the core starts). A domain is one link_bus, which
/// does every rule of the interface; this class adds what a thread-per-core
/// host needs around it: one lock, parking an advance until it is grantable,
/// stable handles, the room's cables (kept as intent and applied when both ends
/// exist and the bus allows), and bus indexes in the order the room seated them.
class LinkCoordinator
{
public:
    static LinkCoordinator& Get();

    /// RETRO_ENVIRONMENT_GET_LINK_INTERFACE for `owner`.
    bool Environment(Wrapper* owner, retro_link_interface* iface);

    /// Netplay: the domain `owner`'s console joins. Before its core starts;
    /// nullptr is the room.
    void SetDomain(Wrapper* owner, const void* key);

    // Emulation thread, around each retro_run and after a load or reset.
    void FrameStart(Wrapper* owner);
    void FrameEnd(Wrapper* owner);
    void Renumbered(Wrapper* owner);

    /// How a console's frame may be run. Free: on any thread. Bound: only on
    /// its own (a hardware render context, or anything else tied to it).
    enum class Affinity
    {
        Free,
        Bound,
    };
    using RunFn = void (*)(void* user);

    /// One frame of `owner`, from its emulation thread: FrameStart, run(user),
    /// FrameEnd. Consoles cabled together are co-scheduled: one of them, the
    /// leader, runs its frame on its own thread and the others' frames on
    /// cothreads of that thread, switching to another console wherever an
    /// advance cannot be granted yet. Returns once this console's frame ended.
    ///
    /// Power-on barrier: before its first frame, a console whose cabled ports
    /// are attached waits while a peer cabled to it (by the room's intent) has
    /// not attached or joined yet, so cabled machines start on the same tick
    /// whatever the host's timing. A peer that is gone is not waited for, and
    /// the wait ends after POWER_ON_HOLD_LIMIT calls. False: held, no frame run.
    bool RunFrame(Wrapper* owner, RunFn run, void* user, Affinity affinity);
    /// The emulation thread is leaving its frame loop: before retro_unload_game.
    /// A leader first runs every frame it holds to its end.
    void LeaveCosched(Wrapper* owner);
    /// Whose thread `owner`'s frames run on: its group's leader, itself if it leads, null alone.
    Wrapper* LeaderOf(Wrapper* owner);

    /// The machine is going: its ports leave at once, a parked advance
    /// returns, and its later calls answer as for a port not attached.
    void DropOwner(Wrapper* owner);

    // The room's cables. Either end may not have attached yet.
    bool Connect(Wrapper* a, unsigned port_a, Wrapper* b, unsigned port_b);
    /// One wire through every listed port; the order is the seating.
    bool ConnectGroup(const std::vector<std::pair<Wrapper*, unsigned>>& ports);
    void Disconnect(Wrapper* owner, unsigned port);

    /// The whole state of `owner`'s domain, saved once every console in it is
    /// at a frame edge (waiting up to `wait_ms` for that), or loaded.
    bool SaveDomainOf(Wrapper* owner, std::vector<uint8_t>& out, unsigned wait_ms = 0);
    bool LoadDomainOf(Wrapper* owner, const std::vector<uint8_t>& in);
    /// The same by key, for a rollback group whose members are all at an edge.
    bool SaveDomain(const void* key, std::vector<uint8_t>& out);
    bool LoadDomain(const void* key, const std::vector<uint8_t>& in);

    // The room's questions.
    int      PeersFor(Wrapper* owner, unsigned port, unsigned* count);
    uint64_t Delivered(Wrapper* owner, unsigned port);
    uint64_t Sent(Wrapper* owner, unsigned port);

    struct Cost
    {
        uint64_t advance_calls = 0;
        uint64_t advance_waits = 0;
        uint64_t blocked_ns = 0;
        uint64_t worst_block_ns = 0;
        uint64_t stalls_over_20ms = 0;
        uint64_t stalls_over_100ms = 0;
    };
    bool CostFor(Wrapper* owner, unsigned port, Cost& out);

    void SetSinkClock(Wrapper* owner, std::shared_ptr<SinkClock> clock);
    void BusSinkClocks(Wrapper* owner, std::vector<std::shared_ptr<SinkClock>>& out);
    uint64_t TopologyEpoch() const;

    struct Counters
    {
        uint64_t advance_calls = 0;
        uint64_t advance_waits = 0;
        uint64_t wakes = 0;
        uint64_t co_switches = 0;   ///< a co-scheduled console resumed on its leader's thread
        uint64_t co_parks = 0;      ///< a co-scheduled advance handed the thread on
        uint64_t groups = 0;        ///< co-scheduled groups formed
    };
    Counters CountersSnapshot() const;
    void ResetCounters();
    link_bus_counts BusCounts(Wrapper* owner);

    // Core side, through the trampolines.
    retro_link_port_t* Attach(Wrapper* owner, unsigned port, const char* protocol_id, uint64_t clock_rate);
    void        Detach(retro_link_port_t* handle);
    int         Peers(retro_link_port_t* handle, unsigned* count);
    bool        Send(retro_link_port_t* handle, uint64_t tick, unsigned to, const void* buf, size_t len);
    bool        Recv(retro_link_port_t* handle, uint64_t* tick, unsigned* from, void* buf, size_t* len);
    const void* Peek(retro_link_port_t* handle, uint64_t* tick, unsigned* from, size_t* len);
    uint64_t    Advance(retro_link_port_t* handle, uint64_t local_tick, uint64_t safe_tick,
                        uint64_t request_tick, uint32_t* wake_flags);
    void        AdvanceMulti(retro_link_wait* const* waits, unsigned count);

    static constexpr unsigned DOMAIN_CONSOLES = 32;
    /// Each co-scheduled member's cothread stack (XENU_LINK_COSTACK_MB overrides).
    static constexpr size_t COSCHED_STACK = 8u << 20;
    /// Calls a console is held at power-on before it starts anyway.
    static constexpr unsigned POWER_ON_HOLD_LIMIT = 300;
    /// Tests only: the power-on barrier off, to show what it changes.
    void SetPowerOnBarrier(bool on);
    /// Off with XENU_LINK_COSCHED=0, or here.
    void SetCoschedEnabled(bool on);

private:
    LinkCoordinator() = default;

    struct Domain;
    struct Console;
    struct Port;
    struct Group;

    Domain&  DomainFor(const void* key);
    Console* FindConsole(Wrapper* owner);
    Console* ConsoleFor(Wrapper* owner);
    Port*    FindPort(Wrapper* owner, unsigned port);
    Port&    PortFor(Console& console, unsigned port);
    Port*    Resolve(retro_link_port_t* handle);
    void     Reconcile(Domain& d);
    void     Wake(Domain& d, bool all);
    void     SeatOrder(Port& p);
    bool     AllAtEdge(const Domain& d) const;
    bool     SaveLocked(Domain& d, std::vector<uint8_t>& out);
    bool     LoadLocked(Domain& d, const std::vector<uint8_t>& in);
    void     AdvanceLocked(std::unique_lock<std::mutex>& lock, Console& k, retro_link_wait* const* waits,
                           unsigned count);
    void     ForgetLocked(Console& k);
    void     FrameStartImpl(Wrapper* owner, bool may_wait);

    // Co-scheduling.
    Console* FindAnyConsole(Wrapper* owner);
    Console* DesiredLeader(Console& k);
    bool     HeldAtPowerOn(Console& k);
    bool     RunnableLocked(Group& g, Console& m, bool post);
    Console* PickLocked(Group& g, bool post);
    Console* AwaitedLocked(Group& g, Console& k);
    bool     BlockedLocked(Console& k, retro_link_wait* const* waits, unsigned n);
    void     ResumeLocked(std::unique_lock<std::mutex>& lock, Group& g, Console& m);
    void     HandBackLocked(Group& g);
    void     LeaveGroupLocked(Console& m);
    bool     TryDissolveLocked(Group& g);
    void     LeadFrame(std::unique_lock<std::mutex>& lock, Console& k, RunFn run, void* user);
    void     CoFrame(Console& k);
    static void CoEntry();

    mutable std::mutex m_mutex;
    std::vector<std::unique_ptr<Domain>> m_domains;
    std::vector<std::unique_ptr<Console>> m_consoles;
    std::vector<std::pair<Wrapper*, const void*>> m_domain_of;
    std::vector<std::unique_ptr<Port>> m_ports;
    std::vector<std::unique_ptr<Group>> m_groups;
    bool m_cosched = true;
    bool m_power_on_barrier = true;
    std::vector<std::pair<Port*, Port*>> m_links;   ///< the cables the room seated
    std::vector<std::pair<Wrapper*, std::shared_ptr<SinkClock>>> m_sink_clocks;
    uint64_t m_next_id = 1;
    uint64_t m_topology_epoch = 1;
    std::atomic<uint64_t> m_epoch{0};   ///< moves on every Wake; a spinning advance watches it
    uint64_t m_shape_epoch = 0;         ///< moves with the bus's shape: any Wake but a publish's or a send's
    Counters m_counters;
};
}
