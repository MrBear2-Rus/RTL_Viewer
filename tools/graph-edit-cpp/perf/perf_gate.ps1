# Engine latency gate.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File perf/perf_gate.ps1 [-Samples 3] [-Update]
#
# Runs the engine the way the viewer does (perf/session-bench, no CLI envelope) on
# the two in-repo fixtures and compares the *median* of several runs against
# perf/budget.json. A regression is a median above its budget; -Update rewrites the
# budget from this run after printing it, for a deliberate change of baseline.
#
# Each sample measures three things, because they are three different costs:
#   open_fresh - a new work directory
#   open_reopen - the same work directory again (parent revision loaded and validated)
#   apply      - one real edit inside the reopened session
#   state      - the second State call of the round, which is what a viewer pays on
#                every pan, zoom or selection once the projection is warm
#
# The median is used because a single run on a shared machine is not a measurement:
# this box moves by ±10% between runs, and the minimum is not a summary either.
[CmdletBinding()]
param(
    [int]$Samples = 3,
    [switch]$Update,
    [switch]$Force,
    [string]$BuildDir = 'build-local'
)

$ErrorActionPreference = 'Stop'

# Walk up until the checkout root (the directory that holds CMakeLists.txt).
$repo = $PSScriptRoot
while ($repo -and -not (Test-Path (Join-Path $repo 'CMakeLists.txt'))) {
    $repo = Split-Path -Parent $repo
}
if (-not $repo) { Write-Host 'cannot locate the repository root' -ForegroundColor Red; exit 2 }
$bench = Join-Path $repo "$BuildDir/session-bench.exe"
if (-not (Test-Path $bench)) {
    Write-Host "session-bench.exe not found in $BuildDir; build the target first:" -ForegroundColor Red
    Write-Host "  cmake --build $BuildDir --target session-bench"
    exit 2
}
$env:PATH = (Join-Path $repo $BuildDir) + ';' + $env:PATH

$fixtures = [ordered]@{
    'medium-60' = Join-Path $repo 'docs/graph-engine-performance/data/fixture-medium-60/project.json'
    'picorv32'  = Join-Path $repo 'docs/graph-engine-performance/data/fixture-picorv32/project.json'
}

function Get-Median([double[]]$values) {
    $sorted = @($values | Sort-Object)
    $mid = [int][math]::Floor($sorted.Count / 2)
    if ($sorted.Count % 2 -eq 1) { return $sorted[$mid] }
    return ($sorted[$mid - 1] + $sorted[$mid]) / 2.0
}

function Get-Metric([string]$text, [string]$name) {
    $match = [regex]::Match($text, $name + '\s+([\d.]+) ms\s+ok=1')
    if (-not $match.Success) { throw "session-bench did not report '$name' with ok=1:`n$text" }
    return [double]$match.Groups[1].Value
}

function Get-LastMetric([string]$text, [string]$name) {
    $matches = [regex]::Matches($text, $name + '\s+([\d.]+) ms\s+ok=1')
    if ($matches.Count -eq 0) { throw "session-bench did not report '$name' with ok=1:`n$text" }
    return [double]$matches[$matches.Count - 1].Groups[1].Value
}

# A sample can fail for reasons that have nothing to do with the engine: the host
# occasionally refuses to create the work directory right after it was deleted (virus
# scanners hold handles). Retrying once keeps an environmental hiccup from looking
# like a latency regression; a real failure fails both attempts.
function Invoke-Bench([string]$Config, [string]$Work) {
    $attempts = 0
    while ($true) {
        $attempts++
        $text = & $bench $Config $Work 1 2>&1 | Out-String
        try {
            [void](Get-Metric $text 'Open')
            return $text
        } catch {
            if ($attempts -ge 2) { throw }
            Start-Sleep -Milliseconds 700
            if (Test-Path $Work) { Remove-Item -Recurse -Force $Work -ErrorAction SilentlyContinue }
            New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Work) | Out-Null
        }
    }
}

function Measure-Fixture([string]$Name, [string]$Config, [int]$Count) {
    $work = Join-Path $repo "out/perf-gate/$Name"
    $fresh = @(); $reopen = @(); $apply = @(); $state = @()
    for ($i = 0; $i -lt $Count; $i++) {
        if (Test-Path $work) { Remove-Item -Recurse -Force $work }
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $work) | Out-Null
        $fresh += Get-Metric (Invoke-Bench $Config $work) 'Open'
        $second = Invoke-Bench $Config $work
        $reopen += Get-Metric $second 'Open'
        $apply += Get-Metric $second 'Apply'
        # The round calls State twice: the first pays the cold projection, the second is
        # the warm one a viewer sees.
        $state += Get-LastMetric $second 'State'
    }
    return [ordered]@{
        open_fresh_ms  = [math]::Round((Get-Median $fresh), 1)
        open_reopen_ms = [math]::Round((Get-Median $reopen), 1)
        apply_ms       = [math]::Round((Get-Median $apply), 1)
        state_ms       = [math]::Round((Get-Median $state), 1)
        samples        = $Count
        runs           = [ordered]@{ fresh = $fresh; reopen = $reopen; apply = $apply; state = $state }
    }
}

$metrics = @('open_fresh_ms', 'open_reopen_ms', 'apply_ms', 'state_ms')
$measured = [ordered]@{}
foreach ($name in $fixtures.Keys) {
    Write-Host ("measuring {0} ({1} samples)" -f $name, $Samples)
    $measured[$name] = Measure-Fixture $name $fixtures[$name] $Samples
}

$budgetPath = Join-Path $PSScriptRoot 'budget.json'
# A run that is already over the recorded budget is not a new baseline: it can be a
# busy machine (every metric drifts up together) and rewriting the budget from it would
# quietly widen the guard. Updating therefore requires the run to pass the current
# budget first; -Force rewrites it anyway, deliberately.
$previous = $null
if (Test-Path $budgetPath) { $previous = Get-Content $budgetPath -Raw | ConvertFrom-Json }
if ($Update -and $null -ne $previous -and -not $Force) {
    $over = @()
    foreach ($name in $measured.Keys) {
        $entry = $measured[$name]
        $limits = $previous.fixtures.$name
        if ($null -eq $limits) { continue }
        foreach ($metric in $metrics) {
            $budgeted = [double]$limits.$metric
            # A budget under 10 ms is a measurement of something tiny, and the host's jitter on a
            # tiny metric is a fraction of a millisecond: 3 ms against 3.4 ms is noise, not a
            # regression. Give every sub-10 ms budget one millisecond of absolute slack so the
            # gate fails on changes and not on scheduling.
            $slack = if ($budgeted -gt 0 -and $budgeted -le 10) { 1.0 } else { 0.0 }
            if ($budgeted -gt 0 -and $entry[$metric] -gt ($budgeted + $slack)) {
                $over += ("{0} {1} = {2} ms (budget {3} ms, slack {4} ms)" -f $name, $metric,
                          $entry[$metric], $budgeted, $slack)
            }
        }
    }
    if ($over.Count -gt 0) {
        Write-Host 'refusing to rewrite the budget from a run that is over it:' -ForegroundColor Red
        foreach ($line in $over) { Write-Host ("  " + $line) -ForegroundColor Red }
        Write-Host 'a busy machine moves every metric together; re-run when it is idle, or pass -Force' -ForegroundColor Yellow
        exit 1
    }
}

if ($Update -or -not (Test-Path $budgetPath)) {
    $budget = [ordered]@{
        note      = 'median of session-bench runs; a regression is a median above the budget'
        generated = (Get-Date -Format 'yyyy-MM-dd HH:mm')
        fixtures  = [ordered]@{}
    }
    foreach ($name in $measured.Keys) {
        $entry = $measured[$name]
        $limits = [ordered]@{}
        foreach ($metric in $metrics) {
            $fresh = [math]::Round($entry[$metric] * 1.5, 0)
            # A ratchet: a run may tighten a limit but never widen it, so a slow day
            # cannot quietly erode the guard. -Force is the deliberate way to widen one.
            $limits[$metric] = $fresh
            if (-not $Force -and (Test-Path $budgetPath)) {
                $existing = $previous.fixtures.$name.$metric
                if ($null -ne $existing -and [double]$existing -gt 0 -and [double]$existing -lt $fresh) {
                    $limits[$metric] = [math]::Round([double]$existing, 0)
                }
            }
        }
        $budget.fixtures[$name] = $limits
    }
    $budget | ConvertTo-Json -Depth 6 | Set-Content -Path $budgetPath -Encoding utf8
    Write-Host "budget written to $budgetPath (measured median plus a 50% margin)" -ForegroundColor Yellow
}

$budget = Get-Content $budgetPath -Raw | ConvertFrom-Json
$failed = 0
foreach ($name in $measured.Keys) {
    $entry = $measured[$name]
    $limit = $budget.fixtures.$name
    if (-not $limit) { Write-Host ("{0,-10} no budget entry" -f $name); continue }
    foreach ($metric in $metrics) {
        $value = $entry[$metric]
        $allowed = $limit.$metric
        # Same rule as the update guard above: a sub-10 ms budget is a measurement of something
        # tiny, where a fraction of a millisecond is scheduling noise rather than a regression.
        $slack = if ($allowed -gt 0 -and $allowed -le 10) { 1.0 } else { 0.0 }
        $ok = $allowed -gt 0 -and $value -le ($allowed + $slack)
        if (-not $ok) { $failed++ }
        Write-Host ("{0,-10} {1,-15} {2,9:N1} ms   budget {3,9:N0} ms (+{4:N0})   {5}" -f `
            $name, $metric, $value, $allowed, $slack, $(if ($ok) { 'within' } else { 'OVER' })) `
            -ForegroundColor $(if ($ok) { 'Green' } else { 'Red' })
    }
    $runs = $entry.runs
    Write-Host ("{0,-10} runs: fresh [{1}]  reopen [{2}]  apply [{3}]  state [{4}]" -f $name,
        (($runs.fresh | ForEach-Object { [math]::Round($_, 0) }) -join ','),
        (($runs.reopen | ForEach-Object { [math]::Round($_, 0) }) -join ','),
        (($runs.apply | ForEach-Object { [math]::Round($_, 0) }) -join ','),
        (($runs.state | ForEach-Object { [math]::Round($_, 0) }) -join ','))
}

if ($failed -gt 0) {
    Write-Host "engine latency gate: $failed metric(s) over budget" -ForegroundColor Red
    exit 1
}
Write-Host 'engine latency gate: within budget' -ForegroundColor Green
exit 0
