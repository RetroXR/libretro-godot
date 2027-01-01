#include "EnvironmentHandler.hpp"
#include "Utf8Path.hpp"

#include <godot_cpp/variant/string.hpp>

#include "LinkCoordinator.hpp"
#include "Wrapper.hpp"
#include "RetroAchievements.hpp"
#include "N64SaveRegions.hpp"
#include "Debug.hpp"
#include "InputHandler.hpp"
#include "VideoHandler.hpp"
#include <libretro_vulkan.h>

#include <cctype>
#include <filesystem>
#include <mutex>
#include <unordered_set>

#define VFS_FRONTEND
#include <vfs/vfs_implementation.h>
#include <features/features_cpu.h>

using namespace godot;

namespace Xenu
{
#define RETRO_ENVIRONMENT_RETROARCH_START_BLOCK         0x800000
#define RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND  (2 | RETRO_ENVIRONMENT_RETROARCH_START_BLOCK)
#define RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB (3 | RETRO_ENVIRONMENT_RETROARCH_START_BLOCK)
#define RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE            (4 | RETRO_ENVIRONMENT_RETROARCH_START_BLOCK)

static retro_time_t retro_perf_get_time_usec()
{
    return cpu_features_get_time_usec();
}

static uint64_t retro_get_cpu_features()
{
    return cpu_features_get();
}

static retro_perf_tick_t retro_perf_get_counter()
{
    return cpu_features_get_perf_counter();
}

static void retro_perf_register(retro_perf_counter* counter) {}

static void retro_perf_start(retro_perf_counter* counter) {}

static void retro_perf_stop(retro_perf_counter* counter) {}

static void retro_perf_log() {}

static bool runloop_clear_all_thread_waits(uint32_t clear_threads, void* data)
{
    if (clear_threads > 0)
    {
        // start audio
    }
    else
    {
        // stop audio
    }

    return true;
}

// clang-format off
#define ENVIRONMENT_COMMANDS \
    X(RETRO_ENVIRONMENT_EXPERIMENTAL) \
    X(RETRO_ENVIRONMENT_PRIVATE) \
    X(RETRO_ENVIRONMENT_SET_ROTATION) \
    X(RETRO_ENVIRONMENT_GET_OVERSCAN) \
    X(RETRO_ENVIRONMENT_GET_CAN_DUPE) \
    X(RETRO_ENVIRONMENT_SET_MESSAGE) \
    X(RETRO_ENVIRONMENT_SHUTDOWN) \
    X(RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL) \
    X(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY) \
    X(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT) \
    X(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS) \
    X(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK) \
    X(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE) \
    X(RETRO_ENVIRONMENT_SET_HW_RENDER) \
    X(RETRO_ENVIRONMENT_GET_VARIABLE) \
    X(RETRO_ENVIRONMENT_SET_VARIABLES) \
    X(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE) \
    X(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME) \
    X(RETRO_ENVIRONMENT_GET_LIBRETRO_PATH) \
    X(RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK) \
    X(RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK) \
    X(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_INPUT_DEVICE_CAPABILITIES) \
    X(RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_LOG_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_PERF_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_LOCATION_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_CONTENT_DIRECTORY) \
    X(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY) \
    X(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO) \
    X(RETRO_ENVIRONMENT_SET_PROC_ADDRESS_CALLBACK) \
    X(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO) \
    X(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO) \
    X(RETRO_ENVIRONMENT_SET_MEMORY_MAPS) \
    X(RETRO_ENVIRONMENT_SET_GEOMETRY) \
    X(RETRO_ENVIRONMENT_GET_USERNAME) \
    X(RETRO_ENVIRONMENT_GET_LANGUAGE) \
    X(RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER) \
    X(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE) \
    X(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS) \
    X(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE) \
    X(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS) \
    X(RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT) \
    X(RETRO_ENVIRONMENT_GET_VFS_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_LED_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE) \
    X(RETRO_ENVIRONMENT_GET_MIDI_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_FASTFORWARDING) \
    X(RETRO_ENVIRONMENT_GET_TARGET_REFRESH_RATE) \
    X(RETRO_ENVIRONMENT_GET_INPUT_BITMASKS) \
    X(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION) \
    X(RETRO_ENVIRONMENT_SET_CORE_OPTIONS) \
    X(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL) \
    X(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY) \
    X(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER) \
    X(RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION) \
    X(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION) \
    X(RETRO_ENVIRONMENT_SET_MESSAGE_EXT) \
    X(RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS) \
    X(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK) \
    X(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY) \
    X(RETRO_ENVIRONMENT_SET_FASTFORWARDING_OVERRIDE) \
    X(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE) \
    X(RETRO_ENVIRONMENT_GET_GAME_INFO_EXT) \
    X(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2) \
    X(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL) \
    X(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK) \
    X(RETRO_ENVIRONMENT_SET_VARIABLE) \
    X(RETRO_ENVIRONMENT_GET_THROTTLE_STATE) \
    X(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT) \
    X(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT) \
    X(RETRO_ENVIRONMENT_GET_JIT_CAPABLE) \
    X(RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_DEVICE_POWER) \
    X(RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_LINK_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_TRANSFER_PAK_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_CONTROLLER_AUDIO_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_CONTROLLER_DISPLAY_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_DEVICE_DISPLAY_INTERFACE) \
    X(RETRO_ENVIRONMENT_SET_ACCESSORY_INTERFACE) \
    X(RETRO_ENVIRONMENT_GET_NFC_INTERFACE)     X(RETRO_ENVIRONMENT_GET_JOYPAD_ID_COUNT) \
    X(RETRO_ENVIRONMENT_GET_N64_SAVE_REGIONS) \
    X(RETRO_ENVIRONMENT_GET_PLAYLIST_DIRECTORY) \
    X(RETRO_ENVIRONMENT_GET_FILE_BROWSER_START_DIRECTORY) \
    X(RETRO_ENVIRONMENT_RETROARCH_START_BLOCK) \
    X(RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND) \
    X(RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB) \
    X(RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE)
// clang-format on

static std::string EnvironmentString(uint32_t cmd)
{
    switch (cmd)
    {
#define X(name) \
    case name: \
        return #name;
        ENVIRONMENT_COMMANDS
#undef X
    default:
        return "Unknown Environment Command: " + std::to_string(cmd);
    }
}

static bool EnvironmentNotImplemented(uint32_t cmd, bool log = true, bool default_returns = false)
{
    if (!log)
    {
        return default_returns;
    }

    if (default_returns)
    {
        LogWarning("Environment not implemented: " + EnvironmentString(cmd));
    }
    else
    {
        LogError("Environment not implemented: " + EnvironmentString(cmd));
    }
    return default_returns;
}

static bool EnvironmentUnknown(uint32_t cmd)
{
    LogError("Environment unknown: " + EnvironmentString(cmd));
    return false;
}

/// Cores that keep their own saves (bsnes, the PS2 cores) reach disk through
/// this call and nowhere else, so it is the only place a frontend can learn
/// where such a save went. Said once per path: bsnes reopens save.ram on a
/// timer and a line per reopen would bury everything else.
static libretro_vfs_implementation_file* VfsFileOpenLogged(const char* path, unsigned mode, unsigned hints)
{
    libretro_vfs_implementation_file* file = retro_vfs_file_open_impl(path, mode, hints);
    if (path && (mode & RETRO_VFS_FILE_ACCESS_WRITE))
    {
        static std::mutex s_mutex;
        static std::unordered_set<std::string> s_seen;
        bool first = false;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            first = s_seen.insert(path).second;
        }
        if (first)
        {
            if (file)
            {
                Log(std::string("VFS: core opened for writing ") + path +
                    ((mode & RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING) ? " (update)" : " (truncate)"));
            }
            else
            {
                LogWarning(std::string("VFS: core failed to open for writing ") + path);
            }
        }
    }
    else if (!file && path && (hints & RETRO_VFS_FILE_ACCESS_HINT_FREQUENT_ACCESS) == 0)
    {
        // A read that fails is usually a missing BIOS or disc; mostly harmless
        // (cores probe optional files), so it is a plain line and not an error.
        Log(std::string("VFS: core could not open ") + path);
    }
    return file;
}

EnvironmentHandler::EnvironmentHandler()
{
    m_vfs_interface = {retro_vfs_file_get_path_impl,
                       VfsFileOpenLogged,
                       retro_vfs_file_close_impl,
                       retro_vfs_file_size_impl,
                       retro_vfs_file_tell_impl,
                       retro_vfs_file_seek_impl,
                       retro_vfs_file_read_impl,
                       retro_vfs_file_write_impl,
                       retro_vfs_file_flush_impl,
                       retro_vfs_file_remove_impl,
                       retro_vfs_file_rename_impl,
                       retro_vfs_file_truncate_impl,
                       retro_vfs_stat_impl,
                       retro_vfs_mkdir_impl,
                       retro_vfs_opendir_impl,
                       retro_vfs_readdir_impl,
                       retro_vfs_dirent_get_name_impl,
                       retro_vfs_dirent_is_dir_impl,
                       retro_vfs_closedir_impl};
}

bool EnvironmentHandler::Callback(uint32_t cmd, void* data)
{
    auto instance = Wrapper::GetCurrentThreadWrapper();
    if (!instance)
    {
        LogError("Callback: Null Instance.");
        return false;
    }

    switch (cmd)
    {
    case RETRO_ENVIRONMENT_SET_ROTATION:
        return data && instance->m_video_handler->SetRotation(*static_cast<uint32_t*>(data));
    case RETRO_ENVIRONMENT_GET_OVERSCAN:
        return instance->m_video_handler->GetOverscan(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        return instance->m_video_handler->GetCanDupe(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_SET_MESSAGE:
        return instance->m_message_handler->SetMessage(static_cast<const retro_message*>(data));
    case RETRO_ENVIRONMENT_SHUTDOWN:
        return instance->Shutdown();
    case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
        return instance->m_environment_handler->SetPerformanceLevel(static_cast<uint32_t*>(data));
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        return instance->m_environment_handler->GetSystemDirectory(static_cast<const char**>(data));
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
        return instance->m_video_handler->SetPixelFormat(static_cast<const retro_pixel_format*>(data));
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
        return instance->m_input_handler->SetInputDescriptors(static_cast<const retro_input_descriptor*>(data));
    case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK:
        return instance->m_input_handler->SetKeyboardEventCallback(static_cast<const retro_keyboard_callback*>(data));
    case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE:
        return instance->m_environment_handler->SetDiskControlInterface(
            static_cast<const retro_disk_control_callback*>(data));
    case RETRO_ENVIRONMENT_SET_HW_RENDER:
        return instance->m_video_handler->SetHwRender(static_cast<retro_hw_render_callback*>(data));
    case RETRO_ENVIRONMENT_GET_VARIABLE:
        return instance->m_options_handler->GetVariable(static_cast<retro_variable*>(data));
    case RETRO_ENVIRONMENT_SET_VARIABLES:
        return instance->m_options_handler->SetVariables(static_cast<const retro_variable*>(data));
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        return instance->m_options_handler->GetVariableUpdate(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
        return instance->m_core->SetSupportsNoGame(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_GET_LIBRETRO_PATH:
        return instance->m_core->GetLibretroPath(static_cast<const char**>(data));
    case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_AUDIO_CALLBACK:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
        return instance->m_input_handler->GetRumbleInterface(static_cast<retro_rumble_interface*>(data));
    case RETRO_ENVIRONMENT_GET_INPUT_DEVICE_CAPABILITIES:
        return instance->m_input_handler->GetInputDeviceCapabilities(static_cast<uint32_t*>(data));
    case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE:
        return instance->m_input_handler->GetSensorInterface(static_cast<retro_sensor_interface*>(data));
    // Both spellings, as for the link interface: the number is still experimental.
    case RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE:
    case RETRO_ENVIRONMENT_GET_CAMERA_INTERFACE & ~RETRO_ENVIRONMENT_EXPERIMENTAL:
        return instance->m_camera_handler->GetCameraInterface(static_cast<retro_camera_callback*>(data));
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
        return instance->m_log_handler->GetLogInterface(static_cast<retro_log_callback*>(data));
    case RETRO_ENVIRONMENT_GET_PERF_INTERFACE:
        return instance->m_environment_handler->GetPerfInterface(static_cast<retro_perf_callback*>(data));
    case RETRO_ENVIRONMENT_GET_LOCATION_INTERFACE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY:
        return instance->m_environment_handler->GetCoreAssetsDirectory(static_cast<const char**>(data));
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
        return instance->m_environment_handler->GetSaveDirectory(static_cast<const char**>(data));
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
        return instance->m_environment_handler->SetSystemAvInfo(static_cast<const retro_system_av_info*>(data));
    case RETRO_ENVIRONMENT_SET_PROC_ADDRESS_CALLBACK:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO:
        return instance->m_environment_handler->SetSubsystemInfo(static_cast<const retro_subsystem_info*>(data));
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
        return instance->m_input_handler->SetControllerInfo(static_cast<const retro_controller_info*>(data));
    case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
        return instance->m_environment_handler->SetMemoryMaps(static_cast<const retro_memory_map*>(data));
    case RETRO_ENVIRONMENT_SET_GEOMETRY:
        return instance->SetGeometry(static_cast<const retro_game_geometry*>(data));
    case RETRO_ENVIRONMENT_GET_USERNAME:
        return instance->m_environment_handler->GetUsername(static_cast<const char**>(data));
    case RETRO_ENVIRONMENT_GET_LANGUAGE:
        return instance->m_environment_handler->GetLanguage(static_cast<retro_language*>(data));
    // Optional per-frame optimization (core renders straight into our framebuffer);
    // we don't provide one, so return false WITHOUT logging: the core falls back
    // to its own buffer + video_refresh, and cores poll this every frame (spam).
    case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER:
        return EnvironmentNotImplemented(cmd, false);
    case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
    {
        auto** out = static_cast<const retro_hw_render_interface**>(data);
        *out = instance->m_video_handler->GetHwRenderInterface();
        return (*out != nullptr);
    }
    case RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS:
        return instance->m_environment_handler->SetSupportAchievements(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
    {
        auto* iface = static_cast<retro_hw_render_context_negotiation_interface_vulkan*>(data);
        instance->m_video_handler->SetNegotiationInterface(iface);
        return true;
    }
    case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT:
        return instance->m_video_handler->SetSharedContext();
    case RETRO_ENVIRONMENT_GET_VFS_INTERFACE:
        return instance->m_environment_handler->GetVfsInterface(static_cast<retro_vfs_interface_info*>(data));
    case RETRO_ENVIRONMENT_GET_LED_INTERFACE:
        return instance->m_environment_handler->GetLedInterface(static_cast<retro_led_interface*>(data));
    case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
        return instance->m_environment_handler->GetAudioVideoEnable(static_cast<retro_av_enable_flags*>(data));
    case RETRO_ENVIRONMENT_GET_MIDI_INTERFACE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_FASTFORWARDING:
        return instance->m_environment_handler->GetFastForwarding(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_GET_TARGET_REFRESH_RATE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        return instance->m_input_handler->GetInputBitmasks(static_cast<bool*>(data));
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION:
        return instance->m_options_handler->GetCoreOptionsVersion(static_cast<uint32_t*>(data));
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS:
        return instance->m_options_handler->SetCoreOptions(static_cast<const retro_core_option_definition*>(data));
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_INTL:
        return instance->m_options_handler->SetCoreOptions(static_cast<const retro_core_options_intl*>(data));
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER:
        return instance->m_video_handler->GetPreferredHwRender(static_cast<retro_hw_context_type*>(data));
    case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION:
        return instance->m_environment_handler->GetDiskControlInterfaceVersion(static_cast<uint32_t*>(data));
    case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE:
        return instance->m_environment_handler->SetDiskControlExtInterface(
            static_cast<const retro_disk_control_ext_callback*>(data));
    case RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION:
        return instance->m_message_handler->GetMessageInterfaceVersion(static_cast<uint32_t*>(data));
    case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
        return instance->m_message_handler->SetMessageExt(static_cast<const retro_message_ext*>(data));
    case RETRO_ENVIRONMENT_GET_INPUT_MAX_USERS:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:
        return instance->m_audio_handler->SetAudioBufferStatusCallback(
            static_cast<const retro_audio_buffer_status_callback*>(data));
    case RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY:
        return instance->m_audio_handler->SetMinimumAudioLatency(static_cast<const uint32_t*>(data));
    case RETRO_ENVIRONMENT_SET_FASTFORWARDING_OVERRIDE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_GAME_INFO_EXT:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
        return instance->m_options_handler->SetCoreOptionsV2(static_cast<const retro_core_options_v2*>(data));
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2_INTL:
        return instance->m_options_handler->SetCoreOptionsV2Intl(static_cast<const retro_core_options_v2_intl*>(data));
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK:
        return instance->m_options_handler->SetCoreOptionsUpdateDisplayCallback(
            static_cast<const retro_core_options_update_display_callback*>(data));
    case RETRO_ENVIRONMENT_SET_VARIABLE:
        return instance->m_options_handler->SetVariable(static_cast<const retro_variable*>(data));
    case RETRO_ENVIRONMENT_GET_THROTTLE_STATE:
        return instance->m_environment_handler->GetThrottleState(static_cast<retro_throttle_state*>(data));
    case RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT:
        return instance->m_environment_handler->GetSavestateContext(static_cast<int*>(data), instance);
    case RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT:
    {
        auto* s = static_cast<retro_hw_render_context_negotiation_interface*>(data);
        s->interface_type = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
        s->interface_version = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_JIT_CAPABLE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE:
        return instance->m_microphone_handler->GetMicrophoneInterface(static_cast<retro_microphone_interface*>(data));
    case RETRO_ENVIRONMENT_GET_DEVICE_POWER:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_LINK_INTERFACE:
        return LinkCoordinator::Get().Environment(instance, static_cast<retro_link_interface*>(data));
    case RETRO_ENVIRONMENT_GET_TRANSFER_PAK_INTERFACE:
        return instance->m_environment_handler->GetTransferPakInterface(
            static_cast<retro_transfer_pak_interface*>(data), instance);
    case RETRO_ENVIRONMENT_GET_CONTROLLER_AUDIO_INTERFACE:
        return instance->m_environment_handler->GetControllerAudioInterface(
            static_cast<retro_controller_audio_interface*>(data), instance);
    case RETRO_ENVIRONMENT_GET_CONTROLLER_DISPLAY_INTERFACE:
        return instance->m_environment_handler->GetControllerDisplayInterface(
            static_cast<retro_controller_display_interface*>(data), instance);
    case RETRO_ENVIRONMENT_SET_VIDEO_VIEWS:
        return instance->m_video_handler->SetVideoViews(static_cast<const retro_video_views*>(data));
    case RETRO_ENVIRONMENT_GET_VIDEO_VIEWS_STATUS:
        return instance->m_video_handler->GetVideoViewsStatus(static_cast<unsigned*>(data));
    case RETRO_ENVIRONMENT_GET_DEVICE_DISPLAY_INTERFACE:
        return instance->m_environment_handler->GetDeviceDisplayInterface(
            static_cast<retro_device_display_interface*>(data), instance);
    case RETRO_ENVIRONMENT_SET_ACCESSORY_INTERFACE:
        return instance->m_environment_handler->SetAccessoryInterface(
            static_cast<const retro_accessory_interface*>(data), instance);
    case RETRO_ENVIRONMENT_GET_NFC_INTERFACE:
        return instance->m_environment_handler->GetNfcInterface(static_cast<retro_nfc_interface*>(data));
    // Ids 0-31: the input word is 32 bits (InputHandler::m_joypad_buttons), and a
    // core reads past the RetroPad's sixteen only after asking (JoypadIdCount.hpp).
    // XENU_NO_JOYPAD_ID_COUNT=1 refuses it as RetroArch does: a probe's control leg.
    case RETRO_ENVIRONMENT_GET_JOYPAD_ID_COUNT:
    {
        const char* off = std::getenv("XENU_NO_JOYPAD_ID_COUNT");
        if (!data || (off && *off && *off != '0'))
        {
            return false;
        }
        *static_cast<unsigned*>(data) = 32;
        return true;
    }
    // RetroXR's N64 forks ask when they mount a 64DD disk: true when a save
    // region is bound to the disk, and the core then writes no .disk_save.
    case RETRO_ENVIRONMENT_GET_N64_SAVE_REGIONS:
    {
        if (!data)
        {
            return false;
        }
        bool owns = instance->OwnsSaveRegion(RETRO_MEMORY_N64_DD_DISK);
        *static_cast<bool*>(data) = owns;
        Log(std::string("N64: 64DD disk save kept by the ") + (owns ? "frontend" : "core"));
        return true;
    }
    case RETRO_ENVIRONMENT_GET_PLAYLIST_DIRECTORY:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_FILE_BROWSER_START_DIRECTORY:
        return EnvironmentNotImplemented(cmd);
    // custom environment commands
    case RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND:
        return EnvironmentNotImplemented(cmd);
    case RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB:
        return instance->m_environment_handler->GetClearAllThreadWaitsCb(static_cast<retro_environment_t*>(data));
    case RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE:
        return EnvironmentNotImplemented(cmd);
    default:
        return EnvironmentUnknown(cmd);
    }

    return true;
}

void EnvironmentHandler::SetDirectories(const std::string& system_directory, const std::string& save_directory,
                                        const std::string& core_assets_directory)
{
    m_system_directory = system_directory;
    m_save_directory = save_directory;
    m_core_assets_directory = core_assets_directory;
}

bool EnvironmentHandler::SetPerformanceLevel(uint32_t* level)
{
    if (!level)
    {
        return true;
    }

    m_performance_level = *static_cast<uint32_t*>(level);
    return true;
}

bool EnvironmentHandler::GetSystemDirectory(const char** directory)
{
    if (!directory)
    {
        LogError("Passed null directory.");
        return false;
    }

    if (!Xenu::IsDirectory(Xenu::PathFromUtf8(m_system_directory)))
    {
        std::error_code ec;
        std::filesystem::create_directories(Xenu::PathFromUtf8(m_system_directory), ec);
        if (ec)
        {
            LogError("Failed to create system directory: " + m_system_directory + " - " + ec.message());
            return false;
        }
    }

    if (!m_system_directory_announced)
    {
        m_system_directory_announced = true;
        Log("System directory handed to core: " + m_system_directory);
    }
    *directory = m_system_directory.c_str();
    return true;
}

bool EnvironmentHandler::GetSaveDirectory(const char** directory)
{
    if (!directory)
    {
        LogError("Passed null directory.");
        return false;
    }

    if (!Xenu::IsDirectory(Xenu::PathFromUtf8(m_save_directory)))
    {
        std::error_code ec;
        std::filesystem::create_directories(Xenu::PathFromUtf8(m_save_directory), ec);
        if (ec)
        {
            LogError("Failed to create save directory: " + m_save_directory + " - " + ec.message());
            return false;
        }
    }

    if (!m_save_directory_announced)
    {
        m_save_directory_announced = true;
        Log("Save directory handed to core: " + m_save_directory);
    }
    *directory = m_save_directory.c_str();
    return true;
}

bool EnvironmentHandler::GetCoreAssetsDirectory(const char** directory)
{
    if (!directory)
    {
        LogError("Passed null directory.");
        return false;
    }

    if (!Xenu::IsDirectory(Xenu::PathFromUtf8(m_core_assets_directory)))
    {
        std::error_code ec;
        std::filesystem::create_directories(Xenu::PathFromUtf8(m_core_assets_directory), ec);
        if (ec)
        {
            LogError("Failed to create core assets directory: " + m_core_assets_directory + " - " + ec.message());
            return false;
        }
    }

    *directory = m_core_assets_directory.c_str();
    return true;
}

bool EnvironmentHandler::SetDiskControlInterface(const retro_disk_control_callback* callback)
{
    if (!callback)
    {
        m_disk_control_callback = {};
        return true;
    }

    m_disk_control_callback = *callback;
    return true;
}

bool EnvironmentHandler::GetPerfInterface(retro_perf_callback* callback)
{
    if (!callback)
    {
        return true;
    }

    callback->get_time_usec = retro_perf_get_time_usec;
    callback->get_cpu_features = retro_get_cpu_features;
    callback->get_perf_counter = retro_perf_get_counter;
    callback->perf_register = retro_perf_register;
    callback->perf_start = retro_perf_start;
    callback->perf_stop = retro_perf_stop;
    callback->perf_log = retro_perf_log;

    return true;
}

bool EnvironmentHandler::SetSystemAvInfo(const retro_system_av_info* av_info)
{
    Wrapper* wrapper = Wrapper::GetCurrentThreadWrapper();
    return wrapper && wrapper->SetSystemAvInfo(av_info);
}

bool EnvironmentHandler::SetSubsystemInfo(const retro_subsystem_info* subsystem_info)
{
    // A core may legally publish this more than once; last call wins, which is
    // what RetroArch does.
    m_subsystems.clear();

    // Publishing nothing is a valid answer, not a failure.
    if (!subsystem_info)
    {
        return true;
    }

    // The outer array is terminated by a null desc, the same shape
    // SET_CONTROLLER_INFO uses. num_roms and num_memory are counts WITHIN an
    // entry, not the bound of the array itself.
    for (int i = 0; subsystem_info[i].desc; ++i)
    {
        const retro_subsystem_info& src = subsystem_info[i];

        // ident is the only field content is ever looked up by. An entry with
        // none can never be selected, and storing it under an empty key would
        // let an empty ident match it by accident.
        if (!src.ident)
        {
            LogWarning("SET_SUBSYSTEM_INFO: entry " + std::to_string(i) + " has no ident, skipping");
            continue;
        }

        SubsystemInfo entry;
        entry.desc = src.desc;
        entry.ident = src.ident;
        entry.id = src.id;

        if (src.roms)
        {
            entry.roms.reserve(src.num_roms);
            for (unsigned j = 0; j < src.num_roms; ++j)
            {
                const retro_subsystem_rom_info& rom_src = src.roms[j];

                SubsystemRomInfo rom;
                // Null-guarded the way SetControllerInfo guards a null desc:
                // cores do miscount these.
                rom.desc = rom_src.desc ? rom_src.desc : "";
                rom.valid_extensions = rom_src.valid_extensions ? rom_src.valid_extensions : "";
                rom.need_fullpath = rom_src.need_fullpath;
                rom.block_extract = rom_src.block_extract;
                rom.required = rom_src.required;

                if (rom_src.memory)
                {
                    rom.memory.reserve(rom_src.num_memory);
                    for (unsigned k = 0; k < rom_src.num_memory; ++k)
                    {
                        SubsystemMemoryInfo memory;
                        memory.extension = rom_src.memory[k].extension ? rom_src.memory[k].extension : "";
                        memory.type = rom_src.memory[k].type;
                        rom.memory.emplace_back(std::move(memory));
                    }
                }

                entry.roms.emplace_back(std::move(rom));
            }
        }

        Log("Subsystem '" + entry.ident + "' (" + entry.desc + "): " + std::to_string(entry.roms.size()) +
            " rom(s), id=" + std::to_string(entry.id));

        m_subsystems.emplace_back(std::move(entry));
    }

    // This used to return false, which tells a core the frontend cannot do
    // subsystems at all -- and a core told that may then legitimately refuse
    // retro_load_game_special.
    return true;
}

const EnvironmentHandler::SubsystemInfo* EnvironmentHandler::FindSubsystem(const std::string& ident) const
{
    for (const SubsystemInfo& entry : m_subsystems)
    {
        if (entry.ident == ident)
        {
            return &entry;
        }
    }

    return nullptr;
}

bool EnvironmentHandler::SetMemoryMaps(const retro_memory_map* memory_maps)
{
    Wrapper* wrapper = Wrapper::GetCurrentThreadWrapper();
    if (wrapper)
    {
        wrapper->SetMemoryDescriptors(memory_maps);
        if (RetroAchievements* ra = RetroAchievements::GetSingleton())
        {
            ra->RefreshMemory(wrapper);
        }
    }
    return true;
}

bool EnvironmentHandler::GetUsername(const char** username) const
{
    if (username)
    {
        *username = Wrapper::GetCurrentThreadWrapper()->m_username.c_str();
    }
    return true;
}

bool EnvironmentHandler::GetLanguage(retro_language* language) const
{
    if (language)
    {
        *language = static_cast<retro_language>(Wrapper::GetLanguage());
    }
    return true;
}

bool EnvironmentHandler::SetSupportAchievements(bool* support)
{
    // Dereference rather than just testing the pointer, or a core calling this to
    // say "no" is recorded as saying nothing at all. The callback exists to opt
    // OUT; a core that never calls it is assumed to support achievements.
    if (support == nullptr)
    {
        return false;
    }

    Wrapper* wrapper = Wrapper::GetCurrentThreadWrapper();
    if (wrapper)
    {
        wrapper->SetSupportsAchievements(*support);
    }

    Log(std::string("Achievements: core reports ") + (*support ? "supported" : "unsupported"));
    return true;
}

bool EnvironmentHandler::GetVfsInterface(retro_vfs_interface_info* vfs_interface_info)
{
    if (!vfs_interface_info)
    {
        LogError("Passed null retro_vfs_interface_info.");
        return true;
    }

    if (vfs_interface_info->required_interface_version > s_supported_vfs_version)
    {
        LogError("Requested VFS interface not implemented: " +
                 std::to_string(vfs_interface_info->required_interface_version));
        return false;
    }

    vfs_interface_info->required_interface_version = s_supported_vfs_version;
    vfs_interface_info->iface = &m_vfs_interface;

    return true;
}

bool EnvironmentHandler::GetLedInterface(retro_led_interface* led_interface)
{
    if (led_interface)
    {
        led_interface->set_led_state = Wrapper::LedInterfaceSetLedState;
    }
    return true;
}

bool EnvironmentHandler::GetAudioVideoEnable(retro_av_enable_flags* audio_video_enable)
{
    if (audio_video_enable)
    {
        *audio_video_enable = static_cast<retro_av_enable_flags>(RETRO_AV_ENABLE_AUDIO | RETRO_AV_ENABLE_VIDEO);
    }
    return true;
}

bool EnvironmentHandler::GetFastForwarding(bool* fast_forwarding)
{
    if (fast_forwarding)
    {
        *fast_forwarding = false;
    }
    return true;
}

bool EnvironmentHandler::GetDiskControlInterfaceVersion(uint32_t* version)
{
    if (version)
    {
        *version = 1;
    }
    return true;
}

bool EnvironmentHandler::SetDiskControlExtInterface(const retro_disk_control_ext_callback* callback)
{
    if (!callback)
    {
        m_disk_control_ext_callback = {};
        return true;
    }

    m_disk_control_ext_callback = *callback;
    return true;
}

// ── Disk control (emulation thread only) ────────────────────────────────────
// The ext struct's leading members mirror the v0 struct, so each accessor
// prefers the ext function pointer and falls back to v0.

bool EnvironmentHandler::HasDiskControl() const
{
    return m_disk_control_ext_callback.set_eject_state != nullptr || m_disk_control_callback.set_eject_state != nullptr;
}

bool EnvironmentHandler::GetDiskEjected() const
{
    if (m_disk_control_ext_callback.get_eject_state)
    {
        return GuardCore("get_eject_state", [&] { return m_disk_control_ext_callback.get_eject_state(); });
    }
    if (m_disk_control_callback.get_eject_state)
    {
        return GuardCore("get_eject_state", [&] { return m_disk_control_callback.get_eject_state(); });
    }
    return false;
}

uint32_t EnvironmentHandler::GetDiskImageIndex() const
{
    if (m_disk_control_ext_callback.get_image_index)
    {
        return GuardCore("get_image_index", [&] { return m_disk_control_ext_callback.get_image_index(); });
    }
    if (m_disk_control_callback.get_image_index)
    {
        return GuardCore("get_image_index", [&] { return m_disk_control_callback.get_image_index(); });
    }
    return 0;
}

uint32_t EnvironmentHandler::GetDiskImageCount() const
{
    if (m_disk_control_ext_callback.get_num_images)
    {
        return GuardCore("get_num_images", [&] { return m_disk_control_ext_callback.get_num_images(); });
    }
    if (m_disk_control_callback.get_num_images)
    {
        return GuardCore("get_num_images", [&] { return m_disk_control_callback.get_num_images(); });
    }
    return 0;
}

bool EnvironmentHandler::SetDiskEjected(bool ejected)
{
    bool ok = false;
    if (m_disk_control_ext_callback.set_eject_state)
    {
        ok = GuardCore("set_eject_state", [&] { return m_disk_control_ext_callback.set_eject_state(ejected); });
    }
    else if (m_disk_control_callback.set_eject_state)
    {
        ok = GuardCore("set_eject_state", [&] { return m_disk_control_callback.set_eject_state(ejected); });
    }
    else
    {
        LogWarning("Disk control: core has no set_eject_state");
        return false;
    }
    if (ok)
    {
        Log(std::string("Disk control: tray ") + (ejected ? "opened" : "closed"));
    }
    else
    {
        LogWarning(std::string("Disk control: core refused to ") + (ejected ? "open" : "close") + " the tray");
    }
    return ok;
}

bool EnvironmentHandler::SetDiskImageIndex(uint32_t index)
{
    bool ok = false;
    if (m_disk_control_ext_callback.set_image_index)
    {
        ok = GuardCore("set_image_index", [&] { return m_disk_control_ext_callback.set_image_index(index); });
    }
    else if (m_disk_control_callback.set_image_index)
    {
        ok = GuardCore("set_image_index", [&] { return m_disk_control_callback.set_image_index(index); });
    }
    else
    {
        LogWarning("Disk control: core has no set_image_index");
        return false;
    }
    if (ok)
    {
        Log("Disk control: image index " + std::to_string(index) + " of " + std::to_string(GetDiskImageCount()) +
            " selected");
    }
    else
    {
        LogWarning("Disk control: core refused image index " + std::to_string(index) + " (" +
                   std::to_string(GetDiskImageCount()) + " images)");
    }
    return ok;
}

bool EnvironmentHandler::ReplaceDiskImage(uint32_t index, const std::string& path)
{
    // Disc cores are need_fullpath, so a path-only game info suffices (this is
    // what RetroArch's "Load New Disc" sends for such cores).
    // Native separators, as the content path at load (NativeContentPath).
    const std::string core_path = Xenu::NativeContentPath(path);
    retro_game_info info = {core_path.c_str(), nullptr, 0, nullptr};
    // A machine started with no disk (from a cartridge, a tape, or nothing) has an
    // empty image list, and a core refuses to replace an index it does not have:
    // add the slot first, as RetroArch's "Append Disc" does.
    const uint32_t count = GetDiskImageCount();
    // An empty path takes the disk out of that index (a core with a drive per index
    // empties the drive and keeps the entry). An index the list does not have holds
    // nothing to take out: never append one for it.
    if (path.empty() && index >= count)
    {
        Log("Disk control: image " + std::to_string(index) + " of " + std::to_string(count) +
            " is not there, so there is nothing to take out");
        return true;
    }
    if (index >= count)
    {
        const retro_add_image_index_t add = m_disk_control_ext_callback.add_image_index
                                                ? m_disk_control_ext_callback.add_image_index
                                                : m_disk_control_callback.add_image_index;
        if (!add || !GuardCore("add_image_index", [&] { return add(); }))
        {
            LogWarning("Disk control: no image " + std::to_string(index) + " of " + std::to_string(count) +
                       " and the core added none for " + path);
            return false;
        }
        index = GetDiskImageCount() - 1;
        Log("Disk control: added image " + std::to_string(index) + " (the list had " + std::to_string(count) + ")");
    }
    bool ok = false;
    if (m_disk_control_ext_callback.replace_image_index)
    {
        ok = GuardCore("replace_image_index",
                       [&] { return m_disk_control_ext_callback.replace_image_index(index, &info); });
    }
    else if (m_disk_control_callback.replace_image_index)
    {
        ok =
            GuardCore("replace_image_index", [&] { return m_disk_control_callback.replace_image_index(index, &info); });
    }
    else
    {
        LogWarning("Disk control: core has no replace_image_index");
        return false;
    }
    if (ok)
    {
        m_slot_paths[index] = path;
        Log("Disk control: image " + std::to_string(index) + " replaced with " + path);
    }
    else
    {
        LogWarning("Disk control: core refused to replace image " + std::to_string(index) + " with " + path);
    }
    return ok;
}

bool EnvironmentHandler::AttachUnitImage(const std::string& unit, const std::string& path, bool select_first)
{
    const uint32_t count = GetDiskImageCount();
    auto it = m_unit_images.find(unit);
    const bool known = it != m_unit_images.end() && it->second < count;
    if (path.empty())
    {
        if (!known)
        {
            return true; // nothing of this unit's is in the core
        }
        if (!SetDiskImageIndex(it->second))
        {
            return false;
        }
        // Open only this unit's slot. A list already open was opened on another
        // slot, and the core acts only on a change: close it here first.
        if (GetDiskEjected())
        {
            SetDiskEjected(false);
        }
        const bool ok = SetDiskEjected(true);
        Log("Disk control: " + unit + "'s image " + std::to_string(it->second) + " taken out");
        return ok;
    }
    // A medium already in a slot (this unit's disk put back after a tape emptied the
    // drives, the image the machine booted) is selected there. Replacing it again
    // would make VICE drop the slot as a duplicate of itself.
    int64_t found = FindDiskSlot(path);
    if (select_first)
    {
        return AttachDriveImage(unit, path, found);
    }
    if (found < 0)
    {
        // Only the last slot is replaced: VICE frees a slot's path before a dupe check
        // that reads every slot but the last, so replacing an earlier one reads a null
        // path and crashes. An earlier slot of this unit's is left; a new one is added.
        const bool reuse = known && it->second + 1 == count;
        // ReplaceDiskImage appends a slot for an index past the end.
        if (!ReplaceDiskImage(reuse ? it->second : count, path))
        {
            return false;
        }
        if (reuse)
        {
            found = it->second;
        }
        else if (GetDiskImageCount() == count + 1)
        {
            found = count;
        }
        else if ((found = FindDiskSlot(path)) < 0)
        {
            // The core folded the new slot into one it had and we cannot tell which.
            LogWarning("Disk control: the core kept no slot of its own for " + path);
            return false;
        }
    }
    const uint32_t index = uint32_t(found);
    m_unit_images[unit] = index;
    if (!SetDiskImageIndex(index))
    {
        return false;
    }
    // Open and close on this unit's own slot: what the core takes out is this
    // unit's previous medium (if any), and the new one goes in.
    SetDiskEjected(true);
    const bool ok = SetDiskEjected(false);
    LogOK("Disk control: " + unit + " holds " + path + " (image " + std::to_string(index) + ")");
    return ok;
}

bool EnvironmentHandler::AttachDriveImage(const std::string& unit, const std::string& path, int64_t found)
{
    const uint32_t count = GetDiskImageCount();
    auto it = m_unit_images.find(unit);
    const bool known = it != m_unit_images.end() && it->second < count;
    // A slot that already holds the medium is taken only if it is this unit's or no unit's (the image the
    // machine booted). Another drive's slot stays that drive's: sharing one, taking either out takes out both.
    if (found >= 0 && !(known && it->second == uint32_t(found)))
    {
        for (const auto& [other, slot] : m_unit_images)
        {
            if (other != unit && slot == uint32_t(found))
            {
                found = -1;
                break;
            }
        }
    }
    const bool replace = found < 0;
    uint32_t target = replace ? (known ? it->second : count) : uint32_t(found);
    if (replace && !known)
    {
        // A new slot: the core appends it, and it is selected before anything is replaced.
        const retro_add_image_index_t add = m_disk_control_ext_callback.add_image_index
                                                ? m_disk_control_ext_callback.add_image_index
                                                : m_disk_control_callback.add_image_index;
        if (!add || !GuardCore("add_image_index", [&] { return add(); }))
        {
            LogWarning("Disk control: the core added no image slot for " + unit);
            return false;
        }
        // Only a single slot appended at the end is surely this unit's. One folded into or reordered among
        // the others could be another drive's, and replacing it would take that drive's medium out.
        const uint32_t now = GetDiskImageCount();
        if (now != count + 1)
        {
            LogWarning("Disk control: the core went from " + std::to_string(count) + " to " + std::to_string(now) +
                       " image slots adding one for " + unit);
            return false;
        }
        target = count;
    }
    // Recorded before the select and replace: a slot they fail on is this unit's to reuse next time, not an
    // empty one left behind with another appended after it.
    m_unit_images[unit] = target;

    // The tray is left as it is when the core allows: opening it while another drive's slot is current would
    // take that drive's medium out (a core that keeps eject state per slot, DOSBox Pure). A core that keeps
    // the libretro contract (select and replace only with the tray open) refuses with it closed: open it then
    // and try again, as RetroArch does, and close it again if the attach still fails.
    bool opened = false;
    const auto open_tray = [&]()
    {
        if (opened || GetDiskEjected() || !SetDiskEjected(true))
        {
            return false;
        }
        opened = true;
        return true;
    };
    bool ok = SetDiskImageIndex(target) || (open_tray() && SetDiskImageIndex(target));
    if (ok && replace)
    {
        ok = ReplaceDiskImage(target, path) || (open_tray() && ReplaceDiskImage(target, path));
    }
    if (!ok)
    {
        if (opened)
        {
            SetDiskEjected(false);
        }
        return false;
    }
    // Open (unless it already is) and close on this unit's own slot: its previous medium comes out and the
    // new one goes in.
    if (!GetDiskEjected())
    {
        SetDiskEjected(true);
    }
    ok = SetDiskEjected(false);
    LogOK("Disk control: " + unit + " holds " + path + " (image " + std::to_string(target) + ", slot selected first)");
    return ok;
}

namespace
{
std::string NormalizedDiskPath(std::string path)
{
    for (char& c : path)
    {
        if (c == '\\')
        {
            c = '/';
        }
#ifdef _WIN32
        c = char(std::tolower(static_cast<unsigned char>(c)));
#endif
    }
    return path;
}
}

int64_t EnvironmentHandler::FindDiskSlot(const std::string& path) const
{
    const std::string want = NormalizedDiskPath(path);
    // VICE converts a .nib to <temp>/<name>.g64 and reports that path.
    std::string g64_name;
    const size_t slash = want.find_last_of('/');
    const std::string name = slash == std::string::npos ? want : want.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && (name.substr(dot) == ".nib" || name.substr(dot) == ".NIB"))
    {
        g64_name = "/" + name.substr(0, dot) + ".g64";
    }
    const uint32_t count = GetDiskImageCount();
    for (uint32_t i = 0; i < count; ++i)
    {
        auto ours = m_slot_paths.find(i);
        if (ours != m_slot_paths.end() && NormalizedDiskPath(ours->second) == want)
        {
            return i;
        }
        if (!m_disk_control_ext_callback.get_image_path)
        {
            continue;
        }
        char buffer[4096] = {};
        if (!GuardCore("get_image_path",
                       [&] { return m_disk_control_ext_callback.get_image_path(i, buffer, sizeof(buffer)); }) ||
            !buffer[0])
        {
            continue;
        }
        const std::string theirs = NormalizedDiskPath(buffer);
        if (theirs == want)
        {
            return i;
        }
        if (!g64_name.empty() && theirs.size() > g64_name.size() &&
            theirs.compare(theirs.size() - g64_name.size(), g64_name.size(), g64_name) == 0)
        {
            return i;
        }
    }
    return -1;
}

// What the state being written or read is for (retro_savestate_context): NORMAL
// for a player's own savestate, ROLLBACK_NETPLAY for everything a netplay
// session serializes, as RetroArch answers. A null pointer asks whether the call
// exists at all.
bool EnvironmentHandler::GetSavestateContext(int* context, Wrapper* instance)
{
    if (!context)
    {
        return true;
    }
    *context = instance->m_savestate_context.load();
    if (!instance->m_savestate_context_asked)
    {
        instance->m_savestate_context_asked = true;
        Log("GetSavestateContext: the core asks what each savestate is for (first answer " + std::to_string(*context) +
            ")");
    }
    return true;
}

bool EnvironmentHandler::GetThrottleState(retro_throttle_state* state)
{
    if (!state)
    {
        return true;
    }

    // RETRO_THROTTLE_NONE carries the rate the frontend is actually calling
    // retro_run at, which here is the core's own declared fps: that figure is
    // the pacing loop's ceiling. A rate of 0 means something else entirely --
    // it is what the unthrottled and frame-stepping modes report -- and a core
    // that sizes its frame budget from this reads it as "unbounded". dosbox_pure
    // divides by it, so a 0 inflated its budget ~70x and drove its cycle
    // governor to the 4,000,000 ceiling at a tenth of real speed.
    state->mode = RETRO_THROTTLE_NONE;
    state->rate = 0.0f;

    if (Wrapper* wrapper = Wrapper::GetCurrentThreadWrapper())
    {
        double fps = wrapper->GetDeclaredFps();
        if (!(fps > 0.0))
        {
            fps = wrapper->m_system_av_info.timing.fps;
        }
        if (fps > 0.0)
        {
            state->rate = static_cast<float>(fps);
        }
    }

    return true;
}

bool EnvironmentHandler::GetClearAllThreadWaitsCb(retro_environment_t* env)
{
    if (env)
    {
        *env = runloop_clear_all_thread_waits;
    }
    return true;
}

namespace
{
// The core calls these on the emulation thread while a pak is being populated.
// frontend_data is the Wrapper that answered, so several cores in one process
// each get their own table rather than sharing one set of globals -- which is
// the whole reason this interface exists.
const char* TransferPakRomTrampoline(void* frontend_data, unsigned port)
{
    return static_cast<Wrapper*>(frontend_data)->TransferPakRomFor(port);
}

const char* TransferPakRamTrampoline(void* frontend_data, unsigned port)
{
    return static_cast<Wrapper*>(frontend_data)->TransferPakRamFor(port);
}

unsigned TransferPakGenerationTrampoline(void* frontend_data, unsigned port)
{
    return static_cast<Wrapper*>(frontend_data)->TransferPakGenerationFor(port);
}

const char* TransferPakRtcTrampoline(void* frontend_data, unsigned port)
{
    return static_cast<Wrapper*>(frontend_data)->TransferPakRtcFor(port);
}
}

bool EnvironmentHandler::GetTransferPakInterface(retro_transfer_pak_interface* iface, Wrapper* instance)
{
    if (!iface || !instance)
    {
        return false;
    }

    // Answered whether or not any pak is seated yet: a port with nothing in it
    // returns NULL and the core treats that exactly as an empty pak, so the
    // core keeps one code path and the frontend can seat a pak mid-game.
    iface->frontend_data = instance;
    iface->get_rom = &TransferPakRomTrampoline;
    iface->get_ram = &TransferPakRamTrampoline;
    iface->generation = &TransferPakGenerationTrampoline;
    iface->get_rtc = &TransferPakRtcTrampoline;
    return true;
}

namespace
{
// Called on whichever thread runs the core's audio batch callback, just before
// the batch it belongs with.
bool ControllerAudioPushTrampoline(void* frontend_data, unsigned location, unsigned port, unsigned index,
                                   const int16_t* data, size_t frames)
{
    Wrapper* instance = static_cast<Wrapper*>(frontend_data);
    // Rollback replay: the main batch is dropped, so this is too.
    if (instance->IsNetplayReplaying())
    {
        return true;
    }
    if (!instance->m_audio_handler)
    {
        return false;
    }
    return instance->m_audio_handler->PushControllerFrames(location, port, index, data, frames);
}

// Any thread; the wrapper copies under its own lock. The old call names a screen
// on a controller only, which is the device interface's CONTROLLER location.
bool ControllerDisplayRefreshTrampoline(void* frontend_data, unsigned port, unsigned index, const uint32_t* pixels,
                                        unsigned width, unsigned height)
{
    return static_cast<Wrapper*>(frontend_data)
        ->StoreDeviceScreen(RETRO_DEVICE_DISPLAY_CONTROLLER, port, index, pixels, width, height);
}

bool DeviceDisplayRefreshTrampoline(void* frontend_data, unsigned location, unsigned port, unsigned index,
                                    const uint32_t* pixels, unsigned width, unsigned height)
{
    return static_cast<Wrapper*>(frontend_data)->StoreDeviceScreen(location, port, index, pixels, width, height);
}
}

bool EnvironmentHandler::GetControllerAudioInterface(retro_controller_audio_interface* iface, Wrapper* instance)
{
    if (!iface || !instance)
    {
        return false;
    }

    iface->interface_version = RETRO_CONTROLLER_AUDIO_INTERFACE_VERSION;
    iface->frontend_data = instance;
    iface->push = &ControllerAudioPushTrampoline;
    return true;
}

bool EnvironmentHandler::GetControllerDisplayInterface(retro_controller_display_interface* iface, Wrapper* instance)
{
    if (!iface || !instance)
    {
        return false;
    }

    iface->interface_version = RETRO_CONTROLLER_DISPLAY_INTERFACE_VERSION;
    iface->frontend_data = instance;
    iface->refresh = &ControllerDisplayRefreshTrampoline;
    instance->NoteControllerScreensOffered();
    return true;
}

bool EnvironmentHandler::GetDeviceDisplayInterface(retro_device_display_interface* iface, Wrapper* instance)
{
    if (!iface || !instance)
    {
        return false;
    }

    iface->interface_version = RETRO_DEVICE_DISPLAY_INTERFACE_VERSION;
    iface->frontend_data = instance;
    iface->refresh = &DeviceDisplayRefreshTrampoline;
    instance->NoteControllerScreensOffered();
    Log("Device display interface: handed to the core (version " +
        std::to_string(RETRO_DEVICE_DISPLAY_INTERFACE_VERSION) + ")");
    return true;
}

namespace
{
// GET_NFC_INTERFACE's calls carry no frontend pointer, so each finds its
// machine as every libretro callback does: the core calls from its emulation
// thread, whose Wrapper is the thread's own.
Wrapper* NfcWrapper()
{
    Wrapper* wrapper = Wrapper::GetCurrentThreadWrapper();
    if (!wrapper)
    {
        LogWarning("NFC reader: called from a thread with no machine on it; answered as no reader");
    }
    return wrapper;
}

bool RETRO_CALLCONV NfcStartScan()
{
    Wrapper* w = NfcWrapper();
    if (!w)
    {
        return false;
    }
    const bool was = w->m_nfc_reader.Scanning();
    w->m_nfc_reader.StartScan();
    if (!was)
    {
        Log("NFC reader: the core scans" + std::string(w->m_nfc_reader.HasTag()
                                                           ? " (" + w->m_nfc_reader.TagPath() + " is on it)"
                                                           : " (nothing on it)"));
        w->EmitSignalOnMainThread("nfc_scanning", godot::Array::make(true));
    }
    return true;
}

void RETRO_CALLCONV NfcStopScan()
{
    Wrapper* w = NfcWrapper();
    if (!w || !w->m_nfc_reader.Scanning())
    {
        return;
    }
    w->m_nfc_reader.StopScan();
    Log("NFC reader: the core stopped scanning");
    w->EmitSignalOnMainThread("nfc_scanning", godot::Array::make(false));
}

retro_nfc_status RETRO_CALLCONV NfcGetStatus()
{
    Wrapper* w = NfcWrapper();
    return w ? w->m_nfc_reader.Status() : RETRO_NFC_STATUS_UNSUPPORTED;
}

bool RETRO_CALLCONV NfcGetTagInfo(retro_nfc_tag_info* info)
{
    Wrapper* w = NfcWrapper();
    // Version 1 is what GetNfcInterface hands out, so the core's struct may end
    // before version 5's caps.
    return w && w->m_nfc_reader.TagInfo(info, 1);
}

int RETRO_CALLCONV NfcRead(unsigned offset, uint8_t* buf, unsigned len)
{
    Wrapper* w = NfcWrapper();
    return w ? w->m_nfc_reader.Read(offset, buf, len) : -1;
}

int RETRO_CALLCONV NfcWrite(unsigned offset, const uint8_t* buf, unsigned len)
{
    Wrapper* w = NfcWrapper();
    if (!w)
    {
        return -1;
    }
    std::string path;
    const int written = w->m_nfc_reader.Write(offset, buf, len, &path);
    if (written < 0)
    {
        LogWarning("NFC reader: a write of " + std::to_string(len) + " bytes at " + std::to_string(offset) +
                   " did not reach the tag (none on the reader, out of range, or the file refused it)");
        return -1;
    }
    LogOK("NFC reader: the core wrote " + std::to_string(written) + " bytes to " + path);
    w->EmitSignalOnMainThread("nfc_tag_written", godot::Array::make(godot::String::utf8(path.c_str())));
    return written;
}
}

bool EnvironmentHandler::GetNfcInterface(retro_nfc_interface* iface)
{
    if (!iface)
    {
        return false;
    }
    const unsigned asked = iface->version;
    if (asked < 1)
    {
        LogWarning("NFC interface: the core asked for version " + std::to_string(asked) + ", which is none");
        return false;
    }
    // Version 1 only: a reader served from a dump has no sources to pick, no
    // hardware to come and go, and no Mifare. Only version 1's pointers are
    // written, because a core's struct is only as long as its own version.
    iface->version = 1;
    iface->start_scan = &NfcStartScan;
    iface->stop_scan = &NfcStopScan;
    iface->get_status = &NfcGetStatus;
    iface->get_tag_info = &NfcGetTagInfo;
    iface->read = &NfcRead;
    iface->write = &NfcWrite;
    Log("NFC interface: handed to the core at version 1 (it asked for " + std::to_string(asked) + ")");
    return true;
}

bool EnvironmentHandler::SetAccessoryInterface(const retro_accessory_interface* iface, Wrapper* instance)
{
    m_accessory_media = {};
    m_accessory_readers.clear();
    if (!iface)
    {
        LogWarning("Accessory interface: the core passed none");
        return false;
    }
    if (iface->interface_version != RETRO_ACCESSORY_INTERFACE_VERSION)
    {
        // A struct this build does not know the shape of is left unread.
        LogWarning("Accessory interface: version " + std::to_string(iface->interface_version) +
                   " refused (this frontend knows " + std::to_string(RETRO_ACCESSORY_INTERFACE_VERSION) + ")");
        if (instance)
        {
            instance->EmitAccessoryReaders();
        }
        return false;
    }

    m_accessory_media = *iface;
    if (iface->readers)
    {
        for (unsigned i = 0; i < iface->num_readers; ++i)
        {
            const retro_accessory_reader& r = iface->readers[i];
            m_accessory_readers.push_back({r.kind, r.port, r.flags, r.name ? r.name : ""});
        }
    }
    std::string list;
    for (const AccessoryReader& r : m_accessory_readers)
    {
        list += (list.empty() ? "" : ", ") + r.name + " (kind " + std::to_string(r.kind) + ", port " +
                (r.port == RETRO_ACCESSORY_PORT_CONSOLE ? std::string("console") : std::to_string(r.port)) +
                ", flags " + std::to_string(r.flags) + ")";
    }
    Log("Accessory interface: " + (m_accessory_readers.empty() ? std::string("no readers") : list) +
        (m_accessory_media.insert ? "" : " -- no insert callback"));
    if (instance)
    {
        instance->EmitAccessoryReaders();
    }
    return true;
}

bool EnvironmentHandler::InsertAccessoryMedia(unsigned reader, const std::string& path)
{
    if (reader >= m_accessory_readers.size() || !m_accessory_media.insert)
    {
        LogWarning("Accessory media: no reader " + std::to_string(reader) + " to take " + path);
        return false;
    }
    return m_accessory_media.insert(reader, path.c_str());
}

bool EnvironmentHandler::RemoveAccessoryMedia(unsigned reader)
{
    if (reader >= m_accessory_readers.size() || !m_accessory_media.remove)
    {
        return false;
    }
    return m_accessory_media.remove(reader);
}

int EnvironmentHandler::AccessoryMediaPresent(unsigned reader) const
{
    if (reader >= m_accessory_readers.size() || !m_accessory_media.is_present)
    {
        return -1;
    }
    return m_accessory_media.is_present(reader) ? 1 : 0;
}
}
