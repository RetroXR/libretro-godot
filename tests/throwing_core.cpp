// A libretro core that fails on purpose, for RetroXR/DevTools/cores/core_failure_probe (which says how to build it).
// The content's file name says where: run (the 60th frame), load, reset, state, unload, or good (never).
#include <libretro.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <thread>

#ifdef _WIN32
#define API extern "C" __declspec(dllexport)
#else
#define API extern "C" __attribute__((visibility("default")))
#endif

namespace
{
/// MAME's own two classes, in shape.
class emu_exception : public std::exception
{
};
class emu_fatalerror : public emu_exception
{
  public:
    explicit emu_fatalerror(const char* text) : m_text(text) {}
    const char* what() const noexcept override { return m_text.c_str(); }

  private:
    std::string m_text;
};

retro_environment_t env;
retro_video_refresh_t video;
retro_audio_sample_batch_t audio;
retro_input_poll_t poll;
retro_log_printf_t logger;
std::string mode;
std::string memory(8192, '\x11');
unsigned frames = 0;
uint32_t pixels[64 * 64];
/// Goes on after the failure, as a core's own threads do.
std::thread worker;
std::atomic<bool> quit{false};

void Fail(const char* where)
{
    std::string freed_on_the_way = std::string("TEST CORE: failed in ") + where;
    throw emu_fatalerror(freed_on_the_way.c_str());
}
}

API unsigned retro_api_version()
{
    return RETRO_API_VERSION;
}
API void retro_set_environment(retro_environment_t cb)
{
    env = cb;
    retro_log_callback log = {};
    if (env(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
    {
        logger = log.log;
    }
}
API void retro_set_video_refresh(retro_video_refresh_t cb)
{
    video = cb;
}
API void retro_set_audio_sample(retro_audio_sample_t) {}
API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb)
{
    audio = cb;
}
API void retro_set_input_poll(retro_input_poll_t cb)
{
    poll = cb;
}
API void retro_set_input_state(retro_input_state_t) {}
API void retro_init() {}
API void retro_deinit() {}
API void retro_get_system_info(retro_system_info* info)
{
    std::memset(info, 0, sizeof(*info));
    info->library_name = "Throwing core";
    info->library_version = "1";
    info->valid_extensions = "bin";
    info->need_fullpath = true;
}
API void retro_get_system_av_info(retro_system_av_info* info)
{
    std::memset(info, 0, sizeof(*info));
    info->geometry = {64, 64, 64, 64, 1.0f};
    info->timing = {60.0, 48000.0};
}
API void retro_set_controller_port_device(unsigned, unsigned) {}
API void retro_reset()
{
    if (mode == "reset")
    {
        Fail("reset");
    }
}
API bool retro_load_game(const retro_game_info* game)
{
    const std::string path = game && game->path ? game->path : "";
    const size_t slash = path.find_last_of("/\\");
    mode = path.substr(slash == std::string::npos ? 0 : slash + 1);
    mode = mode.substr(0, mode.find('.'));
    if (mode == "load")
    {
        Fail("load");
    }
    retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
    env(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format);
    worker = std::thread(
        []
        {
            for (int n = 0; !quit; ++n)
            {
                if (logger)
                {
                    logger(RETRO_LOG_DEBUG, "worker %d\n", n);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });
    return true;
}
API bool retro_load_game_special(unsigned, const retro_game_info*, size_t)
{
    return false;
}
API void retro_unload_game()
{
    if (mode == "unload")
    {
        Fail("unload");
    }
    quit = true;
    if (worker.joinable())
    {
        worker.join();
    }
}
API void retro_run()
{
    poll();
    ++frames;
    for (uint32_t& p : pixels)
    {
        p = 0x202020u + frames;
    }
    video(pixels, 64, 64, 64 * 4);
    static int16_t silence[800 * 2];
    audio(silence, 800);
    // A save a good run ends with, and a failed one must not half write.
    memory[0] = static_cast<char>(frames);
    if (mode == "run" && frames == 60)
    {
        Fail("run");
    }
}
API size_t retro_serialize_size()
{
    return 16;
}
API bool retro_serialize(void* data, size_t size)
{
    if (mode == "state")
    {
        Fail("state");
    }
    std::memset(data, 0, size);
    return true;
}
API bool retro_unserialize(const void*, size_t)
{
    return true;
}
API void retro_cheat_reset() {}
API void retro_cheat_set(unsigned, bool, const char*) {}
API unsigned retro_get_region()
{
    return RETRO_REGION_NTSC;
}
API void* retro_get_memory_data(unsigned id)
{
    return id == RETRO_MEMORY_SAVE_RAM ? &memory[0] : nullptr;
}
API size_t retro_get_memory_size(unsigned id)
{
    return id == RETRO_MEMORY_SAVE_RAM ? memory.size() : 0;
}
