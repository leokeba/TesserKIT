// TesserKIT's light mDNS responder (docs/DESIGN.md section 5.2): an
// announce-only responder on mdns_wire, which serves every interface -- the
// station, Ethernet and the access point -- through the injected MdnsSocket.
// Platform-independent: it is driven by Network's tick and host-tested.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "tesserkit/mdns_wire.h"
#include "tesserkit/platform.h"

namespace tesserkit {

class MdnsLight : public Mdns {
public:
    explicit MdnsLight(MdnsSocket* socket);

    void set(bool on, const char* hostname, const char* version, uint16_t port) override;
    void group(const char* groups) override;
    std::string announced() const override;  // name_: hostname_, or hostname_-N after a conflict
    void address(NetIf n, uint32_t ip) override;
    void tick(uint32_t nowMs) override;

private:
    // One interface's protocol state (RFC 6762 section 8): three probes 250 ms
    // apart, then -- once no conflict is heard -- two announcements a second
    // apart. A conflict reopens the round under a renamed name; a probe lost
    // to a higher address reopens it under the same name a second later.
    struct Iface {
        uint32_t ip = 0;      // 0: down
        bool probing = false;  // a probe/announce round is in progress
        uint8_t sent = 0;     // probes sent this round
        uint8_t announces = 0;  // announcements sent this round
        bool announced = false;  // an announcement went out: goodbye's target
        uint32_t nextMs = 0;   // when the next probe or announcement is due
    };

    void goodbye(NetIf n, uint32_t ip);  // TTL zero for the current name on one interface, if it announced it
    bool sendProbe(NetIf n, uint32_t ip);
    bool sendAnnounce(NetIf n, uint32_t ip);
    void handle(const uint8_t* data, size_t len, NetIf n, uint32_t from, uint16_t port);
    void conflict();  // a different address holds the name: rename and re-probe
    void reAnnounce();  // the records changed: announce again on every announced interface
    void startRound(size_t i, uint32_t delayMs = 0);  // a probe-announce round for one up interface, from now_ (+ delayMs)
    // A response to `questions` (the ones we can answer), out of interface
    // `n` to `to:port`. The query's ID and the port it was heard from: a
    // query from a port other than 5353 is a legacy unicast one (RFC 6762
    // section 6.7) and gets that form -- its ID and questions repeated, and
    // its records' TTLs capped at 10 s.
    bool respond(const std::vector<mdns::Question>& questions, NetIf n, uint32_t to, uint16_t port, uint16_t id, uint16_t srcPort);
    mdns::Host host(uint32_t ip) const;  // the current name, `ip` and the services
    bool holds(const std::string& name, mdns::Type type) const;  // a record of `type` at `name`
    void addRecords(mdns::Message& m, const std::string& name, mdns::Type type, uint32_t ip, bool legacy);
    bool ours(uint32_t ip) const;        // an address of one of the up interfaces
    bool claimed(size_t i) const;        // interface i holds the name: announced, or past its third probe
    bool named(const std::string& name) const;  // one of the names we answer

    MdnsSocket* socket_;
    bool on_ = false;
    std::string hostname_;  // as configured by set()
    std::string name_;      // what is announced: hostname_, or hostname_-N after a conflict
    std::string version_, group_;
    uint16_t port_ = 0;
    Iface ifaces_[3];       // indexed by NetIf
    uint32_t now_ = 0;      // the last tick: schedules from it
    uint32_t suffix_ = 0;   // the rename generation: 0 none, else name_ is hostname_-suffix_
};

}  // namespace tesserkit
