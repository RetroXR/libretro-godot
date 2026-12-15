#pragma once

#include <cstddef>

namespace Xenu
{
/// Cothreads for running linked consoles on one OS thread. Windows fibers on
/// Windows (they keep the thread's stack bounds, SEH and C++ unwinding right on
/// a cothread's stack, which libco's amd64 backend does not), libco elsewhere.
/// Each context keeps its own floating-point control state across a switch.
namespace Co
{
using Handle = void*;

/// The calling context, making the thread able to switch first if need be.
Handle Current();
/// A cothread that runs `entry` on its first switch. `entry` never returns.
Handle Create(size_t stack_size, void (*entry)());
/// Only a cothread that is not running.
void Delete(Handle co);
void Switch(Handle to);
}
}
