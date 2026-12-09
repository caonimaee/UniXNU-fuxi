#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/fuxi-camss/libFuxiCamss.a for Xiaomi 13 (fuxi, SM8550) on V57AP iOS 27 (24A446).

Combines:
  - drivers/QcomCamss/QcomCamss.cpp: stage 1 CAMSS probe (CAMCC titan_top_gdsc, the five
    cam_cc_csiphyN_clk branches, CSIPHY reset and hardware version) for boot argument cam=1/2
  - package/CamProbe.cpp: sheng_camera_probe(), the board entry LegacyDisplayProbe.cpp calls
"""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path.cwd().resolve()
DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or Path(__file__).resolve().parents[1]).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))

from kernel_target import ARCH, IOS_VERSION, TRIPLE  # noqa: E402

BUILD = os.environ.get('UNIXNU_IPSW_BUILD') or '24A446'
if ARCH != 'arm64e' or IOS_VERSION.split('.')[0] != '27' or BUILD != '24A446':
    raise SystemExit(f'fuxi camera builder supports arm64e iOS 27 (24A446), got {ARCH} {IOS_VERSION} {BUILD}')

OUT = ROOT / 'build/fuxi-camss'
OUT.mkdir(parents=True, exist_ok=True)
OBJ = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'

REQUIRED_EXPORTS = {'_qcom_camss_probe', '_sheng_camera_probe', '_native_cam_stats'}
ALLOWED_IMPORTS = {
    '_IOLog',
    '_IODelay',
    '_IOSleep',
    '_PE_parse_boot_argn',
    '_kernel_thread_start',
    '_thread_deallocate',
    '_thread_terminate',
    '_thread_set_thread_name',
    '_current_thread',
    '___stack_chk_guard',
    '___stack_chk_fail',
}


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def compile_from_record(rec, src, dst, extra=(), is_cpp=True):
    cmd, args, i = [], rec['arguments'], 0
    while i < len(args):
        value = args[i]
        if value == rec['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MJ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += ['-Os', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-mgeneral-regs-only']
    if is_cpp:
        cmd += ['-Wno-c99-designator', '-Wno-reorder-init-list',
                '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
                '-Wno-reserved-identifier', '-Wno-pre-c11-compat']
    cmd += ['-I', str(ROOT / '.cache/xnu-work/osfmk'), *[str(x) for x in extra]]
    subprocess.run([str(x) for x in cmd], cwd=rec['directory'], check=True)


def symbols(mode, archive):
    out = run(['xcrun', 'nm', mode, '--extern-only', str(archive)], text=True)
    return {line.split()[-1] for line in out.splitlines() if line.strip() and not line.endswith(':')}


def main():
    record_path = OBJ / 'iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not record_path.is_file():
        raise SystemExit(f'XNU C++ compile record missing: {record_path}')
    cxx_rec = json.loads(record_path.read_text().strip().rstrip(','))

    pkg = DEVICE / 'package'
    units = [
        (DEVICE / 'drivers/QcomCamss/QcomCamss.cpp', OUT / 'QcomCamss.o'),
        (pkg / 'CamProbe.cpp', OUT / 'CamProbe.o'),
    ]
    for src, obj in units:
        if not src.is_file():
            raise SystemExit(f'missing source unit: {src}')
        compile_from_record(cxx_rec, src, obj, extra=['-I', str(pkg)], is_cpp=True)

    archive = OUT / 'libFuxiCamss.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *[d for _, d in units]])

    defined = symbols('--defined-only', archive)
    external = symbols('--undefined-only', archive) - defined
    missing = REQUIRED_EXPORTS - defined
    if missing:
        raise SystemExit(f'Missing QcomCamss exports: {sorted(missing)}')
    unexpected = external - ALLOWED_IMPORTS
    if unexpected:
        raise SystemExit(f'Unexpected external XNU imports in libFuxiCamss.a: {sorted(unexpected)}')

    report = {
        'soc': 'SM8550',
        'archive_sha256': sha(archive),
        'external_imports': sorted(external),
        'public_exports': sorted(REQUIRED_EXPORTS),
        'source_sha256': {str(src): sha(src) for src, _ in units},
        'builder_sha256': sha(Path(__file__).resolve()),
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'Built fuxi QcomCamss archive ({len(units)} units, {len(external)} XNU imports, '
          f'sha256 {report["archive_sha256"][:16]}...)')


if __name__ == '__main__':
    main()
