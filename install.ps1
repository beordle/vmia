# Install vmia on Windows from a release, without administrator rights and without a build.
#
#   irm https://play.wisp.me/install.ps1 | iex
#   & ([scriptblock]::Create((irm https://play.wisp.me/install.ps1))) -Version v0.1.0
#   & ([scriptblock]::Create((irm https://play.wisp.me/install.ps1))) -Restore https://play.wisp.me/s/ID
#
# Parameters:
#   -Version TAG     a release tag (default: the newest release, from the redirect of GitHub's
#                    https://github.com/REPO/releases/latest; no GitHub API call), or nightly: the
#                    prerelease built from main each night whose suites passed, from GitHub alone
#                    (never the default)
#   -InstallDir DIR  where vmia.exe goes (default: %LOCALAPPDATA%\Programs\vmia)
#   -Repo OWNER/REPO another GitHub repository whose releases to use (default: $Repo below,
#                    beordle/vmia)
#   -From DIR|URL    take the archives and SHA256SUMS.txt from this directory or https URL instead
#                    of a release (a local directory is the release workflow's own test)
#   -Target TARGET   windows-x86_64 or windows-aarch64 (default: this machine's)
#   -NoPath          do not add the directory to the user's PATH
#   -Restore URL     then run `vmia restore URL` on this console (a snapshot saved by the browser
#                    page; https only). It names the URL's host, warns that the snapshot's program
#                    runs with your account's permissions, and asks (y/N) on the console; without
#                    an interactive console it refuses. A vmia.exe already on PATH or in the install
#                    directory is used as it is, when it is TAG's (-Version) or no TAG was given;
#                    otherwise one is installed first
#   -Yes             restore without asking
#   -DryRun          download and check the archive, say where it would go and what it would run,
#                    install and run nothing
#
# Where the files come from: the release's archives and SHA256SUMS.txt from the wisp.me download
# mirror ($Mirror below, which the release workflow fills after it publishes on GitHub), else from
# the GitHub Release itself: a mirror without the version, or with only part of it, is passed over.
# The nightly is not mirrored (the mirror's files never change; the nightly's do every night). The
# archive must match its line in that SHA256SUMS.txt, or nothing is
# installed. Nothing is sent anywhere but the downloads themselves. Windows PowerShell 5.1 and
# PowerShell 7 both run it. Design: runtime/refactor/51-release.md, section 3.
#
# The whole script is one script block, called with the script's arguments: `irm ... | iex` runs it
# in the caller's session, and its parameters, variables and preferences (StrictMode, Stop on
# errors) stay inside it.
& {
    param(
        [string]$Version = '',
        [string]$InstallDir = '',
        # The GitHub repository the releases come from (https://github.com/beordle/vmia): the one
        # place this script names it; -Repo overrides it. It is also named in install.sh,
        # runtime/embed/package.json (repository.url, which npm-publish.yml checks),
        # runtime/tools/release_artifact.sh (source_docs), tests/release/verify_archive.py, the npm
        # trusted publisher in RELEASE_SUPPORT.md, and .github/CODEOWNERS: a rename changes them all.
        [string]$Repo = 'beordle/vmia',
        [string]$From = '',
        [string]$Target = '',
        [string]$Restore = '',
        [switch]$Yes,
        [switch]$NoPath,
        [switch]$DryRun
    )
    $ErrorActionPreference = 'Stop'
    Set-StrictMode -Version 2.0
    $ProgressPreference = 'SilentlyContinue'
    # The download mirror: $Mirror/TAG/FILE (runtime/embed/web/cloudflare/downloads/).
    $Mirror = 'https://wisp.me/downloads'

    function Fail([string]$message) {
        throw "vmia install: $message"
    }

    if ($Repo -notmatch '\A[A-Za-z0-9._-]+/[A-Za-z0-9._-]+\z') { Fail "not a GitHub repository: $Repo" }
    if ($Version -and $Version -cne 'nightly' -and $Version -notmatch '\Av[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?\z') {
        Fail "not a release tag: $Version (one looks like v0.1.0 or v0.1.0-alpha.1, or is nightly)"
    }
    # The snapshot's URL: https only, and nothing a console reads as anything but the URL.
    if ($Restore -and ($Restore -notmatch '\Ahttps://[^/\s]' -or $Restore -notmatch '\A[A-Za-z0-9._~:/?#@&+,=%-]+\z')) {
        Fail "-Restore takes an https URL: $Restore"
    }
    if ($Restore) {
        # The same rule as vmia restore's own (runtime/refactor/31-cli.md, section 5.3), asked before
        # anything is downloaded: name the host, warn, and ask on an interactive console.
        $restoreHost = ($Restore.Substring(8) -split '[/?#]', 2)[0]
        $restoreHost = ($restoreHost -split '@')[-1]
        Write-Output "vmia install: the snapshot comes from $restoreHost"
        Write-Output "vmia install: this runs a program from a snapshot with your account's permissions; only restore snapshots you made or trust"
        if (-not $Yes -and -not $DryRun) {
            $interactive = $false
            try { $interactive = [Environment]::UserInteractive -and -not [Console]::IsInputRedirected } catch { }
            if (-not $interactive) { Fail 'no console to ask on; give -Yes to restore it' }
            # A PowerShell started with -NonInteractive refuses Read-Host: no console to ask on either.
            $answer = $null
            try { $answer = Read-Host 'Restore it? [y/N]' } catch { Fail 'no console to ask on; give -Yes to restore it' }
            if ($answer -notmatch '\A(y|yes)\z') { Fail 'not restored' }
        }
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

    # The tag of $Repo's newest release: where https://github.com/REPO/releases/latest redirects to,
    # .../releases/tag/TAG. A plain web request, not GitHub's API (whose unauthenticated limit is 60
    # requests an hour per address); the redirect is read, not followed, the same way in Windows
    # PowerShell 5.1 and PowerShell 7. GitHub's "latest" is the newest release that is not marked a
    # prerelease; the release workflow publishes each one so (release.yml, publish-github).
    function Get-LatestTag {
        $url = "https://github.com/$Repo/releases/latest"
        $location = ''
        try {
            $request = [Net.HttpWebRequest][Net.WebRequest]::Create($url)
            $request.AllowAutoRedirect = $false
            $request.Method = 'HEAD'
            $request.UserAgent = 'vmia-install'
            $response = $request.GetResponse()
            try { $location = [string]$response.Headers['Location'] } finally { $response.Close() }
        } catch {
            Fail "cannot reach ${url}: $($_.Exception.Message)"
        }
        if ($location -notmatch '\Ahttps://github\.com/[^/]+/[^/]+/releases/tag/(v[0-9][A-Za-z0-9._-]*)\z') {
            if (-not $location) { $location = 'nothing' }
            Fail "$Repo has no release yet ($url leads to $location)"
        }
        return $Matches[1]
    }

    # A vmia.exe that is already there, for -Restore: on PATH or in the install directory, and TAG's
    # when -Version names one. Its path, or nothing.
    function Find-Vmia {
        $candidates = @()
        $command = Get-Command vmia.exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($command) { $candidates += $command.Source }
        $candidates += (Join-Path $InstallDir 'vmia.exe')
        foreach ($candidate in $candidates) {
            if (-not (Test-Path -LiteralPath $candidate -PathType Leaf)) { continue }
            $line = $null
            try { $line = & $candidate --version 2>$null | Select-Object -First 1 } catch { }
            if ($LASTEXITCODE -ne 0 -or -not $line) { continue }
            # One older than restore's --yes cannot run what follows.
            $usage = ''
            try { $usage = (& $candidate restore --yes 2>&1 | Out-String) } catch { $usage = "$_" }
            if ($usage -match 'does not take') { continue }
            if (($Version -and ($line -ceq "vmia $Version" -or $line.StartsWith("vmia $Version "))) -or
                (-not $Version -and $line.StartsWith('vmia '))) {
                return $candidate
            }
        }
        return $null
    }

    # Downloads, checks and installs the archive; returns the path of vmia.exe.
    function Install-Vmia {
        $work = Join-Path ([IO.Path]::GetTempPath()) ("vmia-install-" + [Guid]::NewGuid().ToString('N'))
        New-Item -ItemType Directory -Path $work | Out-Null
        try {
            if (-not $From) {
                if (-not $Version) { $Version = Get-LatestTag }
                # The mirror first, then the GitHub Release; the nightly from GitHub alone.
                if ($Version -ceq 'nightly') {
                    $bases = @("https://github.com/$Repo/releases/download/nightly")
                } else {
                    $bases = @("$Mirror/$Version", "https://github.com/$Repo/releases/download/$Version")
                }
                $get = { param($base, $name) Fetch "$base/$name" (Join-Path $work $name) }
            } elseif ($From -match '\Ahttps://') {
                $bases = @($From.TrimEnd('/'))
                $get = { param($base, $name) Fetch "$base/$name" (Join-Path $work $name) }
            } elseif ($From -match '\A[A-Za-z][A-Za-z0-9+.-]*://') {
                Fail "-From takes a directory or an https URL: $From"
            } else {
                if (-not (Test-Path -LiteralPath $From -PathType Container)) { Fail "no such directory: $From" }
                $bases = @((Resolve-Path -LiteralPath $From).ProviderPath)
                $get = {
                    param($base, $name)
                    $source = Join-Path $base $name
                    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) { throw "$base has no $name" }
                    Copy-Item -LiteralPath $source -Destination (Join-Path $work $name)
                }
            }

            # The first place that has both files. A checksum that does not match is a refusal, not a
            # reason to try the next place.
            $base = $null
            foreach ($candidate in $bases) {
                try {
                    & $get $candidate 'SHA256SUMS.txt'
                    & $get $candidate $archive
                    $base = $candidate
                    break
                } catch {
                    Write-Host "vmia install: $candidate has no $archive or SHA256SUMS.txt ($($_.Exception.Message))"
                }
            }
            if (-not $base) { Fail "cannot download $archive" }
            Write-Host "vmia install: $archive from $base"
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
        if ($Version -ceq 'nightly') {
            Write-Host 'vmia install: this is the nightly prerelease, built from main; run the installer again without -Version for the newest release.'
        }
        return $vmia
    }

    $vmia = $null
    if ($Restore) { $vmia = Find-Vmia }
    $installed = $false
    if ($vmia) {
        Write-Output "vmia install: using $vmia ($(& $vmia --version))"
    } else {
        $vmia = Install-Vmia
        $installed = -not $DryRun
    }

    if ($installed -and -not $NoPath) {
        $userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
        $entries = @()
        if ($userPath) { $entries = $userPath -split ';' | Where-Object { $_ } }
        if ($entries -notcontains $InstallDir) {
            [Environment]::SetEnvironmentVariable('Path', (($entries + $InstallDir) -join ';'), 'User')
            Write-Output "vmia install: added $InstallDir to your user PATH; open a new terminal to use it."
        }
        if (($env:Path -split ';') -notcontains $InstallDir) { $env:Path = "$env:Path;$InstallDir" }
    }

    if ($Restore) {
        # Asked above: vmia restore does not ask again.
        Write-Output "vmia install: running: & '$vmia' restore --yes $Restore"
        if ($DryRun) {
            Write-Output 'vmia install: -DryRun: nothing was run'
            return
        }
        # Called directly, not through a pipeline: vmia.exe gets this console for its input and output.
        # Its status is the caller's $LASTEXITCODE; no exit, which would close the caller's PowerShell.
        & $vmia restore --yes $Restore
        return
    }
    if ($DryRun) { return }

    # What to type next, with the full path: a new PATH reaches only terminals opened after it.
    # The browser page's snapshots are x86-64: the x64 build restores them, the ARM64 one does not.
    $alpine = 'x86_64'
    Write-Output ''
    if ($Target -eq 'windows-x86_64') {
        Write-Output 'Next, to go on with a session saved with "Download file" on play.wisp.me:'
        Write-Output "  & '$vmia' restore `"`$HOME\Downloads\session.vmia-snap`""
        Write-Output 'or with an Alpine Linux root file system (vmia unpacks and keeps it):'
    } else {
        $alpine = 'aarch64'
        Write-Output 'Next, with an Alpine Linux root file system (vmia unpacks and keeps it):'
    }
    Write-Output "  curl.exe -fLO https://dl-cdn.alpinelinux.org/alpine/v3.21/releases/$alpine/alpine-minirootfs-3.21.3-$alpine.tar.gz"
    Write-Output "  & '$vmia' import alpine-minirootfs-3.21.3-$alpine.tar.gz"
    Write-Output "  & '$vmia' shell -- uname -a"
} @args
