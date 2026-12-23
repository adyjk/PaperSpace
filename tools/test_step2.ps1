# Step 2 自动验收脚本：合成键鼠输入驱动 PaperSpace，分阶段截图 + 读日志
param([string]$Phase = "all")

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Inp {
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, int data, UIntPtr extra);
    [DllImport("user32.dll")] public static extern bool GetCursorPos(out POINT p);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    public struct POINT { public int X, Y; }
}
"@
[Inp]::SetProcessDPIAware() | Out-Null

$proj = "C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace"
$exe  = "$proj\build\Release\PaperSpace.exe"
$log  = "$proj\build\Release\paperspace.log"

function Shot([string]$name) {
    $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
    $bmp.Save("$proj\$name", [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose()
}
function KeyDown([byte]$vk) { [Inp]::keybd_event($vk, 0, 0, [UIntPtr]::Zero) }
function KeyUp([byte]$vk)   { [Inp]::keybd_event($vk, 0, 2, [UIntPtr]::Zero) }
function Center() { $p = New-Object Inp+POINT; [Inp]::GetCursorPos([ref]$p) | Out-Null; return $p }
function MoveBy([int]$dx, [int]$dy) {
    # 我们进程的准星每帧把光标拉回屏幕中心；这里把光标挪开一次，下一帧 Poll() 就读到位移
    [Inp]::SetCursorPos(1920 + $dx, 1080 + $dy) | Out-Null
}

function StartApp() {
    Remove-Item $log -ErrorAction SilentlyContinue
    $p = Start-Process $exe -PassThru
    Start-Sleep -Milliseconds 3000
    return $p
}

if ($Phase -eq "all" -or $Phase -eq "move") {
    $p = StartApp
    Shot "step2_a_initial.png"

    # 前进 0.35 s（方向键上）
    KeyDown 0x26; Start-Sleep -Milliseconds 350; KeyUp 0x26; Start-Sleep -Milliseconds 400
    Shot "step2_b_forward.png"

    # Ctrl 上升 0.4 s，Alt 下降 0.25 s
    KeyDown 0x11; Start-Sleep -Milliseconds 400; KeyUp 0x11; Start-Sleep -Milliseconds 150
    KeyDown 0x12; Start-Sleep -Milliseconds 250; KeyUp 0x12; Start-Sleep -Milliseconds 150

    # 右转：15 次 × 25 px → 15 × 1.5° = 22.5°
    for ($i = 0; $i -lt 15; $i++) { MoveBy 25 0; Start-Sleep -Milliseconds 40 }
    Start-Sleep -Milliseconds 400
    Shot "step2_c_look_right.png"

    Start-Sleep -Milliseconds 1200
    Stop-Process -Id $p.Id -Force
    Start-Sleep -Milliseconds 300
    "---- move phase log (cam) ----"
    Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[cam\]|\[input\]|Shell up' }
}

if ($Phase -eq "all" -or $Phase -eq "interact") {
    $p = StartApp
    # 抬头 5.76°（dy = -96 px × 0.06°/px），准星落在第 2 列顶行卡片中心
    MoveBy 0 -96
    Start-Sleep -Milliseconds 500
    # 滚轮 +3 格：卡片缩放 1.1^3 = 1.331
    for ($i = 0; $i -lt 3; $i++) { [Inp]::mouse_event(0x0800, 0, 0, 120, [UIntPtr]::Zero); Start-Sleep -Milliseconds 60 }
    Start-Sleep -Milliseconds 500
    Shot "step2_d_hover_zoom.png"

    # 按住左键拖动：光标向左 40 px（yaw -2.4°）+ 向上 50 px（pitch +3°），卡片沿视平面移动
    [Inp]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 120
    MoveBy -40 -50; Start-Sleep -Milliseconds 120
    MoveBy 0 -40;   Start-Sleep -Milliseconds 120
    [Inp]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 500
    Shot "step2_e_dragged.png"

    Start-Sleep -Milliseconds 800
    Stop-Process -Id $p.Id -Force
    Start-Sleep -Milliseconds 300
    "---- interact phase log ----"
    Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[cam\]|\[zoom\]|\[drag\]|\[activate\]|\[scene\]' }
}

if ($Phase -eq "all" -or $Phase -eq "activate") {
    $p = StartApp
    MoveBy 0 -96
    Start-Sleep -Milliseconds 400
    KeyDown 0x0D; KeyUp 0x0D          # Enter 归位
    Start-Sleep -Milliseconds 800
    Shot "step2_f_activated.png"
    # 再按 Ctrl+Alt+Space 拉起壳
    KeyDown 0x11; KeyDown 0x12; Start-Sleep -Milliseconds 80
    KeyDown 0x20; KeyUp 0x20; Start-Sleep -Milliseconds 120
    KeyUp 0x12; KeyUp 0x11
    Start-Sleep -Milliseconds 900
    Shot "step2_g_reopen.png"
    Start-Sleep -Milliseconds 300
    Stop-Process -Id $p.Id -Force
    Start-Sleep -Milliseconds 300
    "---- activate phase log ----"
    Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[cam\]|\[activate\]|\[input\]|shell toggled' }
}