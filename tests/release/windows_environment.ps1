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
$project = Join-Path $env:VMIA_HOME 'project with spaces'
New-Item -Type Directory -Path $project | Out-Null
$note = Join-Path $project 'input'
Set-Content -Encoding Ascii -NoNewline -Path $note -Value 'host'
$before = (Get-Acl $project).Sddl
$fileBefore = (Get-Acl $note).Sddl
& $vmia shell -v "${project}:/work:share" -- /bin/sh -ec 'cd /work; cat input; cat input > output; ln -s /etc/alpine-release version; cat version'
$mountStatus = $LASTEXITCODE
Write-Output "Mount status $mountStatus"
if ((Get-Acl $project).Sddl -cne $before -or (Get-Acl $note).Sddl -cne $fileBefore) { throw 'Mount permissions changed after exit' }
& $vmia shell -v "${project}:/work:share,ro" -- /bin/sh -ec 'cd /work; cat version; if echo unwanted > input; then exit 1; fi'
$readOnlyStatus = $LASTEXITCODE
Write-Output "Read-only mount status $readOnlyStatus"
& $vmia run --root (Join-Path $PSScriptRoot 'counter.pack') -v "${project}:/work:share" -w /work /usr/bin/guest-links
$linksStatus = $LASTEXITCODE
Write-Output "Link test status $linksStatus"
$clock = [Diagnostics.Stopwatch]::StartNew()
& $vmia shell -- /bin/busybox wget -T 10 -O /dev/null https://dl-cdn.alpinelinux.org/alpine/v3.21/main/x86_64/APKINDEX.tar.gz
Write-Output "Guest HTTPS status $LASTEXITCODE elapsed $($clock.ElapsedMilliseconds)ms"
$install = [Diagnostics.Stopwatch]::StartNew()
& $vmia shell -- /bin/sh -ec 'apk add tree python3 git nodejs'
$installStatus = $LASTEXITCODE
Write-Output "apk status $installStatus elapsed $($install.ElapsedMilliseconds)ms"
& $vmia shell -- python3 -c 'import ssl,sqlite3,json; print(6*7)'
$pythonStatus = $LASTEXITCODE
Write-Output "Python status $pythonStatus"
& $vmia shell -- /bin/sh -ec 'git --version; git init testrepo; cd testrepo; echo hello > file; git add file; git -c user.name=VMIA -c user.email=test@example.invalid commit -m test; git show HEAD:file'
$gitStatus = $LASTEXITCODE
Write-Output "Git status $gitStatus"
& $vmia shell -- node -e 'console.log(6*7)'
$nodeStatus = $LASTEXITCODE
Write-Output "Node status $nodeStatus"
if ($mountStatus -or $readOnlyStatus -or $linksStatus -or $installStatus -or $pythonStatus -or $gitStatus -or $nodeStatus) { throw 'Windows developer checks failed' }
