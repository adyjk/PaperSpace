param(
    [string]$App = 'edge',                 # edge | chrome | quark | brave | vivaldi | 任意可执行文件路径
    [string]$UserDataDir = '',              # 可选：指定独立配置目录（测试用）
    [switch]$NoRestart                      # 只打印将要执行的命令
)

$ErrorActionPreference = 'Stop'

function Resolve-Browser([string]$name) {
    # 1) 直接给了路径
    if ($name -match '[\\/]' -and (Test-Path -LiteralPath $name)) { return $name }
    # 2) 注册表 App Paths
    $keys = @{
        'edge'    = 'msedge.exe'
        'chrome'  = 'chrome.exe'
        'quark'   = 'Quark.exe'
        'brave'   = 'brave.exe'
        'vivaldi' = 'vivaldi.exe'
    }
    $exe = $keys[$name.ToLower()]
    if ($exe) {
        foreach ($root in @('HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\App Paths', 'HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\App Paths')) {
            $p = Join-Path $root $exe
            if (Test-Path $p) {
                $cand = (Get-ItemProperty $p).'(default)'
                if ($cand -and (Test-Path -LiteralPath $cand)) { return $cand }
            }
        }
        if ($name -match '^edge$') { return "C:\Program Files (x86)\Microsoft\Edge\Application\msedge.exe" }
    }
    throw "找不到浏览器：$name（可传可执行文件完整路径）"
}

$exe = Resolve-Browser $App
$procName = [System.IO.Path]::GetFileNameWithoutExtension($exe)

# Chromium 的「原生窗口遮挡检测」会让被遮挡 / 不在当前虚拟桌面上的窗口停止渲染，
# 于是抓帧只能拿到定格画面。这个开关把检测关掉，窗口即使看不见也继续出帧。
$flag = '--disable-features=CalculateNativeWinOcclusion'
$args = @($flag)
if ($UserDataDir) { $args += "--user-data-dir=$UserDataDir" }
$args += '--restore-last-session'     # 重启后把上次的标签页/窗口恢复回来
$args += '--new-window'

if ($NoRestart) {
    Write-Output ("将执行： `"$exe`" " + ($args -join ' '))
    return
}

$running = Get-Process -Name $procName -ErrorAction SilentlyContinue
if ($running) {
    $n = ($running | Measure-Object).Count
    Write-Output "[1/2] 正在关闭 $procName（$n 个进程），标签页会被浏览器自动保存……"
    $running | Where-Object { $_.MainWindowHandle -ne 0 } | ForEach-Object { $_.CloseMainWindow() | Out-Null }
    Start-Sleep -Seconds 5
    Get-Process -Name $procName -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
    Start-Sleep -Seconds 2
} else {
    Write-Output "[1/2] $procName 当前没在运行"
}

Write-Output "[2/2] 带场景参数重新启动：$flag"
Start-Process -FilePath $exe -ArgumentList $args
Start-Sleep -Seconds 3
$now = Get-Process -Name $procName -ErrorAction SilentlyContinue
if ($now) { Write-Output "已启动 $procName，进程数 $((($now | Measure-Object).Count))。" } else { Write-Output "启动失败，请检查浏览器路径。" }
