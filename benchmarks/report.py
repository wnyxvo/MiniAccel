"""Produce paired aggregate rows from compare.sh runs."""
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
print('|流/生产者|A task/s|B task/s|吞吐变化|A P99 ms|B P99 ms|P99 降幅|'
      'A 收尾 µs|B 收尾 µs|A CPU µs/任务|B CPU µs/任务|吞吐胜轮|')
print('|' + '---|' * 12)
for group in ('1-1','4-1','8-1','16-1','32-1','64-1','32-4'):
    pair = [json.loads((root / group / variant / 'benchmark-summary.json').read_text())
            for variant in ('A', 'B')]
    if pair[0]['config'] != pair[1]['config']:
        raise ValueError('different configurations')
    rows = [group.replace('-', '/')]
    for key, scale in [('throughput', 1), ('e2e_p99_ns', 1e6),
                       ('finish_mean_ns', 1e3), ('cpu_ns_per_task', 1e3)]:
        a, b = [v['aggregate'][key] for v in pair]
        for result in (a, b):
            rows.append(f"{result['mean']/scale:.2f} ± {result['sd']/scale:.2f}")
        if key in ('throughput', 'e2e_p99_ns'):
            pct = (b['mean'] - a['mean']) / a['mean'] * 100
            rows.append(f"{pct if scale == 1 else -pct:+.2f}%")
    trials = [v['runs'] for v in pair]
    if len(trials[0]) != len(trials[1]) or any(a['run'] != b['run']
            for a, b in zip(*trials)):
        raise ValueError('unpaired runs')
    wins = sum(b['throughput'] > a['throughput'] for a, b in zip(*trials))
    print('|' + '|'.join(rows + [f'{wins}/{len(trials[0])}']) + '|')
