#!/usr/bin/env python3
import os
import subprocess
import sys
from pathlib import Path

_SELF_ROOT = Path(__file__).resolve().parents[1]
_DEFAULT_REPO = _SELF_ROOT if (_SELF_ROOT / 'arch').is_dir() else _SELF_ROOT.parent / 'hakios'
REPO = Path(os.environ.get('HAKIOS_REPO', _DEFAULT_REPO))
BASE = REPO.parent
IOS = Path(os.environ.get('IOS_DIR', BASE / 'ios27'))
KERNEL = Path(os.environ.get(
    'HAKIOS_KERNEL',
    BASE / 'xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837',
))
SYSTEM = IOS / 'system27-prune.apfs'
ROOT = IOS / 'root26-darwin.apfs'
CHUNK = 512 * 1024 * 1024  # 512 MiB per upload chunk so disk temp usage stays tiny
TMP_CHUNK = Path('/tmp/sys27_chunk.apfs')

sys.path.insert(0, str(REPO / 'tools'))
import identity  # noqa: E402


def fb(*args, timeout=600):
    cmd = ['fastboot', '-s', 'xnuloader'] + list(args)
    print('+', ' '.join(cmd), flush=True)
    return subprocess.run(cmd, check=True, timeout=timeout)


def stream_system():
    total = SYSTEM.stat().st_size
    offset = 0
    idx = 0
    try:
        with SYSTEM.open('rb') as src:
            while offset < total:
                part_len = min(CHUNK, total - offset)
                print(f'Staging system27 chunk {idx} ({offset}/{total}, {part_len} bytes)...', flush=True)
                with TMP_CHUNK.open('wb') as out:
                    rem = part_len
                    while rem > 0:
                        buf = src.read(min(rem, 16 * 1024 * 1024))
                        out.write(buf)
                        rem -= len(buf)
                fb('oem', 'ramdisk' if idx == 0 else 'ramdisk', *([] if idx == 0 else ['append']), timeout=30)
                fb('stage', str(TMP_CHUNK), timeout=300)
                TMP_CHUNK.unlink(missing_ok=True)
                offset += part_len
                idx += 1
    finally:
        TMP_CHUNK.unlink(missing_ok=True)


def main():
    import argparse
    p = argparse.ArgumentParser()
    p.add_argument('--gpu', type=int, default=1)
    p.add_argument('--metal', type=int, default=0)
    p.add_argument('--wifi', type=int, default=0)
    p.add_argument('--fast', action='store_true', help='Reuse already-staged system27 RAM disk')
    p.add_argument('--build-only', action='store_true', help='Build payload and split files without invoking fastboot')
    p.add_argument('--seed', default='', help='Explicit 64-bit hex identity seed')
    p.add_argument('--extra', default='')
    args = p.parse_args()

    if args.seed:
        seed = int(args.seed, 16)
    else:
        try:
            seed = identity.seed_of('veux')
        except OSError:
            seed = 0x537d8ec0ab9ba26d
    cmdline = (
        f'bootcpu=7 cpus=8 cpufreq=1 buttons=1 '
        f'gpu={args.gpu} metal={args.metal} wifi={args.wifi} '
        f'adsp=0 haptic=0 sound=0 cam=0 touchscreen=1 '
        f'launchd_unsecure_cache=1 loader_return_after=0 '
        f'identity={seed:016x}'
    )
    if args.extra:
        cmdline += ' ' + args.extra
    run_bin = IOS / 'run27-veux.bin'
    subprocess.run([
        sys.executable, str(REPO / 'arch/arm64/boot/mkpayload.py'),
        '-o', str(run_bin),
        f'kernel={KERNEL}',
        f'ramdisk={ROOT}',
        '--cmdline', cmdline,
    ], check=True)
    if args.build_only:
        print(f'Built {run_bin} (gpu={args.gpu} metal={args.metal} wifi={args.wifi})')
        return
    if not args.fast:
        fb('getvar', 'product', timeout=30)
        fb('getvar', 'board', timeout=10)
        stream_system()
    else:
        fb('getvar', 'product', timeout=15)
    fb('stage', str(run_bin), timeout=180)
    fb('oem', 'run', timeout=30)
    print(f'Darwin 27 boot started (gpu={args.gpu} metal={args.metal} wifi={args.wifi})! Use fastboot -s xnuloader oem log / oem screenshot.')


if __name__ == '__main__':
    main()
