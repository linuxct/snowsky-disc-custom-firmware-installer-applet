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


REPO = 'linuxct/snowsky-disc-custom-recovery'
ARCHIVE = 'linuxct/snowsky-disc-firmware-archive'
IMAGE = 'recovery-rootfs.squashfs'
PATCH = 'custom-spl-patch.bin'
INFO = 'build-info.txt'
ASSETS = (IMAGE, PATCH, INFO, 'SHA256SUMS')
APP = 'disc-custom-firmware-installer'
OUTPUT = Path('.build/sdcr-release')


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


def verify_assets(directory, revision, github=None):
    hashes = {name: digest(directory / name) for name in ASSETS}
    if github is not None:
        for name, sha in hashes.items():
            if github[name] != 'sha256:' + sha:
                raise ValueError(f'GitHub digest mismatch: {name}')
    expected = {f'{hashes[name]}  {name}' for name in (IMAGE, PATCH, INFO)}
    if sorted((directory / 'SHA256SUMS').read_text().splitlines()) != sorted(expected):
        raise ValueError('SDCR SHA256SUMS mismatch')
    lines = (directory / INFO).read_text().splitlines()
    info = dict(line.split('=', 1) for line in lines)
    if len(info) != len(lines) or info['SOURCE_COMMIT'] != revision:
        raise ValueError('SDCR build metadata does not match the selected commit')
    if not re.fullmatch(r'[0-9]+\.[0-9]{2}', info['FIRMWARE_TAG']):
        raise ValueError('Invalid SDCR firmware version')
    if not 0 < (directory / IMAGE).stat().st_size <= 24 << 20:
        raise ValueError('Invalid SDCR image size')
    if info['SELECTOR_SHA256'] != hashes[PATCH] or int(info['SELECTOR_SIZE']) != (directory / PATCH).stat().st_size:
        raise ValueError('Invalid SDCR patch')
    return info, hashes[IMAGE]


def download(release, directory):
    wanted = {a['name']: a['digest'] for a in release['assets'] if a['name'] in ASSETS and a['state'] == 'uploaded'}
    if set(wanted) != set(ASSETS):
        raise ValueError('Incomplete SDCR release')
    cmd = ['gh', 'release', 'download', release['tag_name'], '--repo', REPO, '--dir', directory]
    for name in ASSETS:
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
        _, image_sha = verify_assets(assets, revision, github)
        make.append(f'SDCR_IMAGE={assets / IMAGE}')
    else:
        print(f'No stable SDCR release; building {revision}', flush=True)
        assets = src / '.build/dist'
        ota_file = work / 'ota.json'
        ota_file.write_text(json.dumps(api(f'{ARCHIVE}/releases/latest')))
        make.extend(['SDCR_IMAGE=', f'OTA_RELEASE_JSON={ota_file}', f'GITHUB_SHA={revision}'])

    env = os.environ.copy()
    for name in ('GH_TOKEN', 'GITHUB_TOKEN', 'MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES'):
        env.pop(name, None)
    subprocess.run(make, env=env, check=True)
    if not tag:
        _, image_sha = verify_assets(assets, revision)
    if digest(out / 'card' / APP / IMAGE) != image_sha:
        raise ValueError('Installer did not package the selected SDCR')

    dest = Path('.build/sdcr') if local else OUTPUT
    dest.mkdir(parents=True, exist_ok=True)
    if local:
        for frame in out.glob('*.ppm'):
            frame.replace(dest / frame.name)
    archive = dest / (f'{APP}.zip' if local else f'{APP}-sdcr.zip')
    (out / f'{APP}.zip').replace(archive)
    archive.with_suffix('.zip.sha256').write_text(f'{digest(archive)}  {archive.name}\n')
    (dest / 'sdcr-build-info.txt').write_text(
        f'SDCR_REF={tag or revision}\nSDCR_ROOTFS_SHA256={image_sha}\n' + (assets / INFO).read_text())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--local', choices=('sdcr', 'sdcr-test'))
    args = parser.parse_args()
    release, revision = resolve_source()
    tag = release['tag_name'] if release else None
    Path('.build').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir='.build') as tmp:
        work = Path(tmp).resolve()
        github = download(release, work) if release else None
        package(work, revision, tag, github, args.local)
