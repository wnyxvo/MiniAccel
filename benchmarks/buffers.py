import csv
import json
import statistics
import sys
from collections import defaultdict
from pathlib import Path
from summary import distribution

root = Path(sys.argv[1])
runs = defaultdict(list)
with (root / 'buffer-raw.csv').open() as f:
    for row in csv.DictReader(f):
        enter, allocated, released = (int(row[k + '_ns']) for k in
                                      ('enter', 'allocated', 'released'))
        if not (0 < enter <= allocated <= released and row['bytes'] == '4096'):
            raise ValueError('INVALID sample')
        runs[row['run_id']].append((allocated - enter, released - allocated))
if len(runs) != 5 or any(len(samples) != 1000 for samples in runs.values()):
    raise ValueError('INVALID sample count')
report = {}
for i, label in enumerate(('allocate_ns', 'release_ns')):
    stats = [distribution([sample[i] for sample in rows]) for rows in runs.values()]
    means = [s['mean'] for s in stats]
    report[label] = dict(mean=statistics.mean(means),
                         sd=statistics.stdev(means), runs=stats)
(root / 'buffer-summary.json').write_text(json.dumps(report, indent=2)+'\n')
