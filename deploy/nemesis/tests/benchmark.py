"""Live loopback comparison. Run with make benchmark."""
import concurrent.futures
import contextlib
import math
import os
import statistics
import time

from integration import Backend, proxy, request, status


def run(policy):
    os.environ['NEMESIS_BENCH_POLICY'] = policy
    with contextlib.ExitStack() as stack:
        backends = [stack.enter_context(contextlib.closing(Backend(delay=delay / 1000)))
                    for delay in (1, 2, 4, 8)]
        endpoints = [dict(host='127.0.0.1', port=b.port) for b in backends]
        log = []
        with proxy(None, upstreams=endpoints, policy=dict(warmup_ms=0, health_interval_ms=60000),
                   capture_log=log) as (port, _):
            def exchange(_):
                start = time.perf_counter_ns()
                status(request(port), 201)
                return (time.perf_counter_ns() - start) / 1e6

            with concurrent.futures.ThreadPoolExecutor(max_workers=16) as clients:
                list(clients.map(exchange, range(80)))
                initial = [len(b.requests) for b in backends]
                start = time.perf_counter()
                latency = sorted(clients.map(exchange, range(480)))
                throughput = len(latency) / (time.perf_counter() - start)
        choice_ns = int(next(line.split()[1] for line in log[0].splitlines()
                             if line.startswith('selection_ns ')))
        distribution = [len(b.requests) - n for b, n in zip(backends, initial)]
        return [throughput, choice_ns, *(latency[math.ceil(q * len(latency)) - 1]
                                         for q in (.50, .95, .99)), *distribution]


if __name__ == '__main__':
    results = {name: [] for name in ('rr', 'lc', 'p2c')}
    for order in (('rr', 'lc', 'p2c'), ('lc', 'p2c', 'rr'), ('p2c', 'rr', 'lc')):
        for name in order:
            results[name].append(run(name))
    print('Median across 3 runs | req/s | ns/choice | p50/p95/p99 ms | requests per backend (3 runs)')
    for name, rows in results.items():
        columns = list(zip(*rows))
        print(name, *(round(statistics.median(c), 2) for c in columns[:5]),
              [sum(c) for c in columns[5:]])
