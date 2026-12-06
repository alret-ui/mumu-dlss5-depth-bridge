# quality_env.ps1 -- environment lifecycle, config edits, deployment and scene audits for the
# M5 quality stage. ASCII-only on purpose (PowerShell 5.1 reads BOM-less files as ANSI).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\quality_env.ps1 -Action <...>
#
# Actions:
#   Snapshot    back up ReShade.ini / ReShade2.ini / ReShadePreset.ini / dlss5-feed.cfg
#               (*.bak-q-<stamp> next to the originals), copy them to evidence/, write hashes,
#               markers, MuMu info and a raw snapshot report.
#   Stop        MuMuManager control -v 1 shutdown, wait until is_process_started=false.
#   Launch      MuMuManager control -v 1 launch, wait for window / android start (retry once).
#   Restart     Stop + Launch.
#   SetCfg      edit dlss5-feed.cfg keys  -Pairs "k=v;k=v"  (requires MuMu stopped unless -Force).
#   SetIni      edit ReShade.ini keys     -Section "RenoDX.DLSS5" -Pairs "k=v"
#   DeployAddon copy a new depth_bridge.addon64 (stop -> backup -> copy -> hash -> launch -> check)
#               -AddonSrc <path> [-NoLaunch]
#   SceneAudit  per-scene depth/perf audit -> evidence/m5_quality/scenes/<Tag>/audit.txt
#   Verify      environment readiness: MuMu state, window surface, logs fresh, depth live,
#               add-on version, marker hygiene. Exit 1 on FAIL.
#
# Note: this shell cannot enumerate MuMu's processes (job/sandbox process view), so all state
# comes from MuMuManager's JSON (`info -v 1`) and from window handles. Never use Get-Process here.

param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Snapshot', 'Stop', 'Launch', 'Restart', 'SetCfg', 'SetIni', 'DeployAddon', 'SceneAudit', 'Verify')]
    [string]$Action,
    [string]$Tag = 'snap',
    [string]$Pairs = '',
    [string]$Section = '',
    [string]$AddonSrc = '',
    [string]$LayerSrc = '',
    [string]$OutDir = '',
    [string]$Expected = '1950x1098',
    [string]$Python = '',
    [switch]$Force,
    [switch]$NoLaunch,
    [int]$TimeoutSec = 180,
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
$mumu    = $MumuManager
$hyper   = $HypervisorDir
$shim    = $ShimDir
$tmp     = $TmpDir
$ev      = $EvidenceDir
$capPy   = Join-Path $PSScriptRoot 'quality_capture.py'
$cfgPath = Join-Path $hyper 'dlss5-feed.cfg'
$iniPath = Join-Path $hyper 'ReShade.ini'
$ini2    = Join-Path $hyper 'ReShade2.ini'
$preset  = Join-Path $hyper 'ReShadePreset.ini'
$feedLog = Join-Path $hyper 'dlss5-feed.log'
$layerLog= Join-Path $shim 'vk_shim.log'
$addonLog= Join-Path $shim 'depth_bridge.log'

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

function Get-MumuInfo {
    $raw = & $mumu info -v 1 2>$null
    if ($LASTEXITCODE -ne 0 -or -not $raw) { throw 'MuMuManager info failed' }
    return (($raw -join "`n") | ConvertFrom-Json)
}

function Get-Stamp { return (Get-Date -Format 'yyyyMMdd-HHmm') }

function Backup-File([string]$path, [string]$stamp) {
    if (-not (Test-Path $path)) { return '' }
    $dir = Join-Path $tmp 'backups'
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $bak = Join-Path $dir ("{0}.bak-q-{1}" -f (Split-Path $path -Leaf), $stamp)
    $i = 1
    while (Test-Path $bak) { $bak = Join-Path $dir ("{0}.bak-q-{1}-{2}" -f (Split-Path $path -Leaf), $stamp, $i); $i++ }
    Copy-Item -LiteralPath $path -Destination $bak -Force
    return $bak
}

function Copy-WithRetry([string]$src, [string]$dst, [int]$sec = 20) {
    $deadline = (Get-Date).AddSeconds($sec)
    while ($true) {
        try {
            Copy-Item -LiteralPath $src -Destination $dst -Force -ErrorAction Stop
            return
        } catch {
            if ((Get-Date) -ge $deadline) { throw "copy failed (file still mapped?): $src -> $dst : $($_.Exception.Message)" }
            Start-Sleep -Milliseconds 800
        }
    }
}

function Ensure-EvidenceDirs {
    foreach ($d in @('', 'config_before', 'config_final', 'checkpoints', 'scenes', 'baseline', 'final', 'trials', 'logs')) {
        $p = if ($d -eq '') { $ev } else { Join-Path $ev $d }
        if (-not (Test-Path $p)) { New-Item -ItemType Directory -Force -Path $p | Out-Null }
    }
}

# ---- ini/cfg editing (preserve CRLF, no BOM, trailing newline) -------------------------------

function Set-KeyValueLines([string[]]$lines, [string]$section, [string]$key, [string]$value) {
    $out = New-Object System.Collections.Generic.List[string]
    $inSection = ($section -eq '')
    $sectionFound = ($section -eq '')
    $keyDone = $false
    foreach ($ln in $lines) {
        $t = $ln.Trim()
        if ($t -match '^\[(.+)\]$') {
            if ($inSection -and -not $keyDone -and -not ($section -eq '')) {
                $out.Add("$key=$value"); $keyDone = $true
            }
            $inSection = ($section -ne '' -and $Matches[1] -eq $section)
            if ($inSection) { $sectionFound = $true }
            $out.Add($ln)
            continue
        }
        if ($inSection -and -not $keyDone) {
            if ($t -match ('^' + [regex]::Escape($key) + '\s*=')) {
                $out.Add("$key=$value"); $keyDone = $true; continue
            }
        }
        $out.Add($ln)
    }
    if (-not $keyDone) {
        if (-not $sectionFound) { $out.Add("[$section]") }
        $out.Add("$key=$value")
    }
    return $out
}

function Edit-ConfigFile([string]$path, [string]$section, [string[]]$pairs, [string]$stamp) {
    $bak = Backup-File $path $stamp
    $lines = [System.IO.File]::ReadAllLines($path)
    foreach ($kv in $pairs) {
        $kv = $kv.Trim()
        if ($kv -eq '') { continue }
        $i = $kv.IndexOf('=')
        if ($i -lt 1) { throw "bad pair '$kv' (expected key=value)" }
        $k = $kv.Substring(0, $i).Trim()
        $v = $kv.Substring($i + 1).Trim()
        $lines = Set-KeyValueLines $lines $section $k $v
    }
    Write-TextNoBom $path (($lines -join "`r`n") + "`r`n")
    return $bak
}

function Parse-Pairs([string]$s) {
    if (-not $s) { return @() }
    return @($s -split ';' | Where-Object { $_.Trim() -ne '' })
}

# ---- MuMu lifecycle -------------------------------------------------------------------------

function Wait-Stopped([int]$sec) {
    $deadline = (Get-Date).AddSeconds($sec)
    while ((Get-Date) -lt $deadline) {
        try { $j = Get-MumuInfo } catch { return $true }
        if (-not $j.is_process_started) { return $true }
        Start-Sleep -Milliseconds 1500
    }
    return $false
}

function Wait-Started([int]$sec) {
    $deadline = (Get-Date).AddSeconds($sec)
    while ((Get-Date) -lt $deadline) {
        try { $j = Get-MumuInfo } catch { Start-Sleep -Milliseconds 1500; continue }
        if ($j.is_process_started -and $j.main_wnd -and $j.main_wnd -notmatch '^0+$') { return $true }
        Start-Sleep -Milliseconds 1500
    }
    return $false
}

function Invoke-Stop {
    Write-Host '== stopping MuMu instance 1 ...'
    & $mumu control -v 1 shutdown | Out-Null
    if (Wait-Stopped 150) { Write-Host '   stopped'; return }
    throw 'MuMu did not stop within 150 s'
}

function Invoke-Launch {
    Write-Host '== launching MuMu instance 1 ...'
    & $mumu control -v 1 launch | Out-Null
    if (Wait-Started 120) { Write-Host '   started'; return }
    Write-Host '   first launch did not report a window; retrying once'
    & $mumu control -v 1 launch | Out-Null
    if (Wait-Started 120) { Write-Host '   started on retry'; return }
    throw 'MuMu did not start within 240 s'
}

function Addon-Log-HasV4([string]$needle = 'AddonInit ok (v4') {
    $txt = Read-Shared $addonLog
    return ($txt.LastIndexOf($needle) -ge 0)
}

function Get-FileLen([string]$path) {
    if (Test-Path $path) { return [long](Get-Item -LiteralPath $path).Length }
    return [long]0
}

function Wait-Tail([string]$path, [long]$offset, [string]$pattern, [int]$sec = 30) {
    $deadline = (Get-Date).AddSeconds($sec)
    while ((Get-Date) -lt $deadline) {
        if (Test-Path $path) {
            $fs = [System.IO.File]::Open($path, 'Open', 'Read', 'ReadWrite')
            try {
                $len = $fs.Length
                if ($len -gt $offset) {
                    $fs.Seek($offset, 'Begin') | Out-Null
                    $buf = New-Object byte[] ($len - $offset)
                    $fs.Read($buf, 0, $buf.Length) | Out-Null
                    $txt = [System.Text.Encoding]::UTF8.GetString($buf)
                    if ($txt -match $pattern) { return $true }
                }
            } finally { $fs.Close() }
        }
        Start-Sleep -Milliseconds 500
    }
    return $false
}

# ---- actions --------------------------------------------------------------------------------

function Do-Snapshot {
    Ensure-EvidenceDirs
    $stamp = Get-Stamp
    $dest = if ($OutDir) { $OutDir } else { Join-Path $ev 'config_before' }
    if (-not (Test-Path $dest)) { New-Item -ItemType Directory -Force -Path $dest | Out-Null }
    $files = @($iniPath, $ini2, $preset, $cfgPath)
    $backups = @()
    foreach ($f in $files) {
        if (-not (Test-Path $f)) { continue }
        $bak = Backup-File $f $stamp
        if ($bak) { $backups += $bak }
        Copy-Item -LiteralPath $f -Destination (Join-Path $dest (Split-Path $f -Leaf)) -Force
    }

    $hashTargets = @(
        (Join-Path $hyper 'dxgi.dll'),
        (Join-Path $hyper 'dlss5-feed.addon64'),
        (Join-Path $hyper 'renodx-dlss5.addon64'),
        (Join-Path $hyper 'nvngx_dlss.dll'),
        (Join-Path $hyper 'nvngx_dlssnr.dll'),
        (Join-Path $hyper 'depth_bridge.addon64'),
        (Join-Path $root 'probe\vk_depth_shim\build\vk_depth_shim.dll'),
        $iniPath, $ini2, $preset, $cfgPath
    )
    $hashLines = @()
    foreach ($t in $hashTargets) {
        if (Test-Path $t) {
            $h = (Get-FileHash -LiteralPath $t -Algorithm SHA256).Hash
            $len = (Get-Item -LiteralPath $t).Length
            $hashLines += ('{0}  {1}  {2}' -f $h, $len, $t)
        }
    }
    Write-TextNoBom (Join-Path $dest 'hashes.txt') (($hashLines -join "`r`n") + "`r`n")

    $markerLines = @()
    foreach ($m in Get-ChildItem -LiteralPath $shim -File | Where-Object { $_.Extension -eq '' -or $_.Name -in @('DEPTH_SIZE', 'MV_PROVIDER') }) {
        $c = ''
        try { $c = ([System.IO.File]::ReadAllText($m.FullName, [System.Text.Encoding]::UTF8)).Trim() } catch { $c = '<unreadable>' }
        $markerLines += ('{0} = [{1}]' -f $m.Name, $c)
    }
    Write-TextNoBom (Join-Path $dest 'markers.txt') (($markerLines -join "`r`n") + "`r`n")

    $info = Get-MumuInfo
    Write-TextNoBom (Join-Path $dest 'mumu_info.json') (($info | ConvertTo-Json -Depth 4) + "`r`n")

    $feed = Read-Shared $feedLog
    $layer = Read-Shared $layerLog
    $addon = Read-Shared $addonLog
    $feedHead = (($feed -split "`r?`n") | Select-Object -First 3) -join "`r`n"
    $feedLast = (($feed -split "`r?`n") | Where-Object { $_ -match '600 frames|Depth probe|MV probe|feature ready|building:' } | Select-Object -Last 6) -join "`r`n"
    $layerLast = (($layer -split "`r?`n") | Where-Object { $_ -match 'depth-set|capture:|DEPTH_SIZE|candidate|shm ' } | Select-Object -Last 6) -join "`r`n"
    $addonLast = (($addon -split "`r?`n") | Select-Object -Last 6) -join "`r`n"

    $report = @()
    $report += "# Snapshot $stamp ($Tag)"
    $report += ''
    $report += '## MuMu info'
    $report += ('```' + "`r`n" + ($info | ConvertTo-Json -Depth 4) + "`r`n" + '```')
    $report += ''
    $report += '## Config files copied to: ' + $dest
    $report += ($files | ForEach-Object { '- ' + $_ })
    $report += ''
    $report += '## Backups (.bak-q-*)'
    $report += ($backups | ForEach-Object { '- ' + $_ })
    $report += ''
    $report += '## Hashes'
    $report += ('```' + "`r`n" + ($hashLines -join "`r`n") + "`r`n" + '```')
    $report += ''
    $report += '## Markers'
    $report += ('```' + "`r`n" + ($markerLines -join "`r`n") + "`r`n" + '```')
    $report += ''
    $report += '## Feed log head'
    $report += ('```' + "`r`n" + $feedHead + "`r`n" + '```')
    $report += ''
    $report += '## Feed log recent'
    $report += ('```' + "`r`n" + $feedLast + "`r`n" + '```')
    $report += ''
    $report += '## Layer log recent'
    $report += ('```' + "`r`n" + $layerLast + "`r`n" + '```')
    $report += ''
    $report += '## Add-on log recent'
    $report += ('```' + "`r`n" + $addonLast + "`r`n" + '```')
    $out = Join-Path $dest ("snapshot_{0}.md" -f $stamp)
    Write-TextNoBom $out (($report -join "`r`n") + "`r`n")
    Write-Host "SNAPSHOT=$out"
    Write-Host ('BACKUPS={0}' -f ($backups -join ';'))
    Write-Host ('FILES={0}' -f (($files | ForEach-Object { Split-Path $_ -Leaf }) -join ','))
}

function Do-SetCfg {
    $pairs = Parse-Pairs $Pairs
    if ($pairs.Count -eq 0) { throw 'SetCfg needs -Pairs "k=v;k=v"' }
    $j = Get-MumuInfo
    if ($j.is_process_started -and -not $Force) {
        throw 'MuMu is running; stop it first (ReShade/Feeder rewrite their config on exit)'
    }
    $stamp = Get-Stamp
    $bak = Edit-ConfigFile $cfgPath '' $pairs $stamp
    Write-Host "CFG_BAK=$bak"
    foreach ($p in $pairs) { Write-Host "CFG_SET=$p" }
    $now = Read-Shared $cfgPath
    foreach ($p in $pairs) {
        $k = $p.Split('=')[0].Trim()
        $m = ($now -split "`r?`n") | Where-Object { $_ -match ('^' + [regex]::Escape($k) + '\s*=') }
        Write-Host ("CFG_NOW={0}" -f $m)
    }
    if (-not $NoLaunch) { Invoke-Launch }
}

function Do-SetIni {
    if (-not $Section) { throw 'SetIni needs -Section (e.g. RenoDX.DLSS5)' }
    $pairs = Parse-Pairs $Pairs
    if ($pairs.Count -eq 0) { throw 'SetIni needs -Pairs "k=v;k=v"' }
    $j = Get-MumuInfo
    if ($j.is_process_started -and -not $Force) {
        throw 'MuMu is running; stop it first (ReShade rewrites ReShade.ini on exit)'
    }
    $stamp = Get-Stamp
    $bak = Edit-ConfigFile $iniPath $Section $pairs $stamp
    Write-Host "INI_BAK=$bak"
    foreach ($p in $pairs) { Write-Host "INI_SET=$p" }
    $now = Read-Shared $iniPath
    foreach ($p in $pairs) {
        $k = $p.Split('=')[0].Trim()
        $m = ($now -split "`r?`n") | Where-Object { $_ -match ('^' + [regex]::Escape($k) + '\s*=') }
        Write-Host ("INI_NOW={0}" -f $m)
    }
    if (-not $NoLaunch) { Invoke-Launch }
}

function Do-DeployAddon {
    if (-not $AddonSrc -and -not $LayerSrc) { throw 'DeployAddon needs -AddonSrc and/or -LayerSrc' }
    if ($AddonSrc -and -not (Test-Path $AddonSrc)) { throw "missing addon source: $AddonSrc" }
    $j = Get-MumuInfo
    if ($j.is_process_started) { Invoke-Stop }
    $dst = Join-Path $hyper 'depth_bridge.addon64'
    $stamp = Get-Stamp
    $lenBefore = 0
    if (Test-Path $addonLog) { $lenBefore = (Get-Item $addonLog).Length }
    $h2 = ''
    $bak = ''
    if ($AddonSrc) {
        $bak = Backup-File $dst $stamp
        Copy-Item -LiteralPath $dst -Destination (Join-Path $tmp 'depth_bridge_v3_backup_q.addon64') -Force
        Copy-WithRetry $AddonSrc $dst 20
        $h1 = (Get-FileHash -LiteralPath $AddonSrc -Algorithm SHA256).Hash
        $h2 = (Get-FileHash -LiteralPath $dst -Algorithm SHA256).Hash
        if ($h1 -ne $h2) { throw "addon copy mismatch: $h1 vs $h2" }
        Write-Host ('ADDON_DEPLOYED={0} sha256={1} bytes={2}' -f $dst, $h2, (Get-Item $dst).Length)
        Write-Host "ADDON_BACKUP=$bak"
    }
    $layerInfo = @()
    if ($LayerSrc) {
        if (-not (Test-Path $LayerSrc)) { throw "missing layer source: $LayerSrc" }
        $layerDst = Join-Path $root 'probe\vk_depth_shim\build\vk_depth_shim.dll'
        $layerBak = Backup-File $layerDst $stamp
        Copy-Item -LiteralPath $layerDst -Destination (Join-Path $tmp 'vk_layer_prev_backup_q.dll') -Force
        Copy-WithRetry $LayerSrc $layerDst 20
        $l1 = (Get-FileHash -LiteralPath $LayerSrc -Algorithm SHA256).Hash
        $l2 = (Get-FileHash -LiteralPath $layerDst -Algorithm SHA256).Hash
        if ($l1 -ne $l2) { throw "layer copy mismatch: $l1 vs $l2 (still mapped? MuMu not fully stopped)" }
        $layerInfo += ('{0} sha256={1} bytes={2} backup={3}' -f $layerDst, $l2, (Get-Item $layerDst).Length, $layerBak)
        $manifest = Join-Path $root 'probe\vk_depth_shim\build\vk_depth_shim.json'
        if (Test-Path $manifest) {
            $j = Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json
            $lp = $j.layer.library_path
            if ($lp -ne $layerDst) { throw "manifest library_path mismatch: $lp != $layerDst" }
            $layerInfo += "manifest ok: $manifest"
        }
        Write-Host ('LAYER_DEPLOYED=' + ($layerInfo -join ' | '))
    }
    $layerLenBefore = Get-FileLen $layerLog
    $dep = @()
    $dep += "# DeployAddon $stamp"
    $dep += "src=$AddonSrc"
    $dep += "dst=$dst"
    $dep += "sha256=$h2"
    $dep += "backup=$bak"
    $dep += "layerSrc=$LayerSrc"
    $dep += "layer=$($layerInfo -join ' | ')"
    $dep += "logOffset=$lenBefore"
    $dep += "layerLogOffset=$layerLenBefore"
    Ensure-EvidenceDirs
    Write-TextNoBom (Join-Path $ev ('DEPLOY_{0}.md' -f $stamp)) (($dep -join "`r`n") + "`r`n")
    if (-not $NoLaunch) {
        Invoke-Launch
        if ($AddonSrc) {
            if (Wait-Tail $addonLog $lenBefore 'AddonInit ok \(v4' 30) {
                Write-Host 'ADDON_V4_OK=1'
            } else {
                Write-Host 'ADDON_V4_OK=0'
                throw "new add-on did not log 'AddonInit ok (v4'; roll back $tmp\depth_bridge_v3_backup_q.addon64"
            }
        }
        if ($LayerSrc) {
            if (Wait-Tail $layerLog $layerLenBefore 'build: m9' 30) {
                Write-Host 'LAYER_M9_OK=1'
            } else {
                Write-Host 'LAYER_M9_OK=0'
                throw "new layer did not log 'build: m9'; roll back $tmp\vk_layer_prev_backup_q.dll"
            }
        }
    }
}

function Get-WindowCheck {
    $py = $Python
    $out = & $py $capPy --check -Expected $Expected 2>&1
    $code = $LASTEXITCODE
    return @{ code = $code; lines = @($out) }
}

function Do-SceneAudit {
    Ensure-EvidenceDirs
    $dir = Join-Path $ev (Join-Path 'scenes' $Tag)
    if (-not (Test-Path $dir)) { New-Item -ItemType Directory -Force -Path $dir | Out-Null }
    $chk = Get-WindowCheck
    $lines = @()
    $lines += "# Scene audit $Tag  $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
    $lines += ''
    $lines += '## Window'
    $lines += @($chk.lines)
    $lines += ''
    $lines += '## Markers'
    $depthSize = ''
    $mf = Join-Path $shim 'DEPTH_SIZE'
    if (Test-Path $mf) { $depthSize = (Read-Shared $mf).Trim() } else { $depthSize = '<absent>' }
    $lines += "DEPTH_SIZE=$depthSize"
    $lines += ''
    $lines += '## Layer candidate / chosen depth (recent)'
    $layer = Read-Shared $layerLog
    $ll = ($layer -split "`r?`n") | Where-Object { $_ -match 'depth-set|capture: DEPTH_SIZE|M2 depth-set|candidate drop' } | Select-Object -Last 6
    $lines += $ll
    $chosen = ($layer -split "`r?`n") | Where-Object { $_ -match 'M2 depth-set \+= image=' } | Select-Object -Last 1
    $lines += ''
    $lines += "CHOSEN_LAST=$chosen"
    $lines += ''
    $lines += '## Feed probes'
    $feed = Read-Shared $feedLog
    $dp = ($feed -split "`r?`n") | Where-Object { $_ -match 'Depth probe' } | Select-Object -Last 1
    $mp = ($feed -split "`r?`n") | Where-Object { $_ -match 'MV probe' } | Select-Object -Last 1
    $fp = ($feed -split "`r?`n") | Where-Object { $_ -match '600 frames' } | Select-Object -Last 1
    $fr = ($feed -split "`r?`n") | Where-Object { $_ -match 'feature ready' } | Select-Object -Last 1
    $lines += "DEPTH_PROBE=$dp"
    $lines += "MV_PROBE=$mp"
    $lines += "FRAMES=$fp"
    $lines += "FEATURE=$fr"
    $lines += ''
    $depthOk = ($dp -match 'variance ([0-9.eE+-]+)') -and ([double]($Matches[1]) -gt 0)
    $sizeOk = $true
    if ($chosen -match ' ([0-9]+)x([0-9]+) fmt=') {
        $cs = "$($Matches[1])x$($Matches[2])"
        $lines += "CHOSEN_SIZE=$cs"
        if ($depthSize -ne '<absent>' -and $depthSize -ne $cs) { $sizeOk = $false; $lines += "SIZE_MISMATCH=1 (marker $depthSize vs chosen $cs)" }
    }
    $lines += ''
    $lines += '## Verdict'
    if ($chk.code -ne 0) { $lines += 'WINDOW=FAIL' } else { $lines += 'WINDOW=PASS' }
    if ($depthOk) { $lines += 'DEPTH_LIVE=1' } else { $lines += 'DEPTH_LIVE=0 (scene may be 2D/title, or depth size mismatch)' }
    if ($sizeOk) { $lines += 'DEPTH_SIZE_MATCH=1' } else { $lines += ('DEPTH_SIZE_MATCH=0 (consider setting ' + (Join-Path $shim 'DEPTH_SIZE') + ')') }
    $out = Join-Path $dir 'audit.txt'
    Write-TextNoBom $out (($lines -join "`r`n") + "`r`n")
    Write-Host ($lines -join "`r`n")
    Write-Host "AUDIT=$out"
    if ($chk.code -ne 0 -or -not $depthOk) { exit 1 }
}

function Do-Verify {
    $fails = @()
    $warns = @()
    $j = Get-MumuInfo
    Write-Host ('MUMU pid={0} process={1} android={2} state={3}' -f $j.pid, $j.is_process_started, $j.is_android_started, $j.player_state)
    if (-not $j.is_process_started) { $fails += 'MuMu process not started' } else { Write-Host 'CHECK_MUMU=PASS' }

    $chk = Get-WindowCheck
    foreach ($l in $chk.lines) { Write-Host $l }
    if ($chk.code -ne 0) { $fails += 'window/surface guard failed' } else { Write-Host 'CHECK_WINDOW=PASS' }

    $layerAge = 99999
    $feedAge = 99999
    $addonAge = 99999
    if (Test-Path $layerLog) { $layerAge = ((Get-Date) - (Get-Item $layerLog).LastWriteTime).TotalSeconds }
    if (Test-Path $feedLog) { $feedAge = ((Get-Date) - (Get-Item $feedLog).LastWriteTime).TotalSeconds }
    if (Test-Path $addonLog) { $addonAge = ((Get-Date) - (Get-Item $addonLog).LastWriteTime).TotalSeconds }
    Write-Host ('LOG_AGE layer={0:N0}s feed={1:N0}s addon={2:N0}s' -f $layerAge, $feedAge, $addonAge)
    if ($layerAge -gt 60) { $fails += 'layer log stale (>60 s)' } else { Write-Host 'CHECK_LAYER_LOG=PASS' }
    if ($feedAge -gt 60) { $fails += 'feed log stale (>60 s)' } else { Write-Host 'CHECK_FEED_LOG=PASS' }

    $feed = Read-Shared $feedLog
    $dp = ($feed -split "`r?`n") | Where-Object { $_ -match 'Depth probe' } | Select-Object -Last 1
    $fp = ($feed -split "`r?`n") | Where-Object { $_ -match '600 frames' } | Select-Object -Last 1
    $live = $false
    if ($dp -match 'variance ([0-9.eE+-]+)') { $live = ([double]$Matches[1] -gt 0) }
    Write-Host "CHECK_DEPTH_LIVE=$live"
    if (-not $live) { $warns += 'depth probe flat (title/2D scene or depth mismatch)' }
    Write-Host "LAST_FRAMES=$fp"
    Write-Host "LAST_DEPTH=$dp"

    $addon = Read-Shared $addonLog
    $v4 = ($addon.LastIndexOf('AddonInit ok (v4') -ge 0)
    Write-Host "CHECK_ADDON_V4=$v4"
    if (-not $v4) { $warns += 'add-on v4 not logged (still v3?)' }

    $markers = @()
    foreach ($f in Get-ChildItem -LiteralPath $shim -File) {
        if ($f.Extension -eq '.log' -or $f.Extension -eq '.png' -or $f.Extension -eq '.txt' -or $f.Extension -eq '.reg') { continue }
        $markers += $f.Name
    }
    Write-Host ('MARKERS=' + ($markers -join ','))
    foreach ($bad in @('PAUSE', 'NO_UPLOAD', 'NO_PUBLISH', 'UNIFORMS', 'TECHNIQUES', 'PRESET_COMMIT', 'PRESET_RELOAD', 'UNIFORMS_DUMP')) {
        if ($markers -contains $bad) { $warns += "marker present at rest: $bad" }
    }
    foreach ($req in @('ENABLE', 'FORCE_STORE_DEPTH', 'SHM', 'DEPTH_SIZE', 'MV_PROVIDER', 'COPY_VIA_DEVICE')) {
        if (-not ($markers -contains $req)) { $warns += "expected marker missing: $req" }
    }
    $mv = if (Test-Path (Join-Path $shim 'MV_PROVIDER')) { (Read-Shared (Join-Path $shim 'MV_PROVIDER')).Trim() } else { '<absent>' }
    Write-Host "MV_PROVIDER=$mv"
    if ($mv -ne '5') { $warns += "MV_PROVIDER=$mv (expected 5)" }

    foreach ($w in $warns) { Write-Host "WARN: $w" }
    if ($fails.Count -gt 0) {
        foreach ($f in $fails) { Write-Host "FAIL: $f" }
        Write-Host 'VERIFY=FAIL'
        exit 1
    }
    Write-Host 'VERIFY=PASS'
}

switch ($Action) {
    'Snapshot'    { Do-Snapshot }
    'Stop'        { Invoke-Stop }
    'Launch'      { Invoke-Launch }
    'Restart'     { Invoke-Stop; Invoke-Launch }
    'SetCfg'      { Do-SetCfg }
    'SetIni'      { Do-SetIni }
    'DeployAddon' { Do-DeployAddon }
    'SceneAudit'  { Do-SceneAudit }
    'Verify'      { Do-Verify }
}
