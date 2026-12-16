#!/bin/sh
# Every GitHub workflow and action under .github/ parses as YAML (check A). A workflow that does not
# parse fails at once on GitHub, with no job run and nothing in its log but "invalid workflow".
# With actionlint on PATH (or ACTIONLINT=FILE) the files are also linted; without it that part is
# said to be skipped. PyYAML is what reads them; without it the whole check says it skipped.
#
# Then what actionlint does not see, and GitHub refuses at startup with no job run: a job that calls a
# reusable workflow of this repository (uses: ./.github/workflows/X.yml) grants it at most its own
# permissions, and a called workflow's job may ask for no more; through every level of calls.
#
# And one GitHub runs and skips without a word: a job after one that runs past a skipped job
# (if: !cancelled()) needs a status function of its own, or it is skipped too, since its implicit
# success() looks at every job before it, not only at those it needs.
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
files=$(find "$here/.github" -type f \( -name '*.yml' -o -name '*.yaml' \) | LC_ALL=C sort)
if ! python3 -c 'import yaml' 2>/dev/null; then
    echo "workflows: skipped (python3 with PyYAML is not installed)"
    exit 0
fi
# shellcheck disable=SC2086 # paths hold no spaces
python3 - $files <<'PY'
import os, sys, yaml
failed = 0
docs = {}
for path in sys.argv[1:]:
    try:
        with open(path, encoding='utf-8') as f:
            docs[path] = yaml.safe_load(f)
    except yaml.YAMLError as error:
        failed = 1
        print(f'{path}: does not parse as YAML: {error}')
if failed:
    sys.exit(failed)

# Permissions: None when a file leaves them to its caller or the repository's default, else a
# map of scope to level (absent scopes are none, as GitHub has it once any is given).
LEVEL = {'none': 0, 'read': 1, 'write': 2}
SCOPES = ('actions', 'attestations', 'checks', 'contents', 'deployments', 'discussions', 'id-token',
          'issues', 'models', 'packages', 'pages', 'pull-requests', 'repository-projects',
          'security-events', 'statuses')

def permissions(value):
    if value is None:
        return None
    if value in ('read-all', 'write-all'):
        return {scope: LEVEL[value[:-4]] for scope in SCOPES}
    return {scope: LEVEL[level] for scope, level in (value or {}).items()}

def exceeds(asked, granted):
    return sorted(scope for scope, level in asked.items() if level > granted.get(scope, 0))

workflows = os.path.dirname(sys.argv[1]) if sys.argv[1:] else ''
def check(path, granted, chain):
    global failed
    doc = docs.get(path) or {}
    top = permissions(doc.get('permissions'))
    for name, job in (doc.get('jobs') or {}).items():
        own = permissions(job.get('permissions'))
        asked = own if own is not None else top
        effective = granted if asked is None else asked
        if granted is not None and asked is not None:
            for scope in exceeds(asked, granted):
                failed = 1
                print(f"{' -> '.join(chain)}: job {name} asks for {scope}: "
                      f"{['none', 'read', 'write'][asked[scope]]}, more than its caller grants "
                      f"(GitHub fails such a run at startup)")
        uses = job.get('uses') or ''
        if uses.startswith('./.github/workflows/'):
            callee = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(path))), uses[2:])
            if callee not in docs:
                failed = 1
                print(f'{path}: job {name} calls {uses}, which is not there')
            elif len(chain) < 10:
                check(callee, effective, chain + [f'{os.path.basename(path)}:{name}', os.path.basename(callee)])

for path, doc in docs.items():
    if '/workflows/' in path and 'workflow_call' not in ((doc or {}).get(True) or (doc or {}).get('on') or {}):
        check(path, None, [os.path.basename(path)])

# A job whose if has no status function (always(), cancelled(), failure(), success()) is run only
# when every job before it succeeded, not only those it names in needs: GitHub's implicit success()
# looks at them all. A job before it that runs past a skipped job of its own (its if says
# !cancelled() or always()) does not shield the jobs after it, which are then skipped as well, with
# no word in any log. So once one job of a chain tolerates a skipped job, the rest must say so too.
STATUS = ('always()', 'cancelled()', 'failure()', 'success()')
for path, doc in docs.items():
    if '/workflows/' not in path:
        continue
    jobs = (doc or {}).get('jobs') or {}
    def needs(name):
        value = (jobs.get(name) or {}).get('needs') or []
        return [value] if isinstance(value, str) else value
    def ancestors(name, seen=None):
        seen = set() if seen is None else seen
        for parent in needs(name):
            if parent not in seen:
                seen.add(parent)
                ancestors(parent, seen)
        return seen
    def tolerant(name):
        return any(word in str((jobs.get(name) or {}).get('if', '')) for word in ('always()', 'cancelled()'))
    for name, job in jobs.items():
        if any(word in str(job.get('if', '')) for word in STATUS):
            continue
        shielding = sorted(a for a in ancestors(name) if tolerant(a))
        if shielding:
            failed = 1
            print(f'{os.path.basename(path)}: job {name} comes after {", ".join(shielding)}, which runs past '
                  f'a skipped job, but its own if has no status function: GitHub skips it whenever that '
                  f'job was skipped (say !cancelled() and the results it needs)')
sys.exit(failed)
PY
lint=${ACTIONLINT:-$(command -v actionlint || true)}
if [ -z "$lint" ]; then
    echo "workflows: parse; actionlint skipped (not installed)"
    exit 0
fi
# shellcheck disable=SC2086
"$lint" $(printf '%s\n' $files | grep '/workflows/')
echo "workflows: parse, and actionlint passes"
