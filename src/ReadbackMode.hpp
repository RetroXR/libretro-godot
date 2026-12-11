#pragma once

#include <cstdlib>
#include <cstring>

namespace Xenu
{
/// Every hardware readback (GL, Vulkan, D3D11, D3D12) returns the PREVIOUS
/// frame and lets the GPU finish the current one while the core emulates the
/// next. XENU_SYNC_READBACK=1 makes each wait for the frame it just copied and
/// return that one, the way they all worked before: the control leg of a
/// measurement, and the first thing to try if a picture looks a frame wrong.
///
/// Read once per context (at its first frame). On Windows set it in the shell:
/// getenv reads the C runtime's copy, which Godot's OS.set_environment does not
/// reach. On Android OS.set_environment works.
inline bool SyncReadbackForced()
{
    const char* value = std::getenv("XENU_SYNC_READBACK");
    return value && value[0] != '\0' && std::strcmp(value, "0") != 0;
}
} // namespace Xenu
