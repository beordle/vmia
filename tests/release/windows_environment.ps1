# Manual preflight only. Start without any cached images, packages or user files.
$ErrorActionPreference = 'Stop'
$vmia = Join-Path $PSScriptRoot 'vmia-windows-x86_64/vmia.exe'
# Windows PowerShell reads BOM-less scripts in the system code page.
$folder = 'VMIA ' + [char]0x4e2d + [char]0x6587 + ' ' + [guid]::NewGuid().ToString('N')
Set-Location $PSScriptRoot
$env:VMIA_HOME = Join-Path $PSScriptRoot $folder
# Exercise a real refused connection without touching the runner network.
# Reserve an unused loopback port without listening on it. Only this child
# uses the test proxy. A fresh launch must work in the same state directory.
$offline = [Net.Sockets.Socket]::new('InterNetwork', 'Stream', 'Tcp')
try {
    $offline.Bind([Net.IPEndPoint]::new([Net.IPAddress]::Loopback, 0))
    $info = [Diagnostics.ProcessStartInfo]::new($vmia, 'shell -- true')
    $info.UseShellExecute = $false
    $info.RedirectStandardError = $true
    $info.RedirectStandardOutput = $true
    $info.EnvironmentVariables['HTTPS_PROXY'] = "http://127.0.0.1:$($offline.LocalEndPoint.Port)"
    $info.EnvironmentVariables['NO_PROXY'] = ''
    $child = [Diagnostics.Process]::Start($info)
    if (!$child.WaitForExit(30000)) { $child.Kill(); throw 'Retry limit exceeded' }
    $log = $child.StandardError.ReadToEnd()
    if ($child.ExitCode -ne 125 -or $child.StandardOutput.ReadToEnd() -or
        [regex]::Matches($log, 'retrying in').Count -ne 2 -or $log -notmatch 'attempt 3/3' -or
        (Test-Path (Join-Path $env:VMIA_HOME 'images/default/rootfs')) -or
        @(Get-ChildItem (Join-Path $env:VMIA_HOME 'cache/downloads') -Force).Count) {
        throw "Offline setup did not stop cleanly ($log)"
    }
    Write-Output 'Offline retries bounded, no partial files or stdout'
} finally {
    $offline.Dispose()
}
Write-Output 'First shell in an empty VMIA_HOME with spaces and non-ASCII characters'
.\terminal.exe first
if ($LASTEXITCODE) { throw 'No-argument launch failed' }
if (@(Get-ChildItem (Join-Path $env:VMIA_HOME 'cache/downloads') -Force).Count) { throw 'Left download behind' }
if ((& $vmia shell -- cat /root/vmia-note) -cne 'home-ok' -or $LASTEXITCODE) { throw 'Lost first-session file' }
$version = & $vmia shell -- /bin/busybox cat /etc/alpine-release
if ($LASTEXITCODE -or $version -cne '3.21.3') { throw "Unexpected Alpine release ($version)" }
& $vmia shell -- /bin/sh -ec 'pwd; echo layer-ok > /etc/vmia-note'
if ($LASTEXITCODE) { throw 'Cannot write home or package layer' }
$lines = & $vmia shell -- /bin/sh -ec 'cat /root/vmia-note /etc/vmia-note'
if ($LASTEXITCODE -or ($lines -join ',') -cne 'home-ok,layer-ok') { throw "Persistence failed ($lines)" }
Write-Output 'Home and package files survived a new shell'

# A file cannot serve as the state directory. Only the standalone console
# should wait for Enter so the user can read the failure.
$env:VMIA_HOME = Join-Path $PSScriptRoot 'counter.pack'
.\terminal.exe setup-error
if ($LASTEXITCODE) { throw 'First-launch error was not visible' }
$env:VMIA_HOME = Join-Path $PSScriptRoot $folder

# Explicit mounts must never opt into managed storage. Exercise an ordinary AppContainer
# with the same directory, and check access through the explicit grant.
$homePath = Join-Path $env:VMIA_HOME 'home'
$acl = (Get-Acl -LiteralPath $homePath).Sddl
$explicit = & $vmia run --root (Join-Path $PSScriptRoot 'alpine.pack') -v "${homePath}:/root" /bin/cat /root/vmia-note
if ($LASTEXITCODE -or $explicit -cne 'home-ok' -or (Get-Acl -LiteralPath $homePath).Sddl -cne $acl) { throw 'Unexpected access through an explicit mount' }
Write-Output 'Explicit mount preserved managed home ACLs'
.\terminal.exe default
if ($LASTEXITCODE) { throw 'Interactive login failed' }

# Check ACLs of both an existing file and its directory during and after a mount.
$project = Join-Path $env:VMIA_HOME 'project with spaces'
New-Item -Type Directory -Path $project | Out-Null
$note = Join-Path $project 'input'
Set-Content -Encoding Ascii -NoNewline -Path $note -Value 'host'
$before = (Get-Acl $project).Sddl
$fileBefore = (Get-Acl $note).Sddl
function Assert-AccessUnchanged {
    if ((Get-Acl $project).Sddl -cne $before -or (Get-Acl $note).Sddl -cne $fileBefore) {
        throw 'Mount permissions changed'
    }
}
$mount = "${project}:/work"
& $vmia shell -v $mount -w /work -- /bin/sh -ec 'cat input > output; ln -s /etc/alpine-release version; cat version'
if ($LASTEXITCODE -or (Get-Content (Join-Path $project 'output')) -cne 'host') { throw 'Mount writeback failed' }
Assert-AccessUnchanged
$release = & $vmia shell -v "${mount}:ro" -w /work -- /bin/sh -ec 'cat version; if echo unwanted > input; then exit 1; fi'
if ($LASTEXITCODE -or $release -cne '3.21.3' -or (Get-Content $note) -cne 'host') { throw 'Read-only mount failed' }
Assert-AccessUnchanged
& $vmia run --root (Join-Path $PSScriptRoot 'counter.pack') -v $mount -w /work /usr/bin/guest-links
if ($LASTEXITCODE) { throw "Linux link semantics failed ($LASTEXITCODE)" }
Assert-AccessUnchanged
# Host junctions are neither guest symlinks nor mount roots.
$junction = Join-Path $project 'junction'
New-Item -ItemType Junction -Path $junction -Target $homePath | Out-Null
try {
    & $vmia shell -v $mount -- /bin/sh -c 'if cat /work/junction/vmia-note; then exit 1; fi; exit 0'
    if ($LASTEXITCODE) { throw 'Mounted directory followed a Windows junction' }
    & $vmia shell -v "${junction}:/work" -- /bin/true
    if (!$LASTEXITCODE) { throw 'Launcher accepted a junction as a project root' }
} finally {
    [IO.Directory]::Delete($junction)
}
& $vmia shell -v $mount -- /bin/sh -c 'exit 23'
if ($LASTEXITCODE -ne 23) { throw 'Mounted guest exit status lost' }
Assert-AccessUnchanged
Write-Output 'Read-write and read-only mounts preserved permissions'

$clock = [Diagnostics.Stopwatch]::StartNew()
& $vmia shell -- /bin/busybox wget -T 10 -O /dev/null https://dl-cdn.alpinelinux.org/alpine/v3.21/main/x86_64/APKINDEX.tar.gz
if ($LASTEXITCODE) { throw 'Guest DNS or HTTPS failed' }
Write-Output "Guest HTTPS elapsed $($clock.ElapsedMilliseconds)ms"
$clock.Restart()
& $vmia shell -- /bin/sh -ec 'apk add tree >/tmp/log 2>&1 || { cat /tmp/log; exit 1; }; cat /tmp/log; if grep -q ^ERROR /tmp/log; then exit 1; fi'
if ($LASTEXITCODE) { throw 'Guest package installation failed' }
Write-Output "apk add tree elapsed $($clock.ElapsedMilliseconds)ms"
& $vmia shell -- apk --no-network info -e tree
if ($LASTEXITCODE) { throw 'Package database did not survive a new shell' }
& $vmia shell -- tree --version
if ($LASTEXITCODE) { throw 'Installed package did not survive a new shell' }
$clock.Restart()
& $vmia shell -- /bin/sh -ec 'apk add python3 git nodejs vim nano >/tmp/log 2>&1 || { cat /tmp/log; exit 1; }; cat /tmp/log; if grep -q ^ERROR /tmp/log; then exit 1; fi'
if ($LASTEXITCODE) { throw 'Developer package installation failed' }
Write-Output "Developer package installation elapsed $($clock.ElapsedMilliseconds)ms"

# Read the same summaries as BusyBox, across a load sample and a real allocation.
$usage = @'
import ctypes, time
from pathlib import Path
def sample():
    cpu = list(map(int, Path("/proc/stat").read_text().splitlines()[0].split()[1:]))
    mem = {k.rstrip(":"): int(v) for k,v,*_ in (s.split() for s in Path("/proc/meminfo").read_text().splitlines())}
    load = Path("/proc/loadavg").read_text().split()
    print("sample", cpu, mem, load, flush=True)
    running, tasks = map(int, load[3].split("/"))
    assert 1 <= running <= tasks and int(load[4]) > 0
    assert "Shmem" in mem
    assert 0 <= mem["MemFree"] <= mem["MemTotal"]
    return cpu, mem, list(map(float, load[:3]))
sample()  # The initial summary is live even before the first timer tick.
time.sleep(1.5)
old, before, low = sample()
data = bytearray(48 << 20)
for i in range(0, len(data), 4096): data[i] = 42
until = time.monotonic() + 6.2
while time.monotonic() < until: pass
new, after, high = sample()
assert sum(new[:3]) > sum(old[:3]) and new[3] >= old[3]
assert before["MemFree"] - after["MemFree"] >= 32768
# Single process, no shared aliases. The instance and guest RSS must agree.
rss = int(Path("/proc/self/statm").read_text().split()[1]) * 4
assert abs(after["MemTotal"] - after["MemFree"] - rss) < 4096
assert high[0] > low[0]
class Info(ctypes.Structure):
    _fields_ = [("uptime",ctypes.c_long), ("loads",ctypes.c_ulong * 3),
                ("total",ctypes.c_ulong), ("free",ctypes.c_ulong), ("rest",ctypes.c_byte * 128)]
info = Info()
assert ctypes.CDLL(None).sysinfo(ctypes.byref(info)) == 0
assert info.total // 1024 == after["MemTotal"] and info.loads[0] > 0
assert abs(info.free // 1024 - after["MemFree"]) < 16384
print("Live instance CPU, resident memory, load and sysinfo passed")
'@
$usage | & $vmia shell -i -- python3 -
if ($LASTEXITCODE) { throw 'Instance accounting failed' }
Get-Content -Raw (Join-Path $PSScriptRoot 'process_usage.py') | & $vmia shell -i -- python3 - --instance
if ($LASTEXITCODE) { throw 'Per-process accounting failed' }
# Exercise BusyBox's own interval calculation, not just its input files.
$summary = & $vmia shell -- /bin/sh -c '/bin/busybox yes >/dev/null & pid=$!; /bin/busybox top -b -d 1 -n 3; rc=$?; kill "$pid"; wait "$pid" 2>/dev/null; exit "$rc"'
if ($LASTEXITCODE) { throw 'Batch top failed' }
$summary | Select-Object -First 24
$busy = $summary | Where-Object { $_ -match '/bin/busybox yes' -and $_ -notmatch '/bin/sh' }
if (-not ($busy -match '\s+[1-9]\d*[mkg]?\s+[\d.]+%\s+\d+\s+[1-9][\d.]*%\s+')) {
    throw 'BusyBox top did not show a live VSZ and CPU percentage for the busy child'
}
foreach ($field in 'Mem:', 'CPU:', 'Load average:') {
    if (-not ($summary -match $field)) { throw "Missing top summary field $field" }
}

# A normal Windows profile does not set TERM. Exercise all three programs
# independently even if one fails.
$oldTerm = $env:TERM
$env:TERM = $null
try {
    & $vmia shell -- /bin/sh -c 'test -z "$TERM"'
    if ($LASTEXITCODE) { throw 'Non-PTY command received a synthetic TERM' }
    $failed = @()
    foreach ($program in 'vim','nano','top') {
        Write-Output "Full-screen check $program"
        .\terminal.exe $program
        if ($LASTEXITCODE) { $failed += $program }
    }
    if ($failed.Count) { throw "Full-screen failures $failed" }
} finally {
    $env:TERM = $oldTerm
}

# Keep this checkout separate from symlink markers and performance fixtures.
$repo = Join-Path $env:VMIA_HOME 'Shared Git'
New-Item -ItemType Directory -Path $repo | Out-Null
$repoMount = "${repo}:/work"
$hostGit = (Get-Command git.exe -ErrorAction Stop).Source
& $hostGit --version
# A native prefix is ordinary data. Test lookup, listing, fd paths, link counts
# and case-only rename through real Linux syscalls with the default broker.
$probe = Join-Path $repo 'probe.py'
@'
import errno, os
from pathlib import Path
assert Path(".vx~4142").read_text() == "native"
assert not Path("AB").exists()
Path("AB").write_text("different")
assert set(os.listdir(".")) >= {".vx~4142", "AB"}
with open(".vx~4142") as f:
    assert os.readlink("/proc/self/fd/" + str(f.fileno())).endswith("/.vx~4142")
    assert f.read() == "native"
Path("AB").unlink()
p = Path(".vu~l0123456789abcdef01234567")
p.write_text("user")
os.link(p, "peer")
assert p.stat().st_nlink == 2
assert Path("peer").read_text() == "user"
Path("peer").unlink()
p.unlink()
Path("case.txt").write_text("case")
try:
    open("CASE.txt", "x").close()
    raise AssertionError("exclusive create accepted alias")
except FileExistsError:
    pass
os.rename("case.txt", "Case.txt")
assert "Case.txt" in os.listdir(".") and Path("case.txt").read_text() == "case"
for invalid in ("NUL.txt", "bad?", "name.", "a:b", "a\\b", "bad ", ".vx~:x"):
    try:
        os.lstat(invalid)
        raise AssertionError(invalid)
    except FileNotFoundError:
        pass
    try:
        open(invalid, "x").close()
        raise AssertionError(invalid)
    except OSError as exc:
        assert exc.errno == errno.EINVAL, exc
    try:
        os.rename("case.txt", invalid)
        raise AssertionError(invalid)
    except OSError as exc:
        assert exc.errno == errno.EINVAL, exc
'@ | Set-Content -Encoding Ascii -Path $probe
$literal = Join-Path $repo '.vx~4142'
[IO.File]::WriteAllText($literal, 'native')
& $vmia shell -v $repoMount -w /work -- python3 probe.py
if ($LASTEXITCODE -or [IO.File]::ReadAllText($literal) -cne 'native') { throw 'Native Windows name probe failed' }
Remove-Item -LiteralPath $probe
Remove-Item -LiteralPath $literal
$caseRead = & $vmia shell -v "${repoMount}:immutable" -- cat /work/CASE.TXT
if ($LASTEXITCODE -or $caseRead -cne 'case') { throw 'Immutable mount lost native lookup' }
$script = Join-Path $PSScriptRoot 'guest_names.sh'
Copy-Item -LiteralPath $script -Destination $repo
& $vmia shell -v $repoMount -w /work -- /bin/sh -e guest_names.sh insensitive
if ($LASTEXITCODE) { throw 'Ordinary Windows directory name tests failed' }
& $vmia shell -v $repoMount -w /root -- /bin/sh -ec 'mkdir names; cd names; sh /work/guest_names.sh linux'
if ($LASTEXITCODE) { throw 'Private storage lost Linux filenames' }
# Only change the flag on an empty, disposable fixture. No changes to user directories.
$sensitive = Join-Path $env:VMIA_HOME 'Sensitive'
New-Item -ItemType Directory -Path $sensitive | Out-Null
& fsutil.exe file setCaseSensitiveInfo $sensitive enable
# fsutil may return 0 after reporting access denied. Check actual native lookup
# in the disposable fixture, independently of VMIA, locale and exit status.
$testFile = Join-Path $sensitive 'NativeProbe'
[IO.File]::WriteAllText($testFile, 'probe')
try {
    if ([IO.File]::ReadAllText($testFile) -cne 'probe') { throw 'Cannot read native probe' }
    $folds = [IO.File]::Exists((Join-Path $sensitive 'nativeprobe'))
} finally {
    [IO.File]::Delete($testFile)
}
if (-not $folds) {
    & $vmia shell -v $repoMount -v "${sensitive}:/s" -w /s -- /bin/sh -e /work/guest_names.sh sensitive
    if ($LASTEXITCODE) { throw 'Case-sensitive NTFS name tests failed' }
} else {
    Write-Warning 'SKIP case-sensitive NTFS test: native lookup still folds case on this host'
}
Remove-Item (Join-Path $repo 'guest_names.sh')
$chinese = [string][char]0x8bf4 + [char]0x660e + '.txt'
$expected = @('README.md', 'Makefile', 'Final.txt', 'Case.txt', 'Source Files')
$names = @(Get-ChildItem -LiteralPath $repo -Force -Name)
if (Compare-Object $expected $names -CaseSensitive) { throw "Unexpected host spellings ($names)" }
if ([IO.File]::ReadAllText((Join-Path $repo "Source Files/$chinese")) -cne 'guest') { throw 'Unicode filename changed' }
& $vmia shell -v $repoMount -w /work -- /bin/sh -ec 'git init -b main; test $(git config --bool core.ignorecase) = true; git add .; git -c user.name=VMIA -c user.email=test@example.invalid commit -m guest'
if ($LASTEXITCODE -or !(Test-Path -LiteralPath (Join-Path $repo '.git/HEAD'))) { throw 'Missing native Git HEAD' }
function Invoke-ProjectGit {
    & $hostGit -C $repo -c user.name=VMIA -c user.email=test@example.invalid @args
    if ($LASTEXITCODE) { throw "Git for Windows failed ($args)" }
}
if ((Invoke-ProjectGit show HEAD:README.md) -cne 'hello') { throw 'Windows Git cannot read guest commit' }
$windowsChanges = Invoke-ProjectGit status --porcelain
if ($windowsChanges) { throw "Windows Git saw unexpected changes ($windowsChanges)" }
[IO.File]::WriteAllText((Join-Path $repo 'Host Note.txt'), 'native')
Invoke-ProjectGit add -- 'Host Note.txt'
Invoke-ProjectGit commit -m host
$noteText = & $vmia shell -v $repoMount -w /work -- git show 'HEAD:Host Note.txt'
if ($LASTEXITCODE -or $noteText -cne 'native') { throw 'Guest Git cannot read Windows commit' }
$changes = & $vmia shell -v $repoMount -w /work -- git status --porcelain
if ($LASTEXITCODE -or $changes) { throw "Guest Git saw unexpected changes ($changes)" }
Write-Output 'Windows and guest Git exchanged commits in one clean checkout'

# A Windows-created repository supplies the other direction, including
# case-preserving branch names, index updates and a checkout by the host.
$repo = Join-Path $env:VMIA_HOME 'Windows Git'
New-Item -ItemType Directory -Path $repo | Out-Null
$repoMount = "${repo}:/work"
Invoke-ProjectGit init -b main
[IO.File]::WriteAllText((Join-Path $repo 'Original.txt'), 'windows')
Invoke-ProjectGit add Original.txt
Invoke-ProjectGit commit -m windows
& $vmia shell -v $repoMount -w /work -- /bin/sh -ec 'git switch -c Feature; git mv Original.txt Updated.txt; git -c user.name=VMIA -c user.email=test@example.invalid commit -m rename'
if ($LASTEXITCODE) { throw 'Guest cannot update a Windows-created repository' }
if ((Invoke-ProjectGit branch --show-current) -cne 'Feature') { throw 'Branch spelling lost' }
if ((Invoke-ProjectGit show HEAD:Updated.txt) -cne 'windows') { throw 'Renamed file not readable on Windows' }
Invoke-ProjectGit switch main
$back = & $vmia shell -v $repoMount -w /work -- /bin/sh -ec 'test ! -e Updated.txt; cat Original.txt'
if ($LASTEXITCODE -or $back -cne 'windows') { throw 'Guest did not see host checkout' }
Write-Output 'Windows-created repository passed branch, rename and checkout checks'

# PowerShell supplies source, Python writes JSON, Node consumes it through a
# guest symlink, Git records both in the mounted directory. Fresh workers each time.
@'
import json, pathlib, sqlite3, ssl, sys
db = sqlite3.connect("state.db")
db.execute("create table demo (n integer)")
db.execute("insert into demo values (42)")
db.commit()
value = db.execute("select n from demo").fetchone()[0]
db.close()
pathlib.Path("value.json").write_text(json.dumps({"value": value}))
pathlib.Path("data.json").symlink_to("value.json")
print(sys.version, ssl.OPENSSL_VERSION)
'@ | Set-Content -Encoding Ascii -Path (Join-Path $project 'generate.py')
@'
const fs = require("node:fs");
const assert = require("node:assert/strict");
assert.ok(fs.lstatSync("data.json").isSymbolicLink());
assert.equal(require("./data.json").value, 42);
fs.promises.writeFile("result.txt", "verified").then(() => console.log(process.version));
'@ | Set-Content -Encoding Ascii -Path (Join-Path $project 'check.js')
& $vmia shell -v $mount -w /work -- python3 generate.py
if ($LASTEXITCODE) { throw 'Python project failed' }
& $vmia shell -v $mount -w /work -- node check.js
if ($LASTEXITCODE -or (Get-Content (Join-Path $project 'result.txt')) -cne 'verified') { throw 'Node project failed' }
& $vmia shell -v $mount -w /work -- /bin/sh -ec 'git --version; git init -b main; git add result.txt data.json value.json; git -c user.name=VMIA -c user.email=test@example.invalid commit -m test'
if ($LASTEXITCODE) { throw 'Git commit failed' }
$result = & $vmia shell -v "${mount}:ro" -w /work -- git show HEAD:result.txt
if ($LASTEXITCODE -or $result -cne 'verified') { throw 'Git readback failed' }
$link = & $vmia shell -v "${mount}:ro" -w /work -- git ls-tree HEAD data.json
if ($LASTEXITCODE -or $link -notmatch '^120000 blob ') { throw 'Git symlink mode lost' }
Assert-AccessUnchanged
Write-Output 'Python, Node and Git shared one Windows project across shell launches'

# Compare complete commands on the same runner, including shell startup.
$files = Join-Path $project 'files'
New-Item -Type Directory -Path $files | Out-Null
1..128 | ForEach-Object { [IO.File]::WriteAllText((Join-Path $files "$_.txt"), 'vmia') }
@'
from pathlib import Path
files = list(Path("files").iterdir())
assert len(files) == 128 and sum(len(f.read_bytes()) for f in files) == 512
'@ | Set-Content -Encoding Ascii -Path (Join-Path $project 'scan.py')
@'
const fs = require("node:fs");
const files = fs.readdirSync("files");
if (files.length !== 128 || files.reduce((n, f) => n + fs.readFileSync("files/" + f).length, 0) !== 512) process.exit(1);
'@ | Set-Content -Encoding Ascii -Path (Join-Path $project 'scan.js')
# Run workers concurrently and inspect the Windows ACLs while the mount is live.
@'
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import time
def read(i):
    return Path("files", f"{i}.txt").read_bytes()
with ThreadPoolExecutor(max_workers=8) as pool:
    assert list(pool.map(read, range(1, 129))) == [b"vmia"] * 128
Path("ready").touch()
for _ in range(300):
    if Path("finish").exists():
        break
    time.sleep(0.1)
else:
    raise RuntimeError("host did not respond")
'@ | Set-Content -Encoding Ascii -Path (Join-Path $project 'parallel.py')
$argsList = @('shell', '-v', ('"' + $mount + '"'), '-w', '/work', '--', 'python3', 'parallel.py')
$child = Start-Process -FilePath $vmia -ArgumentList $argsList -PassThru -NoNewWindow
try {
    $deadline = [DateTime]::UtcNow.AddSeconds(30)
    while (!(Test-Path -LiteralPath (Join-Path $project 'ready'))) {
        if ($child.HasExited -or [DateTime]::UtcNow -gt $deadline) { throw 'Concurrent reads failed' }
        Start-Sleep -Milliseconds 100
    }
    Assert-AccessUnchanged
    $value = & $vmia shell -v "${mount}:share,ro" -- /bin/cat /work/input
    if ($LASTEXITCODE -or $value -cne 'host') { throw 'Legacy mount spelling failed' }
    Assert-AccessUnchanged
} finally {
    [IO.File]::WriteAllText((Join-Path $project 'finish'), 'done')
    if (!$child.WaitForExit(30000)) { throw 'Concurrent worker did not exit' }
}
if ($child.ExitCode) { throw "Concurrent worker failed ($($child.ExitCode))" }
Assert-AccessUnchanged
Write-Output 'Concurrent reads and live ACL checks passed'

& $vmia shell -v $mount -w /work -- git add files
if ($LASTEXITCODE) { throw 'Cannot stage scan fixtures' }
function Measure-Project([string]$PathSpec) {
    foreach ($command in @('python3 scan.py', 'git status --porcelain', 'node scan.js')) {
        $words = $command.Split(' ')
        $samples = @(foreach ($i in 0..3) {
            $timer = [Diagnostics.Stopwatch]::StartNew()
            & $vmia shell -v $PathSpec -w /work -- @words | Out-Null
            if ($LASTEXITCODE) { throw "Project scan failed for $command" }
            if ($i) { $timer.ElapsedMilliseconds }
        })
        $median = ($samples | Sort-Object)[1]
        Write-Output "Project scan $command median ${median}ms after warm-up, samples $samples"
    }
}
Measure-Project $mount
