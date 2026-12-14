#!/bin/sh
# Every GitHub workflow and action under .github/ parses as YAML (check A). A workflow that does not
# parse fails at once on GitHub, with no job run and nothing in its log but "invalid workflow".
# With actionlint on PATH (or ACTIONLINT=FILE) the files are also linted; without it that part is
# said to be skipped. PyYAML is what reads them; without it the whole check says it skipped.
set -eu
here=$(cd "$(dirname "$0")/../.." && pwd)
files=$(find "$here/.github" -type f \( -name '*.yml' -o -name '*.yaml' \) | LC_ALL=C sort)
if ! python3 -c 'import yaml' 2>/dev/null; then
    echo "workflows: skipped (python3 with PyYAML is not installed)"
    exit 0
fi
# shellcheck disable=SC2086 # paths hold no spaces
python3 - $files <<'PY'
import sys, yaml
failed = 0
for path in sys.argv[1:]:
    try:
        with open(path, encoding='utf-8') as f:
            yaml.safe_load(f)
    except yaml.YAMLError as error:
        failed = 1
        print(f'{path}: does not parse as YAML: {error}')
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
