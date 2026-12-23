// The committed golden fixture fixtures/sys.json (docs/DESIGN.md
// section 12) must not go stale: test/fixtures_main.cpp regenerates it by
// declaring every service on a Rig and writing r.schema("/"), so a service
// that gains or loses a node leaves the committed file behind until someone
// re-runs the generator. This case rebuilds that schema in memory, exactly
// as fixtures_main.cpp does, and compares it with the committed file, so
// the host suite fails when the two diverge.
#pragma once

#include <cstdio>
#include <string>

#include "check.h"
#include "rig.h"

namespace fixtures_cases {

namespace {

// A file of the repository under test, read whole; empty when it is not
// there (the caller's CHECK on it then names the path). Copied from
// mdns_cabled_light_cases.h's readText: stdio, not <fstream>, so libc++'s
// streams do not shadow record_cases.h's quoted(std::string) by ADL in the
// one translation unit test_main.cpp makes of every case header.
std::string readText(const std::string& path) {
    std::string text;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return text;
    char buf[512];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    std::fclose(f);
    return text;
}

std::string sourceFile(const char* relative) {
    return std::string(TESSERKIT_SOURCE_DIR) + "/" + relative;
}

}  // namespace

// Scenario: build the same Rig fixtures_main.cpp builds -- every service
// the generator declares, with the same board, files root, firmware repo
// and Ethernet board -- then take its root schema. The committed
// fixtures/sys.json must hold exactly that schema (plus the generator's
// trailing newline): any service change that is not regenerated makes the
// case fail, naming the staleness instead of letting the golden file drift.
TEST(tesserkit_fixtures) {
    rig::Rig r;
    tesserkit::System system(r.dev);
    tesserkit::Network network(r.dev);
    tesserkit::Time time(r.dev);
    tesserkit::Firmware firmware(r.dev);
    tesserkit::Files files(r.dev);
    tesserkit::Backup backup(r.dev);
    tesserkit::Timers timers(r.dev);
    tesserkit::Auth auth(r.dev);
    tesserkit::Mqtt mqtt(r.dev);
    tesserkit::ArtNet artnet(r.dev);
    tesserkit::Sacn sacn(r.dev);
    tesserkit::Bluetooth bluetooth(r.dev);
    tesserkit::NowTp nowtp(r.dev);
    tesserkit::Sequencer sequencer(r.dev);
    tesserkit::Log log(r.dev);
    tesserkit::Battery battery(r.dev);
    tesserkit::Sleep sleep(r.dev);
    tesserkit::UdpApi udp(r.dev);
    tesserkit::Peers peers(r.dev);
    tesserkit::Board board(r.dev, &network);
    board.button(17);  // a Gledopto's
    r.fake.pins.level[17] = true;
    files.root(r.fake.fs.dir.c_str());
    firmware.github("leokeba/TesserKIT", "tesserkit-minimal-{target}.bin");
    network.ethernet(tesserkit::boards::gledopto());
    CHECK(r.dev.begin());
    rig::Reply s = r.schema("/");
    CHECK_EQ(s.status, rig::Status::Ok);
    const std::string committed = readText(sourceFile("fixtures/sys.json"));
    CHECK(!committed.empty());  // TESSERKIT_SOURCE_DIR points at the repository
    // The generator writes the schema body plus one trailing newline.
    const std::string generated = s.body + "\n";
    if (generated != committed) {
        // Name where they first diverge instead of dumping both schemas.
        size_t at = 0;
        while (at < generated.size() && at < committed.size() &&
               generated[at] == committed[at])
            at++;
        printf("fixtures/sys.json is stale: generated %zu bytes, committed %zu bytes, "
               "first difference at byte %zu; regenerate with "
               "./build/tesserkit_fixtures fixtures\n",
               generated.size(), committed.size(), at);
    }
    CHECK(generated == committed);
}

}  // namespace fixtures_cases
