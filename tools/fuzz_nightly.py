#!/usr/bin/env python3
"""Fuzzes the AOT compiler and the JIT for a while, with new seeds each day (see fuzz.yml).

  fuzz_nightly.py BUILD_DIR [--minutes 30] [--seed N] [--out fuzz-report]

BUILD_DIR is a build of tools/c20-spike. No game is needed. A difference, a crash or a run that does
not end is a failure: OUT then holds the seeds, the programs and the commands that show them again."""
import argparse, datetime, os, pathlib, subprocess, sys, time

EXE = '.exe' if os.name == 'nt' else ''
JIT = 'jit-fuzz.dll' if os.name == 'nt' else 'libjit-fuzz.dylib' if sys.platform == 'darwin' else 'libjit-fuzz.so'
# The code generation of today (0) against the one before each optimization (see jit_fuzz.py)
JIT_BEFORE = 1 | 8 | 16 | 64 | 256 | 512 | 1024 | 2048 | 8192 | 32768


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('build', type=pathlib.Path)
    parser.add_argument('--minutes', type=float, default=30)
    parser.add_argument('--seed', type=int, default=int(datetime.date.today().strftime('%Y%m%d')) * 100)
    parser.add_argument('--out', type=pathlib.Path, default=pathlib.Path('fuzz-report'))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    spike = str((args.build / f'c20-spike{EXE}').resolve())
    jit = [sys.executable, str(pathlib.Path(__file__).with_name('jit_fuzz.py')), str((args.build / JIT).resolve())]

    def aot(*options):
        def command(name, seed, seconds):
            return [spike, '-', '--fuzz-massive', '0', '--fuzz-seconds', str(int(seconds)), '--seed', str(seed),
                    '--out-repro', str(args.out / name), *options]
        return command

    def jit_run(mode, count, *options):
        return lambda name, seed, seconds: [*jit, mode, str(seed), str(count), *options, str(args.out / f'{name}.report.txt')]

    # name, share of the time, command, whether one run lasts as long as asked
    jobs = [
        ('aot', 6, aot(), True),
        ('aot-faults', 6, aot('--fault-pages', '--test-unmapped'), True),
        ('aot-recomp', 2, aot('--recomp'), True),
        ('jit', 3, jit_run('run', 2000, '0', str(JIT_BEFORE), '0'), False),
        ('jit-stress', 2, jit_run('stress', 50, '4', '0', '20'), False),
    ]
    if os.name == 'nt':
        jobs.append(('jit-fastmem', 3, jit_run('run', 2000, '0', str(JIT_BEFORE | 4096), '2'), False))
    shares = sum(job[1] for job in jobs)

    failures = []
    lines = ['| Run | Seeds | Result |', '|---|---|---|']
    for name, share, command, timed in jobs:
        seconds = args.minutes * 60 * share / shares
        end = time.monotonic() + seconds
        seed = first = args.seed
        result = 'ok'
        while seed == first or time.monotonic() < end:
            line = command(name, seed, seconds)
            log = args.out / f'{name}.log'
            with open(log, 'w') as f:
                try:
                    code = subprocess.run(line, stdout=f, stderr=subprocess.STDOUT, timeout=(seconds if timed else 0) + 600).returncode
                    result = 'ok' if code == 0 else f'failed (exit code {code})'
                except subprocess.TimeoutExpired:
                    result = 'did not end'
            if result != 'ok':
                kept = args.out / f'{name}-seed{seed}.log'
                log.replace(kept)
                failures.append(f'{name}, seed {seed}: {result}\n    {subprocess.list2cmdline(line)}')
                break
            if timed:
                break
            seed += 1
        lines.append(f'| {name} | {first} to {seed} | {result} |')
        print(lines[-1], flush=True)
    if failures:
        (args.out / 'failures.txt').write_text('\n'.join(failures) + '\n')
        lines += ['', 'Failures, with the command of each:', '', '```', *failures, '```']
    if summary := os.environ.get('GITHUB_STEP_SUMMARY'):
        with open(summary, 'a') as f:
            f.write('\n'.join(lines) + '\n')
    print('\n'.join(failures))
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
