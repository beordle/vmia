# Manual preflight only. Use a fresh environment with no existing images or packages.
$ErrorActionPreference = 'Stop'
$vmia = Join-Path $PSScriptRoot 'vmia-windows-x86_64/vmia.exe'
$env:VMIA_HOME = Join-Path $PSScriptRoot ('shell-' + [guid]::NewGuid().ToString('N'))
$pack = Join-Path $PSScriptRoot 'alpine.pack'

Write-Output 'First shell in an empty VMIA_HOME'
& $vmia shell -- /bin/busybox cat /etc/alpine-release
$first = $LASTEXITCODE
Write-Output "Default shell status $first"
& $vmia shell -- /bin/sh -ec 'echo home-ok > /root/vmia-note; echo layer-ok > /etc/vmia-note'
$write = $LASTEXITCODE
Write-Output "Write status $write"
& $vmia shell -- /bin/sh -ec 'cat /root/vmia-note /etc/vmia-note'
$read = $LASTEXITCODE
Write-Output "Read status $read"

function Invoke-Probe([string]$Name, [string]$Command) {
    Write-Output "Probing $Name"
    $p = Start-Process -FilePath $vmia -ArgumentList $Command -PassThru -NoNewWindow -RedirectStandardOutput "$env:VMIA_HOME\$Name.out" -RedirectStandardError "$env:VMIA_HOME\$Name.err"
    if (!$p.WaitForExit(16000)) { $p.Kill(); $p.WaitForExit(); Write-Output "$Name timeout" }
    $p.WaitForExit()
    Get-Content "$env:VMIA_HOME\$Name.out" -Tail 8
    Get-Content "$env:VMIA_HOME\$Name.err" -Tail 18
    Write-Output "$Name status $($p.ExitCode)"
    $p.Dispose()
}
Set-Location $PSScriptRoot
Invoke-Probe 'dns' 'run --trace=net,sync --root alpine.pack /bin/busybox nslookup dl-cdn.alpinelinux.org'
Invoke-Probe 'apk' 'run --trace=net,sync,proc --root alpine.pack /sbin/apk update'
Invoke-Probe 'index' 'run --trace=net,sync --root alpine.pack /bin/busybox wget -T 8 -O /dev/null https://dl-cdn.alpinelinux.org/alpine/v3.21/main/x86_64/APKINDEX.tar.gz'
Invoke-Probe 'tmpfs' 'run --root alpine.pack /bin/sh -ec "echo ok > /etc/test; cat /etc/test"'
Invoke-Probe 'shell' 'shell --trace=fs -- /bin/sh -ec "echo ok > /etc/vmia-note; cat /etc/vmia-note"'
if ($first -or $write -or $read) { throw 'Default environment checks failed' }
