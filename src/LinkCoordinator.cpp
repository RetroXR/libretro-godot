#include "LinkCoordinator.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define XENU_CPU_RELAX() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define XENU_CPU_RELAX() _mm_pause()
#elif defined(__aarch64__)
#define XENU_CPU_RELAX() __asm__ __volatile__("yield")
#else
#define XENU_CPU_RELAX() ((void)0)
#endif
#include <cstdlib>
#include <deque>

#include "CoThread.hpp"
#include "Debug.hpp"

namespace Xenu
{
namespace
{
/// Whether a park is timed: always in a dev build, otherwise only with
/// XENU_LINK_WAIT_DIAGNOSTICS set. Diagnostic only; it decides nothing.
bool MeasureWaits()
{
#if !defined(NDEBUG) || defined(XENU_LINK_WAIT_DIAGNOSTICS)
    return true;
#else
    static const bool on = std::getenv("XENU_LINK_WAIT_DIAGNOSTICS") != nullptr;
    return on;
#endif
}

/// Any value but NONE asks for wake flags.
constexpr uint32_t ASK = RETRO_LINK_WAKE_MESSAGE;

/// How long an advance that cannot be granted watches for a peer's publish
/// before it sleeps. A peer usually answers within microseconds, and a sleep
/// and wake cost more than that; with too few cores to spare, it sleeps at once.
constexpr auto SPIN = std::chrono::microseconds(50);
bool SpinAllowed()
{
    static const bool allowed = std::thread::hardware_concurrency() >= 4;
    return allowed;
}

bool CoschedFromEnv()
{
    const char* v = std::getenv("XENU_LINK_COSCHED");
    return !(v && v[0] == '0');
}

size_t CoschedStack(size_t fallback)
{
    const char* v = std::getenv("XENU_LINK_COSTACK_MB");
    const long mb = v ? std::strtol(v, nullptr, 10) : 0;
    return mb > 0 && mb <= 256 ? static_cast<size_t>(mb) << 20 : fallback;
}

/// The console a new cothread starts on: set just before its first switch.
thread_local void* t_co_entry = nullptr;
}

struct LinkCoordinator::Domain
{
    const void* key = nullptr;
    link_bus_t* bus = nullptr;
    Console* slots[DOMAIN_CONSOLES] = {};
    bool used[DOMAIN_CONSOLES] = {};
    /// Ports (console index, port) of machines that are gone, whose cables
    /// link_bus still holds: pulled in Reconcile once it lets them go.
    std::vector<std::pair<unsigned, unsigned>> leftover;
    bool saving = false;
    std::condition_variable edge_cv; ///< a saver waiting for every console to stand at an edge
};

struct LinkCoordinator::Console
{
    Wrapper* owner = nullptr;
    Domain* d = nullptr;
    unsigned c = 0;
    std::vector<retro_link_port_info> infos;
    std::deque<std::string> strings;
    std::vector<const retro_link_port_info*> list;
    bool in_frame = false;
    bool stopping = false;
    bool parked = false;
    retro_link_wait* const* wait_list = nullptr; ///< the parked advance's entries
    unsigned wait_n = 0;
    std::condition_variable cv;

    // An advance's working copy: the console's own, as a co-scheduled console
    // leaves one standing while another runs on the same thread.
    std::vector<retro_link_wait> adv_local;
    std::vector<unsigned> adv_from;
    std::vector<Port*> adv_ports;
    std::vector<retro_link_wait*> adv_list;

    // Co-scheduling. A member's frame runs on `co`, on its leader's thread.
    enum class CoState
    {
        Idle,      ///< at an edge, no frame asked for
        Requested, ///< its emulation thread asks for a frame
        Running,
        Parked, ///< in an advance not grantable when it was made
        Done,   ///< the frame ended; its emulation thread not yet told
    };
    Group* g = nullptr;    ///< the group it is a member of
    Group* lead = nullptr; ///< the group it leads
    Co::Handle co = nullptr;
    Co::Handle ret = nullptr; ///< the leader's context it returns to
    CoState co_state = CoState::Idle;
    RunFn run = nullptr;
    void* user = nullptr;
    Affinity affinity = Affinity::Free;
    bool offered = false; ///< its frames come through RunFrame
    bool foreign_noted = false;
    bool started = false;    ///< has run a frame: the power-on barrier is behind it
    unsigned held_calls = 0; ///< RunFrame calls held at power-on
    // Its standing advance was blocked, when last tested, by console test_by,
    // whose buses then stood at test_changes: still blocked until they move.
    bool test_valid = false;
    unsigned test_by = 0;
    uint64_t test_changes = 0;
    uint64_t test_shape = 0;
    uint64_t admitted = 0; ///< the leader's step its last frame started in
};

struct LinkCoordinator::Group
{
    Domain* d = nullptr;
    Console* leader = nullptr;
    std::vector<Console*> members; ///< not the leader; by bus index
    std::thread::id tid;           ///< the leader's thread
    Console* current = nullptr;    ///< the member running now
    uint64_t step = 0;             ///< the leader's frames
    bool dissolving = false;
    bool leader_waiting = false;
};

struct LinkCoordinator::Port
{
    uint64_t id = 0;
    Console* k = nullptr;
    unsigned port = 0;
    retro_link_port_t* bp = nullptr; ///< link_bus's record, once attached
    bool attached = false;
    bool placed = false; ///< has stood at an edge of its console since it attached
    int seat = -1;
    // SeatOrder's answer, good while m_shape_epoch is seats_shape.
    std::vector<unsigned> bus_to_seat;
    std::vector<unsigned> seat_to_bus;
    uint64_t seats_shape = ~0ull;
    uint64_t sent = 0;
    uint64_t delivered = 0;
    bool refused = false; ///< its cable was refused, and that was logged
    Cost cost;
    std::vector<Port*> applied; ///< cables link_bus holds for it
};

LinkCoordinator& LinkCoordinator::Get()
{
    static LinkCoordinator coordinator;
    return coordinator;
}

// ── Trampolines ─────────────────────────────────────────────────────────────

namespace
{
retro_link_port_t* RETRO_CALLCONV LinkAttachCb(unsigned port, const char* protocol_id, uint64_t clock_rate)
{
    Wrapper* owner = CurrentThreadWrapper();
    if (!owner)
    {
        LogError("Link attach: no machine on this thread.");
        return nullptr;
    }
    return LinkCoordinator::Get().Attach(owner, port, protocol_id, clock_rate);
}

void RETRO_CALLCONV LinkDetachCb(retro_link_port_t* handle)
{
    LinkCoordinator::Get().Detach(handle);
}

int RETRO_CALLCONV LinkPeersCb(retro_link_port_t* handle, unsigned* count)
{
    return LinkCoordinator::Get().Peers(handle, count);
}

bool RETRO_CALLCONV LinkSendCb(retro_link_port_t* handle, uint64_t tick, unsigned to, const void* buf, size_t len)
{
    return LinkCoordinator::Get().Send(handle, tick, to, buf, len);
}

bool RETRO_CALLCONV LinkRecvCb(retro_link_port_t* handle, uint64_t* tick, unsigned* from, void* buf, size_t* len)
{
    return LinkCoordinator::Get().Recv(handle, tick, from, buf, len);
}

uint64_t RETRO_CALLCONV LinkAdvanceCb(retro_link_port_t* handle, uint64_t local_tick, uint64_t safe_tick,
                                      uint64_t request_tick, uint32_t* wake_flags)
{
    return LinkCoordinator::Get().Advance(handle, local_tick, safe_tick, request_tick, wake_flags);
}

void RETRO_CALLCONV LinkAdvanceMultiCb(retro_link_wait* const* waits, unsigned count)
{
    LinkCoordinator::Get().AdvanceMulti(waits, count);
}

const void* RETRO_CALLCONV LinkPeekCb(retro_link_port_t* handle, uint64_t* tick, unsigned* from, size_t* len)
{
    return LinkCoordinator::Get().Peek(handle, tick, from, len);
}
}

// ── Bookkeeping ─────────────────────────────────────────────────────────────

LinkCoordinator::Domain& LinkCoordinator::DomainFor(const void* key)
{
    for (auto& d : m_domains)
    {
        if (d->key == key)
        {
            return *d;
        }
    }
    m_domains.push_back(std::make_unique<Domain>());
    Domain& d = *m_domains.back();
    d.key = key;
    d.bus = link_bus_new(DOMAIN_CONSOLES);
    return d;
}

LinkCoordinator::Console* LinkCoordinator::FindConsole(Wrapper* owner)
{
    for (auto& k : m_consoles)
    {
        if (k->owner == owner && !k->stopping)
        {
            return k.get();
        }
    }
    return nullptr;
}

LinkCoordinator::Console* LinkCoordinator::ConsoleFor(Wrapper* owner)
{
    if (!owner)
    {
        return nullptr;
    }
    if (Console* k = FindConsole(owner))
    {
        return k;
    }

    // A stopped console of the same owner is done with: its thread has left.
    m_consoles.erase(std::remove_if(m_consoles.begin(), m_consoles.end(), [owner](const std::unique_ptr<Console>& k)
                                    { return k->owner == owner && k->stopping && !k->parked && !k->g && !k->lead; }),
                     m_consoles.end());

    const void* key = nullptr;
    for (const auto& entry : m_domain_of)
    {
        if (entry.first == owner)
        {
            key = entry.second;
        }
    }
    Domain& d = DomainFor(key);
    if (!d.bus)
    {
        return nullptr;
    }
    unsigned c = 0;
    while (c < DOMAIN_CONSOLES && d.slots[c])
    {
        ++c;
    }
    if (c == DOMAIN_CONSOLES)
    {
        LogError("Link: every console slot of this domain is taken.");
        return nullptr;
    }

    m_consoles.push_back(std::make_unique<Console>());
    Console& k = *m_consoles.back();
    k.owner = owner;
    k.d = &d;
    k.c = c;
    d.slots[c] = &k;
    if (d.used[c])
    {
        // The slot's last console is gone; this one starts afresh on it.
        link_bus_set_ports(d.bus, c, nullptr);
        link_bus_set_flags(d.bus, c, 0);
        link_bus_renumbered(d.bus, c);
    }
    d.used[c] = true;
    ++m_shape_epoch; // the slot is another machine's now
    return &k;
}

LinkCoordinator::Port* LinkCoordinator::FindPort(Wrapper* owner, unsigned port)
{
    for (auto& p : m_ports)
    {
        if (p->k->owner == owner && p->port == port && !p->k->stopping)
        {
            return p.get();
        }
    }
    return nullptr;
}

LinkCoordinator::Port& LinkCoordinator::PortFor(Console& k, unsigned port)
{
    for (auto& p : m_ports)
    {
        if (p->k == &k && p->port == port)
        {
            return *p;
        }
    }
    m_ports.push_back(std::make_unique<Port>());
    Port& p = *m_ports.back();
    p.id = m_next_id++;
    p.k = &k;
    p.port = port;
    return p;
}

LinkCoordinator::Port* LinkCoordinator::Resolve(retro_link_port_t* handle)
{
    const uint64_t id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
    if (!id)
    {
        return nullptr;
    }
    for (auto& p : m_ports)
    {
        if (p->id == id)
        {
            return p->k->stopping ? nullptr : p.get();
        }
    }
    return nullptr;
}

void LinkCoordinator::Wake(Domain& d, bool all)
{
    m_epoch.fetch_add(1, std::memory_order_release);
    if (all)
    {
        ++m_shape_epoch;
    }
    const bool released = link_bus_released(d.bus);
    for (Console* k : d.slots)
    {
        if (!k || !k->parked)
        {
            continue;
        }
        // Only a console whose advance can now be granted is woken: a console
        // waiting on four peers is not woken once for each of them.
        if (k->stopping || released || !k->wait_list || link_bus_grantable(d.bus, k->c, k->wait_list, k->wait_n))
        {
            ++m_counters.wakes;
            k->cv.notify_one();
        }
    }
    // A leader with nothing to run sleeps until a member can run.
    for (auto& g : m_groups)
    {
        if (g->d == &d && g->leader_waiting && PickLocked(*g, false))
        {
            ++m_counters.wakes;
            g->leader->cv.notify_one();
        }
    }
}

bool LinkCoordinator::AllAtEdge(const Domain& d) const
{
    for (const Console* k : d.slots)
    {
        if (k && k->in_frame)
        {
            return false;
        }
    }
    return true;
}

/// Bus indexes in the order the room seated the ports, which is what a game
/// calls player one; link_bus numbers them by console instead. Kept on the port
/// until the bus's shape moves, as a core asks thousands of times a frame.
void LinkCoordinator::SeatOrder(Port& p)
{
    if (p.seats_shape == m_shape_epoch)
    {
        return;
    }
    p.seats_shape = m_shape_epoch;
    unsigned consoles[LINK_BUS_MAX_BUS_PORTS], ports[LINK_BUS_MAX_BUS_PORTS];
    const unsigned n = std::min<unsigned>(
        link_bus_view_ports(p.k->d->bus, p.bp, consoles, ports, LINK_BUS_MAX_BUS_PORTS), LINK_BUS_MAX_BUS_PORTS);
    std::vector<std::pair<int, unsigned>> key(n);
    for (unsigned i = 0; i < n; ++i)
    {
        int seat = -1;
        if (Console* k = p.k->d->slots[consoles[i]])
        {
            for (auto& q : m_ports)
            {
                if (q->k == k && q->port == ports[i])
                {
                    seat = q->seat;
                }
            }
        }
        key[i] = {seat >= 0 ? seat : 0x7fffffff, i};
    }
    std::sort(key.begin(), key.end());
    p.bus_to_seat.assign(n, 0);
    p.seat_to_bus.assign(n, 0);
    for (unsigned j = 0; j < n; ++j)
    {
        p.seat_to_bus[j] = key[j].second;
        p.bus_to_seat[key[j].second] = j;
    }
}

/// Puts the room's cables on the bus where both ends have attached, and takes
/// off the ones the room pulled, where link_bus lets it: a refused pull is
/// tried again at the next frame edge.
void LinkCoordinator::Reconcile(Domain& d)
{
    bool changed = false;
    auto wanted = [this](const Port* a, const Port* b)
    {
        for (const auto& l : m_links)
        {
            if ((l.first == a && l.second == b) || (l.first == b && l.second == a))
            {
                return true;
            }
        }
        return false;
    };
    // First the cables of machines that are gone. link_bus keeps a port's cables
    // after its console leaves, and the index goes to the next machine switched
    // on: left there, they cable that machine to the last one's peer, and fill
    // a port that joins two (a GameCube lead) so its own cable is refused.
    for (size_t i = 0; i < d.leftover.size();)
    {
        if (link_bus_uncable(d.bus, d.leftover[i].first, d.leftover[i].second))
        {
            d.leftover.erase(d.leftover.begin() + static_cast<std::ptrdiff_t>(i));
            changed = true;
        }
        else
        {
            ++i;
        }
    }
    const auto held_over = [&d](const Port* p)
    { return std::find(d.leftover.begin(), d.leftover.end(), std::make_pair(p->k->c, p->port)) != d.leftover.end(); };
    for (auto& p : m_ports)
    {
        if (p->k->d != &d || p->k->stopping || !p->bp || p->applied.empty())
        {
            continue;
        }
        bool stale = false;
        for (Port* q : p->applied)
        {
            stale = stale || !wanted(p.get(), q);
        }
        if (!stale || !link_bus_uncable(d.bus, p->k->c, p->port))
        {
            continue;
        }
        for (Port* q : p->applied)
        {
            q->applied.erase(std::remove(q->applied.begin(), q->applied.end(), p.get()), q->applied.end());
        }
        p->applied.clear();
        changed = true;
    }
    for (const auto& l : m_links)
    {
        Port* a = l.first;
        Port* b = l.second;
        if (a->k->d != &d || b->k->d != &d || !a->bp || !b->bp)
        {
            continue;
        }
        if (std::find(a->applied.begin(), a->applied.end(), b) != a->applied.end())
        {
            continue;
        }
        if (held_over(a) || held_over(b))
        {
            continue; // tried again at the next edge, once the old cable is off
        }
        if (!link_bus_cable(d.bus, a->k->c, a->port, b->k->c, b->port))
        {
            if (!b->refused)
            {
                LogWarning("Link: the bus refuses the cable from console " + std::to_string(a->k->c) + " port " +
                           std::to_string(a->port) + " to console " + std::to_string(b->k->c) + " port " +
                           std::to_string(b->port) + "; it is tried again at each edge.");
            }
            b->refused = true;
            continue;
        }
        b->refused = false;
        a->applied.push_back(b);
        b->applied.push_back(a);
        changed = true;
    }
    if (changed)
    {
        ++m_topology_epoch;
    }
}

// ── The interface ───────────────────────────────────────────────────────────

bool LinkCoordinator::Environment(Wrapper* owner, retro_link_interface* iface)
{
    if (!iface || !iface->interface_version)
    {
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* k = ConsoleFor(owner);
    if (!k)
    {
        return false;
    }

    // Our own copy of the list, strings included. A shared medium is a hub
    // in the room, cabled like any other wire, so the flag is not passed on.
    k->infos.clear();
    k->strings.clear();
    k->list.clear();
    if (iface->ports)
    {
        for (const retro_link_port_info* const* e = iface->ports; *e; ++e)
        {
            retro_link_port_info info = **e;
            if (!info.protocol_id)
            {
                return false;
            }
            k->strings.emplace_back(info.protocol_id);
            info.protocol_id = k->strings.back().c_str();
            k->strings.emplace_back(info.desc ? info.desc : "");
            info.desc = k->strings.back().c_str();
            info.flags &= ~static_cast<unsigned>(RETRO_LINK_PORT_SHARED_MEDIUM);
            k->infos.push_back(info);
        }
        for (const auto& info : k->infos)
        {
            k->list.push_back(&info);
        }
        k->list.push_back(nullptr);
    }
    if (!link_bus_set_ports(k->d->bus, k->c, iface->ports ? k->list.data() : nullptr))
    {
        return false;
    }
    link_bus_set_flags(k->d->bus, k->c, iface->flags);

    if (iface->interface_version > RETRO_LINK_INTERFACE_VERSION)
    {
        iface->interface_version = RETRO_LINK_INTERFACE_VERSION;
    }
    iface->attach = LinkAttachCb;
    iface->detach = LinkDetachCb;
    iface->peers = LinkPeersCb;
    iface->send_msg = LinkSendCb;
    iface->recv_msg = LinkRecvCb;
    iface->advance = LinkAdvanceCb;
    iface->advance_multi = LinkAdvanceMultiCb;
    iface->peek = LinkPeekCb;
    return true;
}

void LinkCoordinator::SetDomain(Wrapper* owner, const void* key)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& entry : m_domain_of)
    {
        if (entry.first == owner)
        {
            entry.second = key;
            return;
        }
    }
    m_domain_of.emplace_back(owner, key);
}

retro_link_port_t* LinkCoordinator::Attach(Wrapper* owner, unsigned port, const char* protocol_id, uint64_t clock_rate)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* k = ConsoleFor(owner);
    if (!k)
    {
        return nullptr;
    }
    retro_link_port_t* bp = link_bus_attach(k->d->bus, k->c, port, protocol_id, clock_rate);
    if (!bp)
    {
        LogError("Link attach refused: port " + std::to_string(port) + ", '" + (protocol_id ? protocol_id : "") +
                 "', " + std::to_string(clock_rate) + " Hz");
        return nullptr;
    }
    Port& p = PortFor(*k, port);
    p.bp = bp;
    p.attached = true;
    p.placed = false; // placed at its console's next edge
    Reconcile(*k->d);
    ++m_topology_epoch;
    Wake(*k->d, true);
    Log("Link: console " + std::to_string(k->c) + " attached port " + std::to_string(port) + ", '" + protocol_id +
        "', " + std::to_string(clock_rate) + " Hz");
    return reinterpret_cast<retro_link_port_t*>(static_cast<uintptr_t>(p.id));
}

void LinkCoordinator::Detach(retro_link_port_t* handle)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = Resolve(handle);
    if (!p || !p->bp)
    {
        return;
    }
    link_bus_detach(p->k->d->bus, p->k->c, p->bp);
    p->attached = false;
    ++m_topology_epoch;
    Wake(*p->k->d, true);
}

int LinkCoordinator::Peers(retro_link_port_t* handle, unsigned* count)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = Resolve(handle);
    if (!p || !p->bp)
    {
        if (count)
        {
            *count = 0;
        }
        return -1;
    }
    const int index = link_bus_peers(p->k->d->bus, p->k->c, p->bp, count);
    if (index < 0)
    {
        return index;
    }
    SeatOrder(*p);
    return static_cast<unsigned>(index) < p->bus_to_seat.size() ? static_cast<int>(p->bus_to_seat[index]) : index;
}

bool LinkCoordinator::Send(retro_link_port_t* handle, uint64_t tick, unsigned to, const void* buf, size_t len)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = Resolve(handle);
    if (!p || !p->bp)
    {
        return false;
    }
    if (to != RETRO_LINK_BROADCAST)
    {
        SeatOrder(*p);
        if (to < p->seat_to_bus.size())
        {
            to = p->seat_to_bus[to];
        }
    }
    const bool ok = link_bus_send(p->k->d->bus, p->k->c, p->bp, tick, to, buf, len);
    if (ok)
    {
        ++p->sent;
    }
    Wake(*p->k->d, false);
    return ok;
}

bool LinkCoordinator::Recv(retro_link_port_t* handle, uint64_t* tick, unsigned* from, void* buf, size_t* len)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = Resolve(handle);
    if (!p || !p->bp)
    {
        if (len)
        {
            *len = 0;
        }
        return false;
    }
    unsigned sender = 0;
    const bool ok = link_bus_recv(p->k->d->bus, p->k->c, p->bp, tick, &sender, buf, len);
    if (ok)
    {
        ++p->delivered;
        if (from)
        {
            SeatOrder(*p);
            *from = sender < p->bus_to_seat.size() ? p->bus_to_seat[sender] : sender;
        }
    }
    return ok;
}

const void* LinkCoordinator::Peek(retro_link_port_t* handle, uint64_t* tick, unsigned* from, size_t* len)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = Resolve(handle);
    if (!p || !p->bp)
    {
        if (len)
        {
            *len = 0;
        }
        return nullptr;
    }
    unsigned sender = 0;
    const void* data = link_bus_peek(p->k->d->bus, p->k->c, p->bp, tick, &sender, len);
    if (data && from)
    {
        SeatOrder(*p);
        *from = sender < p->bus_to_seat.size() ? p->bus_to_seat[sender] : sender;
    }
    return data;
}

uint64_t LinkCoordinator::Advance(retro_link_port_t* handle, uint64_t local_tick, uint64_t safe_tick,
                                  uint64_t request_tick, uint32_t* wake_flags)
{
    retro_link_wait w{};
    w.handle = handle;
    w.local_tick = local_tick;
    w.safe_tick = safe_tick;
    w.request_tick = request_tick;
    w.wake_flags = wake_flags ? ASK : RETRO_LINK_WAKE_NONE;
    retro_link_wait* list = &w;
    AdvanceMulti(&list, 1);
    if (wake_flags)
    {
        *wake_flags = w.wake_flags;
    }
    return w.grant;
}

void LinkCoordinator::AdvanceMulti(retro_link_wait* const* waits, unsigned count)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    Console* k = nullptr;
    for (unsigned i = 0; i < count && !k; ++i)
    {
        if (Port* p = Resolve(waits[i]->handle))
        {
            k = p->k;
        }
    }
    if (!k)
    {
        // A machine that is going reports its release; any other port that is
        // not attached is unbounded and says nothing.
        bool going = false;
        for (auto& c : m_consoles)
        {
            going = going || (c->stopping && c->owner == CurrentThreadWrapper());
        }
        for (unsigned i = 0; i < count; ++i)
        {
            waits[i]->grant = RETRO_LINK_UNBOUNDED;
            waits[i]->wake_flags =
                going && waits[i]->wake_flags != RETRO_LINK_WAKE_NONE ? RETRO_LINK_WAKE_DETACHED : RETRO_LINK_WAKE_NONE;
        }
        return;
    }
    AdvanceLocked(lock, *k, waits, count);
}

void LinkCoordinator::AdvanceLocked(std::unique_lock<std::mutex>& lock, Console& k, retro_link_wait* const* waits,
                                    unsigned count)
{
    // The console's own, sized once: an advance fills their first n entries.
    std::vector<retro_link_wait>& local = k.adv_local;
    std::vector<unsigned>& from = k.adv_from;
    std::vector<Port*>& ports = k.adv_ports;
    std::vector<retro_link_wait*>& list = k.adv_list;
    if (local.size() < count)
    {
        local.resize(count);
        from.resize(count);
        ports.resize(count);
        list.resize(count);
    }
    unsigned n = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        Port* p = Resolve(waits[i]->handle);
        if (!p || p->k != &k || !p->bp)
        {
            waits[i]->grant = RETRO_LINK_UNBOUNDED;
            waits[i]->wake_flags = RETRO_LINK_WAKE_NONE;
            continue;
        }
        retro_link_wait w = *waits[i];
        w.handle = p->bp;
        local[n] = w;
        from[n] = i;
        ports[n] = p;
        list[n] = &local[n];
        ++n;
    }
    if (!n)
    {
        return;
    }
    Domain& d = *k.d;

    link_bus_publish(d.bus, k.c, list.data(), n);
    Wake(d, false);
    ++m_counters.advance_calls;
    for (unsigned i = 0; i < n; ++i)
    {
        ++ports[i]->cost.advance_calls;
    }

    const bool measure = MeasureWaits();
    const std::thread::id self = std::this_thread::get_id();
    k.test_valid = false; // a new publish: test it afresh
    while (!k.stopping && !link_bus_released(d.bus) && BlockedLocked(k, list.data(), n))
    {
        // A co-scheduled member on its cothread hands the thread back to its
        // leader, which runs another console and resumes this one once the
        // advance can be granted.
        if (k.g && k.g->current == &k && k.g->tid == self)
        {
            ++m_counters.advance_waits;
            ++m_counters.co_parks;
            for (unsigned i = 0; i < n; ++i)
            {
                ++ports[i]->cost.advance_waits;
            }
            k.co_state = Console::CoState::Parked;
            k.wait_list = list.data();
            k.wait_n = n;
            Co::Handle ret = k.ret;
            lock.unlock();
            Co::Switch(ret);
            lock.lock();
            k.wait_list = nullptr;
            k.wait_n = 0;
            continue;
        }
        // A leader runs a member that can run instead of waiting.
        Group* g = k.lead;
        const bool leads = g && !g->members.empty() && g->tid == self && !g->current;
        if (leads)
        {
            // First the one it waits for, and one at a time: the leader goes on
            // as soon as it can, and what it publishes then carries the others
            // further before they park again.
            Console* m = AwaitedLocked(*g, k);
            if (!m)
            {
                m = PickLocked(*g, false);
            }
            if (m)
            {
                // Diagnostic: a leader's time in its members' frames counts as
                // its wait, so its own cost is its frame less this.
                const auto ran_at =
                    measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                ResumeLocked(lock, *g, *m);
                if (measure && !k.stopping)
                {
                    const uint64_t ran = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ran_at)
                            .count());
                    for (unsigned i = 0; i < n; ++i)
                    {
                        ports[i]->cost.blocked_ns += ran;
                    }
                }
                continue;
            }
        }
        // Watch for a peer's publish a moment before sleeping. Nothing here may
        // touch the bus or a port while the lock is released. Never in a
        // co-scheduled group: every peer that could publish runs on this thread.
        else if (SpinAllowed() && !(k.g && k.g->tid == self))
        {
            const uint64_t seen = m_epoch.load(std::memory_order_acquire);
            lock.unlock();
            const auto until = std::chrono::steady_clock::now() + SPIN;
            bool moved = false;
            for (unsigned spins = 0;; ++spins)
            {
                if (m_epoch.load(std::memory_order_acquire) != seen)
                {
                    moved = true;
                    break;
                }
                XENU_CPU_RELAX();
                if ((spins & 63) == 63 && std::chrono::steady_clock::now() >= until)
                {
                    break;
                }
            }
            lock.lock();
            if (k.stopping)
            {
                break;
            }
            if (moved || m_epoch.load(std::memory_order_acquire) != seen)
            {
                continue;
            }
        }
        // A grouped console parked off its group's thread: its members cannot
        // run until the leader's thread comes back to them. Said once.
        if (((k.lead && k.lead->tid != self) || (k.g && k.g->tid != self)) && !k.foreign_noted)
        {
            k.foreign_noted = true;
            LogWarning("Link: console " + std::to_string(k.c) +
                       " parks off its co-scheduled group's thread; its peers wait for that thread.");
        }
        ++m_counters.advance_waits;
        for (unsigned i = 0; i < n; ++i)
        {
            ++ports[i]->cost.advance_waits;
        }
        const auto parked_at = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        k.parked = true;
        k.wait_list = list.data();
        k.wait_n = n;
        if (leads)
        {
            g->leader_waiting = true;
        }
        // Woken when the advance can be granted, or a leader's member can run.
        // The timeout only re-tests the same condition, so it cannot change a
        // grant, which is a function of what the consoles publish; it keeps a
        // missed wake from becoming a hang.
        k.cv.wait_for(lock, std::chrono::milliseconds(2));
        // A timed-out wait tests everything afresh, whatever moved.
        k.test_valid = false;
        if (leads)
        {
            g->leader_waiting = false;
            for (Console* m : g->members)
            {
                m->test_valid = false;
            }
        }
        k.parked = false;
        k.wait_list = nullptr;
        k.wait_n = 0;
        if (k.stopping)
        {
            break;
        }
        if (measure)
        {
            const uint64_t slept = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - parked_at)
                    .count());
            for (unsigned i = 0; i < n; ++i)
            {
                Port* p = ports[i];
                p->cost.blocked_ns += slept;
                p->cost.worst_block_ns = std::max(p->cost.worst_block_ns, slept);
                p->cost.stalls_over_20ms += slept > 20000000ull;
                p->cost.stalls_over_100ms += slept > 100000000ull;
            }
        }
    }
    if (k.stopping)
    {
        for (unsigned i = 0; i < n; ++i)
        {
            waits[from[i]]->grant = RETRO_LINK_UNBOUNDED;
            waits[from[i]]->wake_flags =
                waits[from[i]]->wake_flags != RETRO_LINK_WAKE_NONE ? RETRO_LINK_WAKE_DETACHED : RETRO_LINK_WAKE_NONE;
        }
        return;
    }
    link_bus_grant(d.bus, k.c, list.data(), n);
    for (unsigned i = 0; i < n; ++i)
    {
        waits[from[i]]->grant = local[i].grant;
        waits[from[i]]->wake_flags = local[i].wake_flags;
    }
}

// ── Frames ──────────────────────────────────────────────────────────────────

void LinkCoordinator::FrameStart(Wrapper* owner)
{
    FrameStartImpl(owner, true);
}

void LinkCoordinator::FrameStartImpl(Wrapper* owner, bool may_wait)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    Console* k = FindConsole(owner);
    if (!k)
    {
        return;
    }
    Domain& d = *k->d;
    // A saver waiting for every console to stand at an edge: wait at this one,
    // a while at most, since a peer of another span may need this console to run.
    // Not on a leader's thread, which the saver needs running.
    if (d.saving && may_wait)
    {
        k->cv.wait_for(lock, std::chrono::milliseconds(250), [&] { return !d.saving || k->stopping; });
    }
    if (k->stopping)
    {
        return;
    }
    if (link_bus_resume_pending(d.bus, k->c))
    {
        link_bus_frame_resume(d.bus, k->c);
    }
    else
    {
        link_bus_frame_start(d.bus, k->c);
    }
    k->in_frame = true;
    Wake(d, true);
}

void LinkCoordinator::FrameEnd(Wrapper* owner)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* k = FindConsole(owner);
    if (!k || !k->in_frame)
    {
        return;
    }
    Domain& d = *k->d;
    link_bus_frame_end(d.bus, k->c);
    k->in_frame = false;
    link_bus_step_end(d.bus);
    for (auto& p : m_ports)
    {
        if (p->k == k && p->bp)
        {
            p->placed = true;
        }
    }
    Reconcile(d);
    // Each port sees its bus change at its own edges.
    ++m_topology_epoch;
    Wake(d, true);
    if (d.saving)
    {
        d.edge_cv.notify_all();
    }
}

// ── Co-scheduling ───────────────────────────────────────────────────────────

void LinkCoordinator::SetPowerOnBarrier(bool on)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_power_on_barrier = on;
}

void LinkCoordinator::SetCoschedEnabled(bool on)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_cosched = on;
}

LinkCoordinator::Console* LinkCoordinator::FindAnyConsole(Wrapper* owner)
{
    if (Console* k = FindConsole(owner))
    {
        return k;
    }
    for (auto& k : m_consoles)
    {
        if (k->owner == owner && (k->g || k->lead))
        {
            return k.get();
        }
    }
    return nullptr;
}

/// Who should lead k's group, or null for none: the consoles cabled to k,
/// directly or through others, that run their frames through RunFrame. The one
/// whose frames are bound to its own thread leads; with none, the lowest bus
/// index. Two bound consoles cannot share a thread, so they are not grouped.
LinkCoordinator::Console* LinkCoordinator::DesiredLeader(Console& k)
{
    static const bool env = CoschedFromEnv();
    if (!m_cosched || !env || k.stopping)
    {
        return nullptr;
    }
    std::vector<Console*> comp{&k};
    for (size_t i = 0; i < comp.size(); ++i)
    {
        for (auto& p : m_ports)
        {
            if (p->k != comp[i])
            {
                continue;
            }
            for (Port* q : p->applied)
            {
                if (!q->k->stopping && std::find(comp.begin(), comp.end(), q->k) == comp.end())
                {
                    comp.push_back(q->k);
                }
            }
        }
    }
    Console* bound = nullptr;
    Console* lowest = nullptr;
    unsigned offered = 0;
    for (Console* c : comp)
    {
        if (!c->offered)
        {
            continue;
        }
        ++offered;
        if (c->affinity == Affinity::Bound)
        {
            if (bound)
            {
                return nullptr;
            }
            bound = c;
        }
        if (!lowest || c->c < lowest->c)
        {
            lowest = c;
        }
    }
    if (offered < 2)
    {
        return nullptr;
    }
    return bound ? bound : lowest;
}

/// The member k's blocked advance waits for, if it can run now, or null.
LinkCoordinator::Console* LinkCoordinator::AwaitedLocked(Group& g, Console& k)
{
    if (k.test_valid)
    {
        for (Console* m : g.members)
        {
            if (m->c == k.test_by)
            {
                return RunnableLocked(g, *m, false) ? m : nullptr;
            }
        }
    }
    return nullptr;
}

/// Whether k's advance `waits` still cannot be granted. An advance that was
/// blocked by a peer's bound stays blocked until that peer's buses move (a
/// publish or a send there: link_bus_changes) or the bus changes shape (an
/// attach, a frame edge, a drop: m_shape_epoch), as a bound is the least of
/// the peers' and another peer moving cannot raise it. So it is tested again
/// only then: with four peers that saves most of the tests.
bool LinkCoordinator::BlockedLocked(Console& k, retro_link_wait* const* waits, unsigned n)
{
    link_bus_t* bus = k.d->bus;
    if (k.test_valid && k.test_shape == m_shape_epoch && link_bus_changes(bus, k.test_by) == k.test_changes)
    {
        return true;
    }
    link_bus_blocker by{};
    const bool blocked = link_bus_blocked_by(bus, k.c, waits, n, &by);
    k.test_valid = blocked && by.peer_console < DOMAIN_CONSOLES;
    if (k.test_valid)
    {
        k.test_by = by.peer_console;
        k.test_changes = link_bus_changes(bus, by.peer_console);
        k.test_shape = m_shape_epoch;
    }
    return blocked;
}

/// Whether member m can run now: parked in an advance that can be granted, or
/// asking for a frame. With `post`, one frame of its own a step of the leader's.
bool LinkCoordinator::RunnableLocked(Group& g, Console& m, bool post)
{
    if (m.co_state == Console::CoState::Parked)
    {
        return m.stopping || link_bus_released(g.d->bus) || !m.wait_list || !BlockedLocked(m, m.wait_list, m.wait_n);
    }
    return m.co_state == Console::CoState::Requested && !m.stopping && !g.dissolving && !g.d->saving &&
           (!post || m.admitted != g.step);
}

/// The next console to run, lowest bus index first: a parked one whose
/// advance can now be granted (or that is going), else one whose frame is
/// asked for. After the leader's frame (`post`), a member starts at most one
/// frame a step, so a member asking at once again cannot hold the leader.
LinkCoordinator::Console* LinkCoordinator::PickLocked(Group& g, bool post)
{
    for (Console* m : g.members)
    {
        if (RunnableLocked(g, *m, post))
        {
            return m;
        }
    }
    return nullptr;
}

void LinkCoordinator::ResumeLocked(std::unique_lock<std::mutex>& lock, Group& g, Console& m)
{
    if (m.co_state == Console::CoState::Requested)
    {
        if (!m.co)
        {
            m.co = Co::Create(CoschedStack(COSCHED_STACK), &LinkCoordinator::CoEntry);
        }
        if (!m.co)
        {
            LogError("Link: no cothread for a co-scheduled console; it runs on its own thread.");
            LeaveGroupLocked(m);
            m.co_state = Console::CoState::Idle;
            m.cv.notify_all();
            return;
        }
        m.admitted = g.step;
    }
    m.co_state = Console::CoState::Running;
    m.ret = Co::Current();
    g.current = &m;
    ++m_counters.co_switches;
    t_co_entry = &m;
    Wrapper* was = CurrentThreadWrapper();
    lock.unlock();
    SwitchThreadWrapper(m.owner);
    Co::Switch(m.co);
    SwitchThreadWrapper(was);
    lock.lock();
    g.current = nullptr;
    if (m.co_state == Console::CoState::Done)
    {
        m.cv.notify_all();
    }
}

/// Each member's cothread: its frames, one per resume from Requested.
void LinkCoordinator::CoEntry()
{
    Console* k = static_cast<Console*>(t_co_entry);
    for (;;)
    {
        Get().CoFrame(*k);
    }
}

void LinkCoordinator::CoFrame(Console& k)
{
    Wrapper* owner = k.owner;
    RunFn run = k.run;
    void* user = k.user;
    FrameStartImpl(owner, false);
    run(user);
    FrameEnd(owner);
    Co::Handle ret;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        k.co_state = Console::CoState::Done;
        ret = k.ret;
    }
    Co::Switch(ret);
}

/// A dissolving group's members that asked for a frame not yet started run
/// it on their own threads.
void LinkCoordinator::HandBackLocked(Group& g)
{
    if (!g.dissolving)
    {
        return;
    }
    for (size_t i = 0; i < g.members.size();)
    {
        Console* m = g.members[i];
        if (m->co_state != Console::CoState::Requested)
        {
            ++i;
            continue;
        }
        LeaveGroupLocked(*m);
        m->co_state = Console::CoState::Idle;
        m->cv.notify_all();
    }
}

/// m leaves its group. Only at an edge: its cothread holds no frame.
void LinkCoordinator::LeaveGroupLocked(Console& m)
{
    Group* g = m.g;
    if (!g)
    {
        return;
    }
    g->members.erase(std::remove(g->members.begin(), g->members.end(), &m), g->members.end());
    m.g = nullptr;
    Co::Delete(m.co);
    m.co = nullptr;
}

/// Once every member stands at an edge, the group is gone.
bool LinkCoordinator::TryDissolveLocked(Group& g)
{
    for (Console* m : g.members)
    {
        if (m->co_state != Console::CoState::Idle && m->co_state != Console::CoState::Done)
        {
            return false;
        }
    }
    while (!g.members.empty())
    {
        LeaveGroupLocked(*g.members.back());
    }
    Console* leader = g.leader;
    leader->lead = nullptr;
    Log("Link: console " + std::to_string(leader->c) + " stops leading a co-scheduled group.");
    m_groups.erase(std::remove_if(m_groups.begin(), m_groups.end(),
                                  [&g](const std::unique_ptr<Group>& e) { return e.get() == &g; }),
                   m_groups.end());
    return true;
}

void LinkCoordinator::LeadFrame(std::unique_lock<std::mutex>& lock, Console& k, RunFn run, void* user)
{
    Group& g = *k.lead;
    ++g.step;
    HandBackLocked(g);
    lock.unlock();
    // Its own frame on its own thread and stack. Where one of its advances
    // cannot be granted, the members run (AdvanceLocked).
    FrameStart(k.owner);
    run(user);
    FrameEnd(k.owner);
    lock.lock();
    // Then whatever of theirs can run, so a member's frame is not left waiting
    // a whole frame of the leader's for want of a thread.
    while (Console* m = PickLocked(g, true))
    {
        ResumeLocked(lock, g, *m);
    }
    if (g.dissolving)
    {
        HandBackLocked(g);
        TryDissolveLocked(g);
    }
}

/// Whether k, before its first frame, waits for a peer cabled to it. Only
/// once k's own cabled ports are attached: a console that attaches inside its
/// first frame (Dolphin does) runs it. Then every peer the room cabled to k must
/// have attached, the cable be on the bus and the peer have its place on the
/// timeline, so that no console runs a frame before all of them are placed
/// together.
bool LinkCoordinator::HeldAtPowerOn(Console& k)
{
    // Places whatever stands at an edge with its ports attached: consoles that
    // all attached before any frame would otherwise wait for one another.
    link_bus_step_end(k.d->bus);
    Reconcile(*k.d); // a machine held runs no frame whose edge would do it
    ++m_shape_epoch;
    for (auto& p : m_ports)
    {
        if (p->bp && p->k->d == k.d && !p->k->in_frame)
        {
            p->placed = true;
        }
    }
    bool waiting = false;
    for (const auto& l : m_links)
    {
        const Port* mine = l.first->k == &k ? l.first : (l.second->k == &k ? l.second : nullptr);
        if (!mine)
        {
            continue;
        }
        const Port* peer = mine == l.first ? l.second : l.first;
        if (!mine->bp)
        {
            return false; // k attaches by running
        }
        if (peer->k->stopping)
        {
            continue; // gone: nothing to wait for
        }
        if (!peer->bp || !peer->placed ||
            std::find(mine->applied.begin(), mine->applied.end(), peer) == mine->applied.end())
        {
            waiting = true; // not attached, not placed on the timeline, or not cabled yet
        }
    }
    if (!waiting)
    {
        if (k.held_calls)
        {
            Log("Link: console " + std::to_string(k.c) + " starts with its cabled peers, after " +
                std::to_string(k.held_calls) + " held calls.");
        }
        return false;
    }
    if (k.held_calls == 0)
    {
        Log("Link: console " + std::to_string(k.c) + " waits at power-on for a cabled peer.");
    }
    if (++k.held_calls > POWER_ON_HOLD_LIMIT)
    {
        LogWarning("Link: console " + std::to_string(k.c) + " starts without a cabled peer, which never attached.");
        return false;
    }
    return true;
}

bool LinkCoordinator::RunFrame(Wrapper* owner, RunFn run, void* user, Affinity affinity)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    Console* k = FindAnyConsole(owner);
    if (k && !k->started && !k->stopping && m_power_on_barrier)
    {
        if (HeldAtPowerOn(*k))
        {
            // Woken by an attach; the timeout keeps a held machine's loop slow.
            k->cv.wait_for(lock, std::chrono::milliseconds(2));
            return false;
        }
        k->started = true;
    }
    if (k)
    {
        k->affinity = affinity;
        k->offered = true;
        Console* want = DesiredLeader(*k);

        if (k->lead)
        {
            if (want != k)
            {
                k->lead->dissolving = true;
            }
            LeadFrame(lock, *k, run, user);
            return true;
        }

        // A member stands at an edge here: it may leave, or join, now.
        if (k->g && (want != k->g->leader || k->g->dissolving))
        {
            LeaveGroupLocked(*k);
        }
        if (!k->g && want == k)
        {
            m_groups.push_back(std::make_unique<Group>());
            Group& g = *m_groups.back();
            g.d = k->d;
            g.leader = k;
            g.tid = std::this_thread::get_id();
            k->lead = &g;
            if (!Co::Current())
            {
                m_groups.pop_back();
                k->lead = nullptr;
            }
            else
            {
                ++m_counters.groups;
                Log("Link: console " + std::to_string(k->c) + " leads a co-scheduled group.");
                LeadFrame(lock, *k, run, user);
                return true;
            }
        }
        if (!k->g && want && want != k && want->lead && !want->lead->dissolving && want->lead->d == k->d)
        {
            Group& g = *want->lead;
            k->g = &g;
            auto at = std::find_if(g.members.begin(), g.members.end(), [k](Console* m) { return m->c > k->c; });
            g.members.insert(at, k);
            Log("Link: console " + std::to_string(k->c) + " joins console " + std::to_string(want->c) +
                "'s co-scheduled group.");
        }

        if (k->g)
        {
            k->run = run;
            k->user = user;
            k->co_state = Console::CoState::Requested;
            Wake(*k->d, false);
            for (;;)
            {
                k->cv.wait_for(lock, std::chrono::milliseconds(100));
                if (k->co_state == Console::CoState::Done)
                {
                    k->co_state = Console::CoState::Idle;
                    return true;
                }
                if (k->co_state == Console::CoState::Requested && k->stopping)
                {
                    // Going, and not started: this frame is not run.
                    k->co_state = Console::CoState::Idle;
                    LeaveGroupLocked(*k);
                    return true;
                }
                if (k->co_state == Console::CoState::Idle)
                {
                    break; // handed back: run it here
                }
            }
        }
    }
    lock.unlock();
    FrameStart(owner);
    run(user);
    FrameEnd(owner);
    return true;
}

Wrapper* LinkCoordinator::LeaderOf(Wrapper* owner)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const Console* k = FindConsole(owner);
    return !k ? nullptr : k->lead ? owner : k->g ? k->g->leader->owner : nullptr;
}

void LinkCoordinator::LeaveCosched(Wrapper* owner)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    for (auto& e : m_consoles)
    {
        Console& k = *e;
        if (k.owner != owner)
        {
            continue;
        }
        if (k.g && k.co_state != Console::CoState::Running && k.co_state != Console::CoState::Parked)
        {
            k.co_state = Console::CoState::Idle;
            LeaveGroupLocked(k);
        }
        if (Group* g = k.lead)
        {
            // Every member's frame in progress runs to its end here, on the
            // thread it has been running on; any not started goes home.
            g->dissolving = true;
            for (;;)
            {
                HandBackLocked(*g);
                if (TryDissolveLocked(*g))
                {
                    break;
                }
                if (Console* m = PickLocked(*g, false))
                {
                    ResumeLocked(lock, *g, *m);
                    continue;
                }
                g->leader_waiting = true;
                k.cv.wait_for(lock, std::chrono::milliseconds(2));
                g->leader_waiting = false;
                for (Console* m : g->members)
                {
                    m->test_valid = false;
                }
            }
        }
    }
}

void LinkCoordinator::Renumbered(Wrapper* owner)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (Console* k = FindConsole(owner))
    {
        link_bus_renumbered(k->d->bus, k->c);
        Wake(*k->d, true);
    }
}

void LinkCoordinator::DropOwner(Wrapper* owner)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* k = FindConsole(owner);
    if (!k)
    {
        return;
    }
    Domain& d = *k->d;
    ForgetLocked(*k);
    Reconcile(d);
    ++m_topology_epoch;
    Wake(d, true);
    if (d.saving)
    {
        d.edge_cv.notify_all();
    }
}

void LinkCoordinator::ForgetLocked(Console& k)
{
    Domain& d = *k.d;
    for (auto& p : m_ports)
    {
        if (p->k != &k || (!p->cost.advance_calls))
        {
            continue;
        }
        Log("Link: console " + std::to_string(k.c) + " port " + std::to_string(p->port) + ": " +
            std::to_string(p->cost.advance_calls) + " advances, " + std::to_string(p->cost.advance_waits) +
            " parked, worst " + std::to_string(static_cast<double>(p->cost.worst_block_ns) / 1e6) + " ms");
    }
    // Its ports leave at once: silent members to each peer until that peer's
    // next edge. A frame left open is closed so the domain can still be saved.
    link_bus_console_gone(d.bus, k.c);
    if (k.in_frame)
    {
        link_bus_frame_end(d.bus, k.c);
        link_bus_step_end(d.bus);
        k.in_frame = false;
    }
    k.stopping = true;
    k.cv.notify_all();
    d.slots[k.c] = nullptr;

    for (auto& p : m_ports)
    {
        if (p->k == &k && !p->applied.empty() &&
            std::find(d.leftover.begin(), d.leftover.end(), std::make_pair(k.c, p->port)) == d.leftover.end())
        {
            d.leftover.emplace_back(k.c, p->port);
        }
    }
    for (auto& p : m_ports)
    {
        for (auto& q : m_ports)
        {
            if (q->k == &k)
            {
                p->applied.erase(std::remove(p->applied.begin(), p->applied.end(), q.get()), p->applied.end());
            }
        }
    }
    m_links.erase(std::remove_if(m_links.begin(), m_links.end(), [&k](const std::pair<Port*, Port*>& l)
                                 { return l.first->k == &k || l.second->k == &k; }),
                  m_links.end());
    m_ports.erase(
        std::remove_if(m_ports.begin(), m_ports.end(), [&k](const std::unique_ptr<Port>& p) { return p->k == &k; }),
        m_ports.end());
    m_sink_clocks.erase(
        std::remove_if(m_sink_clocks.begin(), m_sink_clocks.end(), [&k](const auto& e) { return e.first == k.owner; }),
        m_sink_clocks.end());
}

// ── The room's cables ───────────────────────────────────────────────────────

bool LinkCoordinator::Connect(Wrapper* a, unsigned port_a, Wrapper* b, unsigned port_b)
{
    if (!a || !b || (a == b && port_a == port_b))
    {
        LogError("Connect: a port cannot be cabled to itself.");
        return false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* ka = ConsoleFor(a);
    Console* kb = ConsoleFor(b);
    if (!ka || !kb || ka->d != kb->d)
    {
        return false;
    }
    Port& pa = PortFor(*ka, port_a);
    Port& pb = PortFor(*kb, port_b);
    for (const auto& l : m_links)
    {
        if ((l.first == &pa && l.second == &pb) || (l.first == &pb && l.second == &pa))
        {
            return true;
        }
    }
    m_links.emplace_back(&pa, &pb);
    Reconcile(*ka->d);
    ++m_topology_epoch;
    Wake(*ka->d, true);
    return true;
}

bool LinkCoordinator::ConnectGroup(const std::vector<std::pair<Wrapper*, unsigned>>& ports)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::vector<Port*> group;
    Domain* d = nullptr;
    for (const auto& entry : ports)
    {
        Console* k = entry.first ? ConsoleFor(entry.first) : nullptr;
        if (!k)
        {
            continue;
        }
        if (d && k->d != d)
        {
            LogError("ConnectGroup: machines of different netplay groups.");
            return false;
        }
        d = k->d;
        Port& p = PortFor(*k, entry.second);
        if (std::find(group.begin(), group.end(), &p) == group.end())
        {
            group.push_back(&p);
        }
    }
    if (!d)
    {
        return false;
    }

    auto cut = [this](Port* p)
    {
        m_links.erase(std::remove_if(m_links.begin(), m_links.end(),
                                     [p](const std::pair<Port*, Port*>& l) { return l.first == p || l.second == p; }),
                      m_links.end());
        p->seat = -1;
    };
    if (group.size() < 2)
    {
        for (Port* p : group)
        {
            cut(p);
        }
        Reconcile(*d);
        ++m_topology_epoch;
        Wake(*d, true);
        return false;
    }

    // Stated as a set: whatever these were on before, they are on this now.
    for (Port* p : group)
    {
        cut(p);
    }
    for (size_t i = 1; i < group.size(); ++i)
    {
        m_links.emplace_back(group.front(), group[i]);
    }
    for (size_t i = 0; i < group.size(); ++i)
    {
        group[i]->seat = static_cast<int>(i);
    }
    Reconcile(*d);
    ++m_topology_epoch;
    Wake(*d, true);
    return true;
}

void LinkCoordinator::Disconnect(Wrapper* owner, unsigned port)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = FindPort(owner, port);
    if (!p)
    {
        return;
    }
    m_links.erase(std::remove_if(m_links.begin(), m_links.end(),
                                 [p](const std::pair<Port*, Port*>& l) { return l.first == p || l.second == p; }),
                  m_links.end());
    p->seat = -1;
    Reconcile(*p->k->d);
    ++m_topology_epoch;
    Wake(*p->k->d, true);
}

// ── State ───────────────────────────────────────────────────────────────────

bool LinkCoordinator::SaveLocked(Domain& d, std::vector<uint8_t>& out)
{
    const size_t size = link_bus_save_size(d.bus);
    out.resize(size);
    if (!size || !link_bus_save(d.bus, out.data(), size))
    {
        out.clear();
        return false;
    }
    return true;
}

bool LinkCoordinator::LoadLocked(Domain& d, const std::vector<uint8_t>& in)
{
    if (in.empty() || !link_bus_load(d.bus, in.data(), in.size()))
    {
        return false;
    }
    ++m_topology_epoch;
    Wake(d, true);
    return true;
}

bool LinkCoordinator::SaveDomainOf(Wrapper* owner, std::vector<uint8_t>& out, unsigned wait_ms)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    Console* k = FindConsole(owner);
    if (!k)
    {
        return false;
    }
    Domain& d = *k->d;
    if (wait_ms && !AllAtEdge(d))
    {
        d.saving = true;
        d.edge_cv.wait_for(lock, std::chrono::milliseconds(wait_ms), [&] { return AllAtEdge(d); });
        d.saving = false;
        for (Console* c : d.slots)
        {
            if (c)
            {
                c->cv.notify_all();
            }
        }
    }
    return AllAtEdge(d) && SaveLocked(d, out);
}

bool LinkCoordinator::LoadDomainOf(Wrapper* owner, const std::vector<uint8_t>& in)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* k = FindConsole(owner);
    return k && AllAtEdge(*k->d) && LoadLocked(*k->d, in);
}

bool LinkCoordinator::SaveDomain(const void* key, std::vector<uint8_t>& out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& d : m_domains)
    {
        if (d->key == key)
        {
            return AllAtEdge(*d) && SaveLocked(*d, out);
        }
    }
    out.clear();
    return false;
}

bool LinkCoordinator::LoadDomain(const void* key, const std::vector<uint8_t>& in)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& d : m_domains)
    {
        if (d->key == key)
        {
            return AllAtEdge(*d) && LoadLocked(*d, in);
        }
    }
    return false;
}

// ── The room's questions ────────────────────────────────────────────────────

int LinkCoordinator::PeersFor(Wrapper* owner, unsigned port, unsigned* count)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = FindPort(owner, port);
    if (!p || !p->bp)
    {
        if (count)
        {
            *count = 0;
        }
        return -1;
    }
    const int index = link_bus_peers(p->k->d->bus, p->k->c, p->bp, count);
    if (index < 0)
    {
        return index;
    }
    SeatOrder(*p);
    return static_cast<unsigned>(index) < p->bus_to_seat.size() ? static_cast<int>(p->bus_to_seat[index]) : index;
}

uint64_t LinkCoordinator::Delivered(Wrapper* owner, unsigned port)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = FindPort(owner, port);
    return p ? p->delivered : 0;
}

uint64_t LinkCoordinator::Sent(Wrapper* owner, unsigned port)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = FindPort(owner, port);
    return p ? p->sent : 0;
}

bool LinkCoordinator::CostFor(Wrapper* owner, unsigned port, Cost& out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    Port* p = FindPort(owner, port);
    if (!p)
    {
        return false;
    }
    out = p->cost;
    return true;
}

void LinkCoordinator::SetSinkClock(Wrapper* owner, std::shared_ptr<SinkClock> clock)
{
    if (!owner)
    {
        return;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    for (auto& entry : m_sink_clocks)
    {
        if (entry.first == owner)
        {
            entry.second = std::move(clock);
            ++m_topology_epoch;
            return;
        }
    }
    m_sink_clocks.emplace_back(owner, std::move(clock));
    ++m_topology_epoch;
}

void LinkCoordinator::BusSinkClocks(Wrapper* owner, std::vector<std::shared_ptr<SinkClock>>& out)
{
    out.clear();
    std::lock_guard<std::mutex> lock(m_mutex);
    Console* k = FindConsole(owner);
    if (!k)
    {
        return;
    }
    unsigned consoles[LINK_BUS_MAX_BUS_PORTS];
    for (auto& p : m_ports)
    {
        if (p->k != k || !p->bp)
        {
            continue;
        }
        const unsigned n = std::min<unsigned>(
            link_bus_view_ports(k->d->bus, p->bp, consoles, nullptr, LINK_BUS_MAX_BUS_PORTS), LINK_BUS_MAX_BUS_PORTS);
        for (unsigned i = 0; i < n; ++i)
        {
            Console* peer = k->d->slots[consoles[i]];
            if (!peer || peer == k)
            {
                continue;
            }
            for (const auto& entry : m_sink_clocks)
            {
                if (entry.first == peer->owner && entry.second &&
                    std::find(out.begin(), out.end(), entry.second) == out.end())
                {
                    out.push_back(entry.second);
                }
            }
        }
    }
}

uint64_t LinkCoordinator::TopologyEpoch() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_topology_epoch;
}

LinkCoordinator::Counters LinkCoordinator::CountersSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_counters;
}

void LinkCoordinator::ResetCounters()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_counters = Counters{};
}

link_bus_counts LinkCoordinator::BusCounts(Wrapper* owner)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    link_bus_counts counts{};
    if (Console* k = FindConsole(owner))
    {
        link_bus_get_counts(k->d->bus, &counts);
    }
    return counts;
}
}
