// Apart from DynLib.hpp for <windows.h>, whose macros rename members of the headers that include that one.
#include "DynLib.hpp"

#ifdef _WIN32
#include <windows.h>
#include <cstddef>
#include <cstdint>
#else
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#endif

namespace Xenu
{
bool DynLib_Abandon(void* handle)
{
#ifdef _WIN32
    // They run from the library's entry point, and Windows has no other way to leave that out: so the entry point of
    // this one copy, which nothing calls into again, becomes `mov eax, 1; ret`.
    const uint8_t* base = static_cast<const uint8_t*>(handle);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
    {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    {
        return false;
    }
    if (nt->OptionalHeader.AddressOfEntryPoint == 0)
    {
        return true;
    }
    uint8_t* entry = const_cast<uint8_t*>(base) + nt->OptionalHeader.AddressOfEntryPoint;
    const uint8_t answer_true[] = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3};
    DWORD before;
    if (!VirtualProtect(entry, sizeof(answer_true), PAGE_EXECUTE_READWRITE, &before))
    {
        return false;
    }
    for (size_t i = 0; i < sizeof(answer_true); ++i)
    {
        entry[i] = answer_true[i];
    }
    VirtualProtect(entry, sizeof(answer_true), before, &before);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(answer_true));
    return true;
#else
    // Exit handlers run newest first: one made now comes before every destructor the library registered as it loaded.
    // By then the app has closed down, and only destructors are left.
    (void)handle;
    static const bool arranged = []
    {
#ifdef __GLIBC__
        return on_exit(
                   [](int status, void*)
                   {
                       std::fflush(nullptr);
                       _exit(status);
                   },
                   nullptr) == 0;
#else
        return std::atexit(
                   []
                   {
                       std::fflush(nullptr);
                       _exit(0);
                   }) == 0;
#endif
    }();
    return arranged;
#endif
}
}
