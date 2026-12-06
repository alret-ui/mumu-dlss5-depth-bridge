# ab_perf.ps1 -- four-point A/B for the depth bridge (run while the game is in a 3D scene)
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\ab_perf.ps1 -Mode baseline|copy|publish|full -Seconds 40
#     baseline : PAUSE + NO_UPLOAD      (pure game, bridge fully off)
#     copy     : NO_PUBLISH + NO_UPLOAD (layer inserts copy+barrier, no CPU publish, no add-on upload)
#     publish  : NO_UPLOAD              (layer copy + CPU publish, no add-on upload)
#     full     : no markers             (whole chain)
# Feed fps is taken only from "600 frames" lines whose timestamp falls inside the measurement window.
param(
    [ValidateSet('baseline', 'copy', 'publish', 'full')][string]$Mode = 'full',
    [int]$Seconds = 40,
    [double]$MinFps = 0,
    [string]$OutFile = '',
    [string]$Root = '',
    [string]$ShimDir = '',
    [string]$FeedLog = ''
)
$ErrorActionPreference = 'Stop'

# ---- paths: parameters > environment variables > safe defaults (no machine-specific literals) ----
if (-not $Root) { $Root = if ($env:DLSS5_WORKSPACE) { $env:DLSS5_WORKSPACE } else { (Get-Location).Path } }
if (-not $ShimDir) { $ShimDir = if ($env:DLSS5_SHIM_DIR) { $env:DLSS5_SHIM_DIR } else { Join-Path $Root '_stage\shim' } }
if (-not $FeedLog) {
    $hyperDir = if ($env:MUMU_HYPERVISOR_DIR) { $env:MUMU_HYPERVISOR_DIR } else { Join-Path ${env:ProgramFiles} 'MuMuVMMVbox\Hypervisor' }
    $FeedLog = Join-Path $hyperDir 'dlss5-feed.log'
}
$root = $Root
$shim = $ShimDir
$feed = $FeedLog
$tmp  = if ($env:DLSS5_TMP_DIR) { $env:DLSS5_TMP_DIR } else { Join-Path $root '_stage\tmp' }
$llog = Join-Path $shim 'vk_shim.log'
$alog = Join-Path $shim 'depth_bridge.log'

function Read-Shared([string]$path) {
    if (-not (Test-Path $path)) { return '' }
    $fs = [System.IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try {
        $sr = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8)
        return $sr.ReadToEnd()
    } finally { $fs.Close() }
}

function Set-Marker([string]$name, [bool]$on) {
    $f = Join-Path $shim $name
    if ($on) { Set-Content -Path $f -Value 'ab' -Encoding ASCII }
    else { Remove-Item $f -Force -ErrorAction SilentlyContinue }
}

$pause = $false; $noPub = $false; $noUp = $false
switch ($Mode) {
    'baseline' { $pause = $true;  $noUp = $true }
    'copy'     { $noPub = $true;  $noUp = $true }
    'publish'  { $noUp  = $true }
    'full'     { }
}
Set-Marker 'PAUSE'      $pause
Set-Marker 'NO_PUBLISH' $noPub
Set-Marker 'NO_UPLOAD'  $noUp

Start-Sleep -Seconds 6       # markers propagate (layer ~32 submits, add-on 64 frames)
$start = Get-Date
Start-Sleep -Seconds $Seconds
$end = Get-Date

$feedTxt = Read-Shared $feed
$logTxt  = Read-Shared $llog

$feedLines = ($feedTxt -split "`r?`n") | Where-Object { $_ -match '\d\d:\d\d:\d\d\.\d+ +\[' }
$win = @()
foreach ($ln in $feedLines) {
    $m = [regex]::Match($ln, '^(\d\d):(\d\d):(\d\d)\.\d+')
    if (-not $m.Success) { continue }
    $t = $start.Date.AddHours([int]$m.Groups[1].Value).AddMinutes([int]$m.Groups[2].Value).AddSeconds([int]$m.Groups[3].Value)
    if ($t -ge $start.AddSeconds(8) -and $t -le $end.AddSeconds(3)) { $win += $ln }
}

$lines = @()
$lines += "=== AB $Mode ($Seconds s)  $($start.ToString('HH:mm:ss')) -> $($end.ToString('HH:mm:ss')) ==="
$lines += '--- feed 600 frames (inside window) ---'
$lines += ($win | Where-Object { $_ -match '600 frames' })
$lines += '--- feed depth probes (last 2) ---'
$lines += ($win | Where-Object { $_ -match 'Depth probe' } | Select-Object -Last 2)
$lines += '--- layer stats ---'
$lines += (($logTxt -split "`r?`n") | Where-Object { $_ -match 'shm ' } | Select-Object -Last 2)
$lines += '--- layer markers ---'
$lines += (($logTxt -split "`r?`n") | Where-Object { $_ -match 'PAUSE |NO_PUBLISH ' } | Select-Object -Last 4)
$lines += ''

$txt = ($lines -join "`r`n")

# M5 performance gate: minimum fps among the "600 frames" lines inside the window.
$fpsVals = @()
foreach ($ln in $win) {
    $mm = [regex]::Match($ln, '\((\d+(?:\.\d+)?) fps\)')
    if ($mm.Success) { $fpsVals += [double]$mm.Groups[1].Value }
}
$minVal = $null
$maxVal = $null
if ($fpsVals.Count -gt 0) {
    $minVal = ($fpsVals | Measure-Object -Minimum).Minimum
    $maxVal = ($fpsVals | Measure-Object -Maximum).Maximum
}
$gate = 'SKIP'
if ($MinFps -gt 0) {
    if ($null -eq $minVal) { $gate = 'FAIL(no 600-frame line in window)' }
    elseif ($minVal -ge $MinFps) { $gate = 'PASS' }
    else { $gate = 'FAIL' }
}
$txt += ("`r`nPERF GATE: fps_min={0} fps_max={1} threshold={2} => {3}" -f $minVal, $maxVal, $MinFps, $gate)

Write-Host $txt
Add-Content -Path (Join-Path $tmp ('ab_' + $Mode + '.txt')) -Value $txt -Encoding UTF8
if ($OutFile) {
    $dir = Split-Path -Parent $OutFile
    if ($dir -and -not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($OutFile, ($txt + "`r`n"), $enc)
    Write-Host "PERF_OUT=$OutFile"
}
if ($gate -eq 'FAIL' -or $gate -like 'FAIL*') { exit 1 }
