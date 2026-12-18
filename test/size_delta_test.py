#!/usr/bin/env python3
"""Host tests of scripts/size_delta.py, the release summary's image-size delta.

Each case feeds the script made-up asset lists: the previous release's as the
JSON `gh release view <tag> --json assets` prints (a file or stdin), the run's
images as files of exact sizes in a temporary dist/ directory. No gh, no
release, no network, no board.

  python3 test/size_delta_test.py [-v]
"""
import json
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SIZE_DELTA = os.path.join(HERE, '..', 'scripts', 'size_delta.py')


def make_current(root, sizes):
    """The images a run built, as files of the given sizes in root/dist/."""
    dist = os.path.join(root, 'dist')
    os.makedirs(dist, exist_ok=True)
    for name, size in sizes.items():
        with open(os.path.join(dist, name), 'wb') as f:
            f.write(b'\0' * size)
    return dist


def make_previous(root, sizes):
    """The previous release's assets, in the `gh release view --json assets`
    shape, as a file beside the images (never inside dist/)."""
    path = os.path.join(root, 'previous.json')
    assets = [{'name': name, 'size': size} for name, size in sizes.items()]
    with open(path, 'w') as f:
        json.dump({'assets': assets}, f)
    return path


def run(previous, current, *extra):
    """The script's answer on the two asset lists, as a CompletedProcess."""
    return subprocess.run(
        [sys.executable, SIZE_DELTA, '--previous', previous, '--current', current, *extra],
        capture_output=True, text=True, timeout=30)


class Growth(unittest.TestCase):
    def test_growth_over_warns(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 100000})
            dist = make_current(d, {'a-esp32.bin': 105000})
            r = run(prev, dist)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('| a-esp32.bin | 100,000 B | 105,000 B | +5,000 B (+4.9 KB) |',
                          r.stdout)
            # Over the 4 KB default: a warning naming the image and the growth.
            self.assertIn('::warning::a-esp32.bin grew 5,000 B', r.stdout)

    def test_growth_under_does_not_warn(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 100000})
            dist = make_current(d, {'a-esp32.bin': 104000})  # 4,000 B: under 4 KB
            r = run(prev, dist)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('+4,000 B', r.stdout)
            self.assertNotIn('::warning::', r.stdout)

    def test_warn_boundary(self):
        # "more than 4 KB": exactly 4,096 B does not warn, 4,097 B does.
        for delta, warns in ((4096, False), (4097, True)):
            with tempfile.TemporaryDirectory() as d:
                prev = make_previous(d, {'a-esp32.bin': 100000})
                dist = make_current(d, {'a-esp32.bin': 100000 + delta})
                r = run(prev, dist)
                self.assertEqual(r.returncode, 0, r.stderr)
                self.assertEqual('::warning::' in r.stdout, warns,
                                 f'delta {delta}')

    def test_shrink_never_warns(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 105000})
            dist = make_current(d, {'a-esp32.bin': 100000})
            r = run(prev, dist)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('-5,000 B', r.stdout)
            self.assertNotIn('::warning::', r.stdout)


class ChangedLists(unittest.TestCase):
    def test_new_image(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 100000})
            dist = make_current(d, {'a-esp32.bin': 100000, 'b-esp32.bin': 20000})
            r = run(prev, dist)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('| b-esp32.bin | — | 20,000 B | new |', r.stdout)
            self.assertNotIn('::warning::', r.stdout)

    def test_removed_image(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 100000, 'old-esp32.bin': 30000})
            dist = make_current(d, {'a-esp32.bin': 100000})
            r = run(prev, dist)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('| old-esp32.bin | 30,000 B | — | removed |', r.stdout)

    def test_no_previous_release(self):
        # The first release: every image is new, and the table still prints.
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {})
            dist = make_current(d, {'a-esp32.bin': 100000})
            r = run(prev, dist)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('| a-esp32.bin | — | 100,000 B | new |', r.stdout)
            self.assertIn('vs the previous release', r.stdout)

    def test_label_names_the_release(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 100000})
            dist = make_current(d, {'a-esp32.bin': 105000})
            r = run(prev, dist, '--label', 'v0.3.2')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('## Image sizes vs v0.3.2', r.stdout)
            self.assertIn('vs v0.3.2', r.stdout)  # the warning names it too

    def test_summary_file_takes_the_table(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {'a-esp32.bin': 100000})
            dist = make_current(d, {'a-esp32.bin': 105000})
            summary = os.path.join(d, 'summary.md')
            r = run(prev, dist, '--summary', summary)
            self.assertEqual(r.returncode, 0, r.stderr)
            with open(summary) as f:
                written = f.read()
            self.assertIn('## Image sizes vs the previous release', written)
            self.assertIn('| a-esp32.bin |', written)
            # The table goes to the file, the warning to the log.
            self.assertNotIn('| a-esp32.bin |', r.stdout)
            self.assertIn('::warning::a-esp32.bin', r.stdout)

    def test_stdin_previous(self):
        with tempfile.TemporaryDirectory() as d:
            dist = make_current(d, {'a-esp32.bin': 100000})
            r = subprocess.run(
                [sys.executable, SIZE_DELTA, '--current', dist],
                input=json.dumps({'assets': [{'name': 'a-esp32.bin', 'size': 100000}]}),
                capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('100,000 B', r.stdout)


class BadInput(unittest.TestCase):
    def test_malformed_json_fails_without_traceback(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, 'previous.json')
            with open(path, 'w') as f:
                f.write('not json')
            dist = make_current(d, {'a-esp32.bin': 100000})
            r = run(path, dist)
            self.assertEqual(r.returncode, 1)
            self.assertIn('size_delta:', r.stderr)
            self.assertNotIn('Traceback', r.stderr)

    def test_missing_directory_fails(self):
        with tempfile.TemporaryDirectory() as d:
            prev = make_previous(d, {})
            r = run(prev, os.path.join(d, 'no-such-dir'))
            self.assertEqual(r.returncode, 1)
            self.assertIn('size_delta:', r.stderr)
            self.assertNotIn('Traceback', r.stderr)


if __name__ == '__main__':
    unittest.main()