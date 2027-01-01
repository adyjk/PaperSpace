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
    // --profile=xxx 时读写 settings_xxx.ini，避免 dev 实例和正在用的那份互相覆盖配置。
    std::wstring name = L"settings.ini";
    wchar_t profile[64] = {};
    if (GetEnvironmentVariableW(L"PAPERSPACE_PROFILE", profile, 64) > 0 && profile[0]) {
        name = L"settings_";
        name += profile;
        name += L".ini";
    }
    return dir + L"\\" + name;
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

static KeyBinding ReadBinding(const std::wstring& path, const wchar_t* key, const KeyBinding& fallback) {
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"keys", key, L"", buf, 64, path.c_str());
    if (!buf[0]) return fallback;
    unsigned mods = 0, vk = 0;
    if (swscanf_s(buf, L"%u:%u", &mods, &vk) != 2) return fallback;
    if (mods > 7u || vk > kVkUnbound) return fallback;
    if (mods == 0 && vk == 0) return fallback;
    KeyBinding b;
    if (vk == kVkUnbound) {          // 0xFF = 明确解绑（不占任何键），修饰位一并清零
        b.mods = 0;
        b.vk = kVkUnbound;
        return b;
    }
    b.mods = static_cast<uint8_t>(mods);
    b.vk = vk;
    return b;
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
    s.screenshotMode = ReadInt<int>(path, L"display", L"screenshot_mode", d.screenshotMode);
    if (s.screenshotMode == 1) s.screenshotMode = 0;   // 旧版 1 = 场景画面，与新的 0 合并
    if (s.screenshotMode < 0) s.screenshotMode = 0;
    if (s.screenshotMode > 3) s.screenshotMode = 3;
    s.firstPerson = ReadInt<int>(path, L"control", L"first_person", d.firstPerson ? 1 : 0) != 0;
    s.mouseSensDeg = ReadFloat(path, L"control", L"mouse_sens_deg", d.mouseSensDeg);
    s.moveSpeed = ReadFloat(path, L"control", L"move_speed", d.moveSpeed);
    s.rayPointerSpeed = ReadFloat(path, L"control", L"ray_pointer_speed", d.rayPointerSpeed);
    s.rayPointerSmoothMs = ReadFloat(path, L"control", L"ray_pointer_smooth_ms", d.rayPointerSmoothMs);
    s.touchMode = ReadInt<int>(path, L"control", L"touch_mode", d.touchMode) != 0 ? 1 : 0;
    s.moveForward = ReadBinding(path, L"move_forward", d.moveForward);
    s.moveBack = ReadBinding(path, L"move_back", d.moveBack);
    s.moveLeft = ReadBinding(path, L"move_left", d.moveLeft);
    s.moveRight = ReadBinding(path, L"move_right", d.moveRight);
    s.moveUp = ReadBinding(path, L"move_up", d.moveUp);
    s.moveDown = ReadBinding(path, L"move_down", d.moveDown);
    s.exitKey = ReadBinding(path, L"exit_mode", d.exitKey);
    if (s.exitKey.vk == 0) s.exitKey = d.exitKey;   // 退出键必须带主键，不能只绑修饰键
    s.screenshotKey = ReadBinding(path, L"screenshot_key", d.screenshotKey);
    if (s.screenshotKey.vk == 0) s.screenshotKey = d.screenshotKey;   // 截图键同样必须带主键
    s.confineKey = ReadBinding(path, L"confine_key", d.confineKey);
    if (s.confineKey.vk == 0) s.confineKey = d.confineKey;   // 光标限窗键必须带主键
    s.enterCardKey = ReadBinding(path, L"enter_card_key", d.enterCardKey);
    if (s.enterCardKey.vk == 0) s.enterCardKey = d.enterCardKey;
    s.resetLayoutKey = ReadBinding(path, L"reset_layout_key", d.resetLayoutKey);
    if (s.resetLayoutKey.vk == 0) s.resetLayoutKey = d.resetLayoutKey;
    s.toggleViewKey = ReadBinding(path, L"toggle_view_key", d.toggleViewKey);
    if (s.toggleViewKey.vk == 0) s.toggleViewKey = d.toggleViewKey;
    s.modelChatKey = ReadBinding(path, L"model_chat_key", d.modelChatKey);
    if (s.modelChatKey.vk == 0) s.modelChatKey = d.modelChatKey;
    s.sceneToggleKey = ReadBinding(path, L"scene_toggle_key", d.sceneToggleKey);
    if (s.sceneToggleKey.vk == 0) s.sceneToggleKey = d.sceneToggleKey;   // 接管键必须带主键
    s.enterSceneKey = ReadBinding(path, L"enter_scene_key", d.enterSceneKey);
    if (s.enterSceneKey.vk == 0) s.enterSceneKey = d.enterSceneKey;      // 回场景键必须带主键
    s.reloadSceneKey = ReadBinding(path, L"reload_scene_key", d.reloadSceneKey);
    if (s.reloadSceneKey.vk == 0) s.reloadSceneKey = d.reloadSceneKey;   // 重载键必须带主键
    s.hideWallKey = ReadBinding(path, L"hide_wall_key", d.hideWallKey);
    if (s.hideWallKey.vk == 0) s.hideWallKey = d.hideWallKey;            // 收起墙键必须带主键
    s.fixStrayTopmostOnDesktop = ReadInt<int>(path, L"desktop", L"fix_stray_topmost", d.fixStrayTopmostOnDesktop ? 1 : 0) != 0;
    s.suppressOverlay = ReadInt<int>(path, L"desktop", L"suppress_overlay", d.suppressOverlay ? 1 : 0) != 0;
    s.keepInTray = ReadInt<int>(path, L"desktop", L"keep_in_tray", d.keepInTray ? 1 : 0) != 0;
    s.autoTileBrowsers = ReadInt<int>(path, L"desktop", L"tile_browsers", d.autoTileBrowsers ? 1 : 0) != 0;
    s.onlyCurrentDesktop = ReadInt<int>(path, L"desktop", L"only_current_desktop", d.onlyCurrentDesktop ? 1 : 0) != 0;
    s.autoHideWallOffBirthDesktop =
        ReadInt<int>(path, L"desktop", L"auto_hide_wall", d.autoHideWallOffBirthDesktop ? 1 : 0) != 0;
    if (s.mouseSensDeg < 0.02f) s.mouseSensDeg = 0.02f;
    if (s.mouseSensDeg > 0.20f) s.mouseSensDeg = 0.20f;
    if (s.moveSpeed < 0.4f) s.moveSpeed = 0.4f;
    if (s.moveSpeed > 3.0f) s.moveSpeed = 3.0f;
    if (s.rayPointerSpeed < 0.2f) s.rayPointerSpeed = 0.2f;
    if (s.rayPointerSpeed > 3.0f) s.rayPointerSpeed = 3.0f;
    if (s.rayPointerSmoothMs < 0.0f) s.rayPointerSmoothMs = 0.0f;
    if (s.rayPointerSmoothMs > 200.0f) s.rayPointerSmoothMs = 200.0f;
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
    auto putBinding = [&](const wchar_t* key, const KeyBinding& b) {
        wchar_t buf[64] = {};
        swprintf_s(buf, L"%u:%u", static_cast<unsigned>(b.mods), static_cast<unsigned>(b.vk));
        WritePrivateProfileStringW(L"keys", key, buf, path.c_str());
    };
    putInt(L"display", L"show_hint", s.showHint ? 1 : 0);
    putInt(L"display", L"show_crosshair", s.showCrosshair ? 1 : 0);
    putInt(L"display", L"show_ray_beam", s.showRayBeam ? 1 : 0);
    putInt(L"display", L"show_hover_border", s.showHoverBorder ? 1 : 0);
    WritePrivateProfileStringW(L"display", L"screenshot_mode",
                               s.screenshotMode == 3 ? L"3" : (s.screenshotMode == 2 ? L"2" : L"0"),
                               path.c_str());
    putInt(L"control", L"first_person", s.firstPerson ? 1 : 0);
    putFloat(L"control", L"mouse_sens_deg", s.mouseSensDeg);
    putFloat(L"control", L"move_speed", s.moveSpeed);
    putFloat(L"control", L"ray_pointer_speed", s.rayPointerSpeed);
    putFloat(L"control", L"ray_pointer_smooth_ms", s.rayPointerSmoothMs);
    putInt(L"control", L"touch_mode", s.touchMode ? 1 : 0);
    putBinding(L"move_forward", s.moveForward);
    putBinding(L"move_back", s.moveBack);
    putBinding(L"move_left", s.moveLeft);
    putBinding(L"move_right", s.moveRight);
    putBinding(L"move_up", s.moveUp);
    putBinding(L"move_down", s.moveDown);
    putBinding(L"exit_mode", s.exitKey);
    putBinding(L"screenshot_key", s.screenshotKey);
    putBinding(L"confine_key", s.confineKey);
    putBinding(L"enter_card_key", s.enterCardKey);
    putBinding(L"reset_layout_key", s.resetLayoutKey);
    putBinding(L"toggle_view_key", s.toggleViewKey);
    putBinding(L"model_chat_key", s.modelChatKey);
    putBinding(L"scene_toggle_key", s.sceneToggleKey);
    putBinding(L"enter_scene_key", s.enterSceneKey);
    putBinding(L"reload_scene_key", s.reloadSceneKey);
    putBinding(L"hide_wall_key", s.hideWallKey);
    putInt(L"desktop", L"fix_stray_topmost", s.fixStrayTopmostOnDesktop ? 1 : 0);
    putInt(L"desktop", L"suppress_overlay", s.suppressOverlay ? 1 : 0);
    putInt(L"desktop", L"keep_in_tray", s.keepInTray ? 1 : 0);
    putInt(L"desktop", L"tile_browsers", s.autoTileBrowsers ? 1 : 0);
    putInt(L"desktop", L"only_current_desktop", s.onlyCurrentDesktop ? 1 : 0);
    putInt(L"desktop", L"auto_hide_wall", s.autoHideWallOffBirthDesktop ? 1 : 0);
    return true;
}

std::wstring KeyName(uint32_t vk) {
    if (vk == 0) return L"";
    if (vk >= 'A' && vk <= 'Z') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= '0' && vk <= '9') return std::wstring(1, static_cast<wchar_t>(vk));
    if (vk >= VK_F1 && vk <= VK_F24) {
        wchar_t buf[16] = {};
        swprintf_s(buf, L"F%u", static_cast<unsigned>(vk - VK_F1 + 1));
        return buf;
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
        wchar_t buf[16] = {};
        swprintf_s(buf, L"Num%u", static_cast<unsigned>(vk - VK_NUMPAD0));
        return buf;
    }
    switch (vk) {
    case VK_ESCAPE: return L"Esc";
    case VK_SPACE: return L"Space";
    case VK_RETURN: return L"Enter";
    case VK_TAB: return L"Tab";
    case VK_BACK: return L"Backspace";
    case VK_DELETE: return L"Delete";
    case VK_INSERT: return L"Insert";
    case VK_HOME: return L"Home";
    case VK_END: return L"End";
    case VK_PRIOR: return L"PageUp";
    case VK_NEXT: return L"PageDown";
    case VK_LEFT: return L"←";
    case VK_UP: return L"↑";
    case VK_RIGHT: return L"→";
    case VK_DOWN: return L"↓";
    case VK_OEM_1: return L";";
    case VK_OEM_PLUS: return L"=";
    case VK_OEM_COMMA: return L",";
    case VK_OEM_MINUS: return L"-";
    case VK_OEM_PERIOD: return L".";
    case VK_OEM_2: return L"/";
    case VK_OEM_3: return L"`";
    case VK_OEM_4: return L"[";
    case VK_OEM_5: return L"\\";
    case VK_OEM_6: return L"]";
    case VK_OEM_7: return L"'";
    case VK_MULTIPLY: return L"Num*";
    case VK_ADD: return L"Num+";
    case VK_SUBTRACT: return L"Num-";
    case VK_DECIMAL: return L"Num.";
    case VK_DIVIDE: return L"Num/";
    default: break;
    }
    wchar_t buf[32] = {};
    swprintf_s(buf, L"VK 0x%02X", static_cast<unsigned>(vk));
    return buf;
}

std::wstring FormatBinding(const KeyBinding& b) {
    if (IsUnbound(b)) return L"未绑定";
    std::wstring s;
    auto add = [&](const wchar_t* part) {
        if (!s.empty()) s += L" + ";
        s += part;
    };
    if (b.mods & kBindingModCtrl) add(L"Ctrl");
    if (b.mods & kBindingModAlt) add(L"Alt");
    if (b.mods & kBindingModShift) add(L"Shift");
    if (b.vk != 0) {
        const std::wstring k = KeyName(b.vk);
        if (!k.empty()) add(k.c_str());
    }
    return s.empty() ? L"未设置" : s;
}

bool BindingModsMatch(const KeyBinding& b, bool ctrlHeld, bool altHeld, bool shiftHeld) {
    if (IsUnbound(b)) return false;   // 解绑的功能永远不触发，不会被任何修饰键唤醒
    const unsigned cur = (ctrlHeld ? kBindingModCtrl : 0u) |
                         (altHeld ? kBindingModAlt : 0u) |
                         (shiftHeld ? kBindingModShift : 0u);
    if (b.vk == 0) {
        return b.mods != 0 && cur == b.mods;
    }
    if (b.mods == 0) {
        // 普通单键保留 Shift ×3 加速：Shift+W 仍算前进；不把 Ctrl/Alt 混进来。
        return (cur & ~static_cast<unsigned>(kBindingModShift)) == 0;
    }
    return cur == b.mods;
}

}  // namespace ps
