<#
  register.ps1 -- 把 vk_depth_shim 注册为 HKLM 隐式层（需要管理员权限）

  背景：MuMu 的 Vulkan 进程是提权的，loader 只扫
        HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers，
        忽略 HKCU 与 VK_LAYER_PATH / VK_LOADER_LAYERS_* 环境变量。

  用法（在 src\vk_depth_shim 下）:
      # 用 build.ps1 生成的 manifest（默认 build\vk_depth_shim.json）
      powershell -ExecutionPolicy Bypass -File .\register.ps1
      # 指定 DLL（自动用 manifest.template.json 生成 <DLL 同目录>\vk_depth_shim.json）
      powershell -ExecutionPolicy Bypass -File .\register.ps1 -DllPath 'D:\path\to\shimdir\vk_depth_shim.dll'
      # 指定已有 manifest
      powershell -ExecutionPolicy Bypass -File .\register.ps1 -Manifest 'D:\path\to\shimdir\vk_depth_shim.json'

  备份：注册前的现有 HKLM 层值会写到 -BaseDir 目录（默认 $env:DLSS5_SHIM_DIR，
        否则 C:\DLSS5DepthShim），便于 unregister.ps1 对照回滚。
#>
[CmdletBinding()]
param(
    [string]$Manifest = '',
    [string]$DllPath = '',
    [string]$BaseDir = $(if ($env:DLSS5_SHIM_DIR) { $env:DLSS5_SHIM_DIR } else { 'C:\DLSS5DepthShim' })
)

$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$key  = 'HKLM:\SOFTWARE\Khronos\Vulkan\ImplicitLayers'

if ($DllPath) {
    if (-not (Test-Path $DllPath)) { throw "DLL 不存在: $DllPath" }
    $dll = (Resolve-Path $DllPath).Path
    $tplPath = Join-Path $here 'manifest.template.json'
    if (-not (Test-Path $tplPath)) { throw "找不到 manifest 模板: $tplPath" }
    $dllJson = $dll -replace '\\', '\\'
    $tpl = Get-Content -Raw $tplPath
    $outManifest = Join-Path (Split-Path -Parent $dll) 'vk_depth_shim.json'
    $tpl.Replace('__DLL_PATH__', $dllJson) | Set-Content -Encoding ASCII -NoNewline $outManifest
    Write-Host "== 已按 -DllPath 生成 manifest: $outManifest"
    if (-not $Manifest) { $Manifest = $outManifest }
}

if (-not $Manifest) { $Manifest = Join-Path $here 'build\vk_depth_shim.json' }
if (-not (Test-Path $Manifest)) { throw "manifest 不存在: $Manifest（先跑 build.ps1，或传 -DllPath/-Manifest）" }
$Manifest = (Resolve-Path $Manifest).Path

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $isAdmin) { throw "需要管理员权限（本会话必须是提权的）" }

New-Item -ItemType Directory -Force -Path $BaseDir | Out-Null

# 1) 备份现有值（文本 + reg 导出）
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$backupTxt = Join-Path $BaseDir "hklm-vulkan-layers-backup-$stamp.txt"
$lines = @("backup $stamp", "[$key]")
if (Test-Path $key) {
    (Get-ItemProperty $key).PSObject.Properties |
        Where-Object { $_.Name -notlike 'PS*' } |
        ForEach-Object { $lines += ("  NAME={0}  DATA={1}" -f $_.Name, $_.Value) }
} else {
    $lines += "  (key did not exist)"
}
Set-Content -Path $backupTxt -Value $lines -Encoding UTF8
& reg.exe export 'HKLM\SOFTWARE\Khronos\Vulkan' (Join-Path $BaseDir "hklm-vulkan-$stamp.reg") /y | Out-Null
Write-Host "== 已备份现有层值: $backupTxt"
Get-Content $backupTxt | ForEach-Object { "   $_" }

# 2) 注册（值名 = manifest 绝对路径，DWORD 0）
if (-not (Test-Path $key)) { New-Item -Path $key -Force | Out-Null }
New-ItemProperty -Path $key -Name $Manifest -Value 0 -PropertyType DWord -Force | Out-Null

Write-Host ""
Write-Host "== 注册后 HKLM ImplicitLayers:"
(Get-ItemProperty $key).PSObject.Properties |
    Where-Object { $_.Name -notlike 'PS*' } |
    ForEach-Object { "   {0}  => {1}" -f $_.Name, $_.Value }

Write-Host ""
Write-Host "提示：换 DLL / 首次注册后必须重启 MuMu 进程（层只在进程启动时加载）。"
Write-Host "      MuMuManager.exe control -v 1 restart   （按实际安装位置调用）"
