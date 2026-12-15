# Fuzz harnesses

libFuzzer harnesses, under ASan and UBSan, for what the network hands the DMX services (docs/DESIGN.md §5.9 ArtNet, §5.22 E1.31):

| Harness | Input | Checks |
|---|---|---|
| `fuzz_artnet` | first 4 bytes: the sender's IP; the rest: a datagram on port 6454, as test/artnet_cases.h builds it | ASan/UBSan over ArtNet::received (the parse, the universe match, the mappings' writes, poll replies) |
| `fuzz_sacn` | first 4 bytes: the sender's IP; the rest: a datagram on port 5568, as test/sacn_cases.h builds it | ASan/UBSan over Sacn::received (the parse, priorities and the sources' drop-and-elect, the mappings' writes) |
| `fuzz_mapped` | coarse (2 LE), fine (2 LE), min and max (one byte each, /4 − 1), threshold, kind (mod 4), then the frame's bytes | ASan/UBSan over DmxService::mapped; the result is "", a boolean or a number |

The two datagram harnesses run one device on the fake platform for the whole session, with a mapping to a plain value so the write path runs too: each input is delivered to the service's socket and the device steps 60 ms, as the host tests do.

## Running

clang with libFuzzer is needed (any clang ≥ 14; the tesserapi-clang docker image has it).
The network here can't fetch, so point ArduinoJson at its local tarball:

```sh
cmake -S . -B build-fuzz -G Ninja -DTESSERKIT_FUZZ=ON -DTESSERKIT_BUILD_TESTS=OFF \
      -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_CXX_FLAGS=-O1 \
      -DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON=<ArduinoJson v7.4.3 tarball>
cmake --build build-fuzz -j
python3 test/fuzz/seeds.py build-fuzz/seeds          # seeds from the host tests' packet builders
build-fuzz/test/fuzz/fuzz_artnet -max_total_time=1200 build-fuzz/seeds/artnet
```

CI (`.github/workflows/release.yml`, job `fuzz-smoke`) builds these on every push to main and runs each harness for 60 s on the seeds: a harness that stops building, or a shallow crash, fails the push, and the release waits on it.
A crash leaves `crash-<sha1>` in the current directory; `build-fuzz/test/fuzz/fuzz_artnet crash-<sha1>` replays it.
Each crash found becomes a host test case beside the code it concerns, with its fix.
