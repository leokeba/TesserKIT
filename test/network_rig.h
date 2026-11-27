// Network (docs/DESIGN.md section 5.2): the rigs and helpers shared by
// the network case files.
#pragma once

#include <functional>
#include <string>

#include "alloc_cap.h"
#include "rig.h"

namespace network_cases {

using rig::at;
using rig::Status;
using tesserkit::Event;
using tesserkit::State;

struct NetRig : rig::Rig {
    tesserkit::System system{dev};
    tesserkit::Network net{dev};
    void air(const char* ssid, const char* password, int8_t rssi = -60, uint8_t channel = 6) {
        fake::Air a;
        a.ssid = ssid;
        a.password = password;
        a.rssi = rssi;
        a.channel = channel;
        fake.wifi.air.push_back(a);
    }
};

// Two access points of one network: a router and its repeater.
struct MeshRig : NetRig {
    MeshRig() {
        air("Home", "password1", -50, 6);  // the repeater, nearer
        fake.wifi.air.back().bssid[5] = 0x40;
        air("Home", "password1", -70, 6);  // the router
        fake.wifi.air.back().bssid[5] = 0x24;
        net.defaultNetwork("Home", "password1");
    }
};

// Ethernet (a board declared with Network::ethernet()).

struct EthRig : NetRig {
    EthRig() { net.ethernet(tesserkit::boards::gledopto()); }
};

// The board chosen when Network starts: from the application's own
// settings, loaded by then.
struct ChosenEthRig : NetRig {
    std::string preset;
    int chosen = 0;
    ChosenEthRig() {
        dev.api().object("board").value("preset", preset).persist();
        net.ethernet([this](tesserkit::EthernetBoard& b) {
            chosen++;
            return tesserkit::boards::byName(preset, b);
        });
    }
};

// The allocations of 20 device periods at rest.
long long tickAllocations(NetRig& r) {
    alloccap::Heap h(1 << 20);
    for (int i = 0; i < 20; i++) r.step();
    return h.allocations();
}

// Loses the events `lose` matches, from now on.
inline void lossy(tesserkit::EventSink& sink, std::function<bool(const tesserkit::Event&)> lose) {
    tesserkit::EventSink real = sink;
    sink = [real, lose](tesserkit::Event e) {
        if (!lose(e)) real(std::move(e));
    };
}

}  // namespace network_cases
