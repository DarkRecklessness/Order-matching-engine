#!/usr/bin/env bash
set -euo pipefail

build_dir=${1:?Expected CMake build directory configured with BUILD_TESTING=OFF}
out_dir=${2:?Expected evidence directory}
mkdir -p "$out_dir"

{
    git rev-parse HEAD
    date -u +%FT%TZ
    cppcheck --version
    gitleaks version
} >"$out_dir/source-run-info.txt"

cppcheck --project="$build_dir/compile_commands.json" --relative-paths="$PWD" \
    --enable=warning,portability --xml --xml-version=2 --quiet 2>"$out_dir/sast.xml"

scratch=$(mktemp -d)
trap 'rm -rf -- "$scratch"' EXIT
mkdir "$scratch/snapshot"
git archive HEAD | tar -xf - -C "$scratch/snapshot"

scan_status=0
gitleaks git --log-opts='--full-history HEAD' --redact=100 --exit-code 23 \
    --report-format json --report-path "$scratch/history.json" . || scan_status=$?
[[ "$scan_status" == 0 || "$scan_status" == 23 ]]

scan_status=0
gitleaks dir --redact=100 --exit-code 23 --report-format json \
    --report-path "$scratch/snapshot.json" "$scratch/snapshot" || scan_status=$?
[[ "$scan_status" == 0 || "$scan_status" == 23 ]]

python3 - "$scratch" "$out_dir" <<'PY'
import json
from pathlib import Path
import sys

temporary = Path(sys.argv[1])
output = Path(sys.argv[2])
fields = ("RuleID", "File", "StartLine", "EndLine", "Commit")
for scope in ("history", "snapshot"):
    entries = json.loads((temporary / f"{scope}.json").read_text()) or []
    findings = [{field: entry.get(field) for field in fields} for entry in entries]
    if scope == "snapshot":
        for finding in findings:
            path = Path(finding["File"])
            if path.is_absolute():
                finding["File"] = str(path.relative_to(temporary / "snapshot"))
    (output / f"secrets-{scope}.json").write_text(json.dumps(findings, indent=2) + "\n")
PY
