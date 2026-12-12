# Run from the staged directory with the production executable and a private rootfs pack.
$ErrorActionPreference = 'Stop'
$vmia = Join-Path $PSScriptRoot 'vmia.exe'
$pack = Join-Path $PSScriptRoot 'counter.pack'
$env:VMIA_HOME = Join-Path $PSScriptRoot 'state'
New-Item -ItemType Directory -Path $env:VMIA_HOME -Force | Out-Null
& $vmia --version
if ($LASTEXITCODE -ne 0) { throw 'vmia --version failed' }

# The launcher must read this marker and a worker with an AppContainer token must get ACCESS_DENIED.
$marker = Join-Path $env:VMIA_HOME 'host-only.txt'
Set-Content -LiteralPath $marker -Value 'host-only'
& $vmia --check-isolation $marker
if ($LASTEXITCODE -ne 77) { throw "AppContainer marker check failed ($LASTEXITCODE)" }
Write-Output 'AppContainer denied access to the host marker'

$expected = @(1..12 | ForEach-Object { "tick $_" }) + 'DONE'
$actual = & $vmia run --engine shadow --root $pack /usr/bin/counter
if ($LASTEXITCODE -ne 0) { throw "vmia run failed ($LASTEXITCODE)" }
$actual
if (($actual -join "`n") -cne ($expected -join "`n")) { throw 'Unexpected counter output' }
