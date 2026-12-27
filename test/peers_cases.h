// Peers (docs/DESIGN.md section 5.19): a device reached over UDP and NowTP,
// the second node of udp_cases with an endpoint of each kind.
#pragma once

#include <memory>

#include "alloc_cap.h"
#include "rig.h"
#include "udp_cases.h"

namespace peers_cases {

using rig::at;
using rig::Op;
using rig::Status;
using tesser::PeerAddress;

const uint8_t kPeerMac[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, 0x7c};
const uint8_t kSelfMac[6] = {0xc8, 0xf0, 0x9e, 0xf4, 0xa6, 0x7c};

struct PeersRig : udp_cases::UdpRig {
    tesserkit::NowTp nowtp{dev};
    tesserkit::Peers peers{dev};
    // The other node's NowTP side: its endpoint, the messages it sends.
    std::unique_ptr<tesser::DatagramEndpoint> peerNow;
    std::vector<std::pair<PeerAddress, std::string>> peerNowOut;
    bool udpUp = true, nowUp = true;  // the links carry datagrams
    fake::Chaos::Line<fake::NowTp::Message> nowMine;
    fake::Chaos::Line<std::pair<PeerAddress, std::string>> nowTheirs;
    std::vector<std::string> lost;    // onDeviceLost()

    PeersRig() {
        peerNow.reset(new tesser::DatagramEndpoint(
            &peerApi, tesser::TransportKind::NowTP,
            [this](const PeerAddress& to, const std::string& m, tesser::Delivery) {
                peerNowOut.push_back({to, m});
                return true;
            },
            [this] { return static_cast<uint32_t>(fake.core.now); }, tesser::DatagramEndpoint::Options()));
        peers.onDeviceLost([this](const PeerAddress& d, tesser::PeerLoss why) {
            lost.push_back(std::string(1, char(d.bytes[5])) + tesser::toString(why));
        });
    }
    static PeerAddress mac(const uint8_t* m) { return PeerAddress::fromBytes(m, 6); }
    tesser::DatagramEndpoint* now() { return fake.nowtp.ep.get(); }
    // NowTP's discovery: the peer is announced, as NowTpTransport does.
    void discoverOverNowTp() {
        now()->peerSeen(mac(kPeerMac), "lamp-f37c", 0x1234, mac(kPeerMac));
        pumpAll();
    }
    // Both links, both nodes, until quiet.
    void pumpAll(uint32_t ms = 100) {
        for (uint32_t t = 0; t < ms || !peerNowOut.empty() || !fake.nowtp.sent.empty(); t += 20) {
            if (t > 20000) break;
            auto mine = fake.chaos.carry(nowMine, std::move(fake.nowtp.sent));
            fake.nowtp.sent.clear();
            auto theirs = fake.chaos.carry(nowTheirs, std::move(peerNowOut));
            peerNowOut.clear();
            if (nowUp) {
                for (auto& m : mine) peerNow->receive(mac(kSelfMac), m.text.data(), m.text.size(), true);
                for (auto& m : theirs) now()->receive(mac(kPeerMac), m.second.data(), m.second.size(), true);
            }
            peerNow->process();
            if (now()) now()->process();
            admin.process();
            if (udpUp) {
                pump(20);
            } else {  // the datagrams are lost
                fake.udpApi.out.clear();
                peerOut.clear();
                peer->tick();
                if (link()) link()->tick();
                step(20);
            }
        }
    }
    // A read through the admin client, forwarded to the node; the reply
    // comes while the links are pumped.
    std::shared_ptr<rig::Reply> fetch(const char* path) {
        auto out = std::make_shared<rig::Reply>();
        admin.request(Op::Get, path, "", [out](Status s, JsonVariantConst b) {
            out->status = s;
            serializeJson(b, out->body);
            out->done = true;
        });
        return out;
    }
    void start() {
        online();
        run(1000);
        CHECK(now() != nullptr);
    }
    void run(uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 500) pumpAll(500);
    }
    std::string status(const char* key) {
        return at(get("/sys/peers/status").body, (std::string("0/") + key).c_str());
    }
};

// The events of one path, all of them so far.
struct Heard {
    rig::Events ev;
    std::vector<std::string> all;
    Heard(rig::Rig& r, const char* path) : ev(r, path) {}
    bool has(const std::string& body) {
        for (std::string& b : ev.take()) all.push_back(b);
        for (const std::string& b : all) {
            if (b == body) return true;
        }
        return false;
    }
};

TEST(peers_one_node_two_routes_in_order) {
    PeersRig r;
    r.peers.order("nowtp, udp");
    r.start();
    r.discoverOverNowTp();
    r.run(1500);
    // One node for the device, whichever transport announced it first.
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c-75f37c") == nullptr);
    CHECK_EQ(r.status("id"), "\"10521c75f37c\"");
    CHECK_EQ(r.status("name"), "\"lamp-f37c\"");
    CHECK_EQ(r.status("online"), "true");
    CHECK_EQ(r.status("route"), "\"nowtp\"");
    CHECK_EQ(r.status("routes"), "\"nowtp, udp\"");
    CHECK(r.status("heard") != "-1");
    // Requests go the preferred way, and time their round trip.
    auto g = r.fetch("/peers/lamp-f37c/lamp/on");
    r.pumpAll(200);
    CHECK(g->done);
    CHECK_EQ(g->status, Status::Ok);
    CHECK_EQ(g->body, "false");
    r.run(1000);
    CHECK_EQ(r.status("route"), "\"nowtp\"");
    CHECK(r.status("rtt") != "0");

    // The default order at run time, then one device's own.
    CHECK_EQ(r.set("/sys/peers/order", "\"udp, nowtp\"").status, Status::Ok);
    r.run(1000);
    CHECK_EQ(r.status("route"), "\"udp\"");
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10:52:1C:75:F3:7C\", \"order\": \"nowtp\"}]").status, Status::Ok);
    r.run(1000);
    CHECK_EQ(r.status("route"), "\"nowtp\"");
    CHECK_EQ(r.status("routes"), "\"nowtp, udp\"");
}

// Two declared nodes map to the same /peers/<name>: a node discovered as
// "lamp-f37c" holds that name, and two entries of /sys/peers/nodes declare it
// for devices sharing the last three bytes of their MAC (aa:bb:cc:dd:ee:ff and
// 11:22:33:dd:ee:ff, tail "ddeeff"). The first entry falls back to
// "lamp-f37c-ddeeff" (Peers::declare()); the second entry's fallback is taken too,
// so Peers warns "tesserkit: /peers/lamp-f37c-ddeeff is taken" and skips it
// (Peers::declare()): that device must end up with no node.
TEST(peers_a_taken_name_is_skipped) {
    PeersRig r;
    r.peers.order("nowtp, udp");
    r.start();
    r.discoverOverNowTp();
    r.run(1500);
    // One node for the device, whichever transport announced it first.
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c-75f37c") == nullptr);
    // The two entries declare the discovered node's name for devices that
    // share the last three bytes of their MAC.
    const uint8_t first[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    const uint8_t second[6] = {0x11, 0x22, 0x33, 0xdd, 0xee, 0xff};
    CHECK_EQ(r.set("/sys/peers/nodes",
                   "[{\"id\": \"aa:bb:cc:dd:ee:ff\", \"name\": \"lamp-f37c\", \"address\": \"10.0.0.1:8484\"},"
                   " {\"id\": \"11:22:33:dd:ee:ff\", \"name\": \"lamp-f37c\", \"address\": \"10.0.0.2:8484\"}]")
                 .status,
             Status::Ok);
    r.run(1500);
    // The first entry's name was taken: it mounted under the name the MAC end
    // was added to (Peers::declare()).
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c-ddeeff") != nullptr);
    CHECK(tesser::RemoteNode::byDevice(r.peers.nodes(), PeersRig::mac(first)) != nullptr);
    // The second's fallback name was taken too: skipped with the warning
    // (Peers::declare()), so its device has no node.
    CHECK(tesser::RemoteNode::byDevice(r.peers.nodes(), PeersRig::mac(second)) == nullptr);
}

TEST(peers_settings_are_checked) {
    PeersRig r;
    r.start();
    CHECK_EQ(r.set("/sys/peers/order", "\"udp, ble\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/order", "\"udp,udp\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/order", "\"\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/peers/order", "\"udp/ethernet, nowtp, udp/wifi\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/peers/order", "\"udp/ethernet, udp\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/peers/order", "\"nowtp/ethernet\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/order", "\"udp/cable\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/order", "\"udp/wifi, udp/wifi\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/order", "\"nowtp\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f3\"}]").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\", \"address\": \"lamp\"}]").status,
             Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\", \"order\": \"serial\"}]").status,
             Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\", \"address\": \"192.168.1.97:8484\"}]").status,
             Status::Ok);
}

TEST(peers_failover_and_toasts) {
    PeersRig r;
    r.peers.order("udp, nowtp");
    r.start();
    r.discoverOverNowTp();
    r.run(1000);
    CHECK_EQ(r.status("route"), "\"udp\"");
    Heard reached(r, "/sys/peers/reached"), lost(r, "/sys/peers/lost");
    // UDP goes silent: the next request fails over to NowTP.
    r.udpUp = false;
    auto g = r.fetch("/peers/lamp-f37c/lamp/on");
    r.run(5000);
    CHECK(g->done);  // timed out: not sent again, it may have been applied
    CHECK_EQ(r.status("online"), "true");
    CHECK_EQ(r.status("route"), "\"nowtp\"");
    CHECK_EQ(r.status("routes"), "\"udp (offline), nowtp\"");
    CHECK(reached.has("\"lamp-f37c over nowtp\""));
    CHECK(r.lost.empty());  // still reachable: not gone
    // NowTP loses it too: offline, a toast, and the device is gone.
    r.nowUp = false;
    r.now()->forgetPeer(PeersRig::mac(kPeerMac));
    r.run(1500);
    CHECK_EQ(r.status("online"), "false");
    CHECK(lost.has("\"lamp-f37c\""));
    // Back over UDP: reached again, the preferred way.
    r.udpUp = true;
    r.run(6000);
    CHECK_EQ(r.status("online"), "true");
    CHECK_EQ(r.status("route"), "\"udp\"");
    CHECK(reached.has("\"lamp-f37c over udp\""));
}

TEST(peers_device_lost_from_every_transport) {
    PeersRig r;
    r.start();
    r.discoverOverNowTp();
    // The other node writes here over both transports, so both know it.
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    auto done = std::make_shared<bool>(false);
    r.peerNow->request(PeersRig::mac(kSelfMac), Op::Set, "/lamp/on", "false",
                       [done](Status, JsonVariantConst) { *done = true; });
    r.pumpAll();
    CHECK(*done);
    // Gone from UDP only (a goodbye): still there over NowTP.
    r.peer->stop();
    r.pumpAll(500);
    CHECK(r.lost.empty());
    // Gone from NowTP too.
    r.now()->forgetPeer(PeersRig::mac(kPeerMac));
    r.pumpAll(500);
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "lost");
}

// A grace period: a device lost from every transport and back within it was
// never lost (a radio drop); one that stays away is told when it runs out,
// and a restart at once.
TEST(peers_grace_before_a_device_is_lost) {
    PeersRig r;
    r.peers.grace(2000);
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.get("/sys/peers/grace").body, "2000");
    r.peer->stop();  // gone from UDP (a goodbye), still there over NowTP
    r.pumpAll(500);
    // Lost over NowTP too, and heard again a second later.
    r.now()->forgetPeer(PeersRig::mac(kPeerMac));
    r.pumpAll(1000);
    CHECK(r.lost.empty());
    r.discoverOverNowTp();
    r.pumpAll(2000);
    CHECK(r.lost.empty());
    // Lost again, for good: told once the grace has run out, with the reason.
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Failed);
    r.pumpAll(1500);
    CHECK(r.lost.empty());
    r.pumpAll(1000);
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "failed");
}

// The probe of a route that lost its node: Peers sets it for every node
// (TesserAPI's RemoteHooks::setProbe()), at once when it changes.
TEST(peers_probe_for_every_node) {
    PeersRig r;
    r.peers.probe(800);
    r.start();
    r.discoverOverNowTp();
    tesser::RemoteNode* n = tesser::RemoteNode::byDevice(r.peers.nodes(), PeersRig::mac(kPeerMac));
    CHECK(n != nullptr);
    if (!n) return;
    r.pumpAll(100);
    CHECK_EQ(n->probeMs(), 800u);
    CHECK_EQ(r.set("/sys/peers/probe", "300").status, Status::Ok);
    r.pumpAll(100);
    CHECK_EQ(n->probeMs(), 300u);
}

TEST(peers_grace_does_not_wait_for_a_restart) {
    PeersRig r;
    r.peers.grace(5000);
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    r.peer->start(0x9100);
    r.peer->advertise();
    r.pumpAll(500);
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "restarted");
    CHECK(r.set("/sys/peers/grace", "60001").status != Status::Ok);
}

// A restart right after another loss is told (DESIGN §5.19: a restart counts
// even when the device is back at once; a restarted loss is told at once and
// ends a grace wait). The device is lost over both transports (Silent, queued
// by the grace), then restarts within it with a new boot nonce: onDeviceLost()
// hears "restarted" at once, and the queued "silent" never fires.
// TODO: TesserAPI's DatagramEndpoint::dropPeer (datagram_peers.cpp) raises
// onPeerLost_ only when the peer was online at the drop, so a Restarted right
// after a Silent is swallowed there; the fix goes in that layer.
TEST(peers_restart_after_a_loss_is_told) {
    PeersRig r;
    r.peers.grace(5000);
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    // Lost over both transports (Silent): the grace queues it, not told yet.
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Silent);
    r.pumpAll(500);
    CHECK(r.lost.empty());  // waiting out the grace
    // It restarts within the grace: a new boot nonce over UDP, back at once.
    r.peer->start(0x9100);
    r.peer->advertise();
    r.pumpAll(500);
    // Told at once with the restart, which ends the wait (DESIGN §5.19).
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "restarted");
    // The queued silent never fires once the grace has run out.
    r.pumpAll(6000);
    CHECK_EQ(r.lost.size(), 1u);
}

// The same restart after a loss with no grace (DESIGN §5.19): the silent loss
// is told at once, and the restart within it is told too, so onDeviceLost()
// hears "silent" then "restarted" - the restart is not swallowed just because
// the device is back at once.
TEST(peers_restart_after_a_loss_without_grace_is_told) {
    PeersRig r;  // no grace(): it stays 0, losses are told at once
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    // Lost over both transports (Silent), one route at a time so the device is
    // told once: NowTP first (UDP still reaches it, so not told), then UDP,
    // the last route - told at once, no grace to wait out.
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Silent);
    r.pumpAll(500);
    CHECK(r.lost.empty());  // still reachable over UDP
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.pumpAll(500);
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "silent");
    // It restarts: a new boot nonce over UDP, back at once.
    r.peer->start(0x9100);
    r.peer->advertise();
    r.pumpAll(500);
    // The restart is told too, though the device is back at once (DESIGN §5.19).
    CHECK_EQ(r.lost.size(), 2u);
    if (r.lost.size() == 2) CHECK_EQ(r.lost[1], std::string(1, char(0x7c)) + "restarted");
}

// A same-tick loss on two endpoints, told once (Leo, 2026-12-19: dedup).
// The device is lost over UDP and NowTP in one tick, before the next pump:
// onDeviceLost() hears "|silent" once, not twice — the losses of one
// event-processing pass dedup by device, the first reason standing, as the
// grace path does (DESIGN §5.19; TesserAPI's §14.4 let it be reported twice).
// A restart is still told every time, so the pair ends "|silent" then
// "|restarted"; a loss and a restart in one pass are both told.
// Replaces the case pinned before the decision, ..._is_told_twice.
TEST(peers_loss_on_both_endpoints_in_one_tick_is_told_once) {
    PeersRig r;  // no grace(): it stays 0, losses are told at once
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    // Lost over both transports in the same tick: UDP goes silent and NowTP
    // forgets it before the next pump.
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Silent);
    r.pumpAll(500);
    // Told once, not twice: the two losses of one pass dedup by device, the
    // first reason standing.
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "silent");
    // It restarts: a new boot nonce over UDP, back at once. The restart is
    // told too, every time though the device is back at once (DESIGN §5.19),
    // on top of the one silent.
    r.peer->start(0x9100);
    r.peer->advertise();
    r.pumpAll(500);
    CHECK_EQ(r.lost.size(), 2u);
    if (r.lost.size() == 2) CHECK_EQ(r.lost[1], std::string(1, char(0x7c)) + "restarted");
}

// The same-tick loss on two endpoints with different reasons (DESIGN §5.19):
// UDP goes silent and NowTP loses the device before the next pump, so both
// endpoints queue a loss for the device with different reasons and one
// pumpAll() drains them. onDeviceLost() should hear the device once, the
// first reason standing — as the same-reason case above, but through rig
// traffic alone, without posting DeviceLost events.
TEST(peers_loss_on_both_endpoints_different_reasons_is_told_once) {
    PeersRig r;  // no grace(): it stays 0, losses are told at once
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    // Lost over both transports in the same tick, with different reasons:
    // UDP goes silent and NowTP forgets it before the next pump.
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Lost);
    r.pumpAll(500);
    // Told once, not twice: the two losses of one pass dedup by device, the
    // first reason standing.
    CHECK_EQ(r.lost.size(), 1u);
    // The NowTP drain runs first in pumpAll(), so its reason stands.
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "lost");
}

// The dedup is by device, not by reason (DESIGN §5.19): the losses of one
// event-processing pass dedup on the device, the first reason standing, as
// the grace path does. Two losses of the device in one pass with another
// reason between them are told once, the first loss's reason.
TEST(peers_same_tick_two_reasons_told_once) {
    PeersRig r;  // no grace(): it stays 0, losses are told at once
    r.start();
    r.discoverOverNowTp();
    // The device is gone over both transports, now offline, so its losses
    // aren't failed over (the case above tells them once).
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Silent);
    r.pumpAll(500);
    r.lost.clear();
    // Two losses of the device in one event-processing pass, another reason
    // between them — a goodbye and a silent — posted to the device's queue
    // (the platform's dispatch path) and drained in one loop().
    tesserkit::Event e;
    e.type = tesserkit::Event::Type::DeviceLost;
    e.text.assign(reinterpret_cast<const char*>(kPeerMac), sizeof(kPeerMac));
    e.value = static_cast<int32_t>(tesser::PeerLoss::Goodbye);
    r.dev.post(e);
    e.value = static_cast<int32_t>(tesser::PeerLoss::Silent);
    r.dev.post(e);
    r.step(20);
    // Told once, the first reason standing: the silent doesn't queue a
    // second tell for the device.
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "goodbye");
}

// A loss and a restart in one event-processing pass are both told (DESIGN
// §5.19): the dedup keys on the device for the losses, and a restart is told
// every time though the device is back at once — it never enters the set.
TEST(peers_loss_and_restart_in_one_pass_are_both_told) {
    PeersRig r;  // no grace(): it stays 0, losses are told at once
    r.start();
    r.discoverOverNowTp();
    // The device is gone over both transports, now offline (the cases above).
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Silent);
    r.pumpAll(500);
    r.lost.clear();
    // Its loss and its restart in one pass: the loss, then the restart's new
    // boot nonce, posted to the device's queue and drained in one loop().
    tesserkit::Event e;
    e.type = tesserkit::Event::Type::DeviceLost;
    e.text.assign(reinterpret_cast<const char*>(kPeerMac), sizeof(kPeerMac));
    e.value = static_cast<int32_t>(tesser::PeerLoss::Silent);
    r.dev.post(e);
    e.value = static_cast<int32_t>(tesser::PeerLoss::Restarted);
    r.dev.post(e);
    r.step(20);
    // Both told: the loss, then the restart on top of it — the dedup doesn't
    // swallow the restart though the device is back at once.
    CHECK_EQ(r.lost.size(), 2u);
    if (r.lost.size() == 2) {
        CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "silent");
        CHECK_EQ(r.lost[1], std::string(1, char(0x7c)) + "restarted");
    }
}

// Losses while a device waits out its grace: a second loss — another
// transport reporting the same device in the same tick window — doesn't
// queue it twice (the first loss's reason stands). A final event ends the
// wait at once: a refused pairing key is final, the device is told it is
// gone, and the queued loss never fires after the grace has run out.
TEST(peers_grace_dedups_and_a_refused_key_ends_the_wait) {
    PeersRig r;
    r.peers.grace(5000);
    r.start();
    r.discoverOverNowTp();
    // The other node writes here over both transports, so both know it.
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    auto done = std::make_shared<bool>(false);
    r.peerNow->request(PeersRig::mac(kSelfMac), Op::Set, "/lamp/on", "false",
                       [done](Status, JsonVariantConst) { *done = true; });
    r.pumpAll();
    CHECK(*done);
    // Both lose it before the next pump: UDP goes silent, NowTP forgets it.
    // The device is queued once — the second loss finds it already waiting.
    r.link()->endpoint().forgetPeer(r.other, tesser::PeerLoss::Silent);
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::Lost);
    r.pumpAll(500);
    CHECK(r.lost.empty());  // waiting out the grace, not told yet
    // NowTP can't authenticate it either: a final event, told at once, and
    // it takes the queued loss with it.
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::AuthFailed);
    r.pumpAll(500);
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "auth_failed");
    // The grace ran out with nothing left queued: no second telling.
    r.pumpAll(6000);
    CHECK_EQ(r.lost.size(), 1u);
}

// NowTP can't authenticate the node (another pairing key): a toast that says
// so, though UDP still reaches it, and the device isn't counted as gone.
TEST(peers_wrong_pairing_key_is_told) {
    PeersRig r;
    r.start();
    r.discoverOverNowTp();
    r.run(1000);
    Heard lost(r, "/sys/peers/lost");
    r.now()->forgetPeer(PeersRig::mac(kPeerMac), tesser::PeerLoss::AuthFailed);
    r.run(500);
    CHECK(lost.has("\"lamp-f37c: wrong pairing key\""));
    CHECK_EQ(r.status("online"), "true");  // over UDP
    CHECK(r.lost.empty());
}

// A short heap skips rebuilding the status rather than aborting in the
// device's task (DEVKIT-V3 as a gateway, 2026-10-15): the last one stands,
// and the next period catches up once there is room.
TEST(peers_status_waits_for_memory) {
    PeersRig r;
    r.peers.order("udp, nowtp");
    r.start();
    r.discoverOverNowTp();
    r.run(1000);
    // UDP goes silent: a request times out, NowTP carries on.
    r.udpUp = false;
    auto g = r.fetch("/peers/lamp-f37c/lamp/on");
    r.run(5000);
    CHECK_EQ(r.status("route"), "\"nowtp\"");
    {
        rig::BudgetLimit low(64);
        r.nowUp = false;
        r.now()->forgetPeer(PeersRig::mac(kPeerMac));  // offline on every route
        r.run(3000);
        CHECK_EQ(r.status("online"), "true");  // not rebuilt
    }
    r.run(1500);
    CHECK_EQ(r.status("online"), "false");
}

// The status is updated in place each second; "heard" and "rtt" move most
// seconds and notify the list (whole, to every subscriber) only when they
// move far: past 5 s, 30 s, 2 min, 10 min since heard, and half the round
// trip shown.
TEST(peers_status_notifies_on_change_not_every_second) {
    PeersRig r;
    r.peers.order("nowtp, udp");
    r.start();
    r.discoverOverNowTp();
    r.run(1500);
    const tesser::Node* list = tesserkit::findNode(r.dev.api(), "/sys/peers/status");
    CHECK(list != nullptr);
    if (!list) return;
    // Heard as usual: nothing to tell.
    uint32_t gen = list->generation();
    r.run(3000);
    CHECK_EQ(list->generation(), gen);
    // Silent: "heard" counts up, read as it is, and notifies past 5 s only.
    r.udpUp = r.nowUp = false;
    int changes = 0;
    int32_t lastHeard = 0;
    for (int i = 0; i < 8; i++) {
        r.run(1000);
        if (list->generation() != gen) changes++;
        gen = list->generation();
        lastHeard = atoi(r.status("heard").c_str());
    }
    CHECK(lastHeard >= 7);
    CHECK_EQ(r.status("online"), "true");  // no request failed: still thought online
    CHECK_EQ(changes, 1);
}

// Each device's Peers hooks its own Api: a second one started (and gone)
// in the same process doesn't take the first's node events.
TEST(peers_hooks_are_per_device) {
    PeersRig r;
    r.peers.order("udp, nowtp");
    r.start();
    r.discoverOverNowTp();
    r.run(1000);
    {
        PeersRig other;
        other.start();
        other.run(200);
    }
    Heard lost(r, "/sys/peers/lost");
    r.udpUp = false;
    auto g = r.fetch("/peers/lamp-f37c/lamp/on");
    r.run(5000);
    r.nowUp = false;
    r.now()->forgetPeer(PeersRig::mac(kPeerMac));
    r.run(1500);
    CHECK_EQ(r.status("online"), "false");
    CHECK(lost.has("\"lamp-f37c\""));
}

TEST(peers_device_restarted_counts_as_lost) {
    PeersRig r;
    r.start();
    r.discoverOverNowTp();
    CHECK_EQ(r.fromPeer(Op::Set, "/lamp/on", "true").status, Status::Ok);
    // It restarts: a new session over UDP, while NowTP still has it.
    r.peer->start(0x9100);
    r.peer->advertise();
    r.pumpAll(500);
    CHECK_EQ(r.lost.size(), 1u);
    if (!r.lost.empty()) CHECK_EQ(r.lost[0], std::string(1, char(0x7c)) + "restarted");
}

TEST(peers_declared_by_address) {
    PeersRig r;
    r.start();
    CHECK_EQ(r.set("/sys/peers/nodes",
                   "[{\"id\": \"aabbccddeeff\", \"name\": \"far\", \"address\": \"10.0.2.7\"},"
                   " {\"id\": \"aabbccdd0011\", \"address\": \"10.0.2.8:9000\"}]")
                 .status,
             Status::Ok);
    r.run(1000);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/far") != nullptr);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/node-dd0011") != nullptr);
    rig::Reply s = r.schema("/peers");
    CHECK_EQ(at(s.body, "children/far/id"), "\"aabbccddeeff\"");
    rig::Reply st = r.get("/sys/peers/status");
    CHECK(st.body.find("\"aabbccddeeff\"") != std::string::npos);
    // A device already found gets a UDP route rather than a second node.
    r.discoverOverNowTp();
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\", \"address\": \"192.168.1.97\"}]").status,
             Status::Ok);
    r.run(1000);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/node-75f37c") == nullptr);
}

TEST(peers_group_mounts_only_its_nodes) {
    PeersRig r;
    r.start();
    r.discoverOverNowTp();
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);  // no group: every node
    CHECK_EQ(r.set("/sys/peers/group", "\"bad name!\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/peers/group", "\"ballet\"").status, Status::Ok);
    r.run(1000);
    // Both endpoints, mDNS: the node advertises no group, so it goes.
    CHECK_EQ(r.link()->endpoint().group(), "ballet");
    CHECK_EQ(r.now()->group(), "ballet");
    CHECK_EQ(r.fake.mdns.groups, "ballet");
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") == nullptr);
    // It joins the group: mounted again, without a restart.
    CHECK(r.peer->endpoint().setGroup("fluante,ballet"));
    r.run(2000);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);
    // Another group, but declared in Settings per node: kept.
    CHECK(r.peer->endpoint().setGroup("other"));
    r.run(2000);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") == nullptr);
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\"}]").status, Status::Ok);
    r.run(2000);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);
    // Every node again.
    CHECK_EQ(r.set("/sys/peers/nodes", "[]").status, Status::Ok);
    CHECK_EQ(r.set("/sys/peers/group", "\"\"").status, Status::Ok);
    r.run(2000);
    CHECK_EQ(r.link()->endpoint().group(), "");
    CHECK_EQ(r.fake.mdns.groups, "");
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") != nullptr);
}

TEST(peers_group_factory_default) {
    PeersRig r;
    r.peers.group("ballet");
    r.start();
    CHECK_EQ(r.value("/sys/peers/group"), "\"ballet\"");
    CHECK_EQ(r.link()->endpoint().group(), "ballet");
    CHECK_EQ(r.now()->group(), "ballet");
    r.discoverOverNowTp();  // advertises no group
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/lamp-f37c") == nullptr);
}

TEST(peers_max_calls_reach_the_endpoints) {
    PeersRig r;
    r.udp.maxCalls(24);
    r.nowtp.maxCalls(12);
    r.start();
    CHECK_EQ(r.fake.udpApi.maxCalls, 24u);
    CHECK_EQ(r.fake.nowtp.config.maxCalls, 12u);
}

// The other node with accounts: a login like Auth's, tokens it can revoke,
// and a node only an admin may write.
struct AccountsRig : PeersRig {
    int token = 1;  // the valid one is "tok-<token>"
    int logins = 0, wrongLogins = 0;
    bool secret = false;
    bool noAccounts = false;  // the node has no accounts: logins answer NotFound
    bool busy = false;        // the node's login fails otherwise: Internal, with a message
    bool holds = false;       // its replies wait in `held` (the password's hash takes a while)
    std::vector<tesser::Pending> held;

    AccountsRig() {
        peerApi.object("secret").value("on", secret).writeAccess(tesser::Access::Admin);
        auto& a = peerApi.object("sys").object("auth");
        a.action("login", [this](const tesserkit::Credentials& c, tesser::Call& call) {
            logins++;
            if (holds) return held.push_back(call.defer());
            if (noAccounts) return call.fail(Status::NotFound, "the node has no accounts");
            if (busy) return call.fail(Status::Internal, "node is busy");
            if (c.name != "show" || c.password != "pw") {
                wrongLogins++;
                return call.fail(Status::Unauthorized, "wrong name or password");
            }
            std::string t = "tok-" + std::to_string(token);
            call.replyWith([&t](tesser::JsonWriter& w) {
                w.beginObject();
                w.key("token");
                w.string(t);
                w.key("access");
                w.string("admin");
                w.endObject();
            });
        });
        peerApi.authenticate([this](std::string_view t) {
            return t == "tok-" + std::to_string(token) ? tesser::Access::Admin : tesser::Access::Public;
        });
    }
    Status writeSecret() {
        auto out = std::make_shared<rig::Reply>();
        admin.request(Op::Set, "/peers/lamp-f37c/secret/on", "true", [out](Status st, JsonVariantConst) {
            out->status = st;
            out->done = true;
        });
        pumpAll(300);
        return out->done ? out->status : Status::Timeout;
    }
};

TEST(peers_sign_in_with_an_account) {
    AccountsRig r;
    r.start();
    r.run(1000);
    CHECK_EQ(r.writeSecret(), Status::Unauthorized);  // peerAccess only
    CHECK_EQ(r.status("signIn"), "\"\"");
    CHECK_EQ(r.set("/sys/peers/account", "{\"name\": \"show\", \"password\": \"pw\"}").status, Status::Ok);
    CHECK_EQ(r.value("/sys/peers/account/password"), "null");  // a secret
    r.run(1000);
    CHECK_EQ(r.logins, 1);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
    CHECK_EQ(r.writeSecret(), Status::Ok);
    r.run(1000);
    CHECK_EQ(r.status("access"), "\"admin\"");
    CHECK(r.secret);

    // The node revokes the token: refused, signed in again (not at once:
    // the token was given less than 30 s ago).
    r.token = 2;
    r.peer->endpoint().forgetPeer(r.self);  // it forgets this device's token too
    CHECK_EQ(r.writeSecret(), Status::Unauthorized);
    r.run(2000);
    CHECK_EQ(r.status("signIn"), "\"token refused\"");
    r.run(30000);
    CHECK_EQ(r.logins, 2);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
    CHECK_EQ(r.writeSecret(), Status::Ok);
}

// A backup must not clone the fleet's passwords: neither the account's
// password nor a declared device's password belongs in persistedState(),
// even though both records are stored on this device.
TEST(peers_backups_leave_out_passwords) {
    AccountsRig r;
    r.start();
    r.run(1000);
    CHECK_EQ(r.writeSecret(), Status::Unauthorized);  // peerAccess only
    CHECK_EQ(r.status("signIn"), "\"\"");
    CHECK_EQ(r.set("/sys/peers/account", "{\"name\": \"show\", \"password\": \"pw\"}").status, Status::Ok);
    CHECK_EQ(r.value("/sys/peers/account/password"), "null");  // a secret
    r.run(1000);
    CHECK_EQ(r.logins, 1);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
    CHECK_EQ(r.writeSecret(), Status::Ok);
    r.run(1000);
    CHECK_EQ(r.status("access"), "\"admin\"");
    CHECK(r.secret);

    // The node revokes the token: refused, signed in again (not at once:
    // the token was given less than 30 s ago).
    r.token = 2;
    r.peer->endpoint().forgetPeer(r.self);  // it forgets this device's token too
    CHECK_EQ(r.writeSecret(), Status::Unauthorized);
    r.run(2000);
    CHECK_EQ(r.status("signIn"), "\"token refused\"");
    r.run(30000);
    CHECK_EQ(r.logins, 2);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
    CHECK_EQ(r.writeSecret(), Status::Ok);

    // Both passwords are stored, but neither belongs in a backup: the
    // account's and a declared device's records stay, their passwords go.
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\", \"user\": \"show\", \"password\": \"device-pw\"}]")
                 .status,
             Status::Ok);
    std::string backup = r.dev.api().persistedState();
    CHECK(backup.find("\"pw\"") == std::string::npos);
    CHECK(backup.find("\"device-pw\"") == std::string::npos);
    CHECK(backup.find("\"show\"") != std::string::npos);
    CHECK(backup.find("10521c75f37c") != std::string::npos);
}

TEST(peers_wrong_password_isnt_retried) {
    AccountsRig r;
    r.peers.account("show", "nope");
    r.start();
    r.run(1000);
    CHECK_EQ(r.status("signIn"), "\"wrong name or password\"");
    r.run(65000);
    CHECK_EQ(r.wrongLogins, 1);  // the node would lock sign-ins out
    // The node's own account, set for it: tried at once.
    CHECK_EQ(r.set("/sys/peers/nodes", "[{\"id\": \"10521c75f37c\", \"user\": \"show\", \"password\": \"pw\"}]")
                 .status,
             Status::Ok);
    r.run(1000);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
    CHECK_EQ(r.writeSecret(), Status::Ok);
    // No account any more: the token goes.
    CHECK_EQ(r.set("/sys/peers/nodes", "[]").status, Status::Ok);
    CHECK_EQ(r.set("/sys/peers/account", "{\"name\": \"\"}").status, Status::Ok);
    r.run(1000);
    CHECK_EQ(r.status("signIn"), "\"\"");
    CHECK_EQ(r.status("access"), "\"\"");
}

// The password corrected while the node still checks the wrong one: the reply
// to the first sign-in isn't the second's.
TEST(peers_sign_in_ignores_the_reply_to_old_credentials) {
    AccountsRig r;
    r.holds = true;
    r.peers.account("show", "nope");
    r.start();
    r.run(200);
    CHECK_EQ(r.held.size(), size_t(1));
    CHECK_EQ(r.set("/sys/peers/account", "{\"name\": \"show\", \"password\": \"pw\"}").status, Status::Ok);
    r.run(200);
    CHECK_EQ(r.held.size(), size_t(2));
    if (r.held.size() != 2) return;
    r.held[0].fail(Status::Unauthorized, "wrong name or password");
    r.run(200);
    CHECK_EQ(r.status("signIn"), "\"signing in as show\"");
    r.held[1].replyWith([](tesser::JsonWriter& w) {
        w.beginObject();
        w.key("token");
        w.string("tok-1");
        w.endObject();
    });
    r.run(1000);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
    CHECK_EQ(r.writeSecret(), Status::Ok);
}

// The node has no accounts: its login answers Status::NotFound. Peers stops
// signing in then (the node would answer the same forever, and locking
// sign-ins out after failures is the node's job, not ours) and tells the
// reason in /sys/peers' signIn.
TEST(peers_sign_in_when_the_node_has_no_accounts) {
    AccountsRig r;
    r.noAccounts = true;
    r.peers.account("show", "pw");
    r.start();
    CHECK_EQ(r.logins, 1);
    CHECK_EQ(r.status("signIn"), "\"the node has no accounts\"");
    CHECK_EQ(r.status("access"), "\"\"");  // no token: nothing an admin may do
    CHECK_EQ(r.writeSecret(), Status::Unauthorized);
    r.run(65000);  // not retried: the node would answer the same forever
    CHECK_EQ(r.logins, 1);
}

// A login that fails otherwise (an internal error, a bad request): Peers
// tells the node's reason and retries after kSignInRetryMs — unlike a wrong
// password, which the node would lock sign-ins out over.
TEST(peers_sign_in_retries_a_failed_login) {
    AccountsRig r;
    r.busy = true;
    r.peers.account("show", "pw");
    r.start();
    CHECK_EQ(r.logins, 1);
    CHECK_EQ(r.status("signIn"), "\"couldn't sign in: node is busy\"");  // the node's reason
    r.run(20000);  // not yet: kSignInRetryMs is 30 s, and the credentials stand
    CHECK_EQ(r.logins, 1);
    r.run(15000);
    CHECK_EQ(r.logins, 2);  // retried with the same credentials
    CHECK_EQ(r.status("signIn"), "\"couldn't sign in: node is busy\"");
}

// Credentials given while the node is away for weeks: it is signed in to as
// soon as it is back, not up to 24.8 days (2^31 ms) later.
TEST(peers_sign_in_to_a_node_away_for_weeks) {
    AccountsRig r;
    r.start();
    r.udpUp = r.nowUp = false;
    r.run(60000);
    CHECK_EQ(r.set("/sys/peers/account", "{\"name\": \"show\", \"password\": \"pw\"}").status, Status::Ok);
    r.run(2000);
    CHECK_EQ(r.logins, 0);
    for (int i = 0; i < 2; i++) {
        r.fake.core.now += 0x50000000;
        r.run(2000);
    }
    r.udpUp = r.nowUp = true;
    r.run(30000);
    CHECK_EQ(r.logins, 1);
    CHECK_EQ(r.status("signIn"), "\"signed in as show\"");
}

// With no account for any node, signing in is a no-op for each peer: it
// must not keep a SignIn record per peer (88 B each, and the vector's
// spare places on top), which at a fleet's worth of peers costs ~1.4 KB.
TEST(peers_no_account_keeps_no_sign_in_record) {
    PeersRig r;
    r.start();
    r.discoverOverNowTp();
    r.run(1000);
    alloccap::Heap h(1 << 20);
    for (int i = 0; i < 8; i++) {
        uint8_t macBytes[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, static_cast<uint8_t>(0x80 + i)};
        std::string name = "node-" + std::to_string(i);
        r.now()->peerSeen(r.mac(macBytes), name, 0x1234, r.mac(macBytes));
        r.pumpAll(200);
    }
    r.run(1000);
    CHECK_EQ(r.status("signIn"), "\"\"");  // still reported, just not stored
    // Measured the same way: 11,496 B live before, 9,704 B after (1,792 B
    // for the eight records and the vector's spare places). The limit is
    // halfway between, so either change shows up as a failure.
    CHECK(h.live() < 10600);
}

}  // namespace peers_cases
