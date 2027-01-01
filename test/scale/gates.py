#!/usr/bin/env python3
"""Checks with the simulator that the cluster grows, survives faults, and does useful work when it gets too much.

Takes about two minutes, prints each measured value beside its limit, and ends with 1 if one is missed:

    make scale-gates
    test/scale/gates.py build/Release/bin/tribe_sim --seeds 5 --json result.json

The simulator counts datagrams, not what each one costs a processor. So this does not replace real computers, see
"Testing on several computers" in docs/scaling-to-1m.md.
"""
import argparse
import concurrent.futures
import json
import os
import re
import subprocess
import sys

BOOTSTRAPS = 4
REST = 2  # Messages that a node sends each second when nothing happens: a probe, and an answer
WINDOW = 30  # Seconds in which nodes start, and after which joins are counted
LOADS = (0.5, 1, 2, 4, 8)  # Joins that are asked for, as a multiple of what the entry points could answer
# Datagrams that a node handles each second, and how many can wait. Keep the wait below seedRetryMs (2 s): with 3 s, all
# that is answered was asked again already, and less than half as many nodes join.
NODES = ((40, 30), (10, 8))
COLUMNS = ('time', 'up', 'joined', 'largest', 'peers', 'dead', 'one_sided', 'messages', 'bytes', 'joins', 'lost',
           'dropped', 'old', 'busiest', 'deaths', 'false', 'p50', 'p99')


def parse(text):
    """One report for each simulated time, by that time in seconds."""
    lines = text.splitlines()
    header = next((line.split() for line in lines if line.split()[:1] == ['time']), None)
    if header is None or len(header) != len(COLUMNS):
        raise RuntimeError(f'The simulator has other columns than expected: {header}')
    rows = [line.split() for line in lines if re.match(r'\s+\d+\s', line)]
    return {int(row[0]): dict(zip(COLUMNS, map(float, row))) for row in rows}


def scenarios():
    """Name -> options of the simulator."""
    runs = {f'grow-{nodes}': f'--nodes {nodes} --seconds 40 --every 20' for nodes in (1000, 10000, 100000)}
    for rate, queue in NODES:
        capacity = BOOTSTRAPS * rate
        for load in LOADS:
            runs[f'load-{rate}-{load}'] = (f'--nodes {round(capacity * load * WINDOW)} --join-seconds {WINDOW}'
                                           f' --seconds {WINDOW} --every {WINDOW}'
                                           f' --receive-rate {rate} --receive-queue {queue}')
    fault = '--nodes 10000 --every 30 --seconds'
    runs['recover'] = f'{fault} 90 --join-seconds {WINDOW} --receive-rate 40 --receive-queue 30'
    runs['loss'] = f'{fault} 90 --loss 0.05'
    runs['deaths'] = f'{fault} 90 --kill 0.1'
    runs['partition'] = f'{fault} 120 --partition 0.3'
    runs['churn'] = f'{fault} 90 --churn 0.0002 --delay-ms 50'
    # Two clocks differ by 14 s at most then, just below maxClockSkewMs.
    runs['clocks'] = f'{fault} 90 --churn 0.001 --clock-error-ms 7000'
    # Without the rules against it, 9,000 healthy peers are declared dead here.
    runs['replay'] = f'{fault} 90 --kill 0.1 --replay 0.5 --replay-seconds 60'
    # 40% of the nodes run on one computer that is slow for 10 s. Afterwards it handles twice what they need at rest, or less.
    storm = ('--nodes 10000 --every 20 --seconds 100 --shared 0.4 --slow-at 40 --slow-seconds 10 --slow-rate 3'
             ' --shared-wait-ms 500 --shared-rate')
    runs['storm'] = f'{storm} 8'
    runs['storm-tight'] = f'{storm} 5.5 --clock-error-ms 7000'
    return runs


def judge(results):
    """Yields (what, measured, limit, whether it is met) for the results of one seed."""
    for nodes in (1000, 10000, 100000):
        end = results[f'grow-{nodes}'][40]
        yield f'{nodes} nodes: share in one component', end['largest'] / end['up'], '= 1', end['largest'] == end['up']
        yield f'{nodes} nodes: healthy peers declared dead', end['false'], '= 0', end['false'] == 0
    cost = results['grow-100000'][40]['messages'] / results['grow-1000'][40]['messages']
    yield 'messages of a node, 100,000 nodes against 1,000', cost, '<= 1.1', cost <= 1.1

    for rate, _ in NODES:
        capacity = BOOTSTRAPS * rate
        done = [results[f'load-{rate}-{load}'][WINDOW]['joined'] / WINDOW for load in LOADS]
        # What matters is that more load never means less work. Nodes also need some of their capacity for probes, so
        # only the highest load is compared with what is possible.
        kept = min(after / before for before, after in zip(done, done[1:]))
        yield f'{rate} datagrams/s for a node: joins with twice the load, against before', kept, '>= 0.95', kept >= 0.95
        share = done[-1] / capacity
        yield (f'{rate} datagrams/s for a node: share of {capacity} joins/s done at {LOADS[-1]} times that', share, '>= 0.9',
               share >= 0.9)

    end = results['recover'][90]
    joined = end['joined'] / end['up']
    yield 'after twice the possible load: share joined', joined, '>= 0.999', joined >= 0.999
    end = results['loss'][90]
    yield '5% loss: share in one component', end['largest'] / end['up'], '= 1', end['largest'] == end['up']
    lost = sum(row['false'] for row in results['loss'].values())
    yield '5% loss: healthy peers declared dead', lost, '<= 1', lost <= 1
    left = results['deaths'][60]['dead']
    yield '10% die: % of links to them after 30 s', left, '<= 0.5', left <= 0.5
    wrong = sum(row['false'] for row in results['deaths'].values())
    yield '10% die: healthy peers declared dead', wrong, '= 0', wrong == 0
    end = results['partition'][120]
    yield '30% cut off for 30 s: share in one component', end['largest'] / end['up'], '= 1', end['largest'] == end['up']
    yield '30% cut off for 30 s: % of one-sided links', end['one_sided'], '<= 0.5', end['one_sided'] <= 0.5
    end = results['churn'][90]
    yield 'churn: 99% of deaths found within, s', end['p99'], '<= 20', end['p99'] <= 20
    wrong = sum(row['false'] for row in results['churn'].values())
    yield 'churn: healthy peers declared dead', wrong, '= 0', wrong == 0
    end = results['clocks'][90]
    joined = end['joined'] / end['up']
    yield 'churn and clocks 14 s apart: share joined', joined, '>= 0.995', joined >= 0.995
    wrong = sum(row['false'] for row in results['clocks'].values())
    yield 'churn and clocks 14 s apart: healthy peers declared dead', wrong, '= 0', wrong == 0
    wrong = sum(row['false'] for row in results['replay'].values())
    yield 'half of the messages sent again: healthy peers declared dead', wrong, '= 0', wrong == 0
    end = results['replay'][90]
    yield 'half of the messages sent again: % of links to the dead', end['dead'], '<= 0.1', end['dead'] <= 0.1
    yield 'half of the messages sent again: % of one-sided links', end['one_sided'], '<= 0.5', end['one_sided'] <= 0.5
    # Without rules for helpers, both go on for ever, with 200 to 1,100 false deaths.
    for name, what in (('storm', 'slow for 10 s'), ('storm-tight', 'slow for 10 s, and hardly fast enough later')):
        kept = results[name][100]['messages'] / REST
        yield f'{what}: messages 50 s later, against rest', kept, '<= 1.05', kept <= 1.05
        wrong = sum(row['false'] for row in results[name].values())
        yield f'{what}: healthy peers declared dead', wrong, '<= 100', wrong <= 100


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('simulator')
    parser.add_argument('--seeds', type=int, default=3, help='runs of each scenario (default: 3)')
    parser.add_argument('--json', help='file for all that was measured')
    parser.add_argument('--extra', default='', help='more options for each run, such as "--max-seeds 12"')
    arguments = parser.parse_args()

    threads = 3  # No effect on the results
    workers = max(1, (os.cpu_count() or 1) // threads)

    def run(job):
        name, seed, options = job
        command = [arguments.simulator, *options.split(), '--seed', str(seed), '--threads', str(threads),
                   *arguments.extra.split()]
        done = subprocess.run(command, capture_output=True, text=True, timeout=300)
        if done.returncode != 0:
            raise RuntimeError(f'{" ".join(command)} ended with {done.returncode}: {done.stderr.strip()[-500:]}')
        return name, seed, parse(done.stdout)

    jobs = [(name, seed, options) for name, options in scenarios().items() for seed in range(1, arguments.seeds + 1)]
    results = {}
    with concurrent.futures.ThreadPoolExecutor(workers) as pool:
        for name, seed, rows in pool.map(run, jobs):
            results.setdefault(seed, {})[name] = rows

    gates = {}
    for seed in results:
        for what, measured, limit, met in judge(results[seed]):
            gates.setdefault((what, limit), []).append((measured, met))
    failed = 0
    for (what, limit), runs in gates.items():
        values = [measured for measured, _ in runs]
        met = all(ok for _, ok in runs)
        failed += not met
        print(f'{"ok  " if met else "FAIL"} {what:<76} {min(values):8.3f} to {max(values):8.3f}   {limit}')
    if arguments.json:
        with open(arguments.json, 'w', encoding='utf-8') as out:
            json.dump({'scenarios': scenarios(), 'extra': arguments.extra, 'results': results}, out, indent=1)
    print(f'{len(gates) - failed} of {len(gates)} gates met, {arguments.seeds} seeds')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
