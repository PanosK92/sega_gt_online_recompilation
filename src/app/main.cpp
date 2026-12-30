#define SDL_MAIN_HANDLED
#include "app/auto_updater.h"
#include "app_version.h"
#include "app/crash_report.h"
#include "xbox/disc.h"
#include "xbox/runtime.h"
#include "render/xbox_graphics.h"
#include "render/frame_generation.h"
#include "input/xbox_input.h"
#include "qol/paint_studio.h"
#include "qol/photo_mode.h"
#include "qol/xbox_qol.h"
#include "input/game_input.h"
#include "render/inferred_materials.h"
#include "app/launcher_adapter.h"
#include "app/frontend_shortcuts.h"
#include "app/package_paths.h"
#include "app/runtime_bundle.h"
#include "audio/music_folder.h"
#include "recompilation_launcher.h"
#include <SDL3/SDL_main.h>
#include <chrono>
#include <exception>
#include <fstream>
#include <future>
#include <iostream>
#include <mutex>
#ifdef _WIN32
#include <shellapi.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace host = sgt::host;
namespace rl = recompilation_launcher;

namespace
{
struct SdlLogBridge
{
    std::ostream* log = nullptr;
    SDL_LogOutputFunction previous = nullptr;
    void* previous_userdata = nullptr;
    std::mutex mutex;
    unsigned written = 0;

    static const char* priority_name(SDL_LogPriority priority)
    {
        switch (priority)
        {
        case SDL_LOG_PRIORITY_WARN: return "WARN";
        case SDL_LOG_PRIORITY_ERROR: return "ERROR";
        case SDL_LOG_PRIORITY_CRITICAL: return "CRITICAL";
        default: return "INFO";
        }
    }

    static void SDLCALL callback(void* userdata, int category, SDL_LogPriority priority, const char* message)
    {
        auto* self = static_cast<SdlLogBridge*>(userdata);
        if (self->previous)
        {
            self->previous(self->previous_userdata, category, priority, message);
        }
        if (priority >= SDL_LOG_PRIORITY_WARN && self->log && message)
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            if (self->written < 200)
            {
                ++self->written;
                (*self->log) << "[SDL " << priority_name(priority) << " cat=" << category << "] " << message << '\n' << std::flush;
                if (self->written == 200)
                {
                    (*self->log) << "[SDL] Further SDL log messages suppressed.\n" << std::flush;
                }
            }
        }
    }

    explicit SdlLogBridge(std::ostream& target) : log(&target)
    {
        SDL_GetLogOutputFunction(&previous, &previous_userdata);
        SDL_SetLogOutputFunction(&SdlLogBridge::callback, this);
    }

    ~SdlLogBridge()
    {
        SDL_SetLogOutputFunction(previous, previous_userdata);
    }
};

bool run(const host::PcSettings& settings, std::ostream& log, bool verify_materials, bool verify_input, bool calibrate,
         const std::string& focus_control = {})
{
    host::ensure_runtime_bundle();
    const auto& cache = host::cache_directory();
#ifdef _WIN32
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_USER_DIRS) ||
        !AddDllDirectory(cache.c_str()) ||
        !LoadLibraryExW((cache / "SDL3.dll").c_str(), nullptr,
                        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS))
        throw std::runtime_error("Cannot load the cached SDL3 runtime");
#endif
    std::filesystem::current_path(cache);
    SDL_SetMainReady();
    SdlLogBridge sdl_log_bridge(log);
    const char* local_players = SDL_getenv("SGT_CHECK_LOCAL_PLAYERS");
    const auto* verify_camera_env = SDL_getenv("SGT_VERIFY_GAMEPLAY_CAMERA");
    const bool verify_camera = verify_camera_env != nullptr;
    const bool delayed_camera = verify_camera && std::string_view(verify_camera_env) == "delayed";
    if (local_players || verify_camera) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    // Enable DualSense extended HID reports so adaptive triggers and fine haptics work over both USB and Bluetooth.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "1");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD | SDL_INIT_HAPTIC))
        throw std::runtime_error(SDL_GetError());
    struct QuitSDL { ~QuitSDL() { SDL_Quit(); } } quit_sdl;
    if (calibrate)
    {
        std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> w(
            SDL_CreateWindow("Sega GT Online \u2014 Wheel Calibration", 960, 720, SDL_WINDOW_RESIZABLE), SDL_DestroyWindow);
        if (!w) throw std::runtime_error(SDL_GetError());
        std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> r(SDL_CreateRenderer(w.get(), nullptr), SDL_DestroyRenderer);
        if (!r || !SDL_SetRenderLogicalPresentation(r.get(), 640, 480, SDL_LOGICAL_PRESENTATION_LETTERBOX))
            throw std::runtime_error(SDL_GetError());
        host::apply_wheel_settings(settings.graphics.wheel);
        host::GameInput input;
        const auto mode = SDL_getenv("SGT_VERIFY_WHEEL_SETUP");
        host::run_wheel_setup(r.get(), input, settings.graphics.wheel, focus_control, mode ? SDL_atoi(mode) : 0);
        return false;
    }
    if (verify_input)
    {
        verify_xbox_input(log);
        return false;
    }
    const auto& graphics = settings.graphics;
    host::apply_wheel_settings(graphics.wheel);
    const bool hidden_window = verify_materials || SDL_getenv("SGT_HIDDEN_WINDOW") != nullptr;
    const auto [width, height] = host::logical_size(graphics.aspect_ratio);
    constexpr int window_width = 960;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("Sega GT Online", window_width, (window_width * height + width / 2) / width,
                         hidden_window ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE), SDL_DestroyWindow);
    if (!window) throw std::runtime_error(SDL_GetError());
    if (!hidden_window && graphics.window_mode != "windowed")
    {
        if (!host::apply_window_mode(window.get(), graphics.window_mode))
            std::fprintf(stderr, "Cannot apply display mode '%s': %s\n", graphics.window_mode.c_str(), SDL_GetError());
    }
    struct FrameGenGuard
    {
        ~FrameGenGuard()
        {
            host::frame_generation::uninstall_hooks();
        }
    } frame_gen_guard;
    std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer(
        graphics.create_renderer(window.get()), SDL_DestroyRenderer);
    if (!renderer) throw std::runtime_error(SDL_GetError());
    struct FrameGenShutdown
    {
        ~FrameGenShutdown()
        {
            host::frame_generation::begin_shutdown();
        }
    } frame_gen_shutdown;
    struct D3D12CrashGuard
    {
        ~D3D12CrashGuard()
        {
            if (std::uncaught_exceptions() > 0)
            {
                host::capture_d3d12_diagnostics();
            }
            host::set_crash_d3d12_device(nullptr);
        }
    } d3d12_crash_guard;
    if (verify_materials)
    {
        host::verify_inferred_material_registry();
        return false;
    }
    std::array<SDL_JoystickID, 4> test_pads{};
    struct FeedbackProbe { bool rumble = false, pedals = false; } probe;
    if (local_players || verify_camera)
    {
        const int count = local_players ? SDL_atoi(local_players) : 1;
        if (count < (local_players ? 2 : 1) || count > 4) throw std::runtime_error("Expected two to four local players");
        SDL_VirtualJoystickDesc desc{};
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.name = "Sega GT local race verification";
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        if (verify_camera)
        {
            desc.vendor_id = 0x054c;
            desc.product_id = 0x0ce6;
            desc.userdata = &probe;
            desc.Rumble = [](void* p, Uint16 low, Uint16 high) {
                if (high || low) static_cast<FeedbackProbe*>(p)->rumble = true;
                return true;
            };
            desc.SendEffect = [](void* p, const void* data, int size) {
                const auto* packet = static_cast<const Uint8*>(data);
                if (size == 47 && packet[0] == 12 && packet[10] != 5) static_cast<FeedbackProbe*>(p)->pedals = true;
                return true;
            };
        }
        for (int i = 0; i < count; ++i)
            if (!(test_pads[i] = SDL_AttachVirtualJoystick(&desc))) throw std::runtime_error(SDL_GetError());
    }
    if (verify_camera)
    {
        char* mapping = SDL_GetGamepadMappingForID(test_pads[0]);
        if (!mapping) throw std::runtime_error(SDL_GetError());
        std::string config(mapping);
        SDL_free(mapping);
        const auto type = config.find("type:");
        if (type != std::string::npos) config.erase(type, config.find(',', type) - type + 1);
        config += ",type:ps5,";
        if (!SDL_SetGamepadMapping(test_pads[0], config.c_str())) throw std::runtime_error(SDL_GetError());
    }
    host::GameInput input(test_pads);
    if (verify_camera && !delayed_camera && !SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(test_pads[0]), SDL_GAMEPAD_AXIS_RIGHTX, 23000))
        throw std::runtime_error(SDL_GetError());
    if (verify_camera)
    {
        if (!input.gamepad(0) || SDL_GetGamepadType(input.gamepad(0)) != SDL_GAMEPAD_TYPE_PS5 ||
            (!delayed_camera && !SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(test_pads[0]), SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 24000)))
            throw std::runtime_error("Virtual DualSense pedal setup failed");
    }
    const bool automated_run = verify_camera || SDL_getenv("SGT_VERIFY_QUICK_RACE") ||
                               SDL_getenv("SGT_VERIFY_CAREER") || SDL_getenv("SGT_CAPTURE_MENU") ||
                               SDL_getenv("SGT_QUIT_AFTER_MS");
    XboxQol xbox_qol(renderer.get(), automated_run);
    xbox_qol.christmas_mode = graphics.gameplay.christmas_mode;
    xbox_qol.unlock_everything = graphics.gameplay.unlock_everything;
    xbox_qol.unlimited_money = graphics.gameplay.unlimited_money;
    xbox_qol.unlocked_season = graphics.gameplay.unlocked_season;
    host::PhotoMode photo_mode(renderer.get(), automated_run);
    host::PaintStudio paint_studio;
    paint_studio.attach_renderer(renderer.get());
    xbox_qol.paint_studio = &paint_studio;
    XboxInput xbox_input(input, renderer.get(), verify_camera);
    xbox_input.qol = &xbox_qol;
    xbox_input.photo_mode = &photo_mode;
    xbox_input.paint_studio = &paint_studio;
    xbox_input.sample();
    XboxGraphics xbox_graphics(renderer.get());
    xbox_graphics.qol = &xbox_qol;
    xbox_graphics.photo_mode = &photo_mode;
    xbox_graphics.paint_studio = &paint_studio;
    std::atomic_bool quit{false};
    std::atomic_int difficulty{graphics.gameplay.ai_difficulty};
    std::atomic_int extra_laps{graphics.gameplay.race_extra_laps};
    std::atomic<RaceCheat> race_cheat{RaceCheat::inactive};
    auto game = std::async(std::launch::async, [&] {
        try
        {
            run_xbox(settings.iso, log, quit, XboxEntry::startup, graphics.aspect_ratio != host::AspectRatio::standard_4_3,
                    &xbox_graphics, &xbox_input, settings.skip_intro, &difficulty, &extra_laps,
                    settings.developer_cheats ? &race_cheat : nullptr, settings.system_link_peer, settings.console_language);
            xbox_graphics.submit_draws();
        }
        catch (const std::exception& error)
        {
            host::capture_fatal_exception_context(error.what());
            xbox_graphics.cancel_draws();
            log << "Xbox execution stopped: " << error.what() << '\n' << std::flush;
            throw;
        }
    });
    bool feedback_seen = false;
    Uint64 next_wheel_poll = 0;
    while (game.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
    {
        // SDL wakes this wait for input and for the game thread's presentation
        // callbacks. Wheel calibration also needs a refresh when input is idle.
        const Uint64 before_wait = SDL_GetTicksNS();
        const int timeout_ms = next_wheel_poll > before_wait
            ? int((next_wheel_poll - before_wait + 999999) / 1000000) : 0;
        SDL_Event event;
        std::array<uint32_t, 4> edges{};
        for (bool pending = SDL_WaitEventTimeout(&event, timeout_ms); pending; pending = SDL_PollEvent(&event))
        {
            if (local_players && (event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) &&
                event.key.key >= SDLK_F5 && event.key.key <= SDLK_F7)
            {
                const auto id = test_pads[1 + event.key.key - SDLK_F5];
                if (id && !SDL_SetJoystickVirtualButton(SDL_GetJoystickFromID(id), SDL_GAMEPAD_BUTTON_SOUTH,
                                                        event.type == SDL_EVENT_KEY_DOWN))
                    throw std::runtime_error(SDL_GetError());
            }
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
                quit.store(true, std::memory_order_relaxed);
            if (settings.developer_cheats && event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
                (event.key.key == SDLK_F9 || event.key.key == SDLK_F10))
            {
                auto expected = RaceCheat::ready;
                race_cheat.compare_exchange_strong(expected, event.key.key == SDLK_F9 ? RaceCheat::finish : RaceCheat::win);
            }
            if (verify_camera && event.type == SDL_EVENT_KEY_UP && (!delayed_camera || event.key.key == SDLK_F8))
            {
                // Return control to the virtual pad after scripted menu navigation.
                auto* pad = SDL_GetJoystickFromID(test_pads[0]);
                const auto previous = SDL_GetJoystickAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX);
                SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX, previous == 23000 ? 23001 : 23000);
            }
            if (event.type == SDL_EVENT_KEY_DOWN &&
                (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) &&
                (event.key.mod & SDL_KMOD_ALT) &&
                !(event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_SHIFT | SDL_KMOD_GUI)))
            {
                if (!event.key.repeat)
                    host::toggle_window_fullscreen(window.get(), renderer.get());
                continue;
            }
            // In the exit dialog K cancels instead of opening Paint Studio.
            const bool exit_prompt = xbox_qol.confirming_exit();
            const bool photo_consumed = !exit_prompt && photo_mode.handle_event(event);
            if (photo_consumed && event.type != SDL_EVENT_KEY_UP &&
                event.type != SDL_EVENT_GAMEPAD_BUTTON_UP &&
                event.type != SDL_EVENT_GAMEPAD_AXIS_MOTION)
            {
                continue;
            }
            const bool paint_consumed = !exit_prompt && paint_studio.handle_event(event, photo_mode.is_active());
            if (paint_consumed && event.type != SDL_EVENT_KEY_UP &&
                event.type != SDL_EVENT_GAMEPAD_BUTTON_UP &&
                event.type != SDL_EVENT_GAMEPAD_AXIS_MOTION)
            {
                continue;
            }
            input.event(event, edges);
            xbox_input.sample();
        }
        const auto now = SDL_GetTicksNS();
        if (now >= next_wheel_poll)
        {
            // A binding or deadzone can change while the physical pedal stays still.
            const auto props = SDL_GetRendererProperties(renderer.get());
            difficulty.store(int(SDL_GetNumberProperty(props, "sgt.ai_difficulty", -1)), std::memory_order_relaxed);
            extra_laps.store(int(SDL_GetNumberProperty(props, "sgt.race_extra_laps", 0)), std::memory_order_relaxed);
            input.refresh_wheel(edges);
            xbox_input.sample();
            if (verify_camera && probe.rumble && probe.pedals && !feedback_seen)
            {
                feedback_seen = true;
                log << "Virtual DualSense received driving rumble and adaptive throttle resistance.\n" << std::flush;
            }
            next_wheel_poll = now + 16000000;
        }
    }
    game.get();
    return xbox_qol.exit_to_desktop;
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv)
#else
int main(int argc, char** argv)
#endif
{
    host::install_crash_report();
    host::finish_pending_update_cleanup(argc, argv);
    std::vector<std::wstring> arg_list;
    arg_list.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i)
    {
#ifdef _WIN32
        arg_list.emplace_back(argv[i] ? argv[i] : L"");
#else
        arg_list.push_back(rl::wide(argv[i] ? argv[i] : ""));
#endif
    }
    std::ofstream log;
    bool running_game = false;
    try
    {
        host::migrate_package();
        const bool launch_ui =
            argc == 1 ||
            (argc == 2 && arg_list[1] == L"--launcher") ||
            (argc >= 3 && arg_list[1] == L"--cleanup-old");
        if (launch_ui)
        {
            host::start_background_update_check();
            const int rc = host::run_launcher();
            host::stop_background_update_check();
            return rc;
        }
        const std::wstring_view command(arg_list[1]);
        if (command == L"--verify-launcher" && argc == 2)
        {
            host::set_crash_dialog_enabled(false);
            return host::verify_launcher();
        }
        if ((command == L"--create-play-shortcut" || command == L"--add-to-steam") &&
            (argc == 2 || (argc == 3 && arg_list[2] == L"--show-result")))
            return host::create_frontend_shortcut(command == L"--add-to-steam", argc == 3);
        if (command == L"--open-music-folder" && argc == 2)
        {
            host::set_crash_dialog_enabled(false);
            host::open_music_folder();
            return 0;
        }
        const bool calibrate = command == L"--wheel-setup";
        const bool verify_materials = command == L"--verify-inferred-materials";
        const bool verify_final = command == L"--verify-champion-final";
        const bool verify_input = command == L"--verify-xbox-input";
        if (verify_materials || verify_final || verify_input)
        {
            host::set_crash_dialog_enabled(false);
        }
        if (command != L"--play" && command != L"--clear-assets-confirmed" && !verify_materials && !verify_final && !verify_input && !calibrate)
            throw std::runtime_error("Expected --play or the shared launcher");
#ifdef _WIN32
        const auto mutex = L"Local\\SgtGameSession_" + std::to_wstring(std::hash<std::string>{}(host::cache_utf8()));
        std::unique_ptr<void, decltype(&CloseHandle)> lock(CreateMutexW(nullptr, FALSE, mutex.c_str()), CloseHandle);
        if (!lock || GetLastError() == ERROR_ALREADY_EXISTS)
            throw std::runtime_error("A game session or cache cleanup is already running");
#else
        struct SessionLock
        {
            int fd = -1;
            explicit SessionLock(const std::filesystem::path& path)
            {
                fd = open(path.c_str(), O_RDWR | O_CREAT, 0600);
                if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) != 0)
                {
                    if (fd >= 0) close(fd);
                    fd = -1;
                }
            }
            ~SessionLock()
            {
                if (fd >= 0) { flock(fd, LOCK_UN); close(fd); }
            }
        };
        const auto lock_path = std::filesystem::temp_directory_path() /
            ("sgt-session-" + std::to_string(std::hash<std::string>{}(host::cache_utf8())) + ".lock");
        SessionLock lock(lock_path);
        if (lock.fd < 0)
            throw std::runtime_error("A game session or cache cleanup is already running");
#endif
        if (command == L"--clear-assets-confirmed")
        {
            if (argc != 2) throw std::runtime_error("Unexpected arguments to clear game cache");
            return host::clear_release_assets();
        }
        std::vector<std::string> overrides;
        std::string focus_control;
        const bool launcher_child = command == L"--play" && argc > 2 && arg_list[2] == L"--launcher-child";
        for (int i = launcher_child ? 3 : 2; i < argc; ++i)
        {
            if (calibrate && arg_list[i] == L"--control" && i + 1 < argc)
            {
                focus_control = rl::utf8(arg_list[++i]);
                continue;
            }
            if (arg_list[i] != L"--set" || ++i == argc)
                throw std::runtime_error("Expected --set section.key=value");
            overrides.push_back(rl::utf8(arg_list[i]));
        }
        auto settings = host::launch_settings(overrides);
        std::filesystem::create_directories(host::cache_directory());
        log.open(host::cache_directory() / "sega_gt_online.log");
        if (!log) throw std::runtime_error("Cannot open the Sega GT Online log");
        if (!verify_materials && !verify_input && !calibrate && !verify_final)
        {
            // Validate the selected disc before opening the game window or marking a crash session.
            XboxDisc disc(settings.iso);
            (void)disc.executable();
        }
        running_game = true;
        if (verify_final)
        {
            const std::atomic_bool quit{false};
            run_xbox(settings.iso, log, quit, XboxEntry::champion_final_check,
                     settings.graphics.aspect_ratio != host::AspectRatio::standard_4_3);
        }
        else if (run(settings, log, verify_materials, verify_input, calibrate, focus_control) && launcher_child)
            return host::exit_to_desktop_code;
        return 0;
    }
    catch (const host::RuntimeBundleError& error)
    {
        constexpr auto download_url = "https://github.com/" SGT_GITHUB_REPO "/releases/latest";
        const std::string message =
            "The Sega GT Online executable is incomplete or damaged.\n\n"
            "Close the launcher and replace only the executable. Keep the cache folder with your saves and settings.\n\n"
            "Download a fresh copy from " + std::string(download_url);
        std::cerr << error.what() << '\n' << message << '\n';
        if (log) log << error.what() << '\n' << message << '\n' << std::flush;
        if (host::is_crash_dialog_enabled())
        {
#ifdef _WIN32
            const auto prompt = rl::wide(message) + L"\n\nOpen the download page now?";
            if (MessageBoxW(nullptr, prompt.c_str(), L"Sega GT Online \u2014 Damaged Download",
                            MB_YESNO | MB_ICONWARNING | MB_SETFOREGROUND) == IDYES)
                ShellExecuteW(nullptr, L"open", rl::wide(download_url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Sega GT Online - Damaged Download",
                                     message.c_str(), nullptr);
#endif
        }
        return 1;
    }
    catch (const XboxDiscError& error)
    {
        std::cerr << error.what() << '\n';
        if (log) log << error.what() << '\n' << std::flush;
        if (host::is_crash_dialog_enabled())
        {
#ifdef _WIN32
            MessageBoxW(nullptr, rl::wide(error.what()).c_str(), L"Sega GT Online \u2014 Unsupported Game Files",
                        MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
#else
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "Sega GT Online - Unsupported Game Files",
                                     error.what(), nullptr);
#endif
        }
        return 1;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        if (log) log << error.what() << '\n';
        if (running_game) host::write_crash_report(std::string("Unhandled exception: ") + error.what() + "\n");
        return 1;
    }
}
