#pragma once

#include <string>

namespace ps {

// 用户可自定义项：设置页按“场景显示 / 操控手感 / 窗口与桌面 / 布局与重置”分类。
// 改动即时生效并自动保存到 %LOCALAPPDATA%\PaperSpace\settings.ini。
struct UserSettings {
    // 场景显示
    bool showHint = true;          // 底部操作提示条
    bool showCrosshair = true;     // 3D 中心准星
    bool showRayBeam = true;       // 射线模式光束
    bool showHoverBorder = true;   // 悬停卡片蓝色描边
    // 操控手感
    bool firstPerson = false;      // 第一人称（关闭 = 第三人称魔方主体）
    float mouseSensDeg = 0.06f;    // 度 / 物理像素
    float moveSpeed = 1.0f;        // m/s
    // 窗口与桌面
    bool fixStrayTopmostOnDesktop = true;   // 回桌面时清理异常置顶窗口
    bool keepInTray = true;                 // 回到桌面后保留后台托盘（关闭则直接退出）

    void ResetDefaults();
};

std::wstring UserSettingsPath();
bool LoadUserSettings(UserSettings& s);
bool SaveUserSettings(const UserSettings& s);

}  // namespace ps