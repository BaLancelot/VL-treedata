#!/usr/bin/env python3
"""Run verified benchmark cases serially and retain raw samples + provenance."""
import argparse
import hashlib
import json
import platform
import statistics
import subprocess
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument('--executable', type=Path, required=True)
parser.add_argument('--output', type=Path, required=True, help='New directory (must not exist)')
parser.add_argument('--repeats', type=int, default=3)
args = parser.parse_args()
if not 1 <= args.repeats <= 100:
    parser.error('--repeats must be 1..100')
executable = args.executable.resolve(strict=True)
root = Path(__file__).resolve().parent.parent
args.output.mkdir(parents=True, exist_ok=False)
source_hash = hashlib.sha256()
for path in sorted([*root.glob('src/**/*.cc'), *root.glob('src/**/*.h'),
                    root / 'CMakeLists.txt', root / 'benchmarks/database_bench.cc']):
    source_hash.update(str(path.relative_to(root)).encode())
    source_hash.update(path.read_bytes())
manifest = {
    'platform': platform.platform(), 'machine': platform.machine(),
    'executable': str(executable), 'source_sha256': source_hash.hexdigest(),
    'git_head': subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=root, text=True).strip(),
    'git_status': subprocess.check_output(['git', 'status', '--short'], cwd=root, text=True),
    'repeats': args.repeats, 'seed': 42,
    'note': 'Serial local runs; OS cache not cleared; no fsync or crash-durability claim.',
    'commands': [], 'complete': False,
}
rows = []
manifest_path = args.output / 'manifest.json'
manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
with (args.output / 'samples.jsonl').open('x') as output, (args.output / 'run.log').open('x') as log:
    for count in (10000, 100000):
        for pool in (16, 256):
            for order in ('sequential', 'shuffled'):
                command = [str(executable), '--records', str(count), '--pool', str(pool),
                           '--order', order, '--seed', '42', '--repeats', str(args.repeats)]
                manifest['commands'].append(command)
                manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
                print(f'Running records={count} pool={pool} order={order}', flush=True)
                completed = subprocess.run(command, capture_output=True, text=True, check=False)
                log.write(' '.join(command) + '\n' + completed.stderr)
                log.flush()
                if completed.returncode:
                    raise RuntimeError(f'Benchmark failed ({completed.returncode}); see run.log')
                samples = [json.loads(line) for line in completed.stdout.splitlines()]
                if len(samples) != 8 * args.repeats or not all(row['verified'] and row['build'] == 'Release' for row in samples):
                    raise RuntimeError('Expected eight verified Release phases per repeat')
                rows.extend(samples)
                output.write(completed.stdout)
                output.flush()
manifest['complete'] = True
manifest_path.write_text(json.dumps(manifest, indent=2) + '\n')
lines = ['# Local benchmark baseline', '',
         f"Host: {manifest['platform']} ({manifest['machine']}). Seed 42; {args.repeats} runs per case.",
         'Numbers below are medians across runs. Raw per-run percentiles and counters are in samples.jsonl.', '',
         '| Records | Frames | Order | Insert ops/s | Keyed reads/s | Update ops/s | Delete ops/s | Scan calls/s | Insert checkpoint ms | File bytes after insert |',
         '| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |']
for count in (10000, 100000):
    for pool in (16, 256):
        for order in ('sequential', 'shuffled'):
            group = [r for r in rows if r['records'] == count and r['pool_frames'] == pool and r['order'] == order]
            def median(phase, field):
                return statistics.median(r[field] for r in group if r['phase'] == phase)
            phases = ['insert_record_and_index', 'lookup_and_read_record', 'update_record_by_id',
                      'delete_index_and_record', 'scan_up_to_64_entries']
            rates = ' | '.join(f'{median(p, "ops_per_second"):,.0f}' for p in phases)
            lines.append(f'| {count:,} | {pool} | {order} | {rates} | '
                         f'{median("checkpoint_insert", "seconds") * 1000:.3f} | '
                         f'{median("checkpoint_insert", "file_bytes"):,.0f} |')
lines += ['', 'These are instrumented single-threaded prototype measurements, not durable transaction rates.',
          'Each phase starts with an empty application cache; the OS cache is uncontrolled and often warm.',
          'Verification, payload generation, percentile sorting, and reopening are outside measured intervals.',
          'Operation timing includes API result storage, clock calls, and instrumentation overhead.',
          'Scans return up to 64 entries per call; their rates are not individual-record throughput.',
          'Checkpoint is measured separately and flushes streams, not fsync. No cross-engine comparison is implied.',
          'Record pages remain allocated after deletion, so file size does not measure live payload alone.', '']
(args.output / 'README.md').write_text('\n'.join(lines))
print(f'Wrote {len(rows)} verified samples to {args.output}', flush=True)
