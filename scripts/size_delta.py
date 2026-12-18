#!/usr/bin/env python3
"""The image-size delta of a release, against the previous release.

firmware.yml's build job puts each image's room in its app partition into the
run's summary, but not how much the image changed since the last release:
growth only shows when the min-free gate trips, weeks later. This reads the
previous release's assets (`gh release view <tag> --json assets`, from a file
or stdin) and the directory the run built its images in, and prints a Markdown
table of every asset's change, with a `::warning::` for each image that grew
more than --warn-bytes (4 KB by default).

Informational only: it exits 0 whatever it finds, whether growth should fail
a release being a decision for the repository's owner; it exits 1 only when
its input is unreadable (bad JSON, a missing directory), which the workflow
turns into a warning rather than a failure.

  python3 scripts/size_delta.py --previous - --current dist --label v0.3.2
"""
import argparse
import json
import os
import sys

WARN_BYTES_DEFAULT = 4096  # 4 KB


def previous_sizes(path):
    """The previous release's assets as {name: size}, from a file or stdin."""
    if path is None or path == '-':
        text = sys.stdin.read()
    else:
        with open(path) as f:
            text = f.read()
    data = json.loads(text)
    if isinstance(data, dict):
        data = data.get('assets', [])
    sizes = {}
    for asset in data:
        sizes[asset['name']] = int(asset['size'])
    return sizes


def current_sizes(directory):
    """The images this run built, as {name: size}, from the directory."""
    sizes = {}
    for name in sorted(os.listdir(directory)):
        full = os.path.join(directory, name)
        if os.path.isfile(full):
            sizes[name] = os.path.getsize(full)
    return sizes


def signed(n):
    """A byte count with a sign and thousands separators."""
    return ('+' if n >= 0 else '-') + format(abs(n), ',')


def compare(previous, current, label, warn_bytes):
    """The table's Markdown and the warnings, from the two asset lists.

    Every asset of either side gets a row: one side missing reads "new" or
    "removed" rather than a change. An image present in both warns when it
    grew more than warn_bytes.
    """
    who = label or 'the previous release'
    rows = ['| Asset | %s | This run | Change |' % who, '|---|---:|---:|---:|']
    warnings = []
    for name in sorted(set(previous) | set(current)):
        before = previous.get(name)
        after = current.get(name)
        if before is None:
            rows.append('| %s | — | %s B | new |' % (name, format(after, ',')))
        elif after is None:
            rows.append('| %s | %s B | — | removed |' % (name, format(before, ',')))
        else:
            delta = after - before
            change = '%s B (%+.1f KB)' % (signed(delta), delta / 1024)
            rows.append('| %s | %s B | %s B | %s |'
                        % (name, format(before, ','), format(after, ','), change))
            if delta > warn_bytes:
                warnings.append('::warning::%s grew %s B (%+.1f KB) vs %s, more than %d B'
                                % (name, format(delta, ','), delta / 1024, who, warn_bytes))
    heading = '## Image sizes vs %s' % who
    return '\n'.join([heading, ''] + rows), warnings


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--previous', metavar='FILE',
                    help="the previous release's assets, `gh release view <tag> "
                         "--json assets`; '-' or omitted reads stdin")
    ap.add_argument('--current', metavar='DIR', required=True,
                    help='the directory of the images this run built')
    ap.add_argument('--summary', metavar='FILE',
                    help='write the table here (GITHUB_STEP_SUMMARY) instead of stdout')
    ap.add_argument('--label', default='', metavar='TAG',
                    help="the previous release's tag, for the heading")
    ap.add_argument('--warn-bytes', type=int, default=WARN_BYTES_DEFAULT, metavar='N',
                    help='warn above this growth in bytes (default: 4096)')
    args = ap.parse_args(argv)
    try:
        previous = previous_sizes(args.previous)
        current = current_sizes(args.current)
    except (OSError, ValueError, KeyError, TypeError) as e:
        print('size_delta: %s' % e, file=sys.stderr)
        return 1
    table, warnings = compare(previous, current, args.label, args.warn_bytes)
    if args.summary:
        with open(args.summary, 'a') as f:
            f.write(table + '\n')
    else:
        print(table)
    for warning in warnings:
        print(warning)
    return 0


if __name__ == '__main__':
    sys.exit(main())