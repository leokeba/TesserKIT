// Network (docs/DESIGN.md section 5.2): the station and access point
// cases: provisioning, scans, static addresses, hostnames, settings,
// events and power.
#pragma once

#include <map>

#include "network_rig.h"
#include "tesserkit/mac_text.h"

namespace network_cases {

TEST(network_fresh_device_provisions) {
    NetRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.fake.wifi.apUp);  // recovery: no network saved
    CHECK_EQ(r.fake.wifi.ap.ssid, "test-device-a67c");
    CHECK_EQ(r.fake.wifi.ap.password, "");
    CHECK(r.fake.wifi.captive);
    CHECK_EQ(r.dev.state(), State::Provisioning);
    CHECK_EQ(r.fake.wifi.scans, 0);
    CHECK_EQ(r.value("/sys/network/ap/status"), "{\"active\":true,\"ip\":\"192.168.4.1\",\"clients\":0,\"channel\":1,\"override\":\"none\"}");
    CHECK(r.fake.mdns.on);
    CHECK_EQ(r.fake.mdns.host, "test-device-a67c");
    CHECK_EQ(r.fake.mdns.version, "1.0.0");
    CHECK_EQ(r.fake.mdns.port, 80);
}

TEST(network_joins_the_strongest_saved_network) {
    NetRig r;
    r.air("Weak", "password1", -80);
    r.air("Strong", "password2", -40);
    r.air("Other", "", -30);
    r.net.defaultNetwork("Weak", "password1").defaultNetwork("Strong", "password2");
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.fake.wifi.last.ssid, "Strong");
    CHECK_EQ(r.dev.state(), State::Online);
    CHECK(r.net.connected());
    CHECK(!r.fake.wifi.apUp);
    CHECK(!r.fake.wifi.captive);
    std::string st = r.value("/sys/network/wifi/status");
    CHECK_EQ(at(st, "ssid"), "\"Strong\"");
    CHECK_EQ(at(st, "ip"), "\"192.168.1.50\"");
    CHECK_EQ(at(st, "rssi"), "-40");
    CHECK_EQ(at(st, "bssid"), "\"10:11:12:13:14:15\"");
}

TEST(network_falls_back_to_the_access_point) {
    NetRig r;
    r.net.defaultNetwork("Home", "password1");  // not in range
    std::vector<uint8_t> channels;
    r.dev.onChannel([&channels](uint8_t c) { channels.push_back(c); });
    CHECK(r.dev.begin());
    r.run(14000);
    CHECK(!r.fake.wifi.apUp);
    CHECK_EQ(r.dev.state(), State::Connecting);
    int tries = r.fake.wifi.connects;
    CHECK(tries >= 3);  // backoff: 1, 2, 5 s...
    CHECK(tries <= 5);
    r.run(1200);
    CHECK(r.fake.wifi.apUp);
    CHECK(r.fake.wifi.captive);
    CHECK_EQ(r.dev.state(), State::Connecting);  // a network is saved: not provisioning

    // The router comes back: joined at the next attempt (at most 30 s later).
    r.air("Home", "password1", -50, 11);
    r.run(31000);
    CHECK(r.net.connected());
    CHECK(!r.fake.wifi.captive);
    CHECK(r.fake.wifi.apUp);  // lingers for phones on it
    CHECK_EQ(channels.size(), 1u);
    if (!channels.empty()) CHECK_EQ(channels[0], 11);
    r.run(31000);
    CHECK(!r.fake.wifi.apUp);
}

TEST(network_backoff_caps_at_30_seconds) {
    NetRig r;
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(120000);
    // 1 + 2 + 5 + 10 + 30 + 30 + 30 = 108 s, plus the first attempt.
    CHECK_EQ(r.fake.wifi.connects, 8);
}

// The scenario (docs/DESIGN.md section 5.2): a handshake failure is not a
// wrong password. The access point's stale session of the station's MAC
// after a hard restart, or memory, fails the 4-way handshake and clears;
// ESP-IDF's family {2, 14, 15, 202, 204} (wifi_esp.cpp's staReason) reads
// "wrong password?" today and the ladder (kBackoffMs) waits it out like a
// wrong key: 1 s for the first failure (the 2026-12-07 repro lost ~9 s per
// failure, round 33 s vs 24 s). Leo (2026-12-19): the family gets its own
// words, and a handshake failure is retried once after a short delay before
// the ladder escalates.
TEST(network_handshake_failure_retries_once_then_joins) {
    NetRig r;
    r.air("Home", "password1");
    r.fake.wifi.air.back().handshakeFails = 1;  // the stale session: the first handshake fails, the access point has cleared it by the retry
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    // The retry joins after the short delay (500 ms), online by 900 ms; today's
    // ladder waits its 1 s first step, online past 1 s — the ~9 s per failure
    // the 2026-12-07 repro lost to.
    r.run(900);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 2);  // the failure and its retry: the ladder never escalated
}

// Scenario (hil-handshake-retry-board): the board counterpart of the case
// above — one stale-session handshake failure (reason 202) on a devkit,
// then the console line `couldn't join "<ssid>": handshake failed
// (reason 202)` followed by a re-join within one ladder step. The host
// timing pin: the failed event and state carry the handshake words with
// the platform's code, no second connect fires before kHandshakeRetryMs
// (500 ms) elapses, and the retry — a whole round, scan included — joins
// once it does, instead of waiting out the ladder's 1 s first step.
TEST(network_handshake_retry_waits_500ms_not_the_ladder) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.wifi.connectSilent = true;  // joining, until the failure is posted by hand
    CHECK(r.dev.begin());
    r.step();  // joining
    rig::Events ev(r, "/sys/network/wifi/failed");
    r.fake.wifi.disconnected(tesserkit::StaReason::Handshake, 202);  // AUTH_FAIL: the stale session
    r.step();  // the failure is handled; the retry is due 500 ms from this round
    CHECK_EQ(r.value("/sys/network/wifi/status/state"),
             "\"\\\"Home\\\": handshake failed (reason 202); retrying\"");
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": handshake failed (reason 202)\"");
    CHECK_EQ(r.fake.wifi.connects, 1);

    r.fake.wifi.connectSilent = false;  // the access point has cleared the stale session
    r.run(480);  // still inside the 500 ms delay: the ladder would not fire either
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK(!r.net.connected());
    r.run(120);  // past 500 ms: the retry scans and joins
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 2);  // the failure and its retry: the ladder never escalated
    CHECK_EQ(r.fake.wifi.scans, 2);  // the retry is a whole round, scan included
}

// Scenario: EspWifi::connect returns false when esp_wifi_set_config or
// esp_wifi_connect fails (an out-of-memory there logs nothing and emits no
// event). Network::connectNext then skips the candidate silently, so the
// state reads a plain "waiting to retry" with no reason. A failed connect
// must still retry: the round waits, and the next attempt joins.
TEST(network_connect_failure_retries_and_joins) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.wifi.connectFails = true;  // the first connect() returns false, no event
    CHECK(r.dev.begin());
    r.step();  // first round: scan, then the failed connect
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"waiting to retry\"");
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK(!r.fake.wifi.connectFails);  // the failure was consumed by the attempt
    CHECK(!r.net.connected());
    r.run(1500);  // past the ladder's first step: the retry scans and joins
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 2);  // the failed connect and its retry
    CHECK_EQ(r.fake.wifi.scans, 2);     // the retry is a whole round, scan included
}

// Scenario: a hard restart leaves the access point holding a stale session
// for the station's MAC. The first handshake fails with reason 202
// (AUTH_FAIL); the access point clears the stale session, so the retry
// after kHandshakeRetryMs joins instead of the ladder escalating.
TEST(network_handshake_202_after_hard_reset_retries_and_joins) {
    NetRig r;
    r.air("Home", "password1");
    r.fake.wifi.air.back().handshakeFails = 1;  // the stale session: the first connect fails with reason 202, the access point has cleared it by the retry
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    // Online by 900 ms: the retry fires at 500 ms, the ladder's first step
    // at 1 s. If the handshake retry were removed, the station would still
    // be waiting at 900 ms, so this timing pins the retry, not just a join.
    r.run(900);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 2);  // the 202 failure and its retry
    CHECK_EQ(r.fake.wifi.scans, 2);  // the retry is a whole round, scan included
}

// Scenario: the stale session survives the first retry too. The handshake
// retry is once only: the second 202 failure escalates to the ladder, so
// the station is still waiting at 900 ms and joins on the ladder's next
// attempt, with three connects in all.
TEST(network_handshake_202_retry_is_once_then_ladder_joins) {
    NetRig r;
    r.air("Home", "password1");
    r.fake.wifi.air.back().handshakeFails = 2;  // two 202 failures in a row
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    // The retry (500 ms) fails with 202 as well; the ladder's first step
    // is 1 s after that failure, so the station is still waiting at 900 ms.
    // A repeated handshake retry would have joined by then.
    r.run(900);
    CHECK(!r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 2);  // the failure and its one retry
    r.run(2000);  // the ladder's next attempt joins
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 3);  // two 202 failures and the ladder's join
    CHECK_EQ(r.fake.wifi.scans, 3);  // every attempt is a whole round
}

TEST(network_reconnects_after_a_drop) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
    r.fake.wifi.drop();
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 2);
    CHECK_EQ(r.fake.wifi.scans, 2);
}

TEST(network_wrong_password_tries_the_next) {
    NetRig r;
    r.air("A", "right", -40);
    r.air("B", "right", -70);
    r.net.defaultNetwork("A", "wrong").defaultNetwork("B", "right");
    CHECK(r.dev.begin());
    r.run(900);  // A, its handshake retry, then B: the retry joins at ~540 ms
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.last.ssid, "B");
    CHECK_EQ(r.fake.wifi.connects, 3);
}

TEST(network_silent_connection_times_out) {
    NetRig r;
    r.air("A", "pw", -40);
    r.air("B", "pw", -70);
    r.net.defaultNetwork("A", "pw").defaultNetwork("B", "pw");
    r.fake.wifi.connectSilent = true;
    CHECK(r.dev.begin());
    r.run(9000);
    CHECK_EQ(r.fake.wifi.connects, 1);
    r.fake.wifi.connectSilent = false;
    r.run(1500);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.last.ssid, "B");
}

TEST(network_hidden_network_is_tried) {
    NetRig r;
    r.air("Hidden", "pw");
    r.fake.wifi.air.back().hidden = true;
    r.net.defaultNetwork("Hidden", "pw");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
}

TEST(network_list_writes) {
    NetRig r;
    r.air("Home", "password1");
    r.air("Office", "password2");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());

    // Secrets never read back.
    CHECK_EQ(r.value("/sys/network/wifi/networks/Home/password"), "null");
    // Adding a network doesn't disturb the joined one.
    rig::Reply w = r.set("/sys/network/wifi/networks", "[{\"ssid\":\"Home\"},{\"ssid\":\"Office\",\"password\":\"password2\"}]");
    CHECK_EQ(w.status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.connects, 1);
    // The keyed list kept Home's password, which the write didn't carry.
    r.fake.wifi.drop();
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.last.password, "password1");

    // Removing the joined network moves to the other one.
    int before = r.fake.wifi.connects;
    CHECK_EQ(r.set("/sys/network/wifi/networks", "[{\"ssid\":\"Office\"}]").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.last.ssid, "Office");
    CHECK_EQ(r.fake.wifi.connects, before + 1);

    // A new password for the joined network reconnects with it.
    CHECK_EQ(r.set("/sys/network/wifi/networks/Office/password", "\"changed!\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.last.password, "changed!");
    CHECK(!r.net.connected());

    // Removing every network brings the access point up.
    CHECK_EQ(r.set("/sys/network/wifi/networks", "[]").status, Status::Ok);
    r.settle();
    CHECK(r.fake.wifi.apUp);
    CHECK_EQ(r.dev.state(), State::Provisioning);
    CHECK_EQ(r.set("/sys/network/wifi/networks", "[{},{},{},{},{},{}]").status, Status::InvalidValue);
}

TEST(network_static_address) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static/ip", "\"10.0.0\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static",
                   "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"gateway\":\"10.0.0.1\"}")
                 .status,
             Status::Ok);
    r.settle();
    r.settle();
    CHECK(r.fake.wifi.last.staticIp);
    CHECK_EQ(r.fake.wifi.last.ip, 0x0A000007u);
    CHECK_EQ(r.fake.wifi.last.mask, 0xFFFFFF00u);
    CHECK_EQ(r.fake.wifi.last.dns, 0x0A000001u);  // the gateway when unset
    CHECK_EQ(r.value("/sys/network/wifi/status/ip"), "\"10.0.0.7\"");
    rig::Reply s = r.schema("/sys/network/wifi/networks");
    CHECK_EQ(at(s.body, "key"), "\"ssid\"");
    CHECK_EQ(at(s.body, "items/children/static/children/ip/ui/visibleWhen"), "\"enabled=true\"");
    // As deep through a client, which parses the reply (TesserAPI b1d3603).
    tesser::Query q;
    q.view = tesser::View::Schema;
    rig::Reply c = r.request(r.admin, rig::Op::Get, "/", {}, q);
    CHECK_EQ(at(c.body, "children/sys/children/network/children/wifi/children/networks/items/children/static/children/dns/ui/visibleWhen"),
             "\"enabled=true\"");
}

// A network without a router: an address and a mask, no gateway.
TEST(network_static_address_without_gateway) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static", "{\"enabled\":true,\"ip\":\"10.0.0.7\"}").status,
             Status::Ok);
    r.settle();
    r.settle();
    CHECK(r.fake.wifi.last.staticIp);
    CHECK_EQ(r.fake.wifi.last.ip, 0x0A000007u);
    CHECK_EQ(r.fake.wifi.last.gateway, 0u);
    CHECK_EQ(r.fake.wifi.last.dns, 0u);  // no gateway, no DNS of its own
    CHECK_EQ(r.value("/sys/network/wifi/status/ip"), "\"10.0.0.7\"");

    // A DNS server of its own still applies.
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static/dns", "\"10.0.0.53\"").status, Status::Ok);
    r.settle();
    r.settle();
    CHECK_EQ(r.fake.wifi.last.dns, 0x0A000035u);
    CHECK_EQ(r.fake.wifi.last.gateway, 0u);
}

// What a static address can't apply without is refused, and the refused
// patch changes nothing.
TEST(network_static_address_refusals) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    CHECK(r.dev.begin());
    const char* bad[] = {
        "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"mask\":\"\"}",
        "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"mask\":\"255.0.255.0\"}",
        "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"mask\":\"0.0.0.0\"}",
        "{\"enabled\":true,\"ip\":\"0.0.0.0\"}",
        "{\"enabled\":true,\"ip\":\"255.255.255.255\"}",
        "{\"enabled\":true,\"ip\":\"224.0.0.1\"}",
    };
    for (const char* b : bad) {
        CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static", b).status, Status::InvalidValue);
    }
    CHECK_EQ(r.value("/sys/network/wifi/networks/Home/static"),
             "{\"enabled\":false,\"ip\":\"\",\"mask\":\"255.255.255.0\",\"gateway\":\"\",\"dns\":\"\"}");
    r.settle();
    CHECK(!r.fake.wifi.last.staticIp);
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static/mask", "\"255.255.0.0\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/static/mask", "\"255.255.255.255\"").status, Status::Ok);
}

TEST(network_slow_dhcp_still_joins) {
    // A Freebox: associated in 3 s, then DHCP with address conflict
    // detection binds 7.3 s later, past 10 s from the attempt's start.
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    r.fake.wifi.dhcpSilent = true;
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"getting an address from \\\"Home\\\"\"");
    r.run(tesserkit::Network::kConnectTimeoutMs + 2000);
    CHECK_EQ(r.fake.wifi.connects, 1);  // not abandoned
    r.fake.wifi.giveAddress();
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 1);
}

TEST(network_no_address_is_abandoned) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    r.fake.wifi.dhcpSilent = true;
    CHECK(r.dev.begin());
    rig::Events ev(r, "/sys/network/wifi/failed");
    r.settle();
    r.run(tesserkit::Network::kAddressTimeoutMs - 500);
    CHECK_EQ(r.fake.wifi.connects, 1);
    r.run(1000);
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": no address (DHCP)\"");
    r.run(2000);
    CHECK_EQ(r.fake.wifi.connects, 2);  // the next round, after its backoff
}

TEST(network_scan_doesnt_wait_for_dhcp) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    r.fake.wifi.dhcpSilent = true;
    CHECK(r.dev.begin());
    r.settle();  // associated, waiting for an address
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 500);
    CHECK(s.done);
    CHECK_EQ(s.status, Status::Ok);
}

TEST(network_scan) {
    NetRig r;
    r.air("Home", "pw", -55, 3);
    r.air("Cafe", "", -75, 11);
    CHECK(r.dev.begin());
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 200);
    CHECK_EQ(s.status, Status::Ok);
    CHECK_EQ(s.body,
             "[{\"ssid\":\"Home\",\"rssi\":-55,\"channel\":3,\"secure\":true,"
             "\"accessPoints\":[{\"bssid\":\"10:11:12:13:14:15\",\"rssi\":-55,\"channel\":3}]},"
             "{\"ssid\":\"Cafe\",\"rssi\":-75,\"channel\":11,\"secure\":false,"
             "\"accessPoints\":[{\"bssid\":\"10:11:12:13:14:15\",\"rssi\":-75,\"channel\":11}]}]");
    CHECK_EQ(r.request(r.anon, rig::Op::Set, "/sys/network/wifi/scan").status, Status::Unauthorized);
}

// Networks strongest first, those as strong in the order heard; a network
// ranks by its strongest access point.
TEST(network_scan_order) {
    NetRig r;
    r.air("A", "", -70, 1);
    r.air("B", "", -60, 1);
    r.air("C", "", -70, 1);
    r.air("D", "", -80, 1);
    r.air("A", "", -50, 1);  // A's second access point, the strongest heard
    r.air("E", "", -60, 1);
    CHECK(r.dev.begin());
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 200);
    CHECK_EQ(s.status, Status::Ok);
    std::string order;
    for (int i = 0; i < 5; i++) order += at(s.body, (std::to_string(i) + "/ssid").c_str());
    CHECK_EQ(order, "\"A\"\"B\"\"E\"\"C\"\"D\"");
}

// A scan's results that come after it timed out are still fetched, which
// frees the platform's list of access points (ESP-IDF keeps it allocated
// until then), and are dropped.
TEST(network_late_scan_results_freed) {
    NetRig r;
    r.air("Home", "pw", -55, 3);
    CHECK(r.dev.begin());
    r.settle();
    r.fake.wifi.scanSilent = true;
    r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 200);
    r.run(tesserkit::Network::kScanTimeoutMs + 1000);  // timed out
    r.fake.wifi.scanStarts = false;  // no other scan meanwhile
    r.run(100);
    int read = r.fake.wifi.resultsRead;
    r.fake.wifi.post(tesserkit::Event::Type::ScanDone);
    r.step();
    CHECK_EQ(r.fake.wifi.resultsRead, read + 1);
}

TEST(network_scan_waits_for_a_connection_attempt) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw");
    r.fake.wifi.connectSilent = true;
    CHECK(r.dev.begin());
    r.settle();  // joining
    uint64_t start = r.fake.core.now;
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 12000);
    CHECK(s.done);
    CHECK_EQ(s.status, Status::Ok);
    CHECK(r.fake.core.now - start >= 9000);  // after the attempt timed out
    CHECK_EQ(r.fake.wifi.scans, 2);
}

// A service that needs the station awake, as NowTp does: Network then
// scans one channel at a time (docs/DESIGN.md section 5.2).
struct AwakeService : tesserkit::Service {
    explicit AwakeService(tesserkit::Device& dev) : Service(dev, "awake") {}
    void describe(tesser::Object&) override {}
    bool needsStationAwake() const override { return true; }
};
struct AwakeRig : NetRig {
    AwakeService awake{dev};
};

// The gathered scan: every channel in order, and the reply only once all
// of them are done (a network heard on channel 3 and one on channel 11).
TEST(network_split_scan_gathers_every_channel) {
    AwakeRig r;
    r.air("Home", "pw", -55, 3);
    r.air("Cafe", "", -75, 11);
    CHECK(r.dev.begin());
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 5000);
    CHECK_EQ(s.status, Status::Ok);
    CHECK_EQ(s.body,
             "[{\"ssid\":\"Home\",\"rssi\":-55,\"channel\":3,\"secure\":true,"
             "\"accessPoints\":[{\"bssid\":\"10:11:12:13:14:15\",\"rssi\":-55,\"channel\":3}]},"
             "{\"ssid\":\"Cafe\",\"rssi\":-75,\"channel\":11,\"secure\":false,"
             "\"accessPoints\":[{\"bssid\":\"10:11:12:13:14:15\",\"rssi\":-75,\"channel\":11}]}]");
    CHECK_EQ(r.fake.wifi.scans, 13);
    CHECK_EQ(r.fake.wifi.scanned.size(), size_t(13));
    for (size_t i = 0; i < r.fake.wifi.scanned.size() && i < 13; i++) CHECK_EQ(r.fake.wifi.scanned[i], static_cast<uint8_t>(i + 1));
}

// Without a service that needs the station awake, the scan is one
// all-channel scan as before.
TEST(network_scan_without_station_awake_is_one_scan) {
    NetRig r;
    r.air("Home", "pw", -55, 3);
    r.air("Cafe", "", -75, 11);
    CHECK(r.dev.begin());
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 200);
    CHECK_EQ(s.status, Status::Ok);
    CHECK_EQ(r.fake.wifi.scans, 1);
    CHECK_EQ(r.fake.wifi.scanned.size(), size_t(1));
    CHECK_EQ(r.fake.wifi.scanned[0], static_cast<uint8_t>(0));
}

// A network heard on a later channel is joined with that channel given to
// the driver, so the attempt itself scans only there.
TEST(network_split_scan_joins_with_the_heard_channel) {
    AwakeRig r;
    r.air("Home", "password1", -50, 11);
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(5000);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(11));
}

// A hidden network pinned to its access point: the single-channel scans
// hear it with an empty SSID, matched by BSSID, so the first gather joins
// it on its heard channel, with no all-channel attempt.
TEST(network_split_scan_joins_hidden_pinned_from_the_gather) {
    AwakeRig r;
    r.air("Hidden", "password1", -50, 11);
    r.fake.wifi.air.back().hidden = true;
    r.fake.wifi.air.back().bssid[5] = 0x24;
    r.net.defaultNetwork("Hidden", "password1");
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/network/wifi/networks/Hidden/bssid", "\"10:11:12:13:14:24\"").status, Status::Ok);
    r.run(5000);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(11));
    CHECK(r.fake.wifi.last.bssidSet);
    CHECK_EQ(r.fake.wifi.last.bssid[5], static_cast<uint8_t>(0x24));
    CHECK_EQ(r.fake.wifi.scans, 13);  // one gather, no rescan
}

// An unpinned hidden network is not named by any scan record, so beside a
// service that needs the station awake it still joins by the all-channel
// attempt (the unheard cadence, kUnheardEvery): the first round tries it.
TEST(network_split_scan_joins_unpinned_hidden_by_attempt) {
    AwakeRig r;
    r.air("Hidden", "password1", -50, 11);
    r.fake.wifi.air.back().hidden = true;
    r.net.defaultNetwork("Hidden", "password1");
    CHECK(r.dev.begin());
    r.run(5000);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(0));  // no channel heard
    CHECK(!r.fake.wifi.last.bssidSet);
}

// A pin on a later channel: the stronger access point on channel 3 is
// heard first, but the gathered scan's pin rule joins the pinned one on
// channel 11, not the first channel's.
TEST(network_split_scan_pin_on_a_later_channel) {
    AwakeRig r;
    r.air("Home", "password1", -50, 3);
    r.fake.wifi.air.back().bssid[5] = 0x40;
    r.air("Home", "password1", -60, 11);
    r.fake.wifi.air.back().bssid[5] = 0x24;
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(5000);
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:40\"");
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10:11:12:13:14:24\"").status, Status::Ok);
    r.run(5000);
    CHECK(r.net.connected());
    CHECK(r.fake.wifi.last.bssidSet);
    CHECK_EQ(r.fake.wifi.last.bssid[5], static_cast<uint8_t>(0x24));
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(11));  // the pinned one's, not the strongest's
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:24\"");
    CHECK_EQ(r.fake.wifi.scanned.size(), size_t(26));  // two gathered scans, no rescan
}

// Two access points on one channel: the driver, given a channel, takes the
// first it finds there, so Network asks for the strongest by its address.
TEST(network_split_scan_asks_for_the_strongest_access_point) {
    AwakeRig r;
    r.air("Home", "password1", -80, 6);
    r.fake.wifi.air.back().bssid[5] = 0x40;
    r.air("Home", "password1", -50, 6);
    r.fake.wifi.air.back().bssid[5] = 0x24;
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(5000);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(6));
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:24\"");
}

// A dense venue: the gather holds as many records as one all-channel scan
// (20, a heap's worth), the strongest, with the saved network and the pinned
// access point kept though every other is stronger.
TEST(network_split_scan_gather_is_bounded) {
    AwakeRig r;
    r.air("Home", "password1", -90, 1);
    r.fake.wifi.air.back().bssid[5] = 0xF0;
    r.air("Hidden", "password1", -91, 1);
    r.fake.wifi.air.back().bssid[5] = 0xF1;
    r.fake.wifi.air.back().hidden = true;
    for (uint8_t i = 0; i < 130; i++) {
        r.air("Venue", "x", static_cast<int8_t>(-80 + i / 10), static_cast<uint8_t>(1 + i / 10));
        r.fake.wifi.air.back().bssid[5] = i;
    }
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/network/wifi/networks",
                   "[{\"ssid\":\"Home\",\"password\":\"password1\"},"
                   "{\"ssid\":\"Hidden\",\"password\":\"password1\",\"bssid\":\"10:11:12:13:14:f1\"}]")
                 .status,
             Status::Ok);
    r.run(8000);
    CHECK(r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/ssid"), "\"Home\"");
    std::string aps = r.value("/sys/network/wifi/accessPoints");  // without the hidden one
    CHECK_EQ(at(aps, "18/ssid") != "<missing>", true);
    CHECK_EQ(at(aps, "19"), "<missing>");
    CHECK_EQ(at(aps, "0/ssid"), "\"Home\"");
    CHECK_EQ(at(aps, "18/channel"), "13");  // the strongest of the others
}

// The strongest access point refuses (a mesh that steers its load, a stale
// session): the round goes on to the network's next ones, as the driver
// does when it chooses, rather than ask the same one at every round.
TEST(network_split_scan_goes_on_to_the_next_access_point) {
    AwakeRig r;
    r.air("Home", "password1", -50, 1);
    r.fake.wifi.air.back().bssid[5] = 0x40;
    r.fake.wifi.air.back().full = true;
    r.air("Home", "password1", -60, 6);
    r.fake.wifi.air.back().bssid[5] = 0x41;
    r.fake.wifi.air.back().handshakeFails = 1000;
    r.air("Home", "password1", -70, 11);
    r.fake.wifi.air.back().bssid[5] = 0x24;
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(15000);
    CHECK(r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:24\"");
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(11));
}

// A round tries kApsPerRound of them at most, and an access point the user
// set stays the only one asked, and a round tries kApsPerRound at most.
TEST(network_next_access_point_bounds) {
    AwakeRig r;
    for (uint8_t i = 0; i < 6; i++) {
        r.air("Home", "password1", static_cast<int8_t>(-50 - i), 6);
        r.fake.wifi.air.back().bssid[5] = static_cast<uint8_t>(0x40 + i);
        r.fake.wifi.air.back().full = true;
    }
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(10000);
    CHECK_EQ(r.fake.wifi.connects, static_cast<int>(tesserkit::Network::kApsPerRound));
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10:11:12:13:14:41\"").status, Status::Ok);
    r.run(10000);
    CHECK_EQ(r.fake.wifi.connects, static_cast<int>(tesserkit::Network::kApsPerRound) + 1);
    CHECK_EQ(r.fake.wifi.last.bssid[5], static_cast<uint8_t>(0x41));
}

// Without such a service the driver chooses, over every channel, as before.
TEST(network_join_without_station_awake_leaves_the_channel_to_the_driver) {
    NetRig r;
    r.air("Home", "password1", -50, 11);
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(1000);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(0));
    CHECK(!r.fake.wifi.last.bssidSet);
}

// A disconnect while a gathered scan runs discards the partial gather:
// the round starts again from channel 1, and no attempt is made from the
// channels heard before the disconnect.
TEST(network_split_scan_disconnect_mid_scan) {
    AwakeRig r;
    r.air("Home", "password1", -50, 11);
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.fake.wifi.disconnected(tesserkit::StaReason::Other, 200);
    r.run(5000);
    CHECK(r.net.connected());
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK_EQ(r.fake.wifi.scanned.size(), size_t(14));  // one channel, then a fresh gather
    CHECK_EQ(r.fake.wifi.scanned[0], static_cast<uint8_t>(1));
    CHECK_EQ(r.fake.wifi.scanned[1], static_cast<uint8_t>(1));
    CHECK_EQ(r.fake.wifi.last.channel, static_cast<uint8_t>(11));
}

// A saved network the scan never hears (a hidden one) is tried by an
// all-channel attempt, but only every fourth split round: the other
// rounds end with the gathered scan, which is all that is deaf-free.
TEST(network_split_scan_unheard_network_tried_every_fourth_round) {
    AwakeRig r;
    r.net.defaultNetwork("Ghost", "password1");  // nothing in range
    CHECK(r.dev.begin());
    r.run(32000);
    CHECK_EQ(r.fake.wifi.scans, 65);     // five gathered scans of 13
    CHECK_EQ(r.fake.wifi.connects, 2);   // rounds 1 and 5 only
}

TEST(network_access_point_settings) {
    NetRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.fake.wifi.apStarts, 1);
    CHECK_EQ(r.set("/sys/network/ap/password", "\"short\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/network/ap", "{\"ssid\":\"Setup\",\"password\":\"longenough\",\"channel\":11}").status,
             Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.apStarts, 2);  // restarted with the new settings
    CHECK_EQ(r.fake.wifi.ap.ssid, "Setup");
    CHECK_EQ(r.fake.wifi.ap.password, "longenough");
    CHECK_EQ(r.fake.wifi.ap.channel, 11);
    CHECK_EQ(r.value("/sys/network/ap/password"), "null");
    CHECK_EQ(r.set("/sys/network/ap/channel", "14").status, Status::InvalidValue);
    // The form's patch is atomic: a bad password leaves the name as it was.
    CHECK_EQ(r.set("/sys/network/ap", "{\"ssid\":\"Other\",\"password\":\"short\"}").status, Status::InvalidValue);
    CHECK_EQ(r.value("/sys/network/ap/ssid"), "\"Setup\"");
    rig::Reply s = r.schema("/sys/network/ap");
    CHECK_EQ(at(s.body, "ui/form"), "true");
    CHECK_EQ(at(s.body, "children/password/secret"), "true");
}

TEST(network_access_point_password_in_secure_mode) {
    // With an admin account and no password set, the access point gets one
    // of its own: made once, readable by admins, kept across restarts of
    // the access point; a password set wins; open again without the admin.
    NetRig r;
    tesserkit::Auth auth{r.dev};
    auth.defaultAdmin("admin", "secret-pass");
    CHECK(r.dev.begin());
    // Up with its password from the start, though Network starts before
    // Auth: secure mode is set as the settings load.
    CHECK(r.fake.wifi.apUp);  // recovery: no network yet
    CHECK_EQ(r.fake.wifi.apStarts, 1);
    std::string made = r.fake.wifi.ap.password;
    CHECK_EQ(made.size(), 12u);
    r.settle();
    CHECK(r.dev.secure());
    CHECK_EQ(r.fake.wifi.apStarts, 1);  // not restarted
    CHECK_EQ(r.fake.wifi.ap.password, made);
    CHECK_EQ(r.value("/sys/network/ap/securePassword"), "\"" + made + "\"");
    CHECK_EQ(r.value("/sys/network/ap/password"), "null");  // the setting is still empty
    CHECK_EQ(r.set("/sys/network/ap/password", "\"chosen-one\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.ap.password, "chosen-one");
    CHECK_EQ(r.set("/sys/network/ap/password", "\"\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.ap.password, made);  // the same one again
    CHECK_EQ(r.set("/sys/auth/users", "[]").status, Status::Ok);  // no admin: open mode
    r.settle();
    CHECK(!r.dev.secure());
    CHECK(r.fake.wifi.apUp);
    CHECK_EQ(r.fake.wifi.ap.password, "");
    CHECK_EQ(r.set("/sys/auth/users", R"([{"name":"ada","password":"secret-pass","role":"admin"}])").status,
             Status::Ok);
    CHECK(rig::drainBackground());  // closed once the password is hashed
    r.settle();
    CHECK_EQ(r.fake.wifi.ap.password, made);  // kept for this device
    CHECK_EQ(r.get("/sys/network/ap/securePassword", tesser::Query(), false).status,
             Status::Unauthorized);  // admins only
    CHECK(r.dev.api().persistedState().find(made) == std::string::npos);  // this device's, not in backups
}

TEST(network_access_point_modes) {
    NetRig r;
    r.air("Home", "pw");
    r.net.defaultNetwork("Home", "pw").apMode(tesserkit::ApMode::Always);
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
    CHECK(r.fake.wifi.apUp);
    CHECK(!r.fake.wifi.captive);  // the station is joined: no portal
    r.run(60000);
    CHECK(r.fake.wifi.apUp);
    CHECK_EQ(r.set("/sys/network/ap/mode", "\"never\"").status, Status::Ok);
    r.settle();
    CHECK(!r.fake.wifi.apUp);
    r.fake.wifi.air.clear();
    r.fake.wifi.drop();
    r.run(60000);
    CHECK(!r.fake.wifi.apUp);  // never, even offline
    CHECK_EQ(r.set("/sys/network/wifi/networks", "[]").status, Status::Ok);
    r.settle();
    CHECK(r.fake.wifi.apUp);  // ...except in recovery
}

TEST(network_hostname_and_mdns) {
    NetRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/network/hostname", "\"-bad\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/network/hostname", "\"helio-2\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.dev.hostname(), "helio-2");
    CHECK_EQ(r.fake.wifi.hostnameSet, "helio-2");
    CHECK_EQ(r.fake.mdns.host, "helio-2");
    CHECK_EQ(r.set("/sys/network/mdns", "false").status, Status::Ok);
    r.settle();
    CHECK(!r.fake.mdns.on);
}

TEST(network_hostname_follows_the_name) {
    NetRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.value("/sys/network/hostname"), "\"\"");
    CHECK_EQ(at(r.schema("/sys/network/hostname").body, "ui/perNode"), "true");  // not applied to all
    CHECK_EQ(r.fake.mdns.host, "test-device-a67c");
    CHECK_EQ(r.value("/sys/network/host"), "\"test-device-a67c\"");  // the one in use
    CHECK_EQ(r.set("/sys/network/host", "\"x\"").status, Status::ReadOnly);
    CHECK_EQ(r.set("/sys/name", "\"Stage left\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.hostnameSet, "stage-left");
    CHECK_EQ(r.fake.mdns.host, "stage-left");
    // A hostname set wins over the name, until it is emptied.
    CHECK_EQ(r.set("/sys/network/hostname", "\"rig-7\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.mdns.host, "rig-7");
    CHECK_EQ(r.value("/sys/network/host"), "\"rig-7\"");
    CHECK_EQ(r.set("/sys/name", "\"Stage right\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.mdns.host, "rig-7");
    CHECK_EQ(r.set("/sys/network/hostname", "\"\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.hostnameSet, "stage-right");
    CHECK_EQ(r.fake.mdns.host, "stage-right");
}

TEST(network_hostname_migrates) {
    // Settings version 1 stored the hostname itself: one equal to the
    // default is dropped, so it follows the name; another is the user's.
    for (const char* stored : {"test-device-a67c", "rig-7"}) {
        NetRig r;
        r.storage.records["@version"] = "1";
        r.storage.records["sys"] = std::string("{\"network\":{\"hostname\":\"") + stored + "\"}}";
        CHECK(r.dev.begin());
        bool user = std::string(stored) == "rig-7";
        CHECK_EQ(r.value("/sys/network/hostname"), user ? "\"rig-7\"" : "\"\"");
        CHECK_EQ(r.set("/sys/name", "\"Porch\"").status, Status::Ok);
        CHECK_EQ(r.dev.hostname(), user ? "rig-7" : "porch");
    }
}

TEST(network_access_levels) {
    NetRig r;
    r.net.defaultNetwork("Home", "pw");
    CHECK(r.dev.begin());
    CHECK_EQ(r.request(r.anon, rig::Op::Get, "/sys/network/wifi/networks").status, Status::Unauthorized);
    rig::Reply w = r.request(r.anon, rig::Op::Get, "/sys/network/wifi");
    CHECK_EQ(w.status, Status::Ok);
    CHECK_EQ(at(w.body, "networks"), "<missing>");
    CHECK_EQ(r.request(r.anon, rig::Op::Set, "/sys/network/mdns", "false").status, Status::Unauthorized);
    rig::Reply s = r.schema("/sys/network");
    CHECK_EQ(at(s.body, "access"), "\"admin\"");
}

TEST(network_settings_persist) {
    std::map<std::string, std::string> saved;
    {
        NetRig r;
        CHECK(r.dev.begin());
        r.set("/sys/network/wifi/networks", "[{\"ssid\":\"Home\",\"password\":\"secret-pw\"}]");
        r.set("/sys/network/hostname", "\"kept\"");
        r.run(2500);
        saved = r.storage.records;
    }
    NetRig r;
    r.air("Home", "secret-pw");
    r.storage.records = saved;
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.dev.hostname(), "kept");
    CHECK_EQ(r.fake.wifi.hostnameSet, "kept");
}

TEST(network_ipv4_parsing) {
    uint32_t ip = 0;
    CHECK(tesserkit::parseIpv4("192.168.1.255", ip));
    CHECK_EQ(ip, 0xC0A801FFu);
    CHECK(!tesserkit::parseIpv4("192.168.1", ip));
    CHECK(!tesserkit::parseIpv4("192.168.1.256", ip));
    CHECK(!tesserkit::parseIpv4("1.2.3.4.5", ip));
    CHECK(!tesserkit::parseIpv4("1.2.3.0004", ip));
    CHECK(!tesserkit::parseIpv4("", ip));
    CHECK_EQ(tesserkit::formatIpv4(0x0A000001), "10.0.0.1");
}

TEST(network_mac_text) {
    uint8_t mac[6];
    CHECK(tesserkit::parseMac("10:52:1C:75:f3:7c", mac));
    CHECK_EQ(mac[0], 0x10);
    CHECK_EQ(mac[1], 0x52);
    CHECK_EQ(mac[2], 0x1C);
    CHECK_EQ(mac[3], 0x75);
    CHECK_EQ(mac[4], 0xF3);
    CHECK_EQ(mac[5], 0x7C);
    CHECK(!tesserkit::parseMac("10:52:1c:75:f3", mac));
    CHECK(!tesserkit::parseMac("10:52:1c:75:f3:7c:00", mac));
    CHECK(!tesserkit::parseMac("10-52-1c-75-f3-7c", mac));
    CHECK(!tesserkit::parseMac("10:52:1c:75:f3:7g", mac));
    // The bare form, too (Leo, 2026-12-19: both forms everywhere): 12 hex
    // digits, either case, and nothing else but those two lengths.
    CHECK(tesserkit::parseMac("10521c75f37c", mac));
    CHECK_EQ(mac[0], 0x10);
    CHECK_EQ(mac[5], 0x7C);
    CHECK(tesserkit::parseMac("10521C75F37C", mac));
    CHECK_EQ(mac[3], 0x75);
    CHECK(!tesserkit::parseMac("10521c75f37", mac));
    CHECK(!tesserkit::parseMac("10521c75f37c1", mac));
    CHECK(!tesserkit::parseMac("10521c75f3:7", mac));
    CHECK_EQ(tesserkit::formatMac(mac), "10:52:1c:75:f3:7c");
}

TEST(network_joining_is_an_event) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    rig::Events ev(r, "/sys/network/wifi/joined");
    CHECK_EQ(at(r.schema("/sys/network/wifi/joined").body, "ui/toast"), "\"ok\"");
    r.settle();
    CHECK(r.net.connected());
    // With the address clients on the access point must follow.
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"192.168.1.50 on Home\"");
    r.fake.wifi.drop();
    r.settle();
    CHECK_EQ(ev.take().size(), size_t(1));
}

TEST(network_station_mode_without_ethernet) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    CHECK_EQ(r.value("/sys/network/wifi/mode"), "\"always\"");
    CHECK_EQ(at(r.schema("/sys/network/wifi/mode").body, "ui/labels"), "\"On,Off\"");
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"fallback\"").status, Status::InvalidValue);
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"never\"").status, Status::Ok);
    r.settle();
    CHECK(!r.net.connected());
    r.run(tesserkit::Network::kApFallbackMs + 100);
    CHECK(r.fake.wifi.apUp);  // its own network, offline
}

// Boot with wifi/mode already "never": the station never joins, so the
// access point must come up as the fallback after kApFallbackMs, as it
// does when the mode is switched to "never" while running (the case
// above). On s3-1 it did not appear after a reset, unlike after a
// disconnect.
TEST(network_ap_fallback_at_boot_with_mode_never) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.net.stationMode(tesserkit::StationMode::Never);
    CHECK(r.dev.begin());
    CHECK_EQ(r.value("/sys/network/wifi/mode"), "\"never\"");
    CHECK(!r.net.connected());  // never joined, from the boot
    CHECK(!r.fake.wifi.apUp);   // the fallback waits its time
    r.run(tesserkit::Network::kApFallbackMs + 100);
    CHECK(!r.net.connected());
    CHECK(r.fake.wifi.apUp);  // its own network, offline
    CHECK(r.fake.wifi.captive);
}

// When the platform refuses to start the access point, Network::startAp
// must say so (WARN) instead of failing silently, and must not claim the
// access point is up. The fallback retries on later ticks.
TEST(network_ap_start_failure_is_logged) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.net.stationMode(tesserkit::StationMode::Never);
    CHECK(r.dev.begin());
    r.fake.wifi.failStartAp = true;
    r.run(tesserkit::Network::kApFallbackMs + 100);
    CHECK(!r.net.connected());
    CHECK(!r.fake.wifi.apUp);  // a refused start is not claimed as up
    r.run(3 * tesserkit::Network::kApRetryMs);
    int warnings = 0;
    for (const std::string& line : r.recentLines())
        if (line.find("didn't start") != std::string::npos) warnings++;
    CHECK_EQ(warnings, 1);  // once, not at every retry
    r.fake.wifi.failStartAp = false;
    r.run(tesserkit::Network::kApRetryMs + 100);
    CHECK(r.fake.wifi.apUp);  // the retry brings it up
}

// So it is while the station waits between two rounds, where the access
// point may move to the channel of a saved network.
TEST(network_ap_refused_is_not_retried_every_tick) {
    NetRig r;
    r.net.defaultNetwork("Home", "password1");  // not there
    CHECK(r.dev.begin());
    r.fake.wifi.failStartAp = true;
    r.run(tesserkit::Network::kApFallbackMs + 100);
    int before = r.fake.wifi.apRefusals;
    CHECK(before > 0);
    r.run(20 * tesserkit::Network::kApRetryMs);
    CHECK(r.fake.wifi.apRefusals - before <= 20);
}

// An access point stopped for new settings that isn't wanted any more by
// then: nobody is on it, and its address is gone.
TEST(network_ap_stopped_for_settings_leaves_nothing) {
    NetRig r;
    r.air("Home", "password1");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.fake.wifi.apUp);
    r.fake.wifi.apStations(1);
    r.settle();
    CHECK_EQ(r.value("/sys/network/ap/status/clients"), "1");
    CHECK_EQ(r.set("/sys/network/wifi/networks", "[{\"ssid\":\"Home\",\"password\":\"password1\"}]").status, Status::Ok);
    r.run(2000);
    CHECK(r.net.connected());
    CHECK(r.fake.wifi.apUp);  // lingers
    CHECK_EQ(r.set("/sys/network/ap/ssid", "\"Other\"").status, Status::Ok);
    r.run(2000);
    CHECK(!r.fake.wifi.apUp);
    CHECK_EQ(r.value("/sys/network/ap/status/clients"), "0");
    CHECK_EQ(r.value("/sys/network/ap/status/ip"), "\"\"");
}

// The retry's wait compares times that wrap: with nothing refused, a device
// up for more than 24.8 days (2^31 ms) still opens its access point.
TEST(network_ap_fallback_after_weeks_up) {
    NetRig r;
    r.fake.core.now = 0x90000000;
    r.net.stationMode(tesserkit::StationMode::Never);
    CHECK(r.dev.begin());
    r.run(tesserkit::Network::kApFallbackMs + 100);
    CHECK(r.fake.wifi.apUp);
}

TEST(network_power_save) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    CHECK_EQ(r.value("/sys/network/wifi/powerSave"), "\"min\"");
    CHECK(r.fake.wifi.ps == tesserkit::PowerSave::Min);  // set at start
    CHECK_EQ(r.set("/sys/network/wifi/powerSave", "\"none\"").status, Status::Ok);
    r.settle();
    CHECK(r.fake.wifi.ps == tesserkit::PowerSave::None);
    CHECK(r.net.connected());  // the station isn't disturbed
    int sets = r.fake.wifi.psSets;
    r.run(1000);
    CHECK_EQ(r.fake.wifi.psSets, sets);  // applied once
    CHECK_EQ(r.set("/sys/network/wifi/powerSave", "\"off\"").status, Status::InvalidValue);

    NetRig d;
    d.net.powerSave(tesserkit::PowerSave::None);  // factory default
    CHECK(d.dev.begin());
    CHECK_EQ(d.value("/sys/network/wifi/powerSave"), "\"none\"");
    CHECK(d.fake.wifi.ps == tesserkit::PowerSave::None);
}

TEST(network_station_says_why) {
    NetRig r;
    CHECK(r.dev.begin());
    r.step();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"no network saved\"");
    rig::Events ev(r, "/sys/network/wifi/failed");
    CHECK_EQ(at(r.schema("/sys/network/wifi/failed").body, "ui/toast"), "\"warn\"");

    r.air("Home", "right-password");
    CHECK_EQ(r.set("/sys/network/wifi/networks", "[{\"ssid\":\"Home\",\"password\":\"wrong-password\"}]").status,
             Status::Ok);
    r.settle();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"\\\"Home\\\": handshake failed (reason 15); retrying\"");
    r.run(10000);  // more rounds, the same failure: told once
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": handshake failed (reason 15)\"");

    // Another failure is news.
    r.fake.wifi.air.clear();
    r.run(35000);
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"\\\"Home\\\": not found (reason 201); retrying\"");
    got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": not found (reason 201)\"");

    // Fixed: joined, and a later failure is told again.
    r.air("Home", "right-password");
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/password", "\"right-password\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"connected on channel 6\"");
}

TEST(network_lost_disconnection_is_caught_up) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
    int connects = r.fake.wifi.connects;
    tesserkit::EventSink sink = r.fake.wifi.sink;
    lossy(r.fake.wifi.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::StaDisconnected; });
    r.fake.wifi.air.clear();  // the router goes
    r.fake.wifi.drop();       // its StaDisconnected lost
    r.fake.wifi.sink = sink;
    r.run(tesserkit::Network::kPollMs + 500);
    CHECK(!r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/connected"), "false");
    CHECK_EQ(r.dev.state(), State::Connecting);
    CHECK(r.fake.wifi.connects > connects);  // trying again
    r.air("Home", "password1");  // back: joined at a retry
    r.run(10000);
    CHECK(r.net.connected());
    CHECK_EQ(r.dev.state(), State::Online);
}

TEST(network_lost_address_event_is_caught_up) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.wifi.dhcpSilent = true;
    CHECK(r.dev.begin());
    r.settle();
    CHECK(!r.net.connected());
    lossy(r.fake.wifi.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::StaGotIp; });
    r.fake.wifi.giveAddress();  // StaGotIp lost
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK(r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/ip"), "\"192.168.1.50\"");
}

TEST(network_access_point_clients_are_read_back) {
    NetRig r;  // no network saved: the access point is up
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.fake.wifi.apUp);
    lossy(r.fake.wifi.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::ApClients; });
    r.fake.wifi.apStations(1);
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK_EQ(r.value("/sys/network/ap/status/clients"), "1");
    r.fake.wifi.apStations(0);
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK_EQ(r.value("/sys/network/ap/status/clients"), "0");
}

// A burst of MQTT messages fills the queue while the task stalls: the
// station's disconnection still gets through at once, not at the next poll.
TEST(network_event_gets_through_an_mqtt_flood) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
    for (int i = 0; i < 64; i++) {
        tesserkit::Event m;
        m.type = Event::Type::MqttMessage;
        m.value = 1;
        m.text = "tesser/x/led/on/set";
        m.data = "true";
        r.dev.post(m);
    }
    // The platform still says joined (linked): only the event can tell.
    r.fake.wifi.disconnected(tesserkit::StaReason::Other, 200);
    r.step();
    CHECK(!r.net.connected());
    r.settle();
    CHECK(r.net.connected());  // joined again
}

// The platform's reasons, in words; the rest by its own code.
TEST(network_station_failure_by_the_platforms_code) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.wifi.connectSilent = true;
    CHECK(r.dev.begin());
    r.step();
    r.fake.wifi.disconnected(tesserkit::StaReason::Other, 3);
    r.step();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"\\\"Home\\\": failed (reason 3); retrying\"");
}

// The platform's code rides along with the reason in words: the handshake
// family (a wrong key, the access point's stale session of the station's
// MAC, memory) reads "handshake failed", and the card that asked for the
// raw code (hil-wifi-auth-on-boot, HIL 2026-12-02) finds it in the serial
// line and in the failed event.
TEST(network_station_failure_keeps_the_platforms_code) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.wifi.connectSilent = true;
    CHECK(r.dev.begin());
    r.step();  // joining
    rig::Events ev(r, "/sys/network/wifi/failed");
    r.fake.wifi.disconnected(tesserkit::StaReason::Handshake, 15);  // 4-way handshake timeout
    r.step();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"),
             "\"\\\"Home\\\": handshake failed (reason 15); retrying\"");
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": handshake failed (reason 15)\"");

    // A new reason is news again, with its own code.
    r.run(1200);  // the next attempt, after its 1 s backoff: joining again
    r.fake.wifi.disconnected(tesserkit::StaReason::NotFound, 201);
    r.step();
    got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": not found (reason 201)\"");

    r.run(2200);  // after the 2 s backoff
    r.fake.wifi.disconnected(tesserkit::StaReason::Refused, 205);
    r.step();
    got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": refused the connection (reason 205)\"");
}

// The handshake family gets its own words (Leo, 2026-12-19): ESP-IDF's
// {2, 14, 15, 202, 204} read "wrong password?" today — the access point's
// stale session of the station's MAC after a hard restart, or memory, is
// not a wrong key, and the state and the failed event should say so.
TEST(network_handshake_family_has_its_own_words) {
    NetRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.wifi.connectSilent = true;
    CHECK(r.dev.begin());
    r.step();  // joining
    rig::Events ev(r, "/sys/network/wifi/failed");
    r.fake.wifi.disconnected(tesserkit::StaReason::Handshake, 202);  // AUTH_FAIL: the stale session
    r.step();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"\\\"Home\\\": handshake failed (reason 202); retrying\"");
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"Couldn't join \\\"Home\\\": handshake failed (reason 202)\"");
}

// Events are handled after the device's round read the clock, and a busy
// task (a gateway's) handles them a few milliseconds later: a time Network
// stamped from the clock then was ahead of the next tick's, `now - then`
// wrapped, and every attempt timed out "no address (DHCP)" as it
// associated (Gledopto ce48 as a peer, 2026-10-21).
TEST(network_event_times_are_the_rounds) {
    struct Slow : tesserkit::Service {
        fake::Platform& fake;
        Slow(tesserkit::Device& d, fake::Platform& f) : Service(d, "slow"), fake(f) {}
        void describe(tesser::Object&) override {}

    protected:
        void event(const tesserkit::Event&) override { fake.core.now += 3; }  // each event takes 3 ms
    };
    rig::Rig r;
    Slow slow{r.dev, r.fake};  // before Network: its events come later in the round
    tesserkit::Network net{r.dev};
    fake::Air a;
    a.ssid = "Home";
    a.password = "password1";
    r.fake.wifi.air.push_back(a);
    net.defaultNetwork("Home", "password1");
    r.fake.wifi.dhcpSilent = true;  // associated, the address late
    CHECK(r.dev.begin());
    r.run(3000);
    CHECK_EQ(r.fake.wifi.connects, 1);  // still waiting for its address, not failed and tried again
    r.fake.wifi.giveAddress();
    r.run(1000);
    CHECK(net.connected());
}

// --- The access point's max connections --------------------------------------

TEST(network_access_point_max_connections) {
    NetRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.fake.wifi.ap.maxConnections, 4);  // the default
    CHECK_EQ(r.set("/sys/network/ap/maxConnections", "8").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.apStarts, 2);  // restarted with the new settings
    CHECK_EQ(r.fake.wifi.ap.maxConnections, 8);
    // The range: 1 to 10.
    CHECK_EQ(r.set("/sys/network/ap/maxConnections", "0").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/network/ap/maxConnections", "11").status, Status::InvalidValue);
    CHECK_EQ(r.value("/sys/network/ap/maxConnections"), "8");
}

// --- A full access point, and the fallback's channel --------------------------

// A phone's hotspot takes about 5 stations: the others find it full, say so,
// and try again every 2 min rather than scanning every channel each 30 s;
// their access points come up where the hotspot is, so the nodes that joined
// it reach them over ESP-NOW (Leo's fleet on an iPhone, 2026-12-18).
TEST(network_full_access_point) {
    NetRig r;
    r.air("Phone", "pw", -55, 6);
    r.fake.wifi.air.back().full = true;
    r.net.defaultNetwork("Phone", "pw");
    CHECK(r.dev.begin());
    r.run(16000);
    CHECK_EQ(r.fake.wifi.connects, 1);
    CHECK_EQ(r.value("/sys/network/wifi/status/state"),
             "\"\\\"Phone\\\": access point full (reason 5); retrying every 2 min\"");
    CHECK(r.fake.wifi.apUp);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 6);  // not its own channel, 1
    CHECK_EQ(r.value("/sys/network/ap/status/channel"), "6");
    r.run(100000);
    CHECK_EQ(r.fake.wifi.connects, 1);  // still waiting
    r.run(6000);
    CHECK_EQ(r.fake.wifi.connects, 2);  // 2 min after the first round
    // A place frees up: joined at the next round.
    r.fake.wifi.air.back().full = false;
    r.run(121000);
    CHECK(r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"connected on channel 6\"");
}

// An access point already up moves to where a saved network is heard, but
// only while nobody is on it; and it stays there when the network goes.
TEST(network_access_point_moves_to_the_heard_channel) {
    NetRig r;
    r.net.defaultNetwork("Phone", "pw");  // not in range yet
    CHECK(r.dev.begin());
    r.run(16000);
    CHECK(r.fake.wifi.apUp);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 1);  // its own: nothing heard
    r.fake.wifi.apStations(1);  // a phone on it
    r.air("Phone", "pw", -55, 6);
    r.fake.wifi.air.back().full = true;
    r.run(40000);  // a round heard the hotspot, full
    CHECK(!r.net.connected());
    CHECK_EQ(r.fake.wifi.apStarts, 1);  // the phone isn't cut off
    CHECK_EQ(int(r.fake.wifi.ap.channel), 1);
    r.fake.wifi.apStations(0);
    r.run(100);
    CHECK_EQ(r.fake.wifi.apStarts, 2);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 6);
    CHECK_EQ(r.value("/sys/network/ap/status/channel"), "6");
    // The hotspot goes: the access point stays where the field is.
    r.fake.wifi.air.clear();
    r.run(200000);
    CHECK_EQ(r.fake.wifi.apStarts, 2);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 6);
}

// Two saved networks on different channels, of about the same strength,
// don't move the access point at each scan.
TEST(network_access_point_channel_doesnt_flap) {
    NetRig r;
    r.air("A", "pw", -60, 6);
    r.fake.wifi.air.back().full = true;
    r.air("B", "pw", -61, 11);
    r.fake.wifi.air.back().full = true;
    r.net.defaultNetwork("A", "pw").defaultNetwork("B", "pw");
    CHECK(r.dev.begin());
    r.run(16000);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 6);
    // B now a little stronger: A is still heard on 6, so it stays.
    r.fake.wifi.air[1].rssi = -58;
    r.run(250000);
    CHECK_EQ(r.fake.wifi.apStarts, 1);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 6);
}

// With no saved network heard, the access point's own channel.
TEST(network_access_point_channel_setting_without_a_heard_network) {
    NetRig r;
    r.net.defaultNetwork("Home", "pw").apChannel(11);  // not in range
    CHECK(r.dev.begin());
    r.run(16000);
    CHECK_EQ(int(r.fake.wifi.ap.channel), 11);
}

// --- The Wi-Fi status: the driver's transmit power ----------------------------

TEST(network_wifi_status_shows_the_driver_tx_power) {
    NetRig r;
    r.net.txPower(12);  // the factory default, applied at boot
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.value("/sys/network/wifi/status/txPower"), "12");
}

}  // namespace network_cases
