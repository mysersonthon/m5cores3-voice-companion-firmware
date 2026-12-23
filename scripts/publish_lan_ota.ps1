#Requires -Version 7.4
<#
.SYNOPSIS
    一键构建、发布并校验 M5CoreS3 家庭局域网 OTA 固件到 <YOUR_LAN_SERVER>。
#>
[CmdletBinding()]
param(
    [switch]$BumpPatch,
    [string]$Version,
    [switch]$Build,
    [string]$BuildDir = $env:XIAOZHI_BUILD_DIR,
    [string]$RemoteHost = $(if ($env:XIAOZHI_OTA_HOST) { $env:XIAOZHI_OTA_HOST } else { '<YOUR_LAN_SERVER>' }),
    [string]$RemoteUser = $(if ($env:XIAOZHI_OTA_USER) { $env:XIAOZHI_OTA_USER } else { '<YOUR_SSH_USER>' }),
    [int]$HttpPort = $(if ($env:XIAOZHI_OTA_PORT) { [int]$env:XIAOZHI_OTA_PORT } else { 16688 }),
    [string]$RemoteBinDir = $(if ($env:XIAOZHI_OTA_BIN_DIR) { $env:XIAOZHI_OTA_BIN_DIR } else { '/path/to/xiaozhi-server/data/bin' }),
    [string]$Model = 'm5stack-core-s3',
    [string]$DeviceMac = '<YOUR_DEVICE_MAC>',
    [int]$WaitCacheSeconds = 35
)

$ErrorActionPreference = 'Stop'
$utf8NoBom = [System.Text.UTF8Encoding]::new($false)

$repoRoot = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($BuildDir)) {
    $BuildDir = Join-Path $repoRoot 'build'
}
$cmakePath = Join-Path $repoRoot 'CMakeLists.txt'
if (-not (Test-Path $cmakePath)) {
    throw "未找到 CMakeLists.txt: $cmakePath"
}

$cmakeContent = [System.IO.File]::ReadAllText($cmakePath, $utf8NoBom)
$verMatch = [regex]::Match($cmakeContent, 'set\(\s*PROJECT_VER\s+"([^"]+)"\s*\)')
if (-not $verMatch.Success) {
    throw "无法从 CMakeLists.txt 解析 PROJECT_VER"
}
$currentVer = $verMatch.Groups[1].Value

if ($BumpPatch) {
    $parts = $currentVer.Split('.')
    if ($parts.Count -lt 3 -or -not ($parts[-1] -match '^\d+$')) {
        throw "当前版本号 '$currentVer' 不支持自动递增最后一位补丁号"
    }
    $parts[-1] = ([int]$parts[-1] + 1).ToString()
    $Version = ($parts -join '.')
} elseif (-not $Version) {
    $Version = $currentVer
}

if ($Version -ne $currentVer) {
    $updated = [regex]::Replace(
        $cmakeContent,
        'set\(\s*PROJECT_VER\s+"[^"]+"\s*\)',
        "set(PROJECT_VER `"$Version`")",
        1
    )
    [System.IO.File]::WriteAllText($cmakePath, $updated, $utf8NoBom)
    Write-Host "[OTA] 已更新 PROJECT_VER: $currentVer -> $Version"
} else {
    Write-Host "[OTA] 当前目标版本: $Version"
}

if ($Build) {
    if (-not (Get-Command idf.py -ErrorAction SilentlyContinue)) {
        $idfPath = if ($env:IDF_PATH) { $env:IDF_PATH } else { 'C:\Espressif\esp-idf' }
        $idfTools = if ($env:IDF_TOOLS_PATH) { $env:IDF_TOOLS_PATH } else { 'C:\Espressif\tools' }
        $idfPyEnv = if ($env:IDF_PYTHON_ENV_PATH) { $env:IDF_PYTHON_ENV_PATH } else { 'C:\Espressif\tools\python_env\idf6.1_py3.12_env' }
        $exportPs1 = Join-Path $idfPath 'export.ps1'
        if (-not (Test-Path $exportPs1)) {
            throw "未找到 ESP-IDF 激活脚本: $exportPs1（可通过 `$env:IDF_PATH 指定）"
        }
        $env:IDF_PATH = $idfPath
        $env:IDF_TOOLS_PATH = $idfTools
        $env:IDF_PYTHON_ENV_PATH = $idfPyEnv
        $pyScripts = Join-Path $idfPyEnv 'Scripts'
        if (Test-Path $pyScripts) {
            $env:PATH = "$pyScripts;$env:PATH"
        }
        . $exportPs1 | Out-Null
    }
    Push-Location $repoRoot
    try {
        Write-Host "[OTA] 正在构建 app -> $BuildDir ..."
        & idf.py -B $BuildDir app
        if ($LASTEXITCODE -ne 0) {
            throw "idf.py app 构建失败，退出码 $LASTEXITCODE"
        }
    } finally {
        Pop-Location
    }
}

$binPath = Join-Path $BuildDir 'xiaozhi.bin'
if (-not (Test-Path $binPath)) {
    throw "未找到固件产物: $binPath"
}
$binInfo = Get-Item $binPath
$headerBytes = [System.IO.File]::ReadAllBytes($binPath) | Select-Object -First 4
if ($headerBytes[0] -ne 0xE9) {
    throw "固件头校验失败（首字节=0x$($headerBytes[0].ToString('X2'))，期望 0xE9）：$binPath"
}
$localSize = $binInfo.Length
Write-Host "[OTA] 固件校验通过: $binPath ($localSize bytes, magic=0xE9)"

$remoteFile = "${Model}_${Version}.bin"
$remoteTarget = "${RemoteUser}@${RemoteHost}:${RemoteBinDir}/${remoteFile}"

& ssh -o BatchMode=yes -o ConnectTimeout=8 "${RemoteUser}@${RemoteHost}" "mkdir -p '$RemoteBinDir'"
if ($LASTEXITCODE -ne 0) {
    throw "SSH 连接或创建远端目录失败: ${RemoteUser}@${RemoteHost}"
}

Write-Host "[OTA] 正在上传 $remoteFile 到 $RemoteHost ..."
& scp -o BatchMode=yes -o ConnectTimeout=8 $binPath $remoteTarget
if ($LASTEXITCODE -ne 0) {
    throw "SCP 上传失败: $remoteTarget"
}

$otaUrl = "http://${RemoteHost}:${HttpPort}/xiaozhi/ota/"
$probeBody = @{
    board       = @{ type = $Model }
    application = @{ version = '0.0.1' }
} | ConvertTo-Json -Compress

$headers = @{
    'Device-Id' = $DeviceMac
    'Client-Id' = 'ota-publish-verifier'
}

$deadline = (Get-Date).AddSeconds($WaitCacheSeconds)
$downloadUrl = $null
do {
    $resp = Invoke-RestMethod -Method Post -Uri $otaUrl -Headers $headers -ContentType 'application/json' -Body $probeBody -TimeoutSec 10
    if ($resp.firmware -and $resp.firmware.version -eq $Version -and $resp.firmware.url) {
        $downloadUrl = $resp.firmware.url
        break
    }
    if ((Get-Date) -lt $deadline) {
        Start-Sleep -Seconds 3
    }
} while ((Get-Date) -lt $deadline)

if (-not $downloadUrl) {
    $gotVer = if ($resp.firmware) { $resp.firmware.version } else { '<null>' }
    $gotUrl = if ($resp.firmware) { $resp.firmware.url } else { '<null>' }
    throw "OTA 接口未在 ${WaitCacheSeconds}s 内返回版本 $Version（当前返回 version=$gotVer url=$gotUrl）"
}
Write-Host "[OTA] 接口下发校验通过: version=$Version url=$downloadUrl"

$tmpCheck = [System.IO.Path]::GetTempFileName()
try {
    Invoke-WebRequest -Uri $downloadUrl -OutFile $tmpCheck -TimeoutSec 30 | Out-Null
    $dlInfo = Get-Item $tmpCheck
    if ($dlInfo.Length -ne $localSize) {
        throw "下载包大小不一致: 远端=$($dlInfo.Length), 本地=$localSize"
    }
    $dlFirst = ([System.IO.File]::ReadAllBytes($tmpCheck))[0]
    if ($dlFirst -ne 0xE9) {
        throw "下载包头校验失败: 0x$($dlFirst.ToString('X2'))"
    }
    Write-Host "[OTA] 下载通道实测通过: HTTP 200, size=$($dlInfo.Length) bytes, magic=0xE9"
} finally {
    Remove-Item -Force -ErrorAction SilentlyContinue $tmpCheck
}
