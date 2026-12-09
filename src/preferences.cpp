// Global import/paste default. Reading old .refs never consults this preference.
#include <windows.h>
#include <string>
#include "board.h"
namespace {
std::wstring preference_file(bool create) {
    wchar_t local[32768];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
    if (!n || n >= 32768) return {};
    std::wstring dir = std::wstring(local) + L"\\SAI2RefBoard";
    if (create && !CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return {};
    return dir + L"\\preferences.ini";
}
}
bool default_fixed_size() {
    const auto path = preference_file(false);
    return !path.empty() && GetPrivateProfileIntW(L"Interaction", L"AllFixed", 0, path.c_str()) == 1;
}
bool save_default_fixed_size(bool on) {
    const auto path = preference_file(true);
    return !path.empty() && WritePrivateProfileStringW(L"Interaction", L"AllFixed", on ? L"1" : L"0", path.c_str());
}
