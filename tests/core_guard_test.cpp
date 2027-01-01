// What CoreGuard catches and what it says of it, with the compiler's own exceptions. A core of another C++ runtime is
// throwing_core.cpp, run by RetroXR/DevTools/cores/core_failure_probe.
#include "CoThread.hpp"
#include "CoreGuard.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace
{
int failures = 0;

void Expect(const char* name, void (*fn)(void*), bool returns, const char* says)
{
    char why[64];
    int ran = 0;
    const bool returned = Xenu::GuardedCall(fn, &ran, why, sizeof(why));
    const bool ok = ran == 1 && returned == returns && std::strstr(why, says) != nullptr && (*says || !why[0]);
    std::printf("%s %s: returned %d, \"%s\"\n", ok ? "ok  " : "FAIL", name, returned, why);
    failures += ok ? 0 : 1;
}

void Ran(void* arg)
{
    ++*static_cast<int*>(arg);
}

struct Padding
{
    virtual ~Padding() = default;
    long long words[3] = {1, 2, 3};
};
class EmuException : public std::exception
{
};
class EmuFatal : public EmuException
{
  public:
    const char* what() const noexcept override { return "SEGA 3D: Max polygon limit exceeded"; }
};
/// std::exception is not where the object begins.
class SecondBase : public Padding, public std::runtime_error
{
  public:
    SecondBase() : std::runtime_error("second base") {}
};
struct NotAnException
{
    int code = 7;
};

/// A machine on a cable: its frame runs on a stack of its own, switched away from in the middle and back.
Xenu::Co::Handle main_stack;
Xenu::Co::Handle core_stack;
bool co_returned = true;
char co_why[64];

void CoreStack()
{
    co_returned = Xenu::GuardedCall(
        [](void*)
        {
            std::string held(100, 'h');
            Xenu::Co::Switch(main_stack);
            throw std::runtime_error("on a stack of its own " + held.substr(0, 1));
        },
        nullptr, co_why, sizeof(co_why));
    Xenu::Co::Switch(main_stack);
}
}

int main()
{
    Expect("nothing thrown", Ran, true, "");
    Expect(
        "runtime_error",
        [](void* a)
        {
            Ran(a);
            throw std::runtime_error("plain");
        },
        false, "plain");
    Expect(
        "MAME's shape",
        [](void* a)
        {
            Ran(a);
            throw EmuFatal();
        },
        false, "SEGA 3D: Max polygon limit exceeded");
    Expect(
        "two bases",
        [](void* a)
        {
            Ran(a);
            throw SecondBase();
        },
        false, "second base");
    Expect(
        "not a std::exception",
        [](void* a)
        {
            Ran(a);
            throw NotAnException();
        },
        false, "an exception");
    Expect(
        "an int",
        [](void* a)
        {
            Ran(a);
            throw 3;
        },
        false, "an exception");
    Expect(
        "longer than the buffer",
        [](void* a)
        {
            Ran(a);
            throw std::runtime_error(std::string(500, 'x'));
        },
        false, "xxxxxxxx");
    Expect("after all of them", Ran, true, "");

    main_stack = Xenu::Co::Current();
    core_stack = Xenu::Co::Create(256 * 1024, CoreStack);
    Xenu::Co::Switch(core_stack);
    // Another machine fails on this stack while that one is held in the middle of its frame.
    Expect(
        "with another held",
        [](void* a)
        {
            Ran(a);
            throw EmuFatal();
        },
        false, "SEGA 3D");
    Xenu::Co::Switch(core_stack);
    Xenu::Co::Delete(core_stack);
    const bool on_co = !co_returned && std::strcmp(co_why, "on a stack of its own h") == 0;
    std::printf("%s co-scheduled: returned %d, \"%s\"\n", on_co ? "ok  " : "FAIL", co_returned, co_why);
    failures += on_co ? 0 : 1;
    std::printf("%d failure(s)\n", failures);
    return failures ? 1 : 0;
}
