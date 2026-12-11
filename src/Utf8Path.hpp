#pragma once

#include <filesystem>
#include <string>

namespace Xenu
{
// Every path this extension handles is UTF-8: Godot hands them over as
// String::utf8(), and libretro gives and takes UTF-8 paths. std::filesystem::path
// built from a std::string, and path::string(), use the NATIVE narrow encoding,
// which on Linux, Android and macOS is UTF-8 and on Windows is the ANSI code page.
// So on Windows a path with a character outside that code page (a trademark sign,
// an accent the locale lacks, a Japanese title, a user folder with any of these)
// named a different file: "LittleBigPlanet™ PlayStation®Vita.zip" was refused as
// "The game file is missing." while it lay right there. Every string-to-path and
// path-to-string crossing goes through these two instead.

inline std::filesystem::path PathFromUtf8(const std::string& utf8)
{
    // u8path is deprecated from C++20, where char8_t says the same thing; the
    // Godot-free tests build as C++17 and the extension newer.
#if defined(__cpp_lib_char8_t)
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
#else
    return std::filesystem::u8path(utf8);
#endif
}

inline std::string PathToUtf8(const std::filesystem::path& path)
{
#if defined(__cpp_lib_char8_t)
    const std::u8string u8 = path.u8string();
    return std::string(u8.begin(), u8.end());
#else
    return path.u8string();
#endif
}

// The content path as a core is given it: native separators, backslashes on
// Windows, which is what RetroArch passes and what cores are written against.
// FBNeo splits the directory on its own PATH_DEFAULT_SLASH_C ('\\' there), so
// "C:/roms/kof98.zip" made it look for ".\\kof98.zip" and refuse every set. The
// frontend's own copy keeps the form it was given.
inline std::string NativeContentPath(std::string path)
{
#ifdef _WIN32
    for (char& c : path)
        if (c == '/')
            c = '\\';
#endif
    return path;
}
}
