#pragma once
#include "xbox/native_services.h"
#include <cstdint>
#include <iosfwd>

class XboxVirtualMemory;

// Serves the songs in music/ through the game's own soundtrack menu and player.
// Without any songs it registers nothing and the original Xbox MUSIC folder (ST.DB) is used.
void install_user_music(XboxVirtualMemory& memory, void (*add_service)(void* context, uint32_t address, XboxPlatformService service),
                        void* context, std::ostream& log);
