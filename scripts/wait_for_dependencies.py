#!/usr/bin/env python3
"""Wait for each pinned dependency's CI to pass before a release publishes.

firmware.yml's `wait-dependencies` job runs this when its caller turns
`wait-for-dependencies` on (release.yml does, ignoring `pages`: a failed
deployment of TesserUI's Pages site must not hold a release). It reads the
pinned commits from `dependencies-file` (deps.lock) and, for each one, waits
for the GitHub Actions run its push started, polling once a minute for up
to 60 minutes. Scheduled runs at the same commit (nightly fuzzing) don't
count.

A run is judged by its jobs, not its conclusion: a completed run passes
when none of its jobs failed (skipped jobs pass), so a failed
job named in `--ignore-jobs` does not hold the release. A commit whose
message says `[skip ci]` has no run of its own, so the search walks first
parents to the first ancestor that does. No run after the discovery grace,
a failed job, or the time-out fails, naming the repository, the commit and
the job.

The repositories are public, so the job's own token reads them.

  python3 scripts/wait_for_dependencies.py --dependencies-file deps.lock \
      --ignore-jobs '["pages"]'
"""
import argparse
import json
import os
import sys
import time
import urllib.error
import urllib.parse
import urllib.request

POLL_INTERVAL_DEFAULT = 60
TIMEOUT_DEFAULT = 3600
DISCOVERY_TIMEOUT_DEFAULT = 300
MAX_SKIP_CI_WALK = 100

SKIP_CI_MARKERS = ('[skip ci]', '[ci skip]', '[no ci]', '[skip actions]')
FAILED_CONCLUSIONS = frozenset(
    ['failure', 'cancelled', 'timed_out', 'startup_failure', 'action_required'])


class WaitError(Exception):
    """A dependency's CI did not pass: the message names repo, commit, job."""


class ApiError(Exception):
    """The GitHub API could not be read."""


def parse_dependencies(text):
    """`owner/repo@ref` entries from a dependencies file, in file order.

    `#` starts a comment and blank lines are skipped, as in deps.lock.
    An entry without `@` is taken at `main`.
    """
    entries = []
    for line in text.splitlines():
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        repo, _, ref = line.partition('@')
        if '/' not in repo:
            raise WaitError('%s: not an owner/repo@ref entry' % line)
        entries.append((repo, ref or 'main'))
    return entries


def parse_ignore_jobs(value):
    """A JSON list ('["pages"]') or a comma list ('pages, docs'), as a set."""
    if not value:
        return frozenset()
    if value.lstrip().startswith('['):
        jobs = json.loads(value)
        if not isinstance(jobs, list) or not all(isinstance(j, str) for j in jobs):
            raise ValueError('ignore jobs must be a JSON list of names: %s' % value)
        return frozenset(jobs)
    return frozenset(name.strip() for name in value.split(',') if name.strip())


def is_skip_ci(message):
    """Whether a commit message tells GitHub to skip its CI."""
    lowered = message.lower()
    return any(marker in lowered for marker in SKIP_CI_MARKERS)


def effective_sha(api, repo, ref):
    """The first ancestor of `ref` (itself included) that has a CI run.

    A `[skip ci]` commit has no run of its own, so walk first parents past
    each one. A `[skip ci]` root, or a walk that loops, is a WaitError
    naming the repository and the commit.
    """
    seen = set()
    current = ref
    for _ in range(MAX_SKIP_CI_WALK):
        data = api.commit(repo, current)
        sha = data.get('sha') or current
        if sha in seen:
            raise WaitError('%s %s: [skip ci] walk loops back to this commit'
                            % (repo, sha))
        seen.add(sha)
        message = data.get('commit', {}).get('message', '')
        if not is_skip_ci(message):
            return sha
        parents = data.get('parents') or []
        if not parents:
            raise WaitError(
                '%s %s: [skip ci] commit with no earlier ancestor, so no CI run'
                % (repo, sha))
        current = parents[0].get('sha') or ''
        if not current:
            raise WaitError('%s %s: [skip ci] commit with no parent sha'
                            % (repo, sha))
    raise WaitError('%s %s: [skip ci] walk over %d commits without a CI run'
                    % (repo, ref, MAX_SKIP_CI_WALK))


def wait_for_run(api, repo, sha, ignore_jobs=frozenset(),
                 interval=POLL_INTERVAL_DEFAULT, timeout=TIMEOUT_DEFAULT,
                 discovery_timeout=DISCOVERY_TIMEOUT_DEFAULT,
                 sleep=time.sleep, clock=time.monotonic):
    """Wait until the CI run at `sha` passes, judged by its jobs.

    Raises WaitError naming the repository, the commit and the job when no
    run appears within `discovery_timeout`, a job fails, or the run is
    still going after `timeout`.
    """
    start = clock()
    deadline = start + timeout
    discovery_deadline = min(deadline, start + discovery_timeout)
    while True:
        runs = api.runs(repo, sha)
        if runs:
            run_id = runs[0].get('id')
            break
        if clock() >= discovery_deadline:
            raise WaitError(
                '%s %s: no CI run found within %d s (job: none)'
                % (repo, sha, discovery_timeout))
        sleep(interval)
    while True:
        # The run before its jobs: one that waits for another isn't listed
        # until that one is done, so only a completed run has them all.
        run = api.run(repo, run_id)
        jobs = api.jobs(repo, run_id)
        failed = [job for job in jobs
                  if job.get('status') == 'completed'
                  and job.get('conclusion') in FAILED_CONCLUSIONS
                  and job.get('name') not in ignore_jobs]
        if failed:
            job = failed[0]
            raise WaitError(
                "%s %s: job '%s' %s in CI run %s"
                % (repo, sha, job.get('name'), job.get('conclusion'), run_id))
        if run.get('status') == 'completed':
            if jobs:
                return run
            # The run is done but lists no jobs: fall back to its conclusion.
            if run.get('conclusion') == 'success':
                return run
            raise WaitError(
                "%s %s: CI run %s concluded %s with no jobs listed"
                % (repo, sha, run_id, run.get('conclusion')))
        if clock() >= deadline:
            running = ', '.join(sorted({str(job.get('name'))
                                        for job in jobs
                                        if job.get('status') != 'completed'}))
            raise WaitError(
                '%s %s: timed out after %d s waiting for CI run %s'
                ' (job%s still running: %s)'
                % (repo, sha, timeout, run_id,
                   's' if ',' in running else '', running or 'unknown'))
        sleep(interval)


def wait_for_dependencies(api, entries, ignore_jobs=frozenset(),
                          interval=POLL_INTERVAL_DEFAULT,
                          timeout=TIMEOUT_DEFAULT,
                          discovery_timeout=DISCOVERY_TIMEOUT_DEFAULT,
                          sleep=time.sleep, clock=time.monotonic):
    """Wait for every `(repo, ref)` in `entries`, in order.

    Returns the `[(repo, sha), ...]` the waits were judged at, the pinned
    commit itself unless a `[skip ci]` walk moved to an ancestor.
    """
    waited = []
    for repo, ref in entries:
        sha = effective_sha(api, repo, ref)
        wait_for_run(api, repo, sha, ignore_jobs, interval, timeout,
                     discovery_timeout, sleep, clock)
        waited.append((repo, sha))
    return waited


class GitHubApi:
    """The GitHub REST calls the waits need, with the job's token."""

    def __init__(self, token=None, base_url='https://api.github.com',
                 sleep=time.sleep):
        self.sleep = sleep
        self.token = token
        self.base_url = base_url.rstrip('/')

    def get(self, path):
        """The reply's JSON; a failed read is asked again, up to 5 times."""
        for attempt in range(5):
            try:
                return self.get_once(path)
            except ApiError:
                if attempt == 4:
                    raise
                self.sleep(5 * 2 ** attempt)

    def get_once(self, path):
        headers = {'Accept': 'application/vnd.github+json',
                   'User-Agent': 'wait_for_dependencies'}
        if self.token:
            headers['Authorization'] = 'Bearer ' + self.token
        request = urllib.request.Request(self.base_url + path, headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                return json.load(response)
        except urllib.error.HTTPError as e:
            raise ApiError('GitHub API %s: HTTP %d %s'
                           % (path, e.code, e.reason)) from e
        except (urllib.error.URLError, ValueError) as e:
            raise ApiError('GitHub API %s: %s' % (path, e)) from e

    def commit(self, repo, ref):
        return self.get('/repos/%s/commits/%s'
                        % (repo, urllib.parse.quote(ref, safe='')))

    def runs(self, repo, sha):
        return self.get('/repos/%s/actions/runs?head_sha=%s&event=push&per_page=10'
                        % (repo, sha)).get('workflow_runs', [])

    def run(self, repo, run_id):
        return self.get('/repos/%s/actions/runs/%s' % (repo, run_id))

    def jobs(self, repo, run_id):
        return self.get('/repos/%s/actions/runs/%s/jobs?per_page=100'
                        % (repo, run_id)).get('jobs', [])


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--dependencies-file', required=True, metavar='FILE',
                    help='owner/repo@sha entries, as deps.lock; # starts a comment')
    ap.add_argument('--ignore-jobs', default='', metavar='LIST',
                    help='job names that may fail without holding the release: '
                         'a JSON list or a comma list (default: none)')
    ap.add_argument('--interval', type=int, default=POLL_INTERVAL_DEFAULT,
                    metavar='SECONDS', help='poll every N seconds (default: 60)')
    ap.add_argument('--timeout', type=int, default=TIMEOUT_DEFAULT,
                    metavar='SECONDS',
                    help='wait at most N seconds per dependency (default: 3600)')
    ap.add_argument('--discovery-timeout', type=int,
                    default=DISCOVERY_TIMEOUT_DEFAULT, metavar='SECONDS',
                    help='wait at most N seconds for a run to appear (default: 300)')
    ap.add_argument('--api-base', default='https://api.github.com',
                    metavar='URL', help='GitHub API base (tests)')
    ap.add_argument('--summary', metavar='FILE',
                    help='append the waits to GITHUB_STEP_SUMMARY')
    args = ap.parse_args(argv)
    try:
        with open(args.dependencies_file) as f:
            entries = parse_dependencies(f.read())
        ignore_jobs = parse_ignore_jobs(args.ignore_jobs)
        api = GitHubApi(token=os.environ.get('GITHUB_TOKEN'),
                        base_url=args.api_base)
        waited = wait_for_dependencies(api, entries, ignore_jobs,
                                       args.interval, args.timeout,
                                       args.discovery_timeout)
    except (WaitError, ApiError, OSError, ValueError) as e:
        print('::error::%s' % e, file=sys.stderr)
        return 1
    for repo, sha in waited:
        print('%s %s: CI passed' % (repo, sha))
    if args.summary:
        with open(args.summary, 'a') as f:
            f.write('## Dependency CI\n\n')
            for repo, sha in waited:
                f.write('- %s `%s`: passed\n' % (repo, sha[:7]))
    return 0


if __name__ == '__main__':
    sys.exit(main())
