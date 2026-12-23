# ESC 两段式退出验收：
#   A: 3D 中 ESC → 桌面逻辑（进程仍在），再 ESC → 退出程序
#   B: 左键点卡片 → 真实窗口（桌面逻辑，进程仍在），ESC → 退出十字键/仍为桌面逻辑（进程仍在），再 ESC → 退出程序
Add-Type @"
using System;
using System.Runtime.InteropServices;
public static class InpEsc {
    [DllImport("user32.dll")] public static extern void keybd_event(byte vk, byte scan, uint flags, UIntPtr extra);
    [DllImport("user32.dll")] public static extern void mouse_event(uint flags, int dx, int dy, int data, UIntPtr extra);
}
"@
$proj = "C:\Users\Administrator\Doubao\chats\2026-12-23\new-chat-1\PaperSpace"
$exe  = "$proj\build\Release\PaperSpace.exe"
$log  = "$proj\build\Release\paperspace.log"
function Tap([byte]$vk) { [InpEsc]::keybd_event($vk,0,0,[UIntPtr]::Zero); Start-Sleep -Milliseconds 60; [InpEsc]::keybd_event($vk,0,2,[UIntPtr]::Zero) }
function Alive($p) { return -not $p.HasExited }

"==== A: 3D 中 ESC 两段 ===="
Remove-Item $log -ErrorAction SilentlyContinue
$p = Start-Process $exe -PassThru; Start-Sleep -Milliseconds 3000
Tap 0x1B; Start-Sleep -Milliseconds 500
"A1 after 1st ESC alive=$((Alive $p))"
Tap 0x1B; Start-Sleep -Milliseconds 700
"A2 after 2nd ESC alive=$((Alive $p))"
if (Alive $p) { Stop-Process -Id $p.Id -Force }
Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[exit\]|\[activate\]' }

"==== B: 点卡片进真实窗口，ESC 两段 ===="
Remove-Item $log -ErrorAction SilentlyContinue
$p = Start-Process $exe -PassThru; Start-Sleep -Milliseconds 3000
[InpEsc]::mouse_event(0x0002,0,0,0,[UIntPtr]::Zero); Start-Sleep -Milliseconds 60
[InpEsc]::mouse_event(0x0004,0,0,0,[UIntPtr]::Zero); Start-Sleep -Milliseconds 700
"B0 after click alive=$((Alive $p))"
Tap 0x1B; Start-Sleep -Milliseconds 500
"B1 after 1st ESC alive=$((Alive $p))"
Tap 0x1B; Start-Sleep -Milliseconds 700
"B2 after 2nd ESC alive=$((Alive $p))"
if (Alive $p) { Stop-Process -Id $p.Id -Force }
Get-Content $log -Encoding UTF8 | Where-Object { $_ -match '\[exit\]|\[activate\]' }