#pragma once

#include "ThreadCommand.hpp"

#include <functional>
#include <utility>

namespace Xenu
{
/// Runs a function on the main thread, in queue order with the frames around
/// it. For small bookkeeping that would not earn a class of its own (the shared
/// frame ring's build, show and retire).
class ThreadCommandCall : public ThreadCommand
{
  public:
    explicit ThreadCommandCall(std::function<void()> fn) : m_fn(std::move(fn)) {}
    void Execute() override
    {
        if (m_fn)
        {
            m_fn();
        }
    }

  private:
    std::function<void()> m_fn;
};
}
