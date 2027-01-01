#pragma once

#include <cstddef>

namespace Xenu
{
/// Calls fn(arg), and returns false with what was thrown in `why` when a C++ exception came out of it.
///
/// A core reports an error it cannot go on from by throwing (MAME's emu_fatalerror: a polygon limit, a chip
/// register it does not know), and RetroArch goes down with it. Here it must cost one machine and not the room.
/// Everything else of this library is built without exceptions, so this one file is the only place they are caught.
///
/// Only an exception on this thread. A bad memory access, and an exception on a thread the core started, still end
/// the process: after the first the heap cannot be trusted, and nothing of ours is under the second.
bool GuardedCall(void (*fn)(void*), void* arg, char* why, size_t why_size);
}
