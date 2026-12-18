# measure.ps1 - runs the WebView2 orb host for one scenario and records
# process-tree RAM / CPU / GPU plus the page's own frame statistics.
#
#   powershell -ExecutionPolicy Bypass -File scripts\measure.ps1 -Name idle-30 `
#       -Seconds 60 -Script idle -Query "ui=min&quality=auto&idlecap=30"
#
# Output: results\<Name>.json (summary) and results\raw\<Name>.{csv,jsonl}.
# What is measured, and how:
#   * Process tree = the host exe + every descendant (WebView2 browser, GPU,
#     renderer, utility processes), found through Win32_Process.ParentProcessId.
#   * RAM: WorkingSet64 (what is resident) and PrivateMemorySize64 (private
#     commit, close to Task Manager's "Memory" column), summed over the tree.
#   * CPU: delta of TotalProcessorTime over wall time. Reported both as % of
#     the whole machine and as % of one core.
#   * GPU: "\GPU Engine(pid_*_engtype_3D)\Utilization Percentage" summed over
#     the tree's PIDs (Windows performance counters).
#   * Frames: from the page's stats messages in the host log (worker rAF).
# The first WarmupSeconds are excluded from averages (start-up transient).
param(
    [Parameter(Mandatory = $true)][string]$Name,
    [int]$Seconds = 60,
    [string]$Script = 'cycle',
    [string]$Query = 'ui=min',
    [string]$Page = 'index.html',
    [int]$WarmupSeconds = 8,
    [int]$Width = 520,
    [int]$Height = 520,
    [int]$GpuEvery = 5,
    [int]$IntervalMs = 1000,
    # Option-C proxy: measure the same page in Microsoft Edge (--app window, fresh
    # profile) instead of the WebView2 host. Requires the dev server on :5180.
    [string]$EdgeAppUrl = '',
    # Extra host switches, e.g. "--hide-every 600 --hide-for 60 --user-data C:\tmp\p1".
    [string]$ExtraArgs = ''
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$exe = Join-Path $root 'host-webview2\build\Release\orb_host_webview2.exe'
$resultsDir = Join-Path $root 'results'
$rawDir = Join-Path $resultsDir 'raw'
New-Item -ItemType Directory -Force -Path $rawDir | Out-Null
$logPath = Join-Path $rawDir "$Name.jsonl"
$csvPath = Join-Path $rawDir "$Name.csv"
$cores = [Environment]::ProcessorCount

function Get-Tree([int]$rootPid) {
    $all = Get-CimInstance Win32_Process -Property ProcessId, ParentProcessId, Name, CommandLine
    $ids = New-Object System.Collections.Generic.HashSet[int]
    [void]$ids.Add($rootPid)
    $changed = $true
    while ($changed) {
        $changed = $false
        foreach ($p in $all) {
            if ($ids.Contains([int]$p.ParentProcessId) -and -not $ids.Contains([int]$p.ProcessId)) {
                [void]$ids.Add([int]$p.ProcessId); $changed = $true
            }
        }
    }
    $all | Where-Object { $ids.Contains([int]$_.ProcessId) }
}

function Get-Kind($cim) {
    if ($cim.Name -notlike 'msedgewebview2*') { return 'host' }
    if ($cim.CommandLine -match '--type=([a-z\-]+)') {
        $t = $Matches[1]
        if ($t -eq 'utility' -and $cim.CommandLine -match 'NetworkService') { return 'network' }
        return $t
    }
    return 'browser'
}

# PowerShell 5.1 Start-Process does not quote array arguments: quote by hand.
function Q([string]$s) { '"' + $s + '"' }
$hostArgs = "--seconds $Seconds --script $(Q $Script) --query $(Q $Query) --page $(Q $Page) " +
            "--log $(Q $logPath) --width $Width --height $Height $ExtraArgs"
$edgeProfile = $null
if ($EdgeAppUrl) {
    $edge = "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe"
    $edgeProfile = Join-Path $env:TEMP ("arnday-orb-edge-" + [Guid]::NewGuid().ToString('N'))
    $edgeArgs = "--app=$(Q $EdgeAppUrl) --user-data-dir=$(Q $edgeProfile) --no-first-run " +
                "--no-default-browser-check --window-size=$Width,$Height"
    $proc = Start-Process -FilePath $edge -ArgumentList $edgeArgs -PassThru
    $stopAt = (Get-Date).AddSeconds($Seconds)
} else {
    $proc = Start-Process -FilePath $exe -ArgumentList $hostArgs -PassThru
    $stopAt = [DateTime]::MaxValue
}
$samples = New-Object System.Collections.Generic.List[object]
$prevCpu = @{}
$prevT = Get-Date
$t0 = $prevT
$tree = @()
$treeAt = [DateTime]::MinValue

while (-not $proc.HasExited) {
    Start-Sleep -Milliseconds $IntervalMs
    if ($proc.HasExited) { break }
    if ((Get-Date) -ge $stopAt) {
        # Edge has no --seconds switch: close the whole tree ourselves.
        foreach ($c in @(Get-Tree $proc.Id)) { Stop-Process -Id $c.ProcessId -Force -ErrorAction SilentlyContinue }
        break
    }
    # Enumerating processes through CIM is slow (~1-2 s): refresh the tree only
    # every 15 s; WebView2 creates its processes in the first seconds anyway.
    if (((Get-Date) - $treeAt).TotalSeconds -ge 15 -or ($tree.Count -lt 6 -and ((Get-Date) - $t0).TotalSeconds -lt 10)) {
        try { $tree = @(Get-Tree $proc.Id); $treeAt = Get-Date } catch { continue }
    }
    $now = Get-Date
    $wall = ($now - $prevT).TotalSeconds
    $prevT = $now
    $ws = 0L; $priv = 0L; $cpuDelta = 0.0
    $byKind = @{}
    $pids = @()
    foreach ($c in $tree) {
        $p = Get-Process -Id $c.ProcessId -ErrorAction SilentlyContinue
        if (-not $p) { continue }
        $pids += $p.Id
        $ws += $p.WorkingSet64; $priv += $p.PrivateMemorySize64
        $cpu = $p.TotalProcessorTime.TotalSeconds
        # NB: 0.0, not 0 - with an int first argument PowerShell picks
        # Math.Max(Int32, Int32) and truncates sub-second deltas to zero.
        if ($prevCpu.ContainsKey($p.Id)) { $cpuDelta += [Math]::Max(0.0, $cpu - $prevCpu[$p.Id]) }
        $prevCpu[$p.Id] = $cpu
        $k = Get-Kind $c
        if (-not $byKind.ContainsKey($k)) { $byKind[$k] = 0L }
        $byKind[$k] += $p.PrivateMemorySize64
    }
    # The GPU counter query is the heaviest part of sampling (it walks every
    # GPU engine instance on the machine); take it only every 5th sample so the
    # sampler itself does not disturb the measurement.
    $gpu = -1.0
    $sampleIndex = $samples.Count
    if ($GpuEvery -gt 0 -and ($sampleIndex % $GpuEvery) -eq 0) {
        $gpu = 0.0
        try {
            $ctr = Get-Counter -Counter '\GPU Engine(*engtype_3D)\Utilization Percentage' -ErrorAction Stop
            foreach ($s in $ctr.CounterSamples) {
                if ($s.InstanceName -match 'pid_(\d+)_') {
                    if ($pids -contains [int]$Matches[1]) { $gpu += $s.CookedValue }
                }
            }
        } catch { $gpu = -1 }
    }
    $elapsed = ($now - $t0).TotalSeconds
    $samples.Add([pscustomobject]@{
        t = [Math]::Round($elapsed, 1)
        procs = $tree.Count
        wsMB = [Math]::Round($ws / 1MB, 1)
        privateMB = [Math]::Round($priv / 1MB, 1)
        cpuMachinePct = if ($wall -gt 0) { [Math]::Round(100 * $cpuDelta / $wall / $cores, 2) } else { 0 }
        cpuOneCorePct = if ($wall -gt 0) { [Math]::Round(100 * $cpuDelta / $wall, 1) } else { 0 }
        gpu3dPct = [Math]::Round($gpu, 1)
        privByKind = ($byKind.GetEnumerator() | Sort-Object Name | ForEach-Object { "$($_.Name)=$([Math]::Round($_.Value / 1MB, 1))" }) -join ';'
    })
}

$samples | Export-Csv -NoTypeInformation -Path $csvPath
$steady = @($samples | Where-Object { $_.t -ge $WarmupSeconds })
if ($steady.Count -eq 0) { $steady = @($samples) }
function Avg($xs) { if (@($xs).Count -eq 0) { return $null }; [Math]::Round((@($xs) | Measure-Object -Average).Average, 2) }
function Max($xs) { if (@($xs).Count -eq 0) { return $null }; [Math]::Round((@($xs) | Measure-Object -Maximum).Maximum, 2) }

# Page-side frame statistics + host milestones.
$lines = if (Test-Path $logPath) { Get-Content $logPath } else { @() }
$stats = @(); $rtt = @(); $milestones = @{}
foreach ($l in $lines) {
    try { $j = $l | ConvertFrom-Json } catch { continue }
    if ($j.page -and $j.page.type -eq 'stats') {
        if ($j.tMs / 1000 -ge $WarmupSeconds) { $stats += $j.page }
    } elseif ($j.host -eq 'rtt') { $rtt += $j.ms }
    elseif ($j.host) {
        if ($j.PSObject.Properties.Name -contains 'sinceProcessStartMs') { $milestones[$j.host] = [Math]::Round($j.sinceProcessStartMs, 0) }
        elseif (-not $milestones.ContainsKey($j.host)) { $milestones[$j.host] = [Math]::Round($j.tMs, 0) }
    }
}
$firstPriv = if ($steady.Count -gt 0) { $steady[0].privateMB } else { $null }
$lastPriv = if ($steady.Count -gt 0) { $steady[$steady.Count - 1].privateMB } else { $null }

$summary = [ordered]@{
    name = $Name; seconds = $Seconds; script = $Script; query = $Query; page = $Page
    samples = $samples.Count; warmupSeconds = $WarmupSeconds
    processes = Max ($steady | ForEach-Object procs)
    workingSetMB = @{ avg = Avg ($steady | ForEach-Object wsMB); max = Max ($steady | ForEach-Object wsMB) }
    privateMB = @{ avg = Avg ($steady | ForEach-Object privateMB); max = Max ($steady | ForEach-Object privateMB);
                   first = $firstPriv; last = $lastPriv }
    privateByKindLast = if ($steady.Count -gt 0) { $steady[$steady.Count - 1].privByKind } else { '' }
    cpuMachinePct = @{ avg = Avg ($steady | ForEach-Object cpuMachinePct); max = Max ($steady | ForEach-Object cpuMachinePct) }
    cpuOneCorePct = @{ avg = Avg ($steady | ForEach-Object cpuOneCorePct); max = Max ($steady | ForEach-Object cpuOneCorePct) }
    gpu3dPct = @{ avg = Avg ($steady | Where-Object { $_.gpu3dPct -ge 0 } | ForEach-Object gpu3dPct);
                  max = Max ($steady | Where-Object { $_.gpu3dPct -ge 0 } | ForEach-Object gpu3dPct) }
    fps = @{ avg = Avg ($stats | ForEach-Object fps); min = if ($stats.Count) { [Math]::Round(($stats | Measure-Object fps -Minimum).Minimum, 1) } else { $null } }
    drawnPerSecond = Avg ($stats | ForEach-Object rendered)
    frameP50Ms = Avg ($stats | ForEach-Object p50)
    frameP95Ms = Avg ($stats | ForEach-Object p95)
    frameP99Ms = Avg ($stats | ForEach-Object p99)
    frameMaxMs = Max ($stats | ForEach-Object max)
    longFramePct = Avg ($stats | ForEach-Object longFramePct)
    tiers = (@($stats | ForEach-Object tier) | Select-Object -Unique) -join ','
    tierChanges = Max ($stats | ForEach-Object tierChanges)
    jsHeapMB = @{ first = if ($stats.Count) { $stats[0].heapMB } else { $null }; last = if ($stats.Count) { $stats[$stats.Count - 1].heapMB } else { $null } }
    rttMs = @{ avg = Avg $rtt; max = Max $rtt; count = $rtt.Count }
    milestonesMs = $milestones
}
$summaryPath = Join-Path $resultsDir "$Name.json"
$summary | ConvertTo-Json -Depth 5 | Set-Content -Encoding utf8 -Path $summaryPath
$summary | ConvertTo-Json -Depth 5
