# deploy_m3.ps1 -- deploy the cached-staging layer (M4 build) and restart MuMu instance 1
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\deploy_m3.ps1
#   -NoRestart : only copy files (MuMu must already be stopped)
[CmdletBinding()]
param(
    [switch]$NoRestart,
    [string]$Root = '',
    [string]$MumuManager = '',
    [string]$LayerSrc = '',
    [string]$AddonSrc = '',
    [string]$LayerDst = '',
    [string]$AddonDst = '',
    [string]$ShimDir = ''
)
$ErrorActionPreference = 'Stop'

# ---- paths: parameters > environment variables > safe defaults (no machine-specific literals) ----
if (-not $Root) { $Root = if ($env:DLSS5_WORKSPACE) { $env:DLSS5_WORKSPACE } else { (Get-Location).Path } }
if (-not $MumuManager) { $MumuManager = if ($env:MUMU_MANAGER) { $env:MUMU_MANAGER } else { Join-Path ${env:ProgramFiles} 'MuMuVMMVbox\nx_main\MuMuManager.exe' } }
$root     = $Root
$mm       = $MumuManager
$tmp      = if ($env:DLSS5_TMP_DIR) { $env:DLSS5_TMP_DIR } else { Join-Path $root '_stage\tmp' }
if (-not $LayerDst) { $LayerDst = Join-Path $root 'probe\vk_depth_shim\build\vk_depth_shim.dll' }
if (-not $AddonDst) {
    $hyperDir = if ($env:MUMU_HYPERVISOR_DIR) { $env:MUMU_HYPERVISOR_DIR } else { Join-Path ${env:ProgramFiles} 'MuMuVMMVbox\Hypervisor' }
    $AddonDst = Join-Path $hyperDir 'depth_bridge.addon64'
}
if (-not $LayerSrc) { $LayerSrc = Join-Path $tmp 'vk_m8.dll' }
if (-not $AddonSrc) { $AddonSrc = Join-Path $tmp 'depth_bridge_v3.addon64' }
if (-not $ShimDir) { $ShimDir = if ($env:DLSS5_SHIM_DIR) { $env:DLSS5_SHIM_DIR } else { Join-Path $root '_stage\shim' } }

foreach ($p in @($mm, $layerDst, $addonDst, $layerSrc, $addonSrc)) {
    if (-not (Test-Path $p)) { throw "missing: $p" }
}

if (-not $NoRestart) {
    Write-Host '== stopping MuMu instance 1 ...'
    & $mm control -v 1 shutdown | Out-Null
    $deadline = (Get-Date).AddSeconds(90)
    while ((Get-Process MuMuVMMHeadless -ErrorAction SilentlyContinue) -and ((Get-Date) -lt $deadline)) {
        Start-Sleep -Milliseconds 500
    }
    if (Get-Process MuMuVMMHeadless -ErrorAction SilentlyContinue) {
        throw 'MuMuVMMHeadless still running; stop it manually and re-run with -NoRestart'
    }
}

Write-Host '== backup + copy ...'
Copy-Item $layerDst (Join-Path $tmp 'vk_m7_build_backup.dll') -Force
Copy-Item $addonDst (Join-Path $tmp 'depth_bridge_m3_backup.addon64') -Force
Copy-Item $layerSrc $layerDst -Force
Copy-Item $addonSrc $addonDst -Force

$h1 = (Get-FileHash $layerSrc  -Algorithm SHA256).Hash
$h2 = (Get-FileHash $layerDst  -Algorithm SHA256).Hash
$h3 = (Get-FileHash $addonSrc  -Algorithm SHA256).Hash
$h4 = (Get-FileHash $addonDst  -Algorithm SHA256).Hash
if ($h1 -ne $h2) { throw "layer copy mismatch: $h1 vs $h2" }
if ($h3 -ne $h4) { throw "addon copy mismatch: $h3 vs $h4" }
Write-Host "   layer  $h2  ($((Get-Item $layerDst).Length) B)"
Write-Host "   addon  $h4  ($((Get-Item $addonDst).Length) B)"

# DEPTH_SIZE: only accept this depth size, relax draw threshold to 16
Set-Content -Path (Join-Path $ShimDir 'DEPTH_SIZE') -Value '1632x920' -Encoding ASCII
Write-Host '   DEPTH_SIZE marker = 1632x920'

# A/B markers must start absent (full chain on)
foreach ($m in @('PAUSE', 'NO_UPLOAD', 'NO_PUBLISH')) {
    $f = Join-Path $ShimDir $m
    if (Test-Path $f) { Remove-Item $f -Force; Write-Host "   removed marker $m" }
}

if (-not $NoRestart) {
    Write-Host '== launching MuMu instance 1 ...'
    & $mm control -v 1 launch | Out-Null
    $deadline = (Get-Date).AddSeconds(120)
    while (-not (Get-Process MuMuVMMHeadless -ErrorAction SilentlyContinue) -and ((Get-Date) -lt $deadline)) {
        Start-Sleep -Milliseconds 500
    }
    $p = Get-Process MuMuVMMHeadless -ErrorAction SilentlyContinue
    if ($p) { Write-Host "   MuMuVMMHeadless pid=$($p.Id) started at $($p.StartTime)" }
    else    { Write-Host '   WARNING: MuMuVMMHeadless did not appear within 120 s' }
}
Write-Host "== done. Next: enter the 3D scene, then check '$ShimDir\vk_shim.log' for stats lines."
