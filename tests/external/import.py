#!/usr/bin/env python3
"""Vendors upstream test suites and libraries into tests/external/<component>/upstream/.

    python3 tests/external/import.py COMPONENT [--version VERSION]
    python3 tests/external/import.py --check

A component is a directory with an UPSTREAM.txt file and the upstream/ tree it describes. Import
fetches the pinned source, copies the files the include/exclude rules select, and records a
digest of the resulting tree. With --version it first moves the pin: the commit is resolved from
the upstream tag. --check verifies, offline, that every upstream/ tree is exactly what its UPSTREAM.txt
file describes: nothing in upstream/ is ever edited by hand.

UPSTREAM.txt is line-oriented: a key, whitespace, a value; "#" starts a comment.
    component   name, the directory's own
    license     SPDX expression, then the license file (which the rules must copy)
    repository  the git repository
    tag         the tag of a version: "{version}" or "v{version}"
    url         a release archive to download; "{version}" and "{commit}" are substituted.
                Without it, the files come from a shallow clone of the tag, which must be at the
                recorded commit: the commit id authenticates the content
    sha256      of the archive ("-" without url)
    version     the pinned version
    commit      the commit the tag names
    imported    the date of the last import
    include     a pattern of files to copy; repeated
    exclude     a pattern of files not to copy; repeated
    bazel-dep   MODULE COMPONENT: the component must be at the version upstream's MODULE.bazel gives
                bazel_dep MODULE; repeated
    tree        the digest of upstream/ (written by import)
Patterns are relative to the source's root: "*" and "?" stay within a path component, "**" spans
components, "[...]" is a character class.
"""

import argparse
import datetime
import hashlib
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

ROOT = Path(__file__).resolve().parent
KEYS = ('component', 'license', 'repository', 'tag', 'url', 'sha256', 'version', 'commit', 'imported',
        'include', 'exclude', 'bazel-dep', 'tree')
REPEATED = ('include', 'exclude', 'bazel-dep')


class UpstreamError(Exception):
    pass


def read_upstream(component):
    path = ROOT / component / 'UPSTREAM.txt'
    fields = {key: [] for key in REPEATED}
    for number, line in enumerate(path.read_text().splitlines(), 1):
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        key, _, value = line.partition(' ')
        value = value.strip()
        if key not in KEYS or not value:
            raise UpstreamError(f'{path}:{number}: expected "KEY VALUE" with a known key')
        if key in REPEATED:
            fields[key].append(value)
        elif key in fields:
            raise UpstreamError(f'{path}:{number}: {key} given twice')
        else:
            fields[key] = value
    if fields.get('component') != component:
        raise UpstreamError(f'{path}: component must be {component}')
    return fields


def write_upstream(component, fields):
    """Rewrites the values of UPSTREAM.txt's single keys in place, keeping its comments and order."""
    path = ROOT / component / 'UPSTREAM.txt'
    lines = []
    for line in path.read_text().splitlines():
        key = line.split(' ', 1)[0]
        if key in fields and key not in REPEATED:
            line = f'{key:<11}{fields[key]}'
        lines.append(line)
    path.write_text('\n'.join(lines) + '\n')


def pattern_regex(pattern):
    out = []
    index = 0
    while index < len(pattern):
        char = pattern[index]
        if pattern.startswith('**/', index):
            out.append('(?:.*/)?')
            index += 3
        elif pattern.startswith('**', index):
            out.append('.*')
            index += 2
        elif char == '*':
            out.append('[^/]*')
            index += 1
        elif char == '?':
            out.append('[^/]')
            index += 1
        elif char == '[':
            end = pattern.index(']', index + 1)
            out.append('[' + pattern[index + 1:end].replace('!', '^', 1) + ']')
            index = end + 1
        else:
            out.append(re.escape(char))
            index += 1
    return re.compile(''.join(out) + r'\Z')


def selected(fields, path):
    def matches(patterns):
        return any(pattern_regex(pattern).match(path) for pattern in patterns)
    return matches(fields['include']) and not matches(fields['exclude'])


def _gitignore_rules(gitignore_path):
    """Parses one .gitignore file into (negated, dir_only, anchored, regex) tuples."""
    rules = []
    for raw in gitignore_path.read_text(errors='replace').splitlines():
        line = raw.strip()
        if not line or line.startswith('#'):
            continue
        negated = line.startswith('!')
        if negated:
            line = line[1:]
        dir_only = line.endswith('/')
        if dir_only:
            line = line[:-1]
        if not line:
            continue
        anchored = '/' in line
        if line.startswith('/'):
            line = line[1:]
        rules.append((negated, dir_only, anchored, pattern_regex(line)))
    return rules


def _is_gitignored(rel_path, is_dir, rule_stack):
    ignored = False
    for base, rules in rule_stack:
        if base:
            if not rel_path.startswith(base + '/'):
                continue
            sub = rel_path[len(base) + 1:]
        else:
            sub = rel_path
        name = sub.rsplit('/', 1)[-1]
        for negated, dir_only, anchored, regex in rules:
            if dir_only and not is_dir:
                continue
            target = sub if anchored else name
            if regex.match(target):
                ignored = not negated
    return ignored


def _walk_respecting_gitignore(directory):
    """Lists files/symlinks under `directory`, skipping paths ignored by .gitignore files inside it."""
    results = []

    def walk(current, rel_dir, rule_stack):
        gitignore = current / '.gitignore'
        if gitignore.is_file():
            rule_stack = rule_stack + [(rel_dir, _gitignore_rules(gitignore))]
        for entry in sorted(current.iterdir()):
            rel = f'{rel_dir}/{entry.name}' if rel_dir else entry.name
            is_dir = entry.is_dir() and not entry.is_symlink()
            if _is_gitignored(rel, is_dir, rule_stack):
                continue
            if is_dir:
                walk(entry, rel, rule_stack)
            elif entry.is_file() or entry.is_symlink():
                results.append(entry)

    walk(directory, '', [])
    return results


def vendored_files(directory):
    """The files of a vendored tree: in a git checkout, those git does not ignore, so the build
    products an upstream build system writes into its own tree and ignores itself (LTP's configure
    generates include/lapi/syscalls.h there) are not part of it. Elsewhere, walk the tree while
    honoring the tree's own .gitignore files."""
    listing = subprocess.run(['git', '-C', str(directory), 'ls-files', '-z', '--cached', '--others',
                              '--exclude-standard', '--full-name', '.'], capture_output=True)
    if listing.returncode:
        return _walk_respecting_gitignore(directory)
    top = subprocess.run(['git', '-C', str(directory), 'rev-parse', '--show-toplevel'], check=True,
                         capture_output=True, text=True).stdout.strip()
    paths = (Path(top) / name for name in filter(None, listing.stdout.decode().split('\0')))
    return [path for path in paths if path.is_file() or path.is_symlink()]


def tree_digest(directory):
    """SHA-256 over "<sha256> <mode> <path>" lines, sorted by path; mode is 755 or 644."""
    lines = []
    for path in sorted(vendored_files(directory)):
        if path.is_symlink():
            raise UpstreamError(f'{path}: symbolic links are not vendored')
        relative = path.relative_to(directory).as_posix()
        mode = '755' if os.access(path, os.X_OK) else '644'
        lines.append(f'{hashlib.sha256(path.read_bytes()).hexdigest()} {mode} {relative}\n')
    return hashlib.sha256(''.join(lines).encode()).hexdigest(), len(lines)


def resolve_commit(fields, version):
    tag = fields['tag'].format(version=version)
    output = subprocess.run(['git', 'ls-remote', fields['repository'], f'refs/tags/{tag}', f'refs/tags/{tag}^{{}}'],
                            check=True, capture_output=True, text=True).stdout
    refs = dict(reversed(line.split('\t')) for line in output.splitlines())
    commit = refs.get(f'refs/tags/{tag}^{{}}') or refs.get(f'refs/tags/{tag}')
    if not commit:
        raise UpstreamError(f'{fields["repository"]} has no tag {tag}')
    return commit


def archive_files(fields):
    """The files of the pinned release archive, checked against its SHA-256: (path, data, mode)."""
    url = fields['url'].format(version=fields['version'], commit=fields['commit'])
    print(f'{fields["component"]}: downloading {url}')
    with urllib.request.urlopen(url, timeout=300) as response:
        archive = response.read()
    digest = hashlib.sha256(archive).hexdigest()
    if fields['sha256'] == '-':
        fields['sha256'] = digest
    elif digest != fields['sha256']:
        raise UpstreamError(f'{url} has SHA-256 {digest}, UPSTREAM.txt says {fields["sha256"]}')
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        if len({member.name.split('/', 1)[0] for member in tar.getmembers()}) != 1:
            raise UpstreamError(f'{url}: expected one top-level directory')
        for member in tar.getmembers():
            if member.isfile():
                yield member.name.split('/', 1)[1], tar.extractfile(member).read(), member.mode


def clone_files(fields, temporary):
    """The files of the pinned commit, from a shallow clone of its tag: (path, data, mode)."""
    tag = fields['tag'].format(version=fields['version'])
    print(f'{fields["component"]}: cloning {fields["repository"]} at {tag}')
    clone = Path(temporary) / 'clone'
    subprocess.run(['git', '-c', 'advice.detachedHead=false', 'clone', '--quiet', '--depth', '1',
                    '--branch', tag, fields['repository'], str(clone)], check=True)
    head = subprocess.run(['git', '-C', str(clone), 'rev-parse', 'HEAD'], check=True, capture_output=True,
                          text=True).stdout.strip()
    if head != fields['commit']:
        raise UpstreamError(f'tag {tag} is at {head}, UPSTREAM.txt says {fields["commit"]}')
    listing = subprocess.run(['git', '-C', str(clone), 'ls-files', '-s', '-z'], check=True,
                             capture_output=True).stdout.decode()
    for entry in filter(None, listing.split('\0')):
        info, path = entry.split('\t', 1)
        mode = int(info.split()[0], 8)
        if mode in (0o100644, 0o100755):
            yield path, (clone / path).read_bytes(), mode


def bazel_deps(module_text):
    return dict(re.findall(r'bazel_dep\(\s*name\s*=\s*"([^"]+)"\s*,\s*version\s*=\s*"([^"]+)"', module_text))


def check_bazel_deps(component, fields):
    """Every bazel-dep line names a component that must be at the version upstream asks for."""
    if not fields['bazel-dep']:
        return []
    problems = []
    deps = bazel_deps((ROOT / component / 'upstream' / 'MODULE.bazel').read_text())
    for line in fields['bazel-dep']:
        module, library = line.split()
        wanted, have = deps.get(module), read_upstream(library)['version']
        if wanted != have:
            problems.append(f'{component}: MODULE.bazel wants {module} {wanted}, {library} is at {have}')
    return problems


def import_component(component, version):
    fields = read_upstream(component)
    if version:
        fields['version'] = version
        fields['commit'] = resolve_commit(fields, version)
        fields['sha256'] = '-'
    license_file = fields['license'].split()[-1]
    with tempfile.TemporaryDirectory() as temporary:
        staging = Path(temporary) / 'upstream'
        files = archive_files(fields) if 'url' in fields else clone_files(fields, temporary)
        for relative, data, mode in files:
            if not selected(fields, relative):
                continue
            target = staging / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            target.chmod(0o755 if mode & 0o111 else 0o644)
        if not (staging / license_file).is_file():
            raise UpstreamError(f'{component}: the rules do not copy the license file {license_file}')
        destination = ROOT / component / 'upstream'
        shutil.rmtree(destination, ignore_errors=True)
        shutil.copytree(staging, destination)
    fields['tree'], count = tree_digest(destination)
    fields['imported'] = datetime.date.today().isoformat()
    write_upstream(component, fields)
    size = sum(path.stat().st_size for path in destination.rglob('*') if path.is_file())
    print(f'{component}: {count} files, {size / 2**20:.1f} MiB, version {fields["version"]}, commit {fields["commit"]}')
    for problem in check_bazel_deps(component, read_upstream(component)):
        print(f'warning: {problem}', file=sys.stderr)


def components():
    return sorted(path.parent.name for path in ROOT.glob('*/UPSTREAM.txt'))


def check():
    problems = []
    for component in components():
        fields = read_upstream(component)
        directory = ROOT / component / 'upstream'
        if not directory.is_dir():
            problems.append(f'{component}: upstream/ is missing')
            continue
        digest, count = tree_digest(directory)
        if digest != fields.get('tree'):
            problems.append(f'{component}: upstream/ differs from UPSTREAM.txt (re-import it; never edit it)')
        problems.extend(check_bazel_deps(component, fields))
        print(f'{component}: {count} files, version {fields.get("version")}'
              f'{"" if digest == fields.get("tree") else ", MODIFIED"}')
    for problem in problems:
        print(f'error: {problem}', file=sys.stderr)
    return 1 if problems else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('component', nargs='?', choices=components())
    parser.add_argument('--version', help='move the pin to this version first')
    parser.add_argument('--check', action='store_true', help='verify every upstream/ tree, offline')
    args = parser.parse_args()
    try:
        if args.check:
            return check()
        if not args.component:
            parser.error('name a component, or --check')
        import_component(args.component, args.version)
    except (UpstreamError, OSError, subprocess.CalledProcessError, tarfile.TarError) as error:
        print(f'import: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
