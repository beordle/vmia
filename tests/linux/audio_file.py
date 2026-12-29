#!/usr/bin/env python3
"""Reads the file of `--debug audio-file=FILE` (runtime/host/posix/audio_file.h).

    audio_file.py FILE               what each stream did
    audio_file.py FILE --expect RAW  one stream played the samples of RAW, and silence after them
    audio_file.py FILE --wav OUT     the first stream as a WAV file
"""
import argparse
import struct
import sys
import wave


def read(path):
    """The streams in the order they were opened: {(process, stream): {...}}."""
    data, at, streams = open(path, 'rb').read(), 0, {}
    while at < len(data):
        process, stream, what, time, form, size = struct.unpack_from('<6I', data, at)
        at += 24
        pcm, at = data[at:at + size], at + size
        if len(pcm) != size:
            raise SystemExit(f'{path}: cut short')
        key = (process, stream)
        if what == ord('O'):
            streams[key] = {'rate': form >> 2, 'channels': form & 3, 'pcm': b'', 'writes': [], 'drops': 0,
                            'opened': time, 'closed': None}
        elif what == ord('W'):
            streams[key]['pcm'] += pcm
            streams[key]['writes'].append((time, size))
        elif what == ord('D'):
            streams[key]['drops'] += 1
        elif what == ord('C'):
            streams[key]['closed'] = time
        else:
            raise SystemExit(f'{path}: unknown record {what}')
    return streams


def gaps(stream):
    """When the sound ran dry, played as it was written: (ms from the first write, how long)."""
    per_ms = stream['rate'] * stream['channels'] * 2 / 1000
    found, end, first = [], None, None
    for time, size in stream['writes']:
        if first is None:
            first = end = time
        if time > end:
            found.append((time - first, time - end))
            end = time
        end += size / per_ms
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('file')
    parser.add_argument('--expect')
    parser.add_argument('--wav')
    options = parser.parse_args()
    streams = read(options.file)
    for (process, number), stream in streams.items():
        seconds = len(stream['pcm']) / (stream['rate'] * stream['channels'] * 2)
        dry = gaps(stream)
        print(f"stream {number}: {stream['rate']} Hz, {stream['channels']} channels, {seconds:.3f} s in "
              f"{len(stream['writes'])} writes, {stream['drops']} drops, ran dry {len(dry)} times "
              f"({sum(g for _, g in dry):.0f} ms), {'closed' if stream['closed'] is not None else 'left open'}")
    if options.wav:
        stream = next(s for s in streams.values() if s['pcm'])
        with wave.open(options.wav, 'wb') as out:
            out.setnchannels(stream['channels'])
            out.setsampwidth(2)
            out.setframerate(stream['rate'])
            out.writeframes(stream['pcm'])
    if options.expect:
        expected = open(options.expect, 'rb').read()
        played = [s['pcm'] for s in streams.values()]
        # A player may fill its last period up with silence.
        if not any(p.startswith(expected) and not any(p[len(expected):]) for p in played):
            sys.exit(f"no stream played the {len(expected)} bytes of {options.expect} "
                     f"(they played {[len(p) for p in played]})")


if __name__ == '__main__':
    main()
