#pragma once
#include "app/package_paths.h"
#include <SDL3/SDL.h>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <cstdio>
#include <string>

namespace sgt::host
{
inline void capture_frame(SDL_Renderer* renderer, const std::filesystem::path& directory,
                          const char* filename)
{
    if (directory.empty())
        return;

    if (SDL_Window* win = SDL_GetRenderWindow(renderer))
    {
        int pw = 0, ph = 0;
        if ((SDL_GetWindowFlags(win) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) ||
            !SDL_GetWindowSizeInPixels(win, &pw, &ph) || pw < 2 || ph < 2)
            return;
    }

    std::filesystem::create_directories(directory);
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> image(
        SDL_RenderReadPixels(renderer, nullptr), SDL_DestroySurface);
    if (!image || !SDL_SaveBMP(image.get(), (directory / filename).u8string().c_str()))
        throw std::runtime_error("Cannot capture frame: " + std::string(SDL_GetError()));
}

inline void capture_requested_photo(SDL_Renderer* renderer)
{
    const auto properties = SDL_GetRendererProperties(renderer);
    if (!SDL_GetBooleanProperty(properties, "sgt.photo_requested", false)) return;
    SDL_SetBooleanProperty(properties, "sgt.photo_requested", false);
    try
    {
        // A verification override stays private to its renderer. Ordinary photos
        // share the existing imported/BMP album and never alter a career save.
        const auto override_directory = SDL_GetStringProperty(properties, "sgt.photo_directory", "");
        const auto base = sgt::host::cache_utf8();
        if (!base) throw std::runtime_error("Cannot locate the photograph directory");
        const auto directory = *override_directory ? std::filesystem::u8path(override_directory)
                                                   : std::filesystem::u8path(base) / "userdata/photos";
        const auto name = "capture-" + std::to_string(SDL_GetTicksNS()) + ".bmp";
        capture_frame(renderer, directory, name.c_str());
        SDL_SetStringProperty(properties, "sgt.last_photo", (directory / name).u8string().c_str());
        std::printf("Photograph saved: %s\n", (directory / name).u8string().c_str());
    }
    catch (const std::exception& error)
    {
        // A readback/storage failure must not terminate an in-progress race.
        SDL_Log("Photograph failed: %s", error.what());
    }
}
} // namespace sgt::host
