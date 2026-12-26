#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Camiel Vanderhoeven
# Module purpose: Native launcher stock IOP diagnostic regression.
# Structure: hashes() verifies pinned reference inputs; run() launches an
# overlay session, drives real SPU initialization and io4000, and parses the
# actual guest subtest outcomes.
"""Exercise the stock io4000 test from genuine cold SPU/IOP ROM startup.

Use the reference synthetic demonstration images. This test passes --overlay
so original disk media is never changed. Every reported result is parsed from
actual guest serial output; media pins are checked before and after each run.
"""
import argparse
import hashlib
import os
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path
import queue
import re
import subprocess
import sys
import threading
import time


HERE = Path(__file__).resolve().parent
spec = spec_from_file_location("cold_test", HERE / "test-native-cold.py")
cold_test = module_from_spec(spec)
spec.loader.exec_module(cold_test)

def hashes(media):
    paths = [media / name for name in ('spu.img','da0.img','da1.img','boot.bin','cop.bin','spu-rom.bin','iop-firmware/iop-even.bin','iop-firmware/iop-odd.bin')]
    result = {}
    for path in paths:
        with path.open('rb') as stream:
            h = hashlib.sha256()
            for block in iter(lambda: stream.read(1024 * 1024), b''):
                h.update(block)
            result[str(path.relative_to(media))] = h.hexdigest()
    return result


def run(args):
    args.media = args.media.resolve(strict=True)
    args.exe = args.exe.resolve(strict=True)
    cold_test.verify_media(args.media)
    if args.output_dir is not None:
        args.output_dir.mkdir(parents=True, exist_ok=False)
    before = hashes(args.media)
    expected = {n: 'passed' for n in (100,101,102,103,200,201,202,302,303,600)}
    expected.update({300: 'not executed',301: 'not executed'})
    steps = [(rb'\(fp\)> $', b'boot\r'), (rb'SPU UNIX boot sp1[\s\S]*[\r\n]: $', b'dk(1,0)unix\r')]
    if not args.no_init:
        steps += [(rb'\(spu\)> $', b'initall\r'), (rb'\(spu\)> $', b'mminit -s\r')]
    else:
        expected = {100: 'passed',101: 'passed',102: 'failed'}
    steps += [(rb'\(spu\)> $', b'dshell\r'), (rb'(?:^|[\r\n]): $', b'test io4000\r'),
              (rb'Enter IOP numbers[^\r\n]*-> $', b'7\r'), (rb'multibus voltage tests\?[\s\S]*-> $', b'y\r'),
              (rb'Enter OK[\s\S]*-> $', b'\r')]
    cmd = [str(args.exe), '--media', str(args.media), '--profile', 'local', '--overlay', '--fast', '--max-cycles', str(args.max_cycles)]
    trace = args.output_dir / 'hardware-trace.txt' if args.output_dir else Path(os.devnull)
    output = args.output_dir / 'guest-output.txt' if args.output_dir else Path(os.devnull)
    if args.output_dir:
        cmd.append('--trace')
    mode = 'xb' if args.output_dir else 'wb'
    chunks = queue.Queue()
    try:
        with trace.open(mode) as err, output.open(mode) as serial, subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=err, bufsize=0) as proc:
            def read():
                while True:
                    part = proc.stdout.read(4096)
                    if not part:
                        break
                    chunks.put(part)
                chunks.put(None)
            threading.Thread(target=read, daemon=True).start()
            tail = b''
            step = 0
            result = bytearray()
            deadline = time.monotonic() + args.timeout
            try:
                while time.monotonic() < deadline:
                    try:
                        part = chunks.get(timeout=0.5)
                    except queue.Empty:
                        continue
                    if part is None:
                        break
                    serial.write(part)
                    serial.flush()
                    sys.stdout.buffer.write(part.replace(b'\x07', b''))
                    sys.stdout.buffer.flush()
                    tail = (tail + part)[-32768:]
                    if step < len(steps) and re.search(steps[step][0], tail):
                        proc.stdin.write(steps[step][1]); proc.stdin.flush()
                        tail = b''; step += 1
                    elif step == len(steps):
                        result.extend(part)
                        if b'Error: no valid IOP specified' in tail:
                            raise RuntimeError('Guest rejected slot 7')
                        if re.search(rb'Test ended[^\r\n]*[\s\S]*[\r\n]: $', tail):
                            break
                else:
                    raise RuntimeError('Diagnostic wall-time limit reached')
                seen = {int(m.group(1)): m.group(2).decode() for m in re.finditer(rb'Subtest\s+(\d+)[^\r\n]*(passed|failed|not executed)', result)}
                print('\nACTUAL DIAGNOSTIC RESULT:', seen)
                if seen != expected:
                    raise RuntimeError(f'Unexpected genuine guest subtest results: {seen!r}, expected {expected!r}')
                if not args.no_init and b"Test 'io4000.t' passed" not in result:
                    raise RuntimeError('No genuine final passing summary')
                if args.no_init and b'Pattern echo failed' not in result:
                    raise RuntimeError('Expected uninitialized memory pattern failure not seen')
                proc.stdin.write(b'\x1d'); proc.stdin.flush()
                proc.wait(timeout=10)
                if proc.returncode != 0:
                    raise RuntimeError(f'Emulator exited {proc.returncode}')
            finally:
                if proc.poll() is None:
                    proc.terminate(); proc.wait(timeout=10)
    finally:
        after = hashes(args.media)
        if after != before:
            raise RuntimeError('Base media hashes changed')
        print('All eight base-media SHA-256 hashes unchanged.')
    if args.output_dir:
        print('Genuine guest serial output:', output)
        print('Hardware trace:', trace)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--exe', type=Path, default=HERE.parent / 'runtime/build/native' / ('c1-native.exe' if os.name == 'nt' else 'c1-native'), help='Native C1 executable')
    parser.add_argument('--media', type=Path, required=True, help='Exact reference demonstration media directory')
    parser.add_argument('--output-dir', type=Path, help='Optional new directory for hardware trace and serial output')
    parser.add_argument('--no-init', action='store_true', help='Verify known failure without initall/mminit -s')
    parser.add_argument('--max-cycles', type=int, default=12000000000)
    parser.add_argument('--timeout', type=int, default=600)
    run(parser.parse_args())