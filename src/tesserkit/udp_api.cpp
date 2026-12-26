#include "tesserkit/udp_api.h"

#include "tesser/call.h"
#include "tesser/json_writer.h"
#include "tesser/udp_link.h"
#include "tesserkit/peers.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

namespace {

constexpr uint32_t kSettleMs = 20000;  // at the latest, without an address: start anyway

bool jsonOk(const std::string& v) {
    if (v.empty()) return true;
    JsonDocument doc;
    return !tesser::parseJson(doc, v);
}

// The interface a single-bit mask names: the one the transport binds at
// begin() (UdpApi::kEthernet, kWifi, kAp).
NetIf boundIf(uint8_t mask) {
    if (mask == UdpApi::kWifi) return NetIf::Station;
    if (mask == UdpApi::kAp) return NetIf::AccessPoint;
    return NetIf::Ethernet;
}

}  // namespace

void describe(tesser::Object& o, UdpSend& s) {
    o.value("path", s.path).annotate(TESSER_META(ui("placeholder", "/sequencer/play")));
    o.value("value", s.value)
        .annotate(TESSER_META(
            doc("JSON: true, 42, \"intro\"; empty for an action without argument")
            .ui(
                "placeholder", "\"intro\"")));
    o.value("to", s.to)
        .annotate(TESSER_META(
            label("To")
            .doc("A node's address; empty: every node of the local networks at once")
            .ui(
                "placeholder", "every node")));
}

UdpApi& UdpApi::enable(bool on) {
    enabled_ = on;
    return *this;
}

UdpApi& UdpApi::port(uint16_t p) {
    port_ = p;
    return *this;
}

UdpApi& UdpApi::peerAccess(Access level) {
    peerAccess_ = static_cast<Level>(level);
    return *this;
}

Access UdpApi::effectiveAccess() const {
    if (peerAccess_ == Level::Auto) return dev_.secure() ? Access::Public : Access::User;
    return static_cast<Access>(peerAccess_);
}

UdpApi& UdpApi::interfaces(uint8_t mask) {
    interfaces_ = mask & kAllInterfaces ? mask & kAllInterfaces : kAllInterfaces;
    return *this;
}

UdpApi& UdpApi::ownTask(bool own) {
    ownTask_ = own;
    return *this;
}

UdpApi& UdpApi::maxCalls(size_t n) {
    maxCalls_ = n;
    return *this;
}

UdpApi& UdpApi::mountPeers(bool on) {
    mountPeers_ = on;
    return *this;
}

void UdpApi::describe(tesser::Object& o) {
    o.annotate(TESSER_META(
        label("UDP")
        .ui("group", "Nodes")
        .ui("summary", "enabled")
        .ui("icon", "bolt")
        .doc("The nodes on the local networks, over Ethernet or Wi-Fi: their pages here, writes to all at once")))
        .writeAccess(Access::Admin);
    enabledNode_ = &o.value("enabled", enabled_).persist();
    portNode_ = &o.value("port", port_)
                     .annotate(TESSER_META(range(1024, 65535).ui("widget", "number").ui("advanced"))).persist();
    interfacesNode_ = &o.value("interfaces", interfaces_)
                           .annotate(TESSER_META(
                               range(1, 7)
                               .label("Networks")
                               .doc("The interfaces UDP serves and reaches nodes on; nothing goes by the others")
                               .ui("widget", "flags")
                               .ui("labels", "Ethernet,Wi-Fi,Access point")
                               .ui("advanced")))
                           .persist();
    static const char* const kPeerAccess[] = {"public", "user", "admin", "auto"};
    accessNode_ = &o.value("peerAccess", peerAccess_, kPeerAccess)
                       .persist()
                       .annotate(TESSER_META(
                           label("Nodes' level")
                           .doc("What a node on the network may do without signing in: UDP carries no proof of who "
                                "sends it. Auto: user while the device is open, public once it has an admin account")
                           .ui("labels", "Public,User,Admin,Auto")));
    mountNode_ = &o.value("mountPeers", mountPeers_)
                      .persist()
                      .annotate(TESSER_META(
                          label("Show nodes")
                          .doc("Mounts the TesserAPI nodes found on the networks under /peers, each with its page")));
    restartNode_ = &o.value("restartNeeded", [this] { return restart_; }).annotate(TESSER_META(ui("hidden")));
    o.value("restartWarning", "Some changes apply after a restart.")
        .annotate(TESSER_META(
            label("Restart needed")
            .ui("style", "warning")
            .ui("visibleWhen", "restartNeeded=true")));
    o.action("send",
             [this](const UdpSend& s, tesser::Call& call) {
                 if (s.to.empty()) {
                     Check c = send(s.path, s.value, s.to);
                     if (!c.isOk()) call.fail(c.status, c.message);
                     return;
                 }
                 tesser::Pending reply = call.defer();
                 Check c = send(s.path, s.value, s.to, &reply);
                 if (!c.isOk()) reply.fail(c.status, c.message);
             })
        .annotate(TESSER_META(
            label("Send")
            .doc("Writes a value, or calls an action, on every node of the networks at once (one broadcast, "
                 "unanswered), or on one node")));

    auto& st = o.object("status").annotate(TESSER_META(label("Status")));
    statusNode_ = &st;
    st.value("running", static_cast<const bool&>(running_)).annotate(TESSER_META(label("Running")));
    st.value("sent", static_cast<const uint32_t&>(sent_))
        .annotate(TESSER_META(label("Datagrams sent").ui("advanced")));
    st.value("received", static_cast<const uint32_t&>(received_))
        .annotate(TESSER_META(label("Datagrams received").ui("advanced")));
    st.value("retransmits", static_cast<const uint32_t&>(retransmits_))
        .annotate(TESSER_META(label("Sent again").ui("advanced")));
    st.value("failed", static_cast<const uint32_t&>(failed_))
        .annotate(TESSER_META(label("Messages failed").doc("Never acknowledged: the node went away").ui("advanced")));
    st.value("dropped", static_cast<const uint32_t&>(dropped_))
        .annotate(TESSER_META(
            label("Datagrams dropped")
            .doc("Arrived, then dropped: malformed or headerless, or a new node with no room")
            .ui("advanced")));
    st.value("requests", static_cast<const uint32_t&>(requests_))
        .annotate(TESSER_META(
            label("Requests served")
            .doc("Framed requests answered, however many datagrams each took")
            .ui("advanced")));
    st.value("restarts", static_cast<const uint32_t&>(restarts_))
        .annotate(TESSER_META(
            label("Transport restarts")
            .doc("Times the transport was ended and begun again: a port or interfaces change, or the bound "
                 "interface's address changing")
            .ui("advanced")));
    // The link's endpoint call table (TesserAPI's DatagramEndpoint): the calls
    // in flight, the ones refused because the table was full (maxCalls), and
    // the most in flight at once. The refusals are silent, so these are the
    // only view a running board has of the call table's fullness. Read when
    // asked: they move with the traffic, and are not part of the refresh()'s
    // change check.
    st.value("calls", [this] {
            tesser::UdpLink* l = link();
            return l ? static_cast<uint32_t>(l->endpoint().pendingCalls()) : 0u;
        })
        .annotate(TESSER_META(
            label("Calls in flight")
            .doc("The endpoint's calls in flight to the nodes nearby")
            .ui("advanced")));
    st.value("callsFull", [this] {
            tesser::UdpLink* l = link();
            return l ? l->endpoint().stats().callsFull : 0u;
        })
        .annotate(TESSER_META(
            label("Calls refused")
            .doc("Calls refused because the call table was full (maxCalls)")
            .ui("advanced")));
    st.value("callsPeak", [this] {
            tesser::UdpLink* l = link();
            return l ? l->endpoint().stats().callsPeak : 0u;
        })
        .annotate(TESSER_META(
            label("Peak calls in flight")
            .doc("The most calls the endpoint has had in flight at once")
            .ui("advanced")));
}

void UdpApi::start() {
    Platform& p = dev_.platform();
    if (!p.udpApi) p.udpApi = espUdpApi();
    transport_ = p.udpApi;
    if (!transport_) tesser::logError("tesserkit: UdpApi has no UDP transport in this build");
    if (transport_ && !ownTask_) {
        UdpApiTransport* t = transport_;
        dev_.poller([t] { t->poll(); });
    }
    enabledGen_ = enabledNode_->generation();
    portGen_ = portNode_->generation();
    interfacesGen_ = interfacesNode_->generation();
    accessGen_ = accessNode_->generation();
    mountGen_ = mountNode_->generation();
    // Beside NowTP's nodes: a device reached both ways is mounted once
    // (TesserAPI's DESIGN.md section 14.1).
    if (mountPeers_) peersObject_ = &dev_.api().object("peers")
                                         .annotate(TESSER_META(label("Nodes nearby").ui("icon", "target")));
    startMs_ = static_cast<uint32_t>(dev_.core().uptimeMs());
}

tesser::UdpLink* UdpApi::link() const { return transport_ ? transport_->link() : nullptr; }

void UdpApi::begin() {
    if (!transport_ || running_) return;
    bool had = transport_->link() != nullptr;
    Device& dev = dev_;
    // What the rebind trigger watches: the bound interface's address when
    // kept to one, the device's otherwise (never compared then).
    bool single = interfaces_ == kEthernet || interfaces_ == kWifi || interfaces_ == kAp;
    address_ = single ? dev_.address(boundIf(interfaces_)) : dev_.address();
    if (side_) transport_->onSide(side_);
    running_ = transport_->begin(dev_.api(), port_, dev_.hostname(), maxCalls_, ownTask_, [&dev] { dev.wake(); },
                                 interfaces_);
    if (!had && transport_->link()) Peers::watch(dev_, transport_->link()->endpoint());
    if (!running_) {
        tesser::logError("tesserkit: UDP didn't start on port %u", static_cast<unsigned>(port_));
        statusNode_->changed();
        return;
    }
    tesser::UdpLink* link = transport_->link();
    link->endpoint().setPeerAccess(effectiveAccess());
    secureGen_ = dev_.secureGeneration();
    link->advertise();
    if (peersObject_ && !mounted_) {
        mounted_ = true;
        link->mountPeers(*peersObject_);
    }
    statusNode_->changed();
}

void UdpApi::end() {
    if (!running_) return;
    transport_->end();
    running_ = false;
    statusNode_->changed();
}

void UdpApi::refresh() {
    tesser::UdpLink* link = transport_ ? transport_->link() : nullptr;
    if (!link) return;
    tesser::UdpLink::Stats s = link->stats();
    uint32_t requests = link->endpoint().stats().requests;
    if (s.sent == sent_ && s.received == received_ && s.retransmits == retransmits_ && s.failed == failed_ &&
        s.dropped == dropped_ && requests == requests_)
        return;
    sent_ = s.sent;
    received_ = s.received;
    retransmits_ = s.retransmits;
    failed_ = s.failed;
    dropped_ = s.dropped;
    requests_ = requests;
    statusNode_->changed();
}

void UdpApi::tick(uint32_t nowMs) {
    // The first start waits for an address (Network's), so the first query
    // for nodes reaches a network.
    if (enabled_ && !running_ && !begun_ && (dev_.address() || nowMs - startMs_ >= kSettleMs)) {
        begun_ = true;  // once: a socket that won't open isn't retried every period
        begin();
    }
    uint32_t gen = enabledNode_->generation();
    if (gen != enabledGen_) {
        enabledGen_ = gen;
        if (enabled_) {
            begun_ = true;
            begin();
        } else {
            end();
        }
    }
    gen = portNode_->generation();
    if (gen != portGen_) {
        portGen_ = gen;
        if (running_) {
            end();
            begin();
            restarts_++;
        }
    }
    // Kept to one interface, the socket is bound to it at begin(), if it is
    // up then: an address of that interface that changes (it came up, or got
    // another) binds again; another interface's address is none of its
    // business.
    bool single = interfaces_ == 1 || interfaces_ == 2 || interfaces_ == 4;
    gen = interfacesNode_->generation();
    if (gen != interfacesGen_ || (single && running_ && dev_.address(boundIf(interfaces_)) != address_)) {
        interfacesGen_ = gen;
        if (running_) {
            end();
            begin();
            restarts_++;
        }
    }
    gen = accessNode_->generation();
    if (gen != accessGen_ || dev_.secureGeneration() != secureGen_) {
        accessGen_ = gen;
        secureGen_ = dev_.secureGeneration();
        if (tesser::UdpLink* link = transport_ ? transport_->link() : nullptr) {
            link->endpoint().setPeerAccess(effectiveAccess());
        }
    }
    gen = mountNode_->generation();
    if (gen != mountGen_) {
        mountGen_ = gen;
        if (!restart_) {
            restart_ = true;
            restartNode_->changed();
        }
    }
    // The link's counters, every tick: stats() is a mutex and a struct
    // copy, and refresh() changes the status only when a counter moved,
    // so a drop is visible within one period instead of up to a second.
    refresh();
}

Check UdpApi::send(const std::string& path, const std::string& valueJson, const std::string& to,
                   tesser::Pending* reply) {
    if (path.empty() || path[0] != '/') return Check::fail(Status::InvalidValue, "a path from the root: /a/b");
    if (!jsonOk(valueJson)) return Check::fail(Status::InvalidValue, "the value isn't JSON");
    tesser::UdpLink* link = transport_ ? transport_->link() : nullptr;
    if (!running_ || !link) return Check::fail(Status::NotAllowed, "UDP is off");
    const std::string body = valueJson.empty() ? "null" : valueJson;
    if (to.empty()) {
        // Every local network: the transport sends to each interface's
        // broadcast address.
        return link->broadcastSet(tesser::PeerAddress(), path, body) ? Check::ok()
                                                                      : Check::fail(Status::Internal, "not sent");
    }
    tesser::PeerAddress addr;
    if (!tesser::parseUdpAddress(to, port_, addr)) {
        return Check::fail(Status::InvalidValue, "an address: 192.168.1.59 or 192.168.1.59:8484");
    }
    tesser::DatagramEndpoint::ResponseHandler done;
    if (reply) {
        tesser::Pending pending = *reply;
        done = [pending](Status s, JsonVariantConst b) mutable {
            if (s == Status::Ok) return pending.reply(b);
            std::string message = b["message"] | "";
            std::string at = b["path"] | "";
            // The refusal is the peer's, at the peer's path: report it in
            // the error body's own path field, or the client reads the
            // peer's "expected object" as this action's own argument being
            // refused (the cards udp-send-action-expected-object and
            // udp-send-error-path-field). A timeout's stand-in ("/" or
            // none) says nothing: keep the action's own path.
            if (!at.empty() && at != "/")
                pending.fail(s, at, message.empty() ? nullptr : message.c_str());
            else
                pending.fail(s, message.empty() ? nullptr : message.c_str());
        };
    } else {
        done = [](Status, JsonVariantConst) {};
    }
    if (!link->endpoint().request(addr, tesser::Op::Set, path, body, std::move(done))) {
        return Check::fail(Status::Busy, "not sent");
    }
    return Check::ok();
}

}  // namespace tesserkit
