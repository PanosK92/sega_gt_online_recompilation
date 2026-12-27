#pragma once
#include <SDL3/SDL.h>
#include "app/graphics_settings.h"
#include "render/frame_generation.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ostream>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <time.h>
#endif
namespace sgt::host
{
// Rolling frame intervals, game and presentation thread CPU execution, and asynchronous hardware
// GPU timestamps. GPU counters are published by our small SDL backend patch.
class FrameStats
{
    SDL_Window* window_;
    SDL_PropertiesID gpu_;
    Uint64 last_present_ = 0, window_start_ = 0, cpu_start_ = 0, cpu_ns_ = 0;
    Uint64 gpu_start_ = 0, gpu_frames_ = 0, frames_ = 0, fg_start_ = 0;
    std::ostream* race_log_ = nullptr;
    Uint64 race_start_ = 0, race_worker_ = 0, race_display_ = 0, race_frames_ = 0;
    struct RaceInterval { Uint64 ns, draws, car_draws; };
    std::vector<RaceInterval> race_intervals_;
    Uint64 last_draw_count_ = 0, last_car_draw_count_ = 0;
    bool starting_grid_ = false;

    struct RenderSample
    {
        Uint64 interval = 0, cpu = 0, gpu = 0;
    };
    RenderSample render_sample_;

public:
    static Uint64 cpu_time()
    {
#ifdef _WIN32
        FILETIME created, exited, kernel, user;
        if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user))
            return 0;
        ULARGE_INTEGER k, u;
        k.LowPart = kernel.dwLowDateTime;
        k.HighPart = kernel.dwHighDateTime;
        u.LowPart = user.dwLowDateTime;
        u.HighPart = user.dwHighDateTime;
        return (k.QuadPart + u.QuadPart) * 100;
#else
        struct timespec ts{};
        if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
            return 0;
        return static_cast<Uint64>(ts.tv_sec) * 1000000000ULL + static_cast<Uint64>(ts.tv_nsec);
#endif
    }

    explicit FrameStats(SDL_Renderer* renderer)
        : window_(SDL_GetRenderWindow(renderer)),
          gpu_(SDL_GetGPUDeviceProperties(SDL_GetGPURendererDevice(renderer)))
    {
    }

    void begin_cpu_profile(std::ostream& log, bool starting_grid = false)
    {
        starting_grid_ = starting_grid;
        race_log_ = &log;
        race_start_ = race_frames_ = 0;
        race_intervals_.clear();
        race_intervals_.reserve(2048);
    }

    bool profile_finished() const { return !race_log_; }

    // Use real presents for scheduling. Frame generation does not buy the
    // game thread any time to record and replay an extra view.
    RenderSample take_render_sample()
    {
        const auto sample = render_sample_;
        render_sample_ = {};
        return sample;
    }

    void presented(Uint64 guest_cpu_ns, Uint64 draw_count = 0, Uint64 car_draw_count = 0)
    {
        const auto display_cpu_ns = cpu_time();
        const auto cpu = guest_cpu_ns + display_cpu_ns;
        const auto now = SDL_GetTicksNS();
        if (race_log_)
        {
            if (!race_start_)
            {
                race_start_ = now;
                race_worker_ = guest_cpu_ns;
                race_display_ = display_cpu_ns;
                last_draw_count_ = draw_count;
                last_car_draw_count_ = car_draw_count;
            }
            else
            {
                ++race_frames_;
                race_intervals_.push_back({now - last_present_, draw_count - last_draw_count_,
                                           car_draw_count - last_car_draw_count_});
                last_draw_count_ = draw_count;
                last_car_draw_count_ = car_draw_count;
                if (now - race_start_ >= (starting_grid_ ? 4000000000ULL : 15000000000ULL))
                {
                    const double divisor = double(race_frames_) * 1e6;
                    std::sort(race_intervals_.begin(), race_intervals_.end(),
                              [](const auto& a, const auto& b) { return a.ns < b.ns; });
                    for (const unsigned percentile : {50u, 95u, 99u, 100u})
                    {
                        const auto& sample = race_intervals_[(race_frames_ * percentile + 99) / 100 - 1];
                        *race_log_ << (starting_grid_ ? "Grid" : "Race") << " present interval p" << percentile
                                   << " " << sample.ns / 1e6 << " ms, " << sample.draws << " guest draws, "
                                   << sample.car_draws << " indexed car submissions.\n";
                    }
                    *race_log_ << (starting_grid_ ? "Grid" : "Race") << " CPU per presented frame: game thread "
                               << (guest_cpu_ns - race_worker_) / divisor << " ms, presentation thread "
                               << (display_cpu_ns - race_display_) / divisor << " ms over "
                               << race_frames_ << " frames.\n" << std::flush;
                    race_log_ = nullptr;
                }
            }
        }
        const auto elapsed = Uint64(SDL_GetNumberProperty(gpu_, "sgt.gpu.elapsed_ns", 0));
        const auto presents = Uint64(SDL_GetNumberProperty(gpu_, "sgt.gpu.presents", 0));
        const auto fg_now = frame_generation::generated_frames();
        if (!last_present_)
        {
            last_present_ = window_start_ = now;
            cpu_start_ = cpu;
            gpu_start_ = elapsed;
            gpu_frames_ = presents;
            fg_start_ = fg_now;
            return;
        }
        last_present_ = now;
        cpu_ns_ = cpu - cpu_start_;
        ++frames_;
        if (now - window_start_ < 500000000)
            return;
        render_sample_ = {(now - window_start_) / frames_, cpu_ns_ / frames_, 0};
        const Uint64 fg_generated = fg_now - fg_start_;
        const Uint64 displayed_frames = frames_ + fg_generated;
        const double window_s = double(now - window_start_) / 1e9;
        const double displayed_fps = double(displayed_frames) / window_s;
        const double frame_ms = double(now - window_start_) / double(displayed_frames) / 1e6;
        const double cpu_ms = double(cpu_ns_) / double(frames_) / 1e6;
        char fg_tag[32]{};
        if (fg_generated > 0)
            std::snprintf(fg_tag, sizeof(fg_tag), " (%s x%.3g)", frame_generation::active_name(),
                          std::round(double(displayed_frames) / double(frames_) * 10.0) / 10.0);
        char title[192];
        if (SDL_GetBooleanProperty(gpu_, "sgt.gpu.timing", false) && presents > gpu_frames_)
        {
            render_sample_.gpu = (elapsed - gpu_start_) / (presents - gpu_frames_);
            const double gpu_ms =
                double(elapsed - gpu_start_) / double(presents - gpu_frames_) / 1e6;
            std::snprintf(
                title, sizeof(title),
                "Sega GT Online \xE2\x80\x94 %.0f FPS%s - %.2f ms (CPU %.2f ms, GPU %.2f ms)",
                displayed_fps, fg_tag, frame_ms, cpu_ms, gpu_ms);
        }
        else
            std::snprintf(
                title, sizeof(title),
                "Sega GT Online \xE2\x80\x94 %.0f FPS%s - %.2f ms (CPU %.2f ms, GPU n/a)",
                displayed_fps, fg_tag, frame_ms, cpu_ms);
        if (window_)
            SDL_SetWindowTitle(window_, title);
        static const bool log_telemetry = SDL_getenv("SGT_LOG_TELEMETRY") != nullptr;
        if (log_telemetry)
        {
            std::printf("TELEMETRY: %s\n", title);
            std::fflush(stdout);
        }
        window_start_ = now;
        frames_ = 0;
        cpu_start_ = cpu;
        gpu_start_ = elapsed;
        gpu_frames_ = presents;
        fg_start_ = fg_now;
    }

    void report() const
    {
        if (window_)
            std::printf("FRAME TELEMETRY: %s\n", SDL_GetWindowTitle(window_));
        std::printf("GPU TIMESTAMPS: supported=%d, completed presents=%lld, elapsed ns=%lld.\n",
                    int(SDL_GetBooleanProperty(gpu_, "sgt.gpu.timing", false)),
                    static_cast<long long>(SDL_GetNumberProperty(gpu_, "sgt.gpu.presents", 0)),
                    static_cast<long long>(SDL_GetNumberProperty(gpu_, "sgt.gpu.elapsed_ns", 0)));
        if (frame_generation::active())
            std::printf("%s FRAME GENERATION: active=1, generated frames=%llu.\n", frame_generation::active_name(),
                        static_cast<unsigned long long>(frame_generation::generated_frames()));
    }
};
} // namespace sgt::host
