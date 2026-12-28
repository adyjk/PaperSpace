#include "user_settings.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>

namespace ps {

void UserSettings::ResetDefaults() {
    *this = UserSettings{};
}

std::wstring UserSettingsPath() {
    wchar_t base[MAX_PATH] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    std::wstring dir;
    if (n > 0 && n < MAX_PATH) dir.assign(base, n);
    else {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        dir = tmp;
    }
    if (!dir.empty() && dir.back() != L'\\') dir.push_back(L'\\');
    dir += L"PaperSpace";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

template <typename T>
static T ReadInt(const std::wstring& path, const wchar_t* section, const wchar_t* key, T fallback) {
    return static_cast<T>(GetPrivateProfileIntW(section, key, static_cast<INT>(fallback), path.c_str()));
}

static float ReadFloat(const std::wstring& path, const wchar_t* section, const wchar_t* key, float fallback) {
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(section, key, L"", buf, 64, path.c_str());
    if (!buf[0]) return fallback;
    wchar_t* end = nullptr;
    const float v = wcstof(buf, &end);
    if (end == buf) return fallback;
    return v;
}

bool LoadUserSettings(UserSettings& s) {
    const std::wstring path = UserSettingsPath();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        s.ResetDefaults();
        return false;
    }
    UserSettings d;
    s.showHint = ReadInt<int>(path, L"display", L"show_hint", d.showHint ? 1 : 0) != 0;
    s.showCrosshair = ReadInt<int>(path, L"display", L"show_crosshair", d.showCrosshair ? 1 : 0) != 0;
    s.showRayBeam = ReadInt<int>(path, L"display", L"show_ray_beam", d.showRayBeam ? 1 : 0) != 0;
    s.showHoverBorder = ReadInt<int>(path, L"display", L"show_hover_border", d.showHoverBorder ? 1 : 0) != 0;
    s.firstPerson = ReadInt<int>(path, L"control", L"first_person", d.firstPerson ? 1 : 0) != 0;
    s.mouseSensDeg = ReadFloat(path, L"control", L"mouse_sens_deg", d.mouseSensDeg);
    s.moveSpeed = ReadFloat(path, L"control", L"move_speed", d.moveSpeed);
    s.fixStrayTopmostOnDesktop = ReadInt<int>(path, L"desktop", L"fix_stray_topmost", d.fixStrayTopmostOnDesktop ? 1 : 0) != 0;
    s.keepInTray = ReadInt<int>(path, L"desktop", L"keep_in_tray", d.keepInTray ? 1 : 0) != 0;
    if (s.mouseSensDeg < 0.02f) s.mouseSensDeg = 0.02f;
    if (s.mouseSensDeg > 0.20f) s.mouseSensDeg = 0.20f;
    if (s.moveSpeed < 0.4f) s.moveSpeed = 0.4f;
    if (s.moveSpeed > 3.0f) s.moveSpeed = 3.0f;
    return true;
}

bool SaveUserSettings(const UserSettings& s) {
    const std::wstring path = UserSettingsPath();
    auto putInt = [&](const wchar_t* sec, const wchar_t* key, int v) {
        WritePrivateProfileStringW(sec, key, v ? L"1" : L"0", path.c_str());
    };
    auto putFloat = [&](const wchar_t* sec, const wchar_t* key, float v) {
        wchar_t buf[64] = {};
        swprintf_s(buf, L"%.4f", v);
        WritePrivateProfileStringW(sec, key, buf, path.c_str());
    };
    putInt(L"display", L"show_hint", s.showHint ? 1 : 0);
    putInt(L"display", L"show_crosshair", s.showCrosshair ? 1 : 0);
    putInt(L"display", L"show_ray_beam", s.showRayBeam ? 1 : 0);
    putInt(L"display", L"show_hover_border", s.showHoverBorder ? 1 : 0);
    putInt(L"control", L"first_person", s.firstPerson ? 1 : 0);
    putFloat(L"control", L"mouse_sens_deg", s.mouseSensDeg);
    putFloat(L"control", L"move_speed", s.moveSpeed);
    putInt(L"desktop", L"fix_stray_topmost", s.fixStrayTopmostOnDesktop ? 1 : 0);
    putInt(L"desktop", L"keep_in_tray", s.keepInTray ? 1 : 0);
    return true;
}

}  // namespace ps