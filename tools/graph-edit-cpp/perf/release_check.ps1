# One-command release check for the graph-edit engine.
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File perf/release_check.ps1 [-Samples 3] [-SkipBuild]
#
# Steps, in order, each reported by name:
#   1. build        the CLI, the bench and the six suites
#   2. suites       the six unit suites
#   3. fingerprints the revision ids in perf/fingerprints.json, across the two runs a
#                   revision chain is built from: a fresh open, then a reopen plus one
#                   edit (which also exercises reading the recorded artifacts back)
#   4. gate         perf/perf_gate.ps1 (medians against perf/budget.json)
#
# Exit codes: 0 everything passed, 1 a check failed, 2 the environment cannot run it.
#
# Note on the suites: a machine can refuse directory creation for an executable in a
# directory it has not accepted yet (see docs, round 20). If the suites fail with
# "cannot create directories: Permission denied" right after a fresh configure, run
# this against the build directory that already works, or pin SIGFLOW_TEST_TMP.
[CmdletBinding()]
param(
    [string]$BuildDir = 'build-local',
    [int]$Samples = 3,
    [switch]$SkipBuild
)

$ErrorActionPreference = 'Stop'

$repo = $PSScriptRoot
while ($repo -and -not (Test-Path (Join-Path $repo 'CMakeLists.txt'))) {
    $repo = Split-Path -Parent $repo
}
if (-not $repo) { Write-Host 'cannot locate the repository root' -ForegroundColor Red; exit 2 }
$build = Join-Path $repo $BuildDir
$perf = Join-Path $repo 'Lab_Bear2/RTL_Viewer_Bear2/tools/graph-edit-cpp/perf'
$work = Join-Path $repo 'out/release-check'

# Target and executable names are the same in this tree (the CMake target for
# `graph-edit-codec-test.exe` is `graph-edit-codec-test`).
$suites = @(
    'graph-edit-layout_test',
    'graph-edit-codec-test',
    'graph-edit-transaction-test',
    'graph-edit-u2_layers_test',
    'graph-edit-u2_store_test',
    'graph-edit-graph_blocks_test',
    'graph-edit-digest_identity_test',
    'graph-edit-prune_test',
    'graph-edit-undo_redo_test',
    'graph-edit-split_definition_test',
    'graph-edit-structural_ops_test',
    'graph-edit-port_facts_test',
    'graph-edit-port_decl_test',
    'graph-edit-port_edit_test',
    'graph-edit-port_rename_candidate_test',
    'graph-edit-port_commit_test',
    'graph-edit-port_panel_test',
    'graph-edit-u2_session_e2e_test'
)
$targets = @('graph-edit-cli', 'session-bench') + $suites

$failures = New-Object System.Collections.ArrayList
function Report([string]$name, [bool]$ok, [string]$detail) {
    Write-Host ("{0,-13} {1,-5} {2}" -f $name, $(if ($ok) { 'ok' } else { 'FAIL' }), $detail) `
        -ForegroundColor $(if ($ok) { 'Green' } else { 'Red' })
    if (-not $ok) { [void]$failures.Add($name) }
}

if (-not (Test-Path $build)) {
    Write-Host "build directory not found: $build" -ForegroundColor Red
    exit 2
}
$env:PATH = $build + ';' + $env:PATH

# ---- 1. build ---------------------------------------------------------------
if ($SkipBuild) {
    Report 'build' $true 'skipped'
} else {
    $output = & cmake --build $build '--target' @targets '-j' 8 2>&1 | Out-String
    $built = $LASTEXITCODE -eq 0
    Report 'build' $built $(if ($built) { "$($targets.Count) targets" } else { 'see build output' })
    if (-not $built) { Write-Host $output; exit 1 }
}
$cli = Join-Path $build 'graph-edit-cli.exe'
if (-not (Test-Path $cli)) { Write-Host "missing $cli" -ForegroundColor Red; exit 2 }

# ---- 2. suites --------------------------------------------------------------
$bad = @()
foreach ($suite in $suites) {
    $exe = Join-Path $build "$suite.exe"
    if (-not (Test-Path $exe)) { $bad += "$suite (missing)"; continue }
    & $exe 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { $bad += $suite }
}
Report 'suites' ($bad.Count -eq 0) $(if ($bad.Count -eq 0) { "$($suites.Count) passed" } else { ($bad -join ', ') })

# ---- 3. fingerprints --------------------------------------------------------
$spec = Get-Content (Join-Path $perf 'fingerprints.json') -Raw | ConvertFrom-Json
New-Item -ItemType Directory -Force -Path $work | Out-Null

function Invoke-Steps([string]$name, $steps) {
    $scriptPath = Join-Path $work "$name.json"
    $outPath = Join-Path $work "$name.out.json"
    if (Test-Path $outPath) { Remove-Item $outPath -Force }
    @{ schema = 'sigflow.sgraph-cpp-script/1'; keep_going = $true; steps = $steps } |
        ConvertTo-Json -Depth 8 | Set-Content -Path $scriptPath -Encoding utf8
    # --summary keeps the result small: a full payload for a real design is tens of MB.
    & $cli --script $scriptPath --out $outPath --summary 2>&1 | Out-Null
    if (-not (Test-Path $outPath)) { return $null }
    return (Get-Content $outPath -Raw | ConvertFrom-Json).results
}

$mismatch = @()
foreach ($name in $spec.fixtures.PSObject.Properties.Name) {
    $fixture = $spec.fixtures.$name
    $config = Join-Path $repo $fixture.config
    if (-not (Test-Path $config)) { $mismatch += "$name (no fixture)"; continue }
    $keys = $fixture.PSObject.Properties.Name
    if (-not ($keys -contains 'fresh_revision_id')) { $mismatch += "$name (no fingerprint)"; continue }

    $dir = Join-Path $work $name
    if (Test-Path $dir) { Remove-Item -Recurse -Force $dir }

    # Run 1: a fresh open creates the root revision.
    $first = Invoke-Steps "$name-1-fresh" @(@{ cmd = 'open'; config = $config; work = $dir })
    if (-not $first) { $mismatch += "$name (open produced no result)"; continue }
    if ($first[0].revision_id -ne $fixture.fresh_revision_id) { $mismatch += "$name fresh" }

    if ($keys -contains 'edit') {
        # Run 2: the reopen publishes a child of the root (reading the recorded
        # artifacts back) and the edit publishes a child of that.
        $second = Invoke-Steps "$name-2-reopen-edit" @(
            @{ cmd = 'open'; config = $config; work = $dir },
            @{ cmd = 'apply'; op = $fixture.edit }
        )
        if (-not $second -or $second.Count -lt 2) { $mismatch += "$name (reopen+edit failed)"; continue }
        if ($second[0].revision_id -ne $fixture.reopen_revision_id) { $mismatch += "$name reopen" }
        if ($second[1].revision_id -ne $fixture.edit_revision_id) { $mismatch += "$name edit" }
    }
}
Report 'fingerprints' ($mismatch.Count -eq 0) $(if ($mismatch.Count -eq 0) { 'fresh, reopen and edit ids unchanged' } else { ($mismatch -join ', ') })

# ---- 4. latency gate --------------------------------------------------------
# The gate writes an OVER line to stderr when a metric misses, and this script runs with
# $ErrorActionPreference = 'Stop': without this, a failing gate would abort the check instead
# of being reported as a failed check.
$gateOut = @()
$gateOk = $false
$previousPreference = $ErrorActionPreference
$ErrorActionPreference = 'Continue'
try {
    $gateOut = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $perf 'perf_gate.ps1') `
        -Samples $Samples -BuildDir $BuildDir 2>&1
    $gateOk = $LASTEXITCODE -eq 0
} finally {
    $ErrorActionPreference = $previousPreference
}

# A failing gate names the metric that missed its budget: "over budget" alone leaves the
# reader to re-run the gate by hand to find out what happened.
$gateDetail = 'within budget'
if (-not $gateOk) {
    $overLines = @($gateOut | Where-Object { $_ -match 'OVER' } | ForEach-Object { ($_ -replace '\s+', ' ').Trim() })
    if ($overLines.Count -gt 0) {
        $gateDetail = 'over budget: ' + ($overLines -join '; ')
    } else {
        # Not every failure is a budget overrun (a bench run can fail outright); say what the
        # gate last printed instead of leaving the reader to re-run it.
        $tail = @($gateOut | Where-Object { $_ -match '\S' } | Select-Object -Last 3 |
            ForEach-Object { ($_ -replace '\s+', ' ').Trim() })
        $gateDetail = if ($tail.Count -gt 0) { 'gate failed: ' + ($tail -join ' | ') } else { 'gate failed' }
    }
}
Report 'gate' $gateOk $gateDetail

# ---- 5. the graph-block round trip ----------------------------------------
# On the graphs the fixtures actually produced: a graph cut into blocks and assembled
# again has to be the same bytes, otherwise block addressing cannot be switched on.
$blocksExe = Join-Path $build 'graph-edit-graph_blocks_test.exe'
if (Test-Path $blocksExe) {
    $graphPaths = @()
    foreach ($name in $spec.fixtures.PSObject.Properties.Name) {
        $snapshots = Join-Path (Join-Path $work $name) 'cpp-engine/snapshots'
        if (-not (Test-Path $snapshots)) { continue }
        $found = Get-ChildItem $snapshots -Directory |
            ForEach-Object { Join-Path $_.FullName 'graph.json' } |
            Where-Object { Test-Path $_ } | Select-Object -First 1
        if ($found) { $graphPaths += $found }
    }
    $blocksOk = $false
    if ($graphPaths.Count -eq 0) {
        $blocksOk = $true   # nothing recorded to check is not a failure of the check
    } else {
        $blocksOut = & $blocksExe @graphPaths 2>&1 | Out-String
        $blocksOk = ($LASTEXITCODE -eq 0) -and ($blocksOut -match 'SUMMARY graph_blocks_test passed')
    }
    Report 'blocks' $blocksOk ("{0} graph(s): assemble is the same bytes" -f $graphPaths.Count)
}

if ($failures.Count -gt 0) {
    Write-Host ("release check failed: " + ($failures -join ', ')) -ForegroundColor Red
    exit 1
}
Write-Host 'release check passed' -ForegroundColor Green
exit 0
