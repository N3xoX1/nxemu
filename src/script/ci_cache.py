#!/usr/bin/env python3
"""Compiler cache helpers for the CI workflows.

decide: write save=true|false to $GITHUB_OUTPUT. Only master writes shared
        compiler snapshots, and only when the primary key was not already an
        exact hit and either nothing matched or the build missed the restored
        snapshot often enough for pull requests to feel it. Pull requests never
        save compiler snapshots, preventing open PRs from overflowing the 10 GB
        repository cache quota on toolchain bumps.
        A master build that adds many ThinLTO entries refreshes the snapshot
        too, even when ccache missed little (link option changes).
stamp:  set the access and modification times of every file in a directory to
        one time before the build. ThinLTO cache hits only read their entry:
        with both times equal, the read moves the access time even under
        relatime, so trim can tell the entries this build used.
trim:   keep a directory under a byte budget, dropping the least recently used
        files first. With --min-used, files neither read nor written since then
        go too, unless no stamped entry shows a newer access time (noatime
        mounts): then only the budget applies, so used entries are never lost.
"""
import argparse
import os
import subprocess
import sys
import time


def ccache_misses():
    output = subprocess.run(['ccache', '--print-stats'], check=True,
                            capture_output=True, text=True).stdout
    stats = {}
    for line in output.splitlines():
        name, _, value = line.partition('\t')
        if value.strip().isdigit():
            stats[name] = int(value)
    for name in ('cache_miss', 'preprocessed_cache_miss'):
        if name in stats:
            return stats[name]
    raise RuntimeError('ccache --print-stats reported no miss counter')


def thinlto_new_entries(directory, since):
    count = 0
    for root, _, files in os.walk(directory):
        for name in files:
            try:
                if os.stat(os.path.join(root, name)).st_mtime >= since:
                    count += 1
            except OSError:
                continue
    return count


def decide(args):
    is_master = args.master == 'true'
    is_exact_hit = args.cache_hit == 'true'
    if not is_master:
        save, reason = False, 'only master writes shared compiler snapshots'
    elif is_exact_hit:
        save, reason = False, f'exact snapshot {args.matched_key} already exists'
    elif not args.matched_key:
        save, reason = True, 'no snapshot was restored on master'
    else:
        try:
            misses = ccache_misses()
        except (OSError, RuntimeError, ValueError, KeyError, subprocess.CalledProcessError) as error:
            # Never fail a master build over statistics: refresh the snapshot instead.
            print(f'::warning::Could not read ccache statistics: {error}')
            misses = args.threshold
        save = misses >= args.threshold
        reason = f'{misses} misses against {args.matched_key} (threshold {args.threshold})'
        if not save and args.thinlto_dir and args.since is not None and os.path.isdir(args.thinlto_dir):
            created = thinlto_new_entries(args.thinlto_dir, args.since)
            save = created >= args.threshold
            reason += f', {created} new ThinLTO entries'
    print(f'{"Saving" if save else "Keeping"} the compiler cache snapshot: {reason}')
    with open(os.environ['GITHUB_OUTPUT'], 'a', encoding='utf-8') as stream:
        stream.write(f'save={"true" if save else "false"}\n')


def stamp(args):
    if not os.path.isdir(args.directory):
        return
    count = 0
    for root, _, files in os.walk(args.directory):
        for name in files:
            try:
                os.utime(os.path.join(root, name), (args.time, args.time))
                count += 1
            except OSError:
                continue
    print(f'{args.directory}: stamped {count} files')


def trim(args):
    if not os.path.isdir(args.directory):
        return
    entries = []
    accessed = 0
    for root, _, files in os.walk(args.directory):
        for name in files:
            path = os.path.join(root, name)
            try:
                status = os.stat(path)
            except OSError:
                continue
            used = max(status.st_atime, status.st_mtime)
            if args.min_used is not None and status.st_mtime < args.min_used <= status.st_atime:
                accessed += 1
            entries.append((used, status.st_size, path))
    entries.sort(reverse=True)
    oldest = time.time() - args.max_age_days * 86400
    if args.min_used is not None:
        if accessed:
            oldest = max(oldest, args.min_used)
        else:
            print(f'{args.directory}: no restored entry shows a read, keeping by size only')
    kept = removed = removed_bytes = 0
    for used, size, path in entries:
        if used >= oldest and kept + size <= args.max_bytes:
            kept += size
            continue
        try:
            os.remove(path)
        except OSError:
            continue
        removed += 1
        removed_bytes += size
    print(f'{args.directory}: kept {kept >> 20} MiB, removed {removed} files '
          f'({removed_bytes >> 20} MiB), {accessed} restored entries reused')


def main():
    parser = argparse.ArgumentParser()
    commands = parser.add_subparsers(dest='command', required=True)
    decide_parser = commands.add_parser('decide')
    decide_parser.add_argument('--tool', choices=('ccache',), default='ccache')
    decide_parser.add_argument('--matched-key', default='')
    decide_parser.add_argument('--cache-hit', choices=('true', 'false', ''), default='')
    decide_parser.add_argument('--threshold', type=int, default=30)
    decide_parser.add_argument('--master', choices=('true', 'false'), required=True)
    decide_parser.add_argument('--thinlto-dir', default='')
    decide_parser.add_argument('--since', type=float, default=None)
    stamp_parser = commands.add_parser('stamp')
    stamp_parser.add_argument('directory')
    stamp_parser.add_argument('--time', type=float, required=True)
    trim_parser = commands.add_parser('trim')
    trim_parser.add_argument('directory')
    trim_parser.add_argument('--max-bytes', type=int, required=True)
    trim_parser.add_argument('--max-age-days', type=float, default=7)
    trim_parser.add_argument('--min-used', type=float, default=None)
    args = parser.parse_args()
    {'decide': decide, 'stamp': stamp, 'trim': trim}[args.command](args)


if __name__ == '__main__':
    sys.exit(main())
