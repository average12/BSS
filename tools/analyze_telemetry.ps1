param(
    [int]$TopSpikes = 15,
    [double]$LastHours = 0
)

$ErrorActionPreference = "Stop"
$dir = Join-Path $env:APPDATA "BettterSoundSystem\telemetry"
if (!(Test-Path $dir)) {
    Write-Host "No telemetry directory found at $dir" -ForegroundColor Yellow
    exit 1
}

# Read oldest rotated files -> newest flight.jsonl in chronological order
$files = @()
for ($i = 4; $i -ge 1; $i--) {
    $f = Join-Path $dir "flight.$i.jsonl"
    if (Test-Path $f) { $files += $f }
}
$cur = Join-Path $dir "flight.jsonl"
if (Test-Path $cur) { $files += $cur }

if ($files.Count -eq 0) {
    Write-Host "No flight*.jsonl files found in $dir" -ForegroundColor Yellow
    exit 1
}

$cutoffMs = 0
if ($LastHours -gt 0) {
    $cutoffMs = [DateTimeOffset]::UtcNow.AddHours(-$LastHours).ToUnixTimeMilliseconds()
}

$samples = New-Object System.Collections.Generic.List[object]
$audioSpikes = New-Object System.Collections.Generic.List[object]
$procSpikes = New-Object System.Collections.Generic.List[object]
$sessions = 0
$lastSession = $null

foreach ($file in $files) {
    $fs = [System.IO.FileStream]::new($file, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
    $sr = [System.IO.StreamReader]::new($fs, [System.Text.Encoding]::UTF8)
    try {
        while ($null -ne ($line = $sr.ReadLine())) {
            if ([string]::IsNullOrWhiteSpace($line)) { continue }
            try {
                $obj = $line | ConvertFrom-Json
            } catch { continue }
            if ($cutoffMs -gt 0 -and $obj.ts_ms -lt $cutoffMs) { continue }
            switch ($obj.type) {
                "session_start" { $sessions++; $lastSession = $obj }
                "sample" { $samples.Add($obj) }
                "spike" {
                    if ($obj.kind -eq "audio") { $audioSpikes.Add($obj) }
                    else { $procSpikes.Add($obj) }
                }
            }
        }
    } finally {
        $sr.Dispose()
        $fs.Dispose()
    }
}

function Get-Percentile([double[]]$arr, [double]$p) {
    if ($arr.Count -eq 0) { return 0.0 }
    [Array]::Sort($arr)
    $idx = [Math]::Min($arr.Count - 1, [int][Math]::Floor($arr.Count * $p))
    return $arr[$idx]
}

function Format-Ts([long]$ms) {
    return [DateTimeOffset]::FromUnixTimeMilliseconds($ms).ToLocalTime().ToString("yyyy-MM-dd HH:mm:ss")
}

$totalBytes = ($files | ForEach-Object { (Get-Item $_).Length } | Measure-Object -Sum).Sum
Write-Host "================ BSS FLIGHT RECORDER REPORT ================" -ForegroundColor Cyan
Write-Host ("Files: {0} ({1:N2} MB) | Sessions: {2} | Samples: {3} | Audio Spikes: {4} | Process/UI Spikes: {5}" -f `
    $files.Count, ($totalBytes / 1MB), $sessions, $samples.Count, $audioSpikes.Count, $procSpikes.Count)
if ($lastSession) {
    Write-Host ("Latest Session: v{0} | PID={1} | Host={2} | {3} cores | {4} Hz / {5}f | Started {6}" -f `
        $lastSession.version, $lastSession.pid, $lastSession.host, $lastSession.logical_cores, `
        $lastSession.sample_rate, $lastSession.buffer_frames, (Format-Ts $lastSession.ts_ms))
}

if ($samples.Count -gt 0) {
    $first = $samples[0]
    $last = $samples[$samples.Count - 1]
    $spanHours = [Math]::Max(($last.ts_ms - $first.ts_ms) / 3600000.0, 0.0001)

    [double[]]$cpu1 = $samples | ForEach-Object { [double]$_.cpu_1core_pct }
    [double[]]$ws = $samples | ForEach-Object { [double]$_.ws_mb }
    [double[]]$priv = $samples | ForEach-Object { [double]$_.private_mb }
    [double[]]$audP50 = $samples | ForEach-Object { [double]$_.aud_p50_us }
    [double[]]$audMax = $samples | ForEach-Object { [double]$_.aud_max_us }
    [double[]]$lockMax = $samples | ForEach-Object { [double]$_.lock_max_us }
    [double[]]$jitMax = $samples | ForEach-Object { [double]$_.jit_max_us }
    [double[]]$uiMax = $samples | ForEach-Object { [double]$_.ui_max_ms }
    [double[]]$hnd = $samples | ForEach-Object { [double]$_.handles }
    [double[]]$thr = $samples | ForEach-Object { [double]$_.threads }

    $ramSlope = ([double]$last.private_mb - [double]$first.private_mb) / $spanHours
    $hndSlope = ([double]$last.handles - [double]$first.handles) / $spanHours

    Write-Host ""
    Write-Host ("Window: {0} -> {1} ({2:N2} hrs)" -f (Format-Ts $first.ts_ms), (Format-Ts $last.ts_ms), $spanHours) -ForegroundColor Green
    Write-Host ("  CPU (1-core equiv): p50={0:N2}% | p95={1:N2}% | max={2:N2}%" -f (Get-Percentile $cpu1 0.50), (Get-Percentile $cpu1 0.95), (Get-Percentile $cpu1 1.0))
    Write-Host ("  RAM WorkingSet:     p50={0:N1} MB | max={1:N1} MB | Private: {2:N1}->{3:N1} MB ({4:+0.00;-0.00} MB/hr)" -f `
        (Get-Percentile $ws 0.50), (Get-Percentile $ws 1.0), $first.private_mb, $last.private_mb, $ramSlope)
    Write-Host ("  Handles / Threads:  handles={0}->{1} ({2:+0.0;-0.0}/hr) | threads p50={3} max={4}" -f `
        $first.handles, $last.handles, $hndSlope, (Get-Percentile $thr 0.50), (Get-Percentile $thr 1.0))
    Write-Host ("  Audio Block (10ms): p50={0:N1} us | p95-of-max={1:N1} us | worst-max={2:N1} us | lockMax={3:N1} us | jitterMax={4:N1} us" -f `
        (Get-Percentile $audP50 0.50), (Get-Percentile $audMax 0.95), (Get-Percentile $audMax 1.0), (Get-Percentile $lockMax 1.0), (Get-Percentile $jitMax 1.0))
    Write-Host ("  UI Frame Duration:  p95-of-max={0:N2} ms | worst={1:N2} ms | Total Xruns={2}" -f `
        (Get-Percentile $uiMax 0.95), (Get-Percentile $uiMax 1.0), $last.xruns_tot)
}

if ($audioSpikes.Count -gt 0) {
    Write-Host ""
    Write-Host "=== TOP AUDIO SPIKES (by total_us) ===" -ForegroundColor Yellow
    $audioSpikes | Sort-Object { [double]$_.total_us } -Descending | Select-Object -First $TopSpikes | ForEach-Object {
        $reasons = ($_.reasons -join ",")
        Write-Host ("  [{0}] total={1,7:N1}us (cap={2:N0} dsp={3:N0} vst={4:N0} mix={5:N0} ren={6:N0} lock={7:N0} jit={8:N0}) ch='{9}'({10:N0}us) xrun=+{11} [{12}]" -f `
            (Format-Ts $_.ts_ms), $_.total_us, $_.capture_us, $_.dsp_us, $_.vst_us, $_.mix_us, $_.render_us, $_.lock_wait_us, $_.jitter_us, `
            $_.slowest_ch, $_.slowest_ch_us, $_.xrun_delta, $reasons)
    }
}

if ($procSpikes.Count -gt 0) {
    Write-Host ""
    Write-Host "=== TOP PROCESS / CPU / RAM / UI SPIKES ===" -ForegroundColor Yellow
    $procSpikes | Sort-Object { [double]$_.cpu_1core_pct } -Descending | Select-Object -First $TopSpikes | ForEach-Object {
        $reasons = ($_.reasons -join ",")
        $thStr = ($_.top_threads | ForEach-Object { "tid:$($_.tid)(p$($_.prio))=$($_.cpu_ms)ms" }) -join ", "
        Write-Host ("  [{0}] cpu1c={1,5:N1}% ws={2:N1}MB({3:+0.0;-0.0}) priv={4:N1}MB({5:+0.0;-0.0}) uiMax={6:N1}ms vis={7} [{8}] | {9}" -f `
            (Format-Ts $_.ts_ms), $_.cpu_1core_pct, $_.ws_mb, $_.ws_delta_mb, $_.private_mb, $_.priv_delta_mb, $_.ui_max_ms, $_.ui_visible, $reasons, $thStr)
    }
}
Write-Host "============================================================" -ForegroundColor Cyan
