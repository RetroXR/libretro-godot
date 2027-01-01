// The one source file built with C++ exceptions (Temp/SConscript), which Windows and macOS need here. Keep it to the C
// library and <exception>: an inline function of the standard library compiled here as well as elsewhere would exist in
// two versions.
#include "CoreGuard.hpp"

#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unwind.h>
#endif

#if defined(__ELF__) && (defined(__x86_64__) || defined(__aarch64__))
#define XENU_OWN_GUARD_FRAME 1
#endif

namespace Xenu
{
namespace
{
void Say(char* why, size_t size, const char* text)
{
    if (why && size > 0)
    {
        std::snprintf(why, size, "%s", text ? text : "");
    }
}

// ── What a GCC or Clang core threw ──────────────────────────────────────────
//
// `catch (const std::exception&)` does not see it: the core carries a C++ runtime of its own, whose type_info for
// std::exception is another object than ours, and libc++ compares the two by address. On Windows the exception is
// not even the compiler's own kind. So the Itanium C++ ABI's own layouts are read, which both runtimes share: the
// type's name and bases, and what() by its place in the vtable.

const char* TypeName(const void* type)
{
    return static_cast<const char* const*>(type)[1];
}

/// Where std::exception is inside an object of this type, or null when the type is not one.
const void* FindStdException(const void* type, const void* object, int depth = 0)
{
    if (!type || !object || depth > 16)
    {
        return nullptr;
    }
    const char* name = TypeName(type);
    if (name && std::strcmp(name, "St9exception") == 0)
    {
        return object;
    }
    // Which kind of type_info this is, from that object's own type.
    const void* const* vtable = *static_cast<const void* const* const*>(type);
    const char* kind = TypeName(vtable[-1]);
    if (!kind)
    {
        return nullptr;
    }
    if (std::strstr(kind, "__si_class_type_info"))
    {
        return FindStdException(static_cast<const void* const*>(type)[2], object, depth + 1);
    }
    if (std::strstr(kind, "__vmi_class_type_info"))
    {
        struct Base
        {
            const void* type;
            intptr_t offset_flags;
        };
        const char* after_name = static_cast<const char*>(type) + 2 * sizeof(void*);
        uint32_t count = 0;
        std::memcpy(&count, after_name + sizeof(uint32_t), sizeof(count));
        const Base* bases = reinterpret_cast<const Base*>(after_name + 2 * sizeof(uint32_t));
        for (uint32_t i = 0; i < count && i < 16; ++i)
        {
            if (bases[i].offset_flags & 1)
            {
                continue; // a virtual base's place is in the object's vtable
            }
            const char* base = static_cast<const char*>(object) + (bases[i].offset_flags >> 8);
            if (const void* found = FindStdException(bases[i].type, base, depth + 1))
            {
                return found;
            }
        }
    }
    return nullptr;
}

/// `header` is the _Unwind_Exception, `object` what was thrown, which follows it.
void DescribeItanium(const void* header, const void* object, char* why, size_t size)
{
    uint64_t runtime = 0;
    std::memcpy(&runtime, header, sizeof(runtime));
    constexpr uint64_t GNU = 0x474E5543432B2B00ull;  // "GNUCC++\0"
    constexpr uint64_t CLNG = 0x434C4E47432B2B00ull; // "CLNGC++\0"
    if (sizeof(void*) != 8 || (runtime != GNU && runtime != CLNG))
    {
        Say(why, size, "an exception of a kind RetroXR cannot read");
        return;
    }
    // __cxa_exception ends with the header; its exceptionType is 80 bytes before it in both runtimes.
    const void* type = nullptr;
    std::memcpy(&type, static_cast<const char*>(header) - 80, sizeof(type));
    if (const void* exception = FindStdException(type, object))
    {
        using What = const char* (*)(const void*);
        // Two destructors, then what().
        const What what = (*static_cast<const What* const*>(exception))[2];
        Say(why, size, what(exception));
        return;
    }
    char text[256];
    const char* name = type ? TypeName(type) : nullptr;
    // GCC marks a type local to one file with a star before its name.
    std::snprintf(text, sizeof(text), "an exception of type %s", name ? name + (*name == '*') : "unknown");
    Say(why, size, text);
}

#ifdef _WIN32

/// A core built with this compiler. An exception of any other kind passes through (/EHsc).
bool CallCatchingCpp(void (*fn)(void*), void* arg, char* why, size_t why_size)
{
    try
    {
        fn(arg);
        return true;
    }
    catch (const std::exception& e)
    {
        Say(why, why_size, e.what());
    }
    catch (...)
    {
        Say(why, why_size, "an exception that says nothing");
    }
    return false;
}

/// A core built with MinGW, as nearly all of the buildbot's are: GCC's own exception code, with the exception in the
/// first parameter. Everything else, a bad memory access above all, goes on to whoever wants it.
///
/// It leaves from here, straight back to GuardedCall, with the core's frames as they stand. An __except block would
/// have Windows unwind them first, and GCC's runtime cannot be unwound by anyone else: after the first destructor it
/// goes on to the handler it noted when it threw, which is none of its own, and the process ends there.
int LeaveOnGcc(const EXCEPTION_POINTERS* info, char* why, size_t why_size, jmp_buf& back)
{
    constexpr DWORD GCC_THROW = 0x20474343; // STATUS_USER_DEFINED | "GCC"
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode != GCC_THROW || record->NumberParameters < 1)
    {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // _Unwind_Exception on Win64: the class, the cleanup, six private words.
    const char* header = reinterpret_cast<const char*>(record->ExceptionInformation[0]);
    DescribeItanium(header, header + 64, why, why_size);
    longjmp(back, 1);
}

#elif defined(XENU_OWN_GUARD_FRAME)

struct Guard
{
    jmp_buf back;
    char* why;
    size_t why_size;
};

#endif
}

#ifdef XENU_OWN_GUARD_FRAME

// A `catch` here would be run by the core's unwinder with our runtime's support functions, and the two copies do not
// share their state: where either library has libgcc linked into it the process aborts in _Unwind_SetGR. So the
// frame under a core is one of our own making, whose personality (what an unwinder asks at each frame it passes)
// leaves at the first question. The unwinder is only looking for a handler then: nothing has been unwound, and the
// core's frames stay as they stand.
//
// It is called as (fn, arg, guard), and keeps the guard at the bottom of its frame: what _Unwind_GetCFA gives for a
// frame, in libgcc and in libunwind, is its stack pointer as it made the call.
extern "C" __attribute__((visibility("hidden"))) void xenu_guard_frame(void (*fn)(void*), void* arg, void* guard);

extern "C" __attribute__((used, visibility("hidden"))) _Unwind_Reason_Code
xenu_guard_personality(int, _Unwind_Action actions, uint64_t, _Unwind_Exception* header, _Unwind_Context* context)
{
    if (!(actions & _UA_SEARCH_PHASE))
    {
        return _URC_CONTINUE_UNWIND; // a thread being cancelled, which nobody catches
    }
    Guard* guard = *reinterpret_cast<Guard**>(_Unwind_GetCFA(context));
    DescribeItanium(header, reinterpret_cast<const char*>(header) + sizeof(_Unwind_Exception), guard->why,
                    guard->why_size);
    _longjmp(guard->back, 1);
}

// clang-format off
asm(R"(
    .pushsection .text
    .p2align 4
    .globl xenu_guard_frame
    .hidden xenu_guard_frame
    .type xenu_guard_frame, %function
xenu_guard_frame:
    .cfi_startproc
    .cfi_personality 0x9b, DW.ref.xenu_guard_personality
)"
#ifdef __x86_64__
R"(
    pushq %rdx
    .cfi_def_cfa_offset 16
    movq %rdi, %rax
    movq %rsi, %rdi
    call *%rax
    addq $8, %rsp
    .cfi_def_cfa_offset 8
    ret
)"
#else
R"(
    sub sp, sp, #32
    .cfi_def_cfa_offset 32
    str x2, [sp]
    stp x29, x30, [sp, #16]
    .cfi_offset 29, -16
    .cfi_offset 30, -8
    add x29, sp, #16
    mov x8, x0
    mov x0, x1
    blr x8
    ldp x29, x30, [sp, #16]
    add sp, sp, #32
    .cfi_def_cfa_offset 0
    .cfi_restore 29
    .cfi_restore 30
    ret
)"
#endif
R"(
    .cfi_endproc
    .size xenu_guard_frame, . - xenu_guard_frame
    .popsection
    .hidden DW.ref.xenu_guard_personality
    .weak DW.ref.xenu_guard_personality
    .pushsection .data.rel.local.DW.ref.xenu_guard_personality, "awG", %progbits, DW.ref.xenu_guard_personality, comdat
    .p2align 3
    .type DW.ref.xenu_guard_personality, %object
    .size DW.ref.xenu_guard_personality, 8
DW.ref.xenu_guard_personality:
    .quad xenu_guard_personality
    .popsection
)");
// clang-format on

#endif

bool GuardedCall(void (*fn)(void*), void* arg, char* why, size_t why_size)
{
    Say(why, why_size, "");
#ifdef _WIN32
#pragma warning(suppress: 4611) // no object of ours lives in the frames that are left behind
    jmp_buf back;
    if (setjmp(back) != 0)
    {
        return false;
    }
    // With no frame, longjmp puts the registers back and unwinds nothing.
    reinterpret_cast<_JUMP_BUFFER*>(&back)->Frame = 0;
    __try
    {
        return CallCatchingCpp(fn, arg, why, why_size);
    }
    __except (LeaveOnGcc(GetExceptionInformation(), why, why_size, back))
    {
        return false;
    }
#elif defined(XENU_OWN_GUARD_FRAME)
    Guard guard;
    guard.why = why;
    guard.why_size = why_size;
    if (_setjmp(guard.back) != 0)
    {
        return false;
    }
    xenu_guard_frame(fn, arg, &guard);
    return true;
#else
    // macOS: every library uses the system's one unwinder and C++ runtime.
    try
    {
        fn(arg);
        return true;
    }
    catch (const std::exception& e)
    {
        Say(why, why_size, e.what());
    }
    catch (...)
    {
        Say(why, why_size, "an exception that says nothing");
    }
    return false;
#endif
}
}
