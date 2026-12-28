"""Validate isolated ST-005 cycles before accepting the guest's PASS marker."""
import csv
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
lines = (root/'serial.log').read_text().splitlines()
fields = ('layer depth attempt valid streams calls accepted eagain other front local '
          'reads reap_calls reaped refill token retries backend driver elapsed_ms '
          'deadline_s closed continuous duplicates missing admitted terminal').split()


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


rows = []
with (root/'st005.csv').open('w') as out:
    writer = csv.DictWriter(out, fields)
    writer.writeheader()
    for line in lines:
        if not line.startswith('ST005,'):
            continue
        values = line.split(',')[1:]
        require(len(values) == len(fields), line)
        row = {k: (v if k in ('layer', 'token') else int(v))
               for k, v in zip(fields, values)}
        writer.writerow(row)
        rows.append(row)
summary = {}
used = 0
for layer in ('native', 'runtime'):
    for d, streams in [(1, 4), (4, 16), (16, 32)]:
        key = f'{layer}-{d}'
        group = [r for r in rows if (r['layer'], r['depth']) == (layer, d)]
        good = [r for r in group if r['valid']]
        used += len(group)
        require(len(good) == 3 and len(group) <= 5 and group[-1]['valid'], key)
        for attempt, r in enumerate(group, 1):
            n = r['accepted']
            require(r['attempt'] == attempt and r['valid'] in (0, 1)
                    and r['closed'] == r['continuous'] == 1
                    and 0 <= r['elapsed_ms'] < 60000 and r['deadline_s'] == 60
                    and not any(r[k] for k in ('other', 'front', 'local', 'duplicates', 'missing'))
                    and r['calls'] == n + r['eagain']
                    and n == r['reads'] == r['reaped'] <= r['reap_calls'], r)
            if not r['valid']:
                continue
            if layer == 'native':
                require(not r['streams'] and n == 2*d and r['refill'] == d
                        and r['eagain'] == 2, r)
            else:
                token = list(map(int, r['token'].split(':')))
                require(r['streams'] == streams and n == r['admitted'] == r['terminal'] == streams+1 and r['refill'] == 1
                        and r['eagain'] >= r['retries'] > 0 and len(token) == 3
                        and 1 < token[2] <= streams and 1 <= r['backend'] <= streams
                        and 1 <= r['driver'] <= streams, r)
        summary[key] = dict(attempts=len(group), valid=len(good), sample=good[0],
                            totals={k: sum(r[k] for r in good) for k in fields[5:15]+fields[-2:]})
require(len(rows) == used, 'unexpected cycle')
for marker in ('WEEK6 st005 PASS', 'PASS unload and registration cleanup'):
    require(lines.count(marker) == 1, marker)
for marker in ('mini_accel: active=0 canceled=0', 'mini_accel: buffers=0 maps=0 bytes=0',
               'mini_accel: unloaded, live_contexts=0'):
    require(any(line.endswith(marker) for line in lines), marker)
(root/'st005-summary.json').write_text(json.dumps(summary, indent=2)+'\n')
