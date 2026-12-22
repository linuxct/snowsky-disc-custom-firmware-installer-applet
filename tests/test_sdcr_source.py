# SPDX-License-Identifier: AGPL-3.0-or-later
import unittest
from scripts.release_sdcr_installer import REPO, resolve_source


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
