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

Write-Output 'Guest DNS and HTTPS with the in-memory pack'
& $vmia run --root $pack /bin/sh -ec 'cat /etc/resolv.conf; apk update; apk add tree; tree --version'
$network = $LASTEXITCODE
Write-Output "Network and package status $network"
if ($first -or $write -or $read -or $network) { throw 'Default environment checks failed' }
