// Standalone harness for SaveRegionSet: save media with a file each, found by
// the core's memory id. Build and run with tests/run_tests.py.
//
// Header-only: Wrapper drives it from the emulation thread, but every decision
// is in SaveRegions.hpp -- which memory a region reads (the core's id, else a
// slice of SAVE_RAM, else wait), what it writes and when. A fake core stands in:
// its ids can be answered, missing, masked to SAVE_RAM, or appear late, as a 64DD
// disk does on the first retro_run.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "SaveRegions.hpp"

static int g_failures = 0;

static void Check(bool ok, const char* what)
{
    std::printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
    {
        ++g_failures;
    }
}

namespace fs = std::filesystem;

static const unsigned EEPROM = (0x40 << 8);
static const unsigned SRAM = (0x41 << 8);
static const unsigned DISK = (0x48 << 8);

struct FakeCore
{
    std::vector<uint8_t> save_ram;
    std::map<unsigned, std::vector<uint8_t>> ids;
    /// A core reading only `type & 0xff`: every id with a low byte of 0 is SAVE_RAM.
    bool masks = false;

    void* Data(unsigned id)
    {
        if (id == 0 || (masks && (id & 0xff) == 0))
        {
            return save_ram.empty() ? nullptr : save_ram.data();
        }
        auto it = ids.find(id);
        return it == ids.end() || it->second.empty() ? nullptr : it->second.data();
    }
    size_t Size(unsigned id)
    {
        if (id == 0 || (masks && (id & 0xff) == 0))
        {
            return save_ram.size();
        }
        auto it = ids.find(id);
        return it == ids.end() ? 0 : it->second.size();
    }
};

struct Rig
{
    FakeCore core;
    SaveRegionSet set;
    std::vector<std::string> flushed;
    std::vector<std::string> lines;
    int errors = 0;

    Rig()
    {
        set.SetCore([this](unsigned id) { return core.Data(id); }, [this](unsigned id) { return core.Size(id); });
        set.SetLog(
            [this](int level, const std::string& line)
            {
                if (level >= 2)
                {
                    ++errors;
                }
                lines.push_back(line);
            });
        set.SetFlushed([this](const std::string& path, size_t, bool) { flushed.push_back(path); });
    }
};

static fs::path g_dir;

static std::string PathOf(const char* name)
{
    return (g_dir / name).string();
}

static void WriteFile(const std::string& path, const std::vector<uint8_t>& bytes)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

static std::vector<uint8_t> ReadFile(const std::string& path)
{
    std::ifstream f(path, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

static SaveRegionBinding Binding(unsigned id, const std::string& path, int64_t off = -1, size_t len = 0)
{
    SaveRegionBinding b;
    b.id = id;
    b.path = path;
    b.fallback_offset = off;
    b.fallback_length = len;
    return b;
}

static void TestCoreIdIsRead()
{
    std::printf("core id: the file goes into the core's own region\n");
    Rig rig;
    rig.core.save_ram.assign(64, 0);
    rig.core.ids[EEPROM].assign(8, 0xFF);
    std::string eep = PathOf("id.eep");
    WriteFile(eep, {1, 2, 3, 4, 5, 6, 7, 8});
    rig.set.Bind(Binding(EEPROM, eep, 0, 8), false);
    rig.set.LoadAll();
    Check(rig.core.ids[EEPROM][0] == 1 && rig.core.ids[EEPROM][7] == 8, "EEPROM filled from its file");
    Check(rig.core.save_ram[0] == 0, "SAVE_RAM's slice untouched while the core answers the id");

    rig.set.FlushAll(false);
    Check(rig.flushed.empty(), "nothing written while unchanged");
    rig.core.ids[EEPROM][3] = 0x42;
    rig.set.FlushAll(false);
    std::vector<uint8_t> on_disk = ReadFile(eep);
    Check(rig.flushed.size() == 1 && on_disk.size() == 8 && on_disk[3] == 0x42, "a change is written, whole region");
    Check(!fs::exists(eep + ".tmp"), "no .tmp left beside it");
}

static void TestFreshRegionWritesNothing()
{
    std::printf("fresh: a medium the game never touches gets no file\n");
    Rig rig;
    rig.core.ids[SRAM].assign(16, 0);
    std::string sra = PathOf("fresh.sra");
    rig.set.Bind(Binding(SRAM, sra), false);
    rig.set.LoadAll();
    rig.set.FlushAll(true);
    Check(!fs::exists(sra), "untouched SRAM leaves no file");
    rig.core.ids[SRAM][0] = 9;
    rig.set.FlushAll(true);
    Check(fs::exists(sra) && ReadFile(sra)[0] == 9, "first write creates it");
}

static void TestFallbackSlice()
{
    std::printf("fallback: a core without the id is read through SAVE_RAM\n");
    Rig rig;
    rig.core.save_ram.assign(32, 0);
    std::string eep = PathOf("fb.eep");
    WriteFile(eep, {7, 7, 7, 7});
    rig.set.Bind(Binding(EEPROM, eep, 8, 4), false);
    rig.set.LoadAll();
    Check(rig.core.save_ram[8] == 7 && rig.core.save_ram[11] == 7 && rig.core.save_ram[7] == 0 &&
              rig.core.save_ram[12] == 0,
          "exactly bytes 8..11 of SAVE_RAM");
    rig.core.save_ram[9] = 1;
    rig.core.save_ram[20] = 1; // outside the slice: not this region's change
    rig.set.FlushAll(false);
    std::vector<uint8_t> on_disk = ReadFile(eep);
    Check(on_disk.size() == 4 && on_disk[1] == 1, "the slice alone is written");
}

static void TestMaskedCoreUsesFallback()
{
    std::printf("masked: an id answered with the whole SAVE_RAM is not an answer\n");
    Rig rig;
    rig.core.masks = true;
    rig.core.save_ram.assign(32, 0);
    std::string eep = PathOf("mask.eep");
    rig.set.Bind(Binding(EEPROM, eep, 4, 4), false);
    rig.set.LoadAll();
    rig.core.save_ram[5] = 3;
    rig.set.FlushAll(true);
    Check(ReadFile(eep).size() == 4, "written from the 4-byte slice, not the 32-byte block");
}

static void TestFallbackOutOfRange()
{
    std::printf("fallback past SAVE_RAM's end is refused, loudly\n");
    Rig rig;
    rig.core.save_ram.assign(16, 0);
    std::string eep = PathOf("range.eep");
    WriteFile(eep, {1, 1, 1, 1});
    rig.set.Bind(Binding(EEPROM, eep, 14, 4), false);
    rig.set.LoadAll();
    Check(rig.errors > 0, "logged as an error");
    Check(rig.core.save_ram[14] == 0 && rig.core.save_ram[15] == 0, "nothing copied in");
    Check(!rig.set.IsLoaded(EEPROM), "region not loaded");
}

static void TestLateRegion()
{
    std::printf("late: a disk mounted after the load binds when it appears\n");
    Rig rig;
    std::string ndd = PathOf("disk.ndd");
    WriteFile(ndd, {5, 6, 7});
    rig.set.Bind(Binding(DISK, ndd), false);
    rig.set.LoadAll();
    Check(!rig.set.IsLoaded(DISK), "waits while the core has no disk");
    Check(rig.set.Owns(DISK), "still owned, so the core is told the frontend saves it");
    rig.set.FlushAll(false);
    Check(ReadFile(ndd).size() == 3, "a waiting region writes nothing");
    rig.core.ids[DISK].assign(3, 0);
    rig.set.LoadLate();
    Check(rig.set.IsLoaded(DISK) && rig.core.ids[DISK][2] == 7, "loaded the frame it appeared");
}

static void TestSwapWhileRunning()
{
    std::printf("swap: rebinding a running region flushes the old file first\n");
    Rig rig;
    rig.core.ids[EEPROM].assign(4, 0);
    std::string a = PathOf("pak_a.bin");
    std::string b = PathOf("pak_b.bin");
    WriteFile(b, {9, 9, 9, 9});
    rig.set.Bind(Binding(EEPROM, a), false);
    rig.set.LoadAll();
    rig.core.ids[EEPROM][0] = 4;
    rig.set.Bind(Binding(EEPROM, b), true);
    Check(fs::exists(a) && ReadFile(a)[0] == 4, "outgoing file kept what was written to it");
    Check(rig.core.ids[EEPROM][0] == 9, "incoming file read in at once");
    rig.set.FlushAll(true);
    Check(ReadFile(b)[0] == 9, "incoming file unchanged until the game writes");
}

static void TestInjectedBytes()
{
    std::printf("netplay: injected bytes stand in for the file, and no path writes nothing\n");
    Rig rig;
    rig.core.ids[SRAM].assign(4, 0);
    rig.set.SetData(SRAM, {1, 2, 3, 4});
    rig.set.Bind(Binding(SRAM, ""), false);
    rig.set.LoadAll();
    Check(rig.core.ids[SRAM][3] == 4, "host's bytes applied");
    rig.core.ids[SRAM][0] = 8;
    rig.set.FlushAll(true);
    Check(rig.flushed.empty(), "a client's region is never written");
    rig.set.Unload();
    rig.core.ids[SRAM].assign(4, 0);
    rig.set.LoadAll();
    Check(!rig.set.IsLoaded(SRAM) && rig.core.ids[SRAM][3] == 0, "the bytes were for one run only");
}

static void TestUnloadRereads()
{
    std::printf("unload: the next run reads the file again\n");
    Rig rig;
    rig.core.ids[EEPROM].assign(2, 0);
    std::string eep = PathOf("again.eep");
    WriteFile(eep, {1, 1});
    rig.set.Bind(Binding(EEPROM, eep), false);
    rig.set.LoadAll();
    rig.set.Unload();
    rig.core.ids[EEPROM].assign(2, 0);
    WriteFile(eep, {2, 2});
    rig.set.LoadAll();
    Check(rig.core.ids[EEPROM][0] == 2, "second run sees the file as it is now");
}

static void TestLargeRegionWritesInPlace()
{
    std::printf("large: a disk-sized region rewrites only the chunks that changed\n");
    Rig rig;
    const size_t size = 2u << 20;
    rig.core.ids[DISK].assign(size, 0);
    std::string ndd = PathOf("big.ndd");
    std::vector<uint8_t> image(size, 0x11);
    WriteFile(ndd, image);
    rig.set.Bind(Binding(DISK, ndd), false);
    rig.set.LoadAll();
    rig.core.ids[DISK][size - 5] = 0x77;
    rig.set.FlushAll(false);
    bool one_chunk = false;
    for (const std::string& l : rig.lines)
    {
        if (l.find("rewrote 1 changed chunk") != std::string::npos)
        {
            one_chunk = true;
        }
    }
    Check(one_chunk, "one chunk rewritten, not the whole file");
    std::vector<uint8_t> on_disk = ReadFile(ndd);
    Check(on_disk.size() == size && on_disk[size - 5] == 0x77 && on_disk[0] == 0x11 && on_disk[size - 6] == 0x11,
          "the change landed and nothing else moved");
    rig.set.FlushAll(true);
    Check(rig.flushed.size() == 1, "then clean: no second write");
}

int main()
{
    g_dir = fs::temp_directory_path() / "save_regions_test";
    std::error_code ec;
    fs::remove_all(g_dir, ec);
    fs::create_directories(g_dir);

    TestCoreIdIsRead();
    TestFreshRegionWritesNothing();
    TestFallbackSlice();
    TestMaskedCoreUsesFallback();
    TestFallbackOutOfRange();
    TestLateRegion();
    TestSwapWhileRunning();
    TestInjectedBytes();
    TestUnloadRereads();
    TestLargeRegionWritesInPlace();

    fs::remove_all(g_dir, ec);
    std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
    return g_failures ? 1 : 0;
}
