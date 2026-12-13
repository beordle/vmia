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

# Speak the controller's binary protocol directly. A PowerShell text pipeline
# can add an encoding preamble and line terminator to the one-byte grant.
function Invoke-Gate($arguments, $marker, [byte]$decision, $abort) {
    $info = New-Object System.Diagnostics.ProcessStartInfo
    $info.FileName = $vmia
    $info.Arguments = $arguments
    $info.UseShellExecute = $false
    $info.RedirectStandardInput = $true
    $info.RedirectStandardOutput = $true
    # .NET Framework's Process.Start constructs an auto-flushing StreamWriter
    # even when we use BaseStream. Select an encoding with no byte-order mark.
    $encoding = [Console]::InputEncoding
    try {
        [Console]::InputEncoding = [System.Text.Encoding]::ASCII
        $proc = [System.Diagnostics.Process]::Start($info)
    } finally {
        [Console]::InputEncoding = $encoding
    }
    try {
        $ready = $proc.StandardOutput.ReadLineAsync()
        if (!$ready.Wait(30000) -or $ready.Result -cne $marker -or $proc.HasExited) {
            throw "Did not stop at $marker"
        }
        $pipe = $proc.StandardInput.BaseStream
        $pipe.WriteByte($decision)
        $pipe.Flush()
        $result = $proc.StandardOutput.ReadToEndAsync()
        if (!$proc.WaitForExit(30000) -or !$result.Wait(5000)) { throw "$marker timeout" }
        if (($proc.ExitCode -ne 0) -ne $abort) { throw "$marker returned $($proc.ExitCode)" }
        if ($abort -and $result.Result.Length) { throw 'Guest ran despite aborted grant' }
        $result.Result -split '\r?\n' | Where-Object { $_ }
    } finally {
        if (!$proc.HasExited) { $proc.Kill() }
        $proc.Dispose()
    }
}

function Test-Continuation($label, $file, $prefix) {
    $digest = (Get-FileHash -Algorithm SHA256 -LiteralPath $file).Hash.ToLowerInvariant()
    foreach ($mode in '--eager', '--lazy') {
        $cmd = "restore --handoff --standby $digest $mode --engine shadow --name target --root " +
               '"' + $pack + '" "' + $file + '"'
        Invoke-Gate $cmd 'READY' 65 $true
        $after = @(Invoke-Gate $cmd 'READY' 71 $false)
        if ((($prefix + $after) -join "`n") -cne ($expected -join "`n")) { throw "$label counter discontinuity" }
        Write-Output "$label checkpoint $mode $($prefix[-1]) -> $($after[0]) ... DONE"
    }
}

# Freeze a live instance and require exactly one continuous sequence across restore.
function Test-WindowsSource($pair) {
    $snapshot = Join-Path $env:VMIA_HOME 'counter.snap'
    $start = New-Object System.Diagnostics.ProcessStartInfo
    $start.FileName = $vmia
    $start.UseShellExecute = $false
    $start.RedirectStandardOutput = $true
    $start.Arguments = 'run --handoff --name source --engine shadow --root "' + $pack + '" /usr/bin/counter'
    if ($pair) { $start.Arguments += ' --fork' }
    $source = [System.Diagnostics.Process]::Start($start)
    try {
        $first = $source.StandardOutput.ReadLineAsync()
        if (-not $first.Wait(15000) -or $first.Result -cne 'tick 1') { throw 'Named counter failed to start' }
        Invoke-Gate ('snapshot --hold source "' + $snapshot + '"') 'FROZEN' 67 $false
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
        if ($pair -and !($report -match '2 process')) { throw 'Expected a two-process snapshot' }
        Test-Continuation "Windows (pair=$pair)" $snapshot $before
    } finally {
        if (-not $source.HasExited) { $source.Kill() }
        $source.Dispose()
    }
}
Test-WindowsSource $false
Test-WindowsSource $true

foreach ($scenario in 'single', 'pair') {
    $donor = Join-Path $PSScriptRoot "linux-$scenario"
    $report = @(& $vmia preflight --root $pack "$donor.snap")
    if ($LASTEXITCODE -ne 0 -or !($report -match 'MATCH .*pack SHA-256')) { throw 'Donor pack mismatch' }
    $ticks = @(Get-Content -LiteralPath "$donor.ticks")
    Test-Continuation "Linux -> Windows ($scenario)" "$donor.snap" $ticks
}
