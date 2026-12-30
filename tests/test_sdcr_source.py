# SPDX-License-Identifier: AGPL-3.0-or-later
from pathlib import Path
import tempfile
import unittest
from zipfile import ZipFile
from scripts.release_sdcr_installer import (
    IMAGE, INFO, KERNEL, LEGACY_REV, PATCH, REPO, RESCUE, STOCK_KERNEL, digest, recovery_header,
    resolve_source, verify_assets,
)


class SourceSelection(unittest.TestCase):
    def test_latest_release_wins_even_after_a_page_of_previews(self):
        preview = {'draft': False, 'prerelease': True}
        release = {'draft': False, 'prerelease': False, 'tag_name': 'v1.2.3'}
        responses = {
            f'{REPO}/releases?per_page=100&page=1': [preview] * 100,
            f'{REPO}/releases?per_page=100&page=2': [release],
            f'{REPO}/releases/latest': release,
            f'{REPO}/commits/refs/tags/v1.2.3': {'sha': 'a' * 40},
        }
        self.assertEqual(resolve_source(responses.__getitem__), (release, 'a' * 40))

    def test_no_stable_release_tracks_the_remote_head_each_time(self):
        responses = {f'{REPO}/releases?per_page=100&page=1': []}
        for head in ('b' * 40, 'c' * 40):
            responses[f'{REPO}/commits/main'] = {'sha': head}
            self.assertEqual(resolve_source(responses.__getitem__), (None, head))
            responses[f'{REPO}/releases?per_page=100&page=1'] = [{'draft': True, 'prerelease': False}]

    def test_failed_release_lookup_does_not_authorize_source_build(self):
        def unavailable(path):
            if '/releases?' in path:
                raise ConnectionError('release service unavailable')
            self.fail('unexpected fallback: ' + path)
        with self.assertRaises(ConnectionError):
            resolve_source(unavailable)

    def test_invalid_remote_identity_is_not_a_checkout(self):
        responses = {f'{REPO}/releases?per_page=100&page=1': [], f'{REPO}/commits/main': {'sha': 'main'}}
        with self.assertRaises(ValueError):
            resolve_source(responses.__getitem__)


class RecoveryPair(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.directory = Path(tmp.name)
        self.revision = 'b' * 40
        (self.directory / IMAGE).write_bytes(b'SDCR rootfs')
        (self.directory / PATCH).write_bytes(b'selector')
        self.image = b'\x27\x05\x19\x56' + bytes(8) + (4).to_bytes(4, 'big') + bytes(48)
        (self.directory / KERNEL).write_bytes(self.image + b'SDCR')
        (self.directory / STOCK_KERNEL).write_bytes(self.image + b'FiiO')

    def metadata(self, **overrides):
        info = {
            'SOURCE_COMMIT': self.revision, 'FIRMWARE_TAG': '2.73',
            'NAND_PROFILES_SHA256': 'd' * 64,
            'RECOVERY_NAND_IDS': '0b12,e5b2', 'MAIN_NAND_IDS': '0b12',
            'STOCK_RECOVERY_SHA256': 'c' * 64, 'STOCK_RECOVERY_SIZE': 12345,
            'SDCR_KERNEL_SHA256': digest(self.directory / KERNEL),
            'RECOVERY_KERNEL_SHA256': digest(self.directory / STOCK_KERNEL),
            'SELECTOR_SHA256': digest(self.directory / PATCH), 'SELECTOR_SIZE': 8,
        }
        info.update(overrides)
        (self.directory / INFO).write_text(''.join(f'{key}={value}\n' for key, value in info.items()))
        names = (IMAGE, PATCH, INFO, KERNEL, STOCK_KERNEL)
        sums = ''.join(f'{digest(self.directory / name)}  {name}\n' for name in names)
        (self.directory / 'SHA256SUMS').write_text(sums)
        return {name: 'sha256:' + digest(self.directory / name) for name in (*names, 'SHA256SUMS')}

    def test_kernel_lists_are_bound_to_the_checked_out_profiles(self):
        table = self.directory / 'nand_profiles.h'
        table.write_text('NAND(0x0b12, 128, 8, 4, 0x8000, 2, 0)\n'
                         'NAND(0xe5b2, 128, 8, 3, 0x00d4, 2, 0)\n')
        self.metadata(NAND_PROFILES_SHA256=digest(table))
        header = recovery_header(self.directory, self.revision, table)
        self.assertIn('#define RECOVERY_NAND_IDS "0b12,e5b2"', header)
        self.assertIn('#define MAIN_NAND_IDS "0b12"', header)
        self.metadata(NAND_PROFILES_SHA256=digest(table), MAIN_NAND_IDS='0b12,ffff')
        with self.assertRaisesRegex(ValueError, 'Unreviewed ID'):
            recovery_header(self.directory, self.revision, table)
        table.write_text(table.read_text() + 'NAND(0xffff, 128, 8, 4, 0x8000, 2, 0)\n')
        with self.assertRaisesRegex(ValueError, 'source does not match'):
            recovery_header(self.directory, self.revision, table)

    def test_malformed_kernel_lists_and_forged_legacy_release(self):
        for key in ('MAIN_NAND_IDS', 'RECOVERY_NAND_IDS'):
            for ids in ('', '0b12,0b12', '0B12', '0b12,', '0b12"'):
                with self.subTest(key=key, ids=ids):
                    self.metadata(SOURCE_COMMIT=LEGACY_REV, **{key: ids})
                    with self.assertRaisesRegex(ValueError, key):
                        verify_assets(self.directory, LEGACY_REV)

    def test_release_binds_both_kernel_roles(self):
        github = self.metadata()
        _, hashes = verify_assets(self.directory, self.revision, github)
        self.assertNotEqual(hashes[KERNEL], hashes[STOCK_KERNEL])
        self.metadata(RECOVERY_KERNEL_SHA256=hashes[KERNEL], SDCR_KERNEL_SHA256=hashes[STOCK_KERNEL])
        with self.assertRaisesRegex(ValueError, 'kernel identities'):
            verify_assets(self.directory, self.revision)

    def test_recomputed_local_checksums_cannot_replace_published_kernel(self):
        github = self.metadata()
        (self.directory / KERNEL).write_bytes(self.image + b'edit')
        self.metadata()
        with self.assertRaisesRegex(ValueError, 'GitHub digest mismatch'):
            verify_assets(self.directory, self.revision, github)

    def test_incomplete_or_unpaired_images_are_not_packaged(self):
        for kernel in (self.image + b'FiiO', self.image + b'cut', bytes(68)):
            with self.subTest(kernel=kernel):
                (self.directory / KERNEL).write_bytes(kernel)
                self.metadata()
                with self.assertRaises(ValueError):
                    verify_assets(self.directory, self.revision)

    def test_release_rescue_must_match_the_build_even_with_a_valid_checksum(self):
        boot = self.directory / 'stock-boot.bin'
        boot.write_bytes(b'factory')
        root = self.directory / 'stock-recovery.squashfs'
        root.write_bytes(b'original recovery')
        archive = self.directory / RESCUE
        checksum = self.directory / (RESCUE + '.sha256')
        profiles = self.directory / 'nand_profiles.h'
        profiles.write_bytes(b'current NAND profiles')
        for revision, ota, image in [('b', 'a', boot), ('c', 'a', boot), ('b', 'd', boot), ('b', 'a', root)]:
            with self.subTest(revision=revision, ota=ota, image=image.name):
                github = self.metadata(OTA_SHA256='a' * 64, STOCK_SPL_SHA256=digest(boot),
                                       STOCK_RECOVERY_SHA256=digest(root), NAND_PROFILES_SHA256=digest(profiles))
                with ZipFile(archive, 'w') as kit:
                    kit.writestr('sources.txt', f'SDCR: https://github.com/{REPO}/tree/{revision * 40}\n'
                                                f'OTA SHA-256: {ota * 64}\n')
                    kit.write(profiles, 'spl/nand_profiles.h')
                    kit.write(self.directory / STOCK_KERNEL, STOCK_KERNEL)
                    kit.write(root, root.name)
                    kit.write(image, boot.name)
                checksum.write_text(f'{digest(archive)}  {RESCUE}\n')
                for file in (archive, checksum):
                    github[file.name] = 'sha256:' + digest(file)
                if (revision, ota, image) == ('b', 'a', boot):
                    _, hashes = verify_assets(self.directory, self.revision, github, rescue=True)
                    self.assertEqual(hashes[RESCUE], digest(archive))
                    wrong = self.metadata(OTA_SHA256='a' * 64, STOCK_SPL_SHA256=digest(boot),
                                          STOCK_RECOVERY_SHA256=digest(root))
                    wrong.update({f.name: github[f.name] for f in (archive, checksum)})
                    with self.assertRaisesRegex(ValueError, 'NAND profiles'):
                        verify_assets(self.directory, self.revision, wrong, rescue=True)
                    github.update(self.metadata(OTA_SHA256='a' * 64, STOCK_SPL_SHA256=digest(boot),
                                                STOCK_RECOVERY_SHA256=digest(root),
                                                NAND_PROFILES_SHA256=digest(profiles)))
                    checksum.write_text(f'{"e" * 64}  {RESCUE}\n')
                    with self.assertRaisesRegex(ValueError, 'checksum mismatch'):
                        verify_assets(self.directory, self.revision, rescue=True)
                else:
                    reason = 'Wrong rescue image' if image == root else 'does not match SDCR revision and OTA'
                    with self.assertRaisesRegex(ValueError, reason):
                        verify_assets(self.directory, self.revision, github, rescue=True)

    def test_invalid_stock_backup_pin_is_rejected(self):
        self.metadata(STOCK_RECOVERY_SIZE=25 << 20)
        with self.assertRaisesRegex(ValueError, 'stock Recovery identity'):
            verify_assets(self.directory, self.revision)
