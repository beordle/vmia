# Install vmia on Windows from a GitHub Release, without administrator rights and without a build.
#
#   irm https://play.wisp.me/install.ps1 | iex
#   & ([scriptblock]::Create((irm https://play.wisp.me/install.ps1))) -Version v0.1.0
#
# Parameters:
#   -Version TAG     a release tag (default: the newest release, prereleases included)
#   -InstallDir DIR  where vmia.exe goes (default: %LOCALAPPDATA%\Programs\vmia)
#   -Repo OWNER/NAME the GitHub repository whose releases to use (default: $Repo below)
#   -From DIR|URL    take the archives and SHA256SUMS.txt from this directory or https URL instead
#                    of a GitHub Release (a local directory is the release workflow's own test)
#   -Target TARGET   windows-x86_64 or windows-aarch64 (default: this machine's)
#   -NoPath          do not add the directory to the user's PATH
#   -DryRun          download and check the archive, say where it would go, install nothing
#
# The archive must match its line in the release's SHA256SUMS.txt, or nothing is installed. Nothing
# is sent anywhere but the downloads themselves. Windows PowerShell 5.1 and PowerShell 7 both run it.
# Design: runtime/refactor/49-release.md.
param(
    [string]$Version = '',
    [string]$InstallDir = '',
    # The repository the releases come from: the one place it is named.
    [string]$Repo = 'beordle/vmia',
    [string]$From = '',
    [string]$Target = '',
    [switch]$NoPath,
    [switch]$DryRun
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0
$ProgressPreference = 'SilentlyContinue'

function Fail([string]$message) {
    throw "vmia install: $message"
}

if ($Repo -notmatch '\A[A-Za-z0-9._-]+/[A-Za-z0-9._-]+\z') { Fail "not a GitHub repository: $Repo" }
if ($Version -and $Version -notmatch '\Av[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?\z') {
    Fail "not a release tag: $Version (one looks like v0.1.0 or v0.1.0-alpha.1)"
}
# The machine's own architecture, also from a 32-bit or emulated PowerShell.
$arch = $env:PROCESSOR_ARCHITEW6432
if (-not $arch) { $arch = $env:PROCESSOR_ARCHITECTURE }
$hostTarget = switch ($arch) { 'AMD64' { 'windows-x86_64' } 'ARM64' { 'windows-aarch64' } default { '' } }
if (-not $Target) {
    if (-not $hostTarget) { Fail "no vmia build for $arch Windows" }
    $Target = $hostTarget
}
$exe = switch ($Target) { 'windows-x86_64' { 'vmia.exe' } 'windows-aarch64' { 'vmia-arm64.exe' } default { Fail "not a target this script installs: $Target" } }
$archive = "vmia-$Target.zip"
if (-not $InstallDir) {
    if (-not $env:LOCALAPPDATA) { Fail 'LOCALAPPDATA is not set; give -InstallDir' }
    $InstallDir = Join-Path $env:LOCALAPPDATA 'Programs\vmia'
}

# Windows PowerShell 5.1 offers TLS 1.0 unless told otherwise.
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12
} catch { }

function Fetch([string]$url, [string]$file) {
    if ($url -notmatch '\Ahttps://') { Fail "refusing a download that is not https: $url" }
    Invoke-WebRequest -UseBasicParsing -Uri $url -OutFile $file -Headers @{ 'User-Agent' = 'vmia-install' }
}

# Downloads, checks and installs the archive; returns the path of vmia.exe.
function Install-Vmia {
    $work = Join-Path ([IO.Path]::GetTempPath()) ("vmia-install-" + [Guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $work | Out-Null
    try {
        if (-not $From) {
            if (-not $Version) {
                # /releases/latest skips prereleases, and every Alpha release is one: ask for the newest.
                $releases = Invoke-RestMethod -UseBasicParsing -Uri "https://api.github.com/repos/$Repo/releases?per_page=1" `
                    -Headers @{ 'User-Agent' = 'vmia-install' }
                $Version = @($releases | Select-Object -First 1 | ForEach-Object { $_.tag_name })[0]
                if (-not $Version) { Fail "$Repo has no release yet" }
                if ($Version -notmatch '\Av[0-9][A-Za-z0-9._-]*\z') { Fail "unexpected release tag from GitHub: $Version" }
            }
            $base = "https://github.com/$Repo/releases/download/$Version"
            $get = { param($name) Fetch "$base/$name" (Join-Path $work $name) }
        } elseif ($From -match '\Ahttps://') {
            $base = $From.TrimEnd('/')
            $get = { param($name) Fetch "$base/$name" (Join-Path $work $name) }
        } elseif ($From -match '\A[A-Za-z][A-Za-z0-9+.-]*://') {
            Fail "-From takes a directory or an https URL: $From"
        } else {
            if (-not (Test-Path -LiteralPath $From -PathType Container)) { Fail "no such directory: $From" }
            $base = (Resolve-Path -LiteralPath $From).ProviderPath
            $get = {
                param($name)
                $source = Join-Path $base $name
                if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { Fail "$base has no $name" }
                Copy-Item -LiteralPath $source -Destination (Join-Path $work $name)
            }
        }

        Write-Host "vmia install: $archive from $base"
        & $get 'SHA256SUMS.txt'
        & $get $archive
        $expected = @(Get-Content -LiteralPath (Join-Path $work 'SHA256SUMS.txt') | ForEach-Object {
            $fields = -split $_
            if ($fields.Count -eq 2 -and ($fields[1] -ceq $archive -or $fields[1] -ceq "*$archive")) { $fields[0].ToLowerInvariant() }
        })
        if ($expected.Count -ne 1) { Fail "SHA256SUMS.txt has no single line for $archive" }
        if ($expected[0] -notmatch '\A[0-9a-f]{64}\z') { Fail "SHA256SUMS.txt has a malformed line for $archive" }
        $actual = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $work $archive)).Hash.ToLowerInvariant()
        if ($actual -cne $expected[0]) {
            Fail "checksum mismatch for ${archive}: expected $($expected[0]), got $actual; nothing was installed"
        }

        $unpacked = Join-Path $work 'x'
        Expand-Archive -LiteralPath (Join-Path $work $archive) -DestinationPath $unpacked
        $package = Join-Path $unpacked "vmia-$Target"
        if (-not (Test-Path -LiteralPath (Join-Path $package $exe) -PathType Leaf) -or
            -not (Test-Path -LiteralPath (Join-Path $package 'BUILD-INFO') -PathType Leaf)) {
            Fail "$archive does not hold vmia-$Target\$exe"
        }
        if ($DryRun) {
            $info = (Get-Content -LiteralPath (Join-Path $package 'BUILD-INFO') -Raw).Trim()
            Write-Host "vmia install: $info checked; -DryRun: would install it in $InstallDir"
            return (Join-Path $InstallDir 'vmia.exe')
        }
        # One name on every architecture: the command is vmia.
        if ($exe -ne 'vmia.exe') { Rename-Item -LiteralPath (Join-Path $package $exe) -NewName 'vmia.exe' }

        # Replace the previous installation as one step: a new directory beside it, then the renames.
        $parent = Split-Path -Parent $InstallDir
        if ($parent) { New-Item -ItemType Directory -Force -Path $parent | Out-Null }
        $new = "$InstallDir.new"
        $old = "$InstallDir.old"
        foreach ($path in $new, $old) {
            if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Recurse -Force }
        }
        Move-Item -LiteralPath $package -Destination $new
        if (Test-Path -LiteralPath $InstallDir) { Move-Item -LiteralPath $InstallDir -Destination $old }
        Move-Item -LiteralPath $new -Destination $InstallDir
        if (Test-Path -LiteralPath $old) { Remove-Item -LiteralPath $old -Recurse -Force }
    } finally {
        Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
    }

    $vmia = Join-Path $InstallDir 'vmia.exe'
    $info = (Get-Content -LiteralPath (Join-Path $InstallDir 'BUILD-INFO') -Raw).Trim()
    Write-Host "vmia install: $info installed in $InstallDir"
    if ($Target -eq $hostTarget) {
        & $vmia --version | Out-Null
        if ($LASTEXITCODE -ne 0) { Fail 'the installed vmia.exe does not run on this machine' }
    }
    if ($Target -eq 'windows-aarch64') {
        Write-Host 'vmia install: the Windows ARM64 build links but has not been run by the project yet.'
    }
    return $vmia
}

$vmia = Install-Vmia
if (-not $DryRun -and -not $NoPath) {
    $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
    $entries = @()
    if ($userPath) { $entries = $userPath -split ';' | Where-Object { $_ } }
    if ($entries -notcontains $InstallDir) {
        [Environment]::SetEnvironmentVariable('Path', (($entries + $InstallDir) -join ';'), 'User')
        Write-Output "vmia install: added $InstallDir to your user PATH; open a new terminal to use it."
    }
    if (($env:Path -split ';') -notcontains $InstallDir) { $env:Path = "$env:Path;$InstallDir" }
}

if ($DryRun) { return }

Write-Output ''
Write-Output 'Try it with an Alpine Linux root file system (vmia unpacks and keeps it):'
Write-Output '  curl.exe -fLO https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/x86_64/alpine-minirootfs-3.21.3-x86_64.tar.gz'
Write-Output '  vmia import alpine-minirootfs-3.21.3-x86_64.tar.gz'
Write-Output '  vmia shell -- uname -a'
