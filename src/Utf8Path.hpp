#pragma once

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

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

// Is there a file here? NEVER std::filesystem::is_regular_file(path) or
// is_directory(path) without an error_code: they throw when the path cannot be
// looked at (EACCES in a folder the app may not enter), nothing on the emulation
// thread catches it, and the whole app is gone. A Quest closed on a ROM adb had
// pushed into a folder the app could not read (2026-12-24).
enum class FileState
{
    Missing, // nothing there, or something that is not a file
    Present,
    Unreadable, // cannot be looked at: it may well be there, so never "missing"
};

inline FileState ClassifyFile(const std::filesystem::file_status& status, const std::error_code& ec)
{
    if (status.type() == std::filesystem::file_type::not_found)
    {
        return FileState::Missing;
    }
    // none: the look failed. unknown: it is there and its attributes are refused.
    if (status.type() == std::filesystem::file_type::none || status.type() == std::filesystem::file_type::unknown)
    {
        return ec || status.type() == std::filesystem::file_type::unknown ? FileState::Unreadable : FileState::Missing;
    }
    return status.type() == std::filesystem::file_type::regular ? FileState::Present : FileState::Missing;
}

// `why` gets the system's own words for an Unreadable.
inline FileState CheckFile(const std::filesystem::path& path, std::string* why = nullptr)
{
    std::error_code ec;
    const FileState state = ClassifyFile(std::filesystem::status(path, ec), ec);
    if (why && state == FileState::Unreadable)
    {
        *why = ec ? ec.message() : "its attributes are refused";
    }
    return state;
}

// CheckFile, and then an open: a file can be seen and still refused (0640 and
// somebody else's). A core that is only given the path would be blamed for it.
inline FileState CheckReadableFile(const std::filesystem::path& path, std::string* why = nullptr)
{
    const FileState state = CheckFile(path, why);
    if (state != FileState::Present || std::ifstream(path, std::ios::binary))
    {
        return state;
    }
    if (why)
    {
        *why = "it cannot be opened";
    }
    return FileState::Unreadable;
}

inline bool IsRegularFile(const std::filesystem::path& path)
{
    return CheckFile(path) == FileState::Present;
}

// For a SAVE: false only when there is none. One that cannot be read goes on to
// the open, which fails and says so, and is never reported as a fresh save.
inline bool MayHoldFile(const std::filesystem::path& path)
{
    return CheckFile(path) != FileState::Missing;
}

inline bool IsDirectory(const std::filesystem::path& path)
{
    std::error_code ec;
    return std::filesystem::is_directory(path, ec);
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
    {
        if (c == '/')
        {
            c = '\\';
        }
    }
#endif
    return path;
}
}
