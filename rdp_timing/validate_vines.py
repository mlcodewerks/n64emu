#!/usr/bin/env python3
"""Replay DK64's scripted three-vine crossing in both Cycle Timing modes."""

from argparse import ArgumentParser
from concurrent.futures import ThreadPoolExecutor
from hashlib import md5
from itertools import product
from pathlib import Path
from subprocess import TimeoutExpired, run
import sys

from validate_hardware import ROM_MD5, ROOT


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--core', type=Path, required=True)
    parser.add_argument('--rom', type=Path, required=True, help='original NTSC-U .z64 dump')
    parser.add_argument('--eeprom', type=Path, required=True, help='2048-byte DK64 EEPROM with existing progress')
    parser.add_argument('--out', type=Path, default=ROOT / 'tests/.build/dk64-vines')
    parser.add_argument('--cc', default='gcc')
    args = parser.parse_args()
    core, rom, eeprom, output = (path.resolve() for path in (args.core, args.rom, args.eeprom, args.out))
    for path in (core, rom, eeprom):
        if not path.is_file():
            parser.error(f'file not found: {path}')
    if md5(rom.read_bytes()).hexdigest() != ROM_MD5:
        parser.error('the replay needs the original NTSC-U .z64 dump')
    if eeprom.stat().st_size != 2048:
        parser.error('the saved replay needs a 2048-byte EEPROM')

    output.mkdir(parents=True, exist_ok=True)
    runner = output / ('vine_runner.exe' if sys.platform == 'win32' else 'vine_runner')
    link = [] if sys.platform in ('win32', 'darwin') else ['-ldl']
    run([args.cc, '-O2', '-DCONFORMANCE_DK64_VINES', '-I', ROOT / 'deps/libretro-common/include',
         ROOT / 'benchmarks/conformance/libretro_runner.c', '-o', runner, *link], check=True)

    def replay(case):
        mode, start = case
        folder = output / f'{mode}-{start}'
        folder.mkdir(exist_ok=True)
        inputs = folder / 'input.csv'
        # A single Start press selects the intro. The game handles the crossing.
        inputs.write_text(f'{start},{start + 15},8,0,0\n', encoding='ascii')
        timing = ['--timing-off'] if mode == 'off' else []
        save = ['--eeprom', eeprom] if start == 1900 else []
        log = folder / 'run.log'
        label = f'{mode}-{start} {"saved" if save else "fresh"}'
        try:
            with log.open('w') as stream:
                result = run([runner, *timing, '--input', inputs, *save, core, rom, str(start + 1750)],
                             cwd=folder, stdout=stream, stderr=stream, timeout=640)
        except TimeoutExpired:
            print(f'{label} timed out. See {log}', flush=True)
            return False
        evidence = [line.removeprefix('DK64 ') for line in log.read_text(errors='replace').splitlines()
                    if line.startswith('DK64 ')]
        if result.returncode:
            evidence.append(f'exit status {result.returncode}. See {log}')
        print(f'{label} ({", ".join(evidence)})', flush=True)
        return result.returncode == 0

    with ThreadPoolExecutor(2) as pool:
        results = list(pool.map(replay, product(('on', 'off'), (1750, 1900, 2200))))
    print(f'{sum(results)}/{len(results)} DK64 vine replays reached the far bank')
    return 0 if all(results) else 1


if __name__ == '__main__':
    sys.exit(main())
