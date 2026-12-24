#!/usr/bin/env python3
"""Host tests of the "Image size delta" step in .github/workflows/firmware.yml.

(ChangedDefaultsStep tests the "Changed defaults" step the same way, on real
git repositories.) The step's bash picks the previous release (the highest semver tag below
$TAG, excluding $TAG itself on a rerun) and runs scripts/size_delta.py on it
against $DIST. These cases extract the step's `run: |` block from the
workflow file and run it under `bash -e` with a fake `gh` and `curl` on
$PATH and files of exact sizes in a temporary dist/ directory. No real gh,
no release, no network, no board.

  python3 test/firmware_step_test.py [-v]
"""
import json
import os
import shutil
import stat
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
WORKFLOW = os.path.join(HERE, '..', '.github', 'workflows', 'firmware.yml')
SIZE_DELTA = os.path.join(HERE, '..', 'scripts', 'size_delta.py')

FAKE_GH = r'''#!/bin/bash
echo "$*" >> "$FAKE_GH_LOG"
if [ "${FAKE_GH_FAIL:-}" = 1 ]; then
  exit 1
fi
case "$1" in
  api) cat "$FAKE_GH_TAGS" ;;
  release)
    if [ "${FAKE_GH_VIEW_FAIL:-}" = 1 ]; then
      exit 1
    fi
    cat "$FAKE_GH_ASSETS" ;;
esac
'''

FAKE_CURL = r'''#!/bin/bash
if [ "${FAKE_CURL_FAIL:-}" = 1 ]; then
  exit 22
fi
# The only call the step makes: curl -fsSL -o <file> <url>.
while [ $# -gt 0 ]; do
  case "$1" in
    -o) shift; cp "$FAKE_CURL_SOURCE" "$1" ;;
  esac
  shift
done
'''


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


def extract_step(name='Image size delta vs the previous release'):
    """The named step's `run: |` block, dedented, from the workflow file."""
    with open(WORKFLOW) as f:
        lines = f.read().splitlines()
    start = next(i for i, line in enumerate(lines)
                 if line.strip() == f'- name: {name}')
    run = next(i for i in range(start, len(lines)) if lines[i].strip() == 'run: |')
    block = []
    for line in lines[run + 1:]:
        if line.startswith('          '):
            block.append(line[10:])
        elif not line.strip():
            block.append('')
        else:
            break
    return '\n'.join(block) + '\n'


def run_step(root, tag, tags, previous, current, gh_fail=False, curl_fail=False,
             local_script=True, gh_view_fail=False):
    """Run the extracted step in a fake runner rooted at root.

    tags is what `gh api .../releases` lists, one per line; previous is the
    JSON `gh release view <prev> --json assets` answers with. Returns the
    CompletedProcess, the summary file's text and the fake gh's call log.
    """
    dist = make_current(root, current)
    assets = make_previous(root, previous)
    tags_path = os.path.join(root, 'tags.txt')
    with open(tags_path, 'w') as f:
        f.write('\n'.join(tags) + '\n')
    log = os.path.join(root, 'gh.log')
    runner_temp = os.path.join(root, 'runner_temp')
    os.makedirs(runner_temp, exist_ok=True)
    summary = os.path.join(root, 'summary.md')
    work = os.path.join(root, 'work')
    os.makedirs(work, exist_ok=True)
    if local_script:
        os.makedirs(os.path.join(work, 'scripts'), exist_ok=True)
        shutil.copyfile(SIZE_DELTA, os.path.join(work, 'scripts', 'size_delta.py'))
    shim = os.path.join(root, 'shim')
    os.makedirs(shim, exist_ok=True)
    for name, body in (('gh', FAKE_GH), ('curl', FAKE_CURL)):
        path = os.path.join(shim, name)
        with open(path, 'w') as f:
            f.write(body)
        os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)
    step = os.path.join(runner_temp, 'step.sh')
    with open(step, 'w') as f:
        f.write(extract_step())
    env = dict(os.environ)
    env.update({
        'PATH': shim + os.pathsep + env.get('PATH', ''),
        'GH_TOKEN': 'fake',
        'DIST': dist,
        'TAG': tag,
        'GITHUB_REPOSITORY': 'leokeba/TesserKIT',
        'RUNNER_TEMP': runner_temp,
        'GITHUB_STEP_SUMMARY': summary,
        'FAKE_GH_TAGS': tags_path,
        'FAKE_GH_ASSETS': assets,
        'FAKE_GH_LOG': log,
        'FAKE_CURL_SOURCE': SIZE_DELTA,
    })
    if gh_fail:
        env['FAKE_GH_FAIL'] = '1'
    if gh_view_fail:
        env['FAKE_GH_VIEW_FAIL'] = '1'
    if curl_fail:
        env['FAKE_CURL_FAIL'] = '1'
    r = subprocess.run(['bash', '-e', step], capture_output=True, text=True,
                       timeout=30, cwd=work, env=env)
    summary_text = ''
    if os.path.exists(summary):
        with open(summary) as f:
            summary_text = f.read()
    log_text = ''
    if os.path.exists(log):
        with open(log) as f:
            log_text = f.read()
    return r, summary_text, log_text


class SizeDeltaStep(unittest.TestCase):
    def test_previous_tag_is_highest_semver_below_tag(self):
        # Scenario: TAG is v0.4.0 and `gh api .../releases` lists v0.3.2,
        # v0.3.9, v0.3.10 (and a non-semver tag). The step must compare
        # against v0.3.10 -- the highest semver below TAG, version-sorted,
        # not the last line or the lexicographically greatest -- and write
        # the size_delta.py table for it to $GITHUB_STEP_SUMMARY, exit 0.
        with tempfile.TemporaryDirectory() as d:
            r, summary, gh_log = run_step(
                d, 'v0.4.0', ['v0.3.2', 'release-1', 'v0.3.9', 'v0.3.10'],
                {'a-esp32.bin': 100000}, {'a-esp32.bin': 105000})
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('release view v0.3.10', gh_log)
            self.assertIn('## Image sizes vs v0.3.10', summary)
            self.assertIn('| a-esp32.bin | 100,000 B | 105,000 B | +5,000 B (+4.9 KB) |',
                          summary)


    def test_rerun_compares_against_release_before_tag(self):
        # Scenario: TAG is v0.3.10 and `gh api .../releases` lists it too
        # (a rerun of a released commit) along with v0.3.2 and v0.3.9. The
        # step must exclude TAG itself (`grep -vx "$TAG"`) and compare
        # against v0.3.9, not against itself or the highest tag overall.
        with tempfile.TemporaryDirectory() as d:
            r, summary, gh_log = run_step(
                d, 'v0.3.10', ['v0.3.2', 'v0.3.10', 'v0.3.9'],
                {'a-esp32.bin': 100000}, {'a-esp32.bin': 105000})
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('release view v0.3.9', gh_log)
            self.assertNotIn('release view v0.3.10', gh_log)
            self.assertIn('## Image sizes vs v0.3.9', summary)


    def test_no_previous_release_notices_and_exits_zero(self):
        # Scenario: `gh api .../releases` lists no full semver tag below
        # TAG (only a nightly and a two-part version). The step must print
        # the ::notice:: and exit 0, never reading any assets or running
        # size_delta.py -- the release itself is not failed.
        with tempfile.TemporaryDirectory() as d:
            r, summary, gh_log = run_step(
                d, 'v0.4.0', ['nightly', 'v1.0'],
                {'a-esp32.bin': 100000}, {'a-esp32.bin': 105000})
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('::notice::no previous release: no size delta', r.stdout)
            self.assertNotIn('release view', gh_log)
            self.assertEqual(summary, '')


    def test_gh_failing_exits_zero(self):
        # Scenario: gh fails. Reading the previous release's assets must
        # warn and exit 0 (the `if ! gh release view` guard), and a failed
        # `gh api` must land on the no-previous-release notice, also exit
        # 0 -- the step is informational and never fails the release.
        # TODO: run the step with gh failing on each call and check the
        # warning/notice and exit codes.
        with tempfile.TemporaryDirectory() as d:
            # The previous release exists, but reading its assets fails.
            r, summary, _gh_log = run_step(
                d, 'v0.4.0', ['v0.3.10'], {'a-esp32.bin': 100000},
                {'a-esp32.bin': 105000}, gh_view_fail=True)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn("::warning::can't read v0.3.10's assets: no size delta",
                          r.stdout)
            self.assertEqual(summary, '')
        with tempfile.TemporaryDirectory() as d:
            # `gh api` itself fails: no candidates, so the notice path.
            r, summary, _gh_log = run_step(
                d, 'v0.4.0', ['v0.3.10'], {'a-esp32.bin': 100000},
                {'a-esp32.bin': 105000}, gh_fail=True)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('::notice::no previous release: no size delta', r.stdout)
            self.assertEqual(summary, '')


    def test_missing_script_and_failing_curl_warns_and_exits_zero(self):
        # Scenario: an application's checkout has no local
        # scripts/size_delta.py and the fallback `curl` fetch fails too.
        # The step must warn and exit 0 without ever calling gh, so a
        # caller without the script still releases.
        with tempfile.TemporaryDirectory() as d:
            r, summary, gh_log = run_step(
                d, 'v0.4.0', ['v0.3.10'], {'a-esp32.bin': 100000},
                {'a-esp32.bin': 105000}, local_script=False, curl_fail=True)
            self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
            self.assertIn('::warning::no size_delta.py to run (not local, '
                          'not fetched): no size delta', r.stdout)
            self.assertEqual(gh_log, '')
            self.assertEqual(summary, '')


class ChangedDefaultsStep(unittest.TestCase):
    """The step that lists the shared settings changed since the previous
    release, run on real repositories: an origin with tags, and the shallow
    clone actions/checkout makes."""

    def run_step(self, d, versions, tag, current):
        """Commits each (tag, text) of versions to an origin, then current
        untagged, and runs the step in a clone of depth 1."""
        def git(*args, cwd):
            subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t',
                            '-c', 'commit.gpgsign=false', *args],
                           cwd=cwd, check=True, capture_output=True)
        origin = os.path.join(d, 'origin')
        os.makedirs(origin)
        git('init', '-q', '-b', 'main', cwd=origin)
        for name, text in [*versions, (None, current)]:
            if text is not None:
                with open(os.path.join(origin, 'app.defaults'), 'w') as f:
                    f.write(text)
            git('add', '-A', cwd=origin)
            git('commit', '-q', '--allow-empty', '-m', 'x', cwd=origin)
            if name:
                git('tag', name, cwd=origin)
        work = os.path.join(d, 'work')
        git('clone', '-q', '--depth', '1', '--no-tags', 'file://' + origin, work, cwd=d)
        step = os.path.join(d, 'step.sh')
        with open(step, 'w') as f:
            f.write(extract_step('Changed defaults'))
        env = dict(os.environ, TAG=tag, DEFAULTS_FILE='app.defaults', RUNNER_TEMP=d,
                   GITHUB_STEP_SUMMARY=os.path.join(d, 'summary.md'))
        r = subprocess.run(['bash', '-e', '-o', 'pipefail', step], cwd=work, env=env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr + r.stdout)
        notes = os.path.join(d, 'defaults-notes.md')
        if not os.path.exists(notes):
            return None
        with open(notes) as f:
            return f.read()

    def test_lists_settings_changed_since_the_highest_tag(self):
        # v0.3.10 is the previous release, not v0.3.9; comments aren't listed.
        with tempfile.TemporaryDirectory() as d:
            notes = self.run_step(
                d, [('v0.3.9', 'CONFIG_A=n\n'), ('v0.3.10', '# old\nCONFIG_A=y\nCONFIG_B=y\n')],
                'v0.3.11', '# new\nCONFIG_A=y\nCONFIG_B=n\nCONFIG_C=1\n')
        self.assertEqual(notes, 'Changed in `app.defaults` since v0.3.10:\n```diff\n'
                                '-CONFIG_B=y\n+CONFIG_B=n\n+CONFIG_C=1\n```\n')

    def test_a_new_file_is_listed_whole(self):
        with tempfile.TemporaryDirectory() as d:
            notes = self.run_step(d, [('v0.1.0', None)], 'v0.1.1', 'CONFIG_A=y\n')
        self.assertIn('```diff\n+CONFIG_A=y\n```', notes)

    def test_no_notes_without_a_change_or_a_previous_release(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertIsNone(self.run_step(d, [('v0.1.0', 'CONFIG_A=y\n')], 'v0.1.1',
                                            '# a comment\nCONFIG_A=y\n'))
        with tempfile.TemporaryDirectory() as d:
            self.assertIsNone(self.run_step(d, [], 'v0.1.0', 'CONFIG_A=y\n'))


if __name__ == '__main__':
    unittest.main()
