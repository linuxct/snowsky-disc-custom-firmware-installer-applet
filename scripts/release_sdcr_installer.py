# SPDX-License-Identifier: AGPL-3.0-or-later
"""Package the installer with one verified SDCR release or build unpublished SDCR."""
import argparse
from hashlib import file_digest
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
from zipfile import ZipFile


REPO = 'linuxct/snowsky-disc-custom-recovery'
ARCHIVE = 'linuxct/snowsky-disc-firmware-archive'
IMAGE = 'recovery-rootfs.squashfs'
KERNEL = 'recovery-kernel.bin'
STOCK_KERNEL = 'stock-recovery-kernel.bin'
IMAGES = (IMAGE, KERNEL)
PATCH = 'custom-spl-patch.bin'
INFO = 'build-info.txt'
# The stock kernel is a build-time identity and part of PC rescue, not a player payload.
ASSETS = (*IMAGES, STOCK_KERNEL, PATCH, INFO, 'SHA256SUMS')
RESCUE = 'sdcr-rescue.zip'
RESCUE_FILES = (RESCUE, RESCUE + '.sha256')
APP = 'disc-custom-firmware-installer'
OUTPUT = Path('.build')
# v0.2.1 predates per-kernel lists. Its reviewed 2.73 kernels covered the
# full profile table. Bind that exception to the published asset manifest.
LEGACY_REV = '3913a01f0a2bfc72b79fdacbf9813fe15913a562'
LEGACY_SUMS = '49c7bb1d9c145a63657a0cfb8a357d21ecdce7fb3d3120e75a316537755faeec'
KERNEL_LISTS = ('RECOVERY_NAND_IDS', 'MAIN_NAND_IDS')


def digest(path):
    with path.open('rb') as f:
        return file_digest(f, 'sha256').hexdigest()


def api(path):
    return json.loads(subprocess.check_output(['gh', 'api', f'repos/{path}']))


def resolve_source(fetch=api):
    # A failed lookup isn't evidence of an empty release list. Consult main
    # only after every page has been checked for a published stable release.
    page = 1
    release = None
    while True:
        entries = fetch(f'{REPO}/releases?per_page=100&page={page}')
        if not isinstance(entries, list):
            raise ValueError('Invalid SDCR release list')
        if any(not entry['draft'] and not entry['prerelease'] for entry in entries):
            release = fetch(f'{REPO}/releases/latest')
            if release['draft'] or release['prerelease'] or not re.fullmatch(r'v\d+\.\d+\.\d+', release['tag_name']):
                raise ValueError('Expected a stable SDCR version tag')
            break
        if len(entries) < 100:
            break
        page += 1
    ref = 'refs/tags/' + release['tag_name'] if release else 'main'
    revision = fetch(f'{REPO}/commits/{ref}')['sha']
    if not re.fullmatch('[0-9a-f]{40}', revision):
        raise ValueError('Invalid SDCR commit')
    return release, revision


def verify_rescue(directory, info, sha):
    if (directory / (RESCUE + '.sha256')).read_text().splitlines() != [f'{sha}  {RESCUE}']:
        raise ValueError('Rescue ZIP checksum mismatch')
    # A valid kit from a different release is not a match for this installer.
    with ZipFile(directory / RESCUE) as kit:
        sources = kit.read('sources.txt').decode().splitlines()
        if (f'SDCR: https://github.com/{REPO}/tree/{info["SOURCE_COMMIT"]}' not in sources or
                f'OTA SHA-256: {info["OTA_SHA256"]}' not in sources):
            raise ValueError('Rescue kit does not match SDCR revision and OTA')
        with kit.open('spl/nand_profiles.h') as profiles:
            if file_digest(profiles, 'sha256').hexdigest() != info['NAND_PROFILES_SHA256']:
                raise ValueError('Rescue NAND profiles do not match SDCR')
        for name, key in (('stock-boot.bin', 'STOCK_SPL_SHA256'),
                          (STOCK_KERNEL, 'RECOVERY_KERNEL_SHA256'),
                          ('stock-recovery.squashfs', 'STOCK_RECOVERY_SHA256')):
            with kit.open(name) as image:
                if file_digest(image, 'sha256').hexdigest() != info[key]:
                    raise ValueError(f'Wrong rescue image: {name}')


def verify_assets(directory, revision, github=None, *, rescue=False):
    names = ASSETS + RESCUE_FILES if rescue else ASSETS
    hashes = {name: digest(directory / name) for name in names}
    if github is not None:
        for name, sha in hashes.items():
            if github[name] != 'sha256:' + sha:
                raise ValueError(f'GitHub digest mismatch: {name}')
    expected = {f'{hashes[name]}  {name}' for name in ASSETS if name != 'SHA256SUMS'}
    if sorted((directory / 'SHA256SUMS').read_text().splitlines()) != sorted(expected):
        raise ValueError('SDCR SHA256SUMS mismatch')
    lines = (directory / INFO).read_text().splitlines()
    info = dict(line.split('=', 1) for line in lines)
    if len(info) != len(lines) or info['SOURCE_COMMIT'] != revision:
        raise ValueError('SDCR build metadata does not match the selected commit')
    if not re.fullmatch('[0-9a-f]{64}', info.get('NAND_PROFILES_SHA256', '')):
        raise ValueError('Missing SDCR NAND profiles')
    if revision != LEGACY_REV or hashes['SHA256SUMS'] != LEGACY_SUMS:
        for key in KERNEL_LISTS:
            ids = info.get(key, '').split(',')
            if len(set(ids)) != len(ids) or not all(re.fullmatch('[0-9a-f]{4}', chip) for chip in ids):
                raise ValueError(f'Invalid SDCR {key}')
    if not re.fullmatch(r'[0-9]+\.[0-9]{2}', info['FIRMWARE_TAG']):
        raise ValueError('Invalid SDCR firmware version')
    if not 0 < (directory / IMAGE).stat().st_size <= 24 << 20:
        raise ValueError('Invalid SDCR image size')
    if not re.fullmatch('[0-9a-f]{64}', info['STOCK_RECOVERY_SHA256']) or not 0 < int(info['STOCK_RECOVERY_SIZE']) <= 24 << 20:
        raise ValueError('Invalid stock Recovery identity')
    if (info['RECOVERY_KERNEL_SHA256'] != hashes[STOCK_KERNEL] or
            info['SDCR_KERNEL_SHA256'] != hashes[KERNEL] or hashes[KERNEL] == hashes[STOCK_KERNEL]):
        raise ValueError('Invalid Recovery kernel identities')
    kernel_size = (directory / STOCK_KERNEL).stat().st_size
    if not 64 < kernel_size <= 8 << 20 or (directory / KERNEL).stat().st_size != kernel_size:
        raise ValueError('Invalid Recovery kernel sizes')
    for name in (KERNEL, STOCK_KERNEL):
        with (directory / name).open('rb') as f:
            header = f.read(64)
        if header[:4] != b'\x27\x05\x19\x56' or int.from_bytes(header[12:16], 'big') != kernel_size - 64:
            raise ValueError(f'Invalid Recovery uImage: {name}')
    if info['SELECTOR_SHA256'] != hashes[PATCH] or int(info['SELECTOR_SIZE']) != (directory / PATCH).stat().st_size:
        raise ValueError('Invalid SDCR patch')
    if rescue:
        verify_rescue(directory, info, hashes[RESCUE])
    return info, hashes


def recovery_header(directory, revision, profiles):
    info, hashes = verify_assets(directory, revision)
    if digest(profiles) != info['NAND_PROFILES_SHA256']:
        raise ValueError('SDCR source does not match release NAND profiles')
    reviewed = re.findall(r'^NAND\(0x([0-9a-f]{4}),', profiles.read_text(), re.M)
    if not reviewed or len(reviewed) != len(set(reviewed)):
        raise ValueError('Invalid SDCR NAND profiles')
    header = ''
    for key in KERNEL_LISTS:
        ids = info.get(key, ','.join(reviewed))
        if set(ids.split(',')) - set(reviewed):
            raise ValueError(f'Unreviewed ID in {key}')
        header += f'#define {key} "{ids}"\n'
    return (header + f'#define PACKAGED_RECOVERY_SHA "{hashes[IMAGE]}"\n'
            f'#define PACKAGED_RECOVERY_SIZE {(directory / IMAGE).stat().st_size}u\n'
            f'#define PACKAGED_KERNEL_SHA "{hashes[KERNEL]}"\n'
            f'#define PACKAGED_KERNEL_SIZE {(directory / KERNEL).stat().st_size}u\n'
            f'#define STOCK_KERNEL_SHA "{hashes[STOCK_KERNEL]}"\n'
            f'#define STOCK_SHA "{info["STOCK_RECOVERY_SHA256"]}"\n'
            f'#define STOCK_SIZE {int(info["STOCK_RECOVERY_SIZE"])}u\n')


def download(release, directory, names):
    wanted = {a['name']: a['digest'] for a in release['assets'] if a['name'] in names and a['state'] == 'uploaded'}
    if set(wanted) != set(names):
        raise ValueError('Incomplete SDCR release')
    cmd = ['gh', 'release', 'download', release['tag_name'], '--repo', REPO, '--dir', directory]
    for name in names:
        cmd.extend(['--pattern', name])
    subprocess.run(cmd, check=True)
    return wanted


def package(work, revision, tag, github, local):
    src = Path(f'.build/sdcr-{revision}')
    # A new staging area prevents old ZIP contents or mtimes winning when
    # the selected release changes, even when switching back from main.
    out = work / 'applet'
    target = '_sdcr-package' if local == 'sdcr' else '_sdcr-check'
    make = ['make', f'-j{min(os.cpu_count() or 1, 8)}', target, f'SDCR_REV={revision}', f'OUT={out}']
    if tag:
        print(f'Using SDCR {tag} ({revision})', flush=True)
        assets = work
        _, hashes = verify_assets(assets, revision, github, rescue=local != 'sdcr')
        make.append(f'SDCR_RELEASE={assets}')
    else:
        print(f'No stable SDCR release; building {revision}', flush=True)
        assets = src / '.build/dist'
        ota_file = work / 'ota.json'
        ota_file.write_text(json.dumps(api(f'{ARCHIVE}/releases/latest')))
        make.extend(['SDCR_RELEASE=', f'OTA_RELEASE_JSON={ota_file}', f'GITHUB_SHA={revision}'])
        make.append(f'BUILD_RESCUE={int(not local)}')

    env = os.environ.copy()
    for name in ('GH_TOKEN', 'GITHUB_TOKEN', 'MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES'):
        env.pop(name, None)
    subprocess.run(make, env=env, check=True)
    if not tag:
        _, hashes = verify_assets(assets, revision, rescue=not local)
    for name in IMAGES:
        if digest(out / 'card' / APP / name) != hashes[name]:
            raise ValueError(f'Installer did not package the selected {name}')

    if local == 'sdcr-test':
        previews = OUTPUT / 'sdcr'
        previews.mkdir(exist_ok=True)
        for frame in out.glob('*.ppm'):
            frame.replace(previews / frame.name)
    if not local:
        for name in RESCUE_FILES:
            (assets / name).replace(OUTPUT / name)
    for name in (f'{APP}.zip', f'{APP}.zip.sha256'):
        (out / name).replace(OUTPUT / name)
    (OUTPUT / 'sdcr-build-info.txt').write_text(
        f'SDCR_REF={tag or revision}\nSDCR_ROOTFS_SHA256={hashes[IMAGE]}\n' + (assets / INFO).read_text())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--local', choices=('sdcr', 'sdcr-test'))
    parser.add_argument('--header', nargs=2, metavar=('DIRECTORY', 'REVISION'))
    args = parser.parse_args()
    if args.header:
        print(recovery_header(Path(args.header[0]), args.header[1], Path('spl/nand_profiles.h')), end='')
        raise SystemExit
    release, revision = resolve_source()
    tag = release['tag_name'] if release else None
    OUTPUT.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUTPUT) as tmp:
        work = Path(tmp).resolve()
        names = ASSETS if args.local == 'sdcr' else ASSETS + RESCUE_FILES
        github = download(release, work, names) if release else None
        package(work, revision, tag, github, args.local)
