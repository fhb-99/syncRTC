param(
    [string]$AdbPath = 'D:\Tools\Android_SDK\platform-tools\adb.exe',
    [string]$Serial = '',
    [string]$OutputDirectory = ''
)
$ErrorActionPreference = 'Stop'
if (-not (Test-Path -LiteralPath $AdbPath)) { throw "未找到 adb：$AdbPath，请用 -AdbPath 指定 Android SDK 中的 adb.exe。" }
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $PSScriptRoot ('../../out/diagnostics/device-logs/' + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
$OutputDirectory = [System.IO.Path]::GetFullPath($OutputDirectory)
New-Item -ItemType Directory -Force -Path $OutputDirectory | Out-Null
$adbArguments = @()
if ($Serial) { $adbArguments = @('-s', $Serial) }
$package = 'org.qtproject.example.apprtc_client'
$devices = & $AdbPath @adbArguments get-state 2>&1
if ($LASTEXITCODE -ne 0 -or "$devices" -notmatch '^device$') { throw "设备未就绪或有多台设备，请检查 USB 调试授权，并在多设备时使用 -Serial。$devices" }

# Debug APK 允许 run-as；按应用实际目录找日志，不读取凭据和其他应用文件。
$paths = & $AdbPath @adbArguments shell run-as $package find files -name 'media-diagnostics.log*' 2>&1
if ($LASTEXITCODE -ne 0) { throw "无法读取应用日志，请先安装并启动本次 Debug APK。$paths" }
$copied = 0
foreach ($entry in $paths) {
    $remote = "$entry".Trim()
    if ($remote -notmatch '^files/[A-Za-z0-9_./-]*media-diagnostics\.log(?:\.[12])?$' -or $remote.Contains('..')) { continue }
    $content = & $AdbPath @adbArguments shell run-as $package cat $remote
    if ($LASTEXITCODE -ne 0) { throw "读取日志失败：$remote" }
    [System.IO.File]::WriteAllLines((Join-Path $OutputDirectory ([System.IO.Path]::GetFileName($remote))), [string[]]$content, [System.Text.UTF8Encoding]::new($false))
    $copied++
}
if ($copied -eq 0) { throw '没有找到日志，请先启动本次 APK 并复现问题。' }
$metadata = @("package=$package", ('collected=' + (Get-Date -Format o)))
$metadata += 'pid=' + (& $AdbPath @adbArguments shell pidof $package)
$metadata += 'model=' + (& $AdbPath @adbArguments shell getprop ro.product.model)
$metadata += 'android=' + (& $AdbPath @adbArguments shell getprop ro.build.version.release)
[System.IO.File]::WriteAllLines((Join-Path $OutputDirectory 'device.txt'), [string[]]$metadata, [System.Text.UTF8Encoding]::new($false))
# 仅保留本诊断标签的 logcat，补充系统日志中进程时间；不导出完整设备日志。
$logcat = & $AdbPath @adbArguments logcat -d -v threadtime 2>&1 | Where-Object { "$_" -match '\[(?:diag|media)-' }
[System.IO.File]::WriteAllLines((Join-Path $OutputDirectory 'diagnostic-logcat.txt'), [string[]]@($logcat), [System.Text.UTF8Encoding]::new($false))
Write-Output "已收集 $copied 个日志文件：$OutputDirectory"
