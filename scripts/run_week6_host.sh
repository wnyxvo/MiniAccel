#!/usr/bin/env bash
# Run one host configuration per invocation. No guest-only tests are selected.
set -euo pipefail
[[ $# == 1 ]] || exit 2
type=Debug
san=
case $1 in
  debug) ;;
  release) type=Release ;;
  asan) san=address-undefined ;;
  tsan) san=thread ;;
  *) exit 2 ;;
esac
build=build/w6-$1
sha=$(git rev-parse HEAD)
parent=results/$(date -u +%F)/$sha/${STAGE:-final}/$1
mkdir -p "$parent"
out=$(mktemp -d "$PWD/$parent/host.XXXXXXXX")
echo "archive=$out"
git status --short --branch >"$out/status"
git diff HEAD >"$out/local.diff"
python3 - "$sha" "$out" "$type" "$san" <<'PY'
import json, platform, subprocess, sys
sha, out, config, sanitizer = sys.argv[1:]
def capture(*cmd):
    return subprocess.check_output(cmd, text=True).strip()
env = dict(sha=sha, status=capture('git','status','-sb'), os=platform.platform(),
           cpu=capture('lscpu'), cmake=capture('cmake','--version'),
           compiler=capture('c++','--version'), build=config, sanitizer=sanitizer,
           vm=False, backend='CPU simulator and controlled test doubles')
with open(out + '/environment.json','w') as f:
    json.dump(env,f,indent=2)
PY
run() {
  local log=$1 rc=0
  shift
  "$@" >"$out/$log.log" 2>&1 || rc=$?
  printf '%s\t%d\t%s\n' "$log" "$rc" "$*" >> "$out/commands.tsv"
  tail -n 8 "$out/$log.log"
  return "$rc"
}
run configure cmake -S . -B "$build" -DCMAKE_BUILD_TYPE="$type" \
  -DMINIACCEL_VM_TESTS=OFF -DMINIACCEL_SCAN_STATS=OFF -DMINIACCEL_SANITIZER="$san"
run build cmake --build "$build" -j4
cp "$build/compile_commands.json" "$out"
ct=(ctest --test-dir "$build" --no-tests=error --output-on-failure)
run list "${ct[@]}" -N
if [[ $type == Debug ]]; then
  for name in early reverse pressure reap; do
    grep -q ": routing_$name$" "$out/list.log"
  done
fi
suite_rc=0
run suite "${ct[@]}" --output-junit "$out/all.xml" || suite_rc=$?
if ((suite_rc)); then
  if [[ $1 != tsan ]] || ! grep -Eq 'unexpected memory mapping|incompatible memory layout' "$out/suite.log"; then
    exit "$suite_rc"
  fi
  run retry setarch "$(uname -m)" -R "${ct[@]}" --output-junit "$out/retry.xml"
fi
python3 - "$out" <<'PY'
from pathlib import Path
import sys, xml.etree.ElementTree as ET
root = Path(sys.argv[1])
source = root / ('retry.xml' if (root/'retry.xml').exists() else 'all.xml')
tests = list(ET.parse(source).getroot().iter('testcase'))
for unit in (True, False):
    name = 'unit' if unit else 'integration'
    suite = ET.Element('testsuite',name=name)
    for test in tests:
        if (test.get('name') in ('status','bounded_queue','thread_pool','task_state')) == unit:
            suite.append(test)
    if not len(suite):
        raise RuntimeError('empty suite')
    suite.set('tests',str(len(suite)))
    for key in ['failure','skipped','error']:
        suite.set(key if key=='skipped' else key+'s', str(len(suite.findall('testcase/'+key))))
    ET.ElementTree(suite).write(root/(name+'-tests.xml'),encoding='utf-8')
PY
if [[ $1 == debug ]]; then
  run repeat "${ct[@]}" -R '^routing_' --repeat until-fail:50
  run example "$build/runtime_vector_add"
fi
