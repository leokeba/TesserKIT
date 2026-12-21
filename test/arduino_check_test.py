#!/usr/bin/env python3
"""Host tests of scripts/arduino_check.sh's verdict on sibling warnings.

The check collects the warnings the sibling sources emit during the Arduino
builds (arduino_check.sh, "Warnings from the sibling sources") and prints
them; the arduino-check-warnings card makes a deprecation warning fail it:
a `-Wdeprecated` line among the collected warnings must set FAIL=1, while
unrelated warnings must still only print.

The tests drive the script with a fake PlatformIO (the PIO= override) in a
temporary directory: the fake `run` writes a firmware.bin and prints one
library compile line plus one warning line into the verbose log the script
greps, the fake `--version` and `project metadata` answer the summary and
the syntax pass, and a fake cross compiler stands in for the toolchain (it
fails on the `-include /nonexistent.h` the syntax pass's negative control
appends, so the control keeps meaning). No PlatformIO download, no ESP32
toolchain, no board.

  python3 test/arduino_check_test.py [-v]
"""
import os
import shutil
import stat
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..'))
CHECK = os.path.join(ROOT, 'scripts', 'arduino_check.sh')

# The fake cross compiler: the syntax pass appends "-include /nonexistent.h"
# for its negative control and requires that call to fail; every other call
# must succeed (the flags name files this test never creates).
FAKE_COMPILER = '''#!/bin/sh
prev=''
for arg in "$@"; do
    if [ "$prev" = "-include" ]; then
        [ -e "$arg" ] || exit 1
    fi
    prev="$arg"
done
exit 0
'''

# The fake PlatformIO, answering the three calls arduino_check.sh makes:
#   run -e <env> [-v]: writes .pio/build/<env>/firmware.bin in the cwd (the
#     size table needs it), prints one library compile line whose last field
#     is $FAKE_SRC, a .cpp under the fake TesserAPI's src (the syntax pass
#     extracts it), and $FAKE_WARNING (the sibling-warning collection greps
#     the verbose logs for it).
#   --version: a version line, for the summary.
#   project metadata -e <env> --json-output: the env's cxx_path JSON, for
#     toolchain_bin.
FAKE_PIO = '''#!/usr/bin/env bash
env=''
cmd=''
while [ $# -gt 0 ]; do
    case $1 in
        run) cmd=run ;;
        project|metadata) cmd=metadata ;;
        --version) echo 'Fake PlatformIO Core, version 0.0.0 (test)'; exit 0 ;;
        -e) env=$2; shift ;;
        --json-output|-v) ;;
    esac
    shift
done
if [ "$cmd" = metadata ]; then
    printf '{"%s": {"cxx_path": "%s/xtensa-esp32-elf-g++"}}\\n' "$env" "$FAKE_TC"
    exit 0
fi
mkdir -p ".pio/build/$env"
head -c 65536 /dev/zero > ".pio/build/$env/firmware.bin"
echo "$FAKE_TC/xtensa-esp32-elf-g++ -c -o .pio/build/$env/ble_transport.o -I.pio/libdeps/$env/TesserAPI/src $FAKE_SRC"
echo "$FAKE_WARNING"
exit 0
'''

# The card's scenario, as the compiler writes it: TesserAPI's NimBLE build
# deprecates BLE2902 (NimBLE adds the descriptor itself), so a branch that
# reintroduces `new BLE2902()` outside its CONFIG_BLUEDROID_ENABLED guard
# warns here. {src} is the fake TesserAPI source's path.
DEPRECATION_WARNING = ("{src}:93:33: warning: 'BLE2902::BLE2902()' is "
                       "deprecated: NimBLE adds the descriptor itself "
                       "[-Wdeprecated-declarations]")

# An unrelated new warning: the check must not fail on warnings that are not
# deprecations. {src} is the fake TesserAPI source's path.
PLAIN_WARNING = "{src}:57:9: warning: unused variable 'tx' [-Wunused-variable]"


def run_arduino_check(warning, pio_on_path=False, pio_bare=False):
    """Run scripts/arduino_check.sh in a temporary build directory against a
    fake PlatformIO whose every build prints `warning` ({src} filled in)
    beside one library compile line. Returns the completed process.

    With pio_on_path the fake PlatformIO is named `pio` in a directory placed
    first on PATH and PIO is left unset, so the script must find it on PATH.
    With pio_bare the fake PlatformIO is likewise named `pio` first on PATH,
    but PIO is set to the bare word 'pio', so the script must resolve the
    bare override to that binary rather than recursing on its own wrapper;
    warning None prints no warning line (a clean, warning-free build)."""
    tmp = tempfile.mkdtemp(prefix='arduino-check-')
    try:
        # The sibling worktrees: the script insists each has a library.json.
        # TesserKIT is the real repository; the other three are fake here,
        # TesserAPI's src holding the compiled source and the warning's path.
        api = os.path.join(tmp, 'TesserAPI')
        src_dir = os.path.join(api, 'src', 'tesser', 'transports')
        os.makedirs(src_dir)
        with open(os.path.join(api, 'library.json'), 'w') as f:
            f.write('{"name": "fake TesserAPI"}\n')
        src = os.path.join(src_dir, 'ble_transport.cpp')
        with open(src, 'w') as f:
            f.write('// fake\n')
        for name in ('TesserUI', 'NowTP'):
            d = os.path.join(tmp, name)
            os.makedirs(d)
            with open(os.path.join(d, 'library.json'), 'w') as f:
                f.write('{"name": "fake"}\n')

        def exe(path, text):
            with open(path, 'w') as f:
                f.write(text)
            os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)

        tcbin = os.path.join(tmp, 'tcbin')
        os.makedirs(tcbin)
        exe(os.path.join(tcbin, 'xtensa-esp32-elf-g++'), FAKE_COMPILER)
        bindir = os.path.join(tmp, 'bin')
        os.makedirs(bindir)
        pio_name = 'pio' if (pio_on_path or pio_bare) else 'fake-pio'
        exe(os.path.join(bindir, pio_name), FAKE_PIO)

        env = dict(os.environ,
                   TESSERAPI_DIR=api, TESSERUI_DIR=os.path.join(tmp, 'TesserUI'),
                   NOWTP_PATH=os.path.join(tmp, 'NowTP'),
                   FAKE_TC=tcbin, FAKE_SRC=src,
                   FAKE_WARNING='' if warning is None else warning.format(src=src))
        if pio_on_path:
            # The script must find PlatformIO on PATH: PIO unset (pop it in
            # case the environment carries one) and the fake `pio` first on PATH.
            env.pop('PIO', None)
            env['PATH'] = bindir + os.pathsep + env['PATH']
        elif pio_bare:
            # The bare-word override: PIO holds just 'pio', no slash, and the
            # fake `pio` is first on PATH, so a correct resolution runs it.
            env['PIO'] = 'pio'
            env['PATH'] = bindir + os.pathsep + env['PATH']
        else:
            env['PIO'] = os.path.join(bindir, pio_name)
        return subprocess.run(['bash', CHECK, os.path.join(tmp, 'build')],
                              capture_output=True, text=True, timeout=300,
                              env=env, cwd=tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


class SiblingWarnings(unittest.TestCase):
    def test_deprecation_warning_fails(self):
        # A sibling source warns with -Wdeprecated-declarations (the card's
        # BLE2902 scenario): scripts/arduino_check.sh must print the warning
        # and exit non-zero, so the CI's arduino job fails on it.
        result = run_arduino_check(DEPRECATION_WARNING)
        self.assertNotEqual(result.returncode, 0,
                            'the check passed with a deprecation warning:\n'
                            + result.stdout + result.stderr)
        # The list still prints, and the summary says why it failed.
        self.assertIn('-Wdeprecated-declarations', result.stdout)
        self.assertIn('deprecation', result.stderr)

    def test_plain_warning_still_passes(self):
        # Unrelated new warnings must not block: only -Wdeprecated warnings
        # fail the check, so a [-Wunused-variable] line from a sibling source
        # still prints and the script exits 0. This guards the change from
        # failing on any warning: with a too-broad match this case fails
        # (the script exits 1 on the unused variable).
        result = run_arduino_check(PLAIN_WARNING)
        self.assertEqual(result.returncode, 0,
                         'the check failed on an unrelated warning:\n'
                         + result.stdout + result.stderr)
        self.assertIn('-Wunused-variable', result.stdout)
        self.assertIn('arduino_check: OK', result.stdout)


class PioOnPath(unittest.TestCase):
    def test_pio_on_path_clean_build(self):
        # The script resolves PlatformIO at startup. When `pio` is on PATH and
        # PIO is unset it sets PIO_CMD=(pio), a bare word, and defines the
        # wrapper `pio() { "${PIO_CMD[@]}" "$@"; }`. Expanding PIO_CMD inside
        # that wrapper resolves `pio` to the function itself, not the binary:
        # unbounded recursion, SIGSEGV in the `( cd "$proj" && pio run ... )`
        # subshell, a 0-byte build log, and the script exits 1 before the fake
        # PlatformIO ever runs (measured on the bench 2026-12-17: pio 6.2.0).
        # The fix resolves the binary path once at startup (a path word never
        # looks up functions), so a clean, warning-free build completes.
        #
        # This case runs the script with PIO unset and a directory holding the
        # fake `pio` prepended to PATH. Before the fix it exited 1 with an
        # empty build log (the wrapper's recursion segfaulted the first build);
        # with the binary resolved to a path the run completes.
        result = run_arduino_check(None, pio_on_path=True)
        self.assertEqual(result.returncode, 0,
                         'the check failed with pio on PATH:\n'
                         + result.stdout + result.stderr)
        # The whole pipeline ran: every build and syntax pass finished, and the
        # size table's rows exist only for firmwares the fake pio wrote.
        self.assertIn('arduino_check: OK', result.stdout)
        self.assertIn('| Minimal | esp32dev |', result.stdout)
        # The summary names the fake PlatformIO's own --version answer, so it
        # was the `pio` on PATH that ran, not a real one or the uvx fallback.
        self.assertIn('Built with: Fake PlatformIO', result.stdout)


class BareWordPio(unittest.TestCase):
    def test_bare_word_pio_clean_build(self):
        # The PIO= override branch (scripts/arduino_check.sh:48-49) stores
        # whatever PIO holds verbatim. With PIO=pio, a bare word, PIO_CMD
        # becomes (pio) and the wrapper pio() at :59 recurses to itself:
        # functions shadow PATH, so it segfaults even with pio installed,
        # the same failure b2c2faa fixed for the PIO-unset PATH case.
        # This case runs the script with PIO=pio (the bare word) and a
        # directory holding the fake `pio` prepended to PATH. Before the fix
        # the wrapper recursed and segfaulted the first build, so the script
        # exited 1 with an empty build log; with the bare word resolved (or
        # the wrapper renamed so it cannot shadow PATH) the run completes.
        result = run_arduino_check(None, pio_bare=True)
        self.assertEqual(result.returncode, 0,
                         'the check failed with PIO=pio (bare word):\n'
                         + result.stdout + result.stderr)
        # The whole pipeline ran: every build and syntax pass finished, and the
        # size table's rows exist only for firmwares the fake pio wrote.
        self.assertIn('arduino_check: OK', result.stdout)
        self.assertIn('| Minimal | esp32dev |', result.stdout)
        # The summary names the fake PlatformIO's own --version answer, so it
        # was the bare-word `pio` on PATH that ran, not a real one or uvx.
        self.assertIn('Built with: Fake PlatformIO', result.stdout)


if __name__ == '__main__':
    unittest.main()