# 魔方扭动检查：启动后连续截 6 帧魔方区域（间隔 140 ms，跨一次约 0.36 s 的拧层周期）
Add-Type -AssemblyName System.Windows.Forms, System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class Dpi26 { [DllImport("user32.dll")] public static extern bool SetProcessDPIAware(); }
"@
[Dpi26]::SetProcessDPIAware() | Out-Null
$proj = "C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace"
$exe  = "$proj\build\Release\PaperSpace.exe"
$b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
$p = Start-Process $exe -PassThru
Start-Sleep -Milliseconds 2600
for ($i = 0; $i -lt 6; $i++) {
    $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
    $g = [System.Drawing.Graphics]::FromImage($bmp)
    $g.CopyFromScreen($b.Location, [System.Drawing.Point]::Empty, $b.Size)
    $crop = New-Object System.Drawing.Bitmap 520, 520
    $gc = [System.Drawing.Graphics]::FromImage($crop)
    $gc.DrawImage($bmp, (New-Object System.Drawing.Rectangle 0, 0, 520, 520), (New-Object System.Drawing.Rectangle 1660, 1250, 520, 520), [System.Drawing.GraphicsUnit]::Pixel)
    $crop.Save("$proj\rubik_$i.png", [System.Drawing.Imaging.ImageFormat]::Png)
    $gc.Dispose(); $crop.Dispose(); $g.Dispose(); $bmp.Dispose()
    Start-Sleep -Milliseconds 140
}
Stop-Process -Id $p.Id -Force
"rubik shots done ($($b.Width)x$($b.Height))"