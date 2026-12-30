#include "CoThread.hpp"

#include <cstdint>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <libco.h>
#endif

#if defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86) || defined(__i386__)
#include <xmmintrin.h>
#define XENU_CO_X86 1
#elif defined(__aarch64__)
#define XENU_CO_ARM64 1
#endif

namespace Xenu
{
namespace Co
{
namespace
{
/// The control half of the floating-point state: rounding, flush to zero,
/// exception masks. A core may set its own (Dolphin follows the guest's), and
/// another console running in the middle of its frame must not inherit it.
struct FpEnv
{
#if defined(XENU_CO_X86)
    unsigned mxcsr;
#if defined(__GNUC__)
    unsigned short x87;
#endif
#elif defined(XENU_CO_ARM64)
    uint64_t fpcr;
#endif
};

FpEnv SaveFp()
{
    FpEnv e{};
#if defined(XENU_CO_X86)
    e.mxcsr = _mm_getcsr();
#if defined(__GNUC__)
    __asm__ __volatile__("fnstcw %0" : "=m"(e.x87));
#endif
#elif defined(XENU_CO_ARM64)
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(e.fpcr));
#endif
    return e;
}

void RestoreFp(const FpEnv& e)
{
#if defined(XENU_CO_X86)
    _mm_setcsr(e.mxcsr);
#if defined(__GNUC__)
    __asm__ __volatile__("fldcw %0" : : "m"(e.x87));
#endif
#elif defined(XENU_CO_ARM64)
    __asm__ __volatile__("msr fpcr, %0" : : "r"(e.fpcr));
#else
    (void)e;
#endif
}

/// The state a new thread starts with: round to nearest, no flush to zero,
/// every exception masked.
void DefaultFp()
{
#if defined(XENU_CO_X86)
    _mm_setcsr(0x1F80);
#if defined(__GNUC__)
    const unsigned short x87 = 0x037F;
    __asm__ __volatile__("fldcw %0" : : "m"(x87));
#endif
#elif defined(XENU_CO_ARM64)
    const uint64_t fpcr = 0;
    __asm__ __volatile__("msr fpcr, %0" : : "r"(fpcr));
#endif
}

#if !defined(_WIN32)
thread_local void (*t_entry)() = nullptr;

void Entry()
{
    void (*entry)() = t_entry;
    DefaultFp();
    entry();
}
#endif
}

#if defined(_WIN32)

namespace
{
void CALLBACK FiberEntry(void* param)
{
    DefaultFp();
    reinterpret_cast<void (*)()>(param)();
}
}

Handle Current()
{
    if (!IsThreadAFiber())
    {
        return ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
    }
    return GetCurrentFiber();
}

Handle Create(size_t stack_size, void (*entry)())
{
    // Reserved, not committed: the pages arrive as the stack grows into them,
    // behind a guard page, as on a thread's own stack.
    return CreateFiberEx(64 * 1024, stack_size, FIBER_FLAG_FLOAT_SWITCH, FiberEntry, reinterpret_cast<void*>(entry));
}

void Delete(Handle co)
{
    if (co)
    {
        DeleteFiber(co);
    }
}

void Switch(Handle to)
{
    const FpEnv saved = SaveFp();
    SwitchToFiber(to);
    RestoreFp(saved);
}

#else

Handle Current()
{
    return co_active();
}

Handle Create(size_t stack_size, void (*entry)())
{
    if (stack_size > 0x7fffffffu)
    {
        stack_size = 0x7fffffffu;
    }
    // libco's entry takes nothing; the first switch hands it over. Only the
    // thread that creates a cothread switches to it first.
    cothread_t co = co_create(static_cast<unsigned>(stack_size), Entry);
    if (co)
    {
        t_entry = entry;
    }
    return co;
}

void Delete(Handle co)
{
    if (co)
    {
        co_delete(static_cast<cothread_t>(co));
    }
}

void Switch(Handle to)
{
    const FpEnv saved = SaveFp();
    co_switch(static_cast<cothread_t>(to));
    RestoreFp(saved);
}

#endif
}
}
