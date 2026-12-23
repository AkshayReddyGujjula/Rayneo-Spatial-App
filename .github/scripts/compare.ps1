# Runs the original (./old) and the optimised (./new) build on this machine,
# alternating, and prints "@@compare {json}" lines. Used by perf-ci.yml when a
# commit message contains [compare].
$ErrorActionPreference = 'Continue'
$root = (Get-Location).Path
$rounds = 5

function Emit($table) { '@@compare ' + ($table | ConvertTo-Json -Compress) }

Get-CimInstance Win32_VideoController | ForEach-Object {
    "display adapter: $($_.Name) $($_.CurrentHorizontalResolution)x$($_.CurrentVerticalResolution)@$($_.CurrentRefreshRate)" }

# --- The engine itself, drawing its test screens on this machine's display ---
function Measure-Engine($side, $round) {
    $dir = "$root\$side"
    $exe = "$dir\build\spatial_desk.exe"
    $status = "$root\status-$side.txt"
    Remove-Item $status, "$root\telemetry-$side.csv" -ErrorAction SilentlyContinue
    $p = Start-Process $exe -ArgumentList @('--no-virtual-displays', '--no-imu', '--monitor', '0',
        '--status', $status, '--log', "$root\telemetry-$side.csv") -WorkingDirectory $dir -PassThru `
        -RedirectStandardOutput "$root\engine-$side.txt" -RedirectStandardError "$root\engine-$side.err"
    Start-Sleep 5
    if ($p.HasExited) { "engine $side exited early"; Get-Content "$root\engine-$side.txt" -Tail 15; return }
    # Cycle counts: the CPU times of Windows advance in 15.6 ms ticks.
    $line = & "$root\new\build\controller_probe.exe" --pid $p.Id --seconds 15 | Where-Object { $_ -like '@@bench*' }
    if (-not $line) { "engine $side could not be measured"; Stop-Process $p -Force; return }
    $used = ($line -replace '^@@bench ', '' | ConvertFrom-Json).cpu_ms_per_s
    $p.Refresh()
    $fps = [double](((Get-Content $status | Select-String '^fps=').Line) -replace 'fps=', '')
    Emit ([ordered]@{ what = 'engine'; side = $side; round = $round; fps = $fps
        cpu_ms_per_s = [math]::Round($used, 2)
        cpu_ms_per_frame = [math]::Round($used / [math]::Max($fps, 1), 3)
        private_mib = [math]::Round($p.PrivateMemorySize64 / 1MB, 1)
        working_set_mib = [math]::Round($p.WorkingSet64 / 1MB, 1); threads = $p.Threads.Count })
    Stop-Process $p -Force; $p.WaitForExit()
}

# --- The controller window, shown and hidden, without and with an engine ---
function Measure-Controller($side, $engine) {
    $dir = "$root\$side"
    '{"onboarding_complete": true}' | Set-Content -Encoding ascii "$dir\config\app.json"
    $arguments = @("`"$dir\build\RayNeo Spatial.exe`"", '--seconds', '20')
    if ($engine) { $arguments += @('--engine', "$dir\logs") }
    & "$root\new\build\controller_probe.exe" @arguments | ForEach-Object {
        if ($_ -like '@@bench*') { $_ -replace '^@@bench \{', "@@compare {`"what`":`"controller`",`"side`":`"$side`"," } else { $_ } }
}

for ($round = 1; $round -le $rounds; $round++) {
    foreach ($side in 'old', 'new') {
        Measure-Engine $side $round
        if ($round -gt 3) { continue }
        "imu $side round $round"
        & "$root\$side\build\imu_bench.exe" --samples 500000 --mag --raw-log "$root\imu-$side.csv" |
            ForEach-Object { "imu[$side] $_" }
        if ($round -eq 1) { "raw log $side sha256 " + (Get-FileHash "$root\imu-$side.csv").Hash }
        & "$root\$side\build\ui_snapshot.exe" --out "$root\ui-$side" --bench 20 --bench-size 2880x1760@168 --only 1280x800 |
            ForEach-Object { "ui[$side] $_" }
    }
}
foreach ($engine in $false, $true) {
    foreach ($side in 'old', 'new', 'old', 'new') { Measure-Controller $side $engine }
}
exit 0
