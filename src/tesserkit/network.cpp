#include "tesserkit/network.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <string_view>
#include <utility>

#include "tesserkit/limits.h"
#include "tesserkit/mac_text.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

namespace {

// Waits between rounds of failed attempts.
constexpr uint32_t kBackoffMs[] = {1000, 2000, 5000, 10000, 30000};
constexpr size_t kBackoffSteps = sizeof(kBackoffMs) / sizeof(kBackoffMs[0]);

// A handshake failure is not a wrong password: the access point's stale
// session of the station's MAC after a hard restart, or memory, clears by
// the next attempt. It is retried once after this, before the ladder
// escalates (DESIGN.md section 5.2).
constexpr uint32_t kHandshakeRetryMs = 500;

Check checkIp(const std::string& text) {
    uint32_t ip;
    return text.empty() || parseIpv4(text, ip) ? Check::ok() : Check::fail(Status::InvalidValue, "expected a.b.c.d");
}

// A host's own address: not 0.0.0.0, loopback, multicast or broadcast.
bool hostAddress(uint32_t ip) { return ip != 0 && ip >> 24 != 127 && ip < 0xE0000000u; }

Check checkAddress(const std::string& text) {
    uint32_t ip;
    return text.empty() || (parseIpv4(text, ip) && hostAddress(ip))
               ? Check::ok()
               : Check::fail(Status::InvalidValue, "expected a host's address, a.b.c.d");
}

// A netmask: ones then zeros, /1 to /32. Never empty: a static address
// can't apply without one.
bool contiguousMask(uint32_t m) { return m != 0 && ((~m + 1) & ~m) == 0; }

Check checkMask(const std::string& text) {
    uint32_t m;
    return parseIpv4(text, m) && contiguousMask(m) ? Check::ok()
                                                   : Check::fail(Status::InvalidValue, "a netmask: 255.255.255.0");
}

// An IPv4 field of a static configuration.
tesser::ValueNode& ipField(tesser::Object& o, const char* name, const char* label, std::string& field,
                           Check (*check)(const std::string&) = checkIp) {
    return o.value(name, field).validate(check).label(label).annotate(TESSER_META(ui("visibleWhen", "enabled=true")));
}

// A static address's settings, collapsed: DHCP unless enabled; this node's
// own, which TesserUI's apply to all leaves out. Its values' nodes are the
// inputs of `inputs` when given.
tesser::Object& describeStatic(tesser::Object& parent, StaticIp& ip, Fingerprint* inputs = nullptr) {
    auto& s = parent.object("static").annotate(TESSER_META(label("Static IP").ui("collapsed").ui("perNode")));
    tesser::Node* n[] = {
        &s.value("enabled", ip.enabled).annotate(TESSER_META(label("Use a static address"))),
        &ipField(s, "ip", "Address", ip.ip, checkAddress),
        &ipField(s, "mask", "Netmask", ip.mask, checkMask),
        &ipField(s, "gateway", "Gateway", ip.gateway).annotate(TESSER_META(ui("placeholder", "none: no router"))),
        &ipField(s, "dns", "DNS server", ip.dns),
    };
    if (inputs) {
        inputs->clear();
        for (tesser::Node* x : n) inputs->add(x);
    }
    return s;
}

// The setup a static address's settings make: DHCP unless they are enabled
// and have an address. The fields' validators refuse a malformed address or
// mask; an empty gateway is a network without a router (gateway 0). `what`
// names the interface in the warning when they are enabled without an
// address; null: no warning (the setup read, not applied).
IpConfig ipConfig(const StaticIp& s, const char* what) {
    IpConfig c;
    if (!s.enabled) return c;
    c.staticIp = parseIpv4(s.ip, c.ip) && hostAddress(c.ip) && parseIpv4(s.mask, c.mask) && contiguousMask(c.mask);
    if (!c.staticIp) {
        // Validators see one field at a time, so "enabled" with no address
        // yet can't be refused (DESIGN.md section 5.2).
        if (what) tesser::logWarning("tesserkit: no static address for %s, using DHCP", what);
        return IpConfig();
    }
    if (!parseIpv4(s.gateway, c.gateway)) c.gateway = 0;
    if (!parseIpv4(s.dns, c.dns)) c.dns = c.gateway;  // a router usually answers names; 0: none
    return c;
}

bool linkLocal(uint32_t ip) { return ip >> 16 == 0xA9FE; }  // 169.254/16

// Why a join failed: the platform's reason, and its own code for the rest.
std::string joinFailure(StaReason reason, const std::string& code) {
    std::string why;
    switch (reason) {
        case StaReason::NotFound:
            why = "not found";
            break;
        case StaReason::Handshake:
            why = "handshake failed";
            break;
        case StaReason::Refused:
            why = "refused the connection";
            break;
        case StaReason::Full:
            why = "access point full";
            break;
        default:
            return code.empty() ? std::string("failed") : "failed (" + code + ")";
    }
    // The platform's code rides along with the reason in words: the
    // handshake family (ESP-IDF's AUTH_EXPIRE, MIC_FAILURE,
    // 4WAY_HANDSHAKE_TIMEOUT, AUTH_FAIL, HANDSHAKE_TIMEOUT) reads
    // "handshake failed" — a wrong key, the access point's stale session of
    // the station's MAC, or memory — and the code tells them apart
    // (hil-wifi-auth-on-boot, HIL 2026-12-02).
    return code.empty() ? why : why + " (" + code + ")";
}

// A DHCP server that didn't answer a renewal is asked again after this.
constexpr uint32_t kRenewMs = 5000;

bool validHostname(const std::string& h) {
    if (h.empty() || h.size() > 32 || h.front() == '-' || h.back() == '-') return false;
    for (char c : h) {
        if (!isalnum(static_cast<unsigned char>(c)) && c != '-') return false;
    }
    return true;
}

}  // namespace

bool parseIpv4(const std::string& text, uint32_t& out) {
    uint32_t ip = 0;
    int parts = 0;
    const char* p = text.c_str();
    while (parts < 4) {
        if (!isdigit(static_cast<unsigned char>(*p))) return false;
        uint32_t part = 0;
        int digits = 0;
        while (isdigit(static_cast<unsigned char>(*p))) {
            part = part * 10 + static_cast<uint32_t>(*p++ - '0');
            if (++digits > 3 || part > 255) return false;
        }
        ip = ip << 8 | part;
        if (++parts < 4 && *p++ != '.') return false;
    }
    if (*p) return false;
    out = ip;
    return true;
}

std::string formatIpv4(uint32_t ip) {
    char buf[16];
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", static_cast<unsigned>(ip >> 24), static_cast<unsigned>(ip >> 16 & 255),
             static_cast<unsigned>(ip >> 8 & 255), static_cast<unsigned>(ip & 255));
    return buf;
}

void describe(tesser::Object& o, WifiNetwork& n) {
    // A form: a network is saved whole, its password with it, not field by
    // field as it is typed.
    o.annotate(TESSER_META(ui("form")));
    o.value("ssid", n.ssid).annotate(TESSER_META(label("Network")));
    o.value("password", n.password).secret();
    o.value("bssid", n.bssid)
        .annotate(TESSER_META(
            label("Access point")
            .doc("Joins only this one (its BSSID, from a scan) when several share the network's name; any of them "
                 "when it isn't heard")
            .ui("placeholder", "any")
            .ui("options", "/sys/network/wifi/accessPoints")  // picked from the last scan
            .ui("optionsLabel", "ssid,channel,rssi")
            .ui("optionsWhere", "ssid=ssid")  // this network's only
            .ui("advanced")))
        .validate([](const std::string& v) {
            uint8_t b[6];
            return v.empty() || parseMac(v, b)
                       ? Check::ok()
                       : Check::fail(Status::InvalidValue, "a BSSID: 3a:07:16:43:fd:24, or empty for any");
        });
    describeStatic(o, n.ip);
}

namespace boards {

namespace {
EthernetBoard board(EthernetBoard::Phy phy, int8_t address, int8_t mdc, int8_t mdio, int8_t power,
                    EthernetBoard::Clock clock, int8_t clockGpio) {
    EthernetBoard b;
    b.phy = phy;
    b.address = address;
    b.mdc = mdc;
    b.mdio = mdio;
    b.power = power;
    b.clock = clock;
    b.clockGpio = clockGpio;
    return b;
}
}  // namespace

using Phy = EthernetBoard::Phy;
using Clock = EthernetBoard::Clock;
EthernetBoard gledopto() { return board(Phy::Lan8720, 1, 23, 33, 5, Clock::In, 0); }
EthernetBoard wt32Eth01() { return board(Phy::Lan8720, 1, 23, 18, 16, Clock::In, 0); }
EthernetBoard olimexEsp32Poe() { return board(Phy::Lan8720, 0, 23, 18, 12, Clock::Out, 17); }
EthernetBoard esp32EthernetKit() { return board(Phy::Ip101, 1, 23, 18, 5, Clock::In, 0); }

bool byName(const std::string& name, EthernetBoard& out) {
    static const struct {
        const char* name;
        EthernetBoard (*board)();
    } kBoards[] = {
        {"gledopto", gledopto},
        {"wt32-eth01", wt32Eth01},
        {"olimex-esp32-poe", olimexEsp32Poe},
        {"esp32-ethernet-kit", esp32EthernetKit},
    };
    for (const auto& b : kBoards) {
        if (name == b.name) {
            out = b.board();
            return true;
        }
    }
    return false;
}

EthernetBoard w5500(int8_t sck, int8_t miso, int8_t mosi, int8_t cs, int8_t irq, int8_t reset) {
    EthernetBoard b;
    b.phy = Phy::W5500;
    b.sck = sck;
    b.miso = miso;
    b.mosi = mosi;
    b.cs = cs;
    b.irq = irq;
    b.reset = reset;
    return b;
}

}  // namespace boards

bool EthernetBoard::uses(int8_t pin) const {
    if (pin < 0) return false;
    if (spi()) return pin == sck || pin == miso || pin == mosi || pin == cs || pin == irq || pin == reset;
    static const int8_t kRmii[] = {19, 21, 22, 25, 26, 27};  // TX_EN, TXD0, TXD1, RXD0, RXD1, CRS_DV
    for (int8_t p : kRmii) {
        if (pin == p) return true;
    }
    return pin == mdc || pin == mdio || pin == power || pin == clockGpio;
}

Network& Network::defaultNetwork(const char* ssid, const char* password) {
    WifiNetwork n;
    snprintf(n.ssid, sizeof(n.ssid), "%s", ssid ? ssid : "");
    snprintf(n.password, sizeof(n.password), "%s", password ? password : "");
    networks_.push_back(n);
    return *this;
}

Network& Network::apMode(ApMode mode) {
    apMode_ = mode;
    return *this;
}

Network& Network::stationMode(StationMode mode) {
    staMode_ = mode;
    return *this;
}

Network& Network::apPassword(const char* password) {
    apPassword_ = password ? password : "";
    return *this;
}

Network& Network::apChannel(uint8_t channel) {
    apChannel_ = channel;
    return *this;
}

Network& Network::txPower(int8_t dBm) {
    txPower_ = dBm;
    return *this;
}

Network& Network::powerSave(PowerSave mode) {
    powerSave_ = mode;
    powerSaveChosen_ = true;
    return *this;
}

Network& Network::ethernet(const EthernetBoard& board) {
    ethWanted_ = true;
    ethBoard_ = board;
    // Here rather than in describe(): applications without Ethernet don't
    // link its driver.
    Platform& p = dev_.platform();
    if (!p.ethernet) p.ethernet = espEthernet();
    return *this;
}

Network& Network::ethernet(std::function<bool(EthernetBoard&)> choose) {
    ethernet(EthernetBoard());
    ethChoose_ = std::move(choose);
    return *this;
}

void Network::migrate(uint32_t from, JsonObject settings) {
    // Before version 2 the hostname's setting was the hostname itself, its
    // default the label's (or the application's): one stored equal to it
    // would now hold the hostname when the user names the device. Before the
    // stored settings load, hostname() is still that default.
    if (from < 2 && settings["hostname"].is<const char*>() && dev_.hostname() == settings["hostname"].as<const char*>()) {
        settings.remove("hostname");
    }
}

void Network::describe(tesser::Object& o) {
    Device& dev = dev_;
    // Beside NowTp the factory default keeps the modem awake: ESP-NOW loses
    // the frames that arrive while it sleeps (NowTP 014c4d5).
    if (!powerSaveChosen_ && dev.stationAwake()) powerSave_ = PowerSave::None;
    o.annotate(TESSER_META(
        label("Network")
        .ui("icon", "wifi")
        .ui("group", "Network")
        .ui("summary", "connection"))).writeAccess(Access::Admin);
    // Empty: from the device's name (docs/DESIGN.md section 4.4).
    o.value("hostname", [&dev] { return dev.hostnameSetting(); },
            [&dev](const std::string& h) { dev.hostnameSetting(h); })
        .validate([](const std::string& h) {
            return h.empty() || validHostname(h)
                       ? Check::ok()
                       : Check::fail(Status::InvalidValue, "1 to 32 letters, digits and inner hyphens");
        })
        .persist()
        .annotate(TESSER_META(ui("placeholder", "from the name").ui("perNode").ui("advanced")));
    // What the network knows the device as (<host>.local): the setting, or the
    // one made from the name.
    o.value("host", [&dev] { return dev.hostname(); })
        .readOnly()
        .annotate(TESSER_META(label("Hostname in use").ui("advanced")))
        .watch();

    // First: preferred while it has an address.
    eth_ = ethWanted_ ? dev.platform().ethernet : nullptr;
    if (ethWanted_ && !eth_) tesser::logWarning("tesserkit: no Ethernet on this chip");
    if (eth_) {
        auto& e = o.object("ethernet").annotate(TESSER_META(label("Ethernet").ui("card")));
        ethEnabledNode_ = &e.value("enabled", ethEnabled_).persist().annotate(TESSER_META(label("Use Ethernet")));
        auto& es = e.object("status").annotate(TESSER_META(label("Connection")));
        ethStatus_ = &es;
        es.value("state", static_cast<const std::string&>(ethState_));
        // The state says it in words: the flags are for scripts.
        es.value("link", static_cast<const bool&>(ethLink_)).annotate(TESSER_META(label("Cable").ui("advanced")));
        es.value("connected", static_cast<const bool&>(ethOnline_)).annotate(TESSER_META(ui("advanced")));
        es.value("ip", static_cast<const std::string&>(ethIp_))
            .annotate(TESSER_META(label("Address").ui("visibleWhen", "connected=true")));
        es.value("speed", static_cast<const uint16_t&>(ethMbps_))
            .annotate(TESSER_META(unit("Mbps").ui("visibleWhen", "link=true")));
        es.value("mac", static_cast<const std::string&>(ethMac_)).annotate(TESSER_META(label("MAC").ui("advanced")));
        ethJoined_ = &e.event("joined").annotate(TESSER_META(label("Joined").ui("toast", "ok").ui("hidden")));
        describeStatic(e, ethStatic_, &ethIpSettings_).annotate(TESSER_META(ui("form"))).persist();
    }

    auto& w = o.object("wifi").annotate(TESSER_META(label("Wi-Fi").ui("card")));
    auto& st = w.object("status").annotate(TESSER_META(label("Connection")));
    staStatus_ = &st;
    st.value("state", static_cast<const std::string&>(staState_));
    // The link's details mean nothing while the station is away (on
    // Ethernet, or not joined): only the state shows then.
    st.value("connected", static_cast<const bool&>(linkUp_)).annotate(TESSER_META(ui("advanced")));
    st.value("ssid", static_cast<const std::string&>(linkSsid_))
        .annotate(TESSER_META(label("Network").ui("visibleWhen", "connected=true")));
    st.value("ip", static_cast<const std::string&>(linkIp_))
        .annotate(TESSER_META(label("Address").ui("visibleWhen", "connected=true")));
    st.value("rssi", [this] {
          StaInfo i;
          return wifi_ && linkUp_ && wifi_->staInfo(i) ? i.rssi : int8_t(0);
      })
        .annotate(TESSER_META(label("Signal").unit("dBm").ui("widget", "chart").ui("visibleWhen", "connected=true")))
        .watch();
    st.value("channel", static_cast<const uint8_t&>(linkChannel_))
        .annotate(TESSER_META(ui("visibleWhen", "connected=true")));
    st.value("bssid", static_cast<const std::string&>(linkBssid_))
        .annotate(TESSER_META(label("BSSID").ui("advanced")));
    // The driver's current maximum transmit power, whatever set it (the
    // factory default, or NowTP's live value: they are the same register).
    st.value("txPower", [this] { return wifi_ ? wifi_->txPower() : int8_t(0); })
        .annotate(TESSER_META(unit("dBm").label("Transmit power").ui("advanced")));
    // For clients on the access point, which must follow the new address.
    joined_ = &w.event("joined").annotate(TESSER_META(label("Joined").ui("toast", "ok").ui("hidden")));
    failed_ = &w.event("failed").annotate(TESSER_META(label("Couldn't join").ui("toast", "warn").ui("hidden")));
    // Fallback only with Ethernet: the station then keeps away while
    // Ethernet has a DHCP lease.
    if (eth_) {
        static const char* const kModeWithFallback[] = {"always", "never", "fallback"};
        staModeNode_ = &w.value("mode", staMode_, kModeWithFallback)
                            .persist()
                            .annotate(TESSER_META(
                                label("Station")
                                .ui("labels", "Always,Never,As a fallback to Ethernet")));
    } else {
        if (staMode_ == StationMode::Fallback) staMode_ = StationMode::Always;
        static const char* const kModeOnOff[] = {"always", "never"};
        staModeNode_ = &w.value("mode", staMode_, kModeOnOff).persist()
                            .annotate(TESSER_META(label("Station").ui("labels", "On,Off")));
    }

    static const char* const kPowerSave[] = {"none", "min", "max"};
    powerSaveNode_ = &w.value("powerSave", powerSave_, kPowerSave)
                          .persist()
                          .annotate(TESSER_META(
                              label("Power save")
                              .ui("labels", "Off: lowest latency,Modem sleep,Maximum")
                              .doc("With NowTp, the modem sleeps only while the station is connected, and frames arriving while it sleeps are lost: discovery announcements go missing and unicast frames fail after retries. The default is none for that reason")
                              .ui("advanced")));

    networksNode_ = &w.list("networks", networks_)
                         .key("ssid")
                         .maxSize(5)
                         .readAccess(Access::User)
                         .writeAccess(Access::Admin)
                         .persist()
                         .annotate(TESSER_META(label("Saved networks").ui("suggest", "scan")));
    // The last scan's access points, where a network's BSSID is picked
    // from (TesserUI's ui.options).
    apsNode_ = &w.list("accessPoints", apsScan_,
                       [](tesser::Object& e, ScanResult& r) {
                           e.value("bssid", [&r] { return formatMac(r.bssid); })
                               .annotate(TESSER_META(label("BSSID")));
                           e.value("ssid", static_cast<const std::string&>(r.ssid))
                               .annotate(TESSER_META(label("Network")));
                           e.value("channel", static_cast<const uint8_t&>(r.channel));
                           e.value("rssi", static_cast<const int8_t&>(r.rssi))
                               .annotate(TESSER_META(unit("dBm").label("Signal")));
                       })
                    .key("bssid")
                    .readOnly()
                    .readAccess(Access::User)
                    .annotate(TESSER_META(label("Access points heard").doc("By the last scan").ui("advanced")));
    w.action("scan", [this](tesser::Call& call) {
         tesser::Pending p = call.defer();
         if (!p) return;
         scanWaiters_.push_back(std::move(p));
         scanWanted_ = true;
     }).annotate(TESSER_META(label("Scan")));
    // Cards of their own, like Wi-Fi: the access point is set up apart from
    // the station.
    auto& ap = o.object("ap").annotate(TESSER_META(label("Access point").ui("form").ui("card")));
    static const char* const kApMode[] = {"always", "fallback", "never"};
    ap.value("mode", apMode_, kApMode)
        .persist()
        .annotate(TESSER_META(ui("labels", "Always,When offline,Never")));
    apSettings_.clear();
    apSettings_.add(dev_.secureGeneration());  // secure mode changes the password
    apSettings_.add(&ap.value("ssid", apSsid_)
                            .validate(limits::atMost<32>)
                            .persist()
                            .annotate(TESSER_META(label("Name").ui("placeholder", "the hostname").ui("perNode"))));
    apSettings_.add(&ap.value("password", apPassword_)
                           .validate([](const std::string& v) {
                               return v.empty() || (v.size() >= 8 && v.size() <= 63)
                                          ? Check::ok()
                                          : Check::fail(Status::InvalidValue, "empty, or 8 to 63 characters");
                           })
                           .secret()
                           .persist()
                           .annotate(TESSER_META(ui("placeholder", "none: open, or securePassword in secure mode"))));
    apSecretNode_ = &ap.value("securePassword", apSecret_)
                         .validate(limits::atMost<63>)
                         .readOnly()
                         .persist()
                         .backup(false)  // this device's
                         .readAccess(Access::Admin)
                         .annotate(TESSER_META(
                             label("Password in secure mode")
                             .doc("The access point's password while the device has an admin account and no password "
                                  "is set above: made once for this device, printed on the serial console when the "
                                  "access point comes up")
                             .ui("perNode")
                             .ui("advanced")));
    apSettings_.add(&ap.value("channel", apChannel_).annotate(TESSER_META(range(1, 13).ui("widget", "number"))).persist());
    apSettings_.add(&ap.value("hidden", apHidden_).persist().annotate(TESSER_META(ui("advanced"))));
    apSettings_.add(&ap.value("maxConnections", apMaxConnections_).annotate(TESSER_META(range(1, 10).ui("advanced"))).persist());
    auto& as = ap.object("status").annotate(TESSER_META(label("Status")));
    apStatus_ = &as;
    as.value("active", static_cast<const bool&>(apUp_));
    as.value("ip", static_cast<const std::string&>(apIp_))
        .annotate(TESSER_META(label("Address").ui("visibleWhen", "active=true")));
    as.value("clients", static_cast<const int32_t&>(apClients_))
        .annotate(TESSER_META(ui("visibleWhen", "active=true")));
    as.value("channel", [this]() -> uint32_t { return !apUp_ ? 0 : linkUp_ && linkChannel_ ? linkChannel_ : apStartedOn_; })
        .annotate(TESSER_META(
            doc("The channel it runs on: the station's while joined, else the channel lock's, else where a saved "
                "network was heard, else the channel set above")
            .ui("visibleWhen", "active=true")));
    static const char* const kOverride[] = {"none", "open", "closed"};
    as.value("override", [this] { return apOverride_; }, kOverride)
        .annotate(TESSER_META(
            doc("Opened or closed for a while by the board's button, whatever the mode")
            .ui("visibleWhen", "override!=none")));

    Platform& p = dev.platform();
#if defined(TESSERKIT_MDNS_LIGHT)
    if (!p.mdns) p.mdns = espMdnsLight();
#elif !defined(TESSERKIT_NO_MDNS)
    if (!p.mdns) p.mdns = espMdns();
#endif
    mdnsService_ = p.mdns;
    if (mdnsService_) mdnsNode_ = &o.value("mdns", mdns_).persist()
                                       .annotate(TESSER_META(label("mDNS").ui("advanced")));
    // One line for System's index (ui.summary): the cards say it in detail.
    o.value("connection", [this] { return connection(); }).watch().annotate(TESSER_META(ui("hidden")));
}

// "channel 6", or "channel 6, not 1" when a channel lock wanted another (a
// lock that only prefers it, which joined elsewhere).
void Network::channelText(char* buf, size_t size) const {
    int n = snprintf(buf, size, "channel %u", static_cast<unsigned>(linkChannel_));
    if (lock_.channel && linkChannel_ != lock_.channel && n > 0 && static_cast<size_t>(n) < size) {
        snprintf(buf + n, size - static_cast<size_t>(n), ", not %u", static_cast<unsigned>(lock_.channel));
    }
}

std::string Network::connection() const {
    if (ethOnline_) return "Ethernet, " + ethIp_;
    if (linkUp_) {
        char ch[24];
        channelText(ch, sizeof(ch));
        return "Wi-Fi " + linkSsid_ + " (" + ch + "), " + linkIp_;
    }
    if (apUp_) return "Access point, " + apIp_;
    return "Offline";
}

void Network::start() {
    Platform& p = dev_.platform();
    if (!p.wifi) p.wifi = espWifi();
    wifi_ = p.wifi;
    if (!wifi_) {
        tesser::logError("tesserkit: Network has no Wi-Fi");
        return;
    }
    Device& dev = dev_;
    wifi_->begin(dev.hostname().c_str(), [&dev](Event e) { dev.post(std::move(e)); });
    if (!p.ipStack) p.ipStack = espIpStack();
    ipStack_ = p.ipStack;
    if (ipStack_) ipStack_->begin([&dev](Event e) { dev.post(std::move(e)); });
    if (txPower_) wifi_->txPower(txPower_);
    wifi_->powerSave(powerSave_);
    powerSaveGen_ = powerSaveNode_->generation();
    uint32_t now = static_cast<uint32_t>(dev.core().uptimeMs());
    if (eth_ && ethChoose_ && !ethChoose_(ethBoard_)) {
        eth_ = nullptr;
        ethWanted_ = false;
        ethState_ = "no board";
        ethStatus_->changed();
    }
    if (eth_) {
        if (eth_->begin(ethBoard_, dev.hostname().c_str(), ethConfig(true), [&dev](Event e) { dev.post(std::move(e)); })) {
            EthInfo i;
            if (eth_->info(i)) {
                memcpy(ethMacBytes_, i.mac, sizeof(ethMacBytes_));
                ethMac_ = formatMac(i.mac);
            }
            ethStaticOn_ = ethConfig().staticIp;
            if (!ethEnabled_) eth_->enabled(false);
            ethWaitUntilMs_ = now + kEthWaitMs;
        } else {
            tesser::logError("tesserkit: Ethernet didn't start");
            eth_ = nullptr;
            ethState_ = "didn't start";
        }
        ethStatus_->changed();
    }
    networksGen_ = networksNode_->generation();
    lock_ = lockRead_ = dev.channelLock();
    hostnameGen_ = dev.hostnameGeneration();
    if (mdnsNode_) mdnsGen_ = mdnsNode_->generation();
    apSettings_.seen();
    ethIpSettings_.seen();
    staModeGen_ = staModeNode_->generation();
    if (ethEnabledNode_) ethEnabledGen_ = ethEnabledNode_->generation();
    settings_.clear();
    settings_.add(networksNode_)
        .add(dev.hostnameGeneration())
        .add(mdnsNode_)
        .add(powerSaveNode_)
        .add(staModeNode_)
        .add(apSettings_);
    if (eth_) settings_.add(ethEnabledNode_).add(ethIpSettings_);
    settings_.seen();
    applyMdns();
    lostAtMs_ = now;
    join(now);
    updateAp(now);
    reportState();  // from the start: services waiting for the network see it
}

std::string Network::apPasswordInUse() {
    if (!apPassword_.empty() || !dev_.secure()) return apPassword_;
    if (apSecret_.empty()) {
        // 12 characters of a 32-letter alphabet without look-alikes (60
        // bits), typed from a phone.
        static const char kAlphabet[] = "abcdefghijkmnpqrstuvwxyz23456789";
        uint8_t r[12];
        dev_.core().random(r, sizeof(r));
        for (uint8_t b : r) apSecret_ += kAlphabet[b % (sizeof(kAlphabet) - 1)];
        apSecretNode_->changed();
    }
    return apSecret_;
}

IpConfig Network::ethConfig(bool warn) const { return ipConfig(ethStatic_, warn ? "Ethernet" : nullptr); }

const WifiNetwork* Network::find(const std::string& ssid) const {
    for (const WifiNetwork& n : networks_) {
        if (ssid == n.ssid) return &n;
    }
    return nullptr;
}

StaConfig Network::config(const WifiNetwork& n, bool warn) const {
    StaConfig c;
    std::string what = warn ? "\"" + std::string(n.ssid) + "\"" : std::string();
    static_cast<IpConfig&>(c) = ipConfig(n.ip, warn ? what.c_str() : nullptr);
    c.ssid = n.ssid;
    c.password = n.password;
    // Its access point only, when the last scan heard it (on the locked
    // channel, or by BSSID for a hidden network) or heard nothing; otherwise
    // any, rather than not joining at all. With a channel lock, any is the
    // strongest there, pinned, so the driver can't take one elsewhere; so it
    // is beside a service that needs the station awake, where the driver is
    // given the channel too and takes the first access point it finds there.
    uint8_t b[6];
    bool awake = dev_.stationAwake();
    const ScanResult* r = nullptr;
    if (n.bssid[0] && parseMac(n.bssid, b) && ((r = strongest(n, b)) || lastScan_.empty())) {
        c.bssidSet = true;
        memcpy(c.bssid, b, sizeof(b));
    } else if ((lock_.channel || awake) && (r = strongest(n, nullptr))) {
        c.bssidSet = true;
        memcpy(c.bssid, r->bssid, sizeof(c.bssid));
    }
    // The channel of the access point asked for: the driver looks there
    // first, rather than scan every channel again after a split scan.
    if (lock_.strict) c.channel = lock_.channel;
    else if (awake && r) c.channel = r->channel;
    return c;
}

const ScanResult* Network::strongest(const WifiNetwork& n, const uint8_t* pin) const {
    const ScanResult* best = nullptr;
    for (const ScanResult& r : lastScan_) {
        if (lock_.channel && r.channel != lock_.channel) continue;
        // A hidden network's record has an empty SSID, so a pin matches
        // by BSSID alone; without a pin an empty SSID names nothing.
        if (pin ? (memcmp(r.bssid, pin, sizeof(r.bssid)) != 0 || (!r.ssid.empty() && r.ssid != n.ssid))
                : r.ssid != n.ssid) {
            continue;
        }
        bool refused = false;
        for (uint8_t i = 0; !pin && i < refusedCount_; i++) {
            refused = refused || memcmp(r.bssid, refused_[i], sizeof(r.bssid)) == 0;
        }
        if (refused) continue;
        if (!best || r.rssi > best->rssi) best = &r;
    }
    return best;
}

bool Network::heard(const WifiNetwork& n) const {
    uint8_t b[6];
    bool pinned = n.bssid[0] && parseMac(n.bssid, b);
    for (const ScanResult& r : lastScan_) {
        // As in strongest(): a pinned hidden network is heard by its BSSID.
        if (r.ssid == n.ssid || (pinned && r.ssid.empty() && memcmp(r.bssid, b, sizeof(b)) == 0)) return true;
    }
    return false;
}

// A saved network the scan heard, but not the access point it is pinned to,
// or nothing of it on the locked channel.
bool Network::pinMissed() const {
    for (const WifiNetwork& n : networks_) {
        uint8_t b[6];
        bool pinned = n.bssid[0] && parseMac(n.bssid, b);
        if ((pinned || lock_.channel) && heard(n) && !strongest(n, pinned ? b : nullptr)) return true;
    }
    return false;
}

bool Network::stationKeptAway() const {
    return staMode_ == StationMode::Never || (staMode_ == StationMode::Fallback && ethOnline_ && ethLease_);
}

// The station gives Ethernet time for a lease, at start and after a link.
bool Network::ethWaits(uint32_t nowMs) const {
    return staMode_ == StationMode::Fallback && eth_ && ethEnabled_ && !ethStaticOn_ &&
           ethWaitLeft(nowMs);
}

// Not the time's sign: a wait that ended long ago would be 2^31 ms ahead
// again after 24.8 days, and the station would wait that long to rejoin.
bool Network::ethWaitLeft(uint32_t nowMs) const {
    uint32_t left = ethWaitUntilMs_ - nowMs;
    return left > 0 && left <= kEthWaitMs;
}

// Joins, or leaves, as the mode and Ethernet now say.
void Network::applyStation(uint32_t nowMs) {
    if (stationKeptAway()) {
        if (sta_ == Sta::Connected || sta_ == Sta::Connecting) wifi_->disconnect();
        if (sta_ == Sta::Connected) lost(nowMs);
        sta_ = Sta::Idle;
    } else if (sta_ == Sta::Idle) {
        backoff_ = 0;
        handshakeRetried_ = false;
        join(nowMs);
    }
}

void Network::join(uint32_t nowMs) {
    if (networks_.empty() || stationKeptAway()) {
        sta_ = Sta::Idle;
        return;
    }
    if (ethWaits(nowMs)) {
        sta_ = Sta::Waiting;
        retryAtMs_ = ethWaitUntilMs_;
        return;
    }
    sta_ = Sta::Scanning;
    pinRescans_ = 0;
    refusedCount_ = 0;
    full_ = false;  // a new round
    if (!startScan(true, nowMs)) wait(nowMs);
}

bool Network::startScan(bool forJoin, uint32_t nowMs) {
    if (forJoin) scanForJoin_ = true;
    if (scanning_ || splitScan_) return true;  // a scan, or a slice of one
    if (!splitScanWanted()) {
        if (!wifi_->scan()) {
            tesser::logWarning("tesserkit: Wi-Fi scan didn't start");
            return false;
        }
        scanning_ = true;
        scanStartMs_ = nowMs;
        scanWasSplit_ = false;
        return true;
    }
    splitScan_ = true;
    scanWasSplit_ = true;
    gathered_.clear();
    return startChannelScan(kFirstScanChannel, nowMs);
}

bool Network::startChannelScan(uint8_t channel, uint32_t nowMs) {
    splitChannel_ = channel;
    if (!wifi_->scan(channel)) {
        tesser::logWarning("tesserkit: Wi-Fi scan didn't start");
        splitScan_ = false;
        gathered_.clear();
        return false;
    }
    scanning_ = true;
    scanStartMs_ = nowMs;
    return true;
}

// One channel's records, into the split scan's: kMaxGathered in all, the
// strongest, but a saved network's before any other.
void Network::gather(std::vector<ScanResult>& results) {
    auto rank = [this](const ScanResult& r) {
        bool ours = find(r.ssid) != nullptr;
        uint8_t b[6];
        for (const WifiNetwork& n : networks_) {
            // As in heard(): a pinned hidden network, by its BSSID.
            ours = ours || (r.ssid.empty() && n.bssid[0] && parseMac(n.bssid, b) && memcmp(r.bssid, b, sizeof(b)) == 0);
        }
        return r.rssi + (ours ? 1000 : 0);
    };
    for (ScanResult& r : results) {
        if (gathered_.size() >= kMaxGathered) {
            size_t least = 0;
            for (size_t i = 1; i < gathered_.size(); i++) {
                if (rank(gathered_[i]) < rank(gathered_[least])) least = i;
            }
            if (rank(r) <= rank(gathered_[least])) continue;
            gathered_.erase(gathered_.begin() + static_cast<std::ptrdiff_t>(least));
        }
        gathered_.push_back(std::move(r));
    }
}

void Network::scanDone(const std::vector<ScanResult>& results, uint32_t nowMs) {
    scanning_ = false;
    splitScan_ = false;  // a split scan finishes here, with the gather whole
    bool wasSplit = scanWasSplit_;
    scanWasSplit_ = false;
    gathered_.clear();
    lastScan_ = results;
    // The listings show named networks only: a hidden network's record
    // has an empty SSID (its BSSID and channel stay in lastScan_).
    apsScan_.clear();
    for (const ScanResult& r : results)
        if (!r.ssid.empty()) apsScan_.push_back(r);
    apsNode_->changed();
    // Where the strongest saved network is: the nodes that joined it are on
    // its channel, and an access point that comes up instead goes there too.
    // Kept while a saved network is still heard there, so two of them on
    // different channels don't move it at each scan, and when a scan hears
    // none (a phone's hotspot gone for a while), so the access points of a
    // field don't move back one by one.
    const ScanResult* saved = nullptr;
    bool stays = false;
    for (const ScanResult& r : lastScan_) {
        if (!find(r.ssid)) continue;
        if (r.channel == heardChannel_) stays = true;
        if (!saved || r.rssi > saved->rssi) saved = &r;
    }
    if (saved && saved->channel && !stays) heardChannel_ = saved->channel;
    // One entry per network, strongest first, with its access points.
    // Hidden records (empty SSID) are not entries: a name can't be shown.
    std::vector<std::vector<const ScanResult*>> groups;
    for (const ScanResult& r : results) {
        if (r.ssid.empty()) continue;
        bool found = false;
        for (auto& g : groups) {
            if (g[0]->ssid != r.ssid) continue;
            size_t at = 0;
            while (at < g.size() && g[at]->rssi >= r.rssi) at++;
            g.insert(g.begin() + static_cast<std::ptrdiff_t>(at), &r);
            found = true;
            break;
        }
        if (!found) groups.push_back({&r});
    }
    // Strongest first, in the order heard among equals: an insertion sort,
    // much smaller than std::stable_sort for the few networks a scan hears.
    for (size_t i = 1; i < groups.size(); i++) {
        for (size_t j = i; j > 0 && groups[j - 1][0]->rssi < groups[j][0]->rssi; j--) {
            std::swap(groups[j - 1], groups[j]);
        }
    }
    for (tesser::Pending& p : scanWaiters_) {
        p.replyWith([&groups](tesser::JsonWriter& w) {
            w.beginArray();
            for (const auto& g : groups) {
                const ScanResult& r = *g[0];
                w.beginObject();
                w.key("ssid");
                w.string(r.ssid);
                w.key("rssi");
                w.integer(r.rssi);
                w.key("channel");
                w.uinteger(r.channel);
                w.key("secure");
                w.boolean(r.secure);
                w.key("accessPoints");
                w.beginArray();
                for (const ScanResult* a : g) {
                    w.beginObject();
                    w.key("bssid");
                    w.string(formatMac(a->bssid));
                    w.key("rssi");
                    w.integer(a->rssi);
                    w.key("channel");
                    w.uinteger(a->channel);
                    w.endObject();
                }
                w.endArray();
                w.endObject();
            }
            w.endArray();
        });
    }
    scanWaiters_.clear();
    if (!scanForJoin_) return;
    scanForJoin_ = false;
    if (sta_ != Sta::Scanning) return;
    // A scan can miss an access point that is there (one in five, at
    // -43 dBm, on the bench of 2026-11-25): a network heard without its
    // pinned access point is scanned for again before any of its access
    // points will do.
    if (pinRescans_ < kPinRescans && pinMissed()) {
        if (startScan(true, nowMs)) {
            pinRescans_++;
            return;
        }
        scanForJoin_ = false;
    }
    // Saved networks in range, strongest first (on the locked channel; a
    // lock that only prefers it takes any channel when none is heard
    // there); if none is, every saved network in order (a hidden one
    // shows only by its pinned BSSID), but those a strict lock keeps away.
    candidates_.clear();
    std::vector<int> rssi;  // of each candidate, kept sorted strongest first (a few at most)
    for (int pass = lock_.channel ? 0 : 1; pass < 2 && candidates_.empty(); pass++) {
        for (const WifiNetwork& n : networks_) {
            // Its access point's signal when it has one (and it was heard).
            StaConfig c = config(n);
            int best = -1000;
            for (const ScanResult& r : results) {
                // A pinned hidden network is heard by its BSSID, with an
                // empty SSID: the BSSID filter below keeps it to the pin,
                // and an empty SSID with no pin heard names nothing.
                if ((r.ssid != n.ssid && !(r.ssid.empty() && c.bssidSet)) || r.rssi <= best ||
                    (!pass && r.channel != lock_.channel)) {
                    continue;
                }
                if (c.bssidSet && memcmp(r.bssid, c.bssid, sizeof(c.bssid)) != 0) continue;
                best = r.rssi;
            }
            if (best == -1000) continue;
            size_t at = 0;
            while (at < rssi.size() && rssi[at] >= best) at++;
            rssi.insert(rssi.begin() + static_cast<std::ptrdiff_t>(at), best);
            candidates_.insert(candidates_.begin() + static_cast<std::ptrdiff_t>(at), n.ssid);
        }
        if (lock_.strict) break;
    }
    if (!candidates_.empty()) {
        unheardRounds_ = 0;
    } else if (wasSplit && unheardRounds_ % kUnheardEvery != 0) {
        // Nothing was heard: an attempt would scan every channel again
        // (hidden networks only need it), which is what a split scan
        // avoids. Try every kUnheardEvery-th round; a network that
        // returns is heard by the next gather, throttle or not.
        unheardRounds_++;
        wait(nowMs);
        return;
    } else {
        unheardRounds_++;
        for (const WifiNetwork& n : networks_) {
            if (!lock_.strict || !heard(n)) {
                candidates_.push_back(n.ssid);
            } else {
                failure_ = "\"" + std::string(n.ssid) + "\": not on channel " + std::to_string(lock_.channel);
            }
        }
    }
    candidate_ = 0;
    connectNext(nowMs);
}

void Network::announceChannel(const WifiNetwork& n) {
    Platform& p = dev_.platform();
    if (!p.nowtp) return;
    // The access point we are about to join, else the strongest of this
    // network the last scan heard; not heard, a strictly locked channel.
    const ScanResult* best = nullptr;
    for (const ScanResult& r : lastScan_) {
        // A hidden network's record is empty-SSIDs, kept to its pin.
        if (r.ssid != n.ssid && !(r.ssid.empty() && current_.bssidSet)) continue;
        if (current_.bssidSet && memcmp(r.bssid, current_.bssid, sizeof(current_.bssid)) != 0) continue;
        if (!best || r.rssi > best->rssi) best = &r;
    }
    uint8_t ch = best ? best->channel : current_.channel;
    // Unknown, or already on it: nothing to tell.
    if (!ch || p.nowtp->status().channel == ch) return;
    p.nowtp->announceChannelChange(ch);
}

void Network::connectNext(uint32_t nowMs) {
    while (candidate_ < candidates_.size()) {
        const WifiNetwork* n = find(candidates_[candidate_++]);
        if (!n) continue;
        refusedCount_ = 0;
        if (connectTo(*n, nowMs)) return;
    }
    showFailure();
    wait(nowMs);
}

bool Network::connectTo(const WifiNetwork& n, uint32_t nowMs) {
    current_ = config(n, true);  // applied
    announceChannel(n);
    if (!wifi_->connect(current_)) return false;
    sta_ = Sta::Connecting;
    sinceMs_ = nowMs;
    associated_ = false;
    return true;
}

void Network::connectOther(uint32_t nowMs) {
    // Asked for by its address, the driver tries no other: one that refuses
    // (a mesh steering its load) would be asked at every round.
    const WifiNetwork* n = current_.bssidSet ? find(current_.ssid) : nullptr;
    uint8_t pin[6];
    bool pinned = n && n->bssid[0] && parseMac(n->bssid, pin) && memcmp(pin, current_.bssid, sizeof(pin)) == 0;
    if (n && !pinned && refusedCount_ < kApsPerRound - 1) {
        memcpy(refused_[refusedCount_++], current_.bssid, sizeof(current_.bssid));
        if (strongest(*n, nullptr) && connectTo(*n, nowMs)) return;
    }
    connectNext(nowMs);
}

// Told once for each new reason.
void Network::showFailure() {
    if (!failure_.empty() && failure_ != failureShown_) {
        failureShown_ = failure_;
        failed_->emit("Couldn't join " + failure_);
    }
}

void Network::failed(const std::string& why) {
    failure_ = "\"" + current_.ssid + "\": " + why;
    tesser::logWarning("tesserkit: couldn't join %s", failure_.c_str());
}

void Network::wait(uint32_t nowMs) {
    sta_ = Sta::Waiting;
    retryAtMs_ = nowMs + (full_ ? kFullRetryMs : kBackoffMs[backoff_]);
    if (backoff_ + 1u < kBackoffSteps) backoff_++;
}

void Network::connected(uint32_t nowMs) {
    sta_ = Sta::Connected;
    refusedCount_ = 0;
    backoff_ = 0;
    handshakeRetried_ = false;
    full_ = false;
    connectedAtMs_ = nowMs;
    failure_.clear();
    failureShown_.clear();
    StaInfo info;
    linkUp_ = true;
    if (wifi_->staInfo(info)) {
        linkSsid_ = info.ssid;
        linkIp_ = formatIpv4(info.ip);
        staAddr_ = info.ip;
        linkChannel_ = info.channel;
        linkBssid_ = formatMac(info.bssid);
    } else {
        linkSsid_ = current_.ssid;
    }
    staStatus_->changed();
    tesser::logWarning("tesserkit: joined \"%s\" as %s", linkSsid_.c_str(), linkIp_.c_str());
    joined_->emit(linkIp_.empty() ? linkSsid_ : linkIp_ + " on " + linkSsid_);
    if (linkChannel_) dev_.channel(linkChannel_);
    if (apUp_) apStatus_->changed();  // its channel is the station's now
}

void Network::lost(uint32_t nowMs) {
    linkUp_ = false;
    linkSsid_.clear();
    linkIp_.clear();
    linkBssid_.clear();
    linkChannel_ = 0;
    staAddr_ = 0;
    staStatus_->changed();
    lostAtMs_ = nowMs;
}

void Network::ethLink(bool up, uint32_t nowMs) {
    if (up == ethLink_) return;
    ethLink_ = up;
    if (up) {
        EthInfo i;
        if (eth_->info(i)) ethMbps_ = i.mbps;
        ethStatus_->changed();
        ethWaitUntilMs_ = nowMs + kEthWaitMs;  // the station waits for DHCP
        return;
    }
    if (ethOnline_) tesser::logWarning("tesserkit: Ethernet down");
    ethDown(nowMs);
}

// Ethernet has an address (or a new one): from an event, a settings change,
// or found by polling (link-local).
void Network::ethGotIp(uint32_t nowMs) {
    EthInfo i;
    if (!eth_->info(i) || !i.ip) return;
    // Only a lease shows a network beyond the cable, which the station
    // can leave to Ethernet: not a static address, nor a link-local one.
    bool lease = !ethStaticOn_ && !linkLocal(i.ip);
    bool was = ethOnline_;
    ethGateway_ = i.gateway;
    if (was && i.ip == ethAddr_ && lease == ethLease_) return;
    ethOnline_ = ethLink_ = true;
    ethLease_ = lease;
    ethAddr_ = i.ip;
    ethIp_ = formatIpv4(i.ip);
    ethMbps_ = i.mbps;
    ethStatus_->changed();
    tesser::logWarning("tesserkit: Ethernet up as %s", ethIp_.c_str());
    ethJoined_->emit(ethIp_ + " on Ethernet" + (linkLocal(i.ip) ? " (link-local)" : ""));
    if (!was) connectedAtMs_ = nowMs;  // clients on the access point follow the new address
    applyStation(nowMs);
}

// Ethernet lost its address; the station waits `waitMs` more for a new one.
void Network::ethDown(uint32_t nowMs, uint32_t waitMs) {
    bool was = ethOnline_;
    // The station waits for this cable: it needn't any more.
    bool waited = sta_ == Sta::Waiting && ethWaitLeft(nowMs);
    ethWaitUntilMs_ = nowMs + waitMs;
    ethOnline_ = false;
    ethLease_ = false;
    ethGateway_ = 0;
    ethIp_.clear();
    ethAddr_ = 0;
    ethMbps_ = 0;
    ethStatus_->changed();
    if (was) lostAtMs_ = nowMs;
    if (was ? sta_ == Sta::Idle || sta_ == Sta::Waiting : waited) {
        backoff_ = 0;
        handshakeRetried_ = false;
        join(nowMs);
    }
}

void Network::event(const Event& e) {
    if (!wifi_) return;
    uint32_t now = dev_.loopMs();  // the tick()'s time, which these are compared with
    switch (e.type) {
        case Event::Type::EthLink:
            if (eth_) ethLink(e.value != 0, now);
            break;
        case Event::Type::EthGotIp:
            if (eth_) ethGotIp(now);
            break;
        case Event::Type::ScanDone: {
            // Fetched even when no scan waits for it any more (one that
            // timed out): the platform frees its list as it hands it over.
            std::vector<ScanResult> results = wifi_->scanResults();
            if (!scanning_) break;
            if (splitScan_) {
                // One channel of the gather: the scan's rules read only
                // the whole gather, so nothing is decided yet. The
                // driver is back on the home channel now; the pause
                // there (tick()) lets NowTP hear us before the next.
                scanning_ = false;
                gather(results);
                if (splitChannel_ < kLastScanChannel) {
                    splitPauseUntilMs_ = now + kSplitScanPauseMs;
                    break;
                }
                splitScan_ = false;
                std::vector<ScanResult> all;
                all.swap(gathered_);
                scanDone(all, now);
                break;
            }
            scanDone(results, now);
            break;
        }
        case Event::Type::StaAssociated:
            if (sta_ == Sta::Connecting && !associated_) {
                associated_ = true;
                sinceMs_ = now;  // the address's own time starts
            }
            break;
        case Event::Type::StaGotIp:
            if (sta_ == Sta::Connecting || sta_ == Sta::Connected) connected(now);
            break;
        case Event::Type::StaDisconnected:
            if (static_cast<StaReason>(e.value) == StaReason::Left) break;
            if (sta_ == Sta::Scanning && splitScan_) {
                // A disconnect mid-scan: the gather is partial, so the
                // scan's rules must not read it. Start the round again
                // from the first channel.
                scanning_ = false;
                splitScan_ = false;
                gathered_.clear();
                scanForJoin_ = false;
                join(now);
            } else if (sta_ == Sta::Connecting) {
                if (static_cast<StaReason>(e.value) == StaReason::Full) full_ = true;
                failed(joinFailure(static_cast<StaReason>(e.value), e.text));
                // A handshake failure (a wrong key, a stale session, memory:
                // the platform cannot tell them apart) is retried once after
                // a short delay, before the ladder escalates. The retry is a
                // whole round (join() scans again), so a stale session that
                // has cleared is joined by it.
                if (static_cast<StaReason>(e.value) == StaReason::Handshake && !handshakeRetried_) {
                    handshakeRetried_ = true;
                    showFailure();
                    sta_ = Sta::Waiting;
                    retryAtMs_ = now + kHandshakeRetryMs;
                } else {
                    connectOther(now);
                }
            } else if (sta_ == Sta::Connected) {
                tesser::logWarning("tesserkit: lost \"%s\" (%s)", linkSsid_.c_str(), e.text.c_str());
                lost(now);
                join(now);
            }
            break;
        case Event::Type::ApClients:
            if (apUp_) setApClients(e.value);
            break;
        default:
            break;
    }
    // An interface came or went: the default route follows. And what
    // empties the DNS servers' list: an association or a cable's link starts
    // a DHCP client, an address comes or goes (DnsEmpty).
    switch (e.type) {
        case Event::Type::StaAssociated:
        case Event::Type::StaGotIp:
        case Event::Type::StaDisconnected:
        case Event::Type::EthLink:
        case Event::Type::EthGotIp:
        case Event::Type::DnsEmpty:
            updateRoute();
            refillDns(now);
            break;
        default:
            break;
    }
}

// The interface traffic beyond the interfaces' own subnets goes through:
// Ethernet while it has a gateway (its lease's router, or a static one),
// else the station while it is joined, else Ethernet with any address (its
// own subnet only). A cable without a router (a computer, a show network
// without DHCP, a static address without a gateway) then leaves the internet
// to the station: as the default, it would take every connection beyond its
// subnet and drop them (seen on board B, 2026-10-21: a link-local cable and
// a joined station, every HTTPS request "server unreachable").
bool Network::routeVia(NetIf& out) const {
    bool eth = eth_ && ethOnline_;
    if (eth && ethGateway_) {
        out = NetIf::Ethernet;
    } else if (sta_ == Sta::Connected && staAddr_) {
        out = NetIf::Station;
    } else if (eth) {
        out = NetIf::Ethernet;
    } else {
        return false;  // neither has an address: the next one decides
    }
    return true;
}

// The IP stack keeps the interface set until it is set again, so a change is
// set at once: from the events above, or the next poll if one was lost.
void Network::updateRoute() {
    NetIf n;
    if (!ipStack_ || !routeVia(n) || (routeSet_ && n == route_)) return;
    ipStack_->setDefault(n);
    routeSet_ = true;
    route_ = n;
    dev_.routeChanged();
}

// The IP stack has one list of DNS servers for every interface. A lease's
// servers come in its acknowledgement, seconds before its address (the
// address check, ACD), and the stack empties the list whenever an interface
// starts its DHCP client (a station associating, a cable's link) or takes a
// static address: a station trying to join in those seconds left a device
// on Ethernet without names until the lease's renewal, hours later. So an
// empty list is filled again from the default route's interface first, then
// the other: its static server, or its lease renewed, whose acknowledgement
// brings the lease's servers back (DESIGN.md section 5.2). A static address without a server
// of its own, or a link-local one, gives none: the next interface does.
void Network::refillDns(uint32_t nowMs) {
    if (!ipStack_ || ipStack_->dnsServer()) return;
    struct Option {
        NetIf netif;
        bool up;
        bool staticIp;
        uint32_t dns;
        bool lease;
    };
    IpConfig eth = ethConfig();
    Option options[] = {
        {NetIf::Ethernet, eth_ && ethOnline_, ethStaticOn_, eth.dns, ethLease_},
        {NetIf::Station, sta_ == Sta::Connected && staAddr_ != 0, current_.staticIp, current_.dns, !current_.staticIp},
    };
    NetIf first;
    if (routeVia(first) && first == NetIf::Station) std::swap(options[0], options[1]);
    for (const Option& o : options) {
        if (!o.up) continue;
        if (o.staticIp) {
            if (!o.dns) continue;
            ipStack_->setDnsServer(o.dns);
            return;
        }
        if (!o.lease) continue;
        size_t i = static_cast<size_t>(o.netif);
        if (renewed_[i] && nowMs - renewedAtMs_[i] < kRenewMs) return;  // its answer is on its way
        if (ipStack_->renewLease(o.netif)) {
            renewed_[i] = true;
            renewedAtMs_[i] = nowMs;
            return;
        }
    }
}

// The interfaces' state as the platform keeps it. The events that report
// it pass through the device's bounded queue, which a burst (MQTT's retained
// commands, peers flapping) during a long stall of the device's task (an OTA
// chunk, a sign-in) can fill: a lost edge is caught up here, so a dead cable
// or a lost access point can't keep the station away or the device online.
void Network::poll(uint32_t nowMs) {
    if (eth_) {
        EthInfo i;
        if (eth_->info(i)) {
            if (!i.link) {
                if (ethLink_) ethLink(false, nowMs);
            } else {
                if (!ethLink_) ethLink(true, nowMs);
                if (i.ip && (!ethOnline_ || i.ip != ethAddr_)) {
                    ethGotIp(nowMs);  // a new address: link-local (AutoIP posts no event), or a lost EthGotIp
                } else if (i.ip && i.gateway != ethGateway_) {
                    ethGateway_ = i.gateway;  // the same address, another gateway
                } else if (!i.ip && ethOnline_) {
                    tesser::logWarning("tesserkit: Ethernet lost its address");
                    ethDown(nowMs, kEthWaitMs);  // DHCP may give it back
                }
            }
        }
    }
    StaInfo info;
    if (sta_ == Sta::Connected) {
        if (!wifi_->staInfo(info)) {
            tesser::logWarning("tesserkit: lost \"%s\"", linkSsid_.c_str());
            lost(nowMs);
            join(nowMs);
        } else if (info.ip && info.ip != staAddr_) {
            staAddr_ = info.ip;
            linkIp_ = formatIpv4(info.ip);
            staStatus_->changed();
        }
    } else if (sta_ == Sta::Connecting) {
        if (associated_ && wifi_->staInfo(info) && info.ip) connected(nowMs);  // its address came, though the event didn't
    } else if (wifi_->staInfo(info)) {
        // Joined, though the station counts on nothing: a late event said
        // the attempt failed (a disconnection from before it). Idle wants
        // no station (kept away by Ethernet, off, nothing saved): it
        // leaves. Otherwise it is the network it was after.
        if (sta_ == Sta::Idle) {
            wifi_->disconnect();
        } else if (info.ip) {
            connected(nowMs);
        }
    }
    if (apUp_) setApClients(wifi_->apClients());
    updateRoute();  // an event that would have, lost
    refillDns(nowMs);
}

void Network::setApClients(int32_t n) {
    if (n == apClients_) return;
    apClients_ = n;
    dev_.apClients(n);
    apStatus_->changed();
}

void Network::checkSettings(uint32_t nowMs) {
    ChannelLock lock = dev_.channelLock();
    if (lock != lockRead_) {
        lockRead_ = lock;
        settingsAtMs_ = nowMs;
    }
    if (settings_.changed()) settingsAtMs_ = nowMs;
    if (nowMs - settingsAtMs_ < kApplyAfterMs) return;
    if (networksNode_->generation() != networksGen_ || lock_ != lockRead_) {
        networksGen_ = networksNode_->generation();
        if (apUp_ && lock_.channel != lockRead_.channel) closeAp();  // restarted on the new channel by updateAp()
        lock_ = lockRead_;
        backoff_ = 0;
        handshakeRetried_ = false;
        failureShown_.clear();  // a failure with the new settings is news
        if (sta_ == Sta::Connected) {
            // Reconnect only if the joined network changed or went away.
            const WifiNetwork* n = find(current_.ssid);
            StaConfig c = n ? config(*n) : StaConfig();
            // An access point set: only if it isn't the one joined. A
            // channel lock: if the joined one is elsewhere (and, to prefer
            // it, the last scan heard the network there).
            StaInfo joined;
            bool info = wifi_->staInfo(joined);
            uint8_t b[6];
            bool pinned = n && n->bssid[0] && parseMac(n->bssid, b) && c.bssidSet && memcmp(b, c.bssid, sizeof(b)) == 0;
            bool otherAp = (pinned && (!info || memcmp(joined.bssid, c.bssid, sizeof(c.bssid)) != 0)) ||
                           (n && lock_.channel && (!info || joined.channel != lock_.channel) &&
                            (lock_.strict || strongest(*n, nullptr)));
            if (!n || c.password != current_.password ||
                static_cast<const IpConfig&>(c) != static_cast<const IpConfig&>(current_) || otherAp) {
                wifi_->disconnect();
                lost(nowMs);
                join(nowMs);
            } else {
                current_ = c;  // the access point it is on, from now on
            }
        } else {
            if (sta_ == Sta::Connecting) wifi_->disconnect();
            join(nowMs);
        }
    }
    if (dev_.hostnameGeneration() != hostnameGen_) {  // its setting, or the name
        hostnameGen_ = dev_.hostnameGeneration();
        wifi_->hostname(dev_.hostname().c_str());
        if (eth_) eth_->hostname(dev_.hostname().c_str());
        applyMdns();
    }
    if (mdnsNode_ && mdnsNode_->generation() != mdnsGen_) {
        mdnsGen_ = mdnsNode_->generation();
        applyMdns();
    }
    if (powerSaveNode_->generation() != powerSaveGen_) {
        powerSaveGen_ = powerSaveNode_->generation();
        wifi_->powerSave(powerSave_);
    }
    if (staModeNode_->generation() != staModeGen_) {
        staModeGen_ = staModeNode_->generation();
        applyStation(nowMs);
    }
    if (eth_ && ethEnabledNode_->generation() != ethEnabledGen_) {
        ethEnabledGen_ = ethEnabledNode_->generation();
        eth_->enabled(ethEnabled_);
        if (!ethEnabled_) ethLink(false, nowMs);  // the link goes with the MAC
    }
    if (eth_ && ethIpSettings_.changed()) ethReaddress(nowMs);
    if (apSettings_.changed()) {
        if (apUp_) closeAp();  // restarted with the new settings by updateAp()
    }
}

void Network::ethReaddress(uint32_t nowMs) {
    IpConfig c = ethConfig(true);
    ethStaticOn_ = c.staticIp;
    eth_->address(c);
    // The old address goes with the old settings: a static one is there at
    // once, a lease when DHCP answers (EthGotIp), which the station waits for
    // as after a link.
    EthInfo i;
    if (ethLink_ && eth_->info(i) && i.ip) {
        ethGotIp(nowMs);
    } else {
        ethDown(nowMs, ethLink_ ? kEthWaitMs : 0);
    }
}

void Network::applyMdns() {
    if (mdnsService_) mdnsService_->set(mdns_, dev_.hostname().c_str(), dev_.version().c_str(), dev_.httpPort());
}

void Network::overrideAp(ApOverride o, uint32_t ms) {
    if (o != apOverride_) apStatus_->changed();
    apOverride_ = o;
    apOverrideUntilMs_ = dev_.loopMs() + ms;
}

void Network::updateAp(uint32_t nowMs) {
    // An override ends when its time is up, an opened access point's once
    // no station is joined to it.
    if (apOverride_ != ApOverride::None && static_cast<int32_t>(nowMs - apOverrideUntilMs_) >= 0 &&
        !(apOverride_ == ApOverride::Open && apClients_ > 0)) {
        apOverride_ = ApOverride::None;
        apStatus_->changed();
    }
    // Recovery: a device without a network is always reachable; one with
    // Ethernet gives its cable the fallback's time first.
    bool recovery = networks_.empty();
    bool want;
    if (apOverride_ != ApOverride::None) {
        want = apOverride_ == ApOverride::Open;
    } else if (apMode_ == ApMode::Always || (recovery && !eth_)) {
        want = true;
    } else if (apMode_ == ApMode::Never && !recovery) {
        want = false;
    } else if (online()) {
        want = apUp_ && nowMs - connectedAtMs_ < kApLingerMs;
    } else {
        want = apUp_ || nowMs - lostAtMs_ >= kApFallbackMs;
    }
    uint8_t channel = apChannelWanted();
    if (want && !apUp_ && (!apRefused_ || nowMs - apRefusedAtMs_ >= kApRetryMs)) {
        startAp(channel, nowMs);
    } else if (want && apUp_ && channel != apStartedOn_ && !online() && apClients_ == 0 && sta_ == Sta::Waiting) {
        // A saved network heard on another channel since it came up: it
        // moves there, between the station's rounds and only while nobody
        // is on it, so no phone is cut off and no attempt is disturbed.
        tesser::logWarning("tesserkit: access point moving to channel %u, where a saved network is",
                           static_cast<unsigned>(channel));
        closeAp();
        startAp(channel, nowMs);
    } else if (!want && apUp_) {
        closeAp();
    }
    bool captive = apUp_ && !online();
    if (captive != captive_) {
        captive_ = captive;
        wifi_->captivePortal(captive);
    }
}

// Its address and clients go with it: updateAp() may not start it again (the
// station joined meanwhile, or the platform refuses).
void Network::closeAp() {
    wifi_->stopAp();
    apUp_ = false;
    apAddr_ = 0;
    apIp_.clear();
    apClients_ = 0;
    dev_.apClients(0);
    apStatus_->changed();
}

uint8_t Network::apChannelWanted() const {
    if (lock_.channel) return lock_.channel;
    return heardChannel_ ? heardChannel_ : apChannel_;
}

bool Network::startAp(uint8_t channel, uint32_t nowMs) {
    ApConfig c;
    c.ssid = apSsid();
    c.password = apPasswordInUse();
    c.channel = channel;
    c.hidden = apHidden_;
    c.maxConnections = apMaxConnections_;
    // NowTP's nodes nearby that follow this one move with it at once,
    // rather than after a missed frame (as before the station joins).
    Platform& p = dev_.platform();
    if (p.nowtp && p.nowtp->status().channel != channel) p.nowtp->announceChannelChange(channel);
    if (!wifi_->startAp(c)) {
        // Said once, not at every retry.
        if (!apRefused_) {
            tesser::logWarning("tesserkit: access point \"%s\" didn't start on channel %u", c.ssid.c_str(),
                               static_cast<unsigned>(channel));
        }
        apRefused_ = true;
        apRefusedAtMs_ = nowMs;
        return false;
    }
    apRefused_ = false;
    apUp_ = true;
    apStartedOn_ = channel;
    apAddr_ = wifi_->apIp();
    apIp_ = formatIpv4(apAddr_);
    apClients_ = 0;
    dev_.apClients(0);
    apStatus_->changed();
    if (apPassword_.empty() && !c.password.empty()) {
        tesser::logWarning("tesserkit: access point \"%s\" at %s on channel %u, password %s (secure mode)",
                           c.ssid.c_str(), apIp_.c_str(), static_cast<unsigned>(channel), c.password.c_str());
    } else {
        tesser::logWarning("tesserkit: access point \"%s\" at %s on channel %u", c.ssid.c_str(), apIp_.c_str(),
                           static_cast<unsigned>(channel));
    }
    return true;
}

void Network::tick(uint32_t nowMs) {
    if (!wifi_) return;
    checkSettings(nowMs);
    if (scanning_ && nowMs - scanStartMs_ > kScanTimeoutMs) {
        tesser::logWarning("tesserkit: Wi-Fi scan timed out");
        if (splitScan_) {  // a slice: the gather goes with it
            splitScan_ = false;
            gathered_.clear();
        }
        scanDone({}, nowMs);
    }
    // A split scan's next channel, once the pause on the home channel
    // has run: the driver returns there between slices.
    if (splitScan_ && !scanning_ && static_cast<int32_t>(nowMs - splitPauseUntilMs_) >= 0) {
        if (!startChannelScan(static_cast<uint8_t>(splitChannel_ + 1), nowMs)) {
            if (scanForJoin_) {
                scanForJoin_ = false;
                wait(nowMs);
            } else {
                for (tesser::Pending& p : scanWaiters_) p.fail(Status::Busy, "the radio can't scan now");
                scanWaiters_.clear();
            }
        }
    }
    if (sta_ == Sta::Connecting && nowMs - sinceMs_ > (associated_ ? kAddressTimeoutMs : kConnectTimeoutMs)) {
        wifi_->disconnect();
        failed(associated_ ? "no address (DHCP)" : "no answer");
        connectOther(nowMs);
    } else if (sta_ == Sta::Waiting && static_cast<int32_t>(nowMs - retryAtMs_) >= 0) {
        join(nowMs);
    }
    // A requested scan waits for an attempt to associate or fail: the radio
    // can't scan while it joins.
    if (scanWanted_ && !(sta_ == Sta::Connecting && !associated_)) {
        scanWanted_ = false;
        if (!startScan(false, nowMs)) {
            for (tesser::Pending& p : scanWaiters_) p.fail(Status::Busy, "the radio can't scan now");
            scanWaiters_.clear();
        }
    }
    if (nowMs - polledAtMs_ >= kPollMs) {
        polledAtMs_ = nowMs;
        poll(nowMs);
    }
    updateAp(nowMs);
    reportState();
    updateAddress();
    updateStatus(nowMs);
    // The light responder (DESIGN section 5.2) polls and re-probes from here;
    // ESP-IDF's mdns does none of this, so the calls are no-ops by default.
    if (mdnsService_) {
        mdnsService_->address(NetIf::Station, staAddr_);
        mdnsService_->address(NetIf::Ethernet, ethAddr_);
        mdnsService_->address(NetIf::AccessPoint, apAddr_);
        mdnsService_->tick(nowMs);
    }
}

namespace {

// Whether `s` reads `a`, `b`, `c` in a row: compared in place, so a state
// that hasn't changed costs no allocation (this runs every tick).
bool reads(const std::string& s, std::string_view a, std::string_view b, std::string_view c) {
    return s.size() == a.size() + b.size() + c.size() && s.compare(0, a.size(), a) == 0 &&
           s.compare(a.size(), b.size(), b) == 0 && s.compare(a.size() + b.size(), c.size(), c) == 0;
}

}  // namespace

// Each interface's state, in words: what it does, or why it doesn't. A
// state is a fixed text, or a fixed text around one string (an SSID, the
// last failure); the node's string is rebuilt only when that changes.
void Network::updateStatus(uint32_t nowMs) {
    std::string_view pre, mid, post;  // the text: `pre`, then `mid`, then `post`
    char ch[24];
    if (staMode_ == StationMode::Never) {
        pre = "off";
    } else if (networks_.empty()) {
        pre = "no network saved";
    } else {
        switch (sta_) {
            case Sta::Connected:
                channelText(ch, sizeof(ch));
                pre = "connected on ";
                mid = ch;
                break;
            case Sta::Connecting:
                pre = associated_ ? "getting an address from \"" : "joining \"";
                mid = current_.ssid;
                post = "\"";
                break;
            case Sta::Scanning: pre = "looking for networks"; break;
            case Sta::Waiting:
                if (ethWaits(nowMs)) {
                    pre = "waiting for Ethernet";
                } else if (failure_.empty()) {
                    pre = "waiting to retry";
                } else {
                    mid = failure_;
                    post = full_ ? "; retrying every 2 min" : "; retrying";
                }
                break;
            case Sta::Idle: pre = stationKeptAway() ? "not needed: Ethernet has a DHCP address" : "idle"; break;
        }
    }
    if (!reads(staState_, pre, mid, post)) {
        staState_.assign(pre.data(), pre.size());
        staState_.append(mid.data(), mid.size());
        staState_.append(post.data(), post.size());
        staStatus_->changed();
    }
    if (!eth_) return;
    const char* e = !ethEnabled_   ? "off"
                    : !ethLink_    ? "no cable"
                    : !ethOnline_  ? (ethStaticOn_ ? "applying the static address" : "waiting for DHCP")
                    : ethStaticOn_ ? "connected, static address"
                    : !ethLease_   ? "connected, link-local address (no DHCP server)"
                                   : "connected";
    if (ethState_ != e) {
        ethState_ = e;
        ethStatus_->changed();
    }
}

void Network::reportState() {
    // The channel is fixed when the station joined or isn't trying, or the
    // access point is up; Ethernet alone (a link-local address while the
    // station still joins) doesn't settle the radio.
    dev_.networkSettled(connected() || stationKeptAway() || networks_.empty() || apUp_);
    dev_.networkState(online()                          ? State::Online
                      : networks_.empty() && !ethLink_ ? State::Provisioning
                                                       : State::Connecting);
}

void Network::updateAddress() {
    dev_.address(NetIf::Station, staAddr_);
    dev_.address(NetIf::Ethernet, ethAddr_);
    dev_.address(NetIf::AccessPoint, apAddr_);
    if (ethOnline_) {
        dev_.address(ethAddr_, ethMacBytes_);
    } else {
        dev_.address(connected() ? staAddr_ : apAddr_, dev_.info().mac);
    }
}

}  // namespace tesserkit
