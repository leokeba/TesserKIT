#!/usr/bin/env python3
"""Host cases for every e2e script's --help and no-args answer: no board,
and without the optional modules (paho-mqtt, websocket-client, pyserial,
bleak). Runs under the plain Python3 CMake found, so no pip package is
assumed; an import-time optional import or a --help that reaches a device
fails it.

--help: the usage on stdout and exit 0.
No arguments: each script answers with its usage (docstring or argparse)
on a combined stream and a non-zero exit, never a traceback -- the contract
d74f3ab pinned for e2e_device.py alone. The docstring scripts print it to
stderr (sys.exit(__doc__)), argparse to stderr as well, so the combined
stream is what must be non-empty.

  python3 test/e2e_scripts_test.py [-v]
"""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))

names = ('e2e_device', 'e2e_dmx', 'e2e_ethernet', 'e2e_files', 'e2e_github',
         'e2e_power', 'e2e_secure', 'e2e_services', 'e2e_transfers', 'e2e_udp',
         'bench', 'hil', '../scripts/tk')


class ScriptsHelp(unittest.TestCase):
    def test_help_and_no_args(self):
        # --help: the usage on stdout and exit 0.
        for name in names:
            r = subprocess.run([sys.executable, HERE + '/' + name + '.py', '--help'],
                               capture_output=True, text=True)
            if r.returncode != 0 or not r.stdout.strip():
                print('test/' + name + '.py --help: rc=' + str(r.returncode) +
                      ' stdout=' + repr(r.stdout) + ' stderr=' + repr(r.stderr))
                sys.exit(1)
        # No arguments: the usage (docstring or argparse) and a non-zero exit,
        # never a traceback -- the contract d74f3ab pinned for e2e_device.py alone.
        # The docstring scripts print it to stderr (sys.exit(__doc__)), argparse to
        # stderr as well, so the combined stream is what must be non-empty.
        for name in names:
            r = subprocess.run([sys.executable, HERE + '/' + name + '.py'],
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if r.returncode == 0 or not r.stdout.strip() or 'Traceback' in r.stdout:
                print('test/' + name + '.py no args: rc=' + str(r.returncode) +
                      ' output=' + repr(r.stdout))
                sys.exit(1)


if __name__ == '__main__':
    unittest.main()