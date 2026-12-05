#!/usr/bin/env python3
"""Check VMIA's native Darwin x86-64 worker with Alpine and Wine."""

import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import re
import shutil
import signal
import struct
import subprocess
import tempfile
import time


FIXTURES = Path(__file__).resolve().parent / 'fixtures'
CMD = '/usr/lib/wine/x86_64-windows/cmd.exe'
EXEC = """exec /usr/bin/env VMIA_EXEC_TEST=passed /bin/sh -c '
    test "$$" = "$1" &&
    test "$VMIA_EXEC_TEST" = passed &&
    test "$2" = "argument with spaces" &&
    exec /vmia-exec-test/readlink /proc/self/exe
' sh "$$" "argument with spaces" """


def cold_start_timeout(check):
    # Let the opt-in trace capture long runs under Wine's setupapi logging.
    return {'install': 240, 'wow64': 360, 'wow64-unicode': 360, 'wow64-gui': 450}.get(check, 150)


def check_dynamic_busybox(rootfs):
    with (rootfs / 'bin/busybox').open('rb') as executable:
        header = executable.read(64)
        if (len(header) == 64 and header.startswith(b'\x7fELF\x02\x01')
                and struct.unpack_from('<H', header, 18)[0] == 62):
            offset = struct.unpack_from('<Q', header, 32)[0]
            size, count = struct.unpack_from('<HH', header, 54)
            if size == 56:
                for index in range(count):
                    executable.seek(offset + index * size)
                    if executable.read(4) == b'\x03\x00\x00\x00':  # PT_INTERP
                        return
    raise AssertionError('/bin/busybox must be a dynamically linked x86-64 ELF')


def check_cmd_architecture(rootfs):
    with (rootfs / CMD.lstrip('/')).open('rb') as executable:
        header = executable.read(64)
        if len(header) == 64 and header.startswith(b'MZ'):
            executable.seek(struct.unpack_from('<I', header, 0x3c)[0])
            pe = executable.read(26)
            if pe[:6] == b'PE\0\0\x64\x86' and pe[24:26] == b'\x0b\x02':
                return
    raise AssertionError(f'{CMD} must be an x86-64 PE32+ executable')


def run_guest(base_command, environment, *arguments, timeout=30, forbidden_stderr=(), cli=False,
              check_stderr=None):
    # Wine's background processes can keep output descriptors open after cmd exits.
    with tempfile.TemporaryFile() as stdout, tempfile.TemporaryFile() as stderr:
        process = subprocess.Popen([*base_command, *arguments], stdin=subprocess.DEVNULL,
                                   stdout=stdout, stderr=stderr, env=environment,
                                   start_new_session=True)
        try:
            status = process.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            status = f'timeout after {timeout}s'
        finally:
            # The CLI relays SIGTERM to its separate worker session and removes its layer.
            if cli and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    pass
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()
        stdout.seek(0)
        stderr.seek(0)
        output = stdout.read().decode(errors='replace').strip()
        errors = stderr.read().decode(errors='replace').strip()
    if status:
        raise AssertionError(f'{arguments!r} failed ({status})\n{output}\n{errors}')
    for message in forbidden_stderr:
        if message in errors:
            raise AssertionError(f'{arguments!r} reported {message!r}\n{errors}')
    if check_stderr:
        check_stderr(errors)
    return output


def check_eventlog_start(errors):
    start_pattern = re.compile(
        r'^([\d.]+):([0-9a-f]+):trace:service:process_send_start_message .* L"EventLog"', re.M)
    start = start_pattern.search(errors)
    if not start:
        raise AssertionError(f'cold boot did not report starting EventLog\n{errors}')
    reply_pattern = re.compile(rf'^([\d.]+):{start[2]}:trace:service:service_start returning (\d+)', re.M)
    reply = reply_pattern.search(errors, start.end())
    if not reply or reply[2] != '0':
        raise AssertionError(f'EventLog did not finish startup successfully\n{errors}')
    print(f'Wine EventLog startup responded in {float(reply[1]) - float(start[1]):.3f}s', flush=True)


def check_defaultinstall(errors):
    start = re.search(r'^([\d.]+):([0-9a-f]+):trace:setupapi:InstallHinfSectionW .*'
                      r'cmdline L"DefaultInstall 128 ', errors, re.M)
    if not start:
        raise AssertionError('cold boot did not enter Wine DefaultInstall')
    trace = re.compile(rf'^([\d.]+):{start[2]}:trace:setupapi:(.*)$', re.M)
    dlls = []
    register_dlls = None
    for match in trace.finditer(errors, start.end()):
        stamp, line = match.groups()
        if register_dlls is None:
            if line.startswith('install_fake_dll '):
                dlls.append(float(stamp))
            elif (line.startswith('SetupFindNextMatchLineW ')
                  and ',L"RegisterDlls"): returning ' in line):
                # The selected INF section can inherit RegisterDlls through Needs.
                register_dlls = float(stamp)
        elif line.startswith('do_register_dll calling DllRegisterServer ') and line.endswith('\\cryptdlg.dll"'):
            cryptdlg = float(stamp)
            break
    else:
        raise AssertionError('DefaultInstall did not reach cryptdlg.dll registration')
    entry = float(start[1])
    if len(dlls) < 2 or not entry <= dlls[0] <= dlls[-1] <= register_dlls <= cryptdlg:
        raise AssertionError('DefaultInstall did not generate DLLs before RegisterDlls in order')
    print(f'Wine DefaultInstall through cryptdlg.dll in {cryptdlg - entry:.3f}s '
          f'(INF to first DLL {dlls[0] - entry:.3f}s, {len(dlls)} DLLs in {dlls[-1] - dlls[0]:.3f}s, '
          f'last DLL to RegisterDlls {register_dlls - dlls[-1]:.3f}s, '
          f'RegisterDlls to cryptdlg.dll {cryptdlg - register_dlls:.3f}s)', flush=True)


def check_wow64_frame(errors):
    title = re.search(r'xdg_toplevel[@#](\d+)\.set_title\("VMIA Win32 window"\)', errors)
    if not title:
        raise AssertionError('the PE32 window did not publish its Wayland title')
    top = title[1]
    # Wine's cold boot logs multiple Wayland clients, each with its own object IDs.
    # The fixture's requests are the ones immediately preceding its unique title.
    roles = list(re.finditer(rf'xdg_surface[@#](\d+)\.get_toplevel\(new id xdg_toplevel[@#]{top}\)',
                             errors[:title.start()]))
    if not roles:
        raise AssertionError('the PE32 window did not create an xdg_surface')
    role = roles[-1]
    xdg = role[1]
    surfaces = list(re.finditer(rf'get_xdg_surface\(new id xdg_surface[@#]{xdg}, wl_surface[@#](\d+)\)',
                                errors[:role.start()]))
    if not surfaces:
        raise AssertionError('the PE32 window did not create a Wayland surface')
    wl = surfaces[-1]
    configure = re.search(rf'xdg_surface[@#]{xdg}\.ack_configure\(\d+\)', errors[title.end():])
    if not configure:
        raise AssertionError('the PE32 window did not acknowledge its Wayland configure')
    frame = errors[title.end() + configure.end():]
    if not re.search(rf'wl_surface[@#]{wl[1]}\.attach\(wl_buffer[@#]\d+,[^\n]*\).*?'
                     rf'wl_surface[@#]{wl[1]}\.commit\(\)', frame, re.S):
        raise AssertionError('the PE32 window did not commit a Wayland frame')


def check_wow64(runner, rootfs, vmia, compiler, gui, wine_home, check, wine_locale=None):
    with tempfile.TemporaryDirectory(prefix='vmia-wine-wow64-') as directory:
        home = Path(directory) / 'home'
        if wine_home:
            subprocess.run(['/bin/cp', '-cR', wine_home.resolve(strict=True), home], check=True)
        else:
            home.mkdir()
        binary = home / 'win32_wow64.exe'
        window = check == 'wow64-gui'
        if window:
            source = FIXTURES / 'win32_wow64_gui.c'
            flags = ['-luser32', '-lole32', '-luuid']
            expected = 'win32 wow64 window ok'
            result = 'activated a 32-bit COM class and committed a native Wayland frame'
        elif check == 'wow64-unicode':
            source = FIXTURES / 'win32_wow64_unicode.c'
            flags = []
            expected = 'win32 wow64 Unicode file ok'
            result = 'created a Unicode filename'
            shutil.copytree(wine_locale, home / 'vmia-test-locale')
        else:
            source = FIXTURES / 'win32_wow64.c'
            flags = ['-nostdlib', '-Wl,--entry,start', '-Wl,--subsystem,console', '-lkernel32']
            expected = 'win32 wow64 ok'
            result = 'wrote to stdout'
        subprocess.run([compiler, 'cc', '-target', 'x86-windows-gnu', '-O2',
                        *flags, source, '-o', binary], check=True)
        with binary.open('rb') as executable:
            header = executable.read(64)
            executable.seek(struct.unpack_from('<I', header, 0x3c)[0])
            pe = executable.read(26)
            if header[:2] != b'MZ' or pe[:6] != b'PE\0\0\x4c\x01' or pe[24:26] != b'\x0b\x01':
                raise AssertionError('WoW64 fixture must be a PE32 i386 executable')
        command = [str(vmia.resolve(strict=True)), 'run', '--platform', 'linux/amd64']
        if gui or window:
            command.append('--gui')
        if window:
            command += ['-e', 'WAYLAND_DEBUG=client']
        if check == 'wow64-unicode':
            command += ['-e', 'LC_ALL=C.UTF-8', '-e', 'LOCPATH=/root/vmia-test-locale']
        command += ['-v', f'{home}:/root:rw', '-e', 'WINEARCH=wow64',
                    '-e', 'WINEDLLOVERRIDES=mscoree,mshtml=', str(rootfs)]
        environment = {**os.environ, 'VMIA_ROSETTA_WORKER': runner, 'VMIA_NO_XWAYLAND': '1'}
        output = run_guest(command, environment, 'wine64', '/root/win32_wow64.exe',
                           timeout=cold_start_timeout(check), cli=True,
                           check_stderr=check_wow64_frame if window else None,
                           forbidden_stderr=('boot event wait timed out',))
        if output.splitlines()[-1:] != [expected]:
            raise AssertionError(f'PE32 execution returned {output!r}')
        print(f'vmia run: Wine WoW64 ran an i386 PE32 and {result}', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elfrun', type=Path, help='VMIA universal Mach-O from build_rosetta_macos.sh')
    parser.add_argument('rootfs', type=Path, help='Alpine x86-64 rootfs with Wine installed')
    parser.add_argument('--check', choices=('elf', 'proc', 'exec', 'hosts', 'wine', 'cmd', 'eventlog', 'install', 'wow64', 'wow64-gui', 'wow64-unicode', 'all'),
                        default='all')
    parser.add_argument('--vmia', type=Path, help='Run the Wine cold-start check through this VMIA CLI')
    parser.add_argument('--zig', default=os.environ.get('ZIG', 'zig'), help='Zig compiler used for the PE32 WoW64 fixture')
    parser.add_argument('--gui', action='store_true', help='Use native Wayland for the WoW64 check')
    parser.add_argument('--wine-home', type=Path, help='Clone a prepared Wine home for the WoW64 check')
    parser.add_argument('--wine-locale', type=Path, help='glibc locale directory containing C.utf8')
    args = parser.parse_args()
    wow64 = args.check in ('wow64', 'wow64-gui', 'wow64-unicode')
    if wow64 and not args.vmia:
        parser.error('WoW64 checks require --vmia')
    if (args.gui or args.wine_home) and not wow64:
        parser.error('--gui and --wine-home require a WoW64 check')
    if args.check == 'wow64-unicode' and (not args.wine_locale or
                                          not (args.wine_locale / 'C.utf8/LC_CTYPE').is_file()):
        parser.error('--check wow64-unicode requires --wine-locale with glibc C.utf8 data')
    rootfs = args.rootfs.resolve(strict=True)
    cold_boot = args.check in ('cmd', 'eventlog', 'install', 'all')
    if cold_boot:
        check_cmd_architecture(rootfs)
    runner = str(args.elfrun.resolve(strict=True))
    if wow64:
        check_wow64(runner, rootfs, args.vmia, args.zig, args.gui, args.wine_home, args.check, args.wine_locale)
        return
    command = [runner, 'run', '--rootfs', str(rootfs)]
    environment = {'HOME': '/root', 'PATH': '/usr/bin:/bin', 'TMPDIR': '/tmp'}
    if args.check in ('elf', 'all'):
        check_dynamic_busybox(rootfs)
        machine = run_guest(command, environment, '/bin/busybox', 'uname', '-m')
        if machine != 'x86_64':
            raise AssertionError(f'unexpected guest architecture {machine!r}')
        print('Rosetta 2 ran Alpine’s dynamic x86-64 BusyBox', flush=True)
    if args.check in ('proc', 'all'):
        for applet in ('readlink', 'realpath'):
            output = run_guest(command, environment, f'/usr/bin/{applet}', '/proc/self/exe')
            if output.splitlines()[-1:] != ['/bin/busybox']:
                raise AssertionError(f'{applet} /proc/self/exe returned {output!r}')
        run_guest(command, environment, '/bin/busybox', 'test', '-f', '/proc/self/exe')
        print('Rosetta 2 resolved /proc/self/exe', flush=True)
    if args.check in ('exec', 'all'):
        with tempfile.TemporaryDirectory(prefix='vmia-r2-exec-') as directory:
            # Alpine's readlink, env and sh normally resolve to the same BusyBox file.
            # Give the final exec a distinct file so a stale /proc/self/exe fails this check.
            shutil.copy2(rootfs / 'bin/busybox', Path(directory) / 'readlink')
            bound_command = [runner, 'run', '--bind-ro', directory, '/vmia-exec-test',
                             '--rootfs', str(rootfs)]
            output = run_guest(bound_command, environment, '/bin/sh', '-c', EXEC)
        if output.splitlines()[-1:] != ['/vmia-exec-test/readlink']:
            raise AssertionError(f'execve chain returned {output!r}')
        print('Rosetta 2 execve updated /proc/self/exe and preserved PID, arguments and environment', flush=True)
    if args.check in ('hosts', 'all'):
        with tempfile.TemporaryDirectory(dir='/private/tmp', prefix='vmia-r2-hosts-') as state:
            image = Path(state) / 'root'
            subprocess.run(['/bin/cp', '-cR', str(rootfs), str(image)], check=True)
            hosts = image / 'etc/hosts'
            if hosts.parent.is_symlink():
                raise AssertionError('the Alpine test image must have a directory at /etc')
            hosts.unlink(missing_ok=True)
            lookup = [runner, 'run', '--rootfs', str(image)]
            for contents, expected in ((None, '10.0.2.15'), ('', '10.0.2.15'),
                                       ('192.0.2.23 elfrun\n', '192.0.2.23')):
                if contents is not None:
                    hosts.write_text(contents)
                output = run_guest(lookup, environment, '/bin/sh', '-c', 'getent hosts "$(hostname)"')
                if output.split()[:1] != [expected]:
                    raise AssertionError(f'getent with /etc/hosts {contents!r} returned {output!r}')
        print('Rosetta 2 resolved its hostname with missing, empty and custom /etc/hosts', flush=True)
    if args.check in ('wine', 'all'):
        version = run_guest(command, environment, '/usr/bin/wine64', '--version')
        if not version.startswith('wine-'):
            raise AssertionError(f'unexpected Wine version {version!r}')
        print(f'Rosetta 2 loaded Alpine Wine ({version})', flush=True)
    if cold_boot:
        check_eventlog = args.check in ('eventlog', 'all')
        wine_debug, check_stderr = {
            'eventlog': ('+timestamp,+service', check_eventlog_start),
            'install': ('+timestamp,+setupapi', check_defaultinstall),
        }.get('eventlog' if check_eventlog else args.check, (None, None))
        with ExitStack() as cleanup:
            if args.vmia:
                home = rootfs / 'root'
                prefix = home / '.wine'
                if home.is_symlink() or prefix.exists() or prefix.is_symlink():
                    raise AssertionError('use a clean Alpine image with an uninitialized /root/.wine')
                cli = str(args.vmia.resolve(strict=True))
                writable_command = [cli, 'run', '--platform', 'linux/amd64']
                if wine_debug:
                    writable_command += ['-e', f'WINEDEBUG={wine_debug}']
                writable_command.append(str(rootfs))
                wine_environment = {**os.environ, 'VMIA_ROSETTA_WORKER': runner,
                                    'VMIA_REPO': str(Path(__file__).resolve().parents[2])}
                wine = 'wine64'
            else:
                state = cleanup.enter_context(
                    tempfile.TemporaryDirectory(dir='/private/tmp', prefix='vmia-r2-'))
                image = Path(state) / 'root'
                subprocess.run(['/bin/cp', '-cR', str(rootfs), str(image)], check=True)
                prefix_parent = Path(tempfile.mkdtemp(dir=image / 'tmp', prefix='vmia-wine-'))
                prefix = '/' + (prefix_parent / 'prefix').relative_to(image).as_posix()
                writable_command = [runner, 'run', '--rootfs-rw', str(image)]
                wine_environment = {**environment, 'WINEPREFIX': prefix}
                if wine_debug:
                    wine_environment['WINEDEBUG'] = wine_debug
                wine = '/usr/bin/wine64'
            arguments = (wine, 'cmd.exe', '/c', 'ver')
            if check_eventlog:
                arguments = ('/bin/sh', '-ec', '"$1" cmd.exe /c ver; "$1" sc.exe query EventLog', 'sh', wine)
            start = time.monotonic()
            output = run_guest(writable_command, wine_environment, *arguments, timeout=cold_start_timeout(args.check),
                               cli=bool(args.vmia), check_stderr=check_stderr,
                               forbidden_stderr=('boot event wait timed out',
                                                 'receiving command result timed out'))
            elapsed = time.monotonic() - start
            version = next((line for line in output.splitlines() if 'Microsoft Windows' in line), None)
            if not version:
                raise AssertionError(f'cmd.exe /c ver returned {output!r}')
            if check_eventlog and not re.search(r'^\s*STATE\s*:\s*4\s+RUNNING\b', output, re.M):
                raise AssertionError(f'EventLog is not running\n{output}')
            entry = 'vmia run' if args.vmia else 'elfrun'
            print(f'{entry}: {version} from an empty prefix in {elapsed:.1f}s')


if __name__ == '__main__':
    try:
        main()
    except AssertionError as error:
        raise SystemExit(str(error)) from None
