#!/usr/bin/env python3
"""Host tests of scripts/wait_for_dependencies.py, with a fake GitHub API.

The fake answers commit, runs and jobs lookups from tables the cases set
up, and its clock only moves when the script sleeps, so a run that is
still going then turns green, a missing run and a time-out are all
instant. One case also runs the script as a subprocess against a local
HTTP server, so the urllib client is covered too. No network, no board.

  python3 test/wait_for_dependencies_test.py [-v]
"""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, '..', 'scripts', 'wait_for_dependencies.py')

spec = importlib.util.spec_from_file_location('wait_for_dependencies', SCRIPT)
wait = importlib.util.module_from_spec(spec)
spec.loader.exec_module(wait)

REPO = 'leokeba/TesserAPI'
SHA = 'a' * 40
PARENT = 'b' * 40


def commit(message, parents=()):
    return {'commit': {'message': message}, 'parents': [{'sha': p} for p in parents]}


def run(run_id=1, status='completed', conclusion='success'):
    return {'id': run_id, 'status': status, 'conclusion': conclusion}


def job(name, status='completed', conclusion='success'):
    return {'name': name, 'status': status, 'conclusion': conclusion}


class FakeClock:
    def __init__(self):
        self.now = 0.0
        self.sleeps = []

    def clock(self):
        return self.now

    def sleep(self, seconds):
        self.sleeps.append(seconds)
        self.now += seconds


class FakeApi:
    """Commits by ref, runs by sha, and jobs snapshots by run id.

    A run id's snapshots are consumed one per jobs() call; the last one
    repeats, so a run still going turns green after its first snapshot. The
    run itself completes with its last snapshot, unless `runs_by_id` gives
    its states (consumed the same way).
    """

    def __init__(self, commits=None, runs_by_sha=None, jobs_by_run=None,
                 runs_by_id=None):
        self.runs_by_id = {key: list(value)
                           for key, value in (runs_by_id or {}).items()}
        self.commits = commits or {}
        self.runs_by_sha = runs_by_sha or {}
        self.jobs_by_run = {key: list(value)
                            for key, value in (jobs_by_run or {}).items()}
        self.commit_calls = []
        self.runs_calls = []
        self.jobs_calls = []

    def commit(self, repo, ref):
        self.commit_calls.append((repo, ref))
        data = dict(self.commits[ref])
        data['sha'] = ref
        return data

    def runs(self, repo, sha):
        self.runs_calls.append((repo, sha))
        return list(self.runs_by_sha.get(sha, []))

    def run(self, repo, run_id):
        states = self.runs_by_id.get(run_id)
        if states:
            return states.pop(0) if len(states) > 1 else states[0]
        for runs in self.runs_by_sha.values():
            for r in runs:
                if r['id'] == run_id:
                    done = all(j['status'] == 'completed'
                               for j in self.jobs_by_run[run_id][0])
                    return dict(r, status='completed') if done else r
        raise KeyError(run_id)

    def jobs(self, repo, run_id):
        self.jobs_calls.append((repo, run_id))
        snapshots = self.jobs_by_run[run_id]
        if len(snapshots) > 1:
            return snapshots.pop(0)
        return snapshots[0]


def wait_for(api, clock, **kwargs):
    kwargs.setdefault('interval', 1)
    kwargs.setdefault('timeout', 10)
    kwargs.setdefault('discovery_timeout', 3)
    kwargs.setdefault('sleep', clock.sleep)
    kwargs.setdefault('clock', clock.clock)
    return wait.wait_for_dependencies(api, [(REPO, SHA)], **kwargs)


class Green(unittest.TestCase):
    def test_green_run_passes(self):
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run()]},
                      jobs_by_run={1: [[job('host-tests'), job('lint')]]})
        clock = FakeClock()
        self.assertEqual(wait_for(api, clock), [(REPO, SHA)])
        self.assertEqual(clock.sleeps, [])

    def test_skipped_job_passes(self):
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run()]},
                      jobs_by_run={1: [[job('host-tests'),
                                        job('arduino', conclusion='skipped')]]})
        self.assertEqual(wait_for(api, FakeClock()), [(REPO, SHA)])

    def test_still_running_then_green(self):
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run(status='in_progress',
                                            conclusion=None)]},
                      jobs_by_run={1: [[job('host-tests', status='in_progress',
                                            conclusion=None)],
                                       [job('host-tests')]]})
        clock = FakeClock()
        self.assertEqual(wait_for(api, clock), [(REPO, SHA)])
        self.assertEqual(clock.sleeps, [1])


    def test_waits_for_jobs_not_listed_yet(self):
        # A job that needs another isn't listed until that one is done: all
        # the listed jobs being green isn't the run being green.
        going = run(status='in_progress', conclusion=None)
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [going]},
                      runs_by_id={1: [going, run(conclusion='failure')]},
                      jobs_by_run={1: [[job('idf-versions')],
                                       [job('idf-versions'),
                                        job('esp-idf', conclusion='failure')]]})
        with self.assertRaises(wait.WaitError) as caught:
            wait_for(api, FakeClock())
        self.assertIn('esp-idf', str(caught.exception))


class Failed(unittest.TestCase):
    def test_failed_job_fails_naming_repo_commit_and_job(self):
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run(conclusion='failure')]},
                      jobs_by_run={1: [[job('host-tests'),
                                        job('esp-idf', conclusion='failure')]]})
        with self.assertRaises(wait.WaitError) as caught:
            wait_for(api, FakeClock())
        message = str(caught.exception)
        self.assertIn(REPO, message)
        self.assertIn(SHA, message)
        self.assertIn('esp-idf', message)

    def test_failed_ignored_job_passes_despite_run_conclusion(self):
        # A failed `pages` deployment must not hold the release.
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run(conclusion='failure')]},
                      jobs_by_run={1: [[job('host-tests'),
                                        job('pages', conclusion='failure')]]})
        self.assertEqual(wait_for(api, FakeClock(),
                                  ignore_jobs=frozenset(['pages'])),
                         [(REPO, SHA)])

    def test_failed_job_not_in_ignore_list_still_fails(self):
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run(conclusion='failure')]},
                      jobs_by_run={1: [[job('host-tests'),
                                        job('pages', conclusion='failure')]]})
        with self.assertRaises(wait.WaitError) as caught:
            wait_for(api, FakeClock(), ignore_jobs=frozenset(['docs']))
        self.assertIn('pages', str(caught.exception))

    def test_timed_out_while_running_names_the_job(self):
        api = FakeApi(commits={SHA: commit('a change')},
                      runs_by_sha={SHA: [run(status='queued', conclusion=None)]},
                      jobs_by_run={1: [[job('host-tests', status='queued',
                                            conclusion=None)]]})
        clock = FakeClock()
        with self.assertRaises(wait.WaitError) as caught:
            wait_for(api, clock, timeout=3, discovery_timeout=3)
        message = str(caught.exception)
        self.assertIn(REPO, message)
        self.assertIn(SHA, message)
        self.assertIn('host-tests', message)
        self.assertIn('timed out', message)


class NoRun(unittest.TestCase):
    def test_no_run_fails_after_the_discovery_grace(self):
        api = FakeApi(commits={SHA: commit('a change')}, runs_by_sha={})
        clock = FakeClock()
        with self.assertRaises(wait.WaitError) as caught:
            wait_for(api, clock, discovery_timeout=3)
        message = str(caught.exception)
        self.assertIn(REPO, message)
        self.assertIn(SHA, message)
        self.assertIn('no CI run', message)
        # It polled until the grace ran out, not forever.
        self.assertGreaterEqual(clock.now, 3)
        self.assertLessEqual(clock.now, 3 + 1)


class SkipCi(unittest.TestCase):
    def test_skip_ci_commit_waits_on_its_first_ancestor(self):
        api = FakeApi(
            commits={SHA: commit('docs only [skip ci]', parents=[PARENT]),
                     PARENT: commit('the change CI ran on')},
            runs_by_sha={PARENT: [run()]},
            jobs_by_run={1: [[job('host-tests')]]})
        clock = FakeClock()
        self.assertEqual(wait_for(api, clock), [(REPO, PARENT)])
        # The run was looked up at the ancestor, never at the pinned commit.
        self.assertEqual(api.runs_calls, [(REPO, PARENT)])

    def test_skip_ci_chain_walks_to_the_first_commit_with_a_run(self):
        middle = 'c' * 40
        api = FakeApi(
            commits={SHA: commit('[skip ci]', parents=[middle]),
                     middle: commit('[SKIP CI]', parents=[PARENT]),
                     PARENT: commit('the change')},
            runs_by_sha={PARENT: [run()]},
            jobs_by_run={1: [[job('host-tests')]]})
        self.assertEqual(wait_for(api, FakeClock()), [(REPO, PARENT)])

    def test_skip_ci_root_fails_naming_the_commit(self):
        api = FakeApi(commits={SHA: commit('first commit [skip ci]')})
        with self.assertRaises(wait.WaitError) as caught:
            wait_for(api, FakeClock())
        self.assertIn(SHA, str(caught.exception))


class Parsing(unittest.TestCase):
    def test_parse_dependencies_skips_comments_and_blanks(self):
        text = '# a comment\nleokeba/TesserAPI@%s\n\n  leokeba/NowTP@%s  # pin\n' % (SHA, PARENT)
        self.assertEqual(wait.parse_dependencies(text),
                         [(REPO, SHA), ('leokeba/NowTP', PARENT)])

    def test_parse_ignore_jobs_json_and_comma(self):
        self.assertEqual(wait.parse_ignore_jobs('["pages", "docs"]'),
                         frozenset(['pages', 'docs']))
        self.assertEqual(wait.parse_ignore_jobs('pages,docs'),
                         frozenset(['pages', 'docs']))
        self.assertEqual(wait.parse_ignore_jobs(''), frozenset())


class Retry(unittest.TestCase):
    def test_a_failed_read_is_asked_again(self):
        clock = FakeClock()
        api = wait.GitHubApi(sleep=clock.sleep)
        answers = [wait.ApiError('HTTP 502'), wait.ApiError('HTTP 502'), {'id': 1}]

        def get_once(path):
            a = answers.pop(0)
            if isinstance(a, Exception):
                raise a
            return a
        api.get_once = get_once
        self.assertEqual(api.get('/x'), {'id': 1})
        self.assertEqual(clock.sleeps, [5, 10])

    def test_a_read_that_keeps_failing_fails(self):
        clock = FakeClock()
        api = wait.GitHubApi(sleep=clock.sleep)

        def get_once(path):
            raise wait.ApiError('HTTP 502')
        api.get_once = get_once
        with self.assertRaises(wait.ApiError):
            api.get('/x')
        self.assertEqual(len(clock.sleeps), 4)


class CommandLine(unittest.TestCase):
    def test_cli_against_a_local_api(self):
        """The urllib client, end to end, against a fake GitHub server."""
        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *args):
                pass

            def do_GET(self):
                parsed = urlparse(self.path)
                parts = [p for p in parsed.path.split('/') if p]
                if len(parts) == 5 and parts[3] == 'commits':
                    body = {'sha': parts[4],
                            'commit': {'message': 'a change'}, 'parents': []}
                elif len(parts) == 5 and parts[3] == 'actions':
                    if 'event=push' not in parsed.query:
                        # Newest first: a nightly fuzz run at the same commit.
                        self.send_response(500)
                        self.end_headers()
                        return
                    body = {'workflow_runs': [{'id': 7, 'status': 'completed',
                                               'conclusion': 'success'}]}
                elif len(parts) == 6 and parts[4] == 'runs':
                    body = {'id': 7, 'status': 'completed',
                            'conclusion': 'success'}
                elif len(parts) == 7 and parts[6] == 'jobs':
                    body = {'jobs': [{'name': 'host-tests',
                                      'status': 'completed',
                                      'conclusion': 'success'}]}
                else:
                    self.send_response(404)
                    self.end_headers()
                    return
                payload = json.dumps(body).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            with tempfile.TemporaryDirectory() as d:
                lock = os.path.join(d, 'deps.lock')
                with open(lock, 'w') as f:
                    f.write('# pins\n%s@%s\n' % (REPO, SHA))
                result = subprocess.run(
                    [sys.executable, SCRIPT, '--dependencies-file', lock,
                     '--api-base', 'http://127.0.0.1:%d' % server.server_port,
                     '--interval', '0', '--timeout', '10',
                     '--discovery-timeout', '5'],
                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('%s %s: CI passed' % (REPO, SHA), result.stdout)
        finally:
            server.shutdown()


if __name__ == '__main__':
    unittest.main()
