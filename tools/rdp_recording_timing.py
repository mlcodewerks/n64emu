#!/usr/bin/env python3
"""Compare Parallax's guest VI timing with matching scenes in a video recording."""

import argparse
from bisect import bisect_left, bisect_right
import csv
import json
import math
import os
from pathlib import Path
import re
import shutil
from statistics import mean, median
import subprocess
import sys
from urllib.parse import urlparse
from zipfile import BadZipFile, ZipFile


ROOT = Path(__file__).resolve().parents[1]
WIDTH, HEIGHT = 96, 72
FRAME_SIZE = WIDTH * HEIGHT
GRID_WIDTH, GRID_HEIGHT = 16, 12
SIGNATURE_BITS = (GRID_WIDTH - 1) * GRID_HEIGHT + GRID_WIDTH * (GRID_HEIGHT - 1)
SCORE_FIELDS = ('reference_s', 'guest_s', 'guest_field', 'similarity', 'separation', 'accepted')
RATE_LOG = re.compile(r'^AV_RATE (\d+) ([\d.]+)', re.MULTILINE)


def time_value(value):
    try:
        seconds = float(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError('expected seconds') from exc
    if not math.isfinite(seconds) or seconds < 0:
        raise argparse.ArgumentTypeError('expected finite, nonnegative seconds')
    return seconds


def time_pair(value):
    parts = value.split(':')
    if len(parts) != 2:
        raise argparse.ArgumentTypeError('expected REFERENCE_SECONDS:GUEST_SECONDS')
    return tuple(map(time_value, parts))


def crop(value):
    if not re.fullmatch(r'[1-9]\d*:[1-9]\d*:\d+:\d+', value):
        raise argparse.ArgumentTypeError('expected WIDTH:HEIGHT:X:Y in pixels')
    return value


def executable(name):
    path = shutil.which(name)
    if not path:
        raise ValueError(f'Executable not found: {name}')
    return str(Path(path).resolve())


def fetch_reference(args, output):
    parsed = urlparse(args.recording)
    if parsed.scheme not in ('http', 'https'):
        path = Path(args.recording).resolve()
        if not path.is_file():
            raise ValueError(f'Recording file not found: {path}')
        return path, args.reference_start
    ffmpeg = executable(args.ffmpeg)
    stop = args.reference_start + args.duration
    command = [executable(args.yt_dlp), '--ignore-config', '--no-playlist',
               '--ffmpeg-location', ffmpeg, '--write-info-json',
               '--download-sections', f'*{args.reference_start}-{stop}',
               '-f', 'bv[height<=720]/b[height<=720]', '-o', str(output / 'recording.%(ext)s')]
    if args.reference_start:
        command.append('--force-keyframes-at-cuts')
    subprocess.run([*command, '--', args.recording], check=True)
    paths = [path for path in output.glob('recording.*')
             if path.suffix not in ('.json', '.part', '.ytdl')]
    if len(paths) != 1:
        raise ValueError('Expected one downloaded recording')
    return paths[0], 0


def decode_reference(args, output):
    path, start = fetch_reference(args, output)
    dest = output / 'reference.gray'
    filters = [f'fps={args.fps}', f'scale={WIDTH}:{HEIGHT}:flags=area', 'format=gray']
    if args.crop:
        filters.insert(0, f'crop={args.crop}')
    subprocess.run([executable(args.ffmpeg), '-nostdin', '-hide_banner', '-loglevel', 'error',
                    '-ss', str(start), '-i', str(path), '-t', str(args.duration), '-an',
                    '-vf', ','.join(filters), '-f', 'rawvideo', str(dest)], check=True)
    return dest


def build_runner(args, output):
    if args.runner:
        return executable(str(args.runner))
    suffix = '.exe' if os.name == 'nt' else ''
    runner = output / f'recording-runner{suffix}'
    source = ROOT / 'benchmarks/conformance/libretro_runner.c'
    compiler = executable(args.cc)
    command = [compiler, '-std=gnu11', '-O2', '-I', str(ROOT / 'deps/libretro-common/include'),
               str(source), '-o', str(runner)]
    if sys.platform.startswith('linux'):
        command.append('-ldl')
    subprocess.run(command, check=True)
    return str(runner)


def prepare_rom(rom, output):
    if rom.suffix.lower() != '.zip':
        return rom.resolve()
    with ZipFile(rom) as archive:
        images = [item for item in archive.infolist() if not item.is_dir()
                  and Path(item.filename).suffix.lower() in ('.n64', '.v64', '.z64')]
        if len(images) != 1:
            raise ValueError('Expected one cartridge ROM in the ZIP archive')
        destination = output / ('content' + Path(images[0].filename).suffix.lower())
        with archive.open(images[0]) as source, destination.open('wb') as target:
            shutil.copyfileobj(source, target)
    return destination


def capture(args, runner, core, rom, mode, directory):
    directory.mkdir()
    end = expected_time(args, args.reference_start + args.duration) + args.radius
    if end <= 0 and args.fields is None:
        raise ValueError('Expected guest interval ends before boot')
    fields = args.fields or math.ceil((end + 1) * 61)
    command = [runner]
    if mode == 'off':
        command.append('--timing-off')
    command.extend(('--capture-av' if args.trace else '--capture-video', '--single-controller'))
    if args.input:
        command.extend(('--input', str(args.input.resolve())))
    command.extend((str(core.resolve()), str(rom), str(fields)))
    print(f'Capturing {directory.name}, {fields} VI fields', flush=True)
    log_path = directory / 'run.log'
    with log_path.open('wb') as log:
        process = subprocess.run(command, cwd=directory, stdout=log, stderr=subprocess.STDOUT)
    if process.returncode:
        raise ValueError(f'Replay failed with exit code {process.returncode}: {log_path}')
    log = log_path.read_text(errors='replace')
    if not re.search(rf'^CONFORMANCE frames={fields} done=0\b', log, re.MULTILINE):
        raise ValueError(f'Replay ended early: {log_path}')
    return directory


def expected_time(args, reference_s):
    if not args.expect:
        return reference_s * args.reference_time_scale
    if len(args.expect) == 1:
        reference, guest = args.expect[0]
        return guest + (reference_s - reference) * args.reference_time_scale
    # Explicit pairs guide the search across edits. They never calibrate the clock.
    index = min(max(bisect_right(args.expect, (reference_s, math.inf)), 1), len(args.expect) - 1)
    left, right = args.expect[index - 1:index + 1]
    fraction = (reference_s - left[0]) / (right[0] - left[0])
    return left[1] + fraction * (right[1] - left[1])


def sample_positions(box):
    x, y, width, height = box
    # Average four samples inside each cell so point-sampled VI captures and
    # bicubic video uploads can still produce comparable edge signatures.
    xs = [(x + (4 * col + offset) * width // (4 * GRID_WIDTH))
          for col in range(GRID_WIDTH) for offset in (1, 3)]
    ys = [(y + (4 * row + offset) * height // (4 * GRID_HEIGHT))
          for row in range(GRID_HEIGHT) for offset in (1, 3)]
    return [(ys[row] * WIDTH + xs[col], ys[row] * WIDTH + xs[col + 1],
             ys[row + 1] * WIDTH + xs[col], ys[row + 1] * WIDTH + xs[col + 1])
            for row in range(0, len(ys), 2) for col in range(0, len(xs), 2)]


def signatures(path, box):
    positions = sample_positions(box)
    pairs = [(i, i + 1) for i in range(GRID_WIDTH * GRID_HEIGHT) if i % GRID_WIDTH < GRID_WIDTH - 1]
    pairs.extend((i, i + GRID_WIDTH) for i in range(GRID_WIDTH * (GRID_HEIGHT - 1)))
    result = []
    with path.open('rb') as frames:
        while frame := frames.read(FRAME_SIZE):
            if len(frame) != FRAME_SIZE:
                raise ValueError(f'Truncated grayscale frame: {path}')
            level = [frame[a] + frame[b] + frame[c] + frame[d] for a, b, c, d in positions]
            positive, negative = 0, 0
            for bit, (a, b) in enumerate(pairs):
                difference = level[b] - level[a]
                if difference > 12:
                    positive |= 1 << bit
                elif difference < -12:
                    negative |= 1 << bit
            result.append((positive, negative))
    if not result:
        raise ValueError(f'No video frames in {path}')
    return result


def guest_times(log, count):
    rates = {int(field): float(rate) for field, rate in RATE_LOG.findall(log)}
    if not rates.get(0) or any(not math.isfinite(rate) or rate <= 0 for rate in rates.values()):
        raise ValueError('Replay log is missing valid VI rates')
    elapsed, times = 0.0, []
    rate = rates[0]
    for field in range(count):
        rate = rates.get(field, rate)
        times.append(elapsed)
        elapsed += 1 / rate
    return times


def match(args, source, guest, times, reference_s):
    center = round((reference_s - args.reference_start) * args.fps)
    step = round(args.fps / 6)
    if center - step < 0 or center + step >= len(source):
        return None
    template = [source[center + shift] for shift in (-step, 0, step)]
    active = sum((positive | negative).bit_count() for positive, negative in template)
    motion = sum(((a ^ c) | (b ^ d)).bit_count() for (a, b), (c, d) in zip(template, template[1:]))
    if active < SIGNATURE_BITS // 5 or motion < 8:
        return None
    predicted = expected_time(args, reference_s)
    span = step / args.fps * args.reference_time_scale
    low = bisect_left(times, max(span, predicted - args.radius))
    high = bisect_right(times, min(times[-1] - span, predicted + args.radius))
    if high - low < 3:
        return None
    scores = []
    for index in range(low, high):
        t = times[index]
        fields = (bisect_left(times, t - span), index, min(bisect_left(times, t + span), len(times) - 1))
        agrees, edges = 0, 0
        for (ref_p, ref_n), field in zip(template, fields):
            guest_p, guest_n = guest[field]
            agrees += ((ref_p & guest_p) | (ref_n & guest_n)).bit_count()
            edges += (guest_p | guest_n).bit_count()
        scores.append(2 * agrees / (active + edges))
    best = max(range(low, high), key=lambda i: (scores[i - low], -abs(times[i] - predicted)))
    separation = scores[best - low] - max((score for i, score in enumerate(scores, low)
                                          if abs(times[i] - times[best]) > 0.75), default=scores[best - low])
    score = scores[best - low]
    accepted = (low < best < high - 1 and score >= args.min_score and separation >= args.min_gap)
    return dict(zip(SCORE_FIELDS, (reference_s, times[best], best, score, separation, accepted)))


def metrics(matches, anchors, time_scale=1.0):
    if len(anchors) < 2:
        return None
    offsets = [matches[t]['guest_s'] - t * time_scale for t in anchors]
    middle = median(offsets)
    # Long baselines reduce the effect of field quantization. Bound the pair
    # count for very dense scans and avoid depending on two noisy endpoints.
    sample = anchors
    if len(sample) > 201:
        sample = [anchors[round(i * (len(anchors) - 1) / 200)] for i in range(201)]
    min_span = (anchors[-1] - anchors[0]) / 4
    rate = median((matches[b]['guest_s'] - matches[a]['guest_s']) / ((b - a) * time_scale)
                  for i, a in enumerate(sample) for b in sample[i + 1:] if b - a >= min_span)
    return {'anchors': len(offsets), 'reference_range_s': [anchors[0], anchors[-1]],
            'median_offset_s': middle, 'mean_absolute_residual_s': mean(abs(t - middle) for t in offsets),
            'endpoint_drift_s': offsets[-1] - offsets[0], 'median_rate_error_percent': (rate - 1) * 100}


def write_intervals(output, matches, anchors, time_scale=1.0):
    with (output / 'intervals.csv').open('w', newline='', encoding='utf-8') as stream:
        writer = csv.writer(stream)
        extra = ('scaled_reference_duration_s', 'guest_minus_scaled_reference_s') if time_scale != 1 else ()
        writer.writerow(('replay', 'reference_start_s', 'reference_end_s', 'reference_duration_s',
                         'guest_duration_s', 'guest_minus_reference_s', *extra))
        for name, hits in matches.items():
            for left, right in zip(anchors, anchors[1:]):
                ref_duration = right - left
                guest_duration = hits[right]['guest_s'] - hits[left]['guest_s']
                scaled = ref_duration * time_scale
                row = (name, left, right, ref_duration, guest_duration, guest_duration - ref_duration)
                writer.writerow((*row, scaled, guest_duration - scaled) if extra else row)


def trace_metrics(path, first, last):
    sampled = 0
    work_left = []
    pending_irqs = 0
    with path.open(newline='', encoding='utf-8') as stream:
        reader = csv.DictReader(stream)
        if not {'field', 'clock', 'rdp_deadline', 'dp_irq'}.issubset(reader.fieldnames or ()):
            raise ValueError(f'Missing DP timing columns in {path}')
        for row in reader:
            field = int(row['field']) - 1
            if field < first:
                continue
            if field > last:
                break
            sampled += 1
            now = int(row['clock'])
            remaining = int(row['rdp_deadline']) - now
            if remaining > 0:
                work_left.append(remaining)
            pending_irqs += int(row['dp_irq']) > now
    return {'fields_sampled': sampled, 'fields_with_rdp_work_left': len(work_left),
            'largest_rdp_work_left_count_ticks': max(work_left, default=0),
            'fields_with_future_dp_irq': pending_irqs}


def analyze(args, ref, replays, output):
    box = (3, 3, WIDTH - 6, HEIGHT - 6)
    reference = signatures(ref, box)
    start = args.reference_start
    count = math.ceil(min(args.duration, len(reference) / args.fps) / args.step)
    anchors = args.at or [start + args.step * i for i in range(1, count)]
    all_matches = {}
    with (output / 'landmarks.csv').open('w', newline='', encoding='utf-8') as stream:
        writer = csv.DictWriter(stream, ('replay', *SCORE_FIELDS))
        writer.writeheader()
        for name, directory in replays.items():
            guest = signatures(directory / 'scan.gray', box)
            clock = guest_times((directory / 'run.log').read_text(errors='replace'), len(guest))
            matches = (match(args, reference, guest, clock, anchor) for anchor in anchors)
            accepted = {}
            previous_field = -1
            for row in matches:
                if row is None:
                    continue
                row['accepted'] &= row['guest_field'] > previous_field
                writer.writerow(dict(replay=name, **row))
                if row['accepted']:
                    accepted[row['reference_s']] = row
                    previous_field = row['guest_field']
            all_matches[name] = accepted
    common = sorted(set.intersection(*(set(hits) for hits in all_matches.values())))
    scale = args.reference_time_scale
    write_intervals(output, all_matches, common, scale)
    trace = {}
    if len(common) >= 2:
        for name, directory in replays.items():
            path = directory / 'timing.csv'
            if path.is_file():
                hits = all_matches[name]
                trace[name] = trace_metrics(path, hits[common[0]]['guest_field'], hits[common[-1]]['guest_field'])
    result = {'recording': args.recording, 'rom': str(args.rom) if args.rom else None,
              'core': str(args.core) if args.core else None,
              'candidate': str(args.candidate) if args.candidate else None,
              'input': str(args.input) if args.input else None,
              'analysis_fps': args.fps, 'accepted_per_replay': {k: len(v) for k, v in all_matches.items()},
              'reference_time_scale': scale, 'shared_reference_seconds': common,
              'metrics_on_shared_landmarks': {k: metrics(v, common, scale) for k, v in all_matches.items()},
              'dp_trace_on_shared_window': trace}
    if scale != 1:
        result['raw_metrics_on_shared_landmarks'] = {k: metrics(v, common) for k, v in all_matches.items()}
    (output / 'summary.json').write_text(json.dumps(result, indent=2) + '\n', encoding='utf-8')
    for name, stat in result['metrics_on_shared_landmarks'].items():
        if stat:
            raw = ''
            if scale != 1:
                original = result['raw_metrics_on_shared_landmarks'][name]
                raw = f' (raw {original["median_rate_error_percent"]:+.3f}%, scale {scale:g})'
            print(f'{name}: {len(common)} shared landmarks, drift {stat["endpoint_drift_s"]:+.3f} s, '
                  f'rate error {stat["median_rate_error_percent"]:+.3f}%{raw}, '
                  f'mean absolute residual {stat["mean_absolute_residual_s"]:.3f} s')
        else:
            print(f'{name}: {len(all_matches[name])} accepted landmarks, {len(common)} shared')
    print(f'Results: {output}')
    return 0 if len(common) >= 2 else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('recording', help='Local video file or YouTube URL')
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--core', type=Path, help='Parallax libretro core (.dll, .so or .dylib)')
    source.add_argument('--replay', type=Path, action='append', help='Existing folder with scan.gray and run.log; repeat to compare')
    parser.add_argument('--rom', type=Path, help='Local ROM matching the reference region and revision')
    parser.add_argument('--candidate', type=Path, help='Second core to compare on the same landmarks')
    parser.add_argument('--input', type=Path, help='Controller replay CSV with start,end,mask,x,y rows')
    parser.add_argument('--output', type=Path, default=Path('build/recording-timing'), help='New or empty results folder')
    parser.add_argument('--timing', choices=('on', 'off', 'both'), default='both')
    parser.add_argument('--fields', type=int, help='Override number of VI fields to replay from boot')
    parser.add_argument('--trace', action='store_true', help='Capture per-field DP/VI timing CSV and audio with a HEADLESS_BENCHMARK=1 core')
    parser.add_argument('--reference-start', type=time_value, default=0.0)
    parser.add_argument('--reference-time-scale', type=time_value, default=1.0,
                        help='Real seconds per recording second, measured independently. '
                             'All source timestamps and clip bounds stay in recording seconds.')
    parser.add_argument('--duration', type=time_value, default=90.0)
    parser.add_argument('--fps', type=int, default=30, choices=range(6, 121), metavar='6..120')
    parser.add_argument('--crop', type=crop, help='Crop capture borders before scaling (WIDTH:HEIGHT:X:Y)')
    parser.add_argument('--step', type=time_value, default=2.0, help='Seconds between automatic landmarks')
    parser.add_argument('--at', type=time_value, action='append', help='Reference timestamp to match; repeat for a specific set')
    parser.add_argument('--expect', type=time_pair, action='append', help='Approximate reference:guest alignment in seconds; repeat for edits or input delays')
    parser.add_argument('--radius', type=time_value, default=8.0, help='Guest search radius in seconds')
    parser.add_argument('--min-score', type=time_value, default=.68)
    parser.add_argument('--min-gap', type=time_value, default=.04)
    parser.add_argument('--runner', type=Path, help='Use a prebuilt conformance runner')
    parser.add_argument('--cc', default=os.environ.get('CC', 'gcc' if os.name == 'nt' else 'cc'))
    parser.add_argument('--ffmpeg', default='ffmpeg')
    parser.add_argument('--yt-dlp', default='yt-dlp')
    args = parser.parse_args()
    if args.reference_time_scale <= 0:
        parser.error('--reference-time-scale must be positive')
    if args.core and not args.rom:
        parser.error('--core requires --rom')
    if args.replay and (args.candidate or args.input or args.trace or args.fields is not None):
        parser.error('--candidate, --input, --trace and --fields require --core')
    if min(args.duration, args.step, args.radius) <= 0 or (args.fields is not None and args.fields < 1):
        parser.error('capture duration, step, radius and field count must be positive')
    if max(args.min_score, args.min_gap) > 1:
        parser.error('score and gap must be between 0 and 1')
    args.expect = sorted(args.expect or [])
    if any(right[0] <= left[0] or right[1] <= left[1] for left, right in zip(args.expect, args.expect[1:])):
        parser.error('--expect timestamps must be strictly increasing in both recordings')
    if args.at and not all(args.reference_start <= t < args.reference_start + args.duration for t in args.at):
        parser.error('--at must be inside the reference clip')
    args.at = sorted(set(args.at)) if args.at else None
    for path in (args.core, args.rom, args.candidate, args.input):
        if path and not path.is_file():
            parser.error(f'File not found: {path}')
    directory = args.output.resolve()
    try:
        directory.mkdir(parents=True, exist_ok=True)
        if any(directory.iterdir()):
            raise ValueError(f'Choose a new or empty output folder: {directory}')
        ref = decode_reference(args, directory)
        if args.core:
            runner = build_runner(args, directory)
            rom = prepare_rom(args.rom, directory)
            modes = ('on', 'off') if args.timing == 'both' else (args.timing,)
            replays = {}
            for label, core in (('baseline', args.core), ('candidate', args.candidate)):
                if core:
                    for mode in modes:
                        name = f'{label}-{mode}'
                        replays[name] = capture(args, runner, core, rom, mode, directory / name)
        else:
            replays = {str(path): path for path in args.replay}
        return analyze(args, ref, replays, directory)
    except (OSError, ValueError, BadZipFile, subprocess.CalledProcessError) as exc:
        print(f'rdp_recording_timing: {exc}', file=sys.stderr)
        return 2


if __name__ == '__main__':
    sys.exit(main())
