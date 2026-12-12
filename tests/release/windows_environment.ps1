# Manual preflight only. Start without any cached images, packages or user files.
$ErrorActionPreference = 'Stop'
$vmia = Join-Path $PSScriptRoot 'vmia-windows-x86_64/vmia.exe'
$env:VMIA_HOME = Join-Path $PSScriptRoot ('shell-' + [guid]::NewGuid().ToString('N'))

Set-Location $PSScriptRoot
Write-Output 'First shell in an empty VMIA_HOME'
$version = & $vmia shell -- /bin/busybox cat /etc/alpine-release
if ($LASTEXITCODE -or $version -cne '3.21.3') { throw "Unexpected Alpine release ($version)" }
& $vmia shell -- /bin/sh -ec 'pwd; echo home-ok > /root/vmia-note; echo layer-ok > /etc/vmia-note'
if ($LASTEXITCODE) { throw 'Cannot write home or package layer' }
$lines = & $vmia shell -- /bin/sh -ec 'cat /root/vmia-note /etc/vmia-note'
if ($LASTEXITCODE -or ($lines -join ',') -cne 'home-ok,layer-ok') { throw "Persistence failed ($lines)" }
Write-Output 'Home and package files survived a new shell'

# Explicit mounts must never opt into managed storage. Exercise an ordinary AppContainer
# with the same directory, and check that opening a file in it is still denied.
$homePath = Join-Path $env:VMIA_HOME 'home'
$acl = (Get-Acl -LiteralPath $homePath).Sddl
& $vmia run --root (Join-Path $PSScriptRoot 'alpine.pack') -v "${homePath}:/root" /bin/sh -c 'if cat /root/vmia-note; then exit 1; fi; exit 0'
if ($LASTEXITCODE -or (Get-Acl -LiteralPath $homePath).Sddl -cne $acl) { throw 'Unexpected access through an explicit mount' }
Write-Output 'Ordinary worker did not inherit shell storage access'
.\terminal.exe default
if ($LASTEXITCODE) { throw 'Interactive login failed' }
& $vmia shell -- /bin/sh -ec 'cd /root; ln -s vmia-note alias && cat alias'
Write-Output "Guest link status $LASTEXITCODE"
$clock = [Diagnostics.Stopwatch]::StartNew()
& $vmia shell --trace=net -- /bin/busybox wget -T 5 -O /dev/null https://dl-cdn.alpinelinux.org/alpine/v3.21/main/x86_64/APKINDEX.tar.gz
Write-Output "HTTPS status $LASTEXITCODE elapsed $($clock.ElapsedMilliseconds)ms"
& $vmia shell -- /bin/sh -ec 'apk add tree >/tmp/install.log 2>&1 || { cat /tmp/install.log; exit 1; }; cat /tmp/install.log'
if ($LASTEXITCODE) { throw 'Install failed' }
