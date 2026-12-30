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

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "Utf8Path.hpp"

using Xenu::PathFromUtf8;
using Xenu::PathToUtf8;

static int g_failures = 0;

static void Check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        ++g_failures;
    }
}

int main()
{
    // "LBP™ Vita® café 日本.zip"
    const std::string name = "LBP\xE2\x84\xA2 Vita\xC2\xAE caf\xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC.zip";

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
    {
        listed = listed || PathToUtf8(entry.path().filename()) == name;
    }
    Check(listed, "a directory listing gives the name back as the same UTF-8");

#ifdef _WIN32
    // The control: the old way, the UTF-8 bytes read in the ANSI code page, names
    // some other file. If this ever passes the test above proves nothing.
    Check(!std::filesystem::is_regular_file(std::filesystem::path(file_utf8), ec),
          "(control) the narrow conversion does not find it, which was the bug");
#endif

    // A path that cannot be LOOKED AT is not a missing one, and must never throw:
    // is_regular_file(path) did, on the emulation thread, and took the app with it.
    {
        using Xenu::ClassifyFile;
        using Xenu::FileState;
        using std::filesystem::file_status;
        using std::filesystem::file_type;
        const std::error_code none;
        const std::error_code denied = std::make_error_code(std::errc::permission_denied);
        const std::error_code absent = std::make_error_code(std::errc::no_such_file_or_directory);
        Check(ClassifyFile(file_status(file_type::regular), none) == FileState::Present, "a file is present");
        Check(ClassifyFile(file_status(file_type::not_found), absent) == FileState::Missing, "no file is missing");
        Check(ClassifyFile(file_status(file_type::not_found), none) == FileState::Missing,
              "no file, no error: missing");
        Check(ClassifyFile(file_status(file_type::directory), none) == FileState::Missing, "a folder is not a file");
        Check(ClassifyFile(file_status(file_type::none), denied) == FileState::Unreadable,
              "a refused look is unreadable");
        Check(ClassifyFile(file_status(file_type::unknown), none) == FileState::Unreadable,
              "refused attributes are unreadable");

        std::string why;
        Check(Xenu::CheckFile(PathFromUtf8(file_utf8), &why) == FileState::Present && why.empty(),
              "a real file is present");
        Check(Xenu::CheckReadableFile(PathFromUtf8(file_utf8)) == FileState::Present, "and can be read");
        Check(Xenu::CheckReadableFile(dir / "nothing.nes") == FileState::Missing, "no file is missing, not unreadable");
        Check(Xenu::CheckFile(dir / "nothing.nes") == FileState::Missing, "a name with no file is missing");
        Check(!Xenu::MayHoldFile(dir / "nothing.srm"), "a save that is not there is a fresh save");
        Check(Xenu::IsDirectory(dir) && !Xenu::IsRegularFile(dir), "a real folder is a folder");
    }
#ifndef _WIN32
    if (geteuid() == 0)
    {
        std::printf("  SKIP  the shut folder: root may enter any\n");
    }
    else
    {
        const std::filesystem::path shut = dir / "shut";
        std::filesystem::create_directories(shut, ec);
        std::ofstream(shut / "game.nes") << "rom";
        chmod(shut.c_str(), 0);
        bool threw = false;
        try
        {
            (void)std::filesystem::is_regular_file(shut / "game.nes");
        }
        catch (const std::filesystem::filesystem_error&)
        {
            threw = true;
        }
        Check(threw, "(control) the plain call throws on a file in a shut folder, which was the crash");
        std::string why;
        Check(Xenu::CheckFile(shut / "game.nes", &why) == Xenu::FileState::Unreadable && !why.empty(),
              "a file in a shut folder is unreadable, with a reason");
        Check(Xenu::MayHoldFile(shut / "game.srm"), "a save in a shut folder is never taken for a fresh one");
        Check(!Xenu::IsRegularFile(shut / "game.nes") && !Xenu::IsDirectory(shut / "sub"), "and nothing throws");
        chmod(shut.c_str(), 0700);

        // Seen but not openable: the plain look says it is there.
        chmod((shut / "game.nes").c_str(), 0);
        why.clear();
        Check(Xenu::CheckFile(shut / "game.nes") == Xenu::FileState::Present,
              "(control) a file that is only refused can be seen");
        Check(Xenu::CheckReadableFile(shut / "game.nes", &why) == Xenu::FileState::Unreadable && !why.empty(),
              "a file that cannot be opened is unreadable, with a reason");
    }
#endif

    std::filesystem::remove_all(dir, ec);
    std::printf("%s\n", g_failures == 0 ? "ALL PASS" : "FAILED");
    return g_failures == 0 ? 0 : 1;
}
