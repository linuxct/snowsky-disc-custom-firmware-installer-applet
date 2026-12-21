# SPDX-License-Identifier: AGPL-3.0-or-later
"""Supply only the minimal installer's fixed stock Recovery, never a custom image."""
from hashlib import file_digest
from pathlib import Path
import re
import subprocess
import sys
import tempfile


BUILD = Path('.build')
STOCK = BUILD / 'stock-recovery.squashfs'
TAG = '2.73'
VERSION = 18
ZIP = 'SNOWSKY_DISC_update_20261216_v273.zip'
ZIP_SHA = 'cc75c060eb98621f8754c0413e037420b20b49df201f507476dab5ab293640c0'
TOOLS = '74e5a396e4f9549690f649af49b3f7007b913ab1'


def digest(path):
    with path.open('rb') as f:
        return file_digest(f, 'sha256').hexdigest()


def fetch(work):
    # The firmware archive owns the manifest parser and per-chunk verifier.
    subprocess.run(['bash', 'scripts/archive.sh', TOOLS, 'scripts'], check=True)
    sys.path.insert(0, str(BUILD / 'scripts'))
    from archive_ota import decrypt_component
    from fiio_extract_rootfs import safe_extract_zip

    archive = work / ZIP
    url = f'https://github.com/linuxct/snowsky-disc-firmware-archive/releases/download/{TAG}/{ZIP}'
    subprocess.run(['curl', '-fsSL', '--proto', '=https', '--max-filesize', str(128 << 20),
                    '--max-time', '300', url, '-o', archive], check=True)
    if digest(archive) != ZIP_SHA:
        raise ValueError('Minimal installer OTA SHA-256 mismatch')
    source = work / 'source'
    source.mkdir()
    safe_extract_zip(archive, source)
    return decrypt_component(source / 'recovery' / f'ota_v{VERSION}', work / 'verified', VERSION)


def prepare():
    header = Path('src/session.h').read_text()
    expected = re.search(r'^#define STOCK_SHA "([0-9a-f]{64})"$', header, re.M)[1]
    # A source build of SDCR has already verified the original filesystem.
    # A newer firmware may carry a different Recovery; never relax the pin.
    for path in [STOCK, *BUILD.glob('sdcr-*/.build/stock-recovery.squashfs')]:
        if path.is_file() and digest(path) == expected:
            print(f'Reusing verified Recovery v{VERSION}: {path}')
            if path != STOCK:
                subprocess.run(['cp', '--reflink=auto', path, STOCK], check=True)
            break
    else:
        with tempfile.TemporaryDirectory(dir=BUILD) as tmp:
            image = fetch(Path(tmp))
            if digest(image) != expected:
                raise ValueError('Stock Recovery does not match the installer backup identity')
            image.replace(STOCK)
    (BUILD / 'build-info.txt').write_text(
        f'RECOVERY_VERSION={VERSION}\nRECOVERY_SHA256={expected}\nFIRMWARE_TAG={TAG}\n')


if __name__ == '__main__':
    prepare()
