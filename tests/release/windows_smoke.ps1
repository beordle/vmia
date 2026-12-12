# Run from the staged directory with the production executable and a private rootfs pack.
$ErrorActionPreference = 'Stop'
$binary = Join-Path $PSScriptRoot 'vmia-windows-x86_64'
Expand-Archive -LiteralPath (Join-Path $PSScriptRoot 'vmia-windows-x86_64.zip') -DestinationPath $PSScriptRoot -Force
$vmia = Join-Path $binary 'vmia.exe'
$pack = Join-Path $PSScriptRoot 'counter.pack'
$env:VMIA_HOME = Join-Path $PSScriptRoot 'state'
New-Item -ItemType Directory -Path $env:VMIA_HOME -Force | Out-Null
$version = & $vmia --version
if ($LASTEXITCODE -ne 0 -or $version -cne (Get-Content (Join-Path $binary 'BUILD-INFO'))) {
    throw "Unexpected vmia version ($version)"
}
$version
$devices = & $vmia device list
if ($LASTEXITCODE -ne 0 -or -not ($devices -match '^DIRECTION')) {
    throw 'Audio device enumeration failed'
}

# The launcher must read this marker and a worker with an AppContainer token must get ACCESS_DENIED.
$marker = Join-Path $env:VMIA_HOME 'host-only.txt'
Set-Content -LiteralPath $marker -Value 'host-only'
& $vmia --check-isolation $marker
if ($LASTEXITCODE -ne 77) { throw "AppContainer marker check failed ($LASTEXITCODE)" }
Write-Output 'AppContainer denied access to the host marker'

& $vmia run --root $pack /usr/bin/overlay-fork
if ($LASTEXITCODE) { throw "Overlay directory fork failed ($LASTEXITCODE)" }

$expected = @(1..12 | ForEach-Object { "tick $_" }) + 'DONE'
$actual = & $vmia run --engine shadow --root $pack /usr/bin/counter
if ($LASTEXITCODE -ne 0) { throw "vmia run failed ($LASTEXITCODE)" }
$actual
if (($actual -join "`n") -cne ($expected -join "`n")) { throw 'Unexpected counter output' }

function Test-Continuation($label, $file, $prefix) {
    foreach ($mode in '--eager', '--lazy') {
        $blocked = @('A' | & $vmia restore --handoff --standby $mode --engine shadow --name target --root $pack $file)
        if (!$LASTEXITCODE -or ($blocked -join '') -cne 'READY') { throw "$label ran before grant" }
        $lines = @('G' | & $vmia restore --handoff --standby $mode --engine shadow --name target --root $pack $file)
        if ($lines[0] -cne 'READY') { throw "$label missing standby barrier" }
        $after = @($lines | Select-Object -Skip 1)
        if ($LASTEXITCODE -ne 0 -or !$after.Count) { throw "$label restore failed ($LASTEXITCODE)" }
        if ((($prefix + $after) -join "`n") -cne ($expected -join "`n")) { throw "$label counter discontinuity" }
        Write-Output "$label checkpoint $mode $($prefix[-1]) -> $($after[0]) ... DONE"
    }
}

# Freeze a live instance and require exactly one continuous sequence across restore.
$snapshot = Join-Path $env:VMIA_HOME 'counter.snap'
$start = New-Object System.Diagnostics.ProcessStartInfo
$start.FileName = $vmia
$start.UseShellExecute = $false
$start.RedirectStandardOutput = $true
$start.Arguments = 'run --handoff --name source --engine shadow --root "' + $pack + '" /usr/bin/counter'
$source = [System.Diagnostics.Process]::Start($start)
try {
    $first = $source.StandardOutput.ReadLineAsync()
    if (-not $first.Wait(15000) -or $first.Result -cne 'tick 1') { throw 'Named counter failed to start' }
    $held = @('C' | & $vmia snapshot --hold source $snapshot)
    if (($held -join '') -cne 'FROZEN') { throw 'Source did not freeze' }
    if ($LASTEXITCODE -ne 0) { throw "Snapshot failed ($LASTEXITCODE)" }
    if (-not $source.WaitForExit(15000)) { throw 'Snapshot committed but the source did not exit' }
    if ($source.ExitCode -ne 0) { throw "Source exited with status $($source.ExitCode)" }
    $before = @($first.Result)
    while (($line = $source.StandardOutput.ReadLine()) -ne $null) { $before += $line }
    $report = @(& $vmia preflight --root $pack $snapshot)
    if ($LASTEXITCODE -ne 0 -or !($report -match 'MATCH .*pack SHA-256') -or ($report -match '^tick ')) {
        throw "Unexpected mount inventory ($report)"
    }
    if (!($report -match '^/proc/sys/fs/binfmt_misc binfmt_misc rw INTERNAL')) {
        throw 'Missing instance binfmt_misc mount'
    }
    $report
    $missing = @(& $vmia preflight $snapshot)
    if ($LASTEXITCODE -ne 1 -or !($missing -match 'BLOCKED missing target binding')) {
        throw "Missing pack should block preflight ($missing)"
    }
    $changed = Join-Path $env:VMIA_HOME 'changed.pack'
    $bytes = [System.IO.File]::ReadAllBytes($pack)
    $bytes[-1] = $bytes[-1] -bxor 1
    [System.IO.File]::WriteAllBytes($changed, $bytes)
    $different = @(& $vmia preflight --root $changed $snapshot)
    if ($LASTEXITCODE -ne 1 -or !($different -match 'BLOCKED full SHA-256')) {
        throw "Same-sized replacement pack should block preflight ($different)"
    }
    $denied = @(& $vmia restore --handoff --lazy --root $changed $snapshot)
    if ($LASTEXITCODE -eq 0 -or ($denied -match '^tick ')) { throw "Unexpected handoff with changed pack" }
    Test-Continuation 'Windows' $snapshot $before
} finally {
    if (-not $source.HasExited) { $source.Kill() }
    $source.Dispose()
}

foreach ($scenario in 'single', 'pair') {
    $donor = Join-Path $PSScriptRoot "linux-$scenario"
    $ticks = @(Get-Content -LiteralPath "$donor.ticks")
    Test-Continuation "Linux -> Windows ($scenario)" "$donor.snap" $ticks
}
