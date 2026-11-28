"""Compare decoded sensor words with the upstream GPR SDK on public camera files."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile


def digest(path):
    with path.open('rb') as stream:
        sha = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            sha.update(chunk)
    return sha.hexdigest()


def convert(binary, source, target):
    subprocess.run([binary, '-i', source, '-o', target], check=True, timeout=90)
    if not target.is_file() or not target.stat().st_size:
        raise ValueError(f'empty or missing output: {target}')


def check_even_height(current, upstream):
    width, height = 128, 98
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        source = work/'source.raw'
        words = [(i * 79) % 16384 for i in range(width * height)]
        source.write_bytes(struct.pack(f'<{len(words)}H', *words))
        gpr = work/'nonaligned.gpr'
        subprocess.run([current, '-i', source, '-o', gpr, '-w', str(width),
                        '-h', str(height), '-x', 'rggb14', '--no-preview'], check=True, timeout=90)
        new, old = work/'new.raw', work/'old.raw'
        convert(current, gpr, new)
        convert(upstream, gpr, old)
        if new.stat().st_size != len(words) * 2 or digest(new) != digest(old):
            raise ValueError('upstream decoder disagrees on even, non-eight-aligned RGGB14')



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sdk', required=True, type=Path)
    parser.add_argument('--upstream-sdk', type=Path, help='also cross-read newly written GPRs')
    args = parser.parse_args()
    tests = Path(__file__).resolve().parent
    reference = json.loads((tests/'fixtures/legacy_gpr_hashes.json').read_text())
    for item in reference['samples']:
        source = tests.parent/'data/samples'/item['path']
        if digest(source) != item['input_sha256']:
            raise ValueError(f'camera fixture changed: {source}')
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            raw = work/'decoded.raw'
            convert(args.sdk, source, raw)
            if raw.stat().st_size != item['bytes'] or digest(raw) != item['raw_sha256']:
                raise ValueError(f'legacy Bayer decode changed: {source}')
            if args.upstream_sdk:
                dng, gpr = work/'editable.dng', work/'new.gpr'
                convert(args.sdk, source, dng)
                convert(args.sdk, dng, gpr)
                current, previous = work/'current.raw', work/'previous.raw'
                convert(args.sdk, gpr, current)
                convert(args.upstream_sdk, gpr, previous)
                if current.stat().st_size != item['bytes'] or digest(current) != digest(previous):
                    raise ValueError(f'upstream decoder disagrees on new GPR: {source}')
        print('Passed', item['path'])
    if args.upstream_sdk:
        check_even_height(args.sdk, args.upstream_sdk)


if __name__ == '__main__':
    main()
