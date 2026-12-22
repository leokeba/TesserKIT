#!/usr/bin/env python3
"""Host tests of the example CMakeLists' includes of cmake/example.cmake.

tesserkit_example_defaults() and tesserkit_example_lto() are defined in
cmake/example.cmake, so a project CMakeLists.txt that calls either one must
include that file first, or configure fails with an unknown function.
No ESP-IDF, no board: the check reads the files only.

  python3 test/example_cmake_test.py [-v]
"""
import os
import re
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')

# A call to one of cmake/example.cmake's helpers, at the start of a line
# (a comment mentioning one, or one inside a string, is not a call).
CALL_RE = re.compile(r'^\s*tesserkit_example_(lto|defaults)\s*\(')
INCLUDE_RE = re.compile(r'^\s*include\s*\([^)]*cmake/example\.cmake')
# Directories that hold generated or downloaded CMakeLists.txt files, not
# the project's own: a build directory or ESP-IDF's managed_components.
SKIP_DIRS = ('build', 'managed_components')


def unincluded_callers(root):
    """(relative path, line, helper) for every CMakeLists.txt under
    examples/ and test/ that calls tesserkit_example_lto() or
    tesserkit_example_defaults() before including cmake/example.cmake
    (an include after the call defines the function too late)."""
    found = []
    for sub in ('examples', 'test'):
        base = os.path.join(root, sub)
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = sorted(d for d in dirnames if d not in SKIP_DIRS)
            if 'CMakeLists.txt' not in filenames:
                continue
            path = os.path.join(dirpath, 'CMakeLists.txt')
            included = False
            with open(path, encoding='utf-8') as f:
                for lineno, line in enumerate(f, 1):
                    if INCLUDE_RE.match(line):
                        included = True
                    elif not included and (m := CALL_RE.match(line)):
                        found.append((os.path.relpath(path, root), lineno, m.group(1)))
    return found


class ExampleCmakeIncludes(unittest.TestCase):
    def test_every_caller_includes_example_cmake(self):
        # Scenario: examples/idf/bluetooth/CMakeLists.txt called
        # tesserkit_example_lto() without including cmake/example.cmake
        # (from a28340d until 441e631), so configuring it failed, and
        # nothing caught it because no CI job or profile builds that
        # example. The same risk applies to any ESP-IDF project's
        # CMakeLists.txt under examples/ or test/ that calls
        # tesserkit_example_lto() or tesserkit_example_defaults().
        # The real checks: scan every CMakeLists.txt under examples/ and
        # test/, and for each one that calls either helper, require an
        # include of cmake/example.cmake before the call.
        offenders = unincluded_callers(ROOT)
        self.assertEqual(
            offenders, [],
            '; '.join(f'{path}:{line}: tesserkit_example_{helper}() without a '
                      f'preceding include of cmake/example.cmake'
                      for path, line, helper in offenders))


if __name__ == '__main__':
    unittest.main()
