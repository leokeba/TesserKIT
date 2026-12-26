// The cabled profiles' mDNS answer (docs/DESIGN.md section 5.2): the card
// mdns-light-on-cabled-boards. Caught 2026-12-14 with test/mdns_boot_loop.py
// (boot 3 of 50, gledopto-d): tesserkit-ce48.local answered over Wi-Fi with
// 169.254.73.206, a stray AutoIP address the cable held for a while, while
// the cable itself was on 169.254.76.206 in every other run. The cause is
// espressif's mdns component's duplicate-name answer path: while either
// interface's PCB is in its duplicate state (mdns_priv_pcb_set_duplicate,
// mdns_pcb.c), an A answer carries the other interface's address as a second
// record (mdns_send.c's MDNS_TYPE_A branch). No Kconfig suppresses it and
// TesserKIT's Expressif wrapper has no per-interface control, so the card
// switches the cabled builds to TesserKIT's light responder, which answers
// each interface with its own address (MdnsLight::respond, mdns_light.cpp:
// ifaces_[n].ip). The switch is the build selection: examples/idf/full's
// sdkconfig.defaults sets CONFIG_TESSERKIT_MDNS_LIGHT in Kconfig's
// TESSERKIT_MDNS choice (whose default, for other examples, is
// TESSERKIT_MDNS_EXPRESSIF).
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "fake_platform.h"
#include "mdns_light_cases.h"
#include "tesserkit/mdns_light.h"
#include "tesserkit/mdns_wire.h"

namespace mdns_cabled_light_cases {

using mdns_light_cases::announceRound;
using mdns_light_cases::expectPacket;
using mdns_light_cases::hear;
using mdns_light_cases::hostOf;
using mdns_light_cases::kIp1;
using tesserkit::MdnsLight;
using tesserkit::NetIf;
using tesserkit::mdns::Message;
using tesserkit::mdns::Record;
using tesserkit::mdns::Type;
using tesserkit::mdns::parseAnswers;
using tesserkit::mdns::probe;

namespace {

// A file of the repository under test, read whole; empty when it is not
// there (the caller's CHECK on it then names the path).
std::string readText(const std::string& path) {
    // stdio, not <fstream>/<sstream>: libc++'s streams declare std::quoted,
    // which then wins record_cases.h's quoted(std::string) by ADL in the one
    // translation unit test_main.cpp makes of every case header.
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

// The scenario, copied from mdns_light_cases.h's
// mdns_linklocal_never_answers_over_wifi (the host half of the contract the
// caught bug broke): the station on its Wi-Fi lease and the cable on an
// AutoIP link-local address at once; the query the boot loop sends every
// second is heard on the station, and its answer must carry the station's
// address alone -- no 169.254 record, before the cable's AutoIP re-picks and
// after it.
TEST(mdns_cabled_uses_light_responder) {
    // The card's addresses, a.b.c.d as (a << 24) | ..., as MdnsSocket's are.
    constexpr uint32_t kCableAutoIp = 0xA9FE4CCEu;  // 169.254.76.206: the cable's in every other run
    constexpr uint32_t kStrayAutoIp = 0xA9FE49CEu;  // 169.254.73.206: what the station answered once
    constexpr uint32_t kBench = 0xC0A80A01u;        // 192.168.10.1: the querier over Wi-Fi
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "tesserkit-ce48", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);      // the station's Wi-Fi lease
    mdns.address(NetIf::Ethernet, kCableAutoIp);
    announceRound(mdns, 0);  // both interfaces have claimed the name
    // A query for the host name, heard on the station: what the loop's
    // getent sends every second.
    Message q;
    q.query();
    CHECK(q.addQuestion("tesserkit-ce48.local", Type::A));
    hear(sock, NetIf::Station, kBench, 5353, q);
    mdns.tick(3000);
    // The card's reason: the answer out of the station carries the station's
    // address alone. One A record, kIp1 -- and no 169.254 byte pair anywhere
    // in the packet, so no record of the cable's address hides in one.
    if (!CHECK_EQ(sock.out.size(), size_t(11))) return;  // the round's ten packets, then the answer
    CHECK_EQ(static_cast<int>(sock.out.back().iface), static_cast<int>(NetIf::Station));
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) {
        CHECK_EQ(static_cast<int>(r[0].type), static_cast<int>(Type::A));
        CHECK_EQ(r[0].ip, kIp1);
    }
    const std::vector<uint8_t>& a = sock.out.back().data;
    bool noLinkLocal = true;
    for (size_t i = 0; i + 1 < a.size(); i++)
        if (a[i] == 0xA9 && a[i + 1] == 0xFE) noLinkLocal = false;  // 169.254/16 in network order
    CHECK(noLinkLocal);
    // The cable's AutoIP re-picks (a conflict on the wire): its goodbye goes
    // out of the cable for the old address, and the station's next answer
    // must not follow it.
    mdns.address(NetIf::Ethernet, kStrayAutoIp);
    if (!CHECK_EQ(sock.out.size(), size_t(12))) return;
    CHECK_EQ(static_cast<int>(sock.out.back().iface), static_cast<int>(NetIf::Ethernet));
    std::vector<Record> g;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), g));
    if (!g.empty()) {
        CHECK_EQ(g[0].name, std::string("tesserkit-ce48.local"));
        CHECK_EQ(g[0].ttl, uint32_t(0));
        CHECK_EQ(g[0].ip, kCableAutoIp);  // the cable's old address, on the cable
    }
    hear(sock, NetIf::Station, kBench, 5353, q);
    mdns.tick(5000);
    if (!CHECK_EQ(sock.out.size(), size_t(14))) return;  // the station's answer, then the cable's probe
    std::vector<Record> r2;
    CHECK(parseAnswers(sock.out[12].data.data(), sock.out[12].data.size(), r2));
    CHECK_EQ(static_cast<int>(sock.out[12].iface), static_cast<int>(NetIf::Station));
    CHECK_EQ(r2.size(), size_t(1));
    if (!r2.empty()) CHECK_EQ(r2[0].ip, kIp1);  // the station's address still
    // And the cable probes under its new address, out of the cable: the
    // re-pick stayed on the cable.
    CHECK_EQ(static_cast<int>(sock.out[13].iface), static_cast<int>(NetIf::Ethernet));
    Message p;
    CHECK(probe(hostOf("tesserkit-ce48", kStrayAutoIp, "1.2.3", "", 80), p));
    expectPacket("cable probe after the re-pick", sock.out[13].data, p.bytes());

    // The card's change itself: the cabled builds select this responder.
    // examples/idf/full/CMakeLists.txt turns -DETHERNET_BOARD=<board> into
    // CONFIG_FULL_ETHERNET_<board>=y; the same branch must append
    // CONFIG_TESSERKIT_MDNS_LIGHT=y, so every cabled build (tk's
    // classic-gledopto, and any profile built with an Ethernet board) picks
    // the light one of Kconfig's TESSERKIT_MDNS choice.
    const std::string example = readText(sourceFile("examples/idf/full/CMakeLists.txt"));
    CHECK(!example.empty());  // TESSERKIT_SOURCE_DIR points at the repository
    const size_t boardIf = example.find("if(DEFINED ETHERNET_BOARD)");
    CHECK(boardIf != std::string::npos);
    // The branch ends at the first endif() at column 0 (the board check's
    // own endif() is indented); the option must be appended inside it.
    const size_t boardEnd = example.find("\nendif()", boardIf);
    CHECK(boardEnd != std::string::npos);
    const std::string want = "list(APPEND TESSERKIT_FULL_ARGS \"CONFIG_TESSERKIT_MDNS_LIGHT=y\")";
    const size_t lightArg = example.find(want);
    CHECK(lightArg != std::string::npos);
    CHECK(lightArg > boardIf && lightArg < boardEnd);
    // The chain the option selects (the component's CMakeLists.txt): the
    // light responder's own source compiles, and espressif's mdns component
    // is required only by the EXPRESSIF branch.
    const std::string component = readText(sourceFile("CMakeLists.txt"));
    CHECK(component.find("elseif(CONFIG_TESSERKIT_MDNS_LIGHT)") != std::string::npos);
    CHECK(component.find("mdns_light_esp.cpp") != std::string::npos);
    // The switch is the full example's default (Leo, 2026-12-19): its base
    // sdkconfig.defaults selects the light responder, so every profile
    // (full, classic and psram, which read it first) takes it, and no
    // profile overrides the choice. The minimal and bluetooth examples keep
    // Kconfig's espressif default.
    const std::string base = readText(sourceFile("examples/idf/full/sdkconfig.defaults"));
    CHECK(!base.empty());
    CHECK(base.find("CONFIG_TESSERKIT_MDNS_LIGHT=y") != std::string::npos);
    // The component stays out of the build, not just out of TesserKIT's
    // wrapper: TesserAPI links espressif/mdns whenever a component named
    // mdns is in the build, so the example's manifest must not declare it
    // (and no CONFIG_MDNS_* line may survive in the defaults).
    const std::string manifest = readText(sourceFile("examples/idf/full/main/idf_component.yml"));
    CHECK(!manifest.empty());
    CHECK(manifest.find("  espressif/mdns:") == std::string::npos);  // no dependency entry
    CHECK(base.find("CONFIG_MDNS_") == std::string::npos);
    // The light responder is the default everywhere (Kconfig), and the
    // library's manifest no longer fetches the component for it: an
    // application that wants the espressif API declares it itself.
    const std::string kconfig = readText(sourceFile("Kconfig"));
    CHECK(!kconfig.empty());
    CHECK(kconfig.find("default TESSERKIT_MDNS_LIGHT") != std::string::npos);
    const std::string library = readText(sourceFile("idf_component.yml"));
    CHECK(!library.empty());
    CHECK(library.find("espressif/mdns:") == std::string::npos);
    for (const char* f : {"examples/idf/full/profiles/classic.defaults",
                          "examples/idf/full/profiles/psram.defaults"}) {
        const std::string text = readText(sourceFile(f));
        CHECK(!text.empty());
        CHECK(text.find("CONFIG_TESSERKIT_MDNS") == std::string::npos);
    }
}

}  // namespace mdns_cabled_light_cases