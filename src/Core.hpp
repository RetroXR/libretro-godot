#pragma once

#include <libretro.h>

#include <string>

#include "CoreCall.hpp"
#include "Debug.hpp"
#include "DynLib.hpp"

namespace Xenu
{
class Wrapper;
class CallbackTrampolines;

class Core
{
  public:
    Core(const std::string& path);
    ~Core() = default;

    bool Load(CallbackTrampolines* trampolines);
    void Unload();

    const std::string& GetName() const;
    bool GetSupportsNoGame() const;
    bool GetNeedFullpath() const;

    /// What the core calls itself, read from retro_get_system_info at load.
    /// This, not the file name and not a hash of the binary, is the only build
    /// identity two peers on different platforms can compare: the same core
    /// built for win-x64 and android-arm64 shares a library_version and shares
    /// nothing else.
    const std::string& GetLibraryName() const;
    const std::string& GetLibraryVersion() const;
    uint32_t GetApiVersion() const;

    /// Shared by every entry point below and by the callbacks a core hands over (GuardCore).
    CoreFault& Fault() { return m_fault; }
    bool HasFailed() const { return m_fault.Failed(); }

  private:
    CoreFault m_fault; // before the entry points, which hold on to it

  public:
    CoreCall<decltype(&::retro_set_environment)> retro_set_environment{m_fault};
    CoreCall<decltype(&::retro_set_video_refresh)> retro_set_video_refresh{m_fault};
    CoreCall<decltype(&::retro_set_audio_sample)> retro_set_audio_sample{m_fault};
    CoreCall<decltype(&::retro_set_audio_sample_batch)> retro_set_audio_sample_batch{m_fault};
    CoreCall<decltype(&::retro_set_input_poll)> retro_set_input_poll{m_fault};
    CoreCall<decltype(&::retro_set_input_state)> retro_set_input_state{m_fault};
    CoreCall<decltype(&::retro_init)> retro_init{m_fault};
    CoreCall<decltype(&::retro_deinit)> retro_deinit{m_fault};
    CoreCall<decltype(&::retro_api_version)> retro_api_version{m_fault};
    CoreCall<decltype(&::retro_get_system_info)> retro_get_system_info{m_fault};
    CoreCall<decltype(&::retro_get_system_av_info)> retro_get_system_av_info{m_fault};
    CoreCall<decltype(&::retro_set_controller_port_device)> retro_set_controller_port_device{m_fault};
    CoreCall<decltype(&::retro_reset)> retro_reset{m_fault};
    CoreCall<decltype(&::retro_run)> retro_run{m_fault};
    CoreCall<decltype(&::retro_serialize_size)> retro_serialize_size{m_fault};
    CoreCall<decltype(&::retro_serialize)> retro_serialize{m_fault};
    CoreCall<decltype(&::retro_unserialize)> retro_unserialize{m_fault};
    CoreCall<decltype(&::retro_cheat_reset)> retro_cheat_reset{m_fault};
    CoreCall<decltype(&::retro_cheat_set)> retro_cheat_set{m_fault};
    CoreCall<decltype(&::retro_load_game)> retro_load_game{m_fault};
    CoreCall<decltype(&::retro_load_game_special)> retro_load_game_special{m_fault};
    CoreCall<decltype(&::retro_unload_game)> retro_unload_game{m_fault};
    CoreCall<decltype(&::retro_get_region)> retro_get_region{m_fault};
    CoreCall<decltype(&::retro_get_memory_data)> retro_get_memory_data{m_fault};
    CoreCall<decltype(&::retro_get_memory_size)> retro_get_memory_size{m_fault};

    bool SetSupportsNoGame(bool* supports);
    bool GetLibretroPath(const char** path) const;

  private:
    std::string m_name;
    std::string m_path;
    // Empty until the installed core has been copied successfully. Unload must
    // never remove m_path while it still names the user's installed core.
    std::string m_temporary_path;
    void* m_handle = nullptr;
    bool m_supports_no_game = false;
    bool m_need_fullpath = false;
    std::string m_library_name;
    std::string m_library_version;
    uint32_t m_api_version = 0;

    bool LoadHandle();

    template <typename T> bool LoadFunction_(T& function, const char* function_name)
    {
        function.Bind(reinterpret_cast<typename T::Fn>(DynLib_Sym(m_handle, function_name)), function_name);
        if (!function)
        {
            LogError(std::string("Failed to load function: ") + function_name);
            return false;
        }
        return true;
    }
};
}
