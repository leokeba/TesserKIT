#!/usr/bin/env python3
"""Host tests of tk coredump's ELF search: the stored dump holds the crashed
build's ELF sha256 (its ESP_CORE_DUMP_INFO note), and tk must find that
build's .elf by hash instead of being given --elf, because decoding against
the wrong ELF gives a plausible but false backtrace.
The fake dumps and ELFs follow ESP-IDF's core_dump_elf.c (core_dump_header_t,
then an ELF core file whose PT_NOTE segment holds the note: a version and the
app ELF's sha256 as hex, NUL-padded) and esp-coredump's corefile/loader.py,
which reads the same layout. No board, no ESP-IDF.
Two cases read a real board's dump instead of a fake one
(test/tk_coredump_real.bin, gledopto-d's stored dump kept without its memory
segments), so the parser is pinned against the device's own bytes: its padding,
note order and header size.

The file also hosts tk flash --wait's online wait (wait_online, wait_console)
the same way, against fake boards, a fake console serial and a fake HTTP: a
board with a port waits on its console, a URL-only board keeps the HTTP wait.
No board, no serial port, no network.

  python3 test/tk_test.py [-v]
"""
import contextlib
import glob
import hashlib
import io
import json
import os
import struct
import subprocess
import sys
import tempfile
import types
import time
import unittest
import unittest.mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', 'scripts'))
import tk  # noqa: E402

TK_PY = os.path.join(HERE, '..', 'scripts', 'tk.py')
# ESP-IDF's core_dump_elf.c: ELF_ESP_CORE_DUMP_INFO_TYPE and the note's name.
ESP_CORE_DUMP_INFO = b'ESP_CORE_DUMP_INFO'
ESP_CORE_DUMP_INFO_TYPE = 8266
PT_NOTE = 4

# A real board's dump, for the cases at the end of CoreDumpElfSha: gledopto-d's
# (ESP32-D0WD-V3 rev 3.1) stored core dump, saved 2026-12-07, core dump format
# version 0x0104 (ESP-IDF 6.x's core_dump_elf.c); the crashed build's ELF sha256
# prefix it stores is 84019eba5. The board wrote 7776 bytes whose
# ESP_CORE_DUMP_INFO note sits in the LAST PT_NOTE segment, after twelve PT_LOAD
# memory segments that can hold a saved Wi-Fi password, so the fixture keeps
# only the core header, the ELF header, all 14 phdrs and both PT_NOTE segments
# (the six CORE register notes, then the info note) as the board wrote them --
# 4444 bytes -- and drops the memory and the checksum tail; phdr[13].p_offset
# (7420 -> 4148) is the one field adjusted, for the note segment's new place
# after the cut. The board's full dump: sha256
# d4797934e1e0ce636d09a7c51f49a3ee271db716e04335321aa6f679ab67da09.
REAL_DUMP = os.path.join(HERE, 'tk_coredump_real.bin')


def make_dump(sha_hex, version=0x0104, chip_rev=3):
    """A core dump file as IDF 6.1 writes one: a core_dump_header_t (data_len,
    version, chip_rev for 0x0104; five fields for 0x0101), then an ELF core
    file with one PT_NOTE segment holding the ESP_CORE_DUMP_INFO note, then
    the checksum (32 bytes for the SHA256 versions, 4 for the CRC ones)."""
    name = ESP_CORE_DUMP_INFO + b'\0'
    desc = struct.pack('<I', version) + sha_hex.encode('ascii').ljust(66, b'\0')
    note = struct.pack('<III', len(name), len(desc), ESP_CORE_DUMP_INFO_TYPE)
    note += name + b'\0' * (-len(name) % 4)
    note += desc + b'\0' * (-len(desc) % 4)
    elf = (b'\x7fELF\x01\x01\x01\x00' + b'\0' * 8            # e_ident
           + struct.pack('<HHI', 4, 94, 1)                    # ET_CORE, EM_XTENSA, version
           + struct.pack('<III', 0, 52, 0)                    # entry, phoff, shoff
           + struct.pack('<I', 0)                             # flags
           + struct.pack('<HHHHHH', 52, 32, 1, 0, 0, 0))      # sizes, phnum, shnum, shstrndx
    elf += struct.pack('<IIIIIIII', PT_NOTE, len(elf) + 32, 0, 0, len(note), len(note), 0, 0)
    elf += note
    if version == 0x0104:
        hdr = struct.pack('<III', 0, version, chip_rev)
    elif version == 0x0101:  # EspCoreDumpV2Header: task_num, tcbsz, segs_num too
        hdr = struct.pack('<IIIII', 0, version, 1, 1024, 1)
    else:
        raise ValueError(f'no header layout for {version:#06x}')
    checksum_len = 32 if version in (0x0101, 0x0103, 0x0104) else 4
    hdr = struct.pack('<I', len(hdr) + len(elf) + checksum_len) + hdr[4:]
    return hdr + elf + b'\0' * checksum_len


def write_file(dirpath, name, data):
    path = os.path.join(dirpath, name)
    with open(path, 'wb') as f:
        f.write(data)
    return path, hashlib.sha256(data).hexdigest()


def run_tk(*args, **env_over):
    """tk as the host tests run it: a bogus IDF_PATH so a decode attempt fails
    at once instead of sourcing ESP-IDF's export.sh (the search is what these
    cases are about; decoding a fake dump cannot work either way), and no
    TK_ELF_PATH/TK_BUILD_ROOT so the search stays inside the case's own
    directories instead of walking the bench's builds."""
    env = dict(os.environ, IDF_PATH='/nonexistent-esp-idf', TK_ELF_PATH='', TK_BUILD_ROOT='')
    env.update(env_over)
    return subprocess.run([sys.executable, TK_PY, *args], capture_output=True,
                          text=True, timeout=60, env=env)


class CoreDumpElfSha(unittest.TestCase):
    def test_reads_the_note(self):
        # The 9 hex characters CONFIG_APP_RETRIEVE_LEN_ELF_SHA=9 stores.
        with tempfile.TemporaryDirectory() as d:
            path, _ = write_file(d, 'dump.bin', make_dump('6e051628b'))
            self.assertEqual(tk.core_dump_elf_sha(path), '6e051628b')

    def test_other_versions(self):
        sha = hashlib.sha256(b'an app').hexdigest()
        with tempfile.TemporaryDirectory() as d:
            for version in (0x0101, 0x0104):
                path, _ = write_file(d, f'dump-{version:x}.bin', make_dump(sha, version=version))
                self.assertEqual(tk.core_dump_elf_sha(path), sha, f'version {version:#06x}')

    def test_no_hash(self):
        with tempfile.TemporaryDirectory() as d:
            # Not a core dump at all, and an old raw (BIN) dump: no ELF inside.
            path, _ = write_file(d, 'junk.bin', b'not a dump at all' * 8)
            self.assertIsNone(tk.core_dump_elf_sha(path))
            raw = struct.pack('<II', 40, 0x0002) + b'\0' * 32  # a BIN_V2 header, no ELF
            path, _ = write_file(d, 'raw.bin', raw)
            self.assertIsNone(tk.core_dump_elf_sha(path))
            self.assertIsNone(tk.core_dump_elf_sha(os.path.join(d, 'missing.bin')))

    def test_real_dump(self):
        # The parser accepts the device's own bytes without changes: the 9 hex
        # characters CONFIG_APP_RETRIEVE_LEN_ELF_SHA stores, out of the real
        # note's layout (a 19-byte name with its NUL, one alignment byte, a
        # 72-byte desc), after walking the six CORE register notes first.
        # The fixture and what was cut from it: the REAL_DUMP comment above.
        self.assertEqual(tk.core_dump_elf_sha(REAL_DUMP), '84019eba5')

    def test_real_dump_doctored(self):
        # The pin is sensitive to the bytes it reads: flip one byte of the
        # note's name or of its NUL padding and the parser reads nothing.
        with open(REAL_DUMP, 'rb') as f:
            data = bytearray(f.read())
        note = bytes(data).index(tk.ESP_CORE_DUMP_INFO)  # the name, NUL included
        namesz = struct.unpack_from('<I', data, note - 12)[0]  # the note's own namesz
        desc = note + namesz + ((-namesz) % 4)  # where the parser puts the desc
        pad_at = data.index(b'\0', desc + 4)  # the first NUL after the version + hash
        with tempfile.TemporaryDirectory() as d:
            for what, at in (('name', note + namesz - 1), ('padding', pad_at)):
                doctored = bytearray(data)
                doctored[at] ^= 0xFF
                path, _ = write_file(d, f'doctored-{what}.bin', bytes(doctored))
                self.assertIsNone(tk.core_dump_elf_sha(path), what)


class FindBuildElf(unittest.TestCase):
    def test_finds_the_match_not_the_first(self):
        with tempfile.TemporaryDirectory() as d:
            # The wrong build's ELF comes first in the search order: hashing
            # every candidate is what keeps it out.
            wdir, rdir = os.path.join(d, 'wrong'), os.path.join(d, 'right')
            os.makedirs(wdir)
            os.makedirs(rdir)
            wpath, wsha = write_file(wdir, 'tesserkit_full.elf', b'wrong build')
            rpath, rsha = write_file(rdir, 'tesserkit_classic.elf', b'the crashed build')
            self.assertFalse(wsha.startswith(rsha[:9]))
            found = tk.find_build_elf(rsha[:9], [wdir, rdir])
            self.assertEqual(found, (rpath, rsha))

    def test_no_match_and_missing_dirs(self):
        with tempfile.TemporaryDirectory() as d:
            write_file(d, 'tesserkit_full.elf', b'wrong build')
            self.assertIsNone(tk.find_build_elf('deadbee12', [d]))
            # A directory that is not there is skipped, not an error.
            found = tk.find_build_elf('deadbee12', [os.path.join(d, 'gone')])
            self.assertIsNone(found)


class CoredumpCli(unittest.TestCase):
    def test_cli_finds_the_crashed_build(self):
        with tempfile.TemporaryDirectory() as d:
            rpath, rsha = write_file(d, 'right.elf', b'the crashed build')
            wpath, _ = write_file(d, 'wrong.elf', b'wrong build')
            dump, _ = write_file(d, 'dump.bin', make_dump(rsha[:9]))
            r = run_tk('coredump', '--file', dump, '--search', d)
            self.assertIn(f'crashed build: sha256 {rsha[:9]}', r.stdout)
            self.assertIn(rpath, r.stdout)       # where it found it
            self.assertNotIn(wpath, r.stdout)    # the wrong one never used

    def test_cli_uses_tk_elf_path(self):
        # The bench sets TK_ELF_PATH (colon-separated directories of builds):
        # the dump's hash finds the ELF there, with no --search.
        with tempfile.TemporaryDirectory() as d:
            rpath, rsha = write_file(d, 'right.elf', b'the crashed build')
            write_file(d, 'wrong.elf', b'wrong build')
            dump, _ = write_file(d, 'dump.bin', make_dump(rsha[:9]))
            r = run_tk('coredump', '--file', dump, TK_ELF_PATH=d)
            self.assertIn(rpath, r.stdout)
            self.assertNotIn('wrong.elf', r.stdout)    # the wrong one never used

    def test_cli_no_match_exits(self):
        with tempfile.TemporaryDirectory() as d:
            write_file(d, 'wrong.elf', b'wrong build')
            dump, _ = write_file(d, 'dump.bin', make_dump('deadbee12'))
            r = run_tk('coredump', '--file', dump, '--search', d)
            self.assertEqual(r.returncode, 1)    # non-zero, without decoding
            self.assertIn('crashed build: sha256 deadbee12', r.stdout)
            self.assertIn(d, r.stdout)           # the places it looked
            self.assertNotIn('decoding against', r.stdout)


class ExampleElfShaDefaults(unittest.TestCase):
    def test_all_example_defaults_store_the_full_elf_sha(self):
        # Scenario, copied from CoredumpCli.test_cli_finds_the_crashed_build
        # above (the CLI finding the crashed build's ELF by the dump's hash):
        # a crash is only identifiable when the dump holds the whole hash.
        # ESP-IDF's CONFIG_APP_RETRIEVE_LEN_ELF_SHA defaults to 9, so
        # panic.c prints 9 hex digits and core_dump_elf.c stores 9 chars in
        # the dump; the crashed image can then only be found by hashing
        # candidate ELFs (2026-12-17 runs: 3cb6fb059, 75553134e, c25ba3873).
        # Leo's scope (2026-12-19): every example, so the panic line and the
        # dump hold the full 64-hex sha256, equal to `sha256sum` of the
        # build's ELF. The capture side (tk.core_dump_elf_sha) already returns
        # a full sha; this pins the config that produces it: cmake/app.defaults
        # sets it, every example reads that file, and none (nor a profile of
        # full's) sets another length.
        root = os.path.join(HERE, '..')
        key = 'CONFIG_APP_RETRIEVE_LEN_ELF_SHA='
        with open(os.path.join(root, 'cmake', 'app.defaults'), encoding='utf-8') as f:
            self.assertIn(key + '64', f.read().splitlines())
        for name in ('minimal', 'bluetooth', 'full'):
            example = os.path.join(root, 'examples', 'idf', name)
            with open(os.path.join(example, 'CMakeLists.txt'), encoding='utf-8') as f:
                self.assertIn('"${TESSERKIT_PATH}/cmake/app.defaults', f.read(), name)
            own = (glob.glob(os.path.join(example, 'sdkconfig.defaults*'))
                   + glob.glob(os.path.join(example, 'profiles', '*')))
            self.assertTrue(own, name)
            for path in own:
                with open(path, encoding='utf-8') as f:
                    self.assertNotIn(key, f.read(), path)


def run_gcc(d, cmake_args, filt=None, repo=None, **env_over):
    """`tk test <repo> --gcc` with a fake docker on PATH: it records its argv
    (one argument per line, the bash script included) to d/docker-argv, so a
    case can check the command tk builds without Docker. cmake_args is the
    TK_CMAKE_ARGS value the case sets, filt the per-case filter to pass,
    repo the repository to test (default tk.KIT; a stand-in application
    directory for the application cases), and env_over more TK_* variables;
    returns the run and the recorded lines (empty if the fake docker never
    ran)."""
    bindir = os.path.join(d, 'bin')
    os.makedirs(bindir)
    fake = os.path.join(bindir, 'docker')
    log = os.path.join(d, 'docker-argv')
    with open(fake, 'w') as f:
        f.write("#!/bin/sh\nprintf '%s\\n' \"$@\" > \"$DOCKER_LOG\"\n")
    os.chmod(fake, 0o755)
    env = {'TK_CMAKE_ARGS': cmake_args, 'DOCKER_LOG': log,
           'PATH': f'{bindir}{os.pathsep}{os.environ["PATH"]}'}
    env.update(env_over)
    args = ['test', repo or tk.KIT] + ([filt] if filt else []) + ['--gcc']
    r = run_tk(*args, **env)
    return r, (open(log).read().splitlines() if os.path.exists(log) else [])


class GccCmakeArgs(unittest.TestCase):
    def test_gcc_configure_carries_tk_cmake_args(self):
        # Scenario: the bench sets TK_CMAKE_ARGS to FetchContent's local copies
        # because its downloads stall, e.g.
        # -DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON=<host dir>. tk test --gcc
        # configures inside the gcc:14 container: the option must reach the
        # in-container cmake configure line, as the host configure gets it,
        # or the container fetches ArduinoJson from the network instead of
        # using the local copy.
        with tempfile.TemporaryDirectory() as d:
            local = os.path.join(d, 'arduinojson-src')
            os.makedirs(local)
            opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
            r, lines = run_gcc(d, opt)
            self.assertEqual(r.returncode, 0, r.stderr)
            configures = [ln for ln in lines if 'cmake -S' in ln]
            self.assertEqual(len(configures), 1, f'one configure line, got {configures}')
            self.assertIn(opt, configures[0])

    def test_gcc_mounts_the_paths_they_point_at(self):
        # Scenario: TK_CMAKE_ARGS' local copies live on the host, outside the
        # repository's parent — the one thing the gcc branch mounts (at /src,
        # so CMake finds the siblings). The container's cmake cannot see a
        # path docker was not given: tk must derive extra -v mounts from the
        # options, at the same path inside the container, because the
        # configure line passes each option's value as it is on the host.
        with tempfile.TemporaryDirectory() as d:
            local = os.path.join(d, 'arduinojson-src')
            os.makedirs(local)
            opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
            r, lines = run_gcc(d, opt)
            self.assertEqual(r.returncode, 0, r.stderr)
            mounts = [lines[i + 1] for i, ln in enumerate(lines) if ln == '-v']
            self.assertIn(f'{local}:{local}', mounts)

    def test_gcc_without_cmake_args_configures_plainly(self):
        # Scenario: a machine whose downloads do not stall, so TK_CMAKE_ARGS is
        # unset: `tk test --gcc` must build the docker command as it was before
        # the fix -- the in-container configure exactly
        # `cmake -S . -B /b -Wno-dev`, no extra -D options and no extra -v
        # mount beyond the repository's parent at /src -- so the job still
        # configures normally where downloads work (the card's other half).
        with tempfile.TemporaryDirectory() as d:
            r, lines = run_gcc(d, '')
            self.assertEqual(r.returncode, 0, r.stderr)
            # The configure line is the one from before the fix: cmake_extra()
            # is empty, so nothing sits between -Wno-dev and the redirection.
            scripts = [ln for ln in lines if 'cmake -S' in ln]
            self.assertEqual(len(scripts), 1, f'one script line, got {scripts}')
            self.assertIn('cmake -S . -B /b -Wno-dev >/dev/null', scripts[0])
            self.assertNotIn('-D', scripts[0])
            # And docker gets no mount beyond the repository's parent at /src:
            # no option names a host path, so cmake_mounts() adds nothing.
            mounts = [lines[i + 1] for i, ln in enumerate(lines) if ln == '-v']
            self.assertEqual(mounts, [f'{os.path.dirname(tk.KIT)}:/src'])


def run_cmd_build_result(d, env_over, sibling_dir=None, lock=None,
                         defines=None, pinned=False, flash=None, flash_calls=None,
                         erase=None, out=None, profile='psram'):
    """`tk.cmd_build` for `profile` with `idf_shell` stubbed: it
    records the idf.py command line instead of running ESP-IDF and leaves an
    empty tk-build.log (which cmd_build reads on success). kit_here() and
    pins() are stubbed to a stand-in TesserKIT checkout (examples/idf/full
    with a CMakeLists.txt) and a deps.lock (TesserAPI, plus tsesp when
    `lock` names it); the TesserAPI checkout is a plain directory, so
    sibling() finds it through TESSERAPI_PATH in env_over, unless
    sibling_dir stubs sibling() itself. With `pinned`, pinned_sources is
    stubbed to record its `skip` argument and return a TSESP_PATH only
    when tsesp is not skipped. With `flash` naming a board, `cmd_flash` is
    stubbed to record a copy of the namespace it was handed in
    `flash_calls` (a list the caller supplies), instead of flashing.
    With `out` naming a list, the build's stdout is appended to it.
    Returns (commands, exit code or 0, stderr, pinned_sources `skip` calls)."""
    kit = os.path.join(d, 'kit')
    example = os.path.join(kit, tk.PROFILES[profile][0])
    os.makedirs(example, exist_ok=True)
    api = os.path.join(d, 'TesserAPI')
    os.makedirs(api, exist_ok=True)
    bdir = os.path.join(d, 'build')
    commands = []
    pinned_calls = []

    def fake_idf_shell(command, cwd=None):
        commands.append(command)
        open(os.path.join(bdir, 'tk-build.log'), 'w').close()
        if 'reconfigure' in command:
            # A reconfigure creates the sdkconfig, as ESP-IDF does: later
            # builds then see an existing sdkconfig and skip reconfiguring.
            open(os.path.join(bdir, 'sdkconfig'), 'w').close()
        return 0

    def fake_pinned_sources(owner, skip=frozenset()):
        pinned_calls.append(skip)
        env = {'TESSERAPI_PATH': api}
        if 'tsesp' not in skip:
            env['TSESP_PATH'] = os.path.join(d, 'tsesp')
        return env

    # `erase` stays off the namespace unless a caller passes it: the
    # build parser defines no --erase yet, so a --flash hand-off must
    # supply the default, and a given value must pass through unchanged.
    a = types.SimpleNamespace(example=None, profile=profile, target=None,
                              pinned=pinned, dir=bdir, config=[],
                              define=['-DTAILSCALE=y'] if defines is None else defines,
                              verbose=False, flash=flash)
    if erase is not None:
        a.erase = erase
    # DEV is the beside-checkouts fallback (sibling()): point it at the
    # stand-in, so a real tsesp checkout beside the repository under test
    # can't leak into a "no checkout" case.
    patches = [unittest.mock.patch.object(tk, 'kit_here', return_value=kit),
               unittest.mock.patch.object(tk, 'DEV', d),
               unittest.mock.patch.object(tk, 'pins', return_value=lock or {'TesserAPI': '0' * 40}),
               unittest.mock.patch.object(tk, 'idf_shell', side_effect=fake_idf_shell)]
    if pinned:
        patches.append(unittest.mock.patch.object(tk, 'pinned_sources',
                                                  side_effect=fake_pinned_sources))
    if sibling_dir is not None:
        patches.append(unittest.mock.patch.object(tk, 'sibling', return_value=sibling_dir))
    if flash_calls is not None:
        def record_flash(a):
            flash_calls.append(types.SimpleNamespace(**vars(a)))
        patches.append(unittest.mock.patch.object(tk, 'cmd_flash', side_effect=record_flash))
    err = io.StringIO()
    out_stream = io.StringIO()
    with unittest.mock.patch.dict(os.environ, env_over, clear=True), \
            contextlib.ExitStack() as stack:
        for patch in patches:
            stack.enter_context(patch)
        try:
            with contextlib.redirect_stdout(out_stream), \
                    contextlib.redirect_stderr(err):
                tk.cmd_build(a)
            code = 0
        except SystemExit as e:
            code = e.code if isinstance(e.code, int) else 1
    if out is not None:
        out.append(out_stream.getvalue())
    return commands, code, err.getvalue(), pinned_calls


def run_cmd_build(d, env_over, sibling_dir=None, lock=None, defines=None, pinned=False):
    commands, code, err, _ = run_cmd_build_result(d, env_over, sibling_dir, lock,
                                                  defines, pinned)
    if code:
        raise SystemExit(code)
    return commands


class BuildPathEnv(unittest.TestCase):
    def test_build_forwards_tsesp_path(self):
        # Scenario: TSESP_PATH names an existing tsesp checkout, but tsesp is
        # not in deps.lock. `tk build psram -D TAILSCALE=y` must forward
        # TSESP_PATH into the idf.py command's exports (as the sibling
        # <NAME>_PATH vars are), so CMake's ENV{TSESP_PATH} check in
        # examples/idf/full/CMakeLists.txt finds that clone instead of
        # defaulting to a checkout beside TesserKIT. The deps.lock sibling
        # (TesserAPI, found through TESSERAPI_PATH) keeps its own entry.
        with tempfile.TemporaryDirectory() as d:
            tsesp = os.path.join(d, 'tsesp')
            os.makedirs(tsesp)
            api = os.path.join(d, 'TesserAPI')
            commands = run_cmd_build(d, {'TSESP_PATH': tsesp, 'TESSERAPI_PATH': api})
            self.assertEqual(len(commands), 1, f'one idf.py command, got {commands}')
            self.assertIn(f'TSESP_PATH="{tsesp}"', commands[0])
            self.assertIn(f'TESSERAPI_PATH="{api}"', commands[0])
            self.assertIn('-DTAILSCALE=y', commands[0])

    def test_stamp_env_records_forwarded_tsesp_path(self):
        # Scenario: TSESP_PATH names an existing tsesp checkout that is not
        # in deps.lock, so cmd_build forwards it into env (scripts/tk.py
        # forwarding loop) and records that env in the build's stamp
        # (d/build/tk-stamp.json, written from `want`). Running the build
        # again with a different existing TSESP_PATH must leave the stamp's
        # env carrying the second value, so a changed forwarded path is
        # visible in the stamp (and differs from the first run's stamp).
        with tempfile.TemporaryDirectory() as d:
            first = os.path.join(d, 'tsesp-first')
            second = os.path.join(d, 'tsesp-second')
            os.makedirs(first)
            os.makedirs(second)
            api = os.path.join(d, 'TesserAPI')
            stamp_file = os.path.join(d, 'build', 'tk-stamp.json')
            run_cmd_build(d, {'TSESP_PATH': first, 'TESSERAPI_PATH': api})
            with open(stamp_file) as f:
                self.assertEqual(json.load(f)['env']['TSESP_PATH'], first)
            commands = run_cmd_build(d, {'TSESP_PATH': second, 'TESSERAPI_PATH': api})
            self.assertIn(f'TSESP_PATH="{second}"', commands[0])
            with open(stamp_file) as f:
                stamp = json.load(f)
            self.assertEqual(stamp['env']['TSESP_PATH'], second)
            self.assertEqual(stamp['env']['TESSERAPI_PATH'], api)

    def test_build_warns_when_sdkconfig_defaults_change(self):
        # Scenario: the project's sdkconfig.defaults, its
        # sdkconfig.defaults.<target> and profiles/* are hashed into
        # tk-stamp.json when the build's sdkconfig is created. A rebuild
        # with unchanged defaults warns about nothing; after an edit, a
        # rebuild warns (naming the build directory and the remedy) on
        # every run, keeping the old hash, until the sdkconfig is removed
        # and created anew; editing only a profiles/* file warns too, and
        # so does editing the kit's shared cmake/app.defaults.
        with tempfile.TemporaryDirectory() as d:
            example = os.path.join(d, 'kit', 'examples', 'idf', 'full')
            defaults = os.path.join(example, 'sdkconfig.defaults')
            target_defaults = os.path.join(example, 'sdkconfig.defaults.esp32s3')
            profile = os.path.join(example, 'profiles', 'psram.defaults')
            os.makedirs(os.path.dirname(profile))
            os.makedirs(os.path.join(d, 'TesserAPI'))
            bdir = os.path.join(d, 'build')
            stamp_file = os.path.join(bdir, 'tk-stamp.json')
            env = {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI')}

            def write(path, text):
                with open(path, 'w') as f:
                    f.write(text)

            write(defaults, 'CONFIG_LWIP_MAX_SOCKETS=16\n')
            write(target_defaults, 'CONFIG_SPIRAM=y\n')
            write(profile, 'CONFIG_PROFILE=y\n')
            shared = os.path.join(d, 'kit', 'cmake', 'app.defaults')
            os.makedirs(os.path.dirname(shared))
            write(shared, 'CONFIG_LWIP_IPV6=n\n')

            def build():
                out = []
                commands, code, err, _ = run_cmd_build_result(d, env, defines=[], out=out)
                self.assertEqual(code, 0, err)
                return commands, out[0]

            def stamp():
                with open(stamp_file) as f:
                    return json.load(f)

            commands, output = build()
            self.assertIn('reconfigure', commands[0], f'first build reconfigures: {commands}')
            self.assertNotIn('WARNING', output)
            recorded = stamp()['defaults']
            self.assertTrue(recorded, 'first build records the defaults hash')

            commands, output = build()
            self.assertNotIn('reconfigure', commands[0], f'second build only builds: {commands}')
            self.assertNotIn('WARNING', output)
            self.assertEqual(stamp()['defaults'], recorded)

            write(defaults, 'CONFIG_LWIP_MAX_SOCKETS=12\n')
            _, output = build()
            self.assertIn('WARNING', output)
            self.assertIn(bdir, output)
            self.assertIn('--dir', output)
            self.assertIn(os.path.join(bdir, 'sdkconfig'), output)
            self.assertEqual(stamp()['defaults'], recorded, 'warning keeps the old hash')

            _, output = build()
            self.assertIn('WARNING', output, 'warning repeats while the sdkconfig stands')
            self.assertEqual(stamp()['defaults'], recorded)

            os.remove(os.path.join(bdir, 'sdkconfig'))
            commands, output = build()
            self.assertIn('reconfigure', commands[0], 'removed sdkconfig is created anew')
            self.assertNotIn('WARNING', output)
            recreated = stamp()['defaults']
            self.assertNotEqual(recreated, recorded)

            write(profile, 'CONFIG_PROFILE=n\n')
            _, output = build()
            self.assertIn('WARNING', output, 'a profiles/* edit is part of the hash')
            self.assertEqual(stamp()['defaults'], recreated)

            write(profile, 'CONFIG_PROFILE=y\n')
            _, output = build()
            self.assertNotIn('WARNING', output, 'the edit undone')
            write(shared, 'CONFIG_LWIP_IPV6=y\n')
            _, output = build()
            self.assertIn('WARNING', output, 'cmake/app.defaults is part of the hash')

    def test_build_no_warning_for_stamp_without_defaults_hash(self):
        # Scenario: a tk-stamp.json written before defaults hashing (no
        # `defaults` key) over an existing sdkconfig has no baseline to
        # compare against, so the build warns about nothing; it adopts
        # the current defaults as its baseline, so a later edit warns.
        with tempfile.TemporaryDirectory() as d:
            example = os.path.join(d, 'kit', 'examples', 'idf', 'full')
            os.makedirs(example)
            os.makedirs(os.path.join(d, 'build'))
            os.makedirs(os.path.join(d, 'TesserAPI'))
            with open(os.path.join(example, 'sdkconfig.defaults'), 'w') as f:
                f.write('CONFIG_LWIP_MAX_SOCKETS=16\n')
            with open(os.path.join(d, 'build', 'sdkconfig'), 'w'):
                pass
            with open(os.path.join(d, 'build', 'tk-stamp.json'), 'w') as f:
                json.dump({'env': {}, 'defs': [], 'target': 'esp32s3', 'config': []}, f)
            env = {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI')}

            def build():
                out = []
                _, code, err, _ = run_cmd_build_result(d, env, defines=[], out=out)
                self.assertEqual(code, 0, err)
                return out[0]

            output = build()
            self.assertNotIn('WARNING', output, 'no baseline, no warning')
            with open(os.path.join(d, 'build', 'tk-stamp.json')) as f:
                adopted = json.load(f)['defaults']
            self.assertEqual(adopted, tk.defaults_hash(example, 'esp32s3', os.path.join(d, 'kit')),
                             'the current defaults become the baseline')
            with open(os.path.join(example, 'sdkconfig.defaults'), 'w') as f:
                f.write('CONFIG_LWIP_MAX_SOCKETS=12\n')
            output = build()
            self.assertIn('WARNING', output, 'an edit after adoption warns')
            with open(os.path.join(d, 'build', 'tk-stamp.json')) as f:
                self.assertEqual(json.load(f)['defaults'], adopted)

    def test_build_does_not_override_deps_lock_paths(self):
        # Scenario: TESSERAPI_PATH in the environment names a directory, but
        # cmd_build resolves deps.lock siblings through sibling() (a beside
        # checkout, not the environment variable). Forwarding *_PATH vars
        # must not clobber a deps.lock entry already resolved that way.
        with tempfile.TemporaryDirectory() as d:
            decoy = os.path.join(d, 'decoy-api')
            os.makedirs(decoy)
            real = os.path.join(d, 'real-api')
            os.makedirs(real)
            commands = run_cmd_build(d, {'TESSERAPI_PATH': decoy}, sibling_dir=real)
            self.assertEqual(len(commands), 1, f'one idf.py command, got {commands}')
            self.assertIn(f'TESSERAPI_PATH="{real}"', commands[0])
            self.assertNotIn(decoy, commands[0])

class PinnedSources(unittest.TestCase):
    def test_two_builds_fetch_the_same_commit(self):
        """Two `tk build --pinned` at once: the second finds the first's copy in
        place when it is done, and neither leaves a temporary directory."""
        with tempfile.TemporaryDirectory() as d:
            src = os.path.join(d, 'TesserAPI')
            os.mkdir(src)
            git = ['git', '-c', 'user.name=t', '-c', 'user.email=t@localhost']
            write_file(src, 'a.txt', b'a')
            for args in (['init', '-q'], ['add', '.'], ['commit', '-qm', 'a']):
                subprocess.run(git + args, cwd=src, check=True)
            sha = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=src, check=True,
                                 capture_output=True, text=True).stdout.strip()
            rename, started, nested = os.rename, [], []

            def late_rename(part, dest):
                if not started:  # the other build finishes just before this one
                    started.append(True)
                    nested.append(tk.pinned_sources(d))
                rename(part, dest)

            with unittest.mock.patch.object(tk, 'CACHE', d), \
                    unittest.mock.patch.object(tk, 'pins', lambda owner: {'TesserAPI': sha}), \
                    unittest.mock.patch.object(tk, 'sibling', lambda repo, owner: src), \
                    unittest.mock.patch.object(os, 'rename', late_rename):
                env = tk.pinned_sources(d)
            self.assertEqual(nested, [env])
            parent = os.path.join(d, 'src', sha[:12])
            self.assertEqual(os.listdir(parent), ['TesserAPI'])
            self.assertEqual(os.listdir(os.path.join(parent, 'TesserAPI')), ['a.txt'])


class BuildTsespOptional(unittest.TestCase):
    """deps.lock pins tsesp, but only Tailscale builds need it: a missing
    checkout stops a `-D TAILSCALE=y` build and lets any other build go on,
    with or without `--pinned`."""

    LOCK = {'TesserAPI': '0' * 40, 'tsesp': '1' * 40}

    def test_no_tsesp_checkout_without_tailscale_builds(self):
        with tempfile.TemporaryDirectory() as d:
            commands = run_cmd_build(d, {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI')},
                                     lock=self.LOCK, defines=[])
            self.assertEqual(len(commands), 1, f'one idf.py command, got {commands}')
            self.assertNotIn('TSESP_PATH', commands[0])

    def test_no_tsesp_checkout_with_tailscale_dies(self):
        with tempfile.TemporaryDirectory() as d:
            commands, code, err, _ = run_cmd_build_result(
                d, {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI')},
                lock=self.LOCK, defines=['-DTAILSCALE=y'])
            self.assertNotEqual(code, 0, f'no build should run, got {commands}')
            self.assertIn('tsesp', err)
            self.assertIn('clone', err.lower())

    def test_tsesp_checkout_beside_is_exported(self):
        with tempfile.TemporaryDirectory() as d:
            tsesp = os.path.join(d, 'tsesp')
            os.makedirs(tsesp)
            commands = run_cmd_build(d, {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI')},
                                     lock=self.LOCK, defines=['-DTAILSCALE=y'])
            self.assertIn(f'TSESP_PATH="{tsesp}"', commands[0])

    def test_explicit_tsesp_path_wins_over_beside(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'tsesp'))
            explicit = os.path.join(d, 'explicit-tsesp')
            os.makedirs(explicit)
            commands = run_cmd_build(d, {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI'),
                                         'TSESP_PATH': explicit},
                                     lock=self.LOCK, defines=['-DTAILSCALE=y'])
            self.assertIn(f'TSESP_PATH="{explicit}"', commands[0])
            self.assertNotIn(f'"{os.path.join(d, "tsesp")}"', commands[0])

    def test_pinned_without_tailscale_skips_tsesp(self):
        with tempfile.TemporaryDirectory() as d:
            commands, code, _, pinned_calls = run_cmd_build_result(
                d, {}, lock=self.LOCK, defines=[], pinned=True)
            self.assertEqual(code, 0)
            self.assertEqual(pinned_calls, [frozenset({'tsesp'})])
            self.assertNotIn('TSESP_PATH', commands[0])

    def test_pinned_with_tailscale_uses_tsesp(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'tsesp'))
            commands, code, _, pinned_calls = run_cmd_build_result(
                d, {}, lock=self.LOCK, defines=['-DTAILSCALE=y'], pinned=True)
            self.assertEqual(code, 0)
            self.assertEqual(pinned_calls, [frozenset()])
            self.assertIn(f'TSESP_PATH="{os.path.join(d, "tsesp")}"', commands[0])

    def test_tailscale_profile_always_needs_tsesp(self):
        # The tailscale example has the service with no -D asking for it.
        with tempfile.TemporaryDirectory() as d:
            env = {'TESSERAPI_PATH': os.path.join(d, 'TesserAPI')}
            commands, code, err, _ = run_cmd_build_result(d, env, lock=self.LOCK, defines=[], profile='tailscale')
            self.assertNotEqual(code, 0, f'no build should run, got {commands}')
            self.assertIn('tsesp', err)
            tsesp = os.path.join(d, 'tsesp')
            os.makedirs(tsesp)
            commands, code, _, _ = run_cmd_build_result(d, env, lock=self.LOCK, defines=[], profile='tailscale')
            self.assertEqual(code, 0)
            self.assertIn(f'TSESP_PATH="{tsesp}"', commands[0])
            _, _, _, pinned_calls = run_cmd_build_result(d, {}, lock=self.LOCK, defines=[], pinned=True,
                                                         profile='tailscale')
            self.assertEqual(pinned_calls, [frozenset()])

    def test_pinned_with_tailscale_no_checkout_dies(self):
        with tempfile.TemporaryDirectory() as d:
            commands, code, err, pinned_calls = run_cmd_build_result(
                d, {}, lock=self.LOCK, defines=['-DTAILSCALE=y'], pinned=True)
            self.assertNotEqual(code, 0)
            self.assertEqual(pinned_calls, [])
            self.assertIn('clone', err.lower())

    def test_build_forwards_any_existing_path_var(self):
        # Scenario: the forwarding is generic, not TSESP_PATH special-cased:
        # any other <NAME>_PATH in the environment whose directory exists
        # reaches idf.py, and one naming a missing directory is left out.
        with tempfile.TemporaryDirectory() as d:
            other = os.path.join(d, 'other')
            os.makedirs(other)
            missing = os.path.join(d, 'missing')
            api = os.path.join(d, 'TesserAPI')
            commands = run_cmd_build(d, {'OTHER_PATH': other, 'MISSING_PATH': missing,
                                         'TESSERAPI_PATH': api})
            self.assertEqual(len(commands), 1, f'one idf.py command, got {commands}')
            self.assertIn(f'OTHER_PATH="{other}"', commands[0])
            self.assertNotIn('MISSING_PATH', commands[0])


class BuildFlash(unittest.TestCase):
    def test_build_flash_sets_erase_default(self):
        # Scenario: `tk build psram --flash s3-1 --dir <fresh>` builds the
        # psram profile, then hands the fresh build directory to cmd_flash
        # for board s3-1 and waits for it. The build parser defines no
        # --erase, so cmd_build must give cmd_flash an erase default
        # (False: settings kept, as `tk flash` without --erase) instead of
        # crashing on the missing attribute after the build succeeds.
        with tempfile.TemporaryDirectory() as d:
            api = os.path.join(d, 'TesserAPI')
            flash_calls = []
            commands, code, _err, _pinned = run_cmd_build_result(
                d, {'TESSERAPI_PATH': api}, flash='s3-1', flash_calls=flash_calls)
            self.assertEqual(code, 0)
            self.assertEqual(len(commands), 1, f'one idf.py command, got {commands}')
            self.assertEqual(len(flash_calls), 1, 'cmd_build flashes once')
        handed = flash_calls[0]
        self.assertEqual(handed.board, 's3-1')
        self.assertEqual(handed.build_dir, os.path.join(d, 'build'))
        self.assertIsNone(handed.release)  # a build, not a GitHub release
        self.assertTrue(handed.wait)       # --flash waits for the board
        self.assertFalse(handed.erase)     # settings kept, as `tk flash` without --erase
        self.assertIsNone(handed.image)
        self.assertIsNone(handed.factory)
        self.assertIsNone(handed.baud)

    def test_build_flash_erase_flag_is_preserved_and_offered(self):
        # Scenario: `tk build psram --flash s3-1 --erase` erases the whole
        # flash before flashing, so the build parser must offer --erase
        # and cmd_build must pass its value through to cmd_flash, not
        # reset it to the no-erase default.
        with tempfile.TemporaryDirectory() as d:
            api = os.path.join(d, 'TesserAPI')
            flash_calls = []
            commands, code, _err, _pinned = run_cmd_build_result(
                d, {'TESSERAPI_PATH': api}, flash='s3-1', flash_calls=flash_calls,
                erase=True)
            self.assertEqual(code, 0)
            self.assertEqual(len(flash_calls), 1, 'cmd_build flashes once')
        self.assertTrue(flash_calls[0].erase)  # not reset to the default
        help_out = subprocess.run([sys.executable, TK_PY, 'build', '--help'],
                                  capture_output=True, text=True)
        self.assertEqual(help_out.returncode, 0, help_out.stderr)
        self.assertIn('--erase', help_out.stdout)
        self.assertIn('--flash', help_out.stdout)


def run_syntax(d, cmake_args, files=('a.cpp',)):
    """tk.syntax_check() against a stand-in repository, with a stand-in Xtensa
    compiler: HOME points at d/home, whose
    .espressif/tools/xtensa-esp-elf/<v>/xtensa-esp-elf/bin/xtensa-esp32-elf-g++
    is a stub logging its arguments (one per line) to d/argv and exiting 0, so
    a case checks what the step feeds the compiler without one; the real
    toolchain in the bench's ~/.espressif is out of the way. The repository is
    d/repo with src/tesserkit/<files> (repo_kind's TesserKIT marker); cmake_args
    is the TK_CMAKE_ARGS value the case sets. Returns (result, stdout, argv
    lines)."""
    home = os.path.join(d, 'home')
    bindir = os.path.join(home, '.espressif', 'tools', 'xtensa-esp-elf',
                          'esp-15.2.0', 'xtensa-esp-elf', 'bin')
    os.makedirs(bindir)
    stub = os.path.join(bindir, 'xtensa-esp32-elf-g++')
    with open(stub, 'w') as f:
        f.write('#!/bin/sh\nprintf \'%s\\n\' "$@" >> "$STUB_LOG"\nexit 0\n')
    os.chmod(stub, 0o755)
    repo = os.path.join(d, 'repo')
    os.makedirs(os.path.join(repo, 'src', 'tesserkit'))
    for name in files:
        write_file(os.path.join(repo, 'src', 'tesserkit'), name, b'int main() {}\n')
    log = os.path.join(d, 'argv')
    # TesserAPI's checkout is an empty stand-in too: sibling() would otherwise
    # fall back to the host's ~/Dev/TesserAPI, whose host build keeps an
    # ArduinoJson in build/_deps on a developer's machine (not on the bench).
    api = os.path.join(d, 'api-standin')
    os.makedirs(api)
    saved = {k: os.environ.get(k) for k in ('HOME', 'TK_CMAKE_ARGS', 'STUB_LOG', 'TESSERAPI_DIR', 'TESSERAPI_PATH')}
    os.environ.pop('TESSERAPI_PATH', None)
    os.environ.update(HOME=home, TK_CMAKE_ARGS=cmake_args, STUB_LOG=log, TESSERAPI_DIR=api)
    try:
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            r = tk.syntax_check(repo)
    finally:
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
    lines = open(log).read().splitlines() if os.path.exists(log) else []
    return r, out.getvalue(), lines


class XtensaAjPath(unittest.TestCase):
    def test_arduinojson_from_tk_cmake_args(self):
        # Scenario: the bench sets TK_CMAKE_ARGS to FetchContent's local copy
        # of ArduinoJson (-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON=<p>, its
        # headers at <p>/src) because its downloads stall, and the host build
        # keeps no _deps beside it: syntax_check()'s two globs of
        # build/_deps/arduinojson-src/src come up empty, so `tk check`'s Xtensa
        # step skips on every bench run and the stricter -Wconversion pass
        # never happens there. The step must find the ArduinoJson cmake_extra()
        # names and compile with it instead of skipping.
        with tempfile.TemporaryDirectory() as d:
            local = os.path.join(d, 'arduinojson-src')
            os.makedirs(os.path.join(local, 'src'))
            opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
            r, out, argv = run_syntax(d, opt)
            self.assertEqual(r, 0)
            self.assertIn('Xtensa syntax check (1 files)', out)
            self.assertNotIn('skipped', out)
            self.assertIn(os.path.join(d, 'repo', 'src', 'tesserkit', 'a.cpp'), argv)
            self.assertIn('-isystem', argv)
            self.assertEqual(argv[argv.index('-isystem') + 1], os.path.join(local, 'src'))

    def test_arduinojson_from_tk_cmake_args_tarball_named_directory(self):
        # Scenario: the bench's TK_CMAKE_ARGS names FetchContent's local copy
        # of ArduinoJson as a directory whose name ends in .tar.gz (the
        # extracted archive in ~/nightly/cache/src), with headers at <p>/src,
        # and the host build keeps no _deps beside it. syntax_check() must
        # find that copy through cmake_extra() and compile with it instead
        # of skipping, exactly as for a plainly named directory.
        with tempfile.TemporaryDirectory() as d:
            local = os.path.join(d, 'github.com_bblanchon_ArduinoJson_archive_refs_tags_v7.4.3.tar.gz')
            os.makedirs(os.path.join(local, 'src'))
            opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
            r, out, argv = run_syntax(d, opt)
            self.assertEqual(r, 0)
            self.assertIn('Xtensa syntax check (1 files)', out)
            self.assertNotIn('skipped', out)
            self.assertIn(os.path.join(d, 'repo', 'src', 'tesserkit', 'a.cpp'), argv)
            self.assertIn('-isystem', argv)
            self.assertEqual(argv[argv.index('-isystem') + 1], os.path.join(local, 'src'))

    def test_local_copy_comes_before_the_build_globs(self):
        # Scenario: both copies are there -- the local one TK_CMAKE_ARGS names
        # and a build's _deps copy, whose glob still works where downloads do
        # not stall. The step feeds aj[0] to -isystem, so it must be the one
        # cmake_extra() names, before the globs, as the card's order says.
        with tempfile.TemporaryDirectory() as d:
            local = os.path.join(d, 'arduinojson-src')
            os.makedirs(os.path.join(local, 'src'))
            built = os.path.join(d, 'repo', 'build', '_deps', 'arduinojson-src', 'src')
            os.makedirs(built)  # run_syntax keeps what is already there
            opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
            r, out, argv = run_syntax(d, opt)
            self.assertEqual(r, 0)
            self.assertIn('Xtensa syntax check (1 files)', out)
            self.assertIn('-isystem', argv)
            self.assertEqual(argv[argv.index('-isystem') + 1], os.path.join(local, 'src'))
            self.assertNotIn(built, argv)  # the build's copy loses to the local one

    def test_skips_when_no_arduinojson_anywhere(self):
        # Scenario: no ArduinoJson to find: TK_CMAKE_ARGS names a directory
        # without src/ (no headers there), or is unset -- and the build keeps
        # no _deps. The step must keep its skip (rc 0, the skip line, the stub
        # compiler never called) as it was before the fix: the local copy is
        # added only when <p>/src exists.
        with tempfile.TemporaryDirectory() as outer:
            with tempfile.TemporaryDirectory(dir=outer) as d:
                local = os.path.join(d, 'arduinojson-src')
                os.makedirs(local)  # no src/ inside: not a find
                opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
                r1, out1, argv1 = run_syntax(d, opt)
            with tempfile.TemporaryDirectory(dir=outer) as d:
                r2, out2, argv2 = run_syntax(d, '')  # TK_CMAKE_ARGS unset
            for r, out, argv in ((r1, out1, argv1), (r2, out2, argv2)):
                self.assertEqual(r, 0)
                self.assertIn('skipped', out)
                self.assertNotIn('Xtensa syntax check (', out)
                self.assertEqual(argv, [])  # the stub compiler was never called

    def test_skip_message_names_both_arduinojson_sources(self):
        # Scenario: no ArduinoJson to find: TK_CMAKE_ARGS names a directory
        # without src/ (no headers there) -- and the build keeps no _deps.
        # The step must keep its skip (rc 0, the skip line, the stub compiler
        # never called), and its message must name both sources a reader may
        # need to check: the host build's copy (run tk test first) and
        # TK_CMAKE_ARGS's local copy (-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON
        # pointing at a copy with src/), since on a bench with TK_CMAKE_ARGS
        # the host build never creates build/_deps.
        with tempfile.TemporaryDirectory() as d:
            local = os.path.join(d, 'arduinojson-src')
            os.makedirs(local)  # no src/ inside: not a find
            opt = f'-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON={local}'
            r, out, argv = run_syntax(d, opt)
            self.assertEqual(r, 0)
            self.assertIn('skipped', out)
            self.assertNotIn('Xtensa syntax check (', out)
            self.assertEqual(argv, [])  # the stub compiler was never called
            # Both remedies: the host build's copy, and TK_CMAKE_ARGS's
            # local copy (whose headers are in <p>/src).
            self.assertIn('run tk test', out)
            self.assertIn('TK_CMAKE_ARGS', out)
            self.assertIn('-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON', out)
            self.assertIn('src/', out)

    def test_skip_message_names_both_sources_when_tk_cmake_args_unset(self):
        # Scenario: TK_CMAKE_ARGS is unset and the build keeps no _deps, so
        # there is no ArduinoJson to find. The step must keep its skip
        # (rc 0, the skip line, the stub compiler never called) and the
        # message must still name both sources -- the host build's copy and
        # TK_CMAKE_ARGS's local copy -- not only the one relevant when
        # TK_CMAKE_ARGS happens to be set.
        with tempfile.TemporaryDirectory() as d:
            r, out, argv = run_syntax(d, '')  # TK_CMAKE_ARGS unset
            self.assertEqual(r, 0)
            self.assertIn('skipped', out)
            self.assertNotIn('Xtensa syntax check (', out)
            self.assertEqual(argv, [])  # the stub compiler was never called
            # Both remedies, as when TK_CMAKE_ARGS names a broken copy.
            self.assertIn('run tk test', out)
            self.assertIn('TK_CMAKE_ARGS', out)
            self.assertIn('-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON', out)
            self.assertIn('src/', out)


class GccImage(unittest.TestCase):
    def test_default_installs_cmake_only_when_missing(self):
        # Scenario: CI's plain gcc:14 image, which has no cmake. The container
        # script must still install it, so the job builds and tests as before;
        # but only when `command -v cmake` fails -- an image that already has
        # cmake (the bench's) must not run apt at all, whose `apt-get update`
        # stalls on this bench's network with no timeout (2026-12-09: a full
        # `tk check` made no progress in 30+ min).
        with tempfile.TemporaryDirectory() as d:
            r, lines = run_gcc(d, '', TK_GCC14_IMAGE='')
            self.assertEqual(r.returncode, 0, r.stderr)
            script = lines[-1]
            self.assertIn('command -v cmake', script)
            self.assertIn('apt-get -qq update', script)
            self.assertIn('apt-get -qq install -y cmake', script)
            self.assertEqual(lines[lines.index('--tmpfs') + 2], 'gcc:14')  # the image docker runs

    def test_env_picks_the_image(self):
        # Scenario: the bench points TK_GCC14_IMAGE at a prebuilt image with
        # gcc, cmake, make and ctest (tesserkit-gcc14), so `tk test --gcc` and
        # the full `tk check` run there instead of the plain gcc:14 whose
        # apt-get stalls. docker must get that image, and the cmake guard must
        # still be in the script (the image has cmake, so apt is skipped).
        with tempfile.TemporaryDirectory() as d:
            r, lines = run_gcc(d, '', TK_GCC14_IMAGE='tesserkit-gcc14')
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertIn('tesserkit-gcc14', lines)
            self.assertNotIn('gcc:14', lines)
            self.assertEqual(lines[lines.index('--tmpfs') + 2], 'tesserkit-gcc14')
            self.assertIn('command -v cmake', lines[-1])

    def test_gcc_script_trusts_the_src_mount_for_git(self):
        # Scenario: the gcc:14 container runs as root over the repository's
        # parent mounted at /src, whose files are owned by the host user. git
        # then refuses the checkout as a dubious ownership, so spec_refs.py's
        # `git ls-files` fails and its rglob fallback scans gitignored
        # examples/idf/full/managed_components, reporting section references
        # from dependency specs that are not this repository's. The
        # in-container script must trust the /src mount for git before ctest
        # runs spec_refs, so the tracked-files listing succeeds.
        with tempfile.TemporaryDirectory() as d:
            r, lines = run_gcc(d, '')
            self.assertEqual(r.returncode, 0, r.stderr)
            script = lines[-1]
            checkout = f'/src/{os.path.basename(tk.KIT)}'
        self.assertIn('export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory', script)
        self.assertIn(f'GIT_CONFIG_VALUE_0={checkout}', script)
        self.assertLess(script.index('safe.directory'), script.index('ctest'))


def run_host(d, filt=None):
    """`tk test <stand-in repo>` with fake cmake, ctest and test binary:
    each records a `---<tool>` marker and its argv (one argument per line)
    to d/argv and exits 0, so a case checks the command tk builds without
    configuring or building anything. The stand-in repo is d/repo with
    src/tesserkit (repo_kind's TesserKIT marker) and a fake
    build/tesserkit_tests; the real checkout is untouched. Returns the run
    and the recorded lines."""
    bindir = os.path.join(d, 'bin')
    os.makedirs(bindir)
    log = os.path.join(d, 'argv')
    for name in ('cmake', 'ctest'):
        fake = os.path.join(bindir, name)
        with open(fake, 'w') as f:
            f.write("#!/bin/sh\nprintf '%s\\n' \"---$0\" \"$@\" >> \"$STUB_LOG\"\n")
        os.chmod(fake, 0o755)
    repo = os.path.join(d, 'repo')
    os.makedirs(os.path.join(repo, 'src', 'tesserkit'))
    os.makedirs(os.path.join(repo, 'build'))
    fake_bin = os.path.join(repo, 'build', 'tesserkit_tests')
    with open(fake_bin, 'w') as f:
        f.write("#!/bin/sh\nprintf '%s\\n' \"---$0\" \"$@\" >> \"$STUB_LOG\"\n")
    os.chmod(fake_bin, 0o755)
    env = {'PATH': f'{bindir}{os.pathsep}{os.environ["PATH"]}', 'STUB_LOG': log}
    args = ['test', repo] + ([filt] if filt else [])
    r = run_tk(*args, **env)
    return r, (open(log).read().splitlines() if os.path.exists(log) else [])


def calls(lines):
    """The recorded calls from run_host, as (tool basename, argv) pairs."""
    out, tool = [], None
    for ln in lines:
        if ln.startswith('---'):
            tool = os.path.basename(ln[3:])
            out.append((tool, []))
        elif tool:
            out[-1][1].append(ln)
    return out


class TestFilter(unittest.TestCase):
    def test_filtered_run_passes_filter_to_the_test_binary(self):
        # Scenario: `tk test <repo> <filter>` filters by case name, e.g.
        # `tk test TesserAPI budget_growfor_bytes_takes_the_middle`. The
        # repositories register a single ctest case wrapping the whole test
        # binary (TesserAPI/CMakeLists.txt:152), so `ctest -R <filter>`
        # matches nothing, prints "No tests were found!!!" and still exits 0.
        # The test binary itself takes the case-name filter
        # (TesserAPI/test/test_main.cpp:42), so the filtered run must pass
        # the filter through to the binary instead of (or besides) `ctest
        # -R`, and a filter matching no case must exit non-zero.
        with tempfile.TemporaryDirectory() as d:
            r, lines = run_gcc(d, '', filt='budget_growfor_bytes_takes_the_middle')
            self.assertEqual(r.returncode, 0, r.stderr)
            scripts = [ln for ln in lines if 'cmake -S' in ln]
            self.assertEqual(len(scripts), 1, f'one script line, got {scripts}')
            # The filter goes to the test binary, not to `ctest -R`: the
            # script runs the binary itself with the case-name filter, and
            # ctest never runs.
            self.assertIn('/b/tesserkit_tests budget_growfor_bytes_takes_the_middle', scripts[0])
            self.assertNotIn('ctest', scripts[0])

    def test_host_filtered_run_runs_the_binary_with_the_filter(self):
        # Scenario: the host (non-gcc) branch of `tk test <repo> <filter>`,
        # e.g. `tk test TesserAPI budget_growfor_bytes_takes_the_middle`,
        # has the same flaw as the gcc branch: `ctest -R <filter>` matches
        # ctest case names, and TesserAPI registers one `tesser_tests` case,
        # so nothing runs and the exit status is still 0. The host run must
        # run the test binary itself with the filter, and ctest must not
        # run at all.
        with tempfile.TemporaryDirectory() as d:
            r, lines = run_host(d, filt='budget_growfor_bytes_takes_the_middle')
            self.assertEqual(r.returncode, 0, r.stderr)
            by_tool = dict(calls(lines))
            self.assertEqual(by_tool.get('tesserkit_tests'),
                             ['budget_growfor_bytes_takes_the_middle'],
                             f'calls: {calls(lines)}')
            self.assertNotIn('ctest', by_tool)
            self.assertEqual(len([1 for t, _ in calls(lines) if t == 'cmake']), 2,
                             f'configure and build: {calls(lines)}')

    def test_application_filtered_run_uses_no_tests_error(self):
        # Scenario: `tk test <app> <filter>` for an application -- a
        # repository that is none of TEST_BINARY, known by a deps.lock and
        # a firmware/ project (repo_dir/app_firmware) -- falls back to
        # `ctest -R <filter>`. ctest matches case names, and a filter
        # naming no ctest case prints "No tests were found!!!" and still
        # exits 0, so a mistyped filter passes silently. The fallback
        # must make a no-match filter fail, e.g. with
        # `--no-tests=error` (CMake 3.20+).
        with tempfile.TemporaryDirectory() as d:
            bindir = os.path.join(d, 'bin')
            os.makedirs(bindir)
            log = os.path.join(d, 'argv')
            for name in ('cmake', 'ctest'):
                fake = os.path.join(bindir, name)
                with open(fake, 'w') as f:
                    f.write("#!/bin/sh\nprintf '%s\\n' \"---$0\" \"$@\" >> \"$STUB_LOG\"\n")
                os.chmod(fake, 0o755)
            repo = os.path.join(d, 'repo')
            os.makedirs(os.path.join(repo, 'firmware'))
            with open(os.path.join(repo, 'deps.lock'), 'w') as f:
                f.write('')
            with open(os.path.join(repo, 'firmware', 'CMakeLists.txt'), 'w') as f:
                f.write('')
            env = {'PATH': f'{bindir}{os.pathsep}{os.environ["PATH"]}', 'STUB_LOG': log}
            r = run_tk('test', repo, 'no_such_case', **env)
            if os.path.exists(log):
                with open(log) as f:
                    lines = f.read().splitlines()
            else:
                lines = []
            self.assertEqual(r.returncode, 0, r.stderr)
            by_tool = dict(calls(lines))
            # The fallback keeps `ctest -R <filter>`, but with
            # --no-tests=error so a filter matching no ctest case exits
            # non-zero instead of passing silently.
            self.assertIn('--no-tests=error', by_tool.get('ctest', []),
                          f'calls: {calls(lines)}')
            self.assertIn('no_such_case', by_tool.get('ctest', []),
                          f'calls: {calls(lines)}')
            self.assertEqual(len([1 for t, _ in calls(lines) if t == 'cmake']), 2,
                             f'configure and build: {calls(lines)}')

    def test_application_gcc_filtered_run_uses_no_tests_error(self):
        # Scenario: `tk test <app> <filter> --gcc` for an application --
        # a repository that is none of TEST_BINARY, known by a deps.lock
        # and a firmware/ project (repo_dir/app_firmware) -- falls back
        # to `ctest -R <filter>` inside the gcc:14 container, as the host
        # branch does. ctest matches case names, and a filter naming no
        # ctest case prints "No tests were found!!!" and still exits 0,
        # so a mistyped filter passes silently. The gcc fallback must
        # make a no-match filter fail, e.g. with
        # `--no-tests=error` (CMake 3.20+), in the recorded docker
        # script, not by running a test binary.
        with tempfile.TemporaryDirectory() as d:
            app = os.path.join(d, 'app')
            os.makedirs(os.path.join(app, 'firmware'))
            with open(os.path.join(app, 'deps.lock'), 'w') as f:
                f.write('')
            with open(os.path.join(app, 'firmware', 'CMakeLists.txt'), 'w') as f:
                f.write('')
            r, lines = run_gcc(d, '', filt='no_such_case', repo=app)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertTrue(lines, 'fake docker never ran')
            script = lines[-1]
            # The fallback keeps `ctest -R <filter>`, but with
            # --no-tests=error so a filter matching no ctest case exits
            # non-zero instead of passing silently.
            self.assertIn('-R no_such_case --no-tests=error', script)
            self.assertIn('ctest --test-dir /b', script)
            self.assertNotIn('/b/tesserkit_tests', script)


class FakeSerial:
    """tk.ask()'s view of a just-booted board's console. write() takes the
    envelope ask() sends; read()/in_waiting deliver the reply. A board whose
    serial transport is still coming up ignores the first `silence` requests,
    so the fake stays quiet for them and answers from the next one on -- ask()
    resends each second until a reply, which is how it waits out the boot."""

    def __init__(self, answers, silence=1):
        self.answers = answers      # path -> the body to answer that path with
        self.silence = silence      # requests to ignore before answering
        self.seen = 0               # envelopes received so far
        self.pending = b''          # reply bytes ready to read
        self.requests = []          # every envelope received, for the checks
        self.closed = False

    @property
    def in_waiting(self):
        return len(self.pending)

    def write(self, data):
        text = data.decode('utf-8', 'replace')
        at = text.find('{"')
        if at < 0:
            return
        env = json.loads(text[at:].split('\n', 1)[0])
        self.requests.append(env)
        self.seen += 1
        if self.seen > self.silence:
            path = env.get('path')
            if path in self.answers:
                body = self.answers[path]
                self.pending += (json.dumps({'id': env.get('id'), 'body': body}) + '\n').encode()

    def read(self, n):
        data, self.pending = self.pending[:n], self.pending[n:]
        return data

    def close(self):
        self.closed = True


class FakeBoard:
    """The parts of tk.Board that wait_online and wait_console touch."""

    def __init__(self, name, port=None, url=None):
        self.name, self.port, self.url = name, port, url
        self.cfg = {}


class WaitOnline(unittest.TestCase):
    """tk flash --wait's online wait, against fake boards and fakes: no board,
    no serial port, no network. wait_online branches on the board's port -- a
    board with a port waits on its console (wait_console), then probes its URL
    without waiting on it; a URL-only board keeps the HTTP wait."""

    def setUp(self):
        # The cases install their own fakes for tk.open_serial and tk.http, and
        # put the real ones back, as hil_test.py's JoinNode does.
        self.saved = tk.open_serial, tk.http

    def tearDown(self):
        tk.open_serial, tk.http = self.saved

    def test_board_with_port_waits_on_its_console(self):
        # Scenario: a board with a port. `tk flash --wait` must wait on the
        # board's console, not on Wi-Fi: wait_console reads
        # /sys/firmware/version and /sys/status over a fake serial -- a board
        # that just booted answers only after a few resends, as ask() expects
        # of it -- and prints the "online:" line. Against the old HTTP-first
        # wait_online this case fails: it would answer over the fake HTTP.
        board = FakeBoard('consoleboard', port='/dev/fake-console')  # no url
        serial = FakeSerial({'/sys/firmware/version': '0.3.4',
                             '/sys/status': {'heap': 42000}})
        asked_http = []

        def refuse_http(b, method, path, **kw):
            asked_http.append((method, path))
            raise SystemExit(1)  # a URL-only wait would get nowhere with this

        tk.open_serial = lambda b, *a, **kw: serial
        tk.http = refuse_http
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            tk.wait_online(board, seconds=5)
        text = out.getvalue()
        self.assertIn('online: firmware 0.3.4, heap 42000', text)  # the console's line
        paths = [r.get('path') for r in serial.requests]
        self.assertIn('/sys/firmware/version', paths)
        self.assertIn('/sys/status', paths)
        self.assertTrue(serial.closed)      # wait_console closed the port
        self.assertEqual(asked_http, [])    # the old HTTP-first wait would call http

    def test_url_only_board_waits_on_http(self):
        # Scenario: a board with only a URL (no port). `tk flash --wait` keeps
        # the HTTP wait: poll /sys/status and /sys/firmware/version over HTTP
        # until the board answers, then print the "online:" line. Regression
        # coverage for the branch the console wait did not replace.
        board = FakeBoard('netboard', url='http://1.2.3.4')  # no port
        asked = []

        def fake_http(b, method, path, **kw):
            asked.append((method, path))
            if path == '/sys/status':
                return {'heap': 42000}
            if path == '/sys/firmware/version':
                return '0.3.4'
            raise SystemExit(1)

        def no_serial(b, *a, **kw):
            self.fail('a URL-only board must not open the console serial')

        tk.http = fake_http
        tk.open_serial = no_serial
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            tk.wait_online(board, seconds=5)
        text = out.getvalue()
        self.assertIn('waiting for http://1.2.3.4', text)   # the HTTP branch ran
        self.assertIn('online: firmware 0.3.4, heap 42000', text)
        self.assertIn(('GET', '/sys/status'), asked)
        self.assertIn(('GET', '/sys/firmware/version'), asked)

    def test_board_with_port_and_url_probes_its_network(self):
        # Scenario: a board with a port AND a URL. wait_console waits on the
        # console first, then the board's URL is probed once -- not waited on:
        # "on the network ... : yes" if it answers, ": not yet" if it refuses.
        # The probe comes with the console wait, so against the old HTTP-first
        # wait_online (no probe) this fails.
        board = FakeBoard('netboard', port='/dev/fake-console', url='http://1.2.3.4')
        tk.open_serial = lambda b, *a, **kw: FakeSerial(
            {'/sys/firmware/version': '0.3.4', '/sys/status': {'heap': 42000}},
            silence=0)
        probes = []

        def answer_http(b, method, path, **kw):
            probes.append((method, path, kw.get('quiet')))
            return {'heap': 42000}

        def refuse_http(b, method, path, **kw):
            probes.append((method, path, kw.get('quiet')))
            raise SystemExit(1)

        # The probe answers: the board is on the network.
        tk.http = answer_http
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            tk.wait_online(board, seconds=5)
        text = out.getvalue()
        self.assertIn('online: firmware 0.3.4, heap 42000', text)  # console first
        self.assertIn('on the network at http://1.2.3.4: yes', text)
        self.assertIn(('GET', '/sys/status', True), probes)  # probed quietly, once

        # The probe refuses: not on the network yet, but the flash is not failed.
        probes.clear()
        tk.http = refuse_http
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            tk.wait_online(board, seconds=5)
        text = out.getvalue()
        self.assertIn('on the network at http://1.2.3.4: not yet', text)
        self.assertNotIn('on the network at http://1.2.3.4: yes', text)

    def test_console_that_never_answers_says_not_online_yet(self):
        # Scenario: a console board whose /sys/firmware/version never answers
        # -- a FakeSerial with empty answers, so ask() times out with ver
        # None. wait_online must take wait_console's `ver is None` branch
        # (scripts/tk.py:353-355), print "not online yet" and still close the
        # port (the finally at :360-361). ask() busy-waits its timeout, so the
        # case passes seconds=1 to stay fast.
        board = FakeBoard('consoleboard', port='/dev/fake-console')  # no url
        serial = FakeSerial({})  # empty answers: the version never comes
        tk.open_serial = lambda b, *a, **kw: serial
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            tk.wait_online(board, seconds=1)
        text = out.getvalue()
        self.assertIn('not online yet', text)          # the ver-is-None line
        self.assertNotIn('online: firmware', text)     # no success line
        self.assertTrue(serial.closed)                 # wait_console closed the port

    def test_board_without_port_or_url_says_nothing(self):
        # Scenario: a board with neither port nor URL (a mis-set board).
        # wait_online must return without printing anything (the
        # `if not b.url: return` guard, scripts/tk.py:330-331): without it
        # the mis-set board falls into the HTTP wait with url None.
        board = FakeBoard('misconfigured', port=None, url=None)

        def no_http(b, *a, **kw):
            self.fail('a board without url must not be waited on over HTTP')

        def no_serial(b, *a, **kw):
            self.fail('a board without port must not open the console')

        tk.http = no_http
        tk.open_serial = no_serial
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            tk.wait_online(board, seconds=1)
        self.assertEqual(out.getvalue(), '')  # the guard: nothing said, nothing waited


# ---- tk fleet ---------------------------------------------------------------
# Which image goes to which node behind a bridge, and the upload's chunks,
# against a fake bridge's envelopes: no board, no serial port.

def app_bin(project, version, chip=0, size=4096):
    """An app image as esptool lays it out: the header, the first segment's
    header, then esp_app_desc_t (magic, version at 48, project at 80)."""
    data = bytearray(size)
    data[0] = 0xE9
    struct.pack_into('<H', data, 12, chip)
    struct.pack_into('<I', data, 32, tk.APP_DESC_MAGIC)
    data[48:48 + len(version)] = version.encode()
    data[80:80 + len(project)] = project.encode()
    return bytes(data)


def image(project, version, variant):
    return {'project': project, 'version': version, 'variant': variant, 'path': variant, 'data': b''}


class FleetImages(unittest.TestCase):
    def test_reads_the_descriptor_and_names_the_variant(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, 'ballet-photophonique-esp32.bin')
            with open(path, 'wb') as f:
                f.write(app_bin('ballet_photophonique', 'v0.1.25', chip=9))
            img, = tk.fleet_images([path])
            self.assertEqual((img['project'], img['version'], img['chip']), ('ballet_photophonique', 'v0.1.25', 9))
            self.assertEqual(img['variant'], 'ballet-photophonique-esp32.bin')  # the release asset's name
            img, = tk.fleet_images([path + '=tesserkit-classic-esp32.bin'])
            self.assertEqual(img['variant'], 'tesserkit-classic-esp32.bin')  # a local build, named

    def test_refuses_what_isnt_an_app_image(self):
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, 'factory.bin')
            with open(path, 'wb') as f:
                f.write(b'\xe9' + bytes(4095))  # a header, no descriptor
            with self.assertRaises(SystemExit), contextlib.redirect_stderr(io.StringIO()):
                tk.app_image(path)


class FleetVersions(unittest.TestCase):
    def test_order(self):
        k = tk.version_key
        self.assertLess(k('0.1.20'), k('v0.1.25'))
        self.assertLess(k('1.2.0-rc.1'), k('1.2.0'))
        self.assertLess(k('1.2.0'), k('v1.2.0-3-g1a2b3c4'))  # git describe: after its tag
        self.assertLess(k('v1.2.0-3-g1a2b3c4'), k('1.2.1'))
        self.assertLess(k('1.2.0-rc.2'), k('1.2.0-rc.10'))
        self.assertIsNone(k('nightly'))


class FleetChoose(unittest.TestCase):
    images = [image('ballet_photophonique', '0.1.25', 'ballet-photophonique-esp32.bin'),
              image('ballet_motophonique', '0.1.12', 'ballet-motophonique-esp32.bin'),
              image('tesserkit_full', '0.4.0', 'tesserkit-classic-esp32.bin'),
              image('tesserkit_full', '0.4.0', 'tesserkit-classic-gledopto-esp32.bin')]

    def choose(self, project, version, variant=None, **kw):
        img, why = tk.fleet_choose({'project': project, 'version': version, 'variant': variant}, self.images, **kw)
        return img['variant'] if img else why

    def test_each_node_gets_its_own_firmware(self):
        self.assertEqual(self.choose('ballet_motophonique', '0.1.10', 'ballet-motophonique-esp32.bin'),
                         'ballet-motophonique-esp32.bin')
        self.assertEqual(self.choose('tesserkit_full', '0.3.9', 'tesserkit-classic-gledopto-esp32.bin'),
                         'tesserkit-classic-gledopto-esp32.bin')

    def test_never_another_firmware(self):
        self.assertEqual(self.choose('pixled', '0.1.0', 'pixled-esp32.bin'), 'no image of pixled')
        self.assertEqual(self.choose('pixled', '0.1.0', force=True, by_project=True), 'no image of pixled')

    def test_never_another_variant(self):
        # The same project built for another profile or board.
        self.assertEqual(self.choose('tesserkit_full', '0.3.0', 'tesserkit-full-esp32.bin', force=True),
                         'no image of its variant (tesserkit-full-esp32.bin)')

    def test_too_old_to_say_its_variant(self):
        self.assertEqual(self.choose('ballet_photophonique', '0.1.20'),
                         'too old to say its variant: name it with --only, or --by-project')
        self.assertEqual(self.choose('ballet_photophonique', '0.1.20', named=True), 'ballet-photophonique-esp32.bin')
        self.assertEqual(self.choose('ballet_photophonique', '0.1.20', by_project=True),
                         'ballet-photophonique-esp32.bin')
        # Two builds of its project: which one it runs can't be told, even named.
        self.assertEqual(self.choose('tesserkit_full', '0.3.0', named=True, by_project=True, force=True),
                         'too old to say its variant, and several images of its project')

    def test_versions(self):
        v = 'ballet-photophonique-esp32.bin'
        self.assertEqual(self.choose('ballet_photophonique', '0.1.25', v), 'up to date')
        self.assertEqual(self.choose('ballet_photophonique', 'v0.1.26', v), 'newer (v0.1.26)')
        self.assertEqual(self.choose('ballet_photophonique', 'v0.1.26', v, force=True), v)
        self.assertEqual(self.choose('ballet_photophonique', 'dev', v), v)  # not semver: it differs


class FakeBridge:
    """A bridge's envelopes: /peers and the nodes' /sys/firmware, and uploads
    in chunks that are each answered once (busy the first time when told).
    A chunk's bytes the device already has are skipped, as TesserAPI's are;
    `lose` names the offsets whose first reply is lost after the chunk was
    taken."""

    def __init__(self, busy_once=False, lose=()):
        self.calls, self.got, self.busy_once, self.lose = [], {}, busy_once, set(lose)

    def call(self, env, timeout=20.0):
        self.calls.append(env)
        op, path = env['op'], env['path']
        if op == 'upload' and 'offset' not in env:
            self.got[path] = b''
            return {'status': 'ok', 'body': {'chunk': 1000, 'received': 0}}
        if op == 'upload':
            if self.busy_once:
                self.busy_once = False
                return {'status': 'busy', 'body': {'reason': 'transfer_busy'}}
            have = len(self.got[path])
            self.got[path] += tk.base64.b64decode(env['data'])[have - env['offset']:]
            if env['offset'] in self.lose:
                self.lose.discard(env['offset'])
                return {'status': 'no_reply', 'body': None}
            return {'status': 'ok', 'body': {'received': len(self.got[path])}}
        if path == '/peers':
            return {'status': 'ok', 'body': {'children': {
                'lost': {'type': 'remote', 'online': False, 'id': '04b24784a3a8'},
                'here': {'type': 'remote', 'id': '04b247848b80'},
                'light': {'type': 'value'}}}}
        return {'status': 'not_found', 'body': {'message': 'no such node'}}


class FakePort:
    """A serial port that gives back what `answer(envelope)` says, once per
    write."""

    def __init__(self, answer):
        self.answer, self.out, self.in_waiting = answer, b'', 0

    def write(self, data):
        env = tk.json.loads(data.strip())
        self.out += self.answer(env)
        self.in_waiting = len(self.out)

    def read(self, n):
        got, self.out = self.out[:n], self.out[n:]
        self.in_waiting = len(self.out)
        return got


class FleetLine(unittest.TestCase):
    def line(self, answer):
        line = tk.Line.__new__(tk.Line)
        line.s, line.next_id, line.log = FakePort(answer), 0, None
        return line

    def test_a_reply_and_log_lines(self):
        line = self.line(lambda env: b'I (12) boot: hi\n{"id":%d,"status":"ok","body":1}\n' % env['id'])
        self.assertEqual(line.call({'op': 'get', 'path': '/x'}, 2), {'id': 1, 'status': 'ok', 'body': 1})

    def test_a_garbled_reply_is_said_at_once(self):
        # Its first bytes read as 0xff, as a CP2102 bridge gave them.
        line = self.line(lambda env: b'\xff' * 64 + b':{"received":273600}}\n')
        t0 = time.time()
        r = line.call({'op': 'upload', 'path': '/x', 'offset': 0, 'data': ''}, 10)
        self.assertEqual(r['status'], 'garbled')
        self.assertLess(time.time() - t0, 3)


class FleetBridge(unittest.TestCase):
    def test_nodes_from_the_stubs(self):
        nodes = tk.fleet_nodes(FakeBridge().call)
        self.assertEqual([(n['name'], n['online']) for n in nodes], [('lost', False), ('here', True)])

    def test_upload_in_chunks_with_a_busy_retry(self):
        bridge = FakeBridge(busy_once=True)
        data = os.urandom(2500)
        tk.time.sleep, real = (lambda s: None), tk.time.sleep
        try:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                status, _ = tk.fleet_upload(bridge.call, '/peers/here/sys/firmware/image', data, 'here')
        finally:
            tk.time.sleep = real
        self.assertEqual(status, 'ok')
        self.assertEqual(bridge.got['/peers/here/sys/firmware/image'], data)
        offsets = [c['offset'] for c in bridge.calls if 'offset' in c]
        self.assertEqual(offsets, [0, 0, 1000, 2000])  # the busy chunk sent again, the rest once

    def upload(self, bridge, data):
        tk.time.sleep, real = (lambda s: None), tk.time.sleep
        try:
            with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                return tk.fleet_upload(bridge.call, '/peers/here/sys/firmware/image', data, 'here')
        finally:
            tk.time.sleep = real

    def test_upload_sends_a_chunk_again_when_its_reply_is_lost(self):
        bridge = FakeBridge(lose={1000})
        data = os.urandom(2500)
        status, _ = self.upload(bridge, data)
        self.assertEqual(status, 'ok')
        self.assertEqual(bridge.got['/peers/here/sys/firmware/image'], data)  # not written twice
        offsets = [c['offset'] for c in bridge.calls if 'offset' in c]
        self.assertEqual(offsets, [0, 1000, 1000, 2000])

    def test_upload_gives_up_after_three_lost_replies(self):
        bridge = FakeBridge()
        inner = bridge.call
        bridge.call = lambda env, timeout=20.0: (
            {'status': 'no_reply', 'body': None} if env.get('offset') == 1000 else inner(env))
        status, _ = self.upload(bridge, os.urandom(2500))
        self.assertEqual(status, 'no_reply')

    def test_upload_never_sends_the_last_chunk_again(self):
        # Its reply is the upload's own, which can't be asked again: the
        # version read afterwards tells.
        bridge = FakeBridge(lose={2000})
        status, msg = self.upload(bridge, os.urandom(2500))
        self.assertEqual(status, 'no_reply')
        self.assertIn('last chunk', msg)
        offsets = [c['offset'] for c in bridge.calls if 'offset' in c]
        self.assertEqual(offsets, [0, 1000, 2000])

ALL_CASES = ['tesserkit_tests', 'tesserkit_fixtures', 'e2e_http', 'e2e_device',
             'e2e_dmx', 'e2e_ethernet', 'e2e_files', 'e2e_github', 'e2e_power',
             'e2e_secure', 'e2e_services', 'e2e_transfers', 'e2e_udp', 'hil', 'tk',
             'arduino_check', 'spec_refs', 'spec_refs_fallback', 'example_cmake',
             'e2e_scripts_help', 'size_delta', 'firmware_step']


class AffectedMapping(unittest.TestCase):
    """tk check --affected's mapping from changed files to ctest cases.

    The cases are the real add_test names from CMakeLists.txt (ALL_CASES);
    the mapping must never pick a case the build does not register, and any
    file it does not know must fall back to everything (None)."""

    def map(self, files, name='TesserKIT', cases=None):
        got = tk.affected_mapping(name, files, ALL_CASES if cases is None else cases)
        return None if got is None else got[0]

    def test_e2e_script_and_its_test_run_its_own_case(self):
        self.assertEqual(self.map(['test/e2e_udp.py']), ['e2e_udp'])
        self.assertEqual(self.map(['test/e2e_udp_test.py']), ['e2e_udp'])
        self.assertEqual(self.map(['test/e2e_device.py', 'test/e2e_dmx_test.py']),
                         ['e2e_device', 'e2e_dmx'])

    def test_shared_e2e_helpers_run_every_e2e_case(self):
        # Every e2e_*_test.py imports e2e_fakes, and every e2e_*.py imports
        # e2e_http (hil.py too, via e2e_http and tk).
        for f in ('test/e2e_http.py', 'test/e2e_fakes.py'):
            got = self.map([f])
            self.assertEqual(got, [c for c in ALL_CASES if c.startswith('e2e_')])

    def test_hil_tk_and_spec_refs_dependencies(self):
        self.assertEqual(self.map(['test/hil.py']), ['hil'])
        self.assertEqual(self.map(['test/hil_test.py']), ['hil'])
        self.assertEqual(self.map(['test/tk_test.py']), (['tk', 'hil']))  # hil_test imports tk_test
        self.assertEqual(self.map(['scripts/tk.py']), (['tk', 'hil']))     # hil.py imports tk
        self.assertEqual(self.map(['scripts/arduino_check.sh']), ['arduino_check'])
        self.assertEqual(self.map(['test/spec_refs.py']), (['spec_refs', 'spec_refs_fallback']))
        self.assertEqual(self.map(['test/spec_refs_test.py']), ['spec_refs_fallback'])
        self.assertEqual(self.map(['docs/DESIGN.md']), ['spec_refs'])

    def test_cpp_sources_run_the_cpp_binaries(self):
        self.assertEqual(self.map(['src/tesserkit/device.cpp']),
                         ['tesserkit_tests', 'tesserkit_fixtures'])
        self.assertEqual(self.map(['test/mqtt_cases.h']),
                         ['tesserkit_tests', 'tesserkit_fixtures'])
        self.assertEqual(self.map(['test/test_main.cpp']),
                         ['tesserkit_tests', 'tesserkit_fixtures'])

    def test_unknown_cmake_and_deps_lock_run_everything(self):
        for files in ([], ['README.md'], ['CMakeLists.txt'], ['cmake/example.cmake'],
                      ['deps.lock'], ['examples/idf/full/main/main.cpp'],
                      ['test/bench.py'], ['scripts/pin.sh'], ['.github/workflows/release.yml']):
            self.assertIsNone(self.map(files), files)

    def test_case_not_in_the_build_falls_back(self):
        self.assertIsNone(self.map(['test/e2e_udp.py'], cases=['tesserkit_tests']))

    def test_other_repos_run_all_ctest_except_tesserui_parts(self):
        self.assertEqual(self.map(['src/tesser/api.cpp'], name='TesserAPI'), ALL_CASES)
        self.assertIsNone(self.map(['CMakeLists.txt'], name='TesserAPI'))
        self.assertEqual(self.map(['bridge/bridge.mjs'], name='TesserUI', cases=['tesserui_tests']),
                         ['__bridge__'])
        self.assertEqual(self.map(['web/src/main.ts'], name='TesserUI', cases=['tesserui_tests']),
                         ['__web__'])
        self.assertEqual(self.map(['src/tesserui/x.cpp'], name='TesserUI', cases=['tesserui_tests']),
                         ['tesserui_tests'])
        # A mixed change must not drop the web or bridge tests because the
        # other part changed too.
        self.assertEqual(self.map(['web/src/main.ts', 'bridge/bridge.mjs'], name='TesserUI',
                                  cases=['tesserui_tests']),
                         ['__bridge__', '__web__'])
        self.assertEqual(self.map(['web/src/main.ts', 'src/tesserui/x.cpp'], name='TesserUI',
                                  cases=['tesserui_tests']),
                         ['tesserui_tests', '__web__'])


    def test_application_python_tests_run_their_own_case(self):
        # An application (known by layout: deps.lock plus firmware/, not by
        # name) registers its host tests as ctest cases named after the
        # test file -- add_test(NAME foo ...) for test/foo_test.py, in
        # firmware/ or the repo root, which ctest_cases already finds.
        # Changing test/foo_test.py should run only `foo`, with the same
        # fallbacks as the libraries: unknown files, CMake files and
        # deps.lock run everything, as does a case the build lacks.
        self.assertEqual(self.map(['test/foo_test.py'], name='MyApp', cases=['foo', 'bar']),
                          ['foo'])
        self.assertEqual(self.map(['test/foo_test.py', 'test/bar_test.py'], name='MyApp',
                                   cases=['foo', 'bar']),
                          ['bar', 'foo'])
        self.assertEqual(self.map(['test/led_state_test.py'], name='MyApp',
                                   cases=['led_state', 'foo']),
                          ['led_state'])


    def test_application_unknown_and_missing_case_fall_back(self):
        # The fallbacks are the libraries': an application file the mapping
        # does not know, a CMake file, deps.lock, or a test whose case the
        # build does not register runs everything (None), never a guess.
        for files in ([], ['README.md'], ['firmware/main/main.cpp'], ['test/helper.py'],
                       ['test/foo.py'], ['test/sub/foo_test.py'], ['CMakeLists.txt'],
                       ['firmware/CMakeLists.txt'], ['cmake/foo.cmake'], ['deps.lock']):
            self.assertIsNone(self.map(files, name='MyApp', cases=['foo']), files)
        # A known test whose case the build lacks, alone or beside a known
        # one, falls back rather than picking a case that runs nothing.
        self.assertIsNone(self.map(['test/missing_test.py'], name='MyApp', cases=['foo']))
        self.assertIsNone(self.map(['test/foo_test.py', 'test/missing_test.py'],
                                    name='MyApp', cases=['foo']))
        self.assertIsNone(self.map(['test/foo_test.py'], name='MyApp', cases=[]))


class CtestCases(unittest.TestCase):
    def test_foreach_expands_into_one_case_per_item(self):
        with tempfile.TemporaryDirectory() as d:
            open(os.path.join(d, 'CMakeLists.txt'), 'w').write(
                'add_test(NAME tesserkit_tests COMMAND tesserkit_tests)\n'
                'foreach(s device dmx udp)\n'
                '    add_test(NAME e2e_${s} COMMAND test.py)\n'
                'endforeach()\n')
            self.assertEqual(tk.ctest_cases(d),
                             ['tesserkit_tests', 'e2e_device', 'e2e_dmx', 'e2e_udp'])

    def test_build_and_managed_components_are_skipped(self):
        with tempfile.TemporaryDirectory() as d:
            os.makedirs(os.path.join(d, 'build'))
            open(os.path.join(d, 'build', 'CMakeLists.txt'), 'w').write('add_test(NAME bogus COMMAND x)\n')
            open(os.path.join(d, 'CMakeLists.txt'), 'w').write('add_test(NAME real COMMAND x)\n')
            self.assertEqual(tk.ctest_cases(d), ['real'])


class AffectedGit(unittest.TestCase):
    def test_changed_files_unions_committed_staged_unstaged_untracked(self):
        with tempfile.TemporaryDirectory() as d:
            def git(*a):
                subprocess.run(['git', *a], cwd=d, check=True, capture_output=True)
            git('init', '-q', '-b', 'main')
            git('config', 'user.email', 't@t'); git('config', 'user.name', 't')
            open(os.path.join(d, 'a.txt'), 'w').write('1\n')
            git('add', '.'); git('commit', '-qm', 'base')
            git('update-ref', 'refs/remotes/origin/main', 'HEAD')
            open(os.path.join(d, 'a.txt'), 'w').write('2\n')          # unstaged
            open(os.path.join(d, 'b.txt'), 'w').write('b\n')
            git('add', 'b.txt')                                        # staged
            git('commit', '-qm', 'work')                               # committed
            open(os.path.join(d, 'c.txt'), 'w').write('c\n')           # untracked
            self.assertEqual(sorted(tk.changed_files(d)), ['a.txt', 'b.txt', 'c.txt'])

    def test_changed_files_without_origin_main_is_none(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertIsNone(tk.changed_files(d))


class AffectedCtest(unittest.TestCase):
    def test_pattern_is_anchored(self):
        self.assertEqual(tk.ctest_pattern(['e2e_udp', 'hil']), r'^(e2e_udp|hil)$')

    def test_selected_cases_parses_ctest_N(self):
        def fake_run(cmd, **kw):
            class R: pass
            r = R(); r.returncode = 0
            r.stdout = 'Test project /b\n  Test  #9: e2e_udp\n  Test #11: hil\n'
            return r
        with unittest.mock.patch.object(tk.subprocess, 'run', fake_run):
            self.assertEqual(tk.selected_cases('/b', r'^(e2e_udp|hil)$'), ['e2e_udp', 'hil'])

    def test_test_repo_cases_fails_when_nothing_is_selected(self):
        with tempfile.TemporaryDirectory() as d:
            bindir = os.path.join(d, 'bin'); os.makedirs(bindir)
            for name, body in (('cmake', "#!/bin/sh\nexit 0\n"),
                               ('ctest', "#!/bin/sh\necho 'No tests were found!!!'\nexit 0\n")):
                p = os.path.join(bindir, name); open(p, 'w').write(body); os.chmod(p, 0o755)
            repo = os.path.join(d, 'repo'); os.makedirs(os.path.join(repo, 'src', 'tesserkit'))
            with unittest.mock.patch.dict(os.environ, {'PATH': bindir + os.pathsep + os.environ['PATH']}):
                self.assertEqual(tk.test_repo_cases(repo, ['e2e_nope']), 1)


class RunAffected(unittest.TestCase):
    def test_run_affected_bridge_and_web_run_node_and_pnpm(self):
        # Scenario: `tk check --affected` on a TesserUI checkout whose plan is
        # ['__bridge__', '__web__'] (affected_mapping, above) must run
        # TesserUI's bridge tests with `node --test test/*.test.mjs` from
        # bridge/ and its web tests with `pnpm test` from web/ (after a
        # `pnpm install` only when web/node_modules is missing), without
        # configuring or running any ctest case. Fake node/pnpm on PATH
        # record a `---<tool>` marker, their argv and their working
        # directory to d/argv and exit 0, as run_host does for cmake/ctest,
        # so the case checks the commands run_affected builds without
        # touching a real TesserUI checkout.
        with tempfile.TemporaryDirectory() as d:
            d = os.path.realpath(d)  # macOS: /var is a link, $PWD isn't
            bindir = os.path.join(d, 'bin')
            os.makedirs(bindir)
            log = os.path.join(d, 'argv')
            for name in ('node', 'pnpm'):
                fake = os.path.join(bindir, name)
                with open(fake, 'w') as f:
                    f.write("#!/bin/sh\nprintf '%s\\n' \"---$0\" \"cwd:$PWD\" \"$@\" >> \"$STUB_LOG\"\n")
                os.chmod(fake, 0o755)
            repo = os.path.join(d, 'repo')
            os.makedirs(os.path.join(repo, 'bridge'))
            os.makedirs(os.path.join(repo, 'web', 'node_modules'))
            with unittest.mock.patch.dict(os.environ,
                                          {'PATH': bindir + os.pathsep + os.environ['PATH'],
                                           'STUB_LOG': log}):
                rc = tk.run_affected(repo, ['__bridge__', '__web__'])
            self.assertEqual(rc, 0)
            with open(log) as f:
                lines = f.read().splitlines()
            # Exactly the two affected parts, in bridge-then-web order, each
            # from its own directory; web/node_modules exists, so no
            # `pnpm install` precedes `pnpm test`, and no cmake/ctest runs.
            self.assertEqual(lines, [
                f'---{os.path.join(bindir, "node")}',
                f'cwd:{os.path.join(repo, "bridge")}',
                '--test', 'test/*.test.mjs',
                f'---{os.path.join(bindir, "pnpm")}',
                f'cwd:{os.path.join(repo, "web")}',
                'test',
            ])

    def test_run_affected_missing_tool_falls_back_to_test_repo(self):
        # Scenario: a bridge plan without `node` on PATH (or a web plan
        # without `pnpm`) must not skip the part that changed: run_affected
        # falls back to the whole suite via test_repo(path), exactly once,
        # and runs neither fake tool. PATH is restricted to a bindir holding
        # only the other tool (or neither), so shutil.which finds the
        # missing one nowhere; tk.test_repo is patched, as a real repo_dir
        # lookup would reject the stand-in repo.
        with tempfile.TemporaryDirectory() as d:
            bindir = os.path.join(d, 'bin')
            os.makedirs(bindir)
            log = os.path.join(d, 'argv')
            repo = os.path.join(d, 'repo')
            os.makedirs(os.path.join(repo, 'bridge'))
            os.makedirs(os.path.join(repo, 'web', 'node_modules'))
            # (present tool, cases, missing tool): node missing for a
            # bridge plan, pnpm missing for a web plan, and both missing
            # for a mixed plan -- each must fall back, never run a fake.
            for present, cases in ((('pnpm',), ['__bridge__']),
                                   (('node',), ['__web__']),
                                   ((), ['__bridge__', '__web__'])):
                for name in present:
                    fake = os.path.join(bindir, name)
                    with open(fake, 'w') as f:
                        f.write("#!/bin/sh\nprintf '%s\\n' \"---$0\" \"$@\" >> \"$STUB_LOG\"\n")
                    os.chmod(fake, 0o755)
                with unittest.mock.patch.object(tk, 'test_repo',
                                                return_value=7) as fallback, \
                     unittest.mock.patch.dict(os.environ, {'PATH': bindir, 'STUB_LOG': log}):
                    rc = tk.run_affected(repo, cases)
                self.assertEqual(rc, 7, cases)  # the fallback's status, passed through
                fallback.assert_called_once_with(repo)
                self.assertFalse(os.path.exists(log), cases)  # no fake tool ran
                for name in present:  # leave no fake behind for the next subcase
                    os.unlink(os.path.join(bindir, name))


if __name__ == '__main__':
    unittest.main()
