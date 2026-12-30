// The frontend monitors this process, so keep it alive until the game exits.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <string>

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    std::wstring path(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!length || length >= path.size()) return 1;
    path.resize(length);
    constexpr wchar_t suffix[] = L"_play.exe";
    constexpr size_t suffix_size = sizeof(suffix) / sizeof(wchar_t) - 1;
    if (length <= suffix_size || _wcsicmp(path.c_str() + length - suffix_size, suffix) != 0)
    {
        MessageBoxW(nullptr, L"Keep the original name of the Play executable.", L"Sega GT Online", MB_ICONERROR);
        return 1;
    }
    path.replace(length - suffix_size, suffix_size, L".exe");
    auto command = L"\"" + path + L"\" --play";
    const auto folder = path.substr(0, path.rfind(L'\\') + 1);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(path.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &startup, &process))
    {
        const auto message = L"Cannot start " + path + L".\nKeep the game and its Play executable together.";
        MessageBoxW(nullptr, message.c_str(), L"Sega GT Online", MB_ICONERROR);
        return 1;
    }
    CloseHandle(process.hThread);
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD status = 1;
    GetExitCodeProcess(process.hProcess, &status);
    CloseHandle(process.hProcess);
    return static_cast<int>(status);
}
