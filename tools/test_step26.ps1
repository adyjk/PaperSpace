# Step 2.6 验收：魔方主体 + 绕主体拖动 + 点击进真实窗口(ESC 返回)
param([string]$Phase = "all")

Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Inp26 {
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, int data, UIntPtr extra);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
}
"@
[Inp26]::SetProcessDPIAware() | Out-Null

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
function Crop([string]$src, [string]$dst, [int]$x, [int]$y, [int]$w, [int]$h) {
    $img = [System.Drawing.Image]::FromFile("$proj\$src")
    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.DrawImage($img, (New-Object System.Drawing.Rectangle 0, 0, $w, $h), (New-Object System.Drawing.Rectangle $x, $y, $w, $h), [System.Drawing.GraphicsUnit]::Pixel)
    $bmp.Save("$proj\$dst", [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose(); $img.Dispose()
}
function Downscale([string]$src, [string]$dst, [int]$w) {
    $img = [System.Drawing.Image]::FromFile("$proj\$src")
    $h = [int]($img.Height * $w / $img.Width)
    $bmp = New-Object System.Drawing.Bitmap $w, $h
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.InterpolationMode = [System.Drawing.Drawing2D.InterpolationMode]::HighQualityBicubic
    $g.DrawImage($img, 0, 0, $w, $h)
    $bmp.Save("$proj\$dst", [System.Drawing.Imaging.ImageFormat]::Png)
    $g.Dispose(); $bmp.Dispose(); $img.Dispose()
}
function KeyDown([byte]$vk) { [Inp26]::keybd_event($vk, 0, 0, [UIntPtr]::Zero) }
function KeyUp([byte]$vk)   { [Inp26]::keybd_event($vk, 0, 2, [UIntPtr]::Zero) }
function Tap([byte]$vk) { KeyDown $vk; Start-Sleep -Milliseconds 60; KeyUp $vk }
function MoveBy([int]$dx, [int]$dy) { [Inp26]::SetCursorPos(1920 + $dx, 1080 + $dy) | Out-Null }
function StartApp() {
    Remove-Item $log -ErrorAction SilentlyContinue
    $p = Start-Process $exe -PassThru
    Start-Sleep -Milliseconds 3000
    return $p
}

$p = StartApp
Shot "s26_a_initial.png"
Crop "s26_a_initial.png" "s26_a_cube.png" 1660 1300 520 480
Start-Sleep -Milliseconds 700

# 等 1.2 s 再截一张，看魔方是否在转（对比两张裁剪）
Start-Sleep -Milliseconds 1200
Shot "s26_a2_cube.png"
Crop "s26_a2_cube.png" "s26_a2_cube_crop.png" 1660 1300 520 480

# 左键长按 + 指针右移 140px(8.4°) / 上移 20px(1.2°) → 卡片绕主体转
[Inp26]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 120
MoveBy 70 -10; Start-Sleep -Milliseconds 120
MoveBy 140 -20; Start-Sleep -Milliseconds 200
Shot "s26_b_drag.png"
[Inp26]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 400

# R 复位
Tap 0x52; Start-Sleep -Milliseconds 400

# 左键单击（不移动）→ 激活真实窗口（原版鼠标）；截屏
[Inp26]::mouse_event(0x0002, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 60
[Inp26]::mouse_event(0x0004, 0, 0, 0, [UIntPtr]::Zero); Start-Sleep -Milliseconds 900
Shot "s26_c_activated.png"
# 退出键 ESC → 回到 3D
Tap 0x1B; Start-Sleep -Milliseconds 900
Shot "s26_d_esc_back.png"
Downscale "s26_c_activated.png" "s26_c_small.png" 1280
Downscale "s26_d_esc_back.png" "s26_d_small.png" 1280

Stop-Process -Id $p.Id -Force; Start-Sleep -Milliseconds 300
"---- step26 log ----"
Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[cam\]|\[drag\]|\[activate\]|\[input\]|\[front\]|\[view\]|\[scene\]|Renderer' }