@echo off
chcp 65001 >nul
setlocal
rem 双击即可：关闭并带"关掉原生遮挡检测"的参数重启浏览器，多桌面也能持续出画面
rem 用法：浏览器场景模式.cmd            默认 Edge
rem      浏览器场景模式.cmd chrome      Chrome
rem      浏览器场景模式.cmd quark       Quark
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0tools\scene_browser.ps1" -App "%~1"
echo.
pause
