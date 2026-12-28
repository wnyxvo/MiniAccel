"""Validate raw per-task samples before reducing independent runs."""
import csv
import json
import math
import statistics as st
import sys
from collections import defaultdict
from pathlib import Path


def distribution(values):
    xs = sorted(values)
    return dict(mean=st.mean(xs), median=st.median(xs),
                p95=xs[math.ceil(.95 * len(xs)) - 1],
                p99=xs[math.ceil(.99 * len(xs)) - 1],
                min=xs[0], max=xs[-1])


def reduce_run(rows):
    first = rows[0]
    n = len(rows)
    if n != int(first['iterations']) or n < (100 if first['delay_ms'] == '100' else 1000):
        raise ValueError('missing samples')
    cpu = first['backend'] == 'cpu'
    tokens = set()
    durations = defaultdict(list)
    start, stop = 2**64, 0
    for row in rows:
        if (row['terminal_state'] != 'Completed' or row['error_code'] != '0'
                or row['task_token'] in tokens):
            raise ValueError('failed, canceled or duplicate')
        tokens.add(row['task_token'])
        a, r, s, b, t, e, u, v = (int(row[k + '_ns']) for k in
            ('accepted', 'ready', 'backend_submit', 'backend_complete',
             'terminal', 'enter', 'return', 'received'))
        if not (0 < e <= a <= u and a <= r <= s <= v <= t and b > 0
                and (not cpu or s <= b <= v)):
            raise ValueError('inconsistent clocks')
        start, stop = min(start, a), max(stop, t)
        durations['submit'].append(u - e)
        durations['dependency'].append(r - a)
        durations['dispatch'].append(s - r)
        durations['backend' if cpu else 'to_receive'].append((b if cpu else v) - s)
        durations['finish' if cpu else 'after_receive'].append(t - (b if cpu else v))
        durations['e2e'].append(t - a)
    return dict(samples=n, throughput=n * 1e9 / (stop - start),
                cpu_ns_per_task=int(first['run_cpu_ns']) / n,
                queue_full=int(first['run_queue_full']), failed=0, canceled=0,
                latency_ns={k: distribution(v) for k, v in durations.items()})


def summarize(root):
    runs = []
    config = None
    for path in sorted(root.rglob('benchmark-raw.csv')):
        groups = defaultdict(list)
        with path.open() as f:
            for row in csv.DictReader(f):
                key = {k: row[k] for k in ('backend', 'opcode', 'context_count',
                    'stream_count', 'producer_count', 'queue_capacity',
                    'worker_count', 'max_pending', 'max_inflight', 'warmup',
                    'iterations', 'bytes', 'delay_ms')}
                if config is not None and config != key:
                    raise ValueError('mixed configurations')
                config = key
                groups[row['run_id']].append(row)
        for rid, group in groups.items():
            runs.append(dict(run=str(path.relative_to(root)) + '#' + rid,
                             **reduce_run(group)))
    if len(runs) < 5:
        raise ValueError('insufficient independent runs')
    def stats(xs):
        return dict(mean=st.mean(xs), sd=st.stdev(xs))
    aggregate = {k: stats([r[k] for r in runs])
                 for k in ('throughput', 'cpu_ns_per_task', 'queue_full')}
    for stage in runs[0]['latency_ns']:
        for metric in ('mean', 'p99'):
            aggregate[stage + '_' + metric + '_ns'] = stats(
                [r['latency_ns'][stage][metric] for r in runs])
    return dict(config=config, aggregate=aggregate, runs=runs)


if __name__ == '__main__':
    if sys.argv[1:] == ['--test']:
        x = distribution(range(1, 101))
        if (x['median'], x['p95'], x['p99']) != (50.5, 95, 99):
            raise ValueError(x)
    else:
        root = Path(sys.argv[1])
        output = root / 'benchmark-summary.json'
        try:
            report = summarize(root)
        except Exception as error:
            output.write_text(json.dumps(dict(INVALID=str(error))))
            raise
        output.write_text(json.dumps(report, indent=2) + '\n')
