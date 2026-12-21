// TesserKIT's light mDNS responder (docs/DESIGN.md section 5.2): an
// announce-only responder on mdns_wire, which serves every interface -- the
// station, Ethernet and the access point -- through the injected MdnsSocket.
// Platform-independent: Network drives it from its tick, and the tests drive
// it against a fake socket; the lwIP calls live in the platform's
// implementation of MdnsSocket (DESIGN section 3.3).
#include "tesserkit/mdns_light.h"

#include <algorithm>

namespace tesserkit {

namespace {

constexpr size_t kBufSize = 512;  // one datagram at a time, off the heap
constexpr uint32_t kProbeIntervalMs = 250;   // RFC 6762 section 8.1
constexpr uint32_t kAnnounceGapMs = 1000;    // two announcements a second apart (sections 8.1 and 8.3)
constexpr uint32_t kMulticastIp = 0xE00000FB;  // 224.0.0.251
constexpr uint16_t kMdnsPort = 5353;
constexpr uint32_t kReprobeDelayMs = 1000;  // the loser of a simultaneous probe waits this long (RFC 6762 section 8.2)

// The shape of a probe (RFC 6762 section 8.1): ID zero, QR clear, the
// questions plus proposed records in the Authority Section only, and every
// question of type ANY with the unicast-response bit.
bool isProbe(const uint8_t* data, size_t n) {
    if (n < 12) return false;
    if (data[0] != 0 || data[1] != 0) return false;
    if (data[2] & 0x80) return false;
    const auto count = [data](size_t at) {
        return static_cast<uint16_t>((static_cast<unsigned>(data[at]) << 8) | data[at + 1]);
    };
    if (count(4) == 0 || count(6) != 0 || count(8) == 0 || count(10) != 0) return false;
    std::vector<mdns::Question> questions;
    if (!mdns::parseQuestions(data, n, questions)) return false;
    for (const mdns::Question& q : questions)
        if (q.type != mdns::Type::ANY || !q.qu) return false;
    return true;
}

}  // namespace

MdnsLight::MdnsLight(MdnsSocket* socket) : socket_(socket) {}

void MdnsLight::set(bool on, const char* hostname, const char* version, uint16_t port) {
    if (!on) {
        if (on_) {
            for (size_t i = 0; i < 3; i++) goodbye(static_cast<NetIf>(i), ifaces_[i].ip);
            on_ = false;
        }
        return;
    }
    const std::string hostName = hostname ? hostname : "";
    const bool wasOn = on_;
    const bool nameChanged = wasOn && hostName != hostname_;
    const bool recordsChanged = wasOn && (std::string(version ? version : "") != version_ || port != port_);
    if (nameChanged) {
        // The old name, before it changes: goodbye on every interface that
        // announced it.
        for (size_t i = 0; i < 3; i++) goodbye(static_cast<NetIf>(i), ifaces_[i].ip);
    }
    if (nameChanged || !wasOn) {
        // The first set() names the responder too: name_ was never set before.
        hostname_ = hostName;
        suffix_ = 0;
        name_ = hostName;
    }
    on_ = true;
    version_ = version ? version : "";
    port_ = port;
    if (nameChanged || !wasOn) {
        for (size_t i = 0; i < 3; i++)
            if (ifaces_[i].ip) startRound(i);
    } else if (recordsChanged) {
        reAnnounce();  // the records changed: announce them again at once
    }
}

std::string MdnsLight::announced() const { return name_; }

void MdnsLight::group(const char* groups) {
    const std::string g = groups ? groups : "";
    if (g == group_) return;
    group_ = g;
    if (on_ && port_) reAnnounce();  // the TXT records changed: announce them again at once
}

void MdnsLight::address(NetIf n, uint32_t ip) {
    if (!on_) return;
    Iface& f = ifaces_[static_cast<size_t>(n)];
    if (f.ip == ip) return;
    goodbye(n, f.ip);  // the old address: expire it there, if it was announced
    f = Iface{};
    f.ip = ip;
    if (ip) startRound(static_cast<size_t>(n));
}

void MdnsLight::tick(uint32_t nowMs) {
    if (!on_) return;
    now_ = nowMs;
    // What is heard may rename us: drain before the timers run.
    uint8_t buf[kBufSize];
    for (;;) {
        NetIf n = NetIf::Station;
        uint32_t fromIp = 0;
        uint16_t fromPort = 0;
        const size_t len = socket_->receive(n, buf, sizeof(buf), fromIp, fromPort);
        if (len == 0) break;
        handle(buf, len, n, fromIp, fromPort);
    }
    for (size_t i = 0; i < 3; i++) {
        Iface& f = ifaces_[i];
        if (!f.ip || !f.probing || nowMs < f.nextMs) continue;
        const bool probing = f.sent < 3;
        const bool ok = probing ? sendProbe(static_cast<NetIf>(i), f.ip) : sendAnnounce(static_cast<NetIf>(i), f.ip);
        if (!ok) continue;  // the socket refused it: retry on the next tick
        if (probing) {
            f.sent++;
            f.nextMs = nowMs + kProbeIntervalMs;  // after the third probe: the conflict window, then the announcements
        } else if (++f.announces < 2) {
            f.nextMs = nowMs + kAnnounceGapMs;
        } else {
            f.probing = false;
            f.announced = true;
        }
    }
}

void MdnsLight::startRound(size_t i, uint32_t delayMs) {
    Iface& f = ifaces_[i];
    f.probing = true;
    f.sent = 0;
    f.announces = 0;
    f.announced = false;
    f.nextMs = now_ + delayMs;
}

bool MdnsLight::sendProbe(NetIf n, uint32_t ip) {
    mdns::Message m;
    if (!mdns::probe(host(ip), m)) return false;
    const std::vector<uint8_t>& b = m.bytes();
    return socket_->send(n, kMulticastIp, kMdnsPort, b.data(), b.size());
}

bool MdnsLight::sendAnnounce(NetIf n, uint32_t ip) {
    mdns::Message m;
    if (!mdns::announce(host(ip), m)) return false;
    const std::vector<uint8_t>& b = m.bytes();
    return socket_->send(n, kMulticastIp, kMdnsPort, b.data(), b.size());
}

void MdnsLight::goodbye(NetIf n, uint32_t ip) {
    // Only a name that went out on this interface: a round still probing
    // announced nothing, and a goodbye for a name no one knows is noise
    // (a goodbye expires an announced name, RFC 6762 section 8.3; the
    // mdns-duel-board's duel 3 had boards saying goodbye for names they
    // never announced).
    const Iface& f = ifaces_[static_cast<size_t>(n)];
    if (!ip || !(f.announced || f.announces > 0)) return;
    mdns::Message m;
    m.answer();
    const uint8_t a[4] = {
        static_cast<uint8_t>(ip >> 24), static_cast<uint8_t>(ip >> 16),
        static_cast<uint8_t>(ip >> 8), static_cast<uint8_t>(ip)};
    if (!m.addA(mdns::Message::Section::Answer, name_ + ".local", a, 0, true)) return;
    for (const mdns::Service& s : host(ip).services) {
        const std::string instance = name_ + "." + s.type + ".local";
        m.addPtr(mdns::Message::Section::Answer, s.type + ".local", instance, 0, false);
        m.addSrv(mdns::Message::Section::Answer, instance, name_ + ".local", 0, 0, s.port, 0, true);
        m.addTxt(mdns::Message::Section::Answer, instance, s.txt, 0, true);
    }
    const std::vector<uint8_t>& b = m.bytes();
    socket_->send(n, kMulticastIp, kMdnsPort, b.data(), b.size());
}

void MdnsLight::handle(const uint8_t* data, size_t len, NetIf n, uint32_t from, uint16_t port) {
    // An answer that holds our host name at another address: the name is
    // taken (RFC 6762 section 3.1).
    std::vector<mdns::Record> answers;
    if (mdns::parseAnswers(data, len, answers)) {
        for (const mdns::Record& r : answers)
            if (r.type == mdns::Type::A && r.ttl != 0 && r.ip != 0 && !ours(r.ip) &&
                mdns::equalName(r.name, name_ + ".local")) {
                conflict();
                return;
            }
    }

    // A query heard from a port other than 5353 is a legacy unicast one
    // (RFC 6762 section 6.7): its ID need not be zero, and the answer goes
    // back to the querier's address and port.
    const bool legacy = port != kMdnsPort;
    std::vector<mdns::Question> questions;
    if (!mdns::parseQuestions(data, len, questions, legacy)) return;
    const uint16_t id = static_cast<uint16_t>((static_cast<unsigned>(data[0]) << 8) | data[1]);

    // A probe for one of our names from another address.  An interface that
    // has claimed the name defends it against any probe for it, whatever the
    // addresses; one still probing defers to a higher address (RFC 6762
    // section 8.2: the lexicographically later data wins) and simply ignores
    // a lower address's probe -- answering it would make the other rename at
    // once, which is how the mdns-duel-board's duel 3 ended with both boards
    // renamed and nobody keeping the name.
    if (isProbe(data, len) && from != 0 && !ours(from)) {
        const size_t i = static_cast<size_t>(n);
        const uint32_t here = ifaces_[i].ip;
        for (const mdns::Question& q : questions) {
            if (!named(q.name)) continue;
            if (!here) return;
            if (claimed(i)) {
                respond(questions, n, from, port, id, port);  // we hold it: defend the name
            } else if (from > here) {
                // RFC 6762 section 8.2: they keep the name, but we do not
                // rename at once -- nothing was announced yet.  A new round
                // for the same name a second later; a response defending the
                // name (the conflict check at the top) renames us.
                startRound(i, kReprobeDelayMs);
            }
            // else: still probing, and the probe comes from a lower address:
            // ignore it (section 8.2); it defers to us in its own round.
            return;
        }
    }

    if (ours(from)) return;  // our own probe or announcement, heard again

    // A query for one of our names: answer it unicast to the querier when it
    // asked for that (QU) or came from another port (a legacy unicast query),
    // else multicast on the interface that heard it.  Only on an interface
    // that has claimed the name: a host still probing stays silent (RFC 6762
    // section 8.1), or it answers for a name it does not hold yet and every
    // querier that hears it caches a record that may still move.
    bool any = false, qu = false;
    for (const mdns::Question& q : questions) {
        if (!named(q.name)) continue;
        any = true;
        qu = qu || q.qu;
    }
    if (!any || !claimed(static_cast<size_t>(n))) return;
    const bool unicast = qu || legacy;
    respond(questions, n, unicast ? from : kMulticastIp, unicast ? port : kMdnsPort, id, port);
}

bool MdnsLight::respond(const std::vector<mdns::Question>& questions, NetIf n, uint32_t to, uint16_t port, uint16_t id, uint16_t srcPort) {
    const bool legacy = srcPort != kMdnsPort;  // a query from another port (RFC 6762 section 6.7)
    const uint32_t ip = ifaces_[static_cast<size_t>(n)].ip;
    mdns::Message m;
    m.answer();  // QR | AA: an authoritative response
    if (legacy) m.setId(id);  // repeat the query's ID
    // RFC 6762 section 6: a multicast DNS response carries no questions
    // (avahi drops one that does); a legacy unicast one repeats the query's
    // questions (section 6.7). The first loop only says whether anything is
    // held.
    bool any = false;
    for (const mdns::Question& q : questions) {
        if (!holds(q.name, q.type)) continue;
        any = true;
        if (legacy) m.addQuestion(q.name, q.type, q.qu);
    }
    if (!any) return true;  // nothing to answer: no empty response
    for (const mdns::Question& q : questions) {
        if (!holds(q.name, q.type)) continue;
        addRecords(m, q.name, q.type, ip, legacy);
    }
    const std::vector<uint8_t>& b = m.bytes();
    return socket_->send(n, to, port, b.data(), b.size());
}

void MdnsLight::conflict() {
    // The name is taken: goodbye on every interface that announced it, then
    // re-probe under the next name (-2, -3, ...).
    for (size_t i = 0; i < 3; i++) goodbye(static_cast<NetIf>(i), ifaces_[i].ip);
    suffix_ = suffix_ < 2 ? 2 : suffix_ + 1;
    name_ = hostname_ + "-" + std::to_string(suffix_);
    for (size_t i = 0; i < 3; i++)
        if (ifaces_[i].ip) startRound(i);
}

void MdnsLight::reAnnounce() {
    for (size_t i = 0; i < 3; i++)
        if (ifaces_[i].ip && ifaces_[i].announced) sendAnnounce(static_cast<NetIf>(i), ifaces_[i].ip);
}

mdns::Host MdnsLight::host(uint32_t ip) const {
    mdns::Host h;
    h.name = name_;
    h.ip = ip;
    if (port_ == 0) return h;  // no services: the host record alone
    for (size_t i = 0; i < 2; i++) {
        mdns::Service s;
        s.type = i == 0 ? "_http._tcp" : "_tesser._tcp";
        s.port = port_;
        // The TXT records ESP-IDF's component carries (mdns_esp.cpp), and
        // what TesserAPI's HttpServer::advertise() announces.
        s.txt.push_back("api=/api");
        s.txt.push_back("ws=/ws");
        if (i == 0) {
            s.txt.push_back("version=" + version_);
            s.txt.push_back("tesser=1");
        }
        if (!group_.empty()) s.txt.push_back("group=" + group_);
        h.services.push_back(std::move(s));
    }
    return h;
}

bool MdnsLight::holds(const std::string& name, mdns::Type type) const {
    if (mdns::equalName(name, name_ + ".local"))
        return type == mdns::Type::A || type == mdns::Type::ANY;
    for (const mdns::Service& s : host(0).services) {
        if (mdns::equalName(name, s.type + ".local"))
            return type == mdns::Type::PTR || type == mdns::Type::ANY;
        if (mdns::equalName(name, name_ + "." + s.type + ".local"))
            return type == mdns::Type::SRV || type == mdns::Type::TXT || type == mdns::Type::ANY;
    }
    return false;
}

void MdnsLight::addRecords(mdns::Message& m, const std::string& name, mdns::Type type, uint32_t ip, bool legacy) {
    // A legacy unicast response caps its records' TTLs at 10 s (RFC 6762
    // section 6.7): the querier is a plain DNS client that would cache them.
    const auto ttl = [legacy](uint32_t t) { return legacy ? std::min(t, mdns::kLegacyUnicastTtl) : t; };
    if (mdns::equalName(name, name_ + ".local")) {
        const uint8_t a[4] = {
            static_cast<uint8_t>(ip >> 24), static_cast<uint8_t>(ip >> 16),
            static_cast<uint8_t>(ip >> 8), static_cast<uint8_t>(ip)};
        m.addA(mdns::Message::Section::Answer, name, a, ttl(mdns::kHostTtl), true);
        return;
    }
    for (const mdns::Service& s : host(ip).services) {
        if (mdns::equalName(name, s.type + ".local")) {
            m.addPtr(mdns::Message::Section::Answer, name, name_ + "." + s.type + ".local", ttl(mdns::kServiceTtl), false);
            return;
        }
        if (mdns::equalName(name, name_ + "." + s.type + ".local")) {
            const bool any = type == mdns::Type::ANY;
            if (any || type == mdns::Type::SRV)
                m.addSrv(mdns::Message::Section::Answer, name, name_ + ".local", 0, 0, s.port, ttl(mdns::kServiceTtl), true);
            if (any || type == mdns::Type::TXT)
                m.addTxt(mdns::Message::Section::Answer, name, s.txt, ttl(mdns::kServiceTtl), true);
            return;
        }
    }
}

bool MdnsLight::ours(uint32_t ip) const {
    if (!ip) return false;
    for (const Iface& f : ifaces_)
        if (f.ip == ip) return true;
    return false;
}

bool MdnsLight::claimed(size_t i) const {
    // The name is this interface's: announced, or past the third probe of its
    // round -- the conflict window and the announcements that follow (RFC
    // 6762 section 8.1).  A probe before the third is not yet a claim: the
    // name may still move to name-2.
    const Iface& f = ifaces_[i];
    return f.announced || (f.probing && f.sent >= 3);
}

bool MdnsLight::named(const std::string& name) const {
    if (mdns::equalName(name, name_ + ".local")) return true;
    for (const mdns::Service& s : host(0).services) {
        if (mdns::equalName(name, s.type + ".local")) return true;
        if (mdns::equalName(name, name_ + "." + s.type + ".local")) return true;
    }
    return false;
}

}  // namespace tesserkit
