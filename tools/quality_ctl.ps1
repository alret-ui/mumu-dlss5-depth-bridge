# quality_ctl.ps1 -- live control + verification for the M5 quality stage.
# ASCII-only (PowerShell 5.1 reads BOM-less files as ANSI).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\quality_ctl.ps1 -Action Status
#   ... -Action Set        -Uniforms "DEPTH_USE=2;DEPTH_TOLERANCE=0.05"
#   ... -Action Techniques -Techniques "DLSS5_Feed_Restore=1"
#   ... -Action Dump       -Tag A2_after [-OutDir <dir>]
#   ... -Action Commit
#   ... -Action Revert
#   ... -Action Clean
#   ... -Action InitBaseline
#   ... -Action Wait       -Seconds 12
#
# Marker semantics (implemented in depth_bridge.addon64 v4):
#   UNIFORMS / TECHNIQUES : state markers, reapplied when their text changes.
#                           A "# seq=N" line forces a re-apply; deleting a marker does NOT revert.
#   PRESET_COMMIT / PRESET_RELOAD / UNIFORMS_DUMP : one-shot integers; the add-on deletes them.
#   Revert = clear state markers + PRESET_RELOAD (reload the on-disk preset), then verify the live
#   values against ReShadePreset.ini; if the reload did not take, values are written back explicitly.

param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Status', 'Set', 'Techniques', 'Dump', 'Commit', 'Revert', 'Clean', 'InitBaseline', 'Wait')]
    [string]$Action,
    [string]$Uniforms = '',
    [string]$Techniques = '',
    [string]$Tag = '',
    [string]$OutDir = '',
    [int]$Seconds = 12,
    [string]$Expected = '1950x1098',
    [string]$Python = '',
    [int]$WaitSec = 8,
    [string]$Root = '',
    [string]$ShimDir = '',
    [string]$TmpDir = '',
    [string]$EvidenceDir = '',
    [string]$HypervisorDir = '',
    [string]$MumuManager = ''
)

$ErrorActionPreference = 'Stop'

# ---- paths: parameters > environment variables > safe defaults (no machine-specific literals) ----
if (-not $Root) { $Root = if ($env:DLSS5_WORKSPACE) { $env:DLSS5_WORKSPACE } else { (Get-Location).Path } }
if (-not $ShimDir) { $ShimDir = if ($env:DLSS5_SHIM_DIR) { $env:DLSS5_SHIM_DIR } else { Join-Path $Root '_stage\shim' } }
if (-not $TmpDir) { $TmpDir = if ($env:DLSS5_TMP_DIR) { $env:DLSS5_TMP_DIR } else { Join-Path $Root '_stage\tmp' } }
if (-not $EvidenceDir) { $EvidenceDir = if ($env:DLSS5_EVIDENCE_DIR) { $env:DLSS5_EVIDENCE_DIR } else { Join-Path $Root 'evidence\m5_quality' } }
if (-not $HypervisorDir) { $HypervisorDir = if ($env:MUMU_HYPERVISOR_DIR) { $env:MUMU_HYPERVISOR_DIR } else { Join-Path ${env:ProgramFiles} 'MuMuVMMVbox\Hypervisor' } }
if (-not $MumuManager) { $MumuManager = if ($env:MUMU_MANAGER) { $env:MUMU_MANAGER } else { Join-Path ${env:ProgramFiles} 'MuMuVMMVbox\nx_main\MuMuManager.exe' } }
if (-not $Python) { $Python = if ($env:DLSS5_PYTHON) { $env:DLSS5_PYTHON } else { 'python' } }
$root    = $Root
$hyper   = $HypervisorDir
$shim    = $ShimDir
$tmp     = $TmpDir
$ev      = $EvidenceDir
$addonLog= Join-Path $shim 'depth_bridge.log'
$feedLog = Join-Path $hyper 'dlss5-feed.log'
$preset  = Join-Path $hyper 'ReShadePreset.ini'
$capPy   = Join-Path $PSScriptRoot 'quality_capture.py'
$mUni    = Join-Path $shim 'UNIFORMS'
$mTech   = Join-Path $shim 'TECHNIQUES'
$mCommit = Join-Path $shim 'PRESET_COMMIT'
$mReload = Join-Path $shim 'PRESET_RELOAD'
$mDump   = Join-Path $shim 'UNIFORMS_DUMP'
$statePath = Join-Path $shim 'uniform_state.log'
$baselinePath = Join-Path $tmp 'quality_baseline.txt'
$mumuManager = $MumuManager

function Read-Shared([string]$path) {
    if (-not (Test-Path $path)) { return '' }
    $fs = [System.IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try {
        $sr = New-Object System.IO.StreamReader($fs, [System.Text.Encoding]::UTF8)
        return $sr.ReadToEnd()
    } finally { $fs.Close() }
}

function Write-TextNoBom([string]$path, [string]$text) {
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($path, $text, $enc)
}

function Write-Marker([string]$path, [string]$text) {
    $t = "$path.tmp"
    Write-TextNoBom $t $text
    Move-Item -LiteralPath $t -Destination $path -Force
}

function Get-Seq([string]$path) {
    $cur = 0
    if (Test-Path $path) {
        $t = Read-Shared $path
        $m = [regex]::Match($t, '#\s*seq=(\d+)')
        if ($m.Success) { $cur = [int]$m.Groups[1].Value }
    }
    return $cur
}

function Get-IntMarker([string]$path) {
    if (-not (Test-Path $path)) { return -1 }
    $t = (Read-Shared $path).Trim()
    $v = 0
    if ([int]::TryParse($t, [ref]$v)) { return $v }
    return 0
}

function Get-FileLen([string]$path) {
    if (-not (Test-Path $path)) { return [long]0 }
    return (Get-Item -LiteralPath $path).Length
}

# One-shot markers are deduped by value inside the add-on, so a reused value (1, 2, ...) gets
# ignored after the first use. Epoch-milliseconds keeps values strictly increasing across calls.
function New-OneShotValue {
    $ms = ([DateTime]::UtcNow - [datetime]::new(2026, 1, 1)).TotalMilliseconds
    return [int]($ms % 2000000000)
}

function Tail-After([string]$path, [long]$offset) {
    if (-not (Test-Path $path)) { return '' }
    $fs = [System.IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
    try {
        $len = $fs.Length
        if ($len -le $offset) { return '' }
        $fs.Seek($offset, 'Begin') | Out-Null
        $buf = New-Object byte[] ($len - $offset)
        $fs.Read($buf, 0, $buf.Length) | Out-Null
        return [System.Text.Encoding]::UTF8.GetString($buf)
    } finally { $fs.Close() }
}

function Wait-Tail([string]$path, [long]$offset, [string]$pattern, [int]$sec) {
    $deadline = (Get-Date).AddSeconds($sec)
    while ((Get-Date) -lt $deadline) {
        $tail = Tail-After $path $offset
        if ($tail -match $pattern) { return $true }
        Start-Sleep -Milliseconds 300
    }
    return $false
}

function Normalize-Lines([string]$s) {
    return (($s -split ';') | Where-Object { $_.Trim() -ne '' } | ForEach-Object { $_.Trim() })
}

function Get-PresetUniforms {
    $map = @{}
    if (-not (Test-Path $preset)) { return $map }
    $lines = [System.IO.File]::ReadAllLines($preset)
    $in = $false
    foreach ($ln in $lines) {
        if ($ln -match '^\[(.+)\]$') { $in = ($Matches[1] -eq 'DLSS5_Feed.fx'); continue }
        if ($in -and $ln -match '^([^=]+)=(.+)$') {
            $k = $Matches[1].Trim()
            $v = $Matches[2].Trim()
            if ($v.IndexOf(',') -lt 0 -and $k -notmatch '^Key') { $map[$k] = $v }
        }
    }
    return $map
}

function Get-StateUniforms([string]$path) {
    $map = @{}
    if (-not (Test-Path $path)) { return $map }
    foreach ($ln in [System.IO.File]::ReadAllLines($path)) {
        if ($ln -match '^uniform (\S+) (bool|int|float\d*) (.+)$') {
            $map[$Matches[1]] = @{ type = $Matches[2]; value = $Matches[3] }
        }
    }
    return $map
}

function Compare-Uniforms($presetMap, $stateMap) {
    $bad = @()
    foreach ($k in $presetMap.Keys) {
        if (-not $stateMap.ContainsKey($k)) { $bad += "$k missing-from-state"; continue }
        $pv = [double]$presetMap[$k]
        $sv = [double]$stateMap[$k].value
        if ($stateMap[$k].type -eq 'bool' -or $stateMap[$k].type -eq 'int') {
            if ($pv -ne $sv) { $bad += "$k preset=$pv live=$sv" }
        } else {
            $tol = [math]::Max(1e-5, [math]::Abs($pv) * 1e-4)
            if ([math]::Abs($pv - $sv) -gt $tol) { $bad += "$k preset=$pv live=$sv" }
        }
    }
    return $bad
}

function Invoke-Dump([string]$tag, [string]$dir) {
    $before = Get-FileLen $addonLog
    $v = New-OneShotValue
    Write-Marker $mDump ("$v`r`n")
    if (-not (Wait-Tail $addonLog $before 'remote: state dump' $WaitSec)) {
        Write-Host 'DUMP_FAIL=1 (no "remote: state dump" in depth_bridge.log)'
        return $null
    }
    $tail = Tail-After $addonLog $before
    ($tail -split "`r?`n") | Where-Object { $_ -match 'remote: state dump' } | ForEach-Object { Write-Host $_ }
    $out = if ($dir) { $dir } else { $tmp }
    if (-not (Test-Path $out)) { New-Item -ItemType Directory -Force -Path $out | Out-Null }
    $name = if ($tag) { "uniform_$tag.log" } else { 'uniform_state.log' }
    $dst = Join-Path $out $name
    Copy-Item -LiteralPath $statePath -Destination $dst -Force
    Write-Host "DUMP=$dst"
    return $dst
}

function Invoke-Set {
    if (-not $Uniforms) { throw 'Set needs -Uniforms "NAME=value;NAME=value"' }
    $lines = Normalize-Lines $Uniforms
    if ($lines.Count -eq 0) { throw 'Set: no entries' }
    $before = Get-FileLen $addonLog
    $seq = (Get-Seq $mUni) + 1
    $text = "# seq=$seq`r`n" + (($lines) -join "`r`n") + "`r`n"
    Write-Marker $mUni $text
    $ok = Wait-Tail $addonLog $before ("remote: uniforms seq=" + $seq) $WaitSec
    if (-not $ok) {
        $seq++
        $text = "# seq=$seq`r`n" + (($lines) -join "`r`n") + "`r`n"
        Write-Marker $mUni $text
        $ok = Wait-Tail $addonLog $before ("remote: uniforms seq=" + $seq) $WaitSec
    }
    $tail = Tail-After $addonLog $before
    ($tail -split "`r?`n") | Where-Object { $_ -match '^remote: uniforms|^uniform:' } | ForEach-Object { Write-Host $_ }
    if (-not $ok) { Write-Host 'SET_FAIL=1'; exit 1 }
    Write-Host "SET_OK=1 seq=$seq"
    if ($tail -match 'not found') { Write-Host 'SET_WARN=some uniform names were not found' }
}

function Invoke-Techniques {
    if (-not $Techniques) { throw 'Techniques needs -Techniques "NAME=0|1;..."' }
    $lines = Normalize-Lines $Techniques
    $before = Get-FileLen $addonLog
    $seq = (Get-Seq $mTech) + 1
    $text = "# seq=$seq`r`n" + (($lines) -join "`r`n") + "`r`n"
    Write-Marker $mTech $text
    $ok = Wait-Tail $addonLog $before ("remote: techniques seq=" + $seq) $WaitSec
    if (-not $ok) {
        $seq++
        $text = "# seq=$seq`r`n" + (($lines) -join "`r`n") + "`r`n"
        Write-Marker $mTech $text
        $ok = Wait-Tail $addonLog $before ("remote: techniques seq=" + $seq) $WaitSec
    }
    $tail = Tail-After $addonLog $before
    ($tail -split "`r?`n") | Where-Object { $_ -match '^remote: techniques|^technique:' } | ForEach-Object { Write-Host $_ }
    if (-not $ok) { Write-Host 'TECH_FAIL=1'; exit 1 }
    Write-Host "TECH_OK=1 seq=$seq"
}

function Invoke-Commit {
    if (-not (Test-Path $preset)) { throw "missing preset: $preset" }
    $stamp = Get-Date -Format 'yyyyMMdd-HHmm'
    $bdir = Join-Path $ev 'checkpoints'
    if (-not (Test-Path $bdir)) { New-Item -ItemType Directory -Force -Path $bdir | Out-Null }
    $bak = Join-Path $bdir ("ReShadePreset.bak_$stamp.ini")
    Copy-Item -LiteralPath $preset -Destination $bak -Force
    Write-Host "PRESET_BACKUP=$bak"
    $before = Get-FileLen $addonLog
    $v = New-OneShotValue
    Write-Marker $mCommit ("$v`r`n")
    if (-not (Wait-Tail $addonLog $before ("remote: preset commit value=" + $v) $WaitSec)) {
        Write-Host 'COMMIT_FAIL=1 (no commit log line)'
        exit 1
    }
    $tail = Tail-After $addonLog $before
    ($tail -split "`r?`n") | Where-Object { $_ -match 'remote: preset commit' } | ForEach-Object { Write-Host $_ }
    Start-Sleep -Milliseconds 800
    $p = Read-Shared $preset
    $tech = (($p -split "`r?`n") | Where-Object { $_ -match '^Techniques=' }) -join ''
    $defs = (($p -split "`r?`n") | Where-Object { $_ -match '^PreprocessorDefinitions=' }) -join ''
    Write-Host "PRESET_TECHNIQUES=$tech"
    Write-Host "PRESET_DEFS=$defs"
    if ($tech -match 'DLSS5_Feed_Debug') { Write-Host 'COMMIT_FAIL=1 (Debug technique in Techniques)'; exit 1 }
    if ($defs -notmatch 'RESHADE_DEPTH_INPUT_IS_REVERSED=1') { Write-Host 'COMMIT_FAIL=1 (reversed definition missing)'; exit 1 }
    $diff = Compare-Object ([System.IO.File]::ReadAllLines($bak)) ([System.IO.File]::ReadAllLines($preset))
    if ($diff) {
        Write-Host ('PRESET_DIFF_LINES=' + $diff.Count)
    } else {
        Write-Host 'PRESET_DIFF_LINES=0'
    }
    Remove-Item -LiteralPath $mUni -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $mTech -Force -ErrorAction SilentlyContinue
    Write-Host 'COMMIT_OK=1'
}

function Invoke-Revert {
    $before = Get-FileLen $addonLog
    Remove-Item -LiteralPath $mUni -Force -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $mTech -Force -ErrorAction SilentlyContinue
    $v = New-OneShotValue
    Write-Marker $mReload ("$v`r`n")
    if (-not (Wait-Tail $addonLog $before ("remote: preset reload value=" + $v) $WaitSec)) {
        Write-Host 'REVERT_FAIL=1 (no reload log line)'
        exit 1
    }
    $tail = Tail-After $addonLog $before
    ($tail -split "`r?`n") | Where-Object { $_ -match 'remote: preset reload' } | ForEach-Object { Write-Host $_ }
    Start-Sleep -Seconds 1
    $dst = Invoke-Dump 'revert' ''
    if (-not $dst) { Write-Host 'REVERT_FAIL=1 (dump failed)'; exit 1 }
    $pm = Get-PresetUniforms
    $sm = Get-StateUniforms $dst
    $bad = Compare-Uniforms $pm $sm
    if ($bad.Count -eq 0) { Write-Host 'REVERT_OK=1 (live uniforms match preset)'; return }
    Write-Host ('REVERT_MISMATCH=' + $bad.Count)
    $bad | ForEach-Object { Write-Host "  $_" }
    Write-Host 'REVERT_FALLBACK=writing preset values explicitly'
    $lines = @()
    foreach ($k in $pm.Keys) { $lines += ("$k=" + $pm[$k]) }
    $before2 = Get-FileLen $addonLog
    $seq = (Get-Seq $mUni) + 1
    Write-Marker $mUni ("# seq=$seq`r`n" + ($lines -join "`r`n") + "`r`n")
    if (-not (Wait-Tail $addonLog $before2 ("remote: uniforms seq=" + $seq) $WaitSec)) {
        Write-Host 'REVERT_FAIL=1 (fallback apply failed)'
        exit 1
    }
    Start-Sleep -Seconds 1
    $dst2 = Invoke-Dump 'revert2' ''
    $sm2 = Get-StateUniforms $dst2
    $bad2 = Compare-Uniforms $pm $sm2
    if ($bad2.Count -eq 0) {
        Remove-Item -LiteralPath $mUni -Force -ErrorAction SilentlyContinue
        Write-Host 'REVERT_OK=2 (fallback applied and verified)'
    } else {
        Write-Host ('REVERT_FAIL=2 (' + $bad2.Count + ' mismatches)')
        exit 1
    }
}

function Invoke-Clean {
    foreach ($p in @($mUni, $mTech, $mCommit, $mReload, $mDump)) {
        if (Test-Path $p) { Remove-Item -LiteralPath $p -Force; Write-Host "REMOVED=$p" }
    }
    Write-Host 'CLEAN_OK=1'
}

function Invoke-InitBaseline {
    $pm = Get-PresetUniforms
    $lines = @()
    foreach ($k in ($pm.Keys | Sort-Object)) { $lines += ("$k=" + $pm[$k]) }
    Write-TextNoBom $baselinePath (($lines -join "`r`n") + "`r`n")
    Write-Host "BASELINE=$baselinePath entries=$($lines.Count)"
}

function Invoke-Status {
    Write-Host '=== MuMu ==='
    try {
        $raw = & $mumuManager info -v 1 2>$null
        $j = (($raw -join "`n") | ConvertFrom-Json)
        Write-Host ('pid={0} process={1} android={2} state={3} main_wnd={4} render_wnd={5}' -f `
            $j.pid, $j.is_process_started, $j.is_android_started, $j.player_state, $j.main_wnd, $j.render_wnd)
    } catch {
        Write-Host "MUMU_INFO_FAIL=$($_.Exception.Message)"
    }
    Write-Host '=== Window guard ==='
    if (Test-Path $capPy) {
        $out = & $Python $capPy --check -Expected $Expected 2>&1
        Write-Host ("WINDOW_CHECK_EXIT=$LASTEXITCODE")
        $out | ForEach-Object { Write-Host $_ }
    } else {
        Write-Host 'WINDOW_CHECK=missing quality_capture.py'
    }
    Write-Host '=== Markers ==='
    $mv = if (Test-Path (Join-Path $shim 'MV_PROVIDER')) { (Read-Shared (Join-Path $shim 'MV_PROVIDER')).Trim() } else { '<absent>' }
    Write-Host "MV_PROVIDER=$mv"
    foreach ($p in @($mUni, $mTech, $mCommit, $mReload, $mDump)) {
        if (Test-Path $p) {
            $t = (Read-Shared $p).Trim() -replace "`r?`n", ' | '
            Write-Host ("MARKER {0} = {1}" -f (Split-Path $p -Leaf), $t)
        } else {
            Write-Host ("MARKER {0} = <absent>" -f (Split-Path $p -Leaf))
        }
    }
    Write-Host '=== Add-on recent ==='
    $al = Read-Shared $addonLog
    (($al -split "`r?`n") | Where-Object { $_ -match 'remote:|^uniform:|^technique:' } | Select-Object -Last 8) | ForEach-Object { Write-Host $_ }
    Write-Host '=== Feed recent ==='
    $fl = Read-Shared $feedLog
    (($fl -split "`r?`n") | Where-Object { $_ -match '600 frames|Depth probe|MV probe' } | Select-Object -Last 4) | ForEach-Object { Write-Host $_ }
    Write-Host '=== Preset ==='
    if (Test-Path $preset) {
        $p = Read-Shared $preset
        (($p -split "`r?`n") | Where-Object { $_ -match '^Techniques=|^PreprocessorDefinitions=' }) | ForEach-Object { Write-Host $_ }
    }
    if (Test-Path (Join-Path $shim 'uniform_state.log')) {
        $s = Read-Shared (Join-Path $shim 'uniform_state.log')
        $hdr = (($s -split "`r?`n") | Select-Object -First 4) -join ' | '
        Write-Host "STATE_HEAD=$hdr"
    }
}

switch ($Action) {
    'Status'       { Invoke-Status }
    'Set'          { Invoke-Set }
    'Techniques'   { Invoke-Techniques }
    'Dump'         { $d = Invoke-Dump $Tag $OutDir; if (-not $d) { exit 1 } }
    'Commit'       { Invoke-Commit }
    'Revert'       { Invoke-Revert }
    'Clean'        { Invoke-Clean }
    'InitBaseline' { Invoke-InitBaseline }
    'Wait'         { Start-Sleep -Seconds $Seconds; Write-Host "WAITED=$Seconds" }
}
