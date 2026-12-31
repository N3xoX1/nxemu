#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 nxemu Project
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compares nxemu's Switch 2 shader translator with a real Ampere card, one operation at a time.

For every op of ops.py: compile it for sm_86 with NVIDIA's ptxas, run that machine code on the card through CUDA and
keep the outputs, then run the same machine code through the translator and Vulkan on the same card and compare every
output bit. See README.md.
"""

import argparse
import collections
import ctypes
import json
import math
import os
import random
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import ops

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
GROUP = 128  # threads in a group: four warps
GROUPS = 8
ROWS = GROUP * GROUPS
STRIDE = 32  # bytes of a row: four 8-byte slots
PARAMS = 0x160  # where sm_86 kernels find their parameters in c0
STACK = 0x28  # where they find the top of their stack
LOCAL_SIZE = 0x400
CONSTANTS = (0x0badf00d, 0x00010003, 0x3fa00000, 0xc0490fdb)
WIDE = 'dqH'
UNWRITTEN = 0xCD


def ptx(entry):
    body = entry['body']
    out = ['.version 8.2', '.target sm_86', '.address_size 64', entry.get('shared', ''), entry.get('helper', ''),
           '.visible .entry kernel(.param .u64 pin, .param .u64 pout, .param .b32 pk0, .param .b32 pk1, '
           '.param .b32 pk2, .param .b32 pk3) .reqntid %d, 1, 1' % GROUP, '{']
    if 'local' in entry:
        out.append('.local .align 16 .b8 depot[%d]; .reg .b64 %%SP;' % entry['local'])
    out.append('.reg .b32 %t<20>; .reg .b64 %d<20>; .reg .b16 %h<10>; .reg .pred %p<10>; .reg .b32 %k<4>;')
    out.append('.reg .b32 %row, %lane; .reg .b64 %in, %out, %x<4>;')
    for prefix, types in (('i', entry['inputs']), ('o', entry['outputs'])):
        for index, kind in enumerate(types):
            out.append('.reg .b%d %%%s%d;' % (64 if kind in WIDE else 32, prefix, index))
    if 'local' in entry:
        out.append('mov.u64 %SP, depot;')
    out.append('ld.param.u64 %x0,[pin]; ld.param.u64 %x1,[pout];')
    out += ['ld.param.b32 %%k%d,[pk%d];' % (i, i) for i in range(4) if '%%k%d' % i in body]
    out.append('mov.u32 %lane,%tid.x; mov.u32 %row,%ctaid.x; mad.lo.u32 %row,%row,' + str(GROUP) + ',%lane;')
    out.append('mul.wide.u32 %%x2,%%row,%d; add.u64 %%in,%%x0,%%x2; add.u64 %%out,%%x1,%%x2;' % STRIDE)
    for index, kind in enumerate(entry['inputs']):
        if '%%i%d' % index in body:
            out.append('ld.global.b%d %%i%d,[%%in+%d];' % (64 if kind in WIDE else 32, index, index * 8))
    out.append(body)
    for index, kind in enumerate(entry['outputs']):
        if kind != 'm':  # 'm' slots are written by the op itself
            out.append('st.global.b%d [%%out+%d],%%o%d;' % (64 if kind in WIDE else 32, index * 8, index))
    out.append('ret; }')
    return '\n'.join(out) + '\n'


# Inputs

FLOAT32 = [0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fa00001,
           0x00000001, 0x80000001, 0x007fffff, 0x807fffff, 0x00800000, 0x80800000, 0x7f7fffff, 0xff7fffff, 0x3f000000,
           0xbf000000, 0x3fc00000, 0x40200000, 0x4b000000, 0x4b7fffff, 0x4f000000, 0xcf000000, 0x4f800000, 0x5f000000,
           0x3effffff, 0x3f7fffff, 0x3f800001, 0x477fe000, 0x33000000, 0x33800000, 0x387fc000, 0x477ff000]
FLOAT64 = [0, 1 << 63, 0x3ff0000000000000, 0xbff0000000000000, 0x7ff0000000000000, 0xfff0000000000000,
           0x7ff8000000000000, 0x7ff4000000000001, 1, 0x800fffffffffffff, 0x0010000000000000, 0x7fefffffffffffff,
           0x3fe0000000000000, 0x41e0000000000000, 0xc1e0000000000000, 0x41f0000000000000, 0x43e0000000000000,
           0x43f0000000000000, 0x47efffffe0000000, 0x47effffff0000000, 0x36a0000000000000, 0x3690000000000000]
FLOAT16 = [0x0000, 0x8000, 0x3c00, 0xbc00, 0x7c00, 0xfc00, 0x7e00, 0x7d01, 0x0001, 0x83ff, 0x0400, 0x7bff, 0xfbff,
           0x3800, 0x3555, 0x3bff, 0x3c01, 0x4248]
INTEGER = [0, 1, 2, 3, 0xffffffff, 0xfffffffe, 0x7fffffff, 0x80000000, 0x80000001, 0x55555555, 0xaaaaaaaa, 0xff, 0xffff,
           0x10000, 0x00ff00ff, 0x8000, 0x7f, 0x80, 0x7fff]


def bits(value, kind):
    return struct.unpack('<' + {'f': 'I', 'd': 'Q'}[kind], struct.pack('<' + kind, value))[0]


def moderate(rng):
    return rng.choice((-1, 1)) * math.ldexp(rng.random() + 0.5, rng.randint(-12, 12))


def matrix_half(rng):
    """A float16 for matrix products: mostly of moderate size, so sums of 16 products stay finite, with some
    denormals, zeros and specials."""
    pick = rng.random()
    if pick < 0.02:
        return rng.choice(FLOAT16)
    if pick < 0.07:
        return rng.getrandbits(1) << 15 | rng.getrandbits(10)  # zero or denormal
    return rng.getrandbits(1) << 15 | rng.randint(9, 19) << 10 | rng.getrandbits(10)


def sample(kind, rng):
    if kind == 'f':
        pick = rng.random()
        return rng.choice(FLOAT32) if pick < 0.4 else rng.getrandbits(32) if pick < 0.6 else bits(moderate(rng), 'f')
    if kind == 'n':
        return bits(moderate(rng), 'f')
    if kind == 'c':
        if rng.random() < 0.3:
            return rng.choice(FLOAT32)
        value = rng.choice((-1, 1)) * math.ldexp(rng.random() + 0.5, rng.randint(-2, 66))
        return bits(round(value * 2) / 2 if rng.random() < 0.4 else value, 'f')
    if kind == 'd':
        pick = rng.random()
        if pick < 0.35:
            return rng.choice(FLOAT64)
        if pick < 0.5:
            return rng.getrandbits(64)
        value = rng.choice((-1, 1)) * math.ldexp(rng.random() + 0.5, rng.randint(-4, 66))
        return bits(float(round(value * 2) / 2) if pick < 0.7 else value, 'd')
    if kind == 'h':
        return sum((rng.choice(FLOAT16) if rng.random() < 0.4 else rng.getrandbits(16)) << shift for shift in (0, 16))
    if kind == 'H':
        return sum(matrix_half(rng) << shift for shift in (0, 16, 32, 48))
    if kind == 's':
        pick = rng.random()
        return rng.randint(0, 33) if pick < 0.7 else rng.randint(30, 70) if pick < 0.9 else rng.choice(INTEGER)
    if kind == 'q':
        pick = rng.random()
        if pick < 0.3:
            return rng.choice(INTEGER) | (rng.choice(INTEGER) << 32)
        return rng.getrandbits(64) if pick < 0.7 else (1 << 64) - rng.getrandbits(34) if pick < 0.85 else rng.getrandbits(34)
    pick = rng.random()
    return rng.choice(INTEGER) if pick < 0.35 else rng.getrandbits(32) if pick < 0.8 else rng.getrandbits(8)


def make_inputs(entry):
    rng = random.Random(entry['name'])
    data = bytearray()
    for _ in range(ROWS):
        previous = {}
        for slot in range(4):
            kind = entry['inputs'][slot] if slot < len(entry['inputs']) else 'u'
            # Some rows repeat an input, so equality is tested
            value = previous[kind] if kind in previous and rng.random() < 0.1 else sample(kind, rng)
            previous[kind] = value
            data += struct.pack('<Q', value)
    return bytes(data)


# Machine code

def elf_sections(image):
    table, = struct.unpack_from('<Q', image, 0x28)
    entry_size, count, names = struct.unpack_from('<HHH', image, 0x3a)
    headers = [struct.unpack_from('<IIQQQQ', image, table + i * entry_size) for i in range(count)]
    strings = headers[names][4]
    result = {}
    for name, kind, _, _, offset, size in headers:
        start = strings + name
        label = image[start:image.index(b'\0', start)].decode()
        result[label] = (kind, image[offset:offset + size] if kind != 8 else b'\0' * size)
    return result


class Cuda:
    """The few driver calls needed to run a kernel; no CUDA runtime or host compiler is involved."""

    def __init__(self):
        self.dll = ctypes.WinDLL('nvcuda.dll') if os.name == 'nt' else ctypes.CDLL('libcuda.so.1')
        self.call('cuInit', 0)
        device = ctypes.c_int()
        self.call('cuDeviceGet', ctypes.byref(device), 0)
        major, minor = ctypes.c_int(), ctypes.c_int()
        self.call('cuDeviceGetAttribute', ctypes.byref(major), 75, device)
        self.call('cuDeviceGetAttribute', ctypes.byref(minor), 76, device)
        if (major.value, minor.value) != (8, 6):
            sys.exit(f'This bench records sm_86 code; the card is sm_{major.value}{minor.value}.')
        self.context = ctypes.c_void_p()
        self.call('cuCtxCreate_v2', ctypes.byref(self.context), 4, device)  # 4: block instead of spinning
        self.input, self.output = ctypes.c_uint64(), ctypes.c_uint64()
        self.call('cuMemAlloc_v2', ctypes.byref(self.input), ctypes.c_size_t(ROWS * STRIDE))
        self.call('cuMemAlloc_v2', ctypes.byref(self.output), ctypes.c_size_t(ROWS * STRIDE))

    def call(self, name, *args):
        result = getattr(self.dll, name)(*args)
        if result:
            raise RuntimeError(f'{name} returned {result}')

    def run(self, image, inputs):
        module, function = ctypes.c_void_p(), ctypes.c_void_p()
        self.call('cuModuleLoadData', ctypes.byref(module), image)
        try:
            self.call('cuModuleGetFunction', ctypes.byref(function), module, b'kernel')
            size = ctypes.c_size_t(ROWS * STRIDE)
            self.call('cuMemcpyHtoD_v2', self.input, inputs, size)
            self.call('cuMemsetD8_v2', self.output, ctypes.c_ubyte(UNWRITTEN), size)
            values = [self.input, self.output] + [ctypes.c_uint32(value) for value in CONSTANTS]
            pointers = (ctypes.c_void_p * len(values))(*(ctypes.addressof(value) for value in values))
            self.call('cuLaunchKernel', function, GROUPS, 1, 1, GROUP, 1, 1, 0, None, pointers, None)
            self.call('cuCtxSynchronize')
            result = ctypes.create_string_buffer(ROWS * STRIDE)
            self.call('cuMemcpyDtoH_v2', result, self.output, size)
            return result.raw
        finally:
            self.call('cuModuleUnload', module)


def find_tools():
    paths = [Path(os.environ['CUDA_PATH']) / 'bin'] if 'CUDA_PATH' in os.environ else []
    paths += sorted(Path('C:/Program Files/NVIDIA GPU Computing Toolkit/CUDA').glob('v*/bin'), reverse=True)
    for path in paths:
        if (path / 'ptxas.exe').exists():
            return path
    sys.exit('ptxas.exe was not found; install the CUDA toolkit.')


def record(entry, directory, tools, cuda):
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(parents=True)
    (directory / 'op.ptx').write_text(ptx(entry))
    compiled = subprocess.run([tools / 'ptxas.exe', '--gpu-name', 'sm_86', '--opt-level', '3', 'op.ptx', '-o',
                               'op.cubin'], cwd=directory, capture_output=True, text=True)
    if compiled.returncode:
        return 'ptxas: ' + ' '.join((compiled.stderr + compiled.stdout).split())
    image = (directory / 'op.cubin').read_bytes()
    listing = subprocess.run([tools / 'nvdisasm.exe', 'op.cubin'], cwd=directory, capture_output=True, text=True).stdout
    (directory / 'op.sass').write_text(listing)
    sections = elf_sections(image)
    (directory / 'code.bin').write_bytes(sections['.text.kernel'][1])
    c0 = bytearray(0x200)
    struct.pack_into('<6I', c0, 0, GROUP, 1, 1, GROUPS, 1, 1)
    struct.pack_into('<I', c0, STACK, LOCAL_SIZE)
    struct.pack_into('<4I', c0, PARAMS + 16, *CONSTANTS)
    (directory / 'cb0.bin').write_bytes(c0)
    for name, (_, data) in sections.items():
        match = re.fullmatch(r'\.nv\.constant(\d+)(\.kernel)?', name)
        if match and match[1] != '0':
            (directory / f'cb{match[1]}.bin').write_bytes(data)
    inputs = make_inputs(entry)
    (directory / 'in.bin').write_bytes(inputs)
    shared = 2048 if 'shared' in entry else 0
    (directory / 'case.txt').write_text(f'params {PARAMS} group {GROUP} groups {GROUPS} out_size {ROWS * STRIDE} '
                                        f'shared {shared} local {LOCAL_SIZE}\n')
    (directory / 'card.bin').write_bytes(cuda.run(image, inputs))
    return None


REGISTER_FIELDS = (16, 24, 32, 64)  # where an instruction can name a general register
NOP = struct.pack('<4I', 0x00007918, 0, 0, 0x000fe200)


def register_fields(programs, tools, scratch):
    """Asks nvdisasm which 8-bit fields of each instruction name a general register."""
    words = [program[at:at + 16] for program in programs for at in range(0, len(program), 16)]
    distinct = list(dict.fromkeys(words))
    probes = []
    for word in distinct:
        for index, field in enumerate(REGISTER_FIELDS):
            probe = bytearray(word)
            probe[field // 8] = 160 + index * 4
            probes.append(bytes(probe))
    while True:
        scratch.write_bytes(b''.join(probes))
        listing = subprocess.run([tools / 'nvdisasm.exe', '-b', 'SM86', scratch], capture_output=True, text=True)
        invalid = [int(address, 16) // 16 for address in re.findall(r'address (0x[0-9a-f]+)', listing.stderr)]
        if not invalid:
            break
        for index in invalid:
            probes[index] = NOP
    scratch.unlink()
    text = {int(match[1], 16) // 16: match[2]
            for match in re.finditer(r'/\*([0-9a-f]{4,})\*/\s+(.*?);', listing.stdout)}
    return {word: [field for index, field in enumerate(REGISTER_FIELDS)
                   if re.search(r'\bR%d\b' % (160 + index * 4), text[number * 4 + index])]
            for number, word in enumerate(distinct)}


def move_registers_up(program, fields):
    """Renames the registers so that the last ones are R248-R251; the program still does the same."""
    result = bytearray(program)
    used = [(at + field // 8) for at in range(0, len(program), 16) for field in fields[program[at:at + 16]]]
    shift = 252 - (max((program[at] for at in used if program[at] != 255), default=0) // 4 + 1) * 4
    for at in used:
        if program[at] != 255:
            result[at] += shift
    return bytes(result)


RUNNER_FLAGS = []


def run_translator(runner, directories):
    """Runs the cases in batches; a case that kills the runner is reported and the rest continue."""
    results = {}
    pending = list(directories)
    while pending:
        batch = pending[:40]
        try:
            process = subprocess.run([runner, *RUNNER_FLAGS, *batch], capture_output=True, text=True, timeout=300, errors='replace')
            text, code = process.stdout, process.returncode
            error = process.stderr.strip()
        except subprocess.TimeoutExpired as expired:
            text, code, error = (expired.stdout or b'').decode(errors='replace'), 'timeout', ''
        finished = 0
        for line in text.splitlines():
            name, _, rest = line.partition('\t')
            if finished < len(batch) and name == batch[finished].name and rest:
                results[name] = tuple(rest.partition('\t')[::2])
                finished += 1
        if finished < len(batch) and results.get(batch[finished - 1].name, ('',))[0] != 'vulkan':
            if not text:
                sys.exit(f'The runner did not start: {error} ({code})')
            results[batch[finished].name] = ('crash', f'runner ended with {code}')
            finished += 1
        pending = pending[finished:]
    return results


def is_nan(value, kind):
    if kind in 'fnc':
        return value & 0x7fffffff > 0x7f800000
    if kind == 'd':
        return value & (2 ** 63 - 1) > 0x7ff0000000000000
    return kind == 'half' and value & 0x7fff > 0x7c00


def compare(entry, directory):
    """Returns the number of differing rows, how many of them differ in NaN bits only, and examples."""
    card, ours = (directory / 'card.bin').read_bytes(), (directory / 'translated.bin').read_bytes()
    inputs = (directory / 'in.bin').read_bytes()
    parts = []
    for slot, kind in enumerate(entry['outputs']):
        if entry.get('half') and slot == 0:
            parts.append((slot * 8, '<H', 'half'))
            parts.append((slot * 8 + 2, '<H', 'u'))
        elif kind == 'h':
            parts += [(slot * 8, '<H', 'half'), (slot * 8 + 2, '<H', 'half')]
        elif kind == 'H':
            parts += [(slot * 8 + 2 * i, '<H', 'half') for i in range(4)]
        else:
            parts.append((slot * 8, '<Q' if kind in WIDE or kind == 'm' else '<I', kind))
    wrong, nan_only, examples = 0, 0, []
    for row in range(ROWS):
        base = row * STRIDE
        difference = None
        for offset, layout, kind in parts:
            expected, = struct.unpack_from(layout, card, base + offset)
            actual, = struct.unpack_from(layout, ours, base + offset)
            if expected != actual:
                both_nan = is_nan(expected, kind) and is_nan(actual, kind)
                difference = 'nan' if both_nan and difference in (None, 'nan') else 'real'
                if not both_nan and len(examples) < 4:
                    values = struct.unpack_from('<4Q', inputs, base)[:len(entry['inputs'])]
                    digits = 2 * struct.calcsize(layout)
                    examples.append('row %d: %s -> card %0*x, ours %0*x' % (
                        row, ' '.join('%0*x' % (16 if k in WIDE else 8, v) for k, v in zip(entry['inputs'], values)),
                        digits, expected, digits, actual))
        wrong += difference == 'real'
        nan_only += difference == 'nan'
    return wrong, nan_only, examples


def self_check(entry, directory):
    """The comparison must notice a single flipped bit and an output nobody wrote."""
    path = directory / 'translated.bin'
    good = path.read_bytes()
    try:
        path.write_bytes(good[:5 * STRIDE] + bytes([good[5 * STRIDE] ^ 1]) + good[5 * STRIDE + 1:])
        one_bit = compare(entry, directory)[0]
        path.write_bytes(bytes([UNWRITTEN]) * len(good))
        unwritten = compare(entry, directory)[0]
    finally:
        path.write_bytes(good)
    return one_bit == 1 and unwritten > ROWS * 9 // 10


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--out', type=Path, default=ROOT / 'build' / 'ampere_bench', help='where results go')
    parser.add_argument('--only', help='regular expression of op names')
    parser.add_argument('--reuse', action='store_true', help='keep the recordings of an earlier run')
    parser.add_argument('--high-registers', action='store_true',
                        help='give the translator the same programs with their registers renamed to the last ones')
    parser.add_argument('-v', '--verbose', action='store_true', help='list every op')
    parser.add_argument('--direct', action='store_true',
                        help='translate the Ampere code directly (NXEMU_AMPERE_DIRECT) instead of lowering it')
    args = parser.parse_args()
    if args.direct:
        RUNNER_FLAGS.append('--direct')
    selected = [entry for entry in ops.OPS if not args.only or re.search(args.only, entry['name'])]
    cases = args.out / 'cases'
    runner = args.out / 'runner.exe'
    if not runner.exists():
        sys.exit(f'{runner} is missing; run build.cmd first.')
    results = {}
    directories = []
    tools = find_tools() if not args.reuse or args.high_registers else None
    if not args.reuse:
        cuda = Cuda()
    for entry in selected:
        directory = cases / re.sub(r'[^\w.+-]', '_', entry['name'])
        entry['directory'] = directory
        if not args.reuse or not (directory / 'card.bin').exists():
            if args.reuse:
                sys.exit(f'No recording of {entry["name"]}; run without --reuse.')
            error = record(entry, directory, tools, cuda)
            if error:
                results[entry['name']] = dict(status='not recorded', detail=error)
                continue
        (directory / 'translated.bin').unlink(missing_ok=True)
        directories.append(directory)
    if args.high_registers:
        programs = [(directory / 'code.bin').read_bytes() for directory in directories]
        fields = register_fields(programs, tools, args.out / 'probe.bin')
        moved = args.out / 'cases-high'
        shutil.rmtree(moved, ignore_errors=True)
        for directory, program in zip(directories, programs):
            shutil.copytree(directory, moved / directory.name)
            (moved / directory.name / 'code.bin').write_bytes(move_registers_up(program, fields))
        directories = [moved / directory.name for directory in directories]
        for entry in selected:
            entry['directory'] = moved / entry['directory'].name
    outcome = run_translator(runner, directories)
    for entry in selected:
        if entry['name'] in results:
            continue
        stage, detail = outcome[entry['directory'].name]
        if stage != 'ok':
            results[entry['name']] = dict(status=stage, detail=detail)
            continue
        wrong, nan_only, examples = compare(entry, entry['directory'])
        status = 'wrong' if wrong else 'nan bits' if nan_only else 'exact'
        results[entry['name']] = dict(status=status, wrong=wrong, nan_only=nan_only, detail='; '.join(examples))
    checked = next((entry for entry in selected if results[entry['name']]['status'] == 'exact'
                    and 'm' not in entry['outputs']), None)
    groups = collections.defaultdict(collections.Counter)
    for entry in selected:
        result = results[entry['name']]
        groups[entry['group']][result['status']] += 1
        if args.verbose or result['status'] not in ('exact', 'nan bits'):
            count = f'{result["wrong"]}/{ROWS} rows' if result['status'] == 'wrong' else ''
            print(f'{result["status"]:13}{entry["name"]:28}{count:14}{result["detail"][:400]}')
    print()
    for group, counter in groups.items():
        print(f'{group:28}' + ', '.join(f'{count} {status}' for status, count in counter.most_common()))
    total = collections.Counter(result['status'] for result in results.values())
    print(f'{"total":28}' + ', '.join(f'{count} {status}' for status, count in total.most_common()))
    if checked:
        print('comparison self-check:', 'passed' if self_check(checked, checked['directory']) else 'FAILED')
    (args.out / ('results-high.json' if args.high_registers else 'results.json')).write_text(json.dumps(results, indent=1))


if __name__ == '__main__':
    main()
