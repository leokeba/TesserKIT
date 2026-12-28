// Tailscale (docs/DESIGN.md section 5.28), against a fake engine.
#pragma once

#include "rig.h"

namespace tailscale_cases {

using rig::Status;
using tesserkit::TailscaleEvent;
using tesserkit::TailscaleHost;
using tesserkit::TailscaleState;

constexpr uint32_t kStop = UINT32_MAX;
constexpr uint32_t kLan = 0xC0A80132;      // 192.168.1.50
constexpr uint32_t kTailnet = 0x64400A05;  // 100.64.10.5

struct TsRig : rig::Rig {
    tesserkit::Tailscale ts{dev};
    fake::Tailscale& node = fake.tailscale;
    TsRig() { ts.authKey("tskey-auth-default"); }
    // Started and online on the LAN, the engine task spawned.
    void up() {
        ts.enable(true);
        CHECK(dev.begin());
        static const uint8_t mac[6] = {1, 2, 3, 4, 5, 6};
        dev.address(kLan, mac);
        settle();
    }
    // One pass of the engine task.
    uint32_t pass() { return ts.step(static_cast<uint32_t>(fake.core.now)); }
    // A pass, then the device's periods that show what it reported.
    void sync() {
        pass();
        run(40);
    }
};

TEST(tailscale_stays_off_until_enabled) {
    TsRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.fake.core.tasks.empty());  // no task
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"off\"");
    CHECK_EQ(r.pass(), kStop);
    CHECK_EQ(r.node.inits, 0);
}

TEST(tailscale_starts_the_engine_with_its_settings) {
    TsRig r;
    r.up();
    CHECK_EQ(r.fake.core.tasks.size(), size_t(1));
    r.sync();
    CHECK_EQ(r.node.inits, 1);
    CHECK(r.node.started);
    CHECK_EQ(r.node.config.hostname, r.dev.hostname());
    CHECK_EQ(r.node.config.authKey, "tskey-auth-default");
    CHECK(!r.node.config.ephemeral);
    CHECK_EQ(r.node.config.udpPort, 41641);
    CHECK(r.fake.udp.open_.count(41641));
    // The link: the device's address, online.
    CHECK_EQ(r.node.linkIp, kLan);
    CHECK_EQ(r.node.linkPrefix, 24);
    CHECK_EQ(r.node.ticks, 1);
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"connecting\"");
    CHECK_EQ(r.value("/sys/tailscale/status/memory"), std::to_string(48 * 1024));
}

TEST(tailscale_asks_for_tags) {
    TsRig r;
    r.ts.tags("tag:lamp").tags("lamp");  // the second isn't one: refused, logged
    r.up();
    r.sync();
    CHECK_EQ(r.node.config.tags, "tag:lamp");
    CHECK_EQ(r.set("/sys/tailscale/tags", "\"tag:sensor,tag:home-2\"").status, Status::Ok);
    r.run(40);  // the device's task asks again
    r.sync();
    CHECK_EQ(r.node.inits, 2);  // fixed when the engine is built
    CHECK_EQ(r.node.config.tags, "tag:sensor,tag:home-2");
    for (const char* bad : {"\"sensor\"", "\"tag:\"", "\"tag:1a\"", "\"tag:a,\"", "\"tag:a,,tag:b\"", "\"tag:a b\""})
        CHECK_EQ(r.set("/sys/tailscale/tags", bad).status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/tailscale/tags", "\"tag:" + std::string(92, 'a') + "\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/tailscale/tags", "\"\"").status, Status::Ok);
}

TEST(tailscale_sleeps_until_the_engine_deadline) {
    TsRig r;
    r.up();
    r.node.nextInMs = 300;
    CHECK_EQ(r.pass(), 300u);
    r.node.nextInMs = 5000;
    CHECK_EQ(r.pass(), tesserkit::Tailscale::kMaxWaitMs);  // it looks at the settings every second
    r.node.nextInMs = 0;
    CHECK_EQ(r.pass(), 0u);  // more work waiting
}

TEST(tailscale_address_brings_the_tunnel_up) {
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::Running) return;
        r.node.st.name = "lamp.tail1234.ts.net";
        r.node.st.peers = 3;
        r.node.st.online = 2;
        r.node.state(TailscaleState::Running);
        r.node.address(kTailnet);
    };
    r.sync();
    CHECK(r.fake.tunnel.isUp);
    CHECK_EQ(r.fake.tunnel.ip, kTailnet);
    CHECK_EQ(r.fake.tunnel.prefix, 10);  // the tailnet's whole range, though the node's address is a /32
    CHECK_EQ(r.fake.tunnel.mtu, 1280);
    CHECK_EQ(r.ts.address(), kTailnet);
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"connected\"");
    CHECK_EQ(r.value("/sys/tailscale/status/address"), "\"100.64.10.5\"");
    CHECK_EQ(r.value("/sys/tailscale/status/name"), "\"lamp.tail1234.ts.net\"");
    CHECK_EQ(r.value("/sys/tailscale/status/peers"), "3");
    CHECK_EQ(r.value("/sys/tailscale/status/online"), "2");
}

// The tailnet's online ESP devices are told to UdpApi's transport, which asks
// them for the device's group; phones and computers are left alone.
TEST(tailscale_finds_nodes) {
    TsRig r;
    tesserkit::UdpApi udp{r.dev};
    constexpr uint32_t kLamp = 0x64400A06, kMotor = 0x64400A07, kPhone = 0x64400A08;
    r.node.peerList = {{kLamp, true, "esp32"}, {kMotor, false, "esp32"}, {kPhone, true, "iOS"}, {0, true, "esp32"}};
    r.up();
    fake::UdpApi& t = r.fake.udpApi;
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::Running) return;
        r.node.state(TailscaleState::Running);
        r.node.address(kTailnet);
        r.node.peersChanged();
    };
    r.sync();
    CHECK_EQ(t.tunnelIp, kTailnet);
    CHECK_EQ(t.tunnelPrefix, 10);
    CHECK_EQ(t.tunnelMtu, 1280);
    CHECK(t.seek == std::vector<uint32_t>{kLamp});
    // The motor comes online.
    int told = t.tunnels;
    r.node.peerList[1].online = true;
    r.node.peersChanged();
    r.sync();
    CHECK(t.seek == (std::vector<uint32_t>{kLamp, kMotor}));
    CHECK_EQ(t.tunnels, told + 1);
    r.node.peersChanged();  // no news: not told again
    r.sync();
    CHECK_EQ(t.tunnels, told + 1);
    // Not looking: the tunnel stays, for nodes declared by their address.
    CHECK(r.set("/sys/tailscale/findNodes", "false").status == Status::Ok);
    r.sync();
    CHECK_EQ(t.tunnelIp, kTailnet);
    CHECK(t.seek.empty());
    // Off: no tunnel.
    CHECK(r.set("/sys/tailscale/findNodes", "true").status == Status::Ok);
    r.sync();
    CHECK_EQ(t.seek.size(), size_t(2));
    CHECK(r.set("/sys/tailscale/enabled", "false").status == Status::Ok);
    r.sync();
    r.sync();
    CHECK_EQ(t.tunnelPrefix, 0);
    CHECK(t.seek.empty());
}

// The tailnet's devices, listed when asked and forgotten later.
TEST(tailscale_lists_the_devices) {
    TsRig r;
    r.node.peerList = {{0x64400A08, false, "iOS", "phone"},
                       {0x64400A07, true, "esp32", "motor", true, false, 12},
                       {0x64400A06, true, "linux", "lab", false, true},
                       {0x64400A09, false, "linux", "phone"},  // shared by another tailnet
                       {0x64400A0A, false, "", ""},
                       {0, true, "linux", "no-address"}};
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::Running) return;
        r.node.state(TailscaleState::Running);
        r.node.address(kTailnet);
        r.node.peersChanged();
    };
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/tailscale/listDevices", "null").status, Status::NotAllowed);  // off
    r.ts.enable(true);
    static const uint8_t mac[6] = {1, 2, 3, 4, 5, 6};
    r.dev.address(kLan, mac);
    r.set("/sys/tailscale/enabled", "true");
    r.settle();
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/devices"), "[]");
    CHECK_EQ(r.set("/sys/tailscale/listDevices", "null").status, Status::Ok);
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/devices"),
             "[{\"name\":\"lab\",\"address\":\"100.64.10.6\",\"online\":true,\"system\":\"linux\",\"path\":\"relay\","
             "\"page\":\"\"},"
             "{\"name\":\"motor\",\"address\":\"100.64.10.7\",\"online\":true,\"system\":\"esp32\","
             "\"path\":\"direct, 12 ms\",\"page\":\"http://100.64.10.7\"},"
             "{\"name\":\"100.64.10.10\",\"address\":\"100.64.10.10\",\"online\":false,\"system\":\"\",\"path\":\"\","
             "\"page\":\"\"},"
             "{\"name\":\"phone\",\"address\":\"100.64.10.8\",\"online\":false,\"system\":\"iOS\",\"path\":\"\","
             "\"page\":\"\"},"
             "{\"name\":\"phone 100.64.10.9\",\"address\":\"100.64.10.9\",\"online\":false,\"system\":\"linux\","
             "\"path\":\"\",\"page\":\"\"}]");
    CHECK_EQ(r.value("/sys/tailscale/devices/motor/address"), "\"100.64.10.7\"");
    // Kept while nothing asks again, for ten minutes.
    r.run(500000);
    CHECK(r.value("/sys/tailscale/devices") != "[]");
    r.run(110000);
    CHECK_EQ(r.value("/sys/tailscale/devices"), "[]");
}

// The interface's buffer doesn't fit when the address comes, once: it is
// tried again, rather than a node "connected" that nobody reaches.
TEST(tailscale_retries_the_tunnel_interface) {
    TsRig r;
    r.fake.tunnel.fails = true;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::Running) return;
        r.node.state(TailscaleState::Running);
        r.node.address(kTailnet);
    };
    r.sync();
    CHECK(!r.fake.tunnel.isUp);
    CHECK_EQ(r.ts.address(), 0u);
    r.fake.tunnel.fails = false;
    r.run(10100);  // kRetryInitMs
    r.sync();
    CHECK(r.fake.tunnel.isUp);
    CHECK_EQ(r.ts.address(), kTailnet);
    // Off: not tried any more.
    r.fake.tunnel.down();
    r.ts.enable(false);
}

// A relayed session: the engine has no direct WireGuard path to its peers
// (their UDP 41641 is unreachable, as when the bench blocks it), so every
// peer path goes through a DERP relay. The engine reports Running with the
// peer counts split by path; the tree must show them, and a relayed count
// above zero is what proves the DERP session on hardware.
TEST(tailscale_reports_relayed_peers) {
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::Running) return;
        r.node.st.name = "lamp.tail1234.ts.net";
        r.node.st.relay = "derp1.tailscale.com";
        r.node.st.peers = 3;
        r.node.st.online = 2;
        r.node.st.direct = 0;
        r.node.st.relayed = 2;
        r.node.state(TailscaleState::Running);
        r.node.address(kTailnet);
    };
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"connected\"");
    CHECK_EQ(r.value("/sys/tailscale/status/address"), "\"100.64.10.5\"");
    CHECK_EQ(r.value("/sys/tailscale/status/direct"), "0");
    CHECK_EQ(r.value("/sys/tailscale/status/relayed"), "2");
    CHECK_EQ(r.value("/sys/tailscale/status/relay"), "\"derp1.tailscale.com\"");
}

TEST(tailscale_counts_packets_the_access_rules_refuse) {
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state != TailscaleState::Running) r.node.state(TailscaleState::Running);
    };
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/filtered"), "0");
    r.node.st.filtered = 7;
    r.run(600);  // past the report's interval, with no event to say so
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/filtered"), "7");
    // Rules that don't fit: still connected, and the error says why nothing gets in.
    r.node.st.error = "the tailnet's access rules don't fit";
    r.run(600);
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"connected\"");
    CHECK_EQ(r.value("/sys/tailscale/status/error"), "\"the tailnet's access rules don't fit\"");
    // Put right: nothing is wrong any more.
    r.node.st.error = "";
    r.run(600);
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/error"), "\"\"");
}

// Sessions for a group: as many as the memory allows, two left for visitors.
TEST(tailscale_sizes_itself_to_the_memory) {
    for (uint32_t psram : {0u, 8000000u}) {
        TsRig r;
        r.fake.core.psram = psram;
        tesserkit::UdpApi udp{r.dev};
        r.node.peerList = {{0x64400A06, true, "esp32"}};
        r.node.onTick = [&](uint32_t) {
            if (r.node.st.state == TailscaleState::Running) return;
            r.node.state(TailscaleState::Running);
            r.node.address(kTailnet);
            r.node.peersChanged();
        };
        r.up();
        r.sync();
        CHECK_EQ(r.node.config.limits.maxSessions, psram ? 24 : 8);
        CHECK_EQ(r.node.config.limits.maxPeers, psram ? 64 : 32);
        CHECK_EQ(r.fake.udpApi.atOnce, size_t(psram ? 22 : 6));
    }
    TsRig r;
    tesserkit::TailscaleLimits l;
    l.maxSessions = 40;
    r.ts.limits(l);
    r.up();
    r.sync();
    CHECK_EQ(r.node.config.limits.maxSessions, 40);
    CHECK_EQ(r.node.config.limits.maxPeers, 40);
}

TEST(tailscale_carries_packets_both_ways) {
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (!r.node.st.ip) r.node.address(kTailnet);
    };
    r.pass();
    CHECK(r.fake.tunnel.isUp);
    // The IP stack routes a packet to the tunnel: queued, woken, handed in.
    int wakes = r.fake.tcp.wakes;
    r.fake.tunnel.out(reinterpret_cast<const uint8_t*>("ping"), 4);
    CHECK_EQ(r.fake.tcp.wakes, wakes + 1);
    r.pass();
    CHECK_EQ(r.node.packets.size(), size_t(1));
    CHECK_EQ(r.node.packets[0], "ping");
    // A datagram from a peer goes to the engine.
    r.fake.udp.deliver(41641, "wg-data", 0x0A000002, 41641);
    r.pass();
    CHECK_EQ(r.node.datagrams.size(), size_t(1));
    CHECK_EQ(r.node.datagrams[0], "wg-data");
    CHECK_EQ(r.node.datagramFrom[0], 0x0A000002u);
    // What the engine decrypted goes to the IP stack; what it sends, out.
    r.node.onTick = [&](uint32_t) {
        r.node.host->tunnelOutput(reinterpret_cast<const uint8_t*>("pong"), 4);
        r.node.host->udpSend(0x0A000002, 41641, reinterpret_cast<const uint8_t*>("wg"), 2);
        r.node.onTick = nullptr;
    };
    r.pass();
    CHECK_EQ(r.fake.tunnel.injected.size(), size_t(1));
    CHECK_EQ(r.fake.tunnel.injected[0], "pong");
    CHECK_EQ(r.fake.udp.sent.size(), size_t(1));
    CHECK_EQ(r.fake.udp.sent[0].data, "wg");
}

TEST(tailscale_drops_packets_longer_than_the_mtu) {
    // Scenario: a packet longer than Tailscale::kMtu handed to the tunnel's
    // output callback must not be queued (the engine's packet buffers are
    // kMtu bytes), while a packet of exactly kMtu bytes is delivered.
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (!r.node.st.ip) r.node.address(kTailnet);
    };
    r.pass();
    CHECK(r.fake.tunnel.isUp);
    const std::string oversized(tesserkit::Tailscale::kMtu + 1, 'x');
    r.fake.tunnel.out(reinterpret_cast<const uint8_t*>(oversized.data()), oversized.size());
    r.pass();
    CHECK(r.node.packets.empty());
    const std::string exact(tesserkit::Tailscale::kMtu, 'y');
    r.fake.tunnel.out(reinterpret_cast<const uint8_t*>(exact.data()), exact.size());
    r.pass();
    CHECK_EQ(r.node.packets.size(), size_t(1));
    CHECK_EQ(r.node.packets[0], exact);
}

TEST(tailscale_tunnel_queue_is_bounded) {
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (!r.node.st.ip) r.node.address(kTailnet);
    };
    r.pass();
    CHECK_EQ(r.value("/sys/tailscale/status/queueDropped"), "0");
    // One packet past the queue's configured length, each payload distinct:
    // the first kQueuedPackets arrive in order, the rest are dropped.
    for (size_t i = 0; i < tesserkit::Tailscale::kQueuedPackets + 3; i++) {
        const char payload = static_cast<char>('a' + i);
        r.fake.tunnel.out(reinterpret_cast<const uint8_t*>(&payload), 1);
    }
    CHECK_EQ(r.value("/sys/tailscale/status/queueDropped"), "3");
    r.pass();
    CHECK_EQ(r.node.packets.size(), tesserkit::Tailscale::kQueuedPackets);
    for (size_t i = 0; i < tesserkit::Tailscale::kQueuedPackets; i++) {
        CHECK_EQ(r.node.packets[i], std::string(1, static_cast<char>('a' + i)));
    }
    CHECK_EQ(r.value("/sys/tailscale/status/queueDropped"), "3");  // draining doesn't clear it
}

TEST(tailscale_streams_map_onto_tcp) {
    TsRig r;
    r.up();
    int control = -9, relay = -9;
    r.node.onTick = [&](uint32_t) {
        if (control != -9) return;
        control = r.node.host->streamOpen(false, "controlplane.tailscale.com", 80);
        relay = r.node.host->streamOpen(true, "derp1.tailscale.com", 443);
    };
    r.pass();
    CHECK_EQ(control, 0);
    CHECK_EQ(relay, 1);
    CHECK_EQ(r.fake.tcp.connections.size(), size_t(2));
    fake::TcpConnection& c = *r.fake.tcp.connections[0];
    fake::TcpConnection& d = *r.fake.tcp.connections[1];
    CHECK(!c.tls);
    CHECK_EQ(c.host, "controlplane.tailscale.com");
    CHECK_EQ(c.memory, tesserkit::Tailscale::kPlainBytes);
    CHECK(d.tls);
    CHECK_EQ(d.port, 443);
    CHECK_EQ(d.memory, tesserkit::kTlsBytes);
    TailscaleHost& h = *r.node.host;
    uint8_t buf[16];
    // Connecting: nothing yet, either way.
    CHECK_EQ(h.streamRead(control, buf, sizeof(buf)), TailscaleHost::kWouldBlock);
    CHECK_EQ(h.streamWrite(control, buf, 4), TailscaleHost::kWouldBlock);
    c.open();
    c.incoming = "HTTP/1.1 101";
    CHECK_EQ(h.streamRead(control, buf, sizeof(buf)), 12);
    CHECK_EQ(h.streamRead(control, buf, sizeof(buf)), TailscaleHost::kWouldBlock);
    // A socket with room for part of a write takes part of it.
    c.room = 3;
    CHECK_EQ(h.streamWrite(control, reinterpret_cast<const uint8_t*>("hello"), 5), 3);
    CHECK_EQ(h.streamWrite(control, reinterpret_cast<const uint8_t*>("lo"), 2), TailscaleHost::kWouldBlock);
    CHECK_EQ(c.written, "hel");
    c.close("closed by the server");
    CHECK_EQ(h.streamRead(control, buf, sizeof(buf)), TailscaleHost::kError);
    // Closed by the engine: the slot is free for the next one.
    h.streamClose(control);
    CHECK(c.streamGone);
    CHECK_EQ(h.streamRead(control, buf, sizeof(buf)), TailscaleHost::kError);
    CHECK_EQ(h.streamOpen(false, "controlplane.tailscale.com", 80), 0);
    // No more than the control connection and maxRelays (1) relays.
    CHECK_EQ(h.streamOpen(true, "derp2.tailscale.com", 443), TailscaleHost::kError);
}

TEST(tailscale_auth_key_goes_to_the_secrets) {
    TsRig r;
    r.up();
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/authKey"), "false");
    CHECK_EQ(r.set("/sys/tailscale/authKey", "\"tskey-auth-written\"").status, Status::Ok);
    CHECK_EQ(r.value("/sys/tailscale/authKey"), "null");  // never read back
    CHECK_EQ(r.fake.secrets.records["tailscale-key"], "tskey-auth-written");
    CHECK_EQ(r.value("/sys/tailscale/status/authKey"), "true");
    r.run(40);  // the device's task asks again
    r.sync();
    CHECK_EQ(r.node.inits, 2);  // built again with it
    CHECK_EQ(r.node.config.authKey, "tskey-auth-written");
    // Not in the settings, nor a backup.
    r.run(3000);
    for (auto& [key, record] : r.storage.records) CHECK(record.find("tskey") == std::string::npos);
    CHECK(r.get("/sys/tailscale").body.find("tskey") == std::string::npos);
    // Empty: the firmware's own again.
    CHECK_EQ(r.set("/sys/tailscale/authKey", "\"\"").status, Status::Ok);
    CHECK(!r.fake.secrets.records.count("tailscale-key") || r.fake.secrets.records["tailscale-key"] == "null");
    r.run(40);
    r.sync();
    CHECK_EQ(r.node.config.authKey, "tskey-auth-default");
}

TEST(tailscale_uses_a_stored_key_after_a_restart) {
    TsRig r;
    r.fake.secrets.records["tailscale-key"] = "tskey-auth-stored";
    r.up();
    r.sync();
    CHECK_EQ(r.node.config.authKey, "tskey-auth-stored");
    CHECK_EQ(r.value("/sys/tailscale/status/authKey"), "true");
}

TEST(tailscale_keeps_the_node_state_in_the_secrets) {
    TsRig r;
    r.up();
    r.sync();
    TailscaleHost& h = *r.node.host;
    const uint8_t blob[4] = {0, 1, 0xFF, 7};  // binary: keys
    CHECK(h.stateSave(blob, sizeof(blob)));
    CHECK_EQ(r.fake.secrets.records["tailscale"].size(), size_t(4));
    uint8_t back[256];
    CHECK_EQ(h.stateLoad(back, sizeof(back)), 4);
    CHECK_EQ(memcmp(back, blob, 4), 0);
    CHECK_EQ(h.stateLoad(back, 2), -1);  // too large for the buffer
    CHECK(h.stateSave(nullptr, 0));      // erased
    CHECK_EQ(h.stateLoad(back, sizeof(back)), 0);
}

TEST(tailscale_unix_time_waits_for_the_clock) {
    TsRig r;
    r.up();
    r.sync();
    r.fake.clock.epoch = 0;
    CHECK_EQ(r.node.host->unixTime(), 0);
    r.fake.clock.epoch = tesserkit::Time::kValidAfterMs + 5000;
    CHECK_EQ(r.node.host->unixTime(), tesserkit::Time::kValidAfterMs / 1000 + 5);
}

TEST(tailscale_unix_time_waits_for_a_counted_clock) {
    // Scenario: the clock has been running but is still unset (epoch 5000 ms,
    // far below kValidAfterMs), so unixTime() must still report 0 rather
    // than the counted milliseconds divided by 1000.
    TsRig r;
    r.up();
    r.sync();
    r.fake.clock.epoch = 5000;
    CHECK_EQ(r.node.host->unixTime(), 0);
}

TEST(tailscale_follows_the_link) {
    TsRig r;
    r.up();
    r.sync();
    CHECK_EQ(r.node.linkIp, kLan);
    int links = r.node.links;
    static const uint8_t mac[6] = {1, 2, 3, 4, 5, 6};
    r.dev.address(0xC0A80133, mac);
    r.run(40);
    r.pass();
    CHECK_EQ(r.node.links, links + 1);
    CHECK_EQ(r.node.linkIp, 0xC0A80133u);
}

TEST(tailscale_hostname_change_rebuilds_the_engine) {
    struct Rig : TsRig {
        tesserkit::System system{dev};
    } r;
    r.up();
    r.sync();
    CHECK_EQ(r.set("/sys/name", "\"Porch Lamp\"").status, Status::Ok);
    r.run(40);
    r.sync();
    CHECK_EQ(r.node.inits, 2);
    CHECK_EQ(r.node.stops, 1);
    CHECK_EQ(r.node.config.hostname, r.dev.hostname());
    CHECK_EQ(r.node.config.hostname, "porch-lamp");
}

TEST(tailscale_disabled_stops_the_engine_and_its_task) {
    TsRig r;
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (!r.node.st.ip) r.node.address(kTailnet);
    };
    r.sync();
    CHECK(r.fake.tunnel.isUp);
    CHECK_EQ(r.set("/sys/tailscale/enabled", "false").status, Status::Ok);
    r.run(40);
    r.pass();  // stops the engine
    CHECK_EQ(r.node.stops, 1);
    CHECK_EQ(r.node.releases, 1);
    CHECK(!r.fake.tunnel.isUp);
    CHECK_EQ(r.ts.address(), 0u);
    CHECK(!r.fake.udp.open_.count(41641) || !r.fake.udp.open_[41641]);
    CHECK_EQ(r.pass(), kStop);  // then the task ends
    r.run(40);
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"off\"");
    // Enabled again: a new task.
    CHECK_EQ(r.set("/sys/tailscale/enabled", "true").status, Status::Ok);
    r.run(40);
    CHECK_EQ(r.fake.core.tasks.size(), size_t(2));
    r.pass();
    CHECK_EQ(r.node.inits, 2);
}

TEST(tailscale_says_when_the_engine_has_no_memory) {
    TsRig r;
    r.node.initFails = true;
    r.up();
    r.sync();
    CHECK_EQ(r.node.inits, 1);
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"not enough memory\"");
    r.fake.core.now += 1000;
    r.pass();
    CHECK_EQ(r.node.inits, 1);  // not every pass
    r.node.initFails = false;
    r.fake.core.now += 10000;
    r.sync();
    CHECK_EQ(r.node.inits, 2);
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"connecting\"");
}

TEST(tailscale_init_failure_then_success_carries_packets) {
    // A failed init frees (or never takes) the datagram and scratch buffers,
    // so the retry after the delay must build a usable engine: a tunnel
    // packet and a datagram both reach it.
    TsRig r;
    r.node.initFails = true;
    r.up();
    r.sync();
    CHECK_EQ(r.node.inits, 1);
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"not enough memory\"");
    r.node.initFails = false;
    r.fake.core.now += 10000;
    r.sync();
    CHECK_EQ(r.node.inits, 2);
    r.node.onTick = [&](uint32_t) {
        if (!r.node.st.ip) r.node.address(kTailnet);
    };
    r.sync();
    CHECK(r.fake.tunnel.isUp);
    r.fake.tunnel.out(reinterpret_cast<const uint8_t*>("ping"), 4);
    r.pass();
    CHECK_EQ(r.node.packets.size(), size_t(1));
    CHECK_EQ(r.node.packets[0], "ping");
    r.fake.udp.deliver(41641, "wg-data", 0x0A000002, 41641);
    r.pass();
    CHECK_EQ(r.node.datagrams.size(), size_t(1));
    CHECK_EQ(r.node.datagrams[0], "wg-data");
}

TEST(tailscale_retries_a_task_that_didnt_start) {
    TsRig r;
    r.fake.core.spawnFails = true;
    r.up();
    CHECK_EQ(r.value("/sys/tailscale/status/error"), "\"its task didn't start (memory)\"");
    r.fake.core.spawnFails = false;
    r.run(5000);
    CHECK(r.fake.core.tasks.empty());  // not every period
    r.run(6000);
    CHECK_EQ(r.fake.core.tasks.size(), size_t(1));
}

TEST(tailscale_logout_leaves_and_turns_off) {
    TsRig r;
    r.up();
    r.sync();
    CHECK_EQ(r.as(tesser::Access::User, rig::Op::Set, "/sys/tailscale/logout").status, Status::Unauthorized);
    CHECK_EQ(r.set("/sys/tailscale/logout").status, Status::Ok);
    r.pass();
    CHECK_EQ(r.node.logouts, 1);
    // The engine finishes later, and erases its state.
    r.node.onTick = [&](uint32_t) {
        r.node.loggedOut();
        r.node.onTick = nullptr;
    };
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/enabled"), "false");
    r.pass();
    CHECK_EQ(r.node.stops, 1);
    r.run(3000);
    // Stored (the firmware's default here is on), so it stays off after a restart.
    CHECK(r.storage.records["sys"].find("\"enabled\":false") != std::string::npos);
}

TEST(tailscale_logout_while_init_fails) {
    // Scenario: the engine never builds (initFails), but Tailscale is wanted
    // on. A logout answered ok must wait for the engine, not be dropped by
    // step() clearing wanted_.logout at the top; once init succeeds the
    // logout must reach node_->logout().
    TsRig r;
    r.node.initFails = true;
    r.up();
    r.sync();
    CHECK_EQ(r.node.inits, 1);
    CHECK_EQ(r.set("/sys/tailscale/logout").status, Status::Ok);
    r.pass();
    CHECK_EQ(r.node.logouts, 0);  // not built yet: the logout waits
    r.node.initFails = false;
    r.fake.core.now += 10000;  // past the retry delay
    r.sync();
    CHECK_EQ(r.node.inits, 2);
    CHECK_EQ(r.node.logouts, 1);
}

TEST(tailscale_logout_while_off_erases_the_keys) {
    TsRig r;
    r.fake.secrets.records["tailscale"] = "keys";
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.set("/sys/tailscale/logout").status, Status::Ok);
    CHECK(!r.fake.secrets.records.count("tailscale") || r.fake.secrets.records["tailscale"] == "null");
}

TEST(tailscale_logout_then_disable_in_one_pass) {
    // Scenario: a logout is answered ok while the engine runs, then
    // Tailscale is turned off before the next pass. The single pass sees
    // want.on false with a logout pending and the engine brought down in
    // that pass: it must erase the keys (stateSave(nullptr, 0)) instead of
    // dropping the logout. Also: the same, with an engine never built.
    TsRig r;
    r.fake.secrets.records["tailscale"] = "keys";
    r.up();
    r.sync();
    CHECK_EQ(r.set("/sys/tailscale/logout").status, Status::Ok);
    CHECK_EQ(r.set("/sys/tailscale/enabled", "false").status, Status::Ok);
    r.run(40);  // let the wanted change take effect
    r.pass();  // brings the engine down in this pass
    CHECK_EQ(r.node.stops, 1);
    CHECK_EQ(r.node.logouts, 0);  // erased instead of delivered
    CHECK(!r.fake.secrets.records.count("tailscale") ||
          r.fake.secrets.records["tailscale"] == "null");
    // The engine was never built: the same, on the early return.
    TsRig never;
    never.fake.secrets.records["tailscale"] = "keys";
    never.node.initFails = true;
    never.up();
    never.sync();
    CHECK_EQ(never.node.inits, 1);
    CHECK_EQ(never.set("/sys/tailscale/logout").status, Status::Ok);
    CHECK_EQ(never.set("/sys/tailscale/enabled", "false").status, Status::Ok);
    never.run(40);  // let the wanted change take effect
    CHECK_EQ(never.pass(), kStop);
    CHECK_EQ(never.node.logouts, 0);
    CHECK(!never.fake.secrets.records.count("tailscale") ||
          never.fake.secrets.records["tailscale"] == "null");
}

TEST(tailscale_resolves_peer_names) {
    TsRig r;
    r.up();
    uint32_t ip = 0;
    CHECK(!r.ts.resolve("broker", ip));  // not running yet
    r.sync();
    r.node.names["broker"] = 0x64400A09;
    CHECK(r.ts.resolve("broker", ip));
    CHECK_EQ(ip, 0x64400A09u);
    CHECK(!r.ts.resolve("nobody", ip));
}

TEST(tailscale_shows_a_login_link_to_admins_only) {
    TsRig r;
    r.ts.authKey("");
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::NeedsLogin) return;
        r.node.url = "https://login.tailscale.com/a/abc123";
        r.node.state(TailscaleState::NeedsLogin);
    };
    r.sync();
    CHECK_EQ(r.node.config.authKey, "");
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"waiting for a login\"");
    CHECK_EQ(r.value("/sys/tailscale/status/loginUrl"), "\"https://login.tailscale.com/a/abc123\"");
    CHECK(r.as(tesser::Access::User, rig::Op::Get, "/sys/tailscale/status").body.find("abc123") == std::string::npos);
}

TEST(tailscale_hides_the_login_link_once_logged_in) {
    // Scenario: the node first needs a login (link shown), then logs in
    // (Running) while the engine still returns the old login link; the
    // status loginUrl must go empty again once logged in.
    TsRig r;
    r.ts.authKey("");
    r.up();
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state != TailscaleState::NeedsLogin) {
            r.node.url = "https://login.tailscale.com/a/abc123";
            r.node.state(TailscaleState::NeedsLogin);
        }
    };
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/loginUrl"), "\"https://login.tailscale.com/a/abc123\"");
    r.node.onTick = [&](uint32_t) {
        if (r.node.st.state == TailscaleState::Running) return;
        r.node.state(TailscaleState::Running);  // logged in; r.node.url stays set
    };
    r.sync();
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"connected\"");
    CHECK_EQ(r.value("/sys/tailscale/status/loginUrl"), "\"\"");
}

TEST(tailscale_without_an_engine_says_so) {
    TsRig r;
    r.dev.platform().tailscale = nullptr;
    r.up();
    CHECK(r.fake.core.tasks.empty());
    CHECK_EQ(r.value("/sys/tailscale/status/state"), "\"not in this firmware\"");
}

TEST(tailscale_factory_reset_then_engine_saves) {
    // Scenario (from zz_factory_reset_then_engine_saves): seed the secrets
    // with a "tailscale" state record, bring the engine up, factory-reset
    // (which erases the secrets and calls each service's factoryReset),
    // then let the engine task's next pass call stateSave(). The reset must
    // leave the keys gone: the engine's save after the reset writes nothing.
    TsRig r;
    r.fake.secrets.records["tailscale"] = "keys";
    r.fake.secrets.records["tailscale-key"] = "tskey-auth-stored";
    r.up();
    r.sync();
    r.dev.factoryReset();
    r.run(40);  // the device task erases the secrets and calls factoryReset()
    CHECK(!r.fake.secrets.records.count("tailscale"));
    CHECK(!r.fake.secrets.records.count("tailscale-key"));
    // The engine task's next pass saves its state: too late to write it back.
    int passes = 0;
    r.node.onTick = [&](uint32_t) {
        static const uint8_t blob[4] = {'t', 's', 'n', '1'};
        CHECK(r.node.host->stateSave(blob, sizeof(blob)));
        passes++;
    };
    r.pass();
    CHECK_EQ(passes, 1);
    r.run(2000);
    CHECK(!r.fake.secrets.records.count("tailscale"));
    CHECK(!r.fake.secrets.records.count("tailscale-key"));
}

}  // namespace tailscale_cases
