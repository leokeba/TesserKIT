// A TailscaleNode on tsesp's engine (leokeba/tsesp, include/ts_node.h): a C
// library that owns no task, socket or clock, built into one block of
// memory, from PSRAM when the chip has some. Its callbacks go to the
// TailscaleHost, on the task calling it.
#if defined(ESP_PLATFORM)

#include "tesserkit/platform.h"

#if defined(CONFIG_TESSERKIT_TAILSCALE)

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "tesser/budget.h"
#include "ts_node.h"

namespace tesserkit {

namespace {

uint32_t fromNode(const ts_node_ip& a) {
    // IPv4 is v4-mapped (::ffff:a.b.c.d).
    return (uint32_t(a.b[12]) << 24) | (uint32_t(a.b[13]) << 16) | (uint32_t(a.b[14]) << 8) | a.b[15];
}

ts_node_ip toNode(uint32_t ip) {
    ts_node_ip a = {};
    a.b[10] = 0xFF;
    a.b[11] = 0xFF;
    a.b[12] = static_cast<uint8_t>(ip >> 24);
    a.b[13] = static_cast<uint8_t>(ip >> 16);
    a.b[14] = static_cast<uint8_t>(ip >> 8);
    a.b[15] = static_cast<uint8_t>(ip);
    return a;
}

TailscaleState fromNode(ts_node_state s) {
    switch (s) {
        case TS_NODE_STOPPED: return TailscaleState::Stopped;
        case TS_NODE_NO_LINK: return TailscaleState::NoLink;
        case TS_NODE_CONNECTING: return TailscaleState::Connecting;
        case TS_NODE_REGISTERING: return TailscaleState::Registering;
        case TS_NODE_NEEDS_LOGIN: return TailscaleState::NeedsLogin;
        case TS_NODE_RUNNING: return TailscaleState::Running;
        case TS_NODE_BACKOFF: return TailscaleState::Backoff;
        case TS_NODE_KEY_EXPIRED: return TailscaleState::KeyExpired;
        case TS_NODE_LOGGED_OUT: return TailscaleState::LoggedOut;
        case TS_NODE_FAILED: return TailscaleState::Failed;
    }
    return TailscaleState::Failed;
}

class EspTailscale : public TailscaleNode {
public:
    bool init(const TailscaleConfig& config, TailscaleHost& host) override {
        release();
        host_ = &host;
        // Copied by ts_node_init; held until then.
        hostname_ = config.hostname;
        key_ = config.authKey;
        tags_ = config.tags;
        ts_node_config c = {};
        c.hostname = hostname_.c_str();
        c.auth_key = key_.empty() ? nullptr : key_.c_str();
        c.tags = tags_.empty() ? nullptr : tags_.c_str();
        c.ephemeral = config.ephemeral ? 1 : 0;
        c.udp_port = config.udpPort;
        c.limits.max_peers = config.limits.maxPeers;
        c.limits.max_sessions = config.limits.maxSessions;
        c.limits.max_filter_entries = config.limits.maxFilterEntries;
        c.limits.max_flows = config.limits.maxFlows;
        c.limits.max_relays = config.limits.maxRelays;
        c.limits.staged_packets = config.limits.stagedPackets;
        c.cb.stream_open = streamOpen;
        c.cb.stream_read = streamRead;
        c.cb.stream_write = streamWrite;
        c.cb.stream_close = streamClose;
        c.cb.udp_send = udpSend;
        c.cb.tun_output = tunOutput;
        c.cb.on_event = onEvent;
        c.cb.state_load = stateLoad;
        c.cb.state_save = stateSave;
        c.cb.random = random;
        c.cb.unix_time = unixTime;
        c.cb.log = log;
        c.cb.ctx = this;
        size_t size = ts_node_mem_size(&c.limits);
        // PSRAM when there is some: the engine's block never needs DMA, and
        // internal RAM is what Wi-Fi and the stacks run out of. Else from
        // TesserAPI's byte budget, so it doesn't take the heap's floor.
        mem_ = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!mem_) {
            // Above the heap's floor, but not `contiguous`: that asks for 1 KB
            // more in the largest block, for buffers whose allocation can't
            // fail without an abort. This one can, and enabled again after a
            // disable it finds little more than the block it freed (54,272
            // bytes for 53,936), which was refused for good.
            held_ = tesser::reserveBytes(size);
            if (held_) mem_ = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            if (mem_) {
                held_.settle();
            } else {
                held_.release();
            }
        }
        if (!mem_) return false;
        node_ = ts_node_init(mem_, size, &c);
        key_.assign(key_.size(), '\0');  // copied by the engine now
        key_.clear();
        if (!node_) {
            release();
            return false;
        }
        size_ = size;
        return true;
    }

    void release() override {
        node_ = nullptr;
        free(mem_);
        mem_ = nullptr;
        held_.release();
        size_ = 0;
    }

    size_t memoryBytes() const override { return size_; }

    void start(uint32_t nowMs) override {
        if (node_) ts_node_start(node_, nowMs);
    }

    void stop() override {
        if (node_) ts_node_stop(node_);
    }

    void setLink(uint32_t nowMs, uint32_t ip, uint8_t prefix) override {
        if (!node_) return;
        if (!ip) {
            ts_node_set_link(node_, nowMs, nullptr);
            return;
        }
        ts_node_link link = {};
        link.addr = toNode(ip);
        link.prefix_len = prefix;
        ts_node_set_link(node_, nowMs, &link);
    }

    void logout(uint32_t nowMs) override {
        if (node_) ts_node_logout(node_, nowMs);
    }

    uint32_t tick(uint32_t nowMs) override { return node_ ? ts_node_tick(node_, nowMs) : nowMs + 1000; }

    void udpInput(uint32_t nowMs, uint32_t ip, uint16_t port, uint8_t* buf, size_t len) override {
        if (!node_) return;
        ts_node_ip from = toNode(ip);
        ts_node_udp_input(node_, nowMs, &from, port, buf, len);
    }

    TailscaleTx tunnelInput(uint32_t nowMs, const uint8_t* packet, size_t len) override {
        if (!node_) return TailscaleTx::Dropped;
        switch (ts_node_tun_input(node_, nowMs, packet, len)) {
            case TS_NODE_TX_SENT: return TailscaleTx::Sent;
            case TS_NODE_TX_STAGED: return TailscaleTx::Staged;
            case TS_NODE_TX_NO_ROUTE: return TailscaleTx::NoRoute;
            case TS_NODE_TX_NO_PATH: return TailscaleTx::NoPath;
            case TS_NODE_TX_DROPPED: return TailscaleTx::Dropped;
        }
        return TailscaleTx::Dropped;
    }

    bool resolve(const char* name, uint32_t& ip) override {
        ts_node_ip a;
        if (!node_ || ts_node_resolve(node_, name, &a) != 0) return false;
        ip = fromNode(a);
        return true;
    }

    void status(TailscaleStatus& out) override {
        out = TailscaleStatus();
        if (!node_) return;
        ts_node_status s;
        ts_node_get_status(node_, &s);
        out.state = fromNode(s.state);
        out.error = s.last_error == TS_NODE_ERR_NONE ? "" : s.last_error_msg;
        // The node stays connected and looks healthy, so say what it does.
        if (s.last_error == TS_NODE_ERR_FILTER_FULL) {
            out.error = "the tailnet's access rules don't fit (limits.maxFilterEntries): new connections to this device are refused";
        }
        out.ip = s.has_addr ? fromNode(s.addr) : 0;
        out.name = s.name;
        out.relay = s.relay_region ? s.relay_code : "";
        out.keyExpiry = s.key_expiry;
        out.peers = s.peers_known;
        out.online = s.peers_online;
        out.dropped = s.peers_dropped;
        out.direct = s.peers_direct;
        out.relayed = s.peers_relayed;
        out.txPackets = s.tx_packets;
        out.rxPackets = s.rx_packets;
        out.filtered = s.filter_dropped;
    }

    bool peer(int index, TailscalePeer& out) override {
        ts_node_peer_info p;
        if (!node_ || ts_node_peer_at(node_, index, &p) != 0) return false;
        out.ip = fromNode(p.addr);
        out.online = p.online != 0;
        out.os = p.os;
        out.name = p.name;
        out.direct = p.path == TS_NODE_PATH_DIRECT;
        out.relayed = p.path == TS_NODE_PATH_RELAY;
        out.latencyMs = p.latency_ms;
        return true;
    }

    std::string loginUrl() override { return node_ ? ts_node_login_url(node_) : ""; }

private:
    static TailscaleHost& host(void* ctx) { return *static_cast<EspTailscale*>(ctx)->host_; }

    static int streamOpen(void* ctx, ts_node_stream_kind kind, const char* host_, uint16_t port) {
        return host(ctx).streamOpen(kind == TS_NODE_STREAM_RELAY, host_, port);
    }
    static int streamRead(void* ctx, int h, uint8_t* buf, size_t len) {
        int n = host(ctx).streamRead(h, buf, len);
        return n == TailscaleHost::kWouldBlock ? TS_IO_WOULDBLOCK : n == TailscaleHost::kError ? TS_IO_ERROR : n;
    }
    static int streamWrite(void* ctx, int h, const uint8_t* buf, size_t len) {
        int n = host(ctx).streamWrite(h, buf, len);
        return n == TailscaleHost::kWouldBlock ? TS_IO_WOULDBLOCK : n == TailscaleHost::kError ? TS_IO_ERROR : n;
    }
    static void streamClose(void* ctx, int h) { host(ctx).streamClose(h); }
    static int udpSend(void* ctx, const ts_node_ip* ip, uint16_t port, const uint8_t* buf, size_t len) {
        host(ctx).udpSend(fromNode(*ip), port, buf, len);
        return 0;
    }
    static void tunOutput(void* ctx, const uint8_t* pkt, size_t len) { host(ctx).tunnelOutput(pkt, len); }
    static void onEvent(void* ctx, const ts_node_event* ev) {
        TailscaleEvent e;
        switch (ev->kind) {
            case TS_NODE_EV_STATE: e.kind = TailscaleEvent::Kind::State; break;
            case TS_NODE_EV_ADDRESS: e.kind = TailscaleEvent::Kind::Address; break;
            case TS_NODE_EV_LOGIN_URL: e.kind = TailscaleEvent::Kind::LoginUrl; break;
            case TS_NODE_EV_PEERS: e.kind = TailscaleEvent::Kind::Peers; break;
            case TS_NODE_EV_RELAY: e.kind = TailscaleEvent::Kind::Relay; break;
            case TS_NODE_EV_KEY_EXPIRY: e.kind = TailscaleEvent::Kind::KeyExpiry; break;
            case TS_NODE_EV_LOGGED_OUT: e.kind = TailscaleEvent::Kind::LoggedOut; break;
            // Subnets behind other peers: never raised, since limits.max_routes
            // stays 0 (docs/DESIGN.md section 5.28, *(later)*).
            case TS_NODE_EV_ROUTES: return;
        }
        e.state = fromNode(ev->state);
        e.ip = ev->has_addr ? fromNode(ev->addr) : 0;
        e.prefix = ev->prefix_len;
        e.region = ev->region;
        e.keyExpiry = ev->key_expiry;
        host(ctx).onEvent(e);
    }
    static int stateLoad(void* ctx, uint8_t* buf, size_t cap) { return host(ctx).stateLoad(buf, cap); }
    static int stateSave(void* ctx, const uint8_t* buf, size_t len) {
        return host(ctx).stateSave(buf, len) ? 0 : -1;
    }
    static void random(void* ctx, uint8_t* buf, size_t n) { host(ctx).random(buf, n); }
    static int64_t unixTime(void* ctx) { return host(ctx).unixTime(); }
    static void log(void* ctx, ts_node_log_level level, const char* msg) {
        host(ctx).log(static_cast<int>(level), msg);
    }

    TailscaleHost* host_ = nullptr;
    std::string hostname_, key_, tags_;
    void* mem_ = nullptr;
    size_t size_ = 0;
    tesser::Reservation held_;
    ts_node* node_ = nullptr;
};

}  // namespace

TailscaleNode* espTailscale() {
    static EspTailscale node;
    return &node;
}

}  // namespace tesserkit

#else  // without tsesp

namespace tesserkit {
TailscaleNode* espTailscale() { return nullptr; }
}  // namespace tesserkit

#endif

#include "esp_heap_caps.h"

namespace tesserkit {
// PSRAM when there is some, else internal RAM: the tunnel queue's buffers
// never need DMA, and a plain malloc(1280) would stay internal under the
// psram profile's CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096.
void* packetBufferAlloc(size_t len) {
    void* buffer = heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return buffer ? buffer : heap_caps_malloc(len, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
void packetBufferFree(void* buffer) { heap_caps_free(buffer); }
}  // namespace tesserkit
#endif
