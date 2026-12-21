# SPDX-License-Identifier: AGPL-3.0-or-later
"""Package the installer with one verified SDCR release or build unpublished SDCR."""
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


def latest_release():
    # A 404 can mean a missing repository or insufficient permissions. Only
    # a successful list with no stable releases permits a source build.
    stable = subprocess.check_output([
        'gh', 'api', '--paginate', f'repos/{REPO}/releases?per_page=100',
        '--jq', '.[] | select(.draft == false and .prerelease == false) | .id',
    ])
    if not stable.strip():
        return None
    release = api(f'{REPO}/releases/latest')
    if release['draft'] or release['prerelease'] or not re.fullmatch(r'v\d+\.\d+\.\d+', release['tag_name']):
        raise ValueError('Expected a stable SDCR version tag')
    return release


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


def package(work, revision, tag, github):
    src = Path(f'.build/sdcr-{revision}')
    out = work / 'applet'
    make = ['make', f'-j{min(os.cpu_count() or 1, 8)}', 'sdcr-test', f'SDCR_REV={revision}', f'OUT={out}']
    if tag:
        print(f'Using SDCR {tag} ({revision})', flush=True)
        assets = work
        info, image_sha = verify_assets(assets, revision, github)
        ota = 'tags/' + info['FIRMWARE_TAG']
        make.append(f'SDCR_IMAGE={assets / IMAGE}')
    else:
        print(f'No stable SDCR release; building {revision}', flush=True)
        assets = src / '.build/dist'
        ota = 'latest'
        make.append('SDCR_RELEASE=1')

    # Upstream tests link against the matching stock runtime. Never combine
    # a released SDCR with the runtime from a newer OTA.
    ota_file = work / 'ota.json'
    ota_file.write_text(json.dumps(api(f'{ARCHIVE}/releases/{ota}')))
    env = os.environ.copy()
    env.pop('GH_TOKEN', None)
    env.pop('GITHUB_TOKEN', None)
    env.update(GITHUB_SHA=revision, OTA_RELEASE_JSON=str(ota_file))
    subprocess.run(make, env=env, check=True)
    if not tag:
        info, image_sha = verify_assets(assets, revision)
    stock = json.loads((src / '.build/recovery/ota.json').read_text())
    for key, field in [('FIRMWARE_TAG', 'tag'), ('RECOVERY_VERSION', 'recovery_version'),
                       ('OTA_SHA256', 'ota_sha'), ('STOCK_RECOVERY_SHA256', 'stock_sha'),
                       ('RECOVERY_KERNEL_SHA256', 'kernel_sha')]:
        if info[key] != str(stock[field]):
            raise ValueError(f'SDCR disagrees with verified OTA: {key}')
    if info['SELECTOR_SHA256'] != digest(src / '.build/spl' / PATCH):
        raise ValueError('SDCR patch differs from the selected source')
    if digest(out / 'card' / APP / IMAGE) != image_sha:
        raise ValueError('Installer did not package the selected SDCR')

    archive = OUTPUT / f'{APP}-sdcr.zip'
    (out / f'{APP}.zip').replace(archive)
    archive.with_suffix('.zip.sha256').write_text(f'{digest(archive)}  {archive.name}\n')
    (OUTPUT / 'sdcr-build-info.txt').write_text(
        f'SDCR_REF={tag or revision}\nSDCR_ROOTFS_SHA256={image_sha}\n' + (assets / INFO).read_text())


if __name__ == '__main__':
    release = latest_release()
    tag = release['tag_name'] if release else None
    ref = f'refs/tags/{tag}' if tag else 'main'
    revision = api(f'{REPO}/commits/{ref}')['sha']
    if not re.fullmatch('[0-9a-f]{40}', revision):
        raise ValueError('Invalid SDCR commit')
    OUTPUT.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=OUTPUT) as tmp:
        work = Path(tmp).resolve()
        github = download(release, work) if release else None
        package(work, revision, tag, github)
