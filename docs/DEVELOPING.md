# Developing TesserKIT and its siblings

This is the hands-on side: the commands for building, testing, linting and working with boards on your desk.
The specification is [DESIGN.md](DESIGN.md); the README covers what TesserKIT is.
The same commands serve the sibling repositories ([TesserAPI](https://github.com/leokeba/TesserAPI), [TesserUI](https://github.com/leokeba/TesserUI), [NowTP](https://github.com/leokeba/NowTP)), checked out beside this one:

```
~/Dev/TesserKIT   ~/Dev/TesserAPI   ~/Dev/TesserUI   ~/Dev/NowTP
```

## Tools

- [uv](https://docs.astral.sh/uv/) for anything in Python: the scripts declare their dependencies, and `uvx` runs tools (esptool, pyflakes) without installing them globally.
- ESP-IDF for firmware builds (`. ~/esp/esp-idf/export.sh`).
  CI builds with `release-v6.1`.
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
| `tk flash BOARD BUILD_DIR [--wait]` | Flash an ESP-IDF build's whole flash set (bootloader, partition table, app). NVS isn't written: the board keeps its settings. `--wait` waits for the board on its console, which answers a few seconds after the boot whatever the network does; with a URL it then checks HTTP too, without waiting on it (a board without a port waits on its URL). |
| `tk flash BOARD BUILD_DIR --erase` | Erase the whole flash first, then write the build: settings, accounts and saved networks are gone, and the board comes up on the build's default network. |
| `tk flash BOARD --release [TAG] --image NAME` | Download a GitHub release's app image (`full`, `classic`, `classic-gledopto`, `minimal`, `psram`, `tailscale`) and write it into `ota_0`, read off the board's own partition table; settings kept. Without a tag, the latest release. |
| `tk flash BOARD --release ... --factory` | The release's factory image over the whole flash: for a board coming from other firmware. It erases the settings. |
| `tk monitor BOARD [--seconds N] [--reset]` | Print the serial console. |
| `tk serial-test BOARD` | Find how to open the board's port without resetting it (below). |
| `tk get BOARD PATH [--serial]` | Read a path of the tree, over HTTP or over the console UART. Prints JSON. |
| `tk set BOARD PATH VALUE [--serial]` | Write a value or call an action. VALUE is JSON (`42`, `true`, `'"lamp"'`, `'{"a":1}'`); a bare word is a string. |
| `tk set BOARD /sys/factoryReset true --serial` | Unlock a board whose account you can't sign in to: the console is Admin (DESIGN §5.7), so no password is needed. The settings are erased and the board comes back on its build's default network. Use this, not an esptool erase. |
| `tk backup BOARD [-o FILE]` | Save the settings (`/sys/backup/settings`), Wi-Fi passwords and accounts included: keep the file private. |
| `tk backup BOARD --flash` | Read the whole flash over serial, and print its sha1. Do it before flashing a board that came with other firmware. |
| `tk restore BOARD FILE` | Put back a settings `.json` (over HTTP; the device restarts to apply it) or a whole-flash `.bin` (over serial). |
| `tk wifi BOARD [SSID] [--serial]` | Save a Wi-Fi network on the board, or update its password or `--bssid`; the other networks keep theirs. Without an SSID, the boards file's `"wifi"`. `--serial` reaches a board that is off the network. |
| `tk ota BOARD IMAGE.bin [--wait]` | A firmware update over HTTP, as the UI's upload does: no cable, settings kept. |
| `tk fleet BRIDGE [--image FILE[=VARIANT]]... [--only NODE]... [--dry-run]` | The nodes behind a board on USB (its `/peers`, over its console): each one's project, version and variant, or why it can't be read (offline, held on another channel). With `--image`, each node gets the image of its own firmware, one after the other through the bridge's relay, then tk waits for them to come back on it. A node gets an image only of its project and its variant (the image's file name, as a release's asset names it, or given after `=`), at an older version (`--force`: any). A node too old to say its variant gets its project's image only when named with `--only`, or with `--by-project`. `--bridge-too` updates the bridge last. The console's 115200 baud sets the pace: about 4 min for a 1.7 MB image. |
| `tk log BOARD [--recent] [--seconds N]` | The device's log lines over the network (`/sys/log`), live until Ctrl-C or for N seconds; `--recent` first prints the lines it kept. |
| `tk watch BOARD PATH [--snapshot] [--seconds N]` | A path's changes and events, live, one line each. |
| `tk coredump BOARD [--serial] [--search DIR]... [--elf F]` | Fetch the stored core dump (over HTTP, or `--serial` over the console) and print the crashed build's ELF sha256, which the dump's `ESP_CORE_DUMP_INFO` note holds. Without `--elf`, tk finds that build's `.elf` by hash — in the `--search DIR`s, `$TK_ELF_PATH`, `$TK_BUILD_ROOT/build-*`, `./build-*`, and with `--image NAME` the release's, when the board runs a release tag — and prints where it found it, or the places it looked and a non-zero exit when none matches: a wrong ELF decodes to a plausible but false backtrace. `tk coredump --file DUMP` decodes a dump already fetched, with no board. |
| `tk find [--update]` | TesserKIT devices on the network (mDNS), matched to the boards file by MAC. `--update` writes their addresses into it. |
| `tk build PROFILE [--pinned] [--flash BOARD] [--erase]` | Build an example: `full`, `classic`, `classic-gledopto`, `psram` (ESP32-S3), `minimal` or `tailscale`, in `~/.cache/tesserkit/build/build-<profile>-<target>` (or `$TK_BUILD_ROOT`). It reconfigures when the siblings' paths change, and prints the image's room. `--pinned` builds against deps.lock's commits, as CI does; without it, your checkouts (it says which differ from the pins). `--example DIR` builds any other ESP-IDF project, such as a sibling's `test/hardware`. `-D NAME=VALUE` passes the example's own options (`-D LED_GPIO=4`); `--config CONFIG_NAME=VALUE` sets any sdkconfig option, and tk warns when Kconfig changes it (idf.py takes no sdkconfig option on its command line). `--flash BOARD` flashes the build and waits for the board (settings kept, unless `--erase` wipes the whole flash first, as `tk flash --erase`). |
| `tk test [REPO] [FILTER] [--gcc]` | A repository's host tests (TesserUI's web tests too, with pnpm). `--gcc` runs them with GCC 14 in Docker, which refuses things Apple clang accepts. |
| `tk lint [REPO]` | pyflakes, shellcheck and actionlint (with shellcheck, as GitHub's runners have it), plus the docs checks. |
| `tk check [REPO] [--quick]` | Before pushing: lint, host tests, GCC 14 and the Xtensa syntax check (`--quick`: lint and host tests). |
| `tk check --affected` | A `--quick` run, then only the host tests the changes against `origin/main` can reach (committed, staged, unstaged and untracked files), chosen from the build's `add_test` names and the e2e scripts' imports: `test/e2e_X.py` runs `e2e_X`'s cases, `test/e2e_http.py` and `test/e2e_fakes.py` run every e2e case, `test/hil.py` runs `hil`, `scripts/tk.py` runs `tk` and `hil`, `src/` and the C++ tests run the C++ binaries, `docs/` runs `spec_refs`. It prints which cases it chose and why, and runs everything when a changed file is not mapped, a CMake file or `deps.lock` changed, or there is no change (or no `origin/main`) to diff against. The full suite still runs on the finished branch. |
| `tk check --install-hook` | Run `tk check --quick` before each `git push` of this repository (`git push --no-verify` skips it). |

Wherever a command takes a board, a port (`/dev/...`) or a URL (`http://<ip>`) works too.
Wherever it takes a repository, it defaults to the one you are in: tk works the same from TesserAPI, TesserUI or NowTP (below).
On a device with an admin account, pass `--token`, set `$TK_TOKEN`, put a `"token"` in the board's entry, or sign in with `--user NAME` (the password is asked).

### The boards file

`test/hil_boards.json` (gitignored; or the file `$TK_BOARDS` names) lists your boards.
`test/hil.py` reads the same file, in the format of `test/hil_boards.example.json`:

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
| `serialOpen` | How to open the port without resetting the board: `keep` (default) or `release`. `test/hil.py` and the e2e scripts follow it too. |
| `neverTouch` | Ports or MACs that belong to someone else (another project's board on the same machine). tk never opens or flashes them. |
| `onlyListed` | `true`: tk reaches only the boards the file lists, by port, by URL, or at an address whose device reports a listed board's MAC. For a shared machine, such as the nightly bench. |
| `wifi` | `{"ssid": ..., "password": ...}`: the network `tk wifi BOARD` saves by default. The file is gitignored: keep it so. |

On Linux, prefer the stable `/dev/serial/by-path/...` names: `/dev/ttyUSB*` numbers change with the plugging order.

### Opening a port without a reset

ESP32 boards with a USB-serial adapter (CP2102, CH340) reset through their EN pin when the adapter's RTS and DTR lines disagree.
USB-Serial-JTAG chips emulate the same circuit.
Holding both lines asserted, or both released, does nothing.

- `keep` leaves both lines as the driver raises them, together, when the port opens.
  It also keeps them so when the port closes (HUPCL cleared).
  Neither opening nor closing resets the board.
- `release` drops both before opening, DTR first.
  The moment between the two is a reset on most boards.
  It was how the test scripts opened ports until 2026-12-04; TesserAPI's `test/e2e_serial.py --release-open` still can.

`tk serial-test BOARD` opens the port in each mode, reads the uptime over the console twice, and tells you which mode leaves the board running.
Measured on 2026-12-04 on Linux with two CH340 Gledoptos: `keep` resets neither on open nor on close, while `release` resets on every open.
`tk monitor --reset` and esptool reset the board on purpose.

## Building firmware

```sh
tk build classic-gledopto --flash gledopto-c     # sources ESP-IDF's export.sh if idf.py isn't on the PATH
tk build full --pinned                           # what CI releases, at deps.lock's commits
```

By hand, which is what `tk build` runs:

```sh
. ~/esp/esp-idf/export.sh
idf.py -C examples/idf/full -B ~/build/classic-gledopto -DSDKCONFIG=~/build/classic-gledopto/sdkconfig \
       -DPROFILE=classic -DETHERNET_BOARD=gledopto build
tk flash gledopto-c ~/build/classic-gledopto --wait
```

- Keep build directories outside the repository, one per profile and target: a profile's settings apply to a new sdkconfig, and a reused build directory whose options disagree stops the build.
- The examples find the siblings beside this repository, or through `TESSERAPI_PATH`, `TESSERUI_PATH` and `NOWTP_PATH`, read when CMake configures.
  After changing one, run `idf.py ... reconfigure build`, or the old one stays.
- The siblings CI builds against are pinned in `deps.lock`, tsesp included, but only Tailscale builds need it: `tk build` (and `--pinned`) goes on without a tsesp checkout unless `-D TAILSCALE=y` or the `tailscale` profile, and then stops asking for the clone beside this repository (or `TSESP_PATH`); of the released images, only `tesserkit-tailscale` has it.
  `tk build --pinned` builds exactly what CI releases: it `git archive`s those commits into `~/.cache/tesserkit/src/<sha>/<Repository>`.
  The directory must be named after the repository: TesserAPI builds its NowTP transport only for a component named `NowTP`, so a copy named otherwise builds without it, and looks 87 KB smaller.
- A push can carry a sibling's push and its new pin together: `release.yml` turns on `wait-for-dependencies` for `firmware.yml`, so a `wait-dependencies` job polls each pinned commit's CI run (once a minute, up to 60 minutes) while the images build, and only the release waits on it.
  The run is judged by its jobs, ignoring `pages` (a failed Pages deployment holds nothing); a `[skip ci]` commit is walked back to the first ancestor with a run.
  `scripts/wait_for_dependencies.py` does the polling, with host cases in `test/wait_for_dependencies_test.py`.
- The examples' managed components (espressif/mdns, espressif/mqtt, espressif/w5500, joltwallet/littlefs) are pinned to exact versions in each example's `main/idf_component.yml`, and `dependencies.lock` stays gitignored.
  A committed lock cannot serve CI: the component manager rewrites it for every target (it records the target, and w5500's rule keeps it out of an esp32 build), and release.yml builds the examples for esp32, esp32s3 and esp32c3 (measured 2026-12-18).
  Upgrading a pin is a commit whose message states the image size change, the way the release summary shows each image's growth.
- A local ESP-IDF's images differ in size from CI's, even on the same branch.
  Compare sizes against the release run's `binary size` lines, and use local builds only for before/after differences.
- Wi-Fi credentials for the examples go in their gitignored `main/secrets.h` and become the build's default network.
  A board whose only network came from there loses it when flashed with a release image, which has none: save the network on the board (`/sys/network/wifi/networks`) to keep it across images.

- C3 builds need ESP-IDF's RISC-V GCC, which `export.sh` doesn't always put on the PATH (`~/.espressif/tools/riscv32-esp-elf/*/riscv32-esp-elf/bin`).
- OTA rollback needs `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`, a bootloader setting: flash the whole set (`tk flash BOARD BUILD_DIR`) once, not only the app.
  ESP-IDF refuses an update while the running image is still pending confirmation, and a rollback leaves the previous image pending too.
- A board coming from another firmware (a sibling's test firmware, WLED) may have another partition table: flash the whole set, not `tk ota`.
  Save its flash first if it may need to go back (`tk backup BOARD --flash`).
- Keep each build's `.elf` while its image is on a board: a core dump decodes only against the exact build.
  Releases publish theirs.
- The examples link TesserKIT, TesserAPI, NowTP, TesserUI and main with link-time optimisation (about 48 KB less); `-D LTO=n` builds without it, and CMake remembers it in that build directory until `-D LTO=y`.
  Decoding an LTO image's addresses one `addr2line` call at a time can miss a line on the first query of a process: give it all the addresses at once (`esp-coredump` and `tk coredump` do).
- To measure what a feature costs, build with and without it and subtract the image sizes; `idf.py -B <dir> size-files` and `size-components` show what grew.

## Testing

```sh
tk test                 # host tests, ASan and UBSan, clang
tk test --gcc           # the same with GCC 14, as CI's Linux jobs
tk test TesserAPI udp   # another repository, only the cases matching "udp"
./build/tesserkit_tests peers    # one service's cases straight from the binary (-v prints every check)
```

The tests on boards are scripts in `test/` (README, Testing).
`test/hil.py` builds, flashes and runs every suite on the boards of a boards file.
Before the suites hil sweeps every board's stored core dump.
Flashing the full set doesn't erase the coredump partition, so a dump outlives the image that wrote it (2026-12-06-2200: gledopto-c's transfers suite met ram-census's heap-trace dump).
A stored dump is saved into the work dir (the report dir) and its ELF hash printed.
When an ELF of the run's builds matches it, `tk coredump` decodes it into the report.
The board is then cleared over `clearCoredump` and the summary notes it, without failing the run.
A dump stored after the suites start is the run's own, and fails as before.
Each e2e script takes the device's URL and answers `--help`.

- A device restarts during several suites: the scripts treat an unanswered request as `None` and wait, with a bounded timeout.
- The bench's Wi-Fi loses segments, sometimes in bursts of seconds, so a request that times out says nothing about whether the device carried it out.
  A script writes a value with `e2e_http.Device.set_value()`, which sends a timed-out write again, and restarts the device with `e2e_http.restart()`, which settles a lost reply by the uptime and the reset reason: `/sys/restart` replies 500 ms before the restart, and TCP sends a lost segment again only after 1.1 to 2.7 s (measured on two boards on 2026-12-24).
  Both print a line when a reply was lost; an error status or a closed connection still fails.
- Captive portal and access-point tests need a phone or a laptop joining the device's network; a script can't do that part.
- Wi-Fi and ESP-NOW share one radio channel: boards meant to talk over NowTP must be on access points on the same channel.
- The Arduino build: `scripts/arduino_check.sh <build dir outside the repo>` (about 15 minutes cold, through `uvx platformio`).
  Warnings from the sibling sources print; a `-Wdeprecated` one fails the check, deprecation only, so unrelated new warnings do not block.
- Updates and rollback: `test/e2e_device.py http://<ip> --image <build>/<app>.bin --crash-image <crash build>/<app>.bin`.
  The crash image is the same example built with `-DCRASH_AT_BOOT=1` in another build directory: the device must roll back from it.
- Provisioning: a device built with `-DNO_DEFAULT_NETWORK=1` (factory-reset it with `POST /api/sys/factoryReset`), and `test/captive_probe` on a second board (`idf.py -C test/captive_probe -DAP_SSID=<the device's hostname> ...`), which joins its access point and prints `PROBE DONE`.
- GitHub release checks: `GITHUB_REPO` and `GITHUB_ASSET` in the example's `secrets.h` point the device's release feed elsewhere (`-DWITH_GITHUB=1`), such as `test/e2e_github.py`'s local server.
  `idf.py flash` rebuilds, so after editing `secrets.h` for one build and restoring it, flash that build's image without rebuilding (`tk flash BOARD BUILD_DIR`), or it loses the override.
- After a TesserUI change, rebuild its bundle header (`pnpm build` in TesserUI, which writes `src/tesserui/bundle/tesserui_bundle.h`) before building firmware: a stale header serves a stale UI.
- A board that restarts shows the ROM banner, whose `rst:0x…` line names the cause, and `/sys/status/resetReason` says it in words; measured on devkit-2 (CP2102, ESP32-D0WD-V3) on 2026-12-19: an EN-pin reset or a power-on boots with `rst:0x1 (POWERON_RESET)` and reads `power-on`, and `esp_restart()` (the restart action, a firmware update) boots with `rst:0xC (SW_CPU_RESET)` and reads `software`.
  A panic also boots with `rst:0xC (SW_CPU_RESET)` but reads `panic`: the panic handler ends in `esp_restart()`, yet ESP-IDF stores a hint in `RTC_CNTL_STORE6_REG` (`RTC_RESET_CAUSE_REG`) and returns it instead of `ESP_RST_SW` (measured on devkit-2 on 2026-12-22: the crash image rolled back from `ota_1` to `ota_0`).
- A reset through the EN pin (an adapter whose RTS and DTR disagree, "Opening a port without a reset" above) reads as `power-on` in `/sys/status/resetReason` on an ESP32: ESP-IDF has no reason for an external pin there (`ESP_RST_EXT` is "not applicable for ESP32", `esp_system.h`), and the ROM prints `rst:0x1 (POWERON_RESET)`, so a hardware restart is not distinguishable from a power-on; the uptime and the ROM banner are how to see it.

## Working in a sibling

tk lives in this repository, but works on all four.
It finds a repository by its sources (`src/tesser`, `src/tesserui`, `src/nowtp`, `src/tesserkit`), not its directory's name, so it works in worktrees too.
Its siblings come from the variables the builds read (`<NAME>_DIR` for CMake, `<NAME>_PATH` for ESP-IDF: `TESSERAPI_PATH`, `NOWTP_PATH`), else from beside the repository you are in, else from beside TesserKIT.

```sh
cd ~/Dev/NowTP
tk check                                  # NowTP's lint, host tests, GCC 14, Xtensa check (C++11)
tk check --install-hook                   # NowTP's own pre-push hook
cd ~/Dev/TesserAPI
tk build hardware --example test/hardware # its test firmware, with the siblings beside it
tk flash devkit-2 ~/.cache/tesserkit/build/build-hardware-esp32
```

### In an application

#### Starting one

A project of your own is three files: a `CMakeLists.txt`, an `sdkconfig.defaults`, and `main/main.cpp`, with `main/CMakeLists.txt` holding one line: `idf_component_register(SRCS "main.cpp" INCLUDE_DIRS ".")`.
Set `TESSERKIT_PATH`, `TESSERAPI_PATH` and `TESSERUI_PATH` to your checkouts first: the project reads them, and `tk build` forwards variables already in the environment.
Do not copy `examples/idf/minimal` out of this repository: its `CMakeLists.txt` computes the checkouts' paths from its place inside TesserKIT, so a copy fails at configure with `could not find requested file: .../cmake/deps.cmake`.

The project's `CMakeLists.txt` names the checkouts, reads the shared defaults, and turns on link-time optimisation:

```cmake
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "$ENV{TESSERAPI_PATH}" "$ENV{TESSERUI_PATH}" "$ENV{TESSERKIT_PATH}")
set(SDKCONFIG_DEFAULTS "$ENV{TESSERKIT_PATH}/cmake/app.defaults;${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(waterer)
include("$ENV{TESSERKIT_PATH}/cmake/lto.cmake")
tesserkit_lto()
```

`EXTRA_COMPONENT_DIRS` puts the three libraries in the build, and `SDKCONFIG_DEFAULTS` puts `cmake/app.defaults` first: the settings every firmware on TesserKIT needs (WebSocket, rollback, core dumps, IPv4 only), so later savings reach the project with a pin update.
If a service uses NowTP, add `"$ENV{NOWTP_PATH}"` to `EXTRA_COMPONENT_DIRS` as well.
The project's own `sdkconfig.defaults` comes second and wins: copy `examples/idf/minimal/sdkconfig.defaults` whole, which is only the board's choices (flash size, partition table, no Files service, no mDNS browse client):

```conf
# Read after cmake/app.defaults, the settings every firmware on TesserKIT
# shares (CMakeLists.txt).

# TesserKIT's partition table: two OTA slots, a core dump, no filesystem.
CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y
CONFIG_PARTITION_TABLE_CUSTOM=y
CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="/path/to/TesserKIT/partitions/tesserkit_4mb.csv"
# No Files service: TesserUI's file browser and editor chunks stay out of
# flash (about 7 KB; TesserUI 45411fa).
CONFIG_TESSERUI_NO_FILES_UI=y
CONFIG_TESSERUI_NO_EDITOR=y
# The browse client (espressif/mdns >= 1.16) costs about 13 KB and TesserKIT never browses.
CONFIG_MDNS_ENABLE_BROWSE=n
```

The only line that must change is the partition table's: the example's `../../../partitions/tesserkit_4mb.csv` is relative to its place inside this repository, so give the absolute path of your TesserKIT checkout's `partitions/tesserkit_4mb.csv`.
Defaults apply to a new sdkconfig only, so build in a fresh directory, or delete the old `sdkconfig` after changing them.

Then `main/main.cpp`: declare the device and its services, then `dev.begin()` mounts them, a service under `/sys/<name>`:

```cpp
// A garden valve: a setting, a status value, actions and a timed close.
#include <TesserKIT.h>
#include "driver/gpio.h"

namespace {
constexpr gpio_num_t kValvePin = GPIO_NUM_2;

class Valve : public tesserkit::Service {
public:
    explicit Valve(tesserkit::Device& dev) : Service(dev, "valve") {}
    void describe(tesser::Object& o) override {
        o.label("Valve");
        openNode_ = &o.value("open", open_).readOnly();
        o.value("seconds", seconds_).range(1, 600).unit("s").persist();
        o.action("water", [this] { set(true); });
        o.action("stop", [this] { set(false); });
    }
protected:
    void start() override {
        gpio_reset_pin(kValvePin);
        gpio_set_direction(kValvePin, GPIO_MODE_OUTPUT);
        gpio_set_level(kValvePin, 0);
    }
    void tick(uint32_t nowMs) override {
        if (open_ && static_cast<int32_t>(nowMs - endMs_) >= 0) set(false);
    }
private:
    void set(bool open) {
        open_ = open;
        endMs_ = dev_.loopMs() + static_cast<uint32_t>(seconds_) * 1000;
        gpio_set_level(kValvePin, open);
        openNode_->changed();
    }
    bool open_ = false;
    int seconds_ = 30;
    uint32_t endMs_ = 0;
    tesser::Node* openNode_ = nullptr;
};

tesserkit::Device dev("Waterer");
tesserkit::System sys(dev);
tesserkit::Network net(dev);
tesserkit::Time timekeeper(dev);
Valve valve(dev);
}  // namespace

extern "C" void app_main() { dev.begin(); }
```

`set()` calls `changed()` on `open`, so a change the application makes itself is pushed and saved, not only a write through the interface.
Build it from the project's directory with `tk build waterer --example .`, which puts the image in `$TK_BUILD_ROOT/build-waterer-esp32` (or `~/.cache/tesserkit/build`).

An application built on these libraries works the same way, and tk knows none by name: a repository with a `deps.lock` and an ESP-IDF project in `firmware/` is one.
Its `deps.lock` names its libraries (any of them, TesserMotion included), found by the same variables (`TESSERMOTION_PATH`) or beside it.

```sh
cd ~/Dev/ballet-motophonique
tk check --quick                          # its lint and host tests
tk check                                  # and GCC 14, and its firmware for each chip its workflows' targets: list
tk build                                  # firmware/, with the checkouts beside it
tk build --pinned                         # firmware/ at its deps.lock's commits, as its release builds it
```

The boards file and the board commands are the same whichever repository you are in.
Host tests run 8 at a time (`ctest -j8`): most of the suite is scripts waiting on fake devices, 6.5 minutes one by one and under 2 together.
A test that needs something there is one of per machine (a fixed port) says so with a `RESOURCE_LOCK` in CMakeLists.txt; the others take ports the system picks.
`$TK_CMAKE_ARGS` adds options to every host configure (`tk test`, `tk check`): the bench uses it for FetchContent's local copies.
`tk test --gcc` passes them to the gcc:14 container's cmake and mounts the host paths they name, so the container configures from the same local copies.
`$TK_GCC14_IMAGE` picks the image the gcc step runs in (default `gcc:14`, which installs cmake); the container script installs cmake only when the image lacks it, so a prebuilt image with cmake skips apt.

## On the nightly bench

Each card's session has `tk` on its PATH, from the card's own TesserKIT checkout, with:

- `$TK_BOARDS`: a boards file for the card.
  It lists the test boards, with their addresses found at the card's start, only when the card holds the boards lock; it is `onlyListed`, so tk opens no other port and reaches no other device, and the other project's board is in `neverTouch`.
- `$TK_BUILD_ROOT`: the task directory, so `tk build` puts its builds there.
- `$TK_CMAKE_ARGS`: FetchContent's local copies, since downloads stall on the bench's network.
- `$TK_GCC14_IMAGE`: on the bench, `tesserkit-gcc14` (gcc 14, cmake, make, ctest preinstalled), since apt-get stalls here; the default stays CI's plain `gcc:14`.

## Before pushing

- `tk check`: lint, host tests with clang and GCC 14, and the Xtensa syntax check of the portable sources (CI's GCC is stricter than Apple clang about `-Wconversion`).
  `tk check --install-hook` runs the quick half (lint and host tests) before each push.
- After a sibling change, pin it: `scripts/pin.sh TesserAPI=<sha> TesserUI=<sha> NowTP=<sha>`.
  Name every sibling: one you leave out moves to its checkout's HEAD.
- A push whose head commit says `[skip ci]` skips CI for every commit in it: never leave one at the head of a push that has code.
- Each push to main releases.
  A push of only `[skip ci]` commits right after a releasing push cancels that push's release, because the release job doesn't release a commit main has moved past.
  Start release.yml by hand on main (`gh workflow run release.yml --ref main`) to release it.
