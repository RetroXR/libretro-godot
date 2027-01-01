#pragma once

#include <atomic>
#include <mutex>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>

#include "CoreGuard.hpp"
#include "Debug.hpp"

namespace Xenu
{
/// Whether this copy of the core has failed: thrown out of a call, and so stopped somewhere in the middle of its
/// work. Nothing may call into it again, a teardown included, and nothing it still holds may be freed.
class CoreFault
{
  public:
    bool Failed() const { return m_failed.load(std::memory_order_acquire); }

    /// The call it failed in and what it said: "retro_run: SEGA 3D: Max polygon limit exceeded".
    std::string Describe() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_where + ": " + m_why;
    }
    /// What it said alone, for the player.
    std::string Why() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_why;
    }

    /// Runs `call`, unless this core has failed. A failure answers with a value-initialized result: no memory, no
    /// size, not loaded, not saved -- which every caller already has to take from a working core.
    template <typename F> auto Run(const char* where, F&& call) -> decltype(call())
    {
        using R = decltype(call());
        if (Failed())
        {
            return R();
        }
        char why[512];
        if constexpr (std::is_void_v<R>)
        {
            if (!GuardedCall([](void* f) { (*static_cast<std::remove_reference_t<F>*>(f))(); }, &call, why,
                             sizeof(why)))
            {
                Fail(where, why);
            }
        }
        else
        {
            struct Job
            {
                std::remove_reference_t<F>* call;
                R result;
            } job{&call, R()};
            if (!GuardedCall(
                    [](void* j)
                    {
                        Job* job = static_cast<Job*>(j);
                        job->result = (*job->call)();
                    },
                    &job, why, sizeof(why)))
            {
                Fail(where, why);
                return R();
            }
            return job.result;
        }
    }

  private:
    void Fail(const char* where, const char* why)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            // The first is the cause.
            if (m_failed.load(std::memory_order_relaxed))
            {
                return;
            }
            m_where = where;
            m_why = why[0] ? why : "it gave no reason";
            m_failed.store(true, std::memory_order_release);
        }
        LogError("The core threw out of " + Describe() + ". It is not called again.");
    }

    std::atomic<bool> m_failed{false};
    mutable std::mutex m_mutex;
    std::string m_where;
    std::string m_why;
};

/// One of the core's entry points, called as the function it is.
template <typename Fn> class CoreCall;
template <typename R, typename... A> class CoreCall<R (*)(A...)>
{
  public:
    using Fn = R (*)(A...);

    explicit CoreCall(CoreFault& fault) : m_fault(&fault) {}

    void Bind(Fn fn, const char* name)
    {
        m_fn = fn;
        m_name = name;
    }
    explicit operator bool() const { return m_fn != nullptr; }
    R operator()(A... args) const
    {
        return m_fault->Run(m_name, [&]() -> R { return m_fn(args...); });
    }

  private:
    Fn m_fn = nullptr;
    const char* m_name = "";
    CoreFault* m_fault;
};
}
