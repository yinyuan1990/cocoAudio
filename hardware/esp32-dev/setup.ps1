[Console]::OutputEncoding = [Text.Encoding]::UTF8
$root = $PSScriptRoot
Set-Location $root
$Host.UI.RawUI.WindowTitle = '心声 ESP32 开发环境 · 安装'

function Ok($t)   { Write-Host "      $t" -ForegroundColor Green }
function Warn($t) { Write-Host "[警告] $t" -ForegroundColor Yellow }
function Fail($t) { Write-Host "[错误] $t" -ForegroundColor Red; exit 1 }

Write-Host '============================================================'
Write-Host '  心声 ESP32 开发环境 · 一键安装'
Write-Host "  目录：$root"
Write-Host '============================================================'
Write-Host ''

if ($root -match '[^\x20-\x7E]') { Warn '当前路径含中文，编译工具链可能出问题。建议把整个文件夹移到类似 D:\esp32-dev 的纯英文路径。'; Write-Host '' }
if ($root -match ' ')             { Warn '当前路径含空格，建议移到类似 D:\esp32-dev 的无空格路径。'; Write-Host '' }

# ---------- 1. USB 串口驱动 ----------
Write-Host '[1/3] 安装 CP210x USB 串口驱动（需要管理员权限，弹窗请点"是"）...'
$drv = Join-Path $root 'drivers\CP210x'
if (-not (Test-Path (Join-Path $drv 'silabser.inf'))) {
    Expand-Archive -Path (Join-Path $root 'drivers\CP210x_Universal_Windows_Driver.zip') -DestinationPath $drv -Force
}
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
try {
    if ($isAdmin) {
        & pnputil /add-driver "$drv\*.inf" /install *> $null
    } else {
        Start-Process pnputil -ArgumentList "/add-driver `"$drv\*.inf`" /install" -Verb RunAs -Wait -WindowStyle Hidden
    }
    Ok '驱动已安装。'
} catch {
    Warn '未获得管理员权限，驱动跳过。插板子后若识别不了，右键 安装.cmd 选"以管理员身份运行"。'
}
Write-Host ''

# ---------- 2. 自检 ----------
Write-Host '[2/3] 检查编译环境...'
$core = & "$root\acli.cmd" core list 2>$null
if ($core -match 'esp32:esp32') { Ok 'ESP32 板卡包 OK' } else { Fail '板卡包未找到，压缩包可能没解压完整。' }
$libs = & "$root\acli.cmd" lib list 2>$null
if ($libs -match 'WebSockets') { Ok '依赖库 OK' } else { Fail '依赖库缺失。' }
Write-Host ''

# ---------- 3. 试编译 ----------
Write-Host '[3/3] 试编译固件（第一次约 1-3 分钟，验证工具链可用）...'
New-Item -ItemType Directory -Force -Path (Join-Path $root 'build') | Out-Null
& "$root\acli.cmd" compile -b 'esp32:esp32:esp32:PSRAM=enabled,PartitionScheme=min_spiffs,UploadSpeed=921600' `
    --build-path (Join-Path $root 'build\xinsheng_device') --output-dir (Join-Path $root 'build\out') `
    (Join-Path $root 'sketchbook\xinsheng_device') *> (Join-Path $root 'build\compile.log')
if ($LASTEXITCODE -eq 0) { Ok '编译成功，环境可用。' } else { Fail '编译失败，详见 build\compile.log' }

Write-Host ''
Write-Host '============================================================' -ForegroundColor Cyan
Write-Host '  安装完成！接下来：' -ForegroundColor Cyan
Write-Host '  1. 用记事本打开 sketchbook\xinsheng_device\config.h'
Write-Host '     把第 4、5 行改成你的 WiFi 名字和密码（保留双引号）'
Write-Host '  2. 用数据线接上 ESP32 板子'
Write-Host '  3. 双击 upload.cmd 烧录'
Write-Host '  4. 双击 monitor.cmd 看日志'
Write-Host '  详细说明见 README.md'
Write-Host '============================================================' -ForegroundColor Cyan
