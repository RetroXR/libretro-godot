#pragma once
#include "Utf8Path.hpp"

// SaveRegionSet -- save media that each have a file of their own, found by the
// core's memory id.
//
// libretro.h has one save id, RETRO_MEMORY_SAVE_RAM, so a core whose machine
// holds several save media at once either packs them into that one block or
// answers ids of its own past RETRO_MEMORY_MASK. RetroXR's N64 forks do the
// second (N64SaveRegions.hpp): the cartridge's EEPROM / SRAM / FlashRAM, each
// Controller Pak and the 64DD disk alone. A region binds one of those ids to
// one file, so each physical thing keeps its own save whichever core runs it.
//
// A core that does not answer the id (a buildbot build) can still be served:
// the region names where the same bytes sit inside SAVE_RAM (`fallback_offset`,
// `fallback_length`), which for the N64 is the same place in every core.
//
// A region's memory may not exist yet when content loads: a 64DD disk is
// mounted inside the first retro_run. Such a region waits, and LoadLate binds
// it the frame its memory appears.
//
// Emulation-thread only, and Godot-free so tests/save_regions_test.cpp can
// drive it with a fake core. Wrapper stages bindings from the main thread and
// hands them over at the top of a frame.

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

struct SaveRegionBinding
{
    unsigned id = 0;
    /// The file the region is read from and written to. Empty: never written
    /// (a netplay client, which only receives the host's bytes).
    std::string path;
    /// Where the same bytes sit inside RETRO_MEMORY_SAVE_RAM when the core does
    /// not answer `id`; negative for none.
    int64_t fallback_offset = -1;
    size_t fallback_length = 0;
    /// Netplay: bytes applied at the next load instead of the file.
    std::vector<uint8_t> data;
    bool has_data = false;
};

class SaveRegionSet
{
  public:
    using MemoryData = std::function<void*(unsigned)>;
    using MemorySize = std::function<size_t(unsigned)>;
    /// level: 0 info, 1 warning, 2 error.
    using LogFn = std::function<void(int, const std::string&)>;
    /// A file reached disk, complete: (path, bytes, final flush).
    using FlushedFn = std::function<void(const std::string&, size_t, bool)>;

    static constexpr unsigned SAVE_RAM_ID = 0; // RETRO_MEMORY_SAVE_RAM
    /// A region this big, with its file already whole, is updated chunk by chunk.
    static constexpr size_t PARTIAL_MIN = 1u << 20;
    static constexpr size_t PARTIAL_CHUNK = 64u << 10;

    void SetCore(MemoryData data, MemorySize size)
    {
        m_data = std::move(data);
        m_size = std::move(size);
    }
    void SetLog(LogFn log) { m_log = std::move(log); }
    void SetFlushed(FlushedFn flushed) { m_flushed = std::move(flushed); }

    /// Adopt a binding. An id already bound to something else has that flushed
    /// for the last time first, so a pak pulled mid-game keeps what was on it.
    /// `running`: content is loaded, so the new file is read in now.
    void Bind(const SaveRegionBinding& binding, bool running)
    {
        Region* r = Find(binding.id);
        if (r)
        {
            if (r->b.path == binding.path && r->b.fallback_offset == binding.fallback_offset &&
                r->b.fallback_length == binding.fallback_length)
            {
                return;
            }
            Flush(*r, true);
            r->b.path = binding.path;
            r->b.fallback_offset = binding.fallback_offset;
            r->b.fallback_length = binding.fallback_length;
            r->loaded = false;
            r->shadow.clear();
        }
        else
        {
            m_regions.push_back(Region{});
            r = &m_regions.back();
            r->b = binding;
            r->b.data.clear();
            r->b.has_data = false;
        }
        Note(0, Name(*r) + ": bound " + (binding.path.empty() ? std::string("<no file>") : binding.path));
        if (running)
        {
            Load(*r);
        }
    }

    /// Netplay: the bytes this region starts from at the next load.
    void SetData(unsigned id, const std::vector<uint8_t>& bytes)
    {
        Region* r = Find(id);
        if (!r)
        {
            m_regions.push_back(Region{});
            r = &m_regions.back();
            r->b.id = id;
        }
        r->b.data = bytes;
        r->b.has_data = true;
    }

    void Unbind(unsigned id)
    {
        for (size_t i = 0; i < m_regions.size(); ++i)
        {
            if (m_regions[i].b.id != id)
            {
                continue;
            }
            Flush(m_regions[i], true);
            Note(0, Name(m_regions[i]) + ": unbound");
            m_regions.erase(m_regions.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }

    void Clear()
    {
        for (Region& r : m_regions)
        {
            Flush(r, true);
        }
        if (!m_regions.empty())
        {
            Note(0, "SAVE REGIONS: cleared " + std::to_string(m_regions.size()));
        }
        m_regions.clear();
    }

    /// Content has just loaded: fill every region whose memory exists.
    void LoadAll()
    {
        for (Region& r : m_regions)
        {
            Load(r);
        }
    }

    /// Each frame: bind a region whose memory has appeared since the load. One
    /// size query per waiting region; nothing at all once every region is in.
    void LoadLate()
    {
        for (Region& r : m_regions)
        {
            if (!r.loaded && Wanted(r))
            {
                Load(r, true);
            }
        }
    }

    /// Write every region that changed since it was read or last written.
    void FlushAll(bool final_flush)
    {
        for (Region& r : m_regions)
        {
            Flush(r, final_flush);
        }
    }

    /// Content has stopped: the next load reads every file again. Injected bytes
    /// were for that one run.
    void Unload()
    {
        for (Region& r : m_regions)
        {
            r.loaded = false;
            r.waiting_logged = false;
            r.shadow.clear();
            r.b.data.clear();
            r.b.has_data = false;
        }
    }

    /// Whether the frontend keeps this id's bytes (a file or injected bytes).
    bool Owns(unsigned id) const
    {
        for (const Region& r : m_regions)
        {
            if (r.b.id == id)
            {
                return Wanted(r);
            }
        }
        return false;
    }

    bool IsLoaded(unsigned id) const
    {
        for (const Region& r : m_regions)
        {
            if (r.b.id == id)
            {
                return r.loaded;
            }
        }
        return false;
    }

    size_t Count() const { return m_regions.size(); }

  private:
    struct Region
    {
        SaveRegionBinding b;
        std::vector<uint8_t> shadow;
        bool loaded = false;
        bool via_fallback = false;
        bool waiting_logged = false;
    };

    Region* Find(unsigned id)
    {
        for (Region& r : m_regions)
        {
            if (r.b.id == id)
            {
                return &r;
            }
        }
        return nullptr;
    }

    static bool Wanted(const Region& r) { return !r.b.path.empty() || r.b.has_data; }

    static std::string Name(const Region& r)
    {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "SAVE REGION 0x%x", r.b.id);
        return buf;
    }

    void Note(int level, const std::string& line) const
    {
        if (m_log)
        {
            m_log(level, line);
        }
    }

    /// The live bytes behind a region, or nullptr while there are none.
    uint8_t* Window(Region& r, size_t& len)
    {
        len = 0;
        if (!m_data || !m_size)
        {
            return nullptr;
        }
        void* save_ram = m_data(SAVE_RAM_ID);
        size_t save_ram_size = m_size(SAVE_RAM_ID);

        void* own = m_data(r.b.id);
        size_t own_size = m_size(r.b.id);
        // A core that reads only `type & RETRO_MEMORY_MASK` answers an id it has
        // never heard of with its whole SAVE_RAM block. That is not an answer:
        // writing it would put the cartridge, four paks and more in an .eep.
        bool masked = own != nullptr && own == save_ram && own_size == save_ram_size;
        if (own != nullptr && own_size > 0 && !masked)
        {
            r.via_fallback = false;
            len = own_size;
            return static_cast<uint8_t*>(own);
        }

        if (r.b.fallback_offset < 0 || r.b.fallback_length == 0 || save_ram == nullptr)
        {
            return nullptr;
        }
        size_t off = static_cast<size_t>(r.b.fallback_offset);
        if (off + r.b.fallback_length > save_ram_size)
        {
            // Said out loud: a slip here does not error, it writes a perfectly
            // valid image over the region next door, invisible from the game.
            Note(2, Name(r) + ": fallback " + std::to_string(off) + "+" + std::to_string(r.b.fallback_length) +
                        " does not fit in SAVE_RAM (" + std::to_string(save_ram_size) + ")");
            return nullptr;
        }
        r.via_fallback = true;
        len = r.b.fallback_length;
        return static_cast<uint8_t*>(save_ram) + off;
    }

    void Load(Region& r, bool late = false)
    {
        if (!Wanted(r))
        {
            return;
        }
        size_t len = 0;
        uint8_t* window = Window(r, len);
        if (window == nullptr)
        {
            if (!r.waiting_logged)
            {
                Note(0, Name(r) + ": no memory behind it yet; waiting for the core");
                r.waiting_logged = true;
            }
            return;
        }
        const char* how = r.via_fallback ? " (SAVE_RAM slice)" : " (core id)";

        if (r.b.has_data)
        {
            size_t n = r.b.data.size() < len ? r.b.data.size() : len;
            std::memcpy(window, r.b.data.data(), n);
            Note(0, Name(r) + ": applied " + std::to_string(n) + " injected bytes" + how);
        }
        else if (Xenu::MayHoldFile(Xenu::PathFromUtf8(r.b.path)))
        {
            std::ifstream file(Xenu::PathFromUtf8(r.b.path), std::ios::binary | std::ios::ate);
            std::vector<uint8_t> bytes;
            if (file)
            {
                bytes.resize(static_cast<size_t>(file.tellg()));
                file.seekg(0, std::ios::beg);
                file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
                if (!file)
                {
                    Note(2, Name(r) + ": short read from " + r.b.path);
                    bytes.clear();
                }
            }
            else
            {
                Note(2, Name(r) + ": cannot open " + r.b.path + " for reading");
            }
            if (!bytes.empty())
            {
                size_t n = bytes.size() < len ? bytes.size() : len;
                std::memcpy(window, bytes.data(), n);
                Note(0, Name(r) + ": loaded " + std::to_string(n) + " bytes from " + r.b.path + how +
                            (late ? ", once its memory appeared" : ""));
                if (bytes.size() != len)
                {
                    Note(1, Name(r) + ": " + r.b.path + " is " + std::to_string(bytes.size()) +
                                " bytes but the region is " + std::to_string(len));
                }
            }
        }
        else
        {
            // Nothing written yet. The core's own blank stays, and nothing is
            // written until the game changes it: a cartridge uses one of EEPROM,
            // SRAM and FlashRAM, and the other two never get a file.
            Note(0, Name(r) + ": no file yet at " + r.b.path + " (" + std::to_string(len) + " byte region" + how + ")");
        }
        r.shadow.assign(window, window + len);
        r.loaded = true;
    }

    void Flush(Region& r, bool final_flush)
    {
        if (!r.loaded || r.b.path.empty())
        {
            return;
        }
        size_t len = 0;
        uint8_t* window = Window(r, len);
        if (window == nullptr)
        {
            return;
        }
        if (r.shadow.size() == len && std::memcmp(r.shadow.data(), window, len) == 0)
        {
            if (final_flush)
            {
                Note(0, Name(r) + ": unchanged, " + r.b.path + " left as is");
            }
            return;
        }

        auto t0 = std::chrono::steady_clock::now();
        std::error_code ec;
        std::filesystem::path target = Xenu::PathFromUtf8(r.b.path);

        // A large region whose file is already whole on disk gets only the
        // chunks that changed rewritten, in place: a 64DD disk is ~70 MB and a
        // game writes a few blocks of it, and rewriting all of it on the
        // emulation thread every ten seconds is a stall a Quest can see. This
        // is what mupen64plus's own .disk_save does (a write per changed range).
        if (len >= PARTIAL_MIN && r.shadow.size() == len && std::filesystem::is_regular_file(target, ec) &&
            std::filesystem::file_size(target, ec) == len)
        {
            std::fstream file(target, std::ios::binary | std::ios::in | std::ios::out);
            if (file)
            {
                size_t chunks = 0;
                bool ok = true;
                for (size_t at = 0; at < len && ok; at += PARTIAL_CHUNK)
                {
                    size_t n = (len - at) < PARTIAL_CHUNK ? (len - at) : PARTIAL_CHUNK;
                    if (std::memcmp(r.shadow.data() + at, window + at, n) == 0)
                    {
                        continue;
                    }
                    file.seekp(static_cast<std::streamoff>(at));
                    file.write(reinterpret_cast<const char*>(window + at), static_cast<std::streamsize>(n));
                    ok = static_cast<bool>(file);
                    if (ok)
                    {
                        std::memcpy(r.shadow.data() + at, window + at, n);
                        ++chunks;
                    }
                }
                file.close();
                if (ok && file)
                {
                    double ms =
                        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
                    char took[32];
                    std::snprintf(took, sizeof(took), "%.1f", ms);
                    Note(0, Name(r) + ": rewrote " + std::to_string(chunks) + " changed chunk(s) of " + r.b.path +
                                " in " + took + " ms" + (final_flush ? " (final)" : ""));
                    if (m_flushed)
                    {
                        m_flushed(r.b.path, len, final_flush);
                    }
                    return;
                }
                // What reached disk is in the shadow; the rest is still dirty and
                // the whole-file write below tries again now.
                Note(1, Name(r) + ": in-place write to " + r.b.path + " failed; rewriting it whole");
            }
        }

        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec)
        {
            Note(1, Name(r) + ": cannot create directory for " + r.b.path + " - " + ec.message());
        }
        // Written beside it, then moved over it: a 70 MB disk image cut short by
        // a crash must not replace the last complete one.
        std::filesystem::path temp = target;
        temp += ".tmp";
        {
            std::ofstream file(temp, std::ios::binary | std::ios::trunc);
            if (!file)
            {
                Note(2, Name(r) + ": cannot write " + Xenu::PathToUtf8(temp));
                return;
            }
            file.write(reinterpret_cast<const char*>(window), static_cast<std::streamsize>(len));
            file.close();
            if (!file)
            {
                // The shadow is deliberately NOT updated: the next check sees
                // the same dirty bytes and tries again.
                Note(2, Name(r) + ": short write to " + Xenu::PathToUtf8(temp) + "; will retry on the next flush");
                return;
            }
        }
        std::filesystem::rename(temp, target, ec);
        if (ec)
        {
            Note(2, Name(r) + ": cannot replace " + r.b.path + " - " + ec.message() + "; will retry on the next flush");
            return;
        }
        r.shadow.assign(window, window + len);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        char took[32];
        std::snprintf(took, sizeof(took), "%.1f", ms);
        Note(0, Name(r) + ": flushed " + std::to_string(len) + " bytes to " + r.b.path + " in " + took + " ms" +
                    (final_flush ? " (final)" : ""));
        if (m_flushed)
        {
            m_flushed(r.b.path, len, final_flush);
        }
    }

    MemoryData m_data;
    MemorySize m_size;
    LogFn m_log;
    FlushedFn m_flushed;
    std::vector<Region> m_regions;
};
