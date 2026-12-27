#include "app/package_paths.h"
#include "recompilation_launcher.h"
#include <algorithm>
#include <stdexcept>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace sgt::host
{
namespace fs = std::filesystem;

const fs::path& cache_directory()
{
    static const auto path = recompilation_launcher::package() / "cache";
    return path;
}

const char* cache_utf8()
{
    static const std::string path = recompilation_launcher::utf8(cache_directory().wstring()) + "/";
    return path.c_str();
}

bool is_redirected_entry(const fs::path& path)
{
#ifdef _WIN32
    std::wstring query = path.wstring();
    std::replace(query.begin(), query.end(), L'/', L'\\');
    while (query.size() > 1 && query.back() == L'\\')
    {
        if (query.size() == 3 && query[1] == L':')
            break;
        query.pop_back();
    }
    if (query.size() >= MAX_PATH && query.size() >= 3 && query[1] == L':' && query[2] == L'\\')
        query = L"\\\\?\\" + query;
    const DWORD attributes = GetFileAttributesW(query.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
        return false;
    WIN32_FIND_DATAW data{};
    const HANDLE find = FindFirstFileW(query.c_str(), &data);
    if (find == INVALID_HANDLE_VALUE)
        return true;
    FindClose(find);
    // Reject only name-surrogate reparse points (symlinks and junctions/mount points).
    // Non-redirecting filters such as OneDrive Cloud Files, WOF compression, or NTFS deduplication stay inside cache.
    return IsReparseTagNameSurrogate(data.dwReserved0) != 0;
#else
    std::error_code ec;
    return fs::is_symlink(path, ec);
#endif
}

void check_cache_tree(const fs::path& root)
{
    auto check = [](const fs::path& path)
    {
        if (is_redirected_entry(path))
            throw std::runtime_error("Redirected cache entry: " + recompilation_launcher::utf8(path.wstring()));
    };
    check(root);
    if (fs::is_directory(root))
        for (const auto& entry : fs::recursive_directory_iterator(root))
            check(entry.path());
}

void migrate_package()
{
    const auto root = recompilation_launcher::package();
    const auto cache = cache_directory();
    check_cache_tree(cache);
    for (const auto* name : {L"assets", L"licenses", L"models", L"runtime", L"shaders", L"tools",
                             L"userdata", L"saves", L"settings.ini", L"controls.txt", L"crash.txt",
                             L"SDL3.dll", L"nvngx_dlss.dll", L"libxess.dll", L"onnxruntime.dll",
                             L"nvngx_dlssd.dll", L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_dx12.dll",
                             L"amd_fidelityfx_vk.dll"})
    {
        const auto source = root / name;
        if (!fs::exists(source))
            continue;
        check_cache_tree(source);
        const auto target = cache / name;
        if (fs::exists(target))
            throw std::runtime_error("Both legacy and cached copies exist: " + recompilation_launcher::utf8(source.wstring()));
        fs::create_directories(cache);
        fs::rename(source, target);
    }
}
}
