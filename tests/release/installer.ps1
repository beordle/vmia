# The one-line Windows installer (install.ps1 at the repository's root, refactor/51-release.md)
# against a release directory: the archives and SHA256SUMS.txt the release workflow publishes.
# Installs this machine's archive into a temporary directory, checks the installed vmia.exe's
# version, reinstalls over it, and sees a tampered archive and a missing checksum line refused.
# The user's PATH is left alone (-NoPath).
#
#   powershell -NoProfile -ExecutionPolicy Bypass -File tests\release\installer.ps1 RELEASE_DIR VERSION COMMIT
param(
    [Parameter(Mandatory = $true)][string]$Dir,
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$Commit
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2.0
$installer = Join-Path (Split-Path -Parent (Split-Path -Parent $PSScriptRoot)) 'install.ps1'
$Dir = (Resolve-Path -LiteralPath $Dir).ProviderPath
$work = Join-Path ([IO.Path]::GetTempPath()) ('vmia-installer-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null

function Install([string]$from, [string]$into, [switch]$DryRun, [string[]]$More = @()) {
    # A fresh PowerShell, as `irm ... | iex` gives the script one, with no console input to answer
    # a question; its output and status come back.
    $arguments = @('-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', $installer, '-From', $from,
                   '-InstallDir', $into, '-NoPath') + $More
    if ($DryRun) { $arguments += '-DryRun' }
    # Its errors are output to check, not this script's: Windows PowerShell 5.1 under
    # ErrorActionPreference Stop turns a native command's stderr, taken with 2>&1, into a
    # terminating NativeCommandError, so the refusals this test expects would end it.
    $previous = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        $output = & powershell.exe @arguments 2>&1 | ForEach-Object { "$_" } | Out-String
        $status = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previous
    }
    return @{ Status = $status; Output = $output }
}

try {
    $into = Join-Path $work 'p'
    $run = Install $Dir $into -DryRun
    if ($run.Status -ne 0) { throw "dry run: $($run.Output)" }
    if (Test-Path -LiteralPath $into) { throw 'the dry run installed something' }
    foreach ($pass in 'install', 'reinstall') {
        $run = Install $Dir $into
        if ($run.Status -ne 0) { throw "${pass}: $($run.Output)" }
        $line = (& (Join-Path $into 'vmia.exe') --version | Out-String).Trim()
        if ($line -cne "vmia $Version ($Commit)") { throw "${pass}: vmia.exe --version said $line" }
    }
    if ($run.Output -notmatch 'vmia install: (vmia-windows-[a-z0-9_]+\.zip) from') { throw "which archive: $($run.Output)" }
    $archive = $Matches[1]

    $bad = Join-Path $work 'bad'
    New-Item -ItemType Directory -Path $bad | Out-Null
    Copy-Item -LiteralPath (Join-Path $Dir 'SHA256SUMS.txt') -Destination $bad
    Copy-Item -LiteralPath (Join-Path $Dir $archive) -Destination $bad
    $stream = [IO.File]::Open((Join-Path $bad $archive), 'Append')
    $stream.WriteByte(0x78)
    $stream.Close()
    $refused = Join-Path $work 'q'
    $run = Install $bad $refused
    if ($run.Status -eq 0 -or $run.Output -notmatch 'checksum mismatch') { throw "tampered: $($run.Output)" }
    Copy-Item -LiteralPath (Join-Path $Dir $archive) -Destination $bad -Force
    Get-Content -LiteralPath (Join-Path $Dir 'SHA256SUMS.txt') | Where-Object { $_ -notmatch [regex]::Escape(" $archive") + '$' } |
        Set-Content -LiteralPath (Join-Path $bad 'SHA256SUMS.txt')
    $run = Install $bad $refused
    if ($run.Status -eq 0 -or $run.Output -notmatch 'no single line') { throw "no line: $($run.Output)" }
    if (Test-Path -LiteralPath $refused) { throw 'a refused install left files behind' }

    # -Restore URL: https only; the host and the warning first; without a console to ask on and
    # without -Yes a refusal before anything is downloaded; with -Yes (here a dry run) the vmia.exe
    # already installed restores the URL itself, with --yes so that it does not ask again.
    $url = 'https://snapshots.example/s/abc'
    $run = Install $Dir $refused -DryRun -More @('-Restore', 'http://snapshots.example/s/abc')
    if ($run.Status -eq 0 -or $run.Output -notmatch 'takes an https URL') { throw "http URL: $($run.Output)" }
    $run = Install $Dir $refused -More @('-Restore', $url)
    if ($run.Status -eq 0 -or $run.Output -notmatch 'comes from snapshots\.example' -or
        $run.Output -notmatch "with your account's permissions" -or $run.Output -notmatch 'no console to ask on') {
        throw "no console: $($run.Output)"
    }
    if (Test-Path -LiteralPath $refused) { throw 'a refused restore installed vmia' }
    $run = Install $Dir $into -DryRun -More @('-Restore', $url, '-Yes')
    $expected = "running: & '" + (Join-Path $into 'vmia.exe') + "' restore --yes $url"
    if ($run.Status -ne 0 -or -not $run.Output.Contains($expected)) { throw "restore dry run: $($run.Output)" }

    # -Repo takes OWNER/REPO and nothing else, refused before any download.
    foreach ($repo in 'vmia', 'beordle/vmia/x', '/vmia', 'beordle/', 'beordle/v mia') {
        $run = Install $Dir $refused -DryRun -More @('-Repo', $repo)
        if ($run.Status -eq 0 -or $run.Output -notmatch 'not a GitHub repository') { throw "-Repo ${repo}: $($run.Output)" }
    }
    if (Test-Path -LiteralPath $refused) { throw 'a refused -Repo installed vmia' }

    # `irm ... | iex` runs the script in the caller's session, and leaves none of its variables or
    # preferences there. The script's default repository is made one it refuses, so that the probe
    # stops before any download.
    $text = (Get-Content -Raw -LiteralPath $installer).Replace("[string]`$Repo = 'beordle/vmia'", "[string]`$Repo = 'not a repository'")
    if ($text -notmatch "Repo = 'not a repository'") { throw "install.ps1 no longer defaults -Repo to beordle/vmia" }
    $probeScript = Join-Path $work 'probe.ps1'
    Set-Content -LiteralPath $probeScript -Value $text
    $probe = "try { Invoke-Expression (Get-Content -Raw -LiteralPath '$probeScript') } catch { Write-Output `$_.Exception.Message }; " +
             "if (`$ErrorActionPreference -ne 'Continue') { Write-Output 'leaked: ErrorActionPreference'; exit 3 }; " +
             "foreach (`$name in 'Repo', 'Version', 'Mirror', 'vmia') { if (Get-Variable -Name `$name -ErrorAction SilentlyContinue) { Write-Output `"leaked: `$name`"; exit 3 } }"
    $output = & powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command $probe 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0 -or $output -notmatch 'not a GitHub repository: not a repository') { throw "iex: $output" }
    Write-Output ("installer: $archive installed, reinstalled, a tampered and an unlisted archive refused; -Restore, " +
                  "-Repo's validation and a run under iex checked")
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
