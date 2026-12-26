// UdpApi (docs/DESIGN.md section 5.18), with a second node on the network:
// its own tree and TesserAPI's UdpLink, the datagrams carried in memory.
#pragma once

#include <memory>

#include "rig.h"

namespace udp_cases {

using rig::at;
using rig::Op;
using rig::Status;
using tesser::PeerAddress;

inline PeerAddress ip(uint8_t last, uint16_t port = 8484) { return tesser::udpAddress(192, 168, 1, last, port); }

// Whether a datagram sent to `to` reaches the node at `self`: every node
// for the empty address, x.x.x.255 for the nodes on its port.
inline bool reaches(const PeerAddress& to, const PeerAddress& self) {
    if (to.length == 0) return true;
    if (to == self) return true;
    return to.length == 6 && to.bytes[3] == 255 && to.bytes[4] == self.bytes[4] && to.bytes[5] == self.bytes[5];
}

struct UdpRig : rig::Rig {
    tesserkit::UdpApi udp{dev};
    bool lamp = false;
    int plays = 0;
    // The other node: a lamp, and a play action.
    tesser::Api peerApi;
    bool peerLamp = false;
    int peerPlays = 0;
    std::string peerLast;
    std::vector<std::pair<PeerAddress, std::vector<uint8_t>>> peerOut;
    std::unique_ptr<tesser::UdpLink> peer;
    PeerAddress self = ip(59), other = ip(97);

    UdpRig() {
        auto& o = dev.api().object("lamp");
        o.value("on", lamp).writeAccess(tesser::Access::User);
        o.action("play", [this] { plays++; });
        auto& p = peerApi.object("lamp");
        p.value("on", peerLamp);
        p.action("play", [this](std::string step) {
            peerPlays++;
            peerLast = step;
        });
        peerApi.label("Peer");
        peerApi.authenticate([](std::string_view) { return tesser::Access::Admin; });
        peer.reset(new tesser::UdpLink(
            &peerApi,
            [this](const PeerAddress& to, const uint8_t* d, size_t n) {
                peerOut.push_back({to, std::vector<uint8_t>(d, d + n)});
                return true;
            },
            [this] { return static_cast<uint32_t>(fake.core.now); }));
        peer->setName("lamp-f37c");
        const uint8_t mac[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, 0x7c};
        peer->setDeviceId(mac);
        peer->start(0x9000);
        peer->advertise();
    }
    tesser::UdpLink* link() { return fake.udpApi.link(); }
    // Starts the device, with an address so the service starts at once.
    void online() {
        CHECK(dev.begin());
        const uint8_t mac[6] = {0xc8, 0xf0, 0x9e, 0xf4, 0xa6, 0x7c};
        dev.address(tesserkit::NetIf::Station, 0xC0A8013B);
        dev.address(0xC0A8013B, mac);
        pump();
    }
    // Carries the datagrams both ways and runs both nodes until quiet,
    // `ms` of device periods at least.
    void pump(uint32_t ms = 100) {
        for (uint32_t t = 0; t < ms || !quiet(); t += 20) {
            if (t > 20000) break;
            // Through the chaos, when on: lost, late or out of order.
            auto mine = fake.chaos.carry(mineLine, fake.udpApi.take());
            auto theirs = fake.chaos.carry(theirLine, std::move(peerOut));
            peerOut.clear();
            for (auto& d : mine) {
                if (reaches(d.to, other)) peer->packet(self, d.data.data(), d.data.size());
            }
            for (auto& d : theirs) {
                if (link() && link()->running() && reaches(d.first, self)) {
                    link()->packet(other, d.second.data(), d.second.size());
                }
            }
            peer->tick();
            if (link()) link()->tick();
            step(20);
        }
    }
    bool quiet() const {
        return !fake.udpApi.sent() && peerOut.empty() && mineLine.held.empty() && theirLine.held.empty();
    }
    fake::Chaos::Line<fake::UdpApi::Datagram> mineLine;
    fake::Chaos::Line<std::pair<PeerAddress, std::vector<uint8_t>>> theirLine;
    // A request from the other node to the device, over UDP.
    rig::Reply fromPeer(Op op, const char* path, const char* body = "") {
        auto r = std::make_shared<rig::Reply>();
        peer->endpoint().request(self, op, path, body, [r](Status s, JsonVariantConst b) {
            r->status = s;
            serializeJson(b, r->body);
            r->done = true;
        });
        pump();
        return *r;
    }
    // An action of the device, completed over the network.
    rig::Reply call(const char* path, const char* body) {
        auto r = std::make_shared<rig::Reply>();
        admin.request(Op::Set, path, body, [r](Status s, JsonVariantConst b) {
            r->status = s;
            serializeJson(b, r->body);
            r->done = true;
        });
        for (int i = 0; i < 50 && !r->done; i++) {
            admin.process();
            pump(20);
        }
        admin.process();
        return *r;
    }
};

TEST(udp_starts_with_an_address_and_mounts_nodes) {
    UdpRig r;
    CHECK(r.dev.begin());
    r.step(100);
    CHECK_EQ(r.fake.udpApi.begins, 0);  // no network yet
    const uint8_t mac[6] = {0xc8, 0xf0, 0x9e, 0xf4, 0xa6, 0x7c};
    r.dev.address(0xC0A8013B, mac);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, 1);
    CHECK_EQ(r.fake.udpApi.port, 8484);
    CHECK_EQ(r.fake.udpApi.name, r.dev.hostname());
    CHECK_EQ(r.value("/sys/udp/status/running"), "true");
    r.pump(1000);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);
    CHECK(r.value("/sys/udp/status/sent") != "0");
}

// The board cannot tell "nothing arrived" from "arrived and dropped":
// /sys/udp/status showed running/sent/received/retransmits/failed only, while
// a malformed or headerless datagram is dropped before stats_.received++
// (TesserAPI's UdpLink::packet, udp_link.cpp) and UdpLink::Stats::dropped was
// not exposed there. A headerless datagram through the fake link moves
// status/dropped, received unmoved; a valid framed request moves received.
TEST(udp_status_shows_dropped_datagrams) {
    UdpRig r;
    r.online();
    r.pump(1200);  // settle: the traffic of the start, carried and answered
    r.step(20);    // one tick: the status shows the settled counters
    CHECK_EQ(r.value("/sys/udp/status/running"), "true");
    CHECK_EQ(r.value("/sys/udp/status/dropped"), "0");
    const std::string received0 = r.value("/sys/udp/status/received");
    // A headerless datagram: any bytes will do — too short for the link's
    // header (readHeader wants kHeader of them), and the first is no
    // kSideMagic (0x55), so packet() takes neither path but the drop.
    const uint8_t junk[3] = {0x01, 0x02, 0x03};
    r.link()->packet(r.other, junk, sizeof(junk));
    r.step(20);  // one tick: the status already shows the drop
    CHECK_EQ(r.value("/sys/udp/status/dropped"), "1");
    CHECK_EQ(r.value("/sys/udp/status/received"), received0);  // the drop is before the count
    // A valid framed request from the peer: served (the status says Ok), and
    // counted in received — twice: the request datagram, and the peer's
    // acknowledgement of our reply; every valid datagram counts, whatever its
    // type, while a headerless one counts none of them.
    rig::Reply got = r.fromPeer(Op::Get, "/lamp/on");
    CHECK_EQ(got.status, Status::Ok);
    r.step(1100);
    CHECK_EQ(std::stoul(r.value("/sys/udp/status/received")), std::stoul(received0) + 2);
}

// The status was refreshed only every second, so a headerless probe and
// peer chatter landing in the same interval moved dropped and received
// together and a board check could not tell them apart in one read.
// refresh() now runs on every tick: one period after the drop, the status
// already shows it.
TEST(udp_status_refreshes_every_tick) {
    UdpRig r;
    r.online();
    r.pump(1200);  // settle: the traffic of the start, carried and answered
    r.step(20);
    CHECK_EQ(r.value("/sys/udp/status/dropped"), "0");
    const uint8_t junk[3] = {0x01, 0x02, 0x03};
    r.link()->packet(r.other, junk, sizeof(junk));
    r.step(20);  // one period, well under the old one-second poll
    CHECK_EQ(r.value("/sys/udp/status/dropped"), "1");
}

// What was served is nowhere in the status either: DatagramEndpoint counts
// the requests it serves (its Stats::requests, raised in EndpointServer::serve),
// reachable through UdpLink::endpoint().stats(), but /sys/udp/status did not
// show them — so "arrived and served" could not be told from "nothing
// happened" beyond the datagram counts. A framed request from a peer moves
// status/requests by one.
TEST(udp_status_counts_served_requests) {
    UdpRig r;
    r.online();
    r.pump(1200);  // settle: the traffic of the start, carried and answered
    r.step(1100);  // and the poll: the status shows the settled counters
    CHECK_EQ(r.value("/sys/udp/status/requests"), "0");  // the start's traffic is advertisements, not requests
    rig::Reply got = r.fromPeer(Op::Get, "/lamp/on");
    CHECK_EQ(got.status, Status::Ok);
    r.step(1100);
    CHECK_EQ(r.value("/sys/udp/status/requests"), "1");
}

// The endpoint's call table is nowhere in the status either: DatagramEndpoint
// counts the calls in flight, the ones refused because the table was full
// (maxCalls) and the peak in flight, reachable through
// UdpLink::endpoint(), but /sys/udp/status did not show them — so a full
// table, whose refusals are silent, could not be told from a quiet network.
// Fill the table past maxCalls (2) with requests to a peer that never
// answers, then read calls, callsPeak and callsFull back from the status.
TEST(udp_status_shows_call_table) {
    UdpRig r;
    // The endpoint's call table holds two calls (maxCalls).
    r.udp.maxCalls(2);
    r.online();
    // Requests to a node that never answers stay in flight: the fake link
    // keeps the datagrams and nothing replies to them.
    auto noReply = [](Status, JsonVariantConst) {};
    CHECK(r.link()->endpoint().request(ip(200), Op::Get, "/lamp/on", "", noReply));
    CHECK(r.link()->endpoint().request(ip(200), Op::Get, "/lamp/on", "", noReply));
    // The table is full: the next call is refused without taking a slot,
    // and counted.
    CHECK(!r.link()->endpoint().request(ip(200), Op::Get, "/lamp/on", "", noReply));
    // The status object shows the endpoint's counters through the tree: the
    // two in flight, the refusal (callsFull, one here), and the peak (= 2).
    CHECK_EQ(r.value("/sys/udp/status/calls"), "2");
    CHECK_EQ(r.value("/sys/udp/status/callsPeak"), "2");
    // The fill above is two requests plus one refusal, so callsFull is
    // exactly 1: no background request runs in this rig to add another.
    CHECK_EQ(r.value("/sys/udp/status/callsFull"), "1");
}

// The other half of the call table's life: a reply drains it. Two requests
// to the peer stay in flight (calls 2, callsPeak 2); answering one through
// the fake link should drop calls while callsPeak holds at 2.
TEST(udp_status_call_table_drains_on_reply) {
    UdpRig r;
    // The endpoint's call table holds two calls (maxCalls).
    r.udp.maxCalls(2);
    r.online();
    auto noReply = [](Status, JsonVariantConst) {};
    // Two requests to the peer stay in flight until delivered: the fake
    // link keeps the datagrams and nothing answers them yet.
    CHECK(r.link()->endpoint().request(r.other, Op::Get, "/lamp/on", "", noReply));
    CHECK(r.link()->endpoint().request(r.other, Op::Get, "/lamp/on", "", noReply));
    CHECK_EQ(r.value("/sys/udp/status/calls"), "2");
    CHECK_EQ(r.value("/sys/udp/status/callsPeak"), "2");
    // Answer only the first: carry its datagram to the peer, let the peer
    // serve it, and carry the reply back through the fake link. The second
    // request's datagram stays undelivered, so its call stays in flight.
    auto out = r.fake.udpApi.take();
    if (CHECK(!out.empty())) {
        r.peer->packet(r.self, out[0].data.data(), out[0].data.size());
        r.peer->tick();
        auto theirs = std::move(r.peerOut);
        r.peerOut.clear();
        if (CHECK(!theirs.empty())) {
            for (auto& d : theirs) {
                if (reaches(d.first, r.self)) r.link()->packet(r.other, d.second.data(), d.second.size());
            }
            r.pump(20);  // tick both links and step the device
            // One call drained (2 -> 1); the peak is a high-water mark and
            // holds at 2.
            CHECK_EQ(r.value("/sys/udp/status/calls"), "1");
            CHECK_EQ(r.value("/sys/udp/status/callsPeak"), "2");
        }
    }
}

// With UDP off the transport never starts, so there is no link and no
// endpoint to read: the call-table fields read zero rather than a stale
// or missing value.
TEST(udp_status_call_table_is_zero_without_a_link) {
    UdpRig r;
    r.udp.enable(false);
    r.online();
    r.pump(100);
    CHECK_EQ(r.fake.udpApi.begins, 0);  // the transport never started
    CHECK_EQ(r.value("/sys/udp/status/running"), "false");
    CHECK_EQ(r.value("/sys/udp/status/calls"), "0");
    CHECK_EQ(r.value("/sys/udp/status/callsFull"), "0");
    CHECK_EQ(r.value("/sys/udp/status/callsPeak"), "0");
}

// A device with an admin account: no longer open to everyone (DESIGN.md
// section 5.7), so the nodes' level applies.
struct LockedRig : UdpRig {
    tesserkit::Auth auth{dev};
    LockedRig() { auth.defaultAdmin("admin", "secret-pass"); }
};

TEST(udp_open_device_serves_everyone) {
    UdpRig r;
    r.online();
    CHECK_EQ(r.fromPeer(Op::Set, "/sys/udp/mountPeers", "false").status, Status::Ok);
}

TEST(udp_nodes_go_public_when_an_admin_appears) {
    // Auto follows secure mode at run time, both ways.
    UdpRig r;
    tesserkit::Auth auth{r.dev};
    r.online();
    CHECK_EQ(r.fromPeer(Op::Get, "/sys/udp/peerAccess").status, Status::Ok);
    CHECK_EQ(r.set("/sys/auth/users", R"([{"name":"ada","password":"secret-pass","role":"admin"}])").status, Status::Ok);
    CHECK(rig::drainBackground());  // closed once the password is hashed
    r.pump();
    CHECK(r.dev.secure());
    CHECK_EQ(r.fromPeer(Op::Get, "/lamp/on").status, Status::Ok);  // Public still reads what Public may
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Unauthorized);
}

TEST(udp_serves_the_tree_at_the_nodes_level) {
    LockedRig r;
    r.online();
    rig::Reply got = r.fromPeer(Op::Get, "/lamp/on");
    CHECK_EQ(got.status, Status::Ok);
    CHECK_EQ(got.body, "false");
    // Secure mode (an admin account): auto gives the nodes Public, since
    // UDP carries no proof of who sends it.
    CHECK_EQ(r.value("/sys/udp/peerAccess"), "\"auto\"");
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Unauthorized);
    CHECK_EQ(r.set("/sys/udp/peerAccess", "\"user\"").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    CHECK(r.lamp);
    // User: /sys stays the admin's.
    CHECK_EQ(r.fromPeer(Op::Set, "/sys/udp/mountPeers", "false").status, Status::Unauthorized);
    CHECK_EQ(r.set("/sys/udp/peerAccess", "\"admin\"").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fromPeer(Op::Set, "/sys/udp/mountPeers", "false").status, Status::Ok);
    CHECK_EQ(r.set("/sys/udp/peerAccess", "\"public\"").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "false").status, Status::Unauthorized);
}

TEST(udp_send_broadcasts_to_every_node) {
    UdpRig r;
    r.online();
    rig::Reply sent = r.call("/sys/udp/send", R"({"path":"/lamp/play","value":"\"intro\""})");
    CHECK_EQ(sent.status, Status::Ok);
    r.pump();
    CHECK_EQ(r.peerPlays, 1);  // once, though broadcasts go twice
    CHECK_EQ(r.peerLast, "intro");
    CHECK_EQ(r.plays, 0);  // the sender doesn't apply its own
    CHECK(r.call("/sys/udp/send", R"({"path":"/lamp/on","value":"true"})").status == Status::Ok);
    r.pump();
    CHECK(r.peerLamp);
    CHECK(!r.lamp);
}

TEST(udp_send_to_one_node_replies) {
    UdpRig r;
    r.online();
    rig::Reply ok = r.call("/sys/udp/send", R"({"path":"/lamp/on","value":"true","to":"192.168.1.97"})");
    CHECK_EQ(ok.status, Status::Ok);
    CHECK_EQ(ok.body, "true");
    CHECK(r.peerLamp);
    rig::Reply missing = r.call("/sys/udp/send", R"({"path":"/nope","value":"1","to":"192.168.1.97:8484"})");
    CHECK_EQ(missing.status, Status::NotFound);
    CHECK_EQ(at(missing.body, "message") != "<missing>", true);
}

// A peer's refusal of a write is the peer's, at the peer's path: the client
// asks /sys/udp/send to write a scalar to an object node on the peer, and the
// peer's "expected object" comes back. UdpApi::send reports it in the error
// body's own path field (Pending::fail with the peer's path, the card
// udp-send-error-path-field), so the client sees the peer's refusal of the
// write at /lamp, not this action's argument being refused (the bare
// "expected object" of udp-send-action-expected-object came from losing the
// peer's path). A timeout's stand-in path ("/" or none) keeps the action's.
TEST(udp_send_reports_the_peers_refusal) {
    UdpRig r;
    r.online();
    rig::Reply refused = r.call("/sys/udp/send", R"({"path":"/lamp","value":"true","to":"192.168.1.97"})");
    CHECK_EQ(refused.status, Status::InvalidValue);
    CHECK_EQ(at(refused.body, "path"), "\"/lamp\"");
    CHECK_EQ(at(refused.body, "message"), "\"expected object\"");
}

// A unicast send to an address nobody answers times out: the endpoint's
// timeout body carries a stand-in path ("/" when the link gave a reason,
// none on a bare deadline), so UdpApi::send's done lambda keeps the action's
// own path in the forwarded error, not the stand-in. r.call's loop advances
// only ~1 s of fake time, so pump past the endpoint's 3 s timeout by hand.
TEST(udp_send_timeout_keeps_the_actions_path) {
    UdpRig r;
    r.online();
    auto timedOut = std::make_shared<rig::Reply>();
    r.admin.request(Op::Set, "/sys/udp/send",
                    R"({"path":"/lamp/on","value":"true","to":"192.168.1.200"})",
                    [timedOut](Status s, JsonVariantConst b) {
                        timedOut->status = s;
                        serializeJson(b, timedOut->body);
                        timedOut->done = true;
                    });
    for (int i = 0; i < 200 && !timedOut->done; i++) {  // up to 4 s of fake time
        r.admin.process();
        r.pump(20);
    }
    r.admin.process();
    CHECK_EQ(timedOut->done, true);
    CHECK_EQ(timedOut->status, Status::Timeout);
    CHECK_EQ(at(timedOut->body, "path"), "\"/sys/udp/send\"");
}

TEST(udp_send_is_checked) {
    UdpRig r;
    r.online();
    CHECK_EQ(r.call("/sys/udp/send", R"({"path":"lamp/on","value":"true"})").status, Status::InvalidValue);
    CHECK_EQ(r.call("/sys/udp/send", R"({"path":"/lamp/on","value":"tru"})").status, Status::InvalidValue);
    CHECK_EQ(r.call("/sys/udp/send", R"({"path":"/lamp/on","value":"true","to":"lamp.local"})").status,
             Status::InvalidValue);
    CHECK_EQ(r.as(tesser::Access::User, Op::Set, "/sys/udp/send", R"({"path":"/lamp/on","value":"true"})").status,
             Status::Unauthorized);
    CHECK_EQ(r.set("/sys/udp/enabled", "false").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fake.udpApi.ends, 1);
    CHECK_EQ(r.value("/sys/udp/status/running"), "false");
    CHECK_EQ(r.call("/sys/udp/send", R"({"path":"/lamp/on","value":"true"})").status, Status::NotAllowed);
}

// The endpoint refuses a request (its calls are all in flight): /sys/udp/send
// answers Busy "not sent" to the client, and the callback-less form of
// UdpApi::send reports the same refusal.
TEST(udp_send_refused_by_endpoint) {
    UdpRig r;
    r.udp.maxCalls(1);  // one in-flight call at a time, before the first start
    r.online();
    rig::Reply first = r.request(r.admin, Op::Set, "/sys/udp/send",
                                 R"({"path":"/lamp/on","value":"true","to":"192.168.1.200"})");
    CHECK(!first.done);  // accepted; the node never answers, so it stays in flight
    rig::Reply second = r.call("/sys/udp/send", R"({"path":"/lamp/on","value":"true","to":"192.168.1.97"})");
    CHECK_EQ(second.status, Status::Busy);
    JsonDocument doc;
    deserializeJson(doc, second.body);
    CHECK_EQ(doc["message"].as<std::string>(), "not sent");
    tesser::Check c = r.udp.send("/lamp/on", "true", "192.168.1.97");  // the callback-less form
    CHECK_EQ(c.status, Status::Busy);
    CHECK_EQ(std::string(c.message), "not sent");
}

TEST(udp_settings_apply) {
    UdpRig r;
    r.online();
    CHECK_EQ(r.set("/sys/udp/port", "9000").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fake.udpApi.ends, 1);
    CHECK_EQ(r.fake.udpApi.begins, 2);
    CHECK_EQ(r.fake.udpApi.port, 9000);
    CHECK_EQ(r.set("/sys/udp/port", "80").status, Status::InvalidValue);
    CHECK_EQ(r.value("/sys/udp/restartNeeded"), "false");
    CHECK_EQ(r.set("/sys/udp/mountPeers", "false").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/restartNeeded"), "true");
    CHECK_EQ(r.set("/sys/udp/enabled", "false").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.set("/sys/udp/enabled", "true").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, 3);
    CHECK_EQ(r.value("/sys/udp/status/running"), "true");
}

TEST(udp_disabled_stays_off) {
    UdpRig r;
    r.udp.enable(false);
    r.online();
    r.pump(25000);
    CHECK_EQ(r.fake.udpApi.begins, 0);
}

TEST(udp_socket_that_wont_open) {
    UdpRig r;
    r.fake.udpApi.opens = false;
    r.online();
    r.pump(2000);
    CHECK_EQ(r.fake.udpApi.begins, 1);  // not every period
    CHECK_EQ(r.value("/sys/udp/status/running"), "false");
}

TEST(udp_without_its_own_task) {
    UdpRig r;
    r.udp.ownTask(false);
    r.online();
    CHECK(!r.fake.udpApi.ownTask);
    CHECK(r.fake.udpApi.queued != nullptr);
    // A request from the other node: only the device's loop ticks its link.
    auto done = std::make_shared<std::string>();
    r.peer->endpoint().request(r.self, Op::Get, "/lamp/on", "", [done](Status s, JsonVariantConst b) {
        *done = s == Status::Ok ? b.as<bool>() ? "true" : "false" : "error";
    });
    int polls = r.fake.udpApi.polls;
    for (int i = 0; i < 50 && done->empty(); i++) {
        auto mine = std::move(r.fake.udpApi.out);
        r.fake.udpApi.out.clear();
        auto theirs = std::move(r.peerOut);
        r.peerOut.clear();
        for (auto& d : mine) r.peer->packet(r.self, d.data.data(), d.data.size());
        for (auto& d : theirs) r.link()->packet(r.other, d.second.data(), d.second.size());
        r.peer->tick();
        r.step(20);
    }
    CHECK_EQ(*done, "false");
    CHECK(r.fake.udpApi.polls > polls);
}

TEST(udp_interfaces) {
    UdpRig r;
    r.online();
    CHECK_EQ(int(r.fake.udpApi.interfaces), 7);  // all of them by default
    CHECK_EQ(r.value("/sys/udp/interfaces"), "7");
    CHECK_EQ(r.schema("/sys/udp/interfaces").status, Status::Ok);
    CHECK_EQ(at(r.schema("/sys/udp/interfaces").body, "ui/widget"), "\"flags\"");
    int begins = r.fake.udpApi.begins;
    // Ethernet only: the transport starts again, on that interface.
    CHECK_EQ(r.set("/sys/udp/interfaces", "1").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, begins + 1);
    CHECK_EQ(int(r.fake.udpApi.interfaces), 1);
    CHECK_EQ(r.set("/sys/udp/interfaces", "0").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/udp/interfaces", "8").status, Status::InvalidValue);
    // Kept to one interface, a new address on it binds it again: Ethernet,
    // the one the socket is bound to.
    const uint8_t mac[6] = {0xc8, 0xf0, 0x9e, 0xf4, 0xa6, 0x7c};
    r.dev.address(tesserkit::NetIf::Ethernet, 0xC0A8013C);
    r.dev.address(0xC0A8013C, mac);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, begins + 2);
    r.pump(500);
    CHECK_EQ(r.fake.udpApi.begins, begins + 2);  // once

    UdpRig f;
    f.udp.interfaces(tesserkit::UdpApi::kEthernet | tesserkit::UdpApi::kAp);  // factory default
    f.online();
    CHECK_EQ(int(f.fake.udpApi.interfaces), 5);
}

// /sys/udp/status/restarts counts the transport restarts (udp_api.cpp's
// tick(): an interfaces change or the bound interface's address change ends
// and begins the transport again, as does a port change).
// The scenario, as in udp_interfaces and the single-interface test below:
// online, restarts is 0; interfaces 7→1 rebinds (1); the bound Ethernet's
// address change rebinds (2), once; interfaces →2 (Wi-Fi) rebinds (3); then
// Ethernet is another interface's: its address changes rebind nothing (3);
// the bound Wi-Fi's own address change rebinds (4).
TEST(udp_restarts_counted) {
    UdpRig r;
    r.online();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "0");
    // An interfaces change rebinds the transport: counted.
    CHECK_EQ(r.set("/sys/udp/interfaces", "1").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "1");
    // The bound interface's (now Ethernet's) address change rebinds: counted,
    // and only once for it.
    const uint8_t mac[6] = {0xc8, 0xf0, 0x9e, 0xf4, 0xa6, 0x7c};
    r.dev.address(tesserkit::NetIf::Ethernet, 0xC0A8013C);
    r.dev.address(0xC0A8013C, mac);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "2");
    r.pump(500);
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "2");
    // Kept to Wi-Fi: Ethernet is another interface's now.
    CHECK_EQ(r.set("/sys/udp/interfaces", "2").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "3");
    // Another interface's address changes rebind nothing: not counted.
    r.dev.address(tesserkit::NetIf::Ethernet, 0xA9FE0102);
    r.dev.address(0xA9FE0102, mac);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "3");
    r.dev.address(tesserkit::NetIf::Ethernet, 0xA9FE0103);
    r.dev.address(0xA9FE0103, mac);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "3");
    // The bound interface's own address change rebinds: counted.
    r.dev.address(tesserkit::NetIf::Station, 0xC0A80164);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "4");
}

// A port change restarts the transport the same way (tick() ends and begins
// it when the port generation changes while running), so it counts too:
// online, restarts 0; port →8485 rebinds (1, the fake binds that port);
// port →8486 rebinds (2).
TEST(udp_port_change_counts_a_restart) {
    UdpRig r;
    r.online();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "0");
    CHECK_EQ(r.set("/sys/udp/port", "8485").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "1");
    CHECK_EQ(int(r.fake.udpApi.port), 8485);  // the transport really bound the new port
    CHECK_EQ(r.set("/sys/udp/port", "8486").status, Status::Ok);
    r.pump();
    CHECK_EQ(r.value("/sys/udp/status/restarts"), "2");
}

// A single-interface UDP rebinds when the address of the interface it is
// bound to changes, and not on another interface's: with the interfaces kept
// to Wi-Fi and Ethernet's link-local renumbering (AutoIP, a DHCP lease,
// unplug/replug), the Wi-Fi socket is untouched, so the transport must not
// restart (goodbye + re-advertise; peers offline/online for up to ~15 s).
TEST(udp_single_interface_rebinds_on_its_own_address) {
    UdpRig r;
    r.online();
    // Kept to Wi-Fi: the transport binds that interface at begin().
    CHECK_EQ(r.set("/sys/udp/interfaces", "2").status, Status::Ok);
    r.pump();
    const int begins = r.fake.udpApi.begins;
    // Ethernet's cable comes up at its link-local address, which becomes the
    // preferred one (Ethernet's while its cable is up, as Network sets it):
    // the Wi-Fi socket is bound and its address is unchanged, so UDP carries
    // on.
    const uint8_t mac[6] = {0x04, 0xb2, 0x47, 0x84, 0x92, 0x68};
    r.dev.address(tesserkit::NetIf::Ethernet, 0xA9FE0102);
    r.dev.address(0xA9FE0102, mac);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, begins);
    // Ethernet renumbers (AutoIP, a lease, unplug/replug): still no restart.
    r.dev.address(tesserkit::NetIf::Ethernet, 0xA9FE0103);
    r.dev.address(0xA9FE0103, mac);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, begins);
    // The bound interface's own address changes: it binds again.
    r.dev.address(tesserkit::NetIf::Station, 0xC0A80164);
    r.pump();
    CHECK_EQ(r.fake.udpApi.begins, begins + 1);
    r.pump(500);
    CHECK_EQ(r.fake.udpApi.begins, begins + 1);  // once
}

// The fluent setters port(), peerAccess() and mountPeers() configure UdpApi
// before it starts: set on the service before online(), the transport binds
// the configured port (not the default 8484) and the tree reports the
// peerAccess level and the mountPeers switch, each moved off its default.
TEST(udp_fluent_setters_configure_the_service) {
    UdpRig r;
    r.udp.port(9000).peerAccess(tesser::Access::User).mountPeers(false);
    r.online();
    // The transport started on the configured port, not the default 8484.
    CHECK_EQ(r.fake.udpApi.port, 9000);
    // The tree reports the fluent peerAccess level and mountPeers switch, each
    // moved off its default (auto, true).
    CHECK_EQ(r.value("/sys/udp/peerAccess"), "\"user\"");
    CHECK_EQ(r.value("/sys/udp/mountPeers"), "false");
}

}  // namespace udp_cases
