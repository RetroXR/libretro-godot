#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <libretro.h>

#include "AccessoryInterface.hpp"
#include "NfcInterface.hpp"
#include "JoypadIdCount.hpp"
#include "ControllerAudioInterface.hpp"
#include "ControllerDisplayInterface.hpp"
#include "DeviceDisplayInterface.hpp"
#include "LinkInterface.hpp"
#include "TransferPakInterface.hpp"

namespace Xenu
{
class Wrapper;

class EnvironmentHandler
{
  public:
    EnvironmentHandler();
    ~EnvironmentHandler() = default;

    static bool Callback(uint32_t cmd, void* data);

    void SetDirectories(const std::string& system_directory, const std::string& save_directory,
                        const std::string& core_assets_directory);

    // Disk control (physical disc eject/swap). EMULATION THREAD ONLY, since these
    // call straight into the core's registered callbacks. Prefer the ext
    // callback, fall back to v0; every call is null-guarded so cores without
    // the interface are safe no-ops.
    bool HasDiskControl() const;
    bool GetDiskEjected() const;
    uint32_t GetDiskImageIndex() const;
    uint32_t GetDiskImageCount() const;
    bool SetDiskEjected(bool ejected);
    bool SetDiskImageIndex(uint32_t index);
    bool ReplaceDiskImage(uint32_t index, const std::string& path);
    // A unit beside the machine with its own drive (a C64's 1541, its Datasette):
    // `unit` keeps an image slot of its own in the core's list, so putting its
    // medium in -- or taking it out, with an empty `path` -- never ejects the image
    // the machine booted from (a cartridge in its port stays in). The slot is
    // appended the first time and reused after; the core routes each image to the
    // device it belongs on (VICE: a tape to the Datasette, a disk to drive 8).
    // A medium some slot already holds is selected there, not replaced again.
    //
    // `select_first` (a PC's drives: DOSBox Pure) selects the unit's own slot BEFORE the
    // image is replaced. A core that unmounts the CURRENT index's drive when an image is
    // replaced (replace_image_index) would otherwise take out the drive of whichever unit
    // was attached last: attaching a floppy unmounted the CD beside it.
    bool AttachUnitImage(const std::string& unit, const std::string& path, bool select_first = false);
    // AttachUnitImage's select_first path; `found` is the slot FindDiskSlot gave for `path`.
    bool AttachDriveImage(const std::string& unit, const std::string& path, int64_t found);
    // The slot holding `path`, by what the frontend put there or the core reports
    // (VICE keeps a .nib as the .g64 it converts it to); -1 for none.
    int64_t FindDiskSlot(const std::string& path) const;

    // Accessory media (AccessoryInterface.hpp): the readers a core says it
    // has -- an amiibo's NFC reader, an e-Reader's card slot -- and the calls
    // that hand one a medium or take it away. EMULATION THREAD ONLY, like disk
    // control: the core publishes from its own calls and the frontend's
    // requests arrive as emulation-thread commands, so the table needs no lock.
    struct AccessoryReader
    {
        unsigned kind = 0;
        unsigned port = 0;
        unsigned flags = 0;
        std::string name;
    };
    const std::vector<AccessoryReader>& GetAccessoryReaders() const { return m_accessory_readers; }
    bool InsertAccessoryMedia(unsigned reader, const std::string& path);
    bool RemoveAccessoryMedia(unsigned reader);
    /// 1 a medium is on it, 0 none, -1 the core cannot tell.
    int AccessoryMediaPresent(unsigned reader) const;

    // Subsystems: multi-file content a core loads as one unit -- an N64
    // cartridge together with its 64DD disk, a pair of linked Game Boys, a
    // Satellaview broadcast alongside its host cartridge.
    //
    // A core publishes these during retro_set_environment, so this table is
    // filled while the core is loading and read on that same thread by the
    // content-load path. It stays empty for the great majority of cores.
    //
    // Owned copies rather than the core's own pointers. The strings here are
    // only ever read back by us and never handed to anything else, so plain
    // std::string is safe -- unlike the memory descriptors, which must keep a
    // char* alive for rcheevos and therefore need a parallel arena.
    struct SubsystemMemoryInfo
    {
        std::string extension;
        uint32_t type = 0;
    };

    // need_fullpath here is PER ROM, and is not the same thing as
    // Core::GetNeedFullpath(), which is a single flag for the whole core. A
    // 64DD run is exactly the case that differs: the disk is opened from its
    // path while the cartridge is handed over as bytes.
    struct SubsystemRomInfo
    {
        std::string desc;
        std::string valid_extensions;
        bool need_fullpath = false;
        bool block_extract = false;
        bool required = false;
        std::vector<SubsystemMemoryInfo> memory;
    };

    struct SubsystemInfo
    {
        std::string desc;
        std::string ident;
        std::vector<SubsystemRomInfo> roms;
        uint32_t id = 0;
    };

    const std::vector<SubsystemInfo>& GetSubsystems() const { return m_subsystems; }

    // For the debug snapshot, emulation thread only (the disk callbacks are the
    // core's and must not be called from anywhere else).
    uint32_t GetPerformanceLevel() const { return m_performance_level; }
    /// 0 no disk control, 1 the original interface, 2 the extended one.
    int GetDiskControlKind() const
    {
        if (m_disk_control_ext_callback.get_num_images)
        {
            return 2;
        }
        return m_disk_control_callback.get_num_images ? 1 : 0;
    }
    /// Images and the one inserted; false without disk control.
    bool GetDiskImages(unsigned& count, unsigned& index) const
    {
        if (m_disk_control_ext_callback.get_num_images)
        {
            count = m_disk_control_ext_callback.get_num_images();
            index = m_disk_control_ext_callback.get_image_index ? m_disk_control_ext_callback.get_image_index() : 0;
            return true;
        }
        if (m_disk_control_callback.get_num_images)
        {
            count = m_disk_control_callback.get_num_images();
            index = m_disk_control_callback.get_image_index ? m_disk_control_callback.get_image_index() : 0;
            return true;
        }
        return false;
    }

    // Resolve a published ident ("ndd", "gb_link", ...). Null when the core has
    // no such subsystem, which is how a stale or mistyped catalog entry surfaces.
    const SubsystemInfo* FindSubsystem(const std::string& ident) const;

  private:
    static const uint32_t s_supported_vfs_version = 3;

    std::vector<SubsystemInfo> m_subsystems;

    uint32_t m_performance_level = 0;
    std::string m_system_directory;
    bool m_system_directory_announced = false;
    bool m_save_directory_announced = false;
    std::string m_save_directory;
    std::string m_core_assets_directory;
    retro_vfs_interface m_vfs_interface;
    retro_disk_control_callback m_disk_control_callback = {};
    retro_disk_control_ext_callback m_disk_control_ext_callback = {};
    // AttachUnitImage's slots: unit -> image index. This handler lives for one
    // run of the core, so a new game starts with none.
    std::unordered_map<std::string, uint32_t> m_unit_images;
    // What ReplaceDiskImage put in each slot, as asked (before a core converts it).
    std::unordered_map<uint32_t, std::string> m_slot_paths;
    retro_accessory_interface m_accessory_media = {};
    std::vector<AccessoryReader> m_accessory_readers;

    bool SetPerformanceLevel(uint32_t* level);
    bool GetSystemDirectory(const char** directory);
    bool GetSaveDirectory(const char** directory);
    bool GetCoreAssetsDirectory(const char** directory);
    bool SetDiskControlInterface(const retro_disk_control_callback* callback);
    bool GetPerfInterface(retro_perf_callback* callback);
    bool SetSystemAvInfo(const retro_system_av_info* av_info);
    bool SetSubsystemInfo(const retro_subsystem_info* subsystem_info);
    bool SetMemoryMaps(const retro_memory_map* memory_maps);
    bool GetUsername(const char** username) const;
    bool GetLanguage(retro_language* language) const;
    bool SetSupportAchievements(bool* support);
    bool GetVfsInterface(retro_vfs_interface_info* vfs_interface_info);
    bool GetLedInterface(retro_led_interface* led_interface);
    bool GetAudioVideoEnable(retro_av_enable_flags* flags);
    bool GetFastForwarding(bool* fast_forwarding);
    bool GetDiskControlInterfaceVersion(uint32_t* version);
    bool SetDiskControlExtInterface(const retro_disk_control_ext_callback* callback);
    bool GetThrottleState(retro_throttle_state* state);
    bool GetSavestateContext(int* context, Wrapper* instance);
    bool GetClearAllThreadWaitsCb(retro_environment_t* env);
    bool GetTransferPakInterface(retro_transfer_pak_interface* iface, Wrapper* instance);
    bool GetControllerAudioInterface(retro_controller_audio_interface* iface, Wrapper* instance);
    bool GetControllerDisplayInterface(retro_controller_display_interface* iface, Wrapper* instance);
    bool GetDeviceDisplayInterface(retro_device_display_interface* iface, Wrapper* instance);
    bool SetAccessoryInterface(const retro_accessory_interface* iface, Wrapper* instance);
    bool GetNfcInterface(retro_nfc_interface* iface);
};
}
