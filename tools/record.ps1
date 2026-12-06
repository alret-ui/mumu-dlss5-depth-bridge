# record.ps1 -- start/stop NVIDIA App overlay recording around test batches (no own encoder).
# Uses the NVIDIA App hotkey Alt+F9 (manual record) through nv_record.py (same directory).
# ASCII-only on purpose (PowerShell 5.1 reads BOM-less files as ANSI).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\record.ps1 -Action Start -Tag A2
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\record.ps1 -Action Cue -Text "A2 ON DEPTH_USE=2"
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\record.ps1 -Action Stop
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\record.ps1 -Action Status
#
# The video is finalized by NVIDIA a couple of seconds after Stop; it is then moved to
# evidence/m5_quality/videos/<stamp>_<tag>.mp4 next to a <...>.timeline.txt sidecar.
param(
    [Parameter(Mandatory = $true)]
    [ValidateSet('Start', 'Stop', 'Cue', 'Status')]
    [string]$Action,
    [string]$Tag = 'session',
    [string]$Text = '',
    [string]$Python = '',
    [int]$WarmupSec = 2,
    [int]$FinalizeSec = 20,
    [string]$Root = '',
    [string]$MumuManager = '',
    [string]$EvidenceDir = ''
)

$ErrorActionPreference = 'Stop'

# ---- paths: parameters > environment variables > safe defaults (no machine-specific literals) ----
if (-not $Root) { $Root = if ($env:DLSS5_WORKSPACE) { $env:DLSS5_WORKSPACE } else { (Get-Location).Path } }
if (-not $Python) { $Python = if ($env:DLSS5_PYTHON) { $env:DLSS5_PYTHON } else { 'python' } }
if (-not $MumuManager) { $MumuManager = if ($env:MUMU_MANAGER) { $env:MUMU_MANAGER } else { Join-Path ${env:ProgramFiles} 'MuMuVMMVbox\nx_main\MuMuManager.exe' } }
$root    = $Root
$tmp     = if ($env:DLSS5_TMP_DIR) { $env:DLSS5_TMP_DIR } else { Join-Path $root '_stage\tmp' }
$ev      = if ($EvidenceDir) { $EvidenceDir } elseif ($env:DLSS5_EVIDENCE_DIR) { $env:DLSS5_EVIDENCE_DIR } else { Join-Path $root 'evidence\m5_quality\videos' }
$nvPy    = Join-Path $PSScriptRoot 'nv_record.py'
$state   = Join-Path $tmp 'recording_state.json'
$mumuMgr = $MumuManager
$myVideos = [Environment]::GetFolderPath('MyVideos')
$nvDirs = @((Join-Path $myVideos 'NVIDIA\Desktop'), (Join-Path $myVideos 'NVIDIA'), (Join-Path $myVideos 'Captures'))

function Get-MumuHwnd {
    $raw = & $mumuMgr info -v 1 2>$null
    if (-not $raw) { throw 'MuMuManager info failed' }
    $j = (($raw -join "`n") | ConvertFrom-Json)
    return $j.main_wnd
}

function Focus-Game {
    $h = Get-MumuHwnd
    & $Python $nvPy focus "0x$h" | Out-Null
}

function Send-Hotkey {
    param([string[]]$Keys)
    & $Python $nvPy @Keys | Out-Null
}

function Get-VideoFiles {
    $res = @()
    foreach ($d in $nvDirs) {
        if (Test-Path $d) {
            $res += Get-ChildItem -LiteralPath $d -File -Include *.mp4,*.mkv -ErrorAction SilentlyContinue
        }
    }
    return @($res)
}

function Add-Timeline([string]$line) {
    if (-not (Test-Path $state)) { return }
    $s = Get-Content -LiteralPath $state -Raw | ConvertFrom-Json
    $t = [System.IO.File]::Open($s.timeline, 'Append', 'Write', 'Read')
    try {
        $w = New-Object System.IO.StreamWriter($t)
        $w.WriteLine(("{0}  {1}" -f (Get-Date -Format 'HH:mm:ss.fff'), $line))
        $w.Flush()
    } finally { $t.Close() }
}

switch ($Action) {
    'Start' {
        if (-not (Test-Path $ev)) { New-Item -ItemType Directory -Force -Path $ev | Out-Null }
        $existing = Get-VideoFiles | ForEach-Object { $_.FullName }
        Focus-Game
        Start-Sleep -Milliseconds 400
        Send-Hotkey @('hotkey', 'alt', 'f9')
        Start-Sleep -Seconds $WarmupSec
        $stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
        $base = Join-Path $ev ("{0}_{1}" -f $stamp, $Tag)
        $st = [pscustomobject]@{
            tag       = $Tag
            tagBase   = $base
            startedAt = (Get-Date).ToString('o')
            existing  = @($existing)
            timeline  = ($base + '.timeline.txt')
        }
        $st | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath $state -Encoding ASCII
        Set-Content -LiteralPath $st.timeline -Value ("# recording " + $base) -Encoding ASCII
        Add-Timeline ('REC START ' + $Tag)
        Write-Host "REC_STARTED=1 TAG=$Tag BASE=$base"
    }
    'Cue' {
        if (-not $Text) { throw 'Cue needs -Text' }
        Add-Timeline $Text
        $h = Get-MumuHwnd
        & $Python $nvPy title "0x$h" ("MuMu | " + $Text) | Out-Null
        Write-Host "CUE=$Text"
    }
    'Stop' {
        if (-not (Test-Path $state)) { Write-Host 'REC_STOP=no-active-recording'; exit 0 }
        $s = Get-Content -LiteralPath $state -Raw | ConvertFrom-Json
        Add-Timeline 'REC STOP'
        Focus-Game
        Start-Sleep -Milliseconds 400
        Send-Hotkey @('hotkey', 'alt', 'f9')
        $deadline = (Get-Date).AddSeconds($FinalizeSec)
        $new = $null
        while ((Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 800
            $cands = Get-VideoFiles | Where-Object { $s.existing -notcontains $_.FullName }
            if ($cands) {
                $c = $cands | Sort-Object LastWriteTime -Descending | Select-Object -First 1
                $sz1 = $c.Length
                Start-Sleep -Milliseconds 1200
                $c2 = Get-Item -LiteralPath $c.FullName
                if ($c2.Length -eq $sz1 -and $sz1 -gt 0) { $new = $c2; break }
            }
        }
        if (-not $new) {
            Write-Host 'REC_SAVED=FAIL (no new video file appeared; check NVIDIA overlay recording settings)'
            exit 1
        }
        $dst = $s.tagBase + '.mp4'
        Move-Item -LiteralPath $new.FullName -Destination $dst -Force
        $dstTimeline = $s.tagBase + '.timeline.txt'
        Remove-Item -LiteralPath $state -Force
        Write-Host ("REC_SAVED={0} bytes={1} seconds_est={2:N1} timeline={3}" -f $dst, (Get-Item -LiteralPath $dst).Length, ((Get-Item -LiteralPath $dst).Length / 3.46e6), $dstTimeline)
        Write-Host ("REC_VIDEO_BYTES={0}" -f (Get-Item -LiteralPath $dst).Length)
    }
    'Status' {
        if (Test-Path $state) {
            Get-Content -LiteralPath $state -Raw
        } else {
            Write-Host 'REC_STATE=idle'
        }
    }
}
