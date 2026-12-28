"""Evaluate the pre-registered throughput gates after summary.py validation."""
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
checks, groups = {}, {}
for group in '1-1 4-1 8-1 16-1 32-1 64-1 32-4 1-1-1 1-1-16'.split():
    n = 10 if group == '64-1' else 5
    a, c = [json.loads((root/group/v/'benchmark-summary.json').read_text())
            for v in 'AB']
    streams, producers, *window = group.split('-')
    config = dict(stream_count=streams, producer_count=producers,
                  max_pending=(window or ['256'])[0], max_inflight='16',
                  warmup='200', iterations='10000', context_count='1', backend='cpu')
    if a['config'] != c['config'] or not config.items() <= a['config'].items():
        raise ValueError(group)
    for data in (a, c):
        runs = data['runs']
        runs.sort(key=lambda r: int(r['run'].split('/')[0]))
        if len(runs) != n or any(int(r['run'].split('/')[0]) != i or
                r['samples'] != 10000 or r['failed'] or r['canceled']
                for i, r in enumerate(runs, 1)):
            raise ValueError(group)
    wins = sum(y['throughput'] > x['throughput']
               for x, y in zip(a['runs'], c['runs']))
    delta = {k: c['aggregate'][k]['mean']/a['aggregate'][k]['mean'] - 1
             for k in ('throughput', 'e2e_p99_ns', 'cpu_ns_per_task')}
    groups[group] = dict(A3=a, C=c, wins=wins, delta=delta)
    if n == 10:
        checks.update(throughput=delta['throughput'] >= .03, wins=wins >= 8,
                      p99=delta['e2e_p99_ns'] <= .05, cpu=delta['cpu_ns_per_task'] <= .05)
    if group in ('1-1', '32-1', '32-4'):
        checks[group+' rate'] = delta['throughput'] >= -.05
        checks[group+' p99'] = delta['e2e_p99_ns'] <= .10
print(checks)
(root/'decision.json').write_text(json.dumps(dict(groups=groups, checks=checks,
    performance_pass=all(checks.values())), indent=2)+'\n')
