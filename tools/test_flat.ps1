# 平面墙 + 主体版本验收：初始第三人称 / 前进 / 第一人称 / 悬停缩放 / 拖动 / 升降 / 归位
param([string]$Phase = "all")

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class InpF {
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, int data, UIntPtr extra);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
}
"@
[InpF]::SetProcessDPIAware() | Out-Null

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
function KeyDown([byte]$vk) { [InpF]::keybd_event($vk, 0, 0, [UIntPtr]::Zero) }
function KeyUp([byte]$vk)   { [InpF]::keybd_event($vk, 0, 2, [UIntPtr]::Zero) }
function Tap([byte]$vk) { KeyDown $vk; Start-Sleep -Milliseconds 60; KeyUp $vk }
function MoveBy([int]$dx, [int]$dy) { [InpF]::SetCursorPos(1920 + $dx, 1080 + $dy) | Out-Null }
function StartApp() {
    Remove-Item $log -ErrorAction SilentlyContinue
    $p = Start-Process $exe -PassThru
    Start-Sleep -Milliseconds 3000
    return $p
}

if ($Phase -eq "all" -or $Phase -eq "main") {
    $p = StartApp
    Shot "flat_a_initial.png"                       # 第三人称：主体标记点 + 准星正对中心卡片

    # 前进 0.6 s
    KeyDown 0x26; Start-Sleep -Milliseconds 600; KeyUp 0x26; Start-Sleep -Milliseconds 300
    Shot "flat_b_forward.png"

    # V → 第一人称
    Tap 0x56; Start-Sleep -Milliseconds 400
    Shot "flat_c_firstperson.png"
    Tap 0x56; Start-Sleep -Milliseconds 300      # 回第三人称

    # R 重置卡片，滚轮 +2 格缩放悬停卡片（1.1^2 = 1.21）
    Tap 0x52; Start-Sleep -Milliseconds 300
    for ($i = 0; $i -lt 2; $i++) { [InpF]::mouse_event(0x0800, 0, 0, 120, [UIntPtr]::Zero); Start-Sleep -Milliseconds 70 }
    Start-Sleep -Milliseconds 400
    Shot "flat_d_zoom.png"

    # 左键拖动：左 30px（yaw -1.8°）+ 下 40px（pitch -2.4°）
    [InpF]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 120
    MoveBy -30 40; Start-Sleep -Milliseconds 150
    MoveBy 0 30;   Start-Sleep -Milliseconds 150
    [InpF]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 500
    Shot "flat_e_drag.png"

    # 升降：Ctrl 0.3 s，Alt 0.2 s
    KeyDown 0x11; Start-Sleep -Milliseconds 300; KeyUp 0x11; Start-Sleep -Milliseconds 150
    KeyDown 0x12; Start-Sleep -Milliseconds 200; KeyUp 0x12; Start-Sleep -Milliseconds 1200

    Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 300
    "---- main phase log ----"
    Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[cam\]|\[zoom\]|\[drag\]|\[view\]|\[scene\]|\[front\]' }
}

if ($Phase -eq "all" -or $Phase -eq "enter") {
    $p = StartApp
    Tap 0x0D; Start-Sleep -Milliseconds 800             # Enter 归位（准星开场就在中心卡上）
    Shot "flat_f_activated.png"
    KeyDown 0x11; KeyDown 0x12; Start-Sleep -Milliseconds 80
    Tap 0x20; Start-Sleep -Milliseconds 100
    KeyUp 0x12; KeyUp 0x11; Start-Sleep -Milliseconds 900
    Shot "flat_g_reopen.png"
    Start-Sleep -Milliseconds 300
    Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 300
    "---- enter phase log ----"
    Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[activate\]|\[input\]|shell toggled|\[cam\]' }
}