#pragma once
#include <filesystem>

namespace sgt::host
{
int create_frontend_shortcut(bool steam, bool show_dialog);
void verify_frontend_shortcuts(const std::filesystem::path& directory);
} // namespace sgt::host
