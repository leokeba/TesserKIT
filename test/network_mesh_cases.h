// Network (docs/DESIGN.md section 5.2): the cases with two access points
// of one network: a router and its repeater.
#pragma once

#include "network_rig.h"

namespace network_cases {

TEST(network_scan_lists_access_points) {
    MeshRig r;
    r.air("Cafe", "", -60, 11);
    CHECK(r.dev.begin());
    rig::Reply s = r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 200);
    CHECK_EQ(s.status, Status::Ok);
    // One entry per network, strongest first, its access points strongest first.
    CHECK_EQ(at(s.body, "0/ssid"), "\"Home\"");
    CHECK_EQ(at(s.body, "0/rssi"), "-50");
    CHECK_EQ(at(s.body, "0/accessPoints/0/bssid"), "\"10:11:12:13:14:40\"");
    CHECK_EQ(at(s.body, "0/accessPoints/1/bssid"), "\"10:11:12:13:14:24\"");
    CHECK_EQ(at(s.body, "0/accessPoints/1/rssi"), "-70");
    CHECK_EQ(at(s.body, "1/ssid"), "\"Cafe\"");
}

// The last scan's access points, where a BSSID is picked from.
TEST(network_lists_the_access_points_heard) {
    MeshRig r;
    r.air("Cafe", "", -60, 11);
    r.fake.wifi.air.back().bssid[5] = 0x11;
    CHECK(r.dev.begin());
    r.settle();
    std::string aps = r.value("/sys/network/wifi/accessPoints");
    CHECK_EQ(at(aps, "0/bssid"), "\"10:11:12:13:14:40\"");
    CHECK_EQ(at(aps, "1/bssid"), "\"10:11:12:13:14:24\"");
    CHECK_EQ(at(aps, "2"), "{\"bssid\":\"10:11:12:13:14:11\",\"ssid\":\"Cafe\",\"channel\":11,\"rssi\":-60}");
    CHECK_EQ(r.request(r.anon, rig::Op::Get, "/sys/network/wifi/accessPoints").status, Status::Unauthorized);
    CHECK_EQ(r.set("/sys/network/wifi/accessPoints", "[]").status, Status::ReadOnly);
    // A new scan replaces them.
    r.fake.wifi.air.pop_back();
    CHECK_EQ(r.request(r.admin, rig::Op::Set, "/sys/network/wifi/scan", {}, tesser::Query(), 200).status, Status::Ok);
    CHECK_EQ(at(r.value("/sys/network/wifi/accessPoints"), "2"), "<missing>");
}

TEST(network_joins_the_access_point_set) {
    MeshRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK(r.net.connected());
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:40\"");  // the strongest
    CHECK(!r.fake.wifi.last.bssidSet);
    // Set to the one it is on: no reconnection (the reply would be lost).
    int connects = r.fake.wifi.connects;
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10:11:12:13:14:40\"").status, Status::Ok);
    r.settle();
    CHECK_EQ(r.fake.wifi.connects, connects);
    // Set to the router's: it reconnects there.
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10:11:12:13:14:24\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK(r.fake.wifi.last.bssidSet);
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:24\"");
    // Checked, and readable by a user like the rest of the list.
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10:11:12\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10-11-12-13-14-24\"").status, Status::InvalidValue);
    // The router goes away: any access point of the network rather than none.
    r.fake.wifi.air.pop_back();
    r.fake.wifi.drop();
    r.run(40000);
    CHECK(r.net.connected());
    CHECK(!r.fake.wifi.last.bssidSet);
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:40\"");
}

// A scan can miss an access point that is there: on the bench of
// 2026-11-25, one scan in five from a Gledopto missed the access point it
// was pinned to, at -43 dBm, and the station joined the other one and stayed.
TEST(network_pin_survives_a_scan_that_misses_its_access_point) {
    MeshRig r;
    CHECK(r.dev.begin());
    r.settle();
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:40\"");
    // The join's scan doesn't hear the router: it scans again rather than
    // joining the repeater.
    r.fake.wifi.air.back().missed = 1;
    CHECK_EQ(r.set("/sys/network/wifi/networks/Home/bssid", "\"10:11:12:13:14:24\"").status, Status::Ok);
    r.settle();
    CHECK(r.net.connected());
    CHECK(r.fake.wifi.last.bssidSet);
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:24\"");
    // Missed by every scan of a join: any access point, after a few scans.
    r.fake.wifi.air.back().missed = 100;
    int scans = r.fake.wifi.scans;
    r.fake.wifi.drop();
    r.run(40000);
    CHECK(r.net.connected());
    CHECK(!r.fake.wifi.last.bssidSet);
    CHECK_EQ(r.value("/sys/network/wifi/status/bssid"), "\"10:11:12:13:14:40\"");
    CHECK(r.fake.wifi.scans - scans <= 3);
}

}  // namespace network_cases
