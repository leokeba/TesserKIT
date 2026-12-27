// Network (docs/DESIGN.md section 5.2): the Ethernet cases: the boards,
// static addresses, the IP stack's DNS list and the routes.
#pragma once

#include <map>

#include "network_rig.h"

namespace network_cases {

TEST(network_ethernet_board_and_tree) {
    EthRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.fake.ethernet.begins, 1);
    CHECK(r.fake.ethernet.board.phy == tesserkit::EthernetBoard::Phy::Lan8720);
    CHECK_EQ(r.fake.ethernet.board.address, 1);
    CHECK_EQ(r.fake.ethernet.board.mdio, 33);
    CHECK_EQ(r.fake.ethernet.board.power, 5);
    CHECK_EQ(r.fake.ethernet.hostnameSet, "test-device-a67c");
    CHECK(!r.fake.ethernet.ip.staticIp);
    r.step();
    CHECK_EQ(r.value("/sys/network/ethernet/status"),
             "{\"state\":\"no cable\",\"link\":false,\"connected\":false,\"ip\":\"\",\"speed\":0,"
             "\"mac\":\"e0:e1:e2:e3:e4:e5\"}");
    CHECK_EQ(at(r.schema("/sys/network/ethernet/joined").body, "ui/toast"), "\"ok\"");
    // Before Wi-Fi, which it is preferred to.
    std::string net = r.schema("/sys/network").body;
    CHECK(net.find("\"ethernet\":{") < net.find("\"wifi\":{"));
    r.set("/sys/network/hostname", "\"stage-left\"");
    r.settle();
    CHECK_EQ(r.fake.ethernet.hostnameSet, "stage-left");
}

TEST(network_without_ethernet_has_no_tree) {
    NetRig r;  // no board declared
    CHECK(r.dev.begin());
    CHECK_EQ(r.get("/sys/network/ethernet").status, Status::NotFound);
    CHECK_EQ(r.fake.ethernet.begins, 0);

    NetRig chip;  // declared, on a chip without the MAC
    chip.dev.platform().ethernet = nullptr;
    chip.net.ethernet(tesserkit::boards::gledopto());
    CHECK(chip.dev.begin());
    CHECK_EQ(chip.get("/sys/network/ethernet").status, Status::NotFound);
    chip.settle();
    CHECK(chip.fake.wifi.apUp);  // recovery as without Ethernet
}

TEST(network_ethernet_board_chosen_after_load) {
    std::map<std::string, std::string> saved;
    {
        ChosenEthRig r;  // nothing stored: no board
        CHECK(r.dev.begin());
        CHECK_EQ(r.chosen, 1);
        CHECK_EQ(r.fake.ethernet.begins, 0);
        r.step();
        CHECK_EQ(at(r.value("/sys/network/ethernet/status"), "state"), "\"no board\"");
        r.settle();
        CHECK(r.fake.wifi.apUp);  // as without Ethernet
        CHECK_EQ(r.set("/board/preset", "\"wt32-eth01\"").status, Status::Ok);
        r.run(2500);
        saved = r.storage.records;
    }
    ChosenEthRig r;  // the next boot, with the preset stored
    r.storage.records = saved;
    CHECK(r.dev.begin());
    CHECK_EQ(r.chosen, 1);
    CHECK_EQ(r.fake.ethernet.begins, 1);
    CHECK_EQ(r.fake.ethernet.board.power, 16);  // the WT32-ETH01's
    r.step();
    CHECK_EQ(at(r.value("/sys/network/ethernet/status"), "state"), "\"no cable\"");
}

// A W5500 module on SPI: the same tree, its wiring handed to the platform.
TEST(network_ethernet_w5500_board) {
    NetRig r;
    r.net.ethernet(tesserkit::boards::w5500(7, 8, 9, 44, 43));
    CHECK(r.dev.begin());
    const tesserkit::EthernetBoard& b = r.fake.ethernet.board;
    CHECK(b.spi());
    CHECK(b.phy == tesserkit::EthernetBoard::Phy::W5500);
    CHECK_EQ(b.sck, 7);
    CHECK_EQ(b.miso, 8);
    CHECK_EQ(b.mosi, 9);
    CHECK_EQ(b.cs, 44);
    CHECK_EQ(b.irq, 43);
    CHECK_EQ(b.reset, -1);
    CHECK_EQ(b.spiMhz, 20);
    CHECK(!tesserkit::boards::gledopto().spi());
    CHECK_EQ(tesserkit::boards::w5500(7, 8, 9, 2).irq, -1);  // polled
    r.step();
    CHECK_EQ(at(r.value("/sys/network/ethernet/status"), "state"), "\"no cable\"");
    r.fake.ethernet.plug();
    r.run(10000);
    CHECK(r.net.ethernetConnected());
}

TEST(network_ethernet_is_preferred) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    rig::Events ev(r, "/sys/network/ethernet/joined");
    r.fake.ethernet.plug();
    r.run(10000);
    CHECK(r.net.ethernetConnected());
    CHECK_EQ(r.fake.wifi.connects, 0);  // the station waited for the cable, then kept away
    CHECK_EQ(r.dev.state(), State::Online);
    CHECK_EQ(r.dev.address(), 0xC0A8013Cu);
    CHECK(memcmp(r.dev.addressMac(), r.fake.ethernet.state.mac, 6) == 0);
    CHECK(!r.fake.wifi.apUp);
    std::string st = r.value("/sys/network/ethernet/status");
    CHECK_EQ(at(st, "link"), "true");
    CHECK_EQ(at(st, "connected"), "true");
    CHECK_EQ(at(st, "ip"), "\"192.168.1.60\"");
    CHECK_EQ(at(st, "speed"), "100");
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"192.168.1.60 on Ethernet\"");
    // System's index shows the connection in one line.
    CHECK_EQ(at(r.schema("/sys/network").body, "ui/summary"), "\"connection\"");
    CHECK_EQ(r.value("/sys/network/connection"), "\"Ethernet, 192.168.1.60\"");

    // Unplugged: Wi-Fi takes over at once.
    r.fake.ethernet.unplug();
    r.settle();
    CHECK(!r.net.ethernetConnected());
    CHECK(r.net.connected());
    CHECK_EQ(r.dev.state(), State::Online);
    CHECK_EQ(r.dev.address(), 0xC0A80132u);
    CHECK(memcmp(r.dev.addressMac(), r.dev.info().mac, 6) == 0);
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"\"");
    CHECK_EQ(r.value("/sys/network/connection"), "\"Wi-Fi Home (channel 6), 192.168.1.50\"");

    // Plugged again: the station leaves.
    r.fake.ethernet.plug();
    r.settle();
    CHECK(r.net.ethernetConnected());
    CHECK(!r.net.connected());
    CHECK(!r.fake.wifi.linked);
    CHECK_EQ(r.value("/sys/network/wifi/status/connected"), "false");
    CHECK_EQ(r.dev.address(), 0xC0A8013Cu);
    r.run(60000);
    CHECK(!r.fake.wifi.linked);
    CHECK_EQ(r.fake.wifi.connects, 1);
}

TEST(network_ethernet_without_cable_waits_then_wifi) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(tesserkit::Network::kEthWaitMs - 200);
    CHECK_EQ(r.fake.wifi.scans, 0);
    CHECK_EQ(r.dev.state(), State::Connecting);
    r.run(400);
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.dev.state(), State::Online);
}

// The wait for the cable ends once: 24.8 days (2^31 ms) after it, a station
// that lost its network still looks for it.
TEST(network_station_rejoins_after_weeks_without_a_cable) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(tesserkit::Network::kEthWaitMs + 1000);
    CHECK(r.net.connected());
    r.fake.core.now += 0x90000000;
    r.settle();
    CHECK(r.net.connected());
    r.fake.wifi.drop();
    r.run(5000);
    CHECK(r.net.connected());
}

TEST(network_ethernet_link_without_dhcp_lets_wifi_in) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.ethernet.dhcp = false;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(tesserkit::Network::kEthWaitMs + 500);
    CHECK(r.net.connected());
    CHECK(!r.net.ethernetConnected());
    CHECK_EQ(r.value("/sys/network/ethernet/status/link"), "true");
    // The lease comes late: Ethernet takes over.
    r.fake.ethernet.dhcp = true;
    r.fake.ethernet.address(r.fake.ethernet.ip);
    r.settle();
    CHECK(r.net.ethernetConnected());
    CHECK(!r.net.connected());
}

TEST(network_ethernet_unplugged_before_its_address) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.ethernet.dhcp = false;
    CHECK(r.dev.begin());
    r.run(3000);
    r.fake.ethernet.plug();  // the station's wait starts again
    r.run(1000);
    CHECK_EQ(r.fake.wifi.scans, 0);
    r.fake.ethernet.unplug();  // nothing to wait for
    r.settle();
    CHECK(r.net.connected());
}

TEST(network_ethernet_recovery_access_point) {
    EthRig r;  // no Wi-Fi network saved, no cable
    CHECK(r.dev.begin());
    r.settle();
    CHECK(!r.fake.wifi.apUp);  // the cable gets the fallback's time first
    CHECK_EQ(r.dev.state(), State::Provisioning);
    CHECK_EQ(r.dev.address(), 0u);
    r.run(tesserkit::Network::kApFallbackMs);
    CHECK(r.fake.wifi.apUp);
    CHECK(r.fake.wifi.captive);
    CHECK_EQ(r.dev.address(), 0xC0A80401u);
    CHECK_EQ(r.fake.wifi.scans, 0);

    r.fake.ethernet.plug();
    r.settle();
    CHECK_EQ(r.dev.state(), State::Online);
    CHECK(!r.fake.wifi.captive);
    CHECK(r.fake.wifi.apUp);  // for clients to follow the new address
    r.run(tesserkit::Network::kApLingerMs);
    CHECK(!r.fake.wifi.apUp);

    // Unplugged: offline, and the access point back after the fallback's time.
    r.fake.ethernet.unplug();
    r.settle();
    CHECK_EQ(r.dev.state(), State::Provisioning);
    r.run(tesserkit::Network::kApFallbackMs);
    CHECK(r.fake.wifi.apUp);
}

TEST(network_ethernet_static_address) {
    EthRig r;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.settle();
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"192.168.1.60\"");
    CHECK_EQ(r.set("/sys/network/ethernet/static/gateway", "\"10.0.0\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/network/ethernet/static", "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"gateway\":\"10.0.0.1\"}")
                 .status,
             Status::Ok);
    r.settle();
    CHECK(r.fake.ethernet.ip.staticIp);
    CHECK_EQ(r.fake.ethernet.ip.ip, 0x0A000007u);
    CHECK_EQ(r.fake.ethernet.ip.mask, 0xFFFFFF00u);
    CHECK_EQ(r.fake.ethernet.ip.dns, 0x0A000001u);
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"10.0.0.7\"");
    CHECK_EQ(r.dev.address(), 0x0A000007u);
    CHECK_EQ(at(r.schema("/sys/network/ethernet/static").body, "ui/form"), "true");
    CHECK_EQ(r.request(r.anon, rig::Op::Set, "/sys/network/ethernet/static/enabled", "false").status,
             Status::Unauthorized);

    // Persisted, and applied from the start.
    r.run(2500);
    EthRig again;
    again.storage.records = r.storage.records;
    CHECK(again.dev.begin());
    CHECK(again.fake.ethernet.ip.staticIp);
    CHECK_EQ(again.fake.ethernet.ip.ip, 0x0A000007u);
    CHECK_EQ(again.fake.ethernet.addressCalls, 0);  // given to begin()
}

// A new address waits a moment: the reply to the write that set it goes out
// first (TesserAPI sends replies after the API lock), and quick patches make
// one change.
TEST(network_settings_apply_after_the_reply) {
    EthRig r;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.settle();
    CHECK_EQ(r.set("/sys/network/ethernet/static", "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"gateway\":\"10.0.0.1\"}")
                 .status,
             Status::Ok);
    r.run(80);
    CHECK(!r.fake.ethernet.ip.staticIp);  // not yet
    CHECK_EQ(r.set("/sys/network/ethernet/static/ip", "\"10.0.0.8\"").status, Status::Ok);
    r.run(100);
    CHECK(!r.fake.ethernet.ip.staticIp);  // a further patch waits with it
    int calls = r.fake.ethernet.addressCalls;
    r.run(200);
    CHECK(r.fake.ethernet.ip.staticIp);
    CHECK_EQ(r.fake.ethernet.ip.ip, 0x0A000008u);
    CHECK_EQ(r.fake.ethernet.addressCalls, calls + 1);  // one change for both
}

TEST(network_ethernet_static_turned_off_releases_the_address) {
    // A cable straight to a computer: no DHCP, a static address.
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.ethernet.dhcp = false;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    CHECK_EQ(r.set("/sys/network/ethernet/static",
                   "{\"enabled\":true,\"ip\":\"192.168.3.50\",\"gateway\":\"192.168.3.1\"}")
                 .status,
             Status::Ok);
    r.run(10000);
    CHECK(r.net.ethernetConnected());
    CHECK(r.net.connected());  // a static address isn't a network beyond the cable
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"connected, static address\"");
    CHECK_EQ(r.dev.address(), 0xC0A80332u);

    // DHCP again, which nothing answers: the address goes at once.
    CHECK_EQ(r.set("/sys/network/ethernet/static/enabled", "false").status, Status::Ok);
    r.settle();
    CHECK(!r.net.ethernetConnected());
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"\"");
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"waiting for DHCP\"");
    CHECK(r.net.connected());
    CHECK_EQ(r.dev.address(), 0xC0A80132u);

    // Static again: back on the cable at once.
    CHECK_EQ(r.set("/sys/network/ethernet/static/enabled", "true").status, Status::Ok);
    r.settle();
    CHECK(r.net.ethernetConnected());
    CHECK_EQ(r.dev.address(), 0xC0A80332u);
}

// A cable to a network without a router: Ethernet takes the address with no
// gateway (it keeps the default route, so traffic beyond the subnet fails).
TEST(network_ethernet_static_address_without_gateway) {
    EthRig r;
    r.fake.ethernet.dhcp = false;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    CHECK_EQ(r.set("/sys/network/ethernet/static", "{\"enabled\":true,\"ip\":\"192.168.3.50\",\"mask\":\"255.255.0.0\"}")
                 .status,
             Status::Ok);
    r.settle();
    CHECK(r.fake.ethernet.ip.staticIp);
    CHECK_EQ(r.fake.ethernet.ip.ip, 0xC0A80332u);
    CHECK_EQ(r.fake.ethernet.ip.mask, 0xFFFF0000u);
    CHECK_EQ(r.fake.ethernet.ip.gateway, 0u);
    CHECK_EQ(r.fake.ethernet.ip.dns, 0u);
    CHECK(r.net.ethernetConnected());
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"connected, static address\"");
    CHECK_EQ(r.set("/sys/network/ethernet/static/mask", "\"255.255.255.1\"").status, Status::InvalidValue);
    CHECK_EQ(r.fake.ethernet.ip.mask, 0xFFFF0000u);
}

TEST(network_ethernet_that_doesnt_start) {
    EthRig r;
    r.fake.ethernet.starts = false;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());  // no wait for a cable that can't come
}

TEST(network_station_modes_with_ethernet) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    rig::Reply m = r.schema("/sys/network/wifi/mode");
    CHECK_EQ(at(m.body, "ui/labels"), "\"Always,Never,As a fallback to Ethernet\"");
    CHECK_EQ(r.value("/sys/network/wifi/mode"), "\"fallback\"");
    r.fake.ethernet.plug();
    r.run(6000);
    CHECK(r.net.ethernetConnected());
    CHECK(!r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"not needed: Ethernet has a DHCP address\"");

    // Both: the station joins beside the lease.
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"always\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK(r.net.ethernetConnected());
    CHECK_EQ(r.dev.address(), 0xC0A8013Cu);  // Ethernet's
    r.fake.ethernet.unplug();
    r.fake.ethernet.plug();
    r.settle();
    CHECK(r.net.connected());  // a new lease doesn't push it away either

    // Off: the station leaves, and stays away without Ethernet.
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"never\"").status, Status::Ok);
    r.settle();
    CHECK(!r.net.connected());
    CHECK(!r.fake.wifi.linked);
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"off\"");
    r.fake.ethernet.unplug();
    r.run(60000);
    CHECK(!r.net.connected());
    CHECK_EQ(r.dev.state(), State::Connecting);

    // Back to the fallback: joined at once, Ethernet being down.
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"fallback\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
}

TEST(network_ethernet_switched_off) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(6000);
    CHECK(r.net.ethernetConnected());
    CHECK(!r.net.connected());
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"connected\"");

    CHECK_EQ(r.set("/sys/network/ethernet/enabled", "false").status, Status::Ok);
    r.settle();
    CHECK(!r.fake.ethernet.on);
    CHECK(!r.net.ethernetConnected());
    CHECK(r.net.connected());  // at once: no cable to wait for
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"off\"");
    CHECK_EQ(r.value("/sys/network/ethernet/status/link"), "false");
    CHECK_EQ(r.request(r.anon, rig::Op::Set, "/sys/network/ethernet/enabled", "true").status, Status::Unauthorized);

    // Off from the start after a restart, and the station doesn't wait for it.
    r.run(2500);
    EthRig again;
    again.air("Home", "password1");
    again.net.defaultNetwork("Home", "password1");  // the same firmware
    again.storage.records = r.storage.records;
    CHECK(again.dev.begin());
    CHECK(!again.fake.ethernet.on);
    again.settle();
    CHECK(again.net.connected());

    // On again: the lease takes over.
    CHECK_EQ(again.set("/sys/network/ethernet/enabled", "true").status, Status::Ok);
    again.settle();
    again.fake.ethernet.plug();
    again.settle();
    CHECK(again.net.ethernetConnected());
    CHECK(!again.net.connected());
}

TEST(network_ethernet_link_local_without_dhcp) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.ethernet.dhcp = false;
    r.fake.ethernet.autoip = true;
    CHECK(r.dev.begin());
    rig::Events ev(r, "/sys/network/ethernet/joined");
    r.fake.ethernet.plug();  // the address comes without an event
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK(r.net.ethernetConnected());
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"169.254.10.11\"");
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"connected, link-local address (no DHCP server)\"");
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "\"169.254.10.11 on Ethernet (link-local)\"");
    CHECK_EQ(r.dev.state(), State::Online);
    // A link-local address isn't a network beyond the cable: the station joins.
    r.run(tesserkit::Network::kEthWaitMs);
    r.settle();
    CHECK(r.net.connected());

    // A DHCP server comes up late: its lease replaces the address, and the
    // station leaves it to Ethernet.
    r.fake.ethernet.dhcp = true;
    r.fake.ethernet.address(r.fake.ethernet.ip);
    r.settle();
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"192.168.1.60\"");
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"connected\"");
    CHECK(!r.net.connected());
}

TEST(network_station_waits_for_ethernet_in_words) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.step();
    CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"waiting for Ethernet\"");
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"no cable\"");
    r.fake.ethernet.dhcp = false;
    r.fake.ethernet.plug();
    r.settle();
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"waiting for DHCP\"");
}

// The states in words are compared in place every tick: one that hasn't
// changed allocates nothing (most are past the small-string length), and
// one that has is rebuilt and told.
TEST(network_status_words_cost_nothing_when_unchanged) {
    {
        NetRig r;
        r.air("Home", "right-password");
        r.net.defaultNetwork("Home", "wrong-password");
        CHECK(r.dev.begin());
        r.settle();
        r.run(300);  // past the handshake retry's round (~540 ms), whose next
                     // attempt is ~1 s later: the 20 periods stay quiet
        CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"\\\"Home\\\": handshake failed (reason 15); retrying\"");
        CHECK_EQ(tickAllocations(r), 0LL);
    }
    {
        EthRig r;
        r.air("Home", "password1");
        r.net.defaultNetwork("Home", "password1");
        CHECK(r.dev.begin());
        r.fake.ethernet.plug();
        r.run(6000);
        CHECK_EQ(r.value("/sys/network/wifi/status/state"), "\"not needed: Ethernet has a DHCP address\"");
        CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"connected\"");
        CHECK_EQ(tickAllocations(r), 0LL);
        r.fake.ethernet.unplug();
        r.settle();
        CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"no cable\"");
    }
}

// Events lost by the device's queue (full during a burst and a stall): the
// interfaces' state is read back from the platform.

TEST(network_lost_unplug_still_brings_the_station) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(10000);
    CHECK(r.net.ethernetConnected());
    CHECK(!r.net.connected());  // fallback: kept away by the lease
    lossy(r.fake.ethernet.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::EthLink; });
    r.fake.ethernet.unplug();  // EthLink(0) lost
    r.run(tesserkit::Network::kPollMs + 500);
    CHECK(!r.net.ethernetConnected());
    CHECK_EQ(r.value("/sys/network/ethernet/status/state"), "\"no cable\"");
    CHECK(r.net.connected());
    CHECK_EQ(r.dev.address(), 0xC0A80132u);
    // Plugged again, its events lost too: the lease is found, and the
    // station leaves.
    lossy(r.fake.ethernet.sink, [](const tesserkit::Event&) { return true; });
    r.fake.ethernet.plug();
    r.run(tesserkit::Network::kPollMs + 500);
    CHECK(r.net.ethernetConnected());
    CHECK(!r.net.connected());
    CHECK_EQ(r.dev.address(), 0xC0A8013Cu);
}

// A disconnection of the link before arrives late, during the next attempt,
// which it makes Network give up while the radio goes on to join: a station
// Network doesn't count on. Found under chaos (chaos_cases.h): it stayed
// joined beside Ethernet's lease in fallback.
TEST(network_station_joined_behind_networks_back) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.run(10000);  // no cable: joined over Wi-Fi
    CHECK(r.fake.wifi.linked);
    // The router drops the station; its event is late.
    std::vector<tesserkit::Event> late;
    tesserkit::EventSink real = r.fake.wifi.sink;
    r.fake.wifi.sink = [&late, real](tesserkit::Event e) {
        if (e.type == Event::Type::StaDisconnected && e.text == "reason 200") {
            late.push_back(e);
        } else {
            real(std::move(e));
        }
    };
    r.fake.wifi.dhcpSilent = true;  // the next attempt waits for its address
    r.fake.wifi.drop();
    r.run(tesserkit::Network::kPollMs + 100);  // the loss read back, a new attempt
    CHECK_EQ(late.size(), size_t(1));
    r.fake.wifi.sink = real;
    for (tesserkit::Event& e : late) real(e);  // the old disconnection: the attempt is given up
    r.step();
    r.fake.wifi.giveAddress();  // but the radio joined
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK(r.net.connected());  // taken as it is
    // Ethernet's lease: the station leaves, in fallback.
    r.fake.ethernet.plug();
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK(r.net.ethernetConnected());
    CHECK(!r.fake.wifi.linked);
}

// The IP stack's one list of DNS servers, refilled by Network when the
// stack empties it (DESIGN.md section 5.2). Seen on board B (2026-10-14): a
// station's attempt emptied it seconds after Ethernet's lease wrote it, and
// the device had no names until the lease's renewal, hours later.
TEST(network_dns_refilled_from_ethernet_while_the_station_tries) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(6000);
    CHECK(r.net.ethernetConnected());
    CHECK_EQ(r.fake.ipStack.list, 0xC0A80101u);  // the lease's
    int renews = r.fake.ipStack.renews;
    r.fake.wifi.dhcpSilent = true;  // the station associates, and no address comes
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"always\"").status, Status::Ok);
    r.run(3000);
    CHECK(r.fake.wifi.connects > 0);
    CHECK_EQ(r.fake.ipStack.list, 0xC0A80101u);  // emptied by the association, Ethernet's lease renewed
    CHECK(r.fake.ipStack.renews > renews);
}

TEST(network_dns_refilled_from_a_static_server_then_the_station) {
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"never\"").status, Status::Ok);
    r.fake.ethernet.plug();
    r.run(6000);
    CHECK_EQ(r.set("/sys/network/ethernet/static",
                   "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"gateway\":\"10.0.0.1\",\"dns\":\"10.0.0.53\"}")
                 .status,
             Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.ipStack.list, 0x0A000035u);  // the static address emptied it: its own server
    // A static address with neither gateway nor server gives none: the
    // station's lease does (whose acknowledgement writes it first).
    CHECK_EQ(r.set("/sys/network/ethernet/static", "{\"gateway\":\"\",\"dns\":\"\"}").status, Status::Ok);
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"always\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.ipStack.list, 0xC0A801FEu);
    CHECK(r.net.connected());
    r.fake.ipStack.list = 0;  // emptied again, say by a renewal on the cable
    int renews = r.fake.ipStack.renews;
    r.fake.ipStack.changed();
    r.step();
    CHECK_EQ(r.fake.ipStack.list, 0xC0A801FEu);  // the station's lease renewed
    CHECK_EQ(r.fake.ipStack.renews, renews + 1);
}

TEST(network_dns_renewals_wait_for_a_silent_server) {
    EthRig r;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(6000);
    r.fake.ipStack.answers = false;
    r.fake.ipStack.list = 0;
    int renews = r.fake.ipStack.renews;
    r.fake.ipStack.changed();
    r.run(20000);
    CHECK_EQ(r.fake.ipStack.list, 0u);
    int asked = r.fake.ipStack.renews - renews;
    CHECK(asked >= 3 && asked <= 5);  // every 5 s, not every poll
    r.fake.ipStack.answers = true;
    r.run(6000);
    CHECK_EQ(r.fake.ipStack.list, 0xC0A80101u);
}

TEST(network_dns_refilled_though_its_event_was_lost) {
    EthRig r;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(6000);
    lossy(r.fake.ipStack.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::DnsEmpty; });
    r.fake.ipStack.list = 0;
    r.fake.ipStack.changed();
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK_EQ(r.fake.ipStack.list, 0xC0A80101u);
}

// The default route: Ethernet while it has a gateway, else the station
// (DESIGN.md section 5.2).
TEST(network_route_follows_the_cables_gateway) {
    using tesserkit::NetIf;
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(6000);
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"always\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK(r.fake.ipStack.defaultSet);
    CHECK(r.fake.ipStack.defaultIf == NetIf::Ethernet);  // the lease's router
    // Static without a gateway: the internet stays on the station.
    CHECK_EQ(r.set("/sys/network/ethernet/static", "{\"enabled\":true,\"ip\":\"10.0.0.7\",\"gateway\":\"\"}").status,
             Status::Ok);
    r.settle();
    CHECK_EQ(r.value("/sys/network/ethernet/status/ip"), "\"10.0.0.7\"");
    CHECK(r.fake.ipStack.defaultIf == NetIf::Station);
    // With one: Ethernet's again.
    CHECK_EQ(r.set("/sys/network/ethernet/static/gateway", "\"10.0.0.1\"").status, Status::Ok);
    r.settle();
    CHECK(r.fake.ipStack.defaultIf == NetIf::Ethernet);
    // Unplugged: the station at once.
    r.fake.ethernet.unplug();
    r.step();
    CHECK(r.fake.ipStack.defaultIf == NetIf::Station);
    int sets = r.fake.ipStack.defaultSets;
    r.run(5000);
    CHECK_EQ(r.fake.ipStack.defaultSets, sets);  // set on changes only
}

// Board B (2026-10-21): a cable to a computer, link-local, and the station
// joined; with the cable as the default route every HTTPS request failed.
TEST(network_route_leaves_a_link_local_cable_to_the_station) {
    using tesserkit::NetIf;
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    r.fake.ethernet.dhcp = false;
    r.fake.ethernet.autoip = true;
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(15000);
    CHECK(r.net.ethernetConnected());
    CHECK(r.net.connected());  // no lease on the cable: the station joins
    CHECK(r.fake.ipStack.defaultIf == NetIf::Station);
    CHECK_EQ(r.fake.ipStack.list, 0xC0A801FEu);  // and names are the station's
    // The station gone: the cable is all there is.
    r.fake.wifi.air.clear();
    r.fake.wifi.drop();
    r.step();
    CHECK(r.fake.ipStack.defaultIf == NetIf::Ethernet);
}

TEST(network_route_follows_a_lost_unplug) {
    using tesserkit::NetIf;
    EthRig r;
    r.air("Home", "password1");
    r.net.defaultNetwork("Home", "password1");
    CHECK(r.dev.begin());
    r.fake.ethernet.plug();
    r.run(6000);
    CHECK_EQ(r.set("/sys/network/wifi/mode", "\"always\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK(r.fake.ipStack.defaultIf == NetIf::Ethernet);
    lossy(r.fake.ethernet.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::EthLink; });
    lossy(r.fake.ipStack.sink, [](const tesserkit::Event& e) { return e.type == Event::Type::DnsEmpty; });
    r.fake.ethernet.unplug();
    r.step();
    CHECK(r.fake.ipStack.defaultIf == NetIf::Ethernet);  // nothing said so yet
    r.run(tesserkit::Network::kPollMs + 100);
    CHECK(r.fake.ipStack.defaultIf == NetIf::Station);
}

TEST(network_boards_by_name) {
    tesserkit::EthernetBoard b;
    CHECK(tesserkit::boards::byName("gledopto", b));
    CHECK(b.phy == tesserkit::EthernetBoard::Phy::Lan8720 && b.mdio == 33 && b.power == 5);
    CHECK(tesserkit::boards::byName("wt32-eth01", b) && b.power == 16);
    CHECK(tesserkit::boards::byName("olimex-esp32-poe", b) && b.clock == tesserkit::EthernetBoard::Clock::Out);
    CHECK(tesserkit::boards::byName("esp32-ethernet-kit", b) && b.phy == tesserkit::EthernetBoard::Phy::Ip101);
    b.mdio = 99;
    CHECK(!tesserkit::boards::byName("Gledopto", b));  // names are exact
    CHECK(!tesserkit::boards::byName("w5500", b));
    CHECK_EQ(b.mdio, 99);  // left alone
}

}  // namespace network_cases
