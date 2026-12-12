# Manual preflight only. Start without any cached images, packages or user files.
$ErrorActionPreference = 'Stop'
$vmia = Join-Path $PSScriptRoot 'vmia-windows-x86_64/vmia.exe'
$env:VMIA_HOME = Join-Path $PSScriptRoot ('shell-' + [guid]::NewGuid().ToString('N'))

Write-Output 'First shell in an empty VMIA_HOME'
$version = & $vmia shell -- /bin/busybox cat /etc/alpine-release
if ($LASTEXITCODE -or $version -cne '3.21.3') { throw "Unexpected Alpine release ($version)" }
& $vmia shell -- /bin/sh -ec 'pwd; echo home-ok > /root/vmia-note; echo layer-ok > /etc/vmia-note'
if ($LASTEXITCODE) { throw 'Cannot write home or package layer' }
$lines = & $vmia shell -- /bin/sh -ec 'cat /root/vmia-note /etc/vmia-note'
if ($LASTEXITCODE -or ($lines -join ',') -cne 'home-ok,layer-ok') { throw "Persistence failed ($lines)" }
Write-Output 'Home and package files survived a new shell'
& $vmia shell -- /bin/sh -ec 'apk --repositories-file /dev/null -X https://dl-cdn.alpinelinux.org/alpine/v3.21/main --no-cache add tree >/tmp/install.log 2>&1 || { cat /tmp/install.log; exit 1; }; cat /tmp/install.log; if grep -q ^ERROR /tmp/install.log; then exit 1; fi'
if ($LASTEXITCODE) { throw 'Guest package installation failed' }
& $vmia shell -- /bin/sh -ec 'apk --no-network info -e tree; tree --version'
if ($LASTEXITCODE) { throw 'Installed package did not survive a new shell' }
