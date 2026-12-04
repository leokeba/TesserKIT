# Developing TesserKIT and its siblings

This is the hands-on side: the commands for building, testing, linting and working with boards on your desk.
The specification is [DESIGN.md](DESIGN.md); the README covers what TesserKIT is.
The same commands serve the sibling repositories ([TesserAPI](https://github.com/leokeba/TesserAPI), [TesserUI](https://github.com/leokeba/TesserUI), [NowTP](https://github.com/leokeba/NowTP)), checked out beside this one:

```
~/Dev/TesserKIT   ~/Dev/TesserAPI   ~/Dev/TesserUI   ~/Dev/NowTP
```

## Tools

- [uv](https://docs.astral.sh/uv/) for anything in Python: the scripts declare their dependencies, and `uvx` runs tools (esptool, pyflakes) without installing them globally.
- ESP-IDF for firmware builds (`. ~/esp/esp-idf/export.sh`). CI builds with `release-v6.1`.
- CMake and a C++17 compiler for the host tests; Docker for the GCC 14 run CI's Linux jobs match.

## tk

`scripts/tk.py` gathers the everyday commands.
Run it as it is (uv provides its dependencies), or link it into your PATH once:

```sh
ln -s ~/Dev/TesserKIT/scripts/tk.py ~/.local/bin/tk
tk --help
```

| Command | What it does |
|---|---|
| `tk boards [--mac]` | The boards in your boards file (plugged in or not), and every other serial port. `--mac` reads each port's MAC. |
| `tk mac BOARD` | Read a board's MAC and check it against the boards file. |
| `tk flash BOARD BUILD_DIR [--wait]` | Flash an ESP-IDF build's whole flash set (bootloader, partition table, app). NVS isn't written: the board keeps its settings. |
| `tk flash BOARD --release [TAG] --image NAME` | Download a GitHub release's app image (`full`, `classic`, `classic-gledopto`, `minimal`, `psram`) and write it into `ota_0`, read off the board's own partition table; settings kept. Without a tag, the latest release. |
| `tk flash BOARD --release ... --factory` | The release's factory image over the whole flash: for a board coming from other firmware. It erases the settings. |
| `tk monitor BOARD [--seconds N] [--reset]` | Print the serial console. |
| `tk serial-test BOARD` | Find how to open the board's port without resetting it (below). |
| `tk get BOARD PATH [--serial]` | Read a path of the tree, over HTTP or over the console UART. Prints JSON. |
| `tk set BOARD PATH VALUE [--serial]` | Write a value or call an action. VALUE is JSON (`42`, `true`, `'"lamp"'`, `'{"a":1}'`); a bare word is a string. |
| `tk backup BOARD [-o FILE]` | Save the settings (`/sys/backup/settings`), Wi-Fi passwords and accounts included: keep the file private. |
| `tk backup BOARD --flash` | Read the whole flash over serial, and print its sha1. Do it before flashing a board that came with other firmware. |
| `tk restore BOARD FILE` | Put back a settings `.json` (over HTTP; the device restarts to apply it) or a whole-flash `.bin` (over serial). |
| `tk test [REPO] [FILTER] [--gcc]` | A repository's host tests (TesserKIT by default). `--gcc` runs them with GCC 14 in Docker, which refuses things Apple clang accepts. |
| `tk lint [REPO]` | pyflakes, shellcheck and actionlint (with shellcheck, as GitHub's runners have it), plus TesserKIT's docs checks. |

Wherever a command takes a board, a port (`/dev/...`) or a URL (`http://<ip>`) works too.
On a device with an admin account, pass `--token`, set `$TK_TOKEN`, put a `"token"` in the board's entry, or sign in with `--user NAME` (the password is asked).

### The boards file

`test/hil_boards.json` (gitignored; or the file `$TK_BOARDS` names) lists your boards. `test/hil.py` reads the same file, in the format of `test/hil_boards.example.json`:

```json
{
  "neverTouch": ["/dev/cu.usbserial-7", "b0:a7:32:14:b2:58"],
  "boards": [
    {"name": "gledopto-c", "mac": "70:4b:ca:8f:bd:e4", "port": "/dev/cu.wchusbserial10",
     "url": "http://192.168.1.30", "baud": 115200, "serialOpen": "keep"}
  ]
}
```

| Field | Meaning |
|---|---|
| `name`, `mac`, `port`, `url` | How to reach the board. The MAC is checked before anything writes its flash: a port that moved to another board is refused. |
| `baud` | esptool's baud rate, 460800 by default. CH340 boards (the Gledoptos) want 115200. |
| `target` | `esp32` (default), `esp32s3` or `esp32c3`, for `--release`. |
| `token` | A bearer token for a device in secure mode. |
| `serialOpen` | How to open the port without resetting the board: `keep` (default) or `release`. |
| `neverTouch` | Ports or MACs that belong to someone else (another project's board on the same machine). tk never opens or flashes them. |

On Linux, prefer the stable `/dev/serial/by-path/...` names: `/dev/ttyUSB*` numbers change with the plugging order.

### Opening a port without a reset

ESP32 boards with a USB-serial adapter (CP2102, CH340) reset through their EN pin when the adapter's RTS and DTR lines disagree.
USB-Serial-JTAG chips emulate the same circuit.
Holding both lines asserted, or both released, does nothing.

- `keep` leaves both lines as the driver raises them, together, when the port opens.
  It also keeps them so when the port closes (HUPCL cleared).
  Neither opening nor closing resets the board.
- `release` drops both before opening, DTR first. The moment between the two is a reset on most boards.
  It is what TesserAPI's `test/e2e_serial.py` does.

`tk serial-test BOARD` opens the port in each mode, reads the uptime over the console twice, and tells you which mode leaves the board running.
Measured on 2026-12-04 on Linux with two CH340 Gledoptos: `keep` resets neither on open nor on close, while `release` resets on every open.
`tk monitor --reset` and esptool reset the board on purpose.

## Building firmware

```sh
. ~/esp/esp-idf/export.sh
idf.py -C examples/idf/full -B ~/build/classic-gledopto -DSDKCONFIG=~/build/classic-gledopto/sdkconfig \
       -DPROFILE=classic -DETHERNET_BOARD=gledopto build
tk flash gledopto-c ~/build/classic-gledopto --wait
```

- Keep build directories outside the repository, one per profile and target: a profile's settings apply to a new sdkconfig, and a reused build directory whose options disagree stops the build.
- The examples find the siblings beside this repository, or through `TESSERAPI_PATH`, `TESSERUI_PATH` and `NOWTP_PATH`, read when CMake configures. After changing one, run `idf.py ... reconfigure build`, or the old one stays.
- The siblings CI builds against are pinned in `deps.lock`. To build exactly what CI releases, check out those commits (or `git archive` them into a directory named after the repository).
- A local ESP-IDF's images differ in size from CI's, even on the same branch. Compare sizes against the release run's `binary size` lines, and use local builds only for before/after differences.
- Wi-Fi credentials for the examples go in their gitignored `main/secrets.h` and become the build's default network. A board whose only network came from there loses it when flashed with a release image, which has none: save the network on the board (`/sys/network/wifi/networks`) to keep it across images.

## Testing

```sh
tk test                 # host tests, ASan and UBSan, clang
tk test --gcc           # the same with GCC 14, as CI's Linux jobs
tk test TesserAPI udp   # another repository, only the cases matching "udp"
```

The tests on boards are scripts in `test/` (README, Testing). `test/hil.py` builds, flashes and runs every suite on the boards of a boards file.

## Before pushing

- `tk lint` and `tk test`, and `tk test --gcc` when tests changed.
- After a sibling change, pin it: `scripts/pin.sh TesserAPI=<sha> TesserUI=<sha> NowTP=<sha>`. Name every sibling: one you leave out moves to its checkout's HEAD.
- Each push to main releases. A push of only `[skip ci]` commits right after a releasing push cancels that push's release, because the release job doesn't release a commit main has moved past. Start release.yml by hand on main (`gh workflow run release.yml --ref main`) to release it.
