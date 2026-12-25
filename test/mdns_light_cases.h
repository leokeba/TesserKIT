// The light mDNS responder (docs/DESIGN.md section 5.2): the protocol,
// driven through MdnsLight's public interface against the fake socket --
// probes, announcements, conflicts and their renames, queries, goodbyes.
// The clock is the test's nowMs: nothing here sleeps.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "check.h"
#include "fake_platform.h"
#include "tesserkit/mdns_light.h"
#include "tesserkit/mdns_wire.h"

namespace mdns_light_cases {

using tesserkit::MdnsLight;
using tesserkit::NetIf;
using tesserkit::mdns::kHostTtl;
using tesserkit::mdns::kLegacyUnicastTtl;
using tesserkit::mdns::kServiceTtl;
using tesserkit::mdns::Host;
using tesserkit::mdns::Message;
using tesserkit::mdns::Record;
using tesserkit::mdns::Service;
using tesserkit::mdns::Type;
using tesserkit::mdns::announce;
using tesserkit::mdns::equalName;
using tesserkit::mdns::parseAnswers;
using tesserkit::mdns::parseQuestions;
using tesserkit::mdns::probe;
using tesserkit::mdns::Question;

constexpr uint32_t kIp1 = 0xC0A80164u;   // 192.168.1.100: the station
constexpr uint32_t kIp2 = 0xC0A8017Au;   // 192.168.1.122: Ethernet
constexpr uint32_t kOther = 0xC0A80165u; // 192.168.1.101: not ours
constexpr uint32_t kGroup = 0xE00000FBu; // 224.0.0.251

// The services MdnsLight advertises on `port` (the TXT records ESP-IDF's
// component carries): what the expected packets are built from, byte for
// byte.
Host hostOf(const std::string& name, uint32_t ip, const std::string& version, const std::string& group, uint16_t port) {
    Host h;
    h.name = name;
    h.ip = ip;
    if (port == 0) return h;  // no services: the host record alone
    for (int i = 0; i < 2; i++) {
        Service s;
        s.type = i == 0 ? "_http._tcp" : "_tesser._tcp";
        s.port = port;
        s.txt.push_back("api=/api");
        s.txt.push_back("ws=/ws");
        if (i == 0) {
            s.txt.push_back("version=" + version);
            s.txt.push_back("tesser=1");
        }
        if (!group.empty()) s.txt.push_back("group=" + group);
        h.services.push_back(std::move(s));
    }
    return h;
}

// Queues a datagram heard on `iface` from `from:port`, for the next tick.
void hear(fake::MdnsSocket& sock, NetIf iface, uint32_t from, uint16_t port, const Message& m) {
    fake::MdnsSocket::In in;
    in.iface = iface;
    in.fromIp = from;
    in.fromPort = port;
    in.data = m.bytes();
    sock.in.push_back(std::move(in));
}

// The three probes 250 ms apart, then the two announcements a second apart,
// starting at `t0`: one round per up interface.
void announceRound(MdnsLight& mdns, uint32_t t0) {
    for (uint32_t d : {0u, 250u, 500u, 750u, 1750u}) mdns.tick(t0 + d);
}

// Two packets, byte for byte (CHECK_EQ can't show a vector).
void expectPacket(const char* what, const std::vector<uint8_t>& got, const std::vector<uint8_t>& want) {
    if (got != want)
        check::fail(__FILE__, __LINE__, std::string(what) + ": " + std::to_string(got.size()) +
            " bytes differ from the expected " + std::to_string(want.size()));
}

TEST(mdns_light_probe_and_announce) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);

    const Host want = hostOf("myhost", kIp1, "1.2.3", "", 80);
    Message p;
    CHECK(probe(want, p));
    Message a;
    CHECK(announce(want, a));

    mdns.tick(0);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    CHECK_EQ(sock.out.back().toIp, kGroup);
    CHECK_EQ(sock.out.back().toPort, uint16_t(5353));
    expectPacket("probe 1", sock.out.back().data, p.bytes());

    mdns.tick(249);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;  // the second probe is not due yet
    mdns.tick(250);
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;
    mdns.tick(500);
    if (!CHECK_EQ(sock.out.size(), size_t(3))) return;

    mdns.tick(749);
    if (!CHECK_EQ(sock.out.size(), size_t(3))) return;  // the conflict window after the last probe
    mdns.tick(750);
    if (!CHECK_EQ(sock.out.size(), size_t(4))) return;
    expectPacket("announcement 1", sock.out.back().data, a.bytes());

    mdns.tick(1749);
    if (!CHECK_EQ(sock.out.size(), size_t(4))) return;
    mdns.tick(1750);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;
    expectPacket("announcement 2", sock.out.back().data, a.bytes());

    mdns.tick(2750);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;  // the round is done: nothing more
}

TEST(mdns_light_conflict_renames) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);

    mdns.tick(0);
    mdns.tick(250);
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;

    // An answer holding our name at another address: the name is taken.
    Message c;
    c.answer();
    const uint8_t other[4] = {192, 168, 1, 101};
    CHECK(c.addA(Message::Section::Answer, "myhost.local", other, kHostTtl, true));
    hear(sock, NetIf::Station, kOther, 5353, c);

    mdns.tick(500);
    // No goodbye: "myhost" was never announced (the round was still
    // probing), and a rename during probing sends none.  The first probe
    // of myhost-2 goes out.
    if (!CHECK_EQ(sock.out.size(), size_t(3))) return;
    Message p;
    CHECK(probe(hostOf("myhost-2", kIp1, "1.2.3", "", 80), p));
    expectPacket("first probe of myhost-2", sock.out[2].data, p.bytes());

    mdns.tick(750);
    // A second conflict: myhost-2 is taken too.
    Message c2;
    c2.answer();
    CHECK(c2.addA(Message::Section::Answer, "myhost-2.local", other, kHostTtl, true));
    hear(sock, NetIf::Station, kOther, 5353, c2);

    mdns.tick(1000);
    // No goodbye under myhost-2 either: it too was still probing.  The
    // first probe of myhost-3 goes out.
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;
    Message p3;
    CHECK(probe(hostOf("myhost-3", kIp1, "1.2.3", "", 80), p3));
    expectPacket("first probe of myhost-3", sock.out[4].data, p3.bytes());

    // The round under myhost-3 finishes: announced as myhost-3.
    mdns.tick(1250);
    mdns.tick(1500);
    Message a;
    CHECK(announce(hostOf("myhost-3", kIp1, "1.2.3", "", 80), a));
    mdns.tick(1750);
    if (!CHECK_EQ(sock.out.size(), size_t(8))) return;  // probes at 1250 and 1500, then the announcement
    expectPacket("announcement of myhost-3", sock.out.back().data, a.bytes());
}

TEST(mdns_light_conflict_host_allowed) {
    // A name conflict renames the responder to myhost-2 (see
    // mdns_light_conflict_renames): secure mode's Host check, which knows
    // only the configured hostname, then refuses http://myhost-2.local/
    // with 421. The announced name must be accepted as well.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);

    mdns.tick(0);
    mdns.tick(250);
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;

    // An answer holding our name at another address: the name is taken.
    Message c;
    c.answer();
    const uint8_t other[4] = {192, 168, 1, 101};
    CHECK(c.addA(Message::Section::Answer, "myhost.local", other, kHostTtl, true));
    hear(sock, NetIf::Station, kOther, 5353, c);

    mdns.tick(500);
    // No goodbye: "myhost" was never announced (the round was still
    // probing), and a rename during probing sends none. The first probe
    // of myhost-2 goes out.
    if (!CHECK_EQ(sock.out.size(), size_t(3))) return;
    Message p;
    CHECK(probe(hostOf("myhost-2", kIp1, "1.2.3", "", 80), p));
    expectPacket("first probe of myhost-2", sock.out[2].data, p.bytes());

    // The responder now announces myhost-2, and secure mode's Host check
    // must accept it (and its .local form) -- and still the hostname, and
    // still refuse everything else.
    CHECK_EQ(mdns.announced(), "myhost-2");
    CHECK(tesserkit::hostAllowed("myhost", "myhost-2", mdns.announced()));
    CHECK(tesserkit::hostAllowed("myhost", "MYHOST-2.local", mdns.announced()));
    CHECK(tesserkit::hostAllowed("myhost", "myhost", mdns.announced()));
    CHECK(tesserkit::hostAllowed("myhost", "myhost.local", mdns.announced()));
    CHECK(tesserkit::hostAllowed("myhost", "192.168.1.100", mdns.announced()));
    CHECK(!tesserkit::hostAllowed("myhost", "myhost-3.local", mdns.announced()));
    CHECK(!tesserkit::hostAllowed("myhost", "myhost-2.evil.com", mdns.announced()));
    // Without the announced name, the renamed form is still refused: the
    // announced name is what carries it.
    CHECK(!tesserkit::hostAllowed("myhost", "myhost-2.local"));
}

TEST(mdns_light_tiebreak_higher_keeps) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);  // 192.168.1.100

    // RFC 6762 section 8.2: a simultaneous probe from a lower address while
    // we are still probing: we simply ignore it.  Answering it would make
    // the other rename at once (the mdns-duel-board's duel 3); it defers to
    // us in its own round instead.
    Message p;
    CHECK(probe(hostOf("myhost", 0xC0A80163u, "9.9.9", "", 80), p));
    hear(sock, NetIf::Station, 0xC0A80163u, 5353, p);

    mdns.tick(0);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;  // our probe only: nothing answered
    CHECK_EQ(sock.out[0].toIp, kGroup);

    // We keep probing: the lower one's probe is ignored while we probe.
    mdns.tick(250);
    mdns.tick(500);
    if (!CHECK_EQ(sock.out.size(), size_t(3))) return;

    // Past the third probe the name is ours: the lower one's next probe is
    // answered -- the A record + SRV, TXT per service, unicast to the prober.
    hear(sock, NetIf::Station, 0xC0A80163u, 5353, p);
    mdns.tick(600);
    if (!CHECK_EQ(sock.out.size(), size_t(4))) return;
    CHECK_EQ(sock.out[3].toIp, 0xC0A80163u);
    CHECK_EQ(sock.out[3].toPort, uint16_t(5353));
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out[3].data.data(), sock.out[3].data.size(), r));
    CHECK_EQ(r.size(), size_t(5));
    if (r.size() == 5) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK_EQ(r[0].ip, kIp1);
    }
}

TEST(mdns_light_announced_defends_higher_probe) {
    // RFC 6762 section 8.2 settles probes between hosts still probing; once
    // a host has claimed the name (announced) it defends it against any
    // probe for it, whatever the prober's address.  The mdns-duel-board's
    // duel 3: an announced holder re-probed instead of defending a probe
    // from a higher address, and both boards ended up renamed.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "duel", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);  // 192.168.1.100: the lower address
    announceRound(mdns, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;  // announced as "duel"

    // A probe from a higher address (192.168.1.101) for the same name: we
    // hold it -- answer with our A record, unicast to the prober.
    const Host theirs = hostOf("duel", kOther, "1.2.3", "", 80);
    Message p;
    CHECK(probe(theirs, p));
    hear(sock, NetIf::Station, kOther, 5353, p);
    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    CHECK_EQ(sock.out.back().toIp, kOther);
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(5));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("duel.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK_EQ(r[0].ip, kIp1);  // our address: we keep the name
    }

    // Nothing re-probed and no rename: the round is done, the name stays.
    mdns.tick(3000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
}

TEST(mdns_light_tiebreak_lower_renames) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, 0xC0A80163u);  // 192.168.1.99: the lower address

    // RFC 6762 section 8.2: a simultaneous probe from a higher address:
    // they keep the name, and we (the lower address) do not rename at once --
    // nothing was announced yet.
    Message p;
    CHECK(probe(hostOf("myhost", kIp1, "9.9.9", "", 80), p));
    hear(sock, NetIf::Station, kIp1, 5353, p);

    mdns.tick(0);
    if (!CHECK_EQ(sock.out.size(), size_t(0))) return;  // no goodbye and no probe: we wait a second

    // A second later we probe the same name again.
    mdns.tick(1000);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;
    Message p2;
    CHECK(probe(hostOf("myhost", 0xC0A80163u, "1.2.3", "", 80), p2));
    expectPacket("re-probe of myhost", sock.out[0].data, p2.bytes());

    // A response defending the name: only then do we rename, and the round
    // goes on under myhost-2.
    Message c;
    c.answer();
    const uint8_t other[4] = {192, 168, 1, 100};
    CHECK(c.addA(Message::Section::Answer, "myhost.local", other, kHostTtl, true));
    hear(sock, NetIf::Station, kIp1, 5353, c);
    mdns.tick(1250);
    // No goodbye: "myhost" was never announced (the round was still
    // probing).  The rename goes straight to the first probe of myhost-2.
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;
    Message p3;
    CHECK(probe(hostOf("myhost-2", 0xC0A80163u, "1.2.3", "", 80), p3));
    expectPacket("first probe of myhost-2", sock.out[1].data, p3.bytes());

    // The round goes on under myhost-2: announced there (probes at 1500 and
    // 1750, then the first announcement).
    mdns.tick(1500);
    mdns.tick(1750);
    Message a;
    CHECK(announce(hostOf("myhost-2", 0xC0A80163u, "1.2.3", "", 80), a));
    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;  // probes at 1500 and 1750, then the announcement
    expectPacket("announcement of myhost-2", sock.out.back().data, a.bytes());
}

TEST(mdns_light_reprobe_rearms_on_each_loss) {
    // RFC 6762 section 8.2, TesserKIT's policy (Leo, 2026-12-19): while still
    // probing, every losing probe from a higher address restarts the one-second
    // wait -- two losing probes 250 ms apart re-probe at last loss + 1000 ms
    // (1500), not at first loss + 1000 (1250), and under the same name: only a
    // defending response renames.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);  // 192.168.1.100: the lower address

    mdns.tick(0);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;  // probe 1 of myhost

    // A probe for myhost from a higher address (192.168.1.101): they keep the
    // name; we do not rename at once, and the round restarts a second later.
    Message p;
    CHECK(probe(hostOf("myhost", kOther, "9.9.9", "", 80), p));
    hear(sock, NetIf::Station, kOther, 5353, p);
    mdns.tick(250);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;  // the restart cancels probe 2

    // A second losing probe 250 ms later: the wait restarts from here.
    hear(sock, NetIf::Station, kOther, 5353, p);
    mdns.tick(500);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;

    // First loss + 1000 ms (1250) is not due: the second losing probe moved
    // the wait.
    mdns.tick(1250);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;
    mdns.tick(1499);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;

    // The re-probe goes out at last loss + kReprobeDelayMs (1500 ms): the
    // same name, byte for byte the first probe -- no rename happened.
    mdns.tick(1500);
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    CHECK_EQ(sock.out.back().toIp, kGroup);
    CHECK_EQ(sock.out.back().toPort, uint16_t(5353));
    Message p2;
    CHECK(probe(hostOf("myhost", kIp1, "1.2.3", "", 80), p2));
    expectPacket("re-probe of myhost", sock.out.back().data, p2.bytes());
}

TEST(mdns_light_answers_queries) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;

    Message q;
    q.query();
    CHECK(q.addQuestion("myhost.local", Type::A));
    CHECK(q.addQuestion("_http._tcp.local", Type::PTR));
    CHECK(q.addQuestion("myhost._http._tcp.local", Type::SRV));
    hear(sock, NetIf::Station, kOther, 5353, q);

    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    CHECK_EQ(sock.out.back().toIp, kGroup);  // no unicast-response bit: the group
    CHECK_EQ(sock.out.back().toPort, uint16_t(5353));
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(3));
    if (r.size() == 3) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK_EQ(r[0].ttl, kHostTtl);
        CHECK_EQ(r[0].ip, kIp1);
        CHECK_EQ(r[1].name, std::string("_http._tcp.local"));
        CHECK_EQ(r[1].type, Type::PTR);
        CHECK_EQ(r[1].ttl, kServiceTtl);
        CHECK_EQ(r[2].name, std::string("myhost._http._tcp.local"));
        CHECK_EQ(r[2].type, Type::SRV);
        CHECK_EQ(r[2].ttl, kServiceTtl);
    }

    // A query for a name we don't hold: no answer, not even an empty one.
    Message q2;
    q2.query();
    CHECK(q2.addQuestion("other.local", Type::A));
    hear(sock, NetIf::Station, kOther, 5353, q2);
    mdns.tick(2100);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
}

TEST(mdns_light_query_gated_while_probing) {
    // RFC 6762 section 8.1: a host still probing stays silent -- it must not
    // answer for a name it does not hold yet, or every querier that hears it
    // caches a record that may still move (the mdns-duel-board's duel 3: a
    // board still probing answered a third party's query with a ttl=120 A
    // record).  Once the name is claimed -- past the third probe, announced --
    // queries are answered again.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);

    mdns.tick(0);  // probe 1: the name is not claimed yet
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;

    Message q;
    q.query();
    CHECK(q.addQuestion("myhost.local", Type::A));
    hear(sock, NetIf::Station, kOther, 5353, q);
    mdns.tick(250);  // the query is drained before the timers: no answer, probe 2
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;

    mdns.tick(500);  // probe 3: sent reaches 3, the claim begins (announcement phase)
    mdns.tick(750);  // announcement 1: the name is claimed outright
    if (!CHECK_EQ(sock.out.size(), size_t(4))) return;

    // A query now: answered, unicast to the querier (the QU bit).
    Message q2;
    q2.query();
    CHECK(q2.addQuestion("myhost.local", Type::A, true));
    hear(sock, NetIf::Station, kOther, 5353, q2);
    mdns.tick(800);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;
    CHECK_EQ(sock.out.back().toIp, kOther);
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK_EQ(r[0].ttl, kHostTtl);
        CHECK_EQ(r[0].ip, kIp1);
    }
}

TEST(mdns_light_qu_unicast) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);

    // The unicast-response bit: the answer goes to the querier, on its port.
    // A real mDNS querier sends from 5353 (RFC 6762 section 6.2): another
    // port would be a legacy unicast query, with the other form.
    Message q;
    q.query();
    CHECK(q.addQuestion("myhost.local", Type::A, true));
    hear(sock, NetIf::Station, kOther, 5353, q);

    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    CHECK_EQ(sock.out.back().toIp, kOther);
    CHECK_EQ(sock.out.back().toPort, uint16_t(5353));
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK_EQ(r[0].ip, kIp1);
    }
}

TEST(mdns_light_response_has_no_questions) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;

    // RFC 6762 section 6: a response MUST NOT contain questions; avahi drops
    // a whole response whose QDCOUNT is not zero. Bytes 4-5 of the header
    // hold that count (RFC 1035 section 4.1.1).
    Message q;
    q.query();
    CHECK(q.addQuestion("myhost.local", Type::A));
    hear(sock, NetIf::Station, kOther, 5353, q);

    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    CHECK_EQ(sock.out.back().toIp, kGroup);  // no unicast-response bit: the group
    CHECK_EQ(sock.out.back().toPort, uint16_t(5353));
    const std::vector<uint8_t>& d = sock.out.back().data;
    if (!CHECK(d.size() >= size_t(6))) return;
    CHECK_EQ(d[4], uint8_t(0));  // QDCOUNT high byte
    CHECK_EQ(d[5], uint8_t(0));  // QDCOUNT low byte
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK_EQ(r[0].ip, kIp1);
    }

    // The unicast-response bit: the same answer, to the querier (a real mDNS
    // one, from 5353).
    Message q2;
    q2.query();
    CHECK(q2.addQuestion("myhost.local", Type::A, true));
    hear(sock, NetIf::Station, kOther, 5353, q2);

    mdns.tick(2100);
    if (!CHECK_EQ(sock.out.size(), size_t(7))) return;
    CHECK_EQ(sock.out.back().toIp, kOther);
    CHECK_EQ(sock.out.back().toPort, uint16_t(5353));
    const std::vector<uint8_t>& d2 = sock.out.back().data;
    if (!CHECK(d2.size() >= size_t(6))) return;
    CHECK_EQ(d2[4], uint8_t(0));  // QDCOUNT high byte
    CHECK_EQ(d2[5], uint8_t(0));  // QDCOUNT low byte
    std::vector<Record> r2;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r2));
    CHECK_EQ(r2.size(), size_t(1));
    if (!r2.empty()) {
        CHECK_EQ(r2[0].name, std::string("myhost.local"));
        CHECK_EQ(r2[0].type, Type::A);
        CHECK_EQ(r2[0].ip, kIp1);
    }
}

TEST(mdns_light_legacy_unicast) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;

    // A query heard from a port other than 5353 is a legacy unicast one
    // (RFC 6762 section 6.7): the answer goes back by unicast to the
    // querier's address and port, repeats the query's ID and its question,
    // and keeps the records' TTLs at 10 s or below.
    Message q;
    q.query();
    q.setId(0x1234);
    CHECK(q.addQuestion("myhost.local", Type::A));
    hear(sock, NetIf::Station, kOther, 40000, q);

    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;  // one response
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    CHECK_EQ(sock.out.back().toIp, kOther);
    CHECK_EQ(sock.out.back().toPort, uint16_t(40000));

    const std::vector<uint8_t>& d = sock.out.back().data;
    if (!CHECK(d.size() >= size_t(12))) return;
    // The header repeats the query's ID (RFC 1035 section 4.1.1).
    CHECK_EQ((static_cast<unsigned>(d[0]) << 8) | d[1], 0x1234u);
    // QDCOUNT one: the question is echoed, byte for byte, right after the
    // header (RFC 1035 section 4.1.2).
    CHECK_EQ(d[4], uint8_t(0));
    CHECK_EQ(d[5], uint8_t(1));
    const std::vector<uint8_t>& qb = q.bytes();
    bool echoed = d.size() >= qb.size();
    for (size_t i = 12; i < d.size() && i < qb.size() && echoed; i++) echoed = d[i] == qb[i];
    CHECK(echoed);

    // The Answer Section, read with the wire parser on a copy whose ID is
    // zeroed again: parseAnswers takes mDNS responses only.
    std::vector<uint8_t> c = d;
    c[0] = 0;
    c[1] = 0;
    std::vector<Record> r;
    CHECK(parseAnswers(c.data(), c.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].type, Type::A);
        CHECK(r[0].ttl <= kLegacyUnicastTtl);  // at most 10 s (section 6.7)
        CHECK_EQ(r[0].ip, kIp1);
    }
}

TEST(mdns_light_goodbye_on_down) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);

    mdns.address(NetIf::Station, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(7));  // the A record + PTR, SRV, TXT per service
    if (r.size() == 7) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].ttl, uint32_t(0));
        CHECK_EQ(r[0].ip, kIp1);
    }

    mdns.tick(3000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;  // the interface is down: nothing more
}

TEST(mdns_light_off_says_goodbye) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);

    mdns.set(false, "", "", 0);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].ttl, uint32_t(0));
    }

    mdns.tick(3000);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;  // off: the socket is not even polled
}

TEST(mdns_light_hostname_change) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);

    mdns.set(true, "other", "1.2.3", 80);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;  // the goodbye under the old name
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].ttl, uint32_t(0));
    }

    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(7))) return;  // the goodbye, then the first probe of other
    Message p;
    CHECK(probe(hostOf("other", kIp1, "1.2.3", "", 80), p));
    expectPacket("first probe of other", sock.out.back().data, p.bytes());
}

TEST(mdns_light_goodbye_between_announcements) {
    // The 1 s gap between the first and second announcement: the first has
    // gone out (announces == 1) but announced is still false.  A rename in
    // this window must still send a TTL-0 goodbye under the old name, before
    // the new name's probes.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    for (uint32_t d : {0u, 250u, 500u, 750u}) mdns.tick(d);
    if (!CHECK_EQ(sock.out.size(), size_t(4))) return;  // three probes and the first announcement

    mdns.set(true, "other", "1.2.3", 80);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;  // the goodbye under the old name
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    if (!r.empty()) {
        CHECK_EQ(r[0].name, std::string("myhost.local"));
        CHECK_EQ(r[0].ttl, uint32_t(0));
    }
}

TEST(mdns_light_records_changed_reannounce) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);

    // The records changed: the announcement goes out at once, no probe round.
    mdns.set(true, "myhost", "2.0", 80);
    if (!CHECK_EQ(sock.out.size(), size_t(6))) return;
    Message a;
    CHECK(announce(hostOf("myhost", kIp1, "2.0", "", 80), a));
    expectPacket("re-announcement of 2.0", sock.out.back().data, a.bytes());

    mdns.group("lab");
    if (!CHECK_EQ(sock.out.size(), size_t(7))) return;
    Message b;
    CHECK(announce(hostOf("myhost", kIp1, "2.0", "lab", 80), b));
    expectPacket("re-announcement of the group", sock.out.back().data, b.bytes());

    mdns.tick(3000);
    if (!CHECK_EQ(sock.out.size(), size_t(7))) return;  // the round is over: nothing more
}

TEST(mdns_light_two_interfaces) {
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "myhost", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    mdns.address(NetIf::Ethernet, kIp2);

    // Each interface runs its own round: one probe each at the first tick.
    mdns.tick(0);
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;
    CHECK_EQ(sock.out[0].iface, NetIf::Station);
    CHECK_EQ(sock.out[1].iface, NetIf::Ethernet);
    Message p1;
    CHECK(probe(hostOf("myhost", kIp1, "1.2.3", "", 80), p1));
    Message p2;
    CHECK(probe(hostOf("myhost", kIp2, "1.2.3", "", 80), p2));
    expectPacket("station probe", sock.out[0].data, p1.bytes());
    expectPacket("ethernet probe", sock.out[1].data, p2.bytes());

    mdns.tick(250);
    mdns.tick(500);
    mdns.tick(750);
    mdns.tick(1750);
    if (!CHECK_EQ(sock.out.size(), size_t(10))) return;  // two rounds, done
    Message a2;
    CHECK(announce(hostOf("myhost", kIp2, "1.2.3", "", 80), a2));
    expectPacket("ethernet announcement", sock.out[9].data, a2.bytes());

    // A query heard on Ethernet is answered out of Ethernet, with its address.
    Message q;
    q.query();
    CHECK(q.addQuestion("myhost.local", Type::A));
    hear(sock, NetIf::Ethernet, kOther, 5353, q);
    mdns.tick(2000);
    if (!CHECK_EQ(sock.out.size(), size_t(11))) return;  // the two rounds, then the query answer
    CHECK_EQ(sock.out.back().iface, NetIf::Ethernet);
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    if (!r.empty()) {
        CHECK_EQ(r[0].ip, kIp2);  // the receiving interface's address
    }

    // Ethernet goes down: only it says goodbye.
    mdns.address(NetIf::Ethernet, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(12))) return;  // the query answer, then the goodbye
    CHECK_EQ(sock.out.back().iface, NetIf::Ethernet);
    std::vector<Record> g;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), g));
    if (!g.empty()) {
        CHECK_EQ(g[0].name, std::string("myhost.local"));
        CHECK_EQ(g[0].ttl, uint32_t(0));
        CHECK_EQ(g[0].ip, kIp2);
    }

    mdns.tick(3000);
    if (!CHECK_EQ(sock.out.size(), size_t(12))) return;  // the station keeps its address: nothing more
}

// The card of 2026-12-13 (mdns-linklocal-over-wifi): tesserkit-ce48.local
// resolved once over Wi-Fi to 169.254.73.206, while the board's Ethernet
// held 169.254.76.206 in every other run, before and after -- AutoIP held
// another address for a while, and mDNS announced it on the station's
// interface, against docs/DESIGN.md section 5.2 ("mDNS answers on each
// interface with its own"). Copied from mdns_light_two_interfaces: the
// station on a Wi-Fi lease and the cable on an AutoIP link-local address at
// once, and the query the bench sends over Wi-Fi is heard on the station.
TEST(mdns_station_answers_its_own_address) {
    // The card's addresses, a.b.c.d as (a << 24) | ..., as MdnsSocket's are.
    constexpr uint32_t kCableAutoIp = 0xA9FE4CCEu;  // 169.254.76.206: the cable's in every other run
    constexpr uint32_t kStrayAutoIp = 0xA9FE49CEu;  // 169.254.73.206: what the station answered once
    constexpr uint32_t kBench = 0xC0A80A01u;        // 192.168.10.1: the querier over Wi-Fi
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "tesserkit-ce48", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);  // the station's Wi-Fi lease
    mdns.address(NetIf::Ethernet, kCableAutoIp);
    announceRound(mdns, 0);  // both interfaces have claimed the name
    // A query for the host name, heard on the station.
    Message q;
    q.query();
    CHECK(q.addQuestion("tesserkit-ce48.local", Type::A));
    hear(sock, NetIf::Station, kBench, 5353, q);
    mdns.tick(3000);
    // The answer goes out of the station with the station's address alone:
    // one A record, kIp1 -- no 169.254 record, the cable's or any other.
    if (!CHECK_EQ(sock.out.size(), size_t(11))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Station);
    std::vector<Record> r;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (!r.empty()) CHECK_EQ(r[0].ip, kIp1);
    // The cable's AutoIP re-picks (a conflict on the wire): the station's
    // answer must not follow it.
    mdns.address(NetIf::Ethernet, kStrayAutoIp);
    // The cable says goodbye for its old address, out of the cable: TTL 0.
    if (!CHECK_EQ(sock.out.size(), size_t(12))) return;
    CHECK_EQ(sock.out.back().iface, NetIf::Ethernet);
    std::vector<Record> g;
    CHECK(parseAnswers(sock.out.back().data.data(), sock.out.back().data.size(), g));
    if (!g.empty()) {
        CHECK_EQ(g[0].name, std::string("tesserkit-ce48.local"));
        CHECK_EQ(g[0].ttl, uint32_t(0));
        CHECK_EQ(g[0].ip, kCableAutoIp);
    }
    hear(sock, NetIf::Station, kBench, 5353, q);
    mdns.tick(5000);
    // The station answers the second query with its own address still: the
    // cable's new AutoIP address stayed on the cable.
    if (!CHECK_EQ(sock.out.size(), size_t(14))) return;
    CHECK_EQ(sock.out[12].iface, NetIf::Station);
    std::vector<Record> r2;
    CHECK(parseAnswers(sock.out[12].data.data(), sock.out[12].data.size(), r2));
    CHECK_EQ(r2.size(), size_t(1));
    if (!r2.empty()) CHECK_EQ(r2[0].ip, kIp1);
    // And the cable probes under its new address, out of the cable.
    CHECK_EQ(sock.out[13].iface, NetIf::Ethernet);
    Message p;
    CHECK(probe(hostOf("tesserkit-ce48", kStrayAutoIp, "1.2.3", "", 80), p));
    expectPacket("cable probe after the re-pick", sock.out[13].data, p.bytes());
}

// The card of 2026-12-14 (mdns-linklocal-over-wifi), copied from
// mdns_light_two_interfaces: the station on its Wi-Fi lease and the cable on
// an AutoIP link-local address at once. Over Wi-Fi the bench resolves
// tesserkit-ce48.local every second through a restart loop; once in about ten
// runs it got 169.254.73.206, a stray AutoIP address the cable held for a
// while (169.254.76.206 in every other run), while DESIGN.md 5.2 says mDNS
// answers on each interface with its own. The query below is what the loop
// sends: heard on the station, and its answer must carry the station's
// address alone -- no 169.254 record, before the cable's AutoIP re-picks and
// after it. The boards run ESP-IDF's mdns component (Kconfig's default,
// TESSERKIT_MDNS_EXPRESSIF), where Mdns::address() is a no-op
// (network.cpp's "ESP-IDF's mdns does none of this"), so the 50-boot loop on
// the cabled Gledopto is the board half of this contract; this case is the
// host half the loop's result is read against. The sibling case above,
// mdns_station_answers_its_own_address, pins the same contract through its
// parsed records; this one scans the whole answer packet for any 169.254
// record, so a stray address hidden in one cannot pass.
TEST(mdns_linklocal_never_answers_over_wifi) {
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
}

TEST(mdns_light_goodbye_ttl_zero_not_conflict) {
    // RFC 6762 section 10.1: a record with TTL 0 is a goodbye, never a conflict.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "duel", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);
    announceRound(mdns, 0);
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;  // the round finished: announced as "duel"

    // A TTL-0 A answer for our name from another address: a goodbye, not a conflict.
    Message g;
    g.answer();
    const uint8_t other[4] = {192, 168, 1, 101};
    CHECK(g.addA(Message::Section::Answer, "duel.local", other, 0, true));
    hear(sock, NetIf::Station, kOther, 5353, g);

    mdns.tick(1000);
    // We keep our name: no goodbye sent, no new probe.
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;
}

// A shared network: two sockets that deliver each other's packets. Each has
// its own address, so handle() sees the sender's, not the multicast group's.
struct SharedNetwork {
    struct Socket : fake::MdnsSocket {
        uint32_t selfIp = 0;  // this socket's address: what it sends comes from here
        Socket* peer = nullptr;
        bool send(tesserkit::NetIf n, uint32_t ip, uint16_t port, const uint8_t* data, size_t len) override {
            const std::vector<uint8_t> bytes(data, data + len);  // copy before the move: the peer gets the packet
            Out o;
            o.iface = n;
            o.toIp = ip;
            o.toPort = port;
            o.data = bytes;
            out.push_back(std::move(o));
            if (peer) {
                In in;
                in.iface = n;
                in.fromIp = selfIp;  // the sender's address, not the destination
                in.fromPort = port;
                in.data = bytes;
                peer->in.push_back(std::move(in));
            }
            return true;
        }
    };
    Socket a;
    Socket b;
    SharedNetwork() {
        a.peer = &b;
        b.peer = &a;
    }
};

// The name a probe asks for: the first question's name, or "" if the packet
// is not a probe (an announcement or a response carries no questions).
std::string probeName(const std::vector<uint8_t>& data) {
    std::vector<Question> qs;
    if (!parseQuestions(data.data(), data.size(), qs) || qs.empty()) return "";
    return qs[0].name;
}

// Whether a socket announced a name: an A record for it with a TTL above zero
// (a goodbye's TTL-0 records are not an announcement).
bool announced(const SharedNetwork::Socket& s, const char* name) {
    for (const auto& o : s.out) {
        std::vector<Record> rs;
        if (!parseAnswers(o.data.data(), o.data.size(), rs)) continue;
        for (const Record& r : rs)
            if (r.type == Type::A && r.ttl != 0 && equalName(r.name, name)) return true;
    }
    return false;
}

TEST(mdns_light_duel_higher_wins) {
    // RFC 6762 section 8.2: two responders start at once for the same name.
    // The lexicographically later data wins, so the higher address keeps it;
    // the lower one yields and renames, and once settled neither renames again.
    SharedNetwork net;
    net.a.selfIp = kIp1;    // 192.168.1.100: the lower address
    net.b.selfIp = kOther;  // 192.168.1.101: the higher
    MdnsLight mdnsA(&net.a);
    MdnsLight mdnsB(&net.b);
    mdnsA.set(true, "duel", "1.2.3", 80);
    mdnsB.set(true, "duel", "1.2.3", 80);
    mdnsA.address(NetIf::Station, kIp1);
    mdnsB.address(NetIf::Station, kOther);

    // Ticked every 100 ms for 30 simulated seconds. A rename is a probe whose
    // question names a name different from the previous probe's: plain probes
    // and announcements are not renames.
    std::string lastA, lastB;
    uint32_t lastRenameA = 0, lastRenameB = 0;
    bool renamedA = false, renamedB = false;
    for (uint32_t t = 0; t <= 30000; t += 100) {
        const size_t beforeA = net.a.out.size();
        const size_t beforeB = net.b.out.size();
        mdnsA.tick(t);
        mdnsB.tick(t);
        for (size_t i = beforeA; i < net.a.out.size(); i++) {
            const std::string name = probeName(net.a.out[i].data);
            if (name.empty()) continue;
            if (!lastA.empty() && !equalName(name, lastA)) {
                renamedA = true;
                lastRenameA = t;
            }
            lastA = name;
        }
        for (size_t i = beforeB; i < net.b.out.size(); i++) {
            const std::string name = probeName(net.b.out[i].data);
            if (name.empty()) continue;
            if (!lastB.empty() && !equalName(name, lastB)) {
                renamedB = true;
                lastRenameB = t;
            }
            lastB = name;
        }
    }

    // The lower one renamed early and settled; the higher one never did.
    CHECK(renamedA);
    CHECK(lastRenameA < 10000);
    CHECK(!renamedB);
    CHECK(lastRenameB == 0);

    // The higher announces "duel" and never yields; the lower announces
    // "duel-2", and never announced "duel" (it renamed before announcing).
    CHECK(announced(net.b, "duel.local"));
    CHECK(!announced(net.b, "duel-2.local"));
    CHECK(announced(net.a, "duel-2.local"));
    CHECK(!announced(net.a, "duel.local"));
}

TEST(mdns_light_duel_loser_reprobes_same_name) {
    // RFC 6762 section 8.2: the loser of a simultaneous probe does not rename
    // at once -- nothing was announced yet.  It waits a second and probes the
    // same name again, renaming only when a response defends the name.
    fake::MdnsSocket sock;
    MdnsLight mdns(&sock);
    mdns.set(true, "duel", "1.2.3", 80);
    mdns.address(NetIf::Station, kIp1);  // 192.168.1.100: the lower address

    mdns.tick(0);  // our probe 1 for "duel"
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;

    // The higher address (192.168.1.101) probes the same name: we lose it.
    const Host theirs = hostOf("duel", kOther, "1.2.3", "", 80);
    Message p;
    CHECK(probe(theirs, p));
    hear(sock, NetIf::Station, kOther, 5353, p);
    mdns.tick(250);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;  // no probe now, and no goodbye

    // Nothing until a second after the probe we lost on, and the next probe
    // is for "duel" again -- the same name, not a rename.
    mdns.tick(1249);
    if (!CHECK_EQ(sock.out.size(), size_t(1))) return;
    mdns.tick(1250);
    if (!CHECK_EQ(sock.out.size(), size_t(2))) return;
    CHECK_EQ(probeName(sock.out[1].data), std::string("duel.local"));

    // No defending response yet: the round goes on under "duel" (probes 2 and
    // 3), still no goodbye and no rename.
    mdns.tick(1500);
    mdns.tick(1750);
    if (!CHECK_EQ(sock.out.size(), size_t(4))) return;
    CHECK_EQ(probeName(sock.out[2].data), std::string("duel.local"));
    CHECK_EQ(probeName(sock.out[3].data), std::string("duel.local"));

    // The higher one answers the re-probe: an A record for "duel.local" at
    // 192.168.1.101 with a TTL above zero defends the name.  Only then does
    // the loser rename -- no goodbye, "duel" was never announced -- and
    // probe for "duel-2".
    Message defense;
    defense.answer();
    const uint8_t otherIp[4] = {192, 168, 1, 101};
    CHECK(defense.addA(Message::Section::Answer, "duel.local", otherIp, kHostTtl, true));
    hear(sock, NetIf::Station, kOther, 5353, defense);
    mdns.tick(2000);
    // No goodbye: "duel" was never announced (three probes, no announcement
    // yet), and a rename during probing sends none.  The first duel-2 probe.
    if (!CHECK_EQ(sock.out.size(), size_t(5))) return;
    CHECK_EQ(probeName(sock.out[4].data), std::string("duel-2.local"));
}

}  // namespace mdns_light_cases
