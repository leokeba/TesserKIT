#include "tesserkit/tailscale.h"

#include <stdlib.h>
#include <string.h>

#include <algorithm>

#include "tesser/api.h"
#include "tesserkit/limits.h"
#include "tesserkit/network.h"
#include "tesserkit/time_service.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

namespace {

// The secrets' records (docs/DESIGN.md section 6.4): the engine's state
// (keys and registration) and the auth key written to the tree.
constexpr const char* kStateRecord = "tailscale";
constexpr const char* kKeyRecord = "tailscale-key";

// What step() returns once the task should end: off, and nothing running.
constexpr uint32_t kStop = UINT32_MAX;
// A pass of the engine that found nothing to do sleeps; one that keeps
// finding work yields every few passes, so a long netmap doesn't hold the
// core.
constexpr int kBusyPasses = 8;
// After init() failed for memory, the next try.
constexpr uint32_t kRetryInitMs = 10000;
// Datagrams handed to the engine in one pass.
constexpr int kDatagramsPerPass = 16;
// The status is read from the engine at most this often, unless an event
// said it changed.
constexpr uint32_t kReportEveryMs = 500;
constexpr uint32_t kKeepListMs = 600000;  // the tailnet's devices, once listed
constexpr size_t kMaxListed = 255;
// The local network's prefix, for the engine to tell peers on the same
// network: the interface's own isn't known here yet.
constexpr uint8_t kLinkPrefix = 24;
constexpr uint32_t kConnectTimeoutMs = 15000;

std::string ipText(uint32_t ip) { return ip ? formatIpv4(ip) : std::string(); }

// How a device is reached, once they talk.
std::string pathText(const TailscalePeer& p) {
    if (p.relayed) return "relay";
    if (!p.direct) return "";
    return p.latencyMs ? "direct, " + std::to_string(p.latencyMs) + " ms" : "direct";
}

const char* stateText(TailscaleState s) {
    switch (s) {
        case TailscaleState::Stopped: return "stopped";
        case TailscaleState::NoLink: return "waiting for the network";
        case TailscaleState::Connecting: return "connecting";
        case TailscaleState::Registering: return "registering";
        case TailscaleState::NeedsLogin: return "waiting for a login";
        case TailscaleState::Running: return "connected";
        case TailscaleState::Backoff: return "waiting to try again";
        case TailscaleState::KeyExpired: return "key expired: registering again";
        case TailscaleState::LoggedOut: return "logged out";
        case TailscaleState::Failed: return "failed";
    }
    return "?";
}

bool same(const TailscaleStatus& a, const TailscaleStatus& b) {
    return a.state == b.state && a.error == b.error && a.ip == b.ip && a.name == b.name && a.relay == b.relay &&
           a.keyExpiry == b.keyExpiry && a.peers == b.peers && a.online == b.online && a.dropped == b.dropped &&
           a.direct == b.direct && a.relayed == b.relayed;
}

// As the engine takes them (ts_node_config.tags): "tag:", a letter, then
// letters, digits and dashes, separated by commas.
Check checkTags(const std::string& v) {
    auto alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    bool ok = v.size() <= Tailscale::kMaxTags;
    for (size_t at = 0; ok && !v.empty();) {
        size_t end = std::min(v.find(',', at), v.size());
        ok = end - at >= 5 && v.compare(at, 4, "tag:") == 0 && alpha(v[at + 4]);
        for (size_t i = at + 5; ok && i < end; i++) ok = alpha(v[i]) || (v[i] >= '0' && v[i] <= '9') || v[i] == '-';
        if (end == v.size()) break;
        at = end + 1;
    }
    return ok ? Check::ok()
              : Check::fail(Status::InvalidValue,
                            "\"tag:\" and a name of letters, digits and '-' for each, separated by commas, 95 "
                            "characters in all");
}

}  // namespace

Tailscale::~Tailscale() {
    {
        tesser::MutexGuard e(engineMutex_);
        if (running_) bringDown();
    }
    for (Packet& p : queue_) packetBufferFree(p.data);
}

Tailscale& Tailscale::enable(bool on) {
    enabled_ = on;
    return *this;
}

Tailscale& Tailscale::authKey(const char* key) {
    defaultKey_ = key ? key : "";
    return *this;
}

Tailscale& Tailscale::tags(const char* tags) {
    if (tags && checkTags(tags).isOk()) tags_ = tags;
    else if (tags) tesser::logError("tesserkit: Tailscale::tags(\"%s\"): not \"tag:name,tag:name\"", tags);
    return *this;
}

Tailscale& Tailscale::ephemeral(bool on) {
    ephemeral_ = on;
    return *this;
}

Tailscale& Tailscale::limits(const TailscaleLimits& l) {
    limits_ = l;
    limits_.maxRelays = std::min(limits_.maxRelays, kMaxRelays);
    return *this;
}

Tailscale& Tailscale::findNodes(bool on) {
    findNodes_ = on;
    return *this;
}

void Tailscale::describe(tesser::Object& o) {
    o.annotate(TESSER_META(
        label("Tailscale")
        .ui("icon", "lock")
        .ui("group", "Network")
        .ui("summary", "status/state")
        .doc("Joins a tailnet, so the device is reachable from anywhere through Tailscale")))
        .writeAccess(Access::Admin);
    settings_.clear();
    enabledNode_ = &o.value("enabled", enabled_).persist().annotate(TESSER_META(label("Enabled")));
    settings_.add(enabledNode_);
    o.value(
         "authKey", [this] { return key_; },
         [this](const std::string& v) -> Check {
             Check c = limits::length<kMaxAuthKey>(v);
             if (!c.isOk()) return c;
             return storeKey(v) ? Check::ok() : Check::fail(Status::Internal, "the key couldn't be stored");
         })
        .secret()
        .annotate(TESSER_META(
            label("Auth key")
            .doc("A tagged auth key from the admin console (Settings, Keys). Kept with the device's secrets, never in "
                 "a backup; empty: the firmware's own, else a login link")));
    settings_.add(&o.value("tags", tags_)
                       .validate(checkTags)
                       .persist()
                       .annotate(TESSER_META(
                           label("Tags")
                           .doc("Asked for when joining (\"tag:sensor\"): a tagged device's key doesn't expire, even "
                                "joined with a login link. The tailnet's access rules must let you own them "
                                "(tagOwners). Once joined, log out to change them")
                           .ui("advanced"))));
    settings_.add(&o.value("ephemeral", ephemeral_)
                       .persist()
                       .annotate(TESSER_META(
                           label("Ephemeral")
                           .doc("The tailnet forgets the device soon after it goes offline")
                           .ui("advanced"))));
    o.value("findNodes", findNodes_)
        .persist()
        .annotate(TESSER_META(
            label("Find this device's group")
            .doc("Looks among the tailnet's devices for the nodes of the group set under Nodes, and shows them with "
                 "the ones nearby. Without a group, nothing is looked for")));
    settings_.add(keyGeneration_);
    settings_.add(dev_.hostnameGeneration());
    o.action("logout", [this] {
         if (!enabled_) {
             // Nothing running: the keys go at once.
             stateSave(nullptr, 0);
             return;
         }
         tesser::MutexGuard g(mutex_);
         wanted_.logout = true;
         if (tcp_) tcp_->wake();
     })
        .annotate(TESSER_META(
            label("Log out")
            .doc("Leaves the tailnet and forgets the device's keys; it registers again as a new node when enabled")));

    // On demand and for a while only, as a Wi-Fi scan's: up to 5 KB for 64
    // devices, and as much again in every reply that holds them.
    o.action("listDevices", [this]() -> Check {
         {
             tesser::MutexGuard g(mutex_);
             if (!enabled_ || report_.status.state != TailscaleState::Running)
                 return Check::fail(Status::NotAllowed, "not connected to a tailnet");
             wanted_.list = true;
         }
         if (tcp_) tcp_->wake();
         return Check::ok();
     })
        .annotate(TESSER_META(label("List the tailnet's devices").ui("enabledWhen", "status/state=connected")));
    devicesNode_ = &o.list("devices", devices_,
                           [](tesser::Object& e, TailscalePeer& p) {
                               e.value("name", static_cast<const std::string&>(p.name));
                               e.value("address", [&p] { return ipText(p.ip); });
                               e.value("online", static_cast<const bool&>(p.online))
                                   .annotate(TESSER_META(ui("icon", "link")));
                               e.value("system", static_cast<const std::string&>(p.os));
                               e.value("path", [&p] { return pathText(p); });
                               e.value("page", [&p] {
                                   return p.online && p.os == kNodeOs ? "http://" + ipText(p.ip) : std::string();
                               });
                           })
                        .key("name")
                        .maxSize(kMaxListed)
                        .readOnly()
                        .readAccess(Access::Admin)
                        .annotate(TESSER_META(
                            label("Tailnet devices")
                            .doc("As they were when last listed; forgotten after 10 minutes. The path is there for those "
                                 "this device talks to")));

    auto& s = o.object("status").annotate(TESSER_META(label("Status")));
    status_ = &s;
    s.value("state", static_cast<const std::string&>(state_));
    s.value("address", static_cast<const std::string&>(addressText_)).annotate(TESSER_META(label("Tailnet address")));
    s.value("name", static_cast<const std::string&>(name_)).annotate(TESSER_META(label("MagicDNS name")));
    s.value("error", static_cast<const std::string&>(error_)).annotate(TESSER_META(label("Last error")));
    s.value("loginUrl", static_cast<const std::string&>(loginUrl_))
        .annotate(TESSER_META(label("Login link").doc("Opens the device's login, without an auth key")))
        .readAccess(Access::Admin);
    s.value("authKey", static_cast<const bool&>(keyStored_)).annotate(TESSER_META(label("Auth key stored")));
    s.value("relay", static_cast<const std::string&>(relay_)).annotate(TESSER_META(label("Relay").ui("advanced")));
    s.value("keyExpiry", static_cast<const std::string&>(expiry_))
        .annotate(TESSER_META(label("Key expires").ui("advanced")));
    s.value("peers", static_cast<const uint32_t&>(peers_)).annotate(TESSER_META(label("Peers")));
    s.value("online", static_cast<const uint32_t&>(online_)).annotate(TESSER_META(label("Peers online")));
    s.value("direct", static_cast<const uint32_t&>(direct_))
        .annotate(TESSER_META(label("Direct paths").ui("advanced")));
    s.value("relayed", static_cast<const uint32_t&>(relayed_))
        .annotate(TESSER_META(label("Relayed paths").ui("advanced")));
    s.value("dropped", static_cast<const uint32_t&>(dropped_))
        .annotate(TESSER_META(label("Peers left out").doc("Peers beyond the table's size").ui("advanced")));
    s.value("memory", static_cast<const uint32_t&>(memory_))
        .annotate(TESSER_META(label("Engine memory").unit("B").ui("advanced")));
    s.value("queueDropped", [this] { return queueDropped_.load(); })
        .annotate(TESSER_META(
            label("Tunnel packets dropped")
            .doc("Packets the IP stack handed the tunnel while its queue was full (or a buffer was out of memory); draining the queue doesn't clear it")
            .ui("advanced")));
    s.value("filtered", [this] { return filtered_.load(); })
        .annotate(TESSER_META(
            label("Packets refused")
            .doc("Packets from other devices of the tailnet that its access rules (ACLs) don't allow")
            .ui("advanced")));
}

void Tailscale::start() {
    Platform& p = dev_.platform();
    if (!p.tailscale) p.tailscale = espTailscale();
    if (!p.tcp) p.tcp = espTcpClient();
    if (!p.tunnel) p.tunnel = espTunnel();
    if (!p.udp) p.udp = espUdp();
    if (!p.clock) p.clock = espClock();
    node_ = p.tailscale;
    tcp_ = p.tcp;
    tunnel_ = p.tunnel;
    if (!node_ || !tcp_ || !tunnel_) {
        state_ = "not in this firmware";
        tesser::logError("tesserkit: Tailscale has no %s in this build",
                         !node_ ? "engine (CONFIG_TESSERKIT_TAILSCALE)" : !tcp_ ? "TCP client" : "tunnel");
        node_ = nullptr;
        return;
    }
    tesser::Storage* secrets = dev_.secretStorage();
    std::string stored;
    keyStored_ = secrets && secrets->load(kKeyRecord, stored) && !stored.empty() && stored != "null";
    key_ = keyStored_ ? stored : defaultKey_;
    ask();
}

void Tailscale::factoryReset() {
    // A leaf lock only: the device task must not wait for the engine. A save
    // may have landed between the secrets' erase and this call, so take both
    // records out again, and refuse every save from now on.
    tesser::MutexGuard g(stateMutex_);
    reset_ = true;
    tesser::Storage* secrets = dev_.secretStorage();
    if (secrets) {
        secrets->remove(kStateRecord);
        secrets->remove(kKeyRecord);
    }
}

bool Tailscale::storeKey(const std::string& key) {
    tesser::MutexGuard g(stateMutex_);
    if (reset_) return false;
    tesser::Storage* secrets = dev_.secretStorage();
    if (secrets && !(key.empty() ? secrets->remove(kKeyRecord) : secrets->save(kKeyRecord, key))) return false;
    keyStored_ = secrets && !key.empty();
    key_ = key.empty() ? defaultKey_ : key;
    keyGeneration_++;
    if (status_) status_->changed();
    return true;
}

// The device's settings, for the engine task: a new configuration whenever
// one of them changed.
void Tailscale::ask() {
    bool roomy = dev_.core().freePsram() > 0;
    TailscaleLimits l = limits_;
    if (!l.maxSessions) l.maxSessions = roomy ? 24 : 8;
    if (!l.maxPeers) l.maxPeers = std::max<uint16_t>(roomy ? 64 : 32, l.maxSessions);
    // Two for whoever visits: a phone, a computer.
    atOnce_ = l.maxSessions > 2 ? l.maxSessions - 2u : 1;
    {
        tesser::MutexGuard g(mutex_);
        wanted_.on = enabled_;
        wanted_.config.hostname = dev_.hostname();
        wanted_.config.authKey = key_;
        wanted_.config.tags = tags_;
        wanted_.config.ephemeral = ephemeral_;
        wanted_.config.limits = l;
        wanted_.generation++;
    }
    settings_.seen();
    if (tcp_) tcp_->wake();
}

void Tailscale::spawn() {
    bool spawned = dev_.core().spawn("tk_tailscale", kTaskStack, [this] {
        int busy = 0;
        for (;;) {
            uint32_t wait = step(static_cast<uint32_t>(dev_.core().uptimeMs()));
            if (wait == kStop) return;
            // A pass with more work waiting sleeps a little now and then.
            busy = wait ? 0 : busy + 1;
            if (busy >= kBusyPasses) {
                busy = 0;
                wait = 1;
            }
            tcp_->wait(wait, udp_.get());
        }
    });
    if (spawned) return;
    spawnFailedAt_ = dev_.loopMs() ? dev_.loopMs() : 1;
    error_ = "its task didn't start (memory)";
    tesser::MutexGuard g(mutex_);
    taskRunning_ = false;
}

void Tailscale::tick(uint32_t nowMs) {
    if (!node_) return;
    if (settings_.changed()) ask();
    uint32_t link = dev_.onlineMs() ? dev_.address() : 0;
    bool wake = false, spawnNow = false;
    Report r;
    bool news = false;
    {
        tesser::MutexGuard g(mutex_);
        if (wanted_.linkIp != link) {
            wanted_.linkIp = link;
            wake = true;
        }
        if (wanted_.on && !taskRunning_ && (!spawnFailedAt_ || nowMs - spawnFailedAt_ >= kRetryInitMs)) {
            taskRunning_ = true;
            spawnNow = true;
        }
        if (report_.version != shown_) {
            // Only the device's task wants them, once.
            std::vector<TailscalePeer> devices = std::move(report_.devices);
            report_.devices.clear();
            r = report_;
            r.devices = std::move(devices);
            report_.loggedOut = report_.listed = false;
            shown_ = report_.version;
            news = true;
        }
    }
    if (spawnNow) spawn();
    if (wake) tcp_->wake();
    if (news) show(r);
    if (r.listed) {
        devices_ = std::move(r.devices);
        devicesAt_ = nowMs;
        devicesNode_->changed();
    } else if (!devices_.empty() && nowMs - devicesAt_ >= kKeepListMs) {
        std::vector<TailscalePeer>().swap(devices_);
        devicesNode_->changed();
    }
    seek();
}

// UdpApi's transport reaches the tailnet's nodes through the tunnel, and
// asks them for this device's group. Told through the platform, so a
// firmware without UdpApi doesn't link it.
void Tailscale::seek() {
    UdpApiTransport* udp = dev_.platform().udpApi;
    if (!udp) return;
    uint32_t from = address_.load();
    bool look = from && findNodes_;
    if (from == soughtFrom_ && (look ? nodes_ == sought_ : sought_.empty())) return;
    soughtFrom_ = from;
    sought_ = look ? nodes_ : std::vector<uint32_t>();
    udp->tunnel(from, from ? kTailnetPrefix : 0, kMtu, sought_, atOnce_);
}

void Tailscale::show(const Report& r) {
    const TailscaleStatus& st = r.status;
    std::string state = !enabled_ ? "off" : r.noMemory ? "not enough memory" : stateText(st.state);
    if (state != state_ && st.state == TailscaleState::Running && enabled_) {
        tesser::logWarning("tesserkit: Tailscale connected as %s (%s)", ipText(st.ip).c_str(), st.name.c_str());
    }
    if (!st.error.empty() && st.error != error_) tesser::logWarning("tesserkit: Tailscale: %s", st.error.c_str());
    state_ = state;
    // Kept while it isn't connected, to say why; connected, only what is
    // still wrong.
    if (r.noMemory) error_ = "not enough memory for the engine";
    else if (!st.error.empty() || st.state == TailscaleState::Running) error_ = st.error;
    addressText_ = ipText(st.ip);
    name_ = st.name;
    relay_ = st.relay;
    expiry_ = st.keyExpiry ? Time::iso8601(st.keyExpiry * 1000) : std::string();
    loginUrl_ = r.loginUrl;
    peers_ = st.peers;
    online_ = st.online;
    direct_ = st.direct;
    relayed_ = st.relayed;
    dropped_ = st.dropped;
    memory_ = static_cast<uint32_t>(r.memory);
    nodes_ = r.nodes;
    if (r.loggedOut && enabled_) {
        // Logged out: off until enabled again, which registers afresh.
        enabled_ = false;
        state_ = "off";
        enabledNode_->changed();
        ask();
    }
    if (status_) status_->changed();
}

uint32_t Tailscale::step(uint32_t nowMs) {
    Wanted want;
    bool stop = false;
    bool erase = false;
    {
        tesser::MutexGuard g(mutex_);
        want.on = wanted_.on;
        want.generation = wanted_.generation;
        want.linkIp = wanted_.linkIp;
        want.logout = wanted_.logout;
        want.list = wanted_.list;
        wanted_.list = false;
        if (want.on && (!running_ || want.generation != generation_)) want.config = wanted_.config;
        if (!want.on && !running_) {
            // Turned off before the engine ever built: erase as the
            // logout action does while off, once mutex_ is dropped
            // (stateSave takes its own lock, in a lower rank).
            erase = want.logout;
            if (erase) wanted_.logout = false;
            taskRunning_ = false;
            report_.status = TailscaleStatus();
            report_.loginUrl.clear();
            report_.nodes.clear();
            report_.memory = 0;
            report_.version++;
            stop = true;
        }
    }
    if (stop) {
        if (erase) stateSave(nullptr, 0);
        return kStop;
    }
    tesser::MutexGuard e(engineMutex_);
    if (running_ && (!want.on || want.generation != generation_)) bringDown();
    if (want.on && !running_) {
        if (initFailedAt_ && nowMs - initFailedAt_ < kRetryInitMs && want.generation == generation_) {
            return kMaxWaitMs;
        }
        bringUp(nowMs, want);
        if (!running_) return kMaxWaitMs;
    }
    if (!running_) {
        if (!want.on && want.logout) {
            // The engine was brought down in this pass: erase as the
            // logout action does while off.
            stateSave(nullptr, 0);
            tesser::MutexGuard g(mutex_);
            wanted_.logout = false;
        }
        return kMaxWaitMs;
    }
    if (want.linkIp != linkIp_) {
        linkIp_ = want.linkIp;
        node_->setLink(nowMs, linkIp_, linkIp_ ? kLinkPrefix : 0);
    }
    if (want.logout) {
        node_->logout(nowMs);
        tesser::MutexGuard g(mutex_);
        wanted_.logout = false;
    }
    drainTunnel(nowMs);
    drainUdp(nowMs);
    uint32_t next = node_->tick(nowMs);
    if (peersChanged_) listNodes();
    if (want.list) listDevices();
    if (tunnelIp_ != address_.load() && nowMs - tunnelTriedAt_ >= kRetryInitMs) raiseTunnel(nowMs);
    if (changed_ || nowMs - reportedAt_ >= kReportEveryMs) {
        reportedAt_ = nowMs;
        report();
    }
    int32_t wait = static_cast<int32_t>(next - nowMs);
    if (wait <= 0) return 0;
    return std::min(static_cast<uint32_t>(wait), kMaxWaitMs);
}

void Tailscale::bringUp(uint32_t nowMs, const Wanted& want) {
    generation_ = want.generation;
    // init() first: on a no-PSRAM build it takes its block through a
    // contiguous reservation (size + 1 KB) from the largest heap block, and
    // the 2,780 B of datagram and scratch held before it can tip that into
    // "not enough memory" on a re-enable, where the heap is no longer
    // pristine. Both buffers are small enough to take afterwards.
    bool ok = node_->init(want.config, *this);
    if (ok) {
        if (!datagram_) datagram_ = static_cast<uint8_t*>(malloc(kDatagramBytes));
        if (!scratch_) scratch_ = static_cast<uint8_t*>(malloc(kMtu));
        ok = datagram_ && scratch_;
        // init() succeeded but a buffer didn't fit: release the engine
        // now instead of holding its block until the next retry.
        if (!ok) node_->release();
    }
    if (!ok) {
        initFailedAt_ = nowMs ? nowMs : 1;
        free(datagram_);
        free(scratch_);
        datagram_ = scratch_ = nullptr;
        tesser::MutexGuard g(mutex_);
        report_.noMemory = true;
        report_.memory = 0;
        report_.version++;
        return;
    }
    initFailedAt_ = 0;
    Udp* udp = dev_.platform().udp;
    udp_ = udp ? udp->open(want.config.udpPort) : nullptr;
    if (!udp_) tesser::logWarning("tesserkit: Tailscale: no UDP socket on port %u: relays only", want.config.udpPort);
    linkIp_ = 0;
    running_ = true;
    node_->start(nowMs);
    {
        tesser::MutexGuard g(mutex_);
        report_.noMemory = false;
        report_.memory = node_->memoryBytes();
    }
    changed_ = true;
}

// Under engineMutex_.
void Tailscale::bringDown() {
    node_->stop();
    node_->release();
    running_ = false;
    for (auto& s : streams_) s.reset();
    tunnel_->down();
    tunnelIp_ = 0;
    address_.store(0);
    udp_.reset();
    free(datagram_);
    free(scratch_);
    datagram_ = scratch_ = nullptr;
    tesser::MutexGuard q(queueMutex_);
    for (Packet& p : queue_) {
        packetBufferFree(p.data);
        p = Packet();
    }
    queueHead_ = queueLen_ = 0;
}

void Tailscale::report() {
    changed_ = false;
    TailscaleStatus st;
    node_->status(st);
    filtered_.store(st.filtered);  // read when asked: a scan of the node isn't news for every subscriber
    std::string url = st.state == TailscaleState::NeedsLogin ? node_->loginUrl() : std::string();
    size_t memory = node_->memoryBytes();
    tesser::MutexGuard g(mutex_);
    if (same(st, report_.status) && url == report_.loginUrl && memory == report_.memory) return;
    report_.status = std::move(st);
    report_.loginUrl = std::move(url);
    report_.memory = memory;
    report_.version++;
}

void Tailscale::listNodes() {
    peersChanged_ = false;
    std::vector<uint32_t> nodes;
    TailscalePeer p;
    for (int i = 0; node_->peer(i, p); i++) {
        if (p.online && p.ip && p.os == kNodeOs) nodes.push_back(p.ip);
    }
    tesser::MutexGuard g(mutex_);
    if (nodes == report_.nodes) return;
    report_.nodes = std::move(nodes);
    report_.version++;
}

void Tailscale::listDevices() {
    std::vector<TailscalePeer> devices;
    TailscalePeer p;
    for (int i = 0; devices.size() < kMaxListed && node_->peer(i, p); i++) {
        if (!p.ip) continue;
        // The list's key: one device each. Two may share a short name, one of
        // them another tailnet's, shared with this one.
        bool taken = p.name.empty() || p.name.find('/') != std::string::npos;
        for (const TailscalePeer& d : devices) taken = taken || d.name == p.name;
        if (taken) p.name += (p.name.empty() ? "" : " ") + ipText(p.ip);
        std::replace(p.name.begin(), p.name.end(), '/', '-');
        devices.push_back(p);
    }
    std::sort(devices.begin(), devices.end(), [](const TailscalePeer& a, const TailscalePeer& b) {
        return a.online != b.online ? a.online : a.name != b.name ? a.name < b.name : a.ip < b.ip;
    });
    tesser::MutexGuard g(mutex_);
    report_.devices = std::move(devices);
    report_.listed = true;
    report_.version++;
}

void Tailscale::queuePacket(const uint8_t* packet, size_t len) {
    if (len > kMtu) return;
    {
        tesser::MutexGuard q(queueMutex_);
        if (queueLen_ == kQueuedPackets) {
            queueDropped_++;
            return;
        }
        Packet& p = queue_[(queueHead_ + queueLen_) % kQueuedPackets];
        if (!p.data) p.data = static_cast<uint8_t*>(packetBufferAlloc(kMtu));
        if (!p.data) {
            queueDropped_++;
            return;
        }
        memcpy(p.data, packet, len);
        p.len = len;
        queueLen_++;
    }
    tcp_->wake();
}

void Tailscale::drainTunnel(uint32_t nowMs) {
    for (;;) {
        size_t len = 0;
        {
            tesser::MutexGuard q(queueMutex_);
            if (!queueLen_) return;
            Packet& p = queue_[queueHead_];
            memcpy(scratch_, p.data, p.len);
            len = p.len;
            queueHead_ = (queueHead_ + 1) % kQueuedPackets;
            queueLen_--;
        }
        node_->tunnelInput(nowMs, scratch_, len);
    }
}

void Tailscale::drainUdp(uint32_t nowMs) {
    if (!udp_) return;
    for (int i = 0; i < kDatagramsPerPass; i++) {
        uint32_t ip = 0;
        uint16_t port = 0;
        size_t n = udp_->receive(datagram_, kDatagramBytes, ip, port);
        if (!n) return;
        node_->udpInput(nowMs, ip, port, datagram_, n);
    }
}

bool Tailscale::resolve(const char* name, uint32_t& ip) {
    tesser::MutexGuard e(engineMutex_);
    return running_ && name && node_->resolve(name, ip);
}

// TailscaleHost, in the engine task.

int Tailscale::streamOpen(bool relay, const char* host, uint16_t port) {
    size_t slots = 1 + static_cast<size_t>(limits_.maxRelays);
    for (size_t i = 0; i < slots; i++) {
        if (streams_[i]) continue;
        tesser::Reservation memory;
        if (relay) {
            reserveTls("https://", memory);
        } else {
            memory = tesser::reserveBytes(kPlainBytes);
        }
        if (!memory) {
            tesser::logWarning("tesserkit: Tailscale: no memory for a connection to %s", host);
            return kError;
        }
        streams_[i] = tcp_->connect(host, port, relay, kConnectTimeoutMs, std::move(memory));
        return streams_[i] ? static_cast<int>(i) : kError;
    }
    return kError;
}

TcpStream* Tailscale::stream(int handle) {
    if (handle < 0 || handle > static_cast<int>(kMaxRelays)) return nullptr;
    return streams_[handle].get();
}

int Tailscale::streamRead(int handle, uint8_t* buf, size_t cap) {
    TcpStream* s = stream(handle);
    if (!s) return kError;
    int n = s->read(buf, cap);
    return n > 0 ? n : n == 0 ? kWouldBlock : kError;
}

int Tailscale::streamWrite(int handle, const uint8_t* data, size_t len) {
    TcpStream* s = stream(handle);
    if (!s) return kError;
    int n = s->write(data, len);
    return n > 0 ? n : n == 0 ? kWouldBlock : kError;
}

void Tailscale::streamClose(int handle) {
    if (stream(handle)) streams_[handle].reset();
}

void Tailscale::udpSend(uint32_t ip, uint16_t port, const uint8_t* data, size_t len) {
    if (udp_) udp_->send(ip, port, data, len);
}

void Tailscale::tunnelOutput(const uint8_t* packet, size_t len) { tunnel_->input(packet, len); }

void Tailscale::onEvent(const TailscaleEvent& e) {
    changed_ = true;
    if (e.kind == TailscaleEvent::Kind::Peers) peersChanged_ = true;
    if (e.kind == TailscaleEvent::Kind::LoggedOut) {
        tesser::MutexGuard g(mutex_);
        report_.loggedOut = true;
        report_.version++;
        return;
    }
    if (e.kind != TailscaleEvent::Kind::Address) return;
    tunnelIp_ = e.ip;
    if (e.ip) {
        raiseTunnel(static_cast<uint32_t>(dev_.core().uptimeMs()));
    } else {
        tunnel_->down();
        address_.store(0);
    }
}

// The engine gives its address once: a tunnel that didn't come up (memory)
// is tried again by step().
void Tailscale::raiseTunnel(uint32_t nowMs) {
    tunnelTriedAt_ = nowMs;
    // The tunnel's subnet is the tailnet's, whatever prefix the node's own
    // address has: every peer is routed to it.
    if (tunnel_->up(tunnelIp_, kTailnetPrefix, kMtu,
                    [this](const uint8_t* packet, size_t len) { queuePacket(packet, len); })) {
        address_.store(tunnelIp_);
    } else {
        address_.store(0);
        tesser::logError("tesserkit: Tailscale: the tunnel's interface didn't come up");
    }
}

int Tailscale::stateLoad(uint8_t* buf, size_t cap) {
    tesser::Storage* secrets = dev_.secretStorage();
    if (!secrets) return 0;
    std::string s;
    if (!secrets->load(kStateRecord, s) || s == "null") return 0;
    if (s.size() > cap) return -1;
    memcpy(buf, s.data(), s.size());
    return static_cast<int>(s.size());
}

bool Tailscale::stateSave(const uint8_t* data, size_t len) {
    // Under the same leaf lock as factoryReset(): a save racing the reset
    // either lands before it (and is removed) or sees reset_ and writes
    // nothing, claiming success so the engine does not retry.
    tesser::MutexGuard g(stateMutex_);
    if (reset_) return len != 0;
    tesser::Storage* secrets = dev_.secretStorage();
    if (!secrets) return false;
    if (!len) return secrets->remove(kStateRecord);
    return secrets->save(kStateRecord, std::string(reinterpret_cast<const char*>(data), len));
}

void Tailscale::random(uint8_t* out, size_t len) { dev_.core().random(out, len); }

int64_t Tailscale::unixTime() {
    Clock* clock = dev_.platform().clock;
    int64_t ms = clock ? clock->epochMs() : 0;
    return ms >= Time::kValidAfterMs ? ms / 1000 : 0;
}

void Tailscale::log(int level, const char* message) {
    if (level == 0) tesser::logError("tesserkit: Tailscale: %s", message);
    if (level == 1) tesser::logWarning("tesserkit: Tailscale: %s", message);
}

}  // namespace tesserkit
