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
import tempfile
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

    def test_scanner_flags_missing_and_late_includes(self):
        # Scenario: the scan above is only as good as unincluded_callers()
        # itself, so pin its behaviour on made-up projects in a temporary
        # tree, where the real files cannot be changed: a call with no
        # include at all (the bluetooth bug), a call before its include
        # (the function is still undefined at the call), and a call with
        # the include before it must be told apart, as must a project
        # that calls neither helper. No ESP-IDF, no board.
        def write(rel, text):
            path = os.path.join(d, rel)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w', encoding='utf-8') as f:
                f.write(text)

        with tempfile.TemporaryDirectory() as d:
            write('examples/bad/CMakeLists.txt',
                  'project(bad)\n'
                  'tesserkit_example_lto()\n')
            write('examples/late/CMakeLists.txt',
                  'project(late)\n'
                  'tesserkit_example_defaults(X)\n'
                  'include("${TESSERKIT_PATH}/cmake/example.cmake")\n')
            write('examples/good/CMakeLists.txt',
                  'include("${TESSERKIT_PATH}/cmake/example.cmake")\n'
                  'project(good)\n'
                  'tesserkit_example_defaults(X)\n'
                  'tesserkit_example_lto()\n')
            write('test/plain/CMakeLists.txt',
                  '# tesserkit_example_lto() is not called here\n'
                  'project(plain)\n')
            self.assertEqual(unincluded_callers(d), [
                (os.path.join('examples', 'bad', 'CMakeLists.txt'), 2, 'lto'),
                (os.path.join('examples', 'late', 'CMakeLists.txt'), 2, 'defaults'),
            ])


CRASH_DEFINE_RE = re.compile(
    r'if\(DEFINED CRASH_AT_BOOT\)\s*\n'
    r'\s*target_compile_definitions\(\$\{COMPONENT_LIB\} PRIVATE '
    r'CRASH_AT_BOOT=\$\{CRASH_AT_BOOT\}\)\s*\n\s*endif\(\)')
CRASH_HOOK_RE = re.compile(
    r'extern "C" void app_main\(\) \{\s*\n'
    r'\s*#if CRASH_AT_BOOT\s*\n'
    r'\s*//[^\n]*\n'
    r'\s*vTaskDelay\(pdMS_TO_TICKS\(2000\)\);\s*\n'
    r'\s*\*static_cast<volatile int\*>\(nullptr\) = 1;\s*\n'
    r'\s*#endif')


def crash_hook_problems(root, example):
    """Problems with example's -DCRASH_AT_BOOT=1 hook: a DEFINED guard
    in main/CMakeLists.txt forwarding the value, and the 2 s delay and
    volatile null deref as the first statements of app_main in
    main.cpp, so the image panics before confirming itself."""
    problems = []
    cmake = os.path.join(root, 'examples', 'idf', example, 'main', 'CMakeLists.txt')
    with open(cmake, encoding='utf-8') as f:
        if not CRASH_DEFINE_RE.search(f.read()):
            problems.append(f'{cmake}: no DEFINED CRASH_AT_BOOT definition')
    cpp = os.path.join(root, 'examples', 'idf', example, 'main', 'main.cpp')
    with open(cpp, encoding='utf-8') as f:
        if not CRASH_HOOK_RE.search(f.read()):
            problems.append(f'{cpp}: no CRASH_AT_BOOT hook at the top of app_main')
    return problems


class CrashAtBootHook(unittest.TestCase):
    def test_bluetooth_crash_at_boot_hook(self):
        # Scenario: examples/idf/full (d4e3a26) and examples/idf/minimal
        # build a -DCRASH_AT_BOOT=1 image that panics after a 2 s delay,
        # before confirming itself, so the bootloader rolls back; the
        # bluetooth example has no such hook, so its crash image cannot
        # be built or its core dump verified. Copy the hook into
        # examples/idf/bluetooth: a DEFINED CRASH_AT_BOOT definition in
        # main/CMakeLists.txt and, at the top of app_main in main.cpp, a
        # 2 s vTaskDelay then a volatile null deref, with no behaviour
        # change when the definition is unset. No ESP-IDF, no board:
        # the check reads the files only.
        self.assertEqual(crash_hook_problems(ROOT, 'bluetooth'), [])


if __name__ == '__main__':
    unittest.main()
