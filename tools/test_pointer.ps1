# Step 2.10 验收：左键点卡片 → 场景内指针模式（壳不隐藏、不切真实窗口），鼠标事件转发到卡片窗口；
# ESC：指针模式 → 3D 准星 → 桌面逻辑 → 退出程序
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class InpPtr {
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, int data, UIntPtr extra);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
}
"@
[InpPtr]::SetProcessDPIAware() | Out-Null
$proj = "C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace"
$exe  = "$proj\build\Release\PaperSpace.exe"
$log  = "$proj\build\Release\paperspace.log"
function Tap([byte]$vk) { [InpPtr]::keybd_event($vk,0,0,[UIntPtr]::Zero); Start-Sleep -Milliseconds 60; [InpPtr]::keybd_event($vk,0,2,[UIntPtr]::Zero) }
function Down() { [InpPtr]::mouse_event(0x0002,0,0,0,[UIntPtr]::Zero) }
function Up()   { [InpPtr]::mouse_event(0x0004,0,0,0,[UIntPtr]::Zero) }
function Alive($p) { return -not $p.HasExited }

Remove-Item $log -ErrorAction SilentlyContinue
$p = Start-Process $exe -PassThru; Start-Sleep -Milliseconds 3500
"P0 started alive=$((Alive $p))"

# 1) 3D 准星下左键单击卡片中心 → 进指针模式
Down; Start-Sleep -Milliseconds 60; Up; Start-Sleep -Milliseconds 700
"P1 after 1st click alive=$((Alive $p))"

# 2) 指针模式：在卡片上移动 → 点击（down/up）→ 拖拽 → 滚轮
[InpPtr]::SetCursorPos(1800, 1000) | Out-Null; Start-Sleep -Milliseconds 200
[InpPtr]::SetCursorPos(1840, 1010) | Out-Null; Start-Sleep -Milliseconds 200
[InpPtr]::SetCursorPos(1860, 1015) | Out-Null; Start-Sleep -Milliseconds 200
Down; Start-Sleep -Milliseconds 120
for ($i=0; $i -lt 6; $i++) { [InpPtr]::SetCursorPos((1860 + $i*12), (1015 + $i*6)) | Out-Null; Start-Sleep -Milliseconds 90 }
Up; Start-Sleep -Milliseconds 200
[InpPtr]::mouse_event(0x0800,0,0,120,[UIntPtr]::Zero); Start-Sleep -Milliseconds 300
"P2 pointer ops done alive=$((Alive $p))"

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
$bmp = New-Object System.Drawing.Bitmap 3840, 2160
$g = [System.Drawing.Graphics]::FromImage($bmp)
$g.CopyFromScreen(0,0,0,0,$bmp.Size)
$bmp.Save("$proj\pointer_mode.png")
$g.Dispose(); $bmp.Dispose()

# 3) ESC：指针模式 → 3D 准星（壳仍在、程序仍在）
Tap 0x1B; Start-Sleep -Milliseconds 500
"P3 after ESC#1 (back to 3D crosshair) alive=$((Alive $p))"
# 4) ESC：3D → 桌面逻辑
Tap 0x1B; Start-Sleep -Milliseconds 500
"P4 after ESC#2 (desktop logic) alive=$((Alive $p))"
# 5) ESC：桌面逻辑 → 退出程序
Tap 0x1B; Start-Sleep -Milliseconds 800
"P5 after ESC#3 (quit) alive=$((Alive $p))"
if (Alive $p) { Stop-Process -Id $p.Id -Force }

"---- log ----"
Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[pointer\]|\[exit\]|\[activate\]|\[drag\]' } | Select-Object -First 30