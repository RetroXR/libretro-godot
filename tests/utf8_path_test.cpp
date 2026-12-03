// Standalone harness for Utf8Path.hpp. Build and run with tests/run_tests.py.
//
// Every path the extension handles is UTF-8 (Godot's String::utf8(), libretro's
// paths), while std::filesystem reads a std::string in the NATIVE narrow encoding:
// UTF-8 on Linux and Android, the ANSI code page on Windows. A game named
// "LittleBigPlanet(TM) PlayStation(R)Vita" was refused there as missing. The names
// below are written as UTF-8 bytes so this file's own encoding cannot matter.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "Utf8Path.hpp"

using Xenu::PathFromUtf8;
using Xenu::PathToUtf8;

static int g_failures = 0;

static void Check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

int main()
{
    // "LBP™ Vita® café 日本.zip"
    const std::string name =
        "LBP\xE2\x84\xA2 Vita\xC2\xAE caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC.zip";

    Check(PathToUtf8(PathFromUtf8(name)) == name, "a UTF-8 name comes back as the same bytes");
    Check(PathToUtf8(PathFromUtf8("plain/ascii.bin")) == "plain/ascii.bin", "an ASCII path is unchanged");

    const std::filesystem::path dir = std::filesystem::temp_directory_path() / "retroxr_utf8_path_test";
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    const std::string dir_utf8 = PathToUtf8(dir);
    const std::string file_utf8 = dir_utf8 + "/" + name;

    {
        std::ofstream out(PathFromUtf8(file_utf8), std::ios::binary);
        out << "vita";
    }
    Check(std::filesystem::is_regular_file(PathFromUtf8(file_utf8)), "a file made under that name is found by it");
    {
        std::ifstream in(PathFromUtf8(file_utf8), std::ios::binary);
        std::string body;
        in >> body;
        Check(body == "vita", "and opened by it");
    }

    bool listed = false;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
        listed = listed || PathToUtf8(entry.path().filename()) == name;
    Check(listed, "a directory listing gives the name back as the same UTF-8");

#ifdef _WIN32
    // The control: the old way, the UTF-8 bytes read in the ANSI code page, names
    // some other file. If this ever passes the test above proves nothing.
    Check(!std::filesystem::is_regular_file(std::filesystem::path(file_utf8), ec),
        "(control) the narrow conversion does not find it, which was the bug");
#endif

    std::filesystem::remove_all(dir, ec);
    std::printf("%s\n", g_failures == 0 ? "ALL PASS" : "FAILED");
    return g_failures == 0 ? 0 : 1;
}
