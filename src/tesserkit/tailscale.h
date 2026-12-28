#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "tesser/platform.h"
#include "tesserkit/device.h"
#include "tesserkit/fingerprint.h"

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif

namespace tesserkit {

// /sys/tailscale: the device as a node of a tailnet (docs/DESIGN.md section
// 5.28), on tsesp's engine (TailscaleNode). The engine runs in a task of the
// service's, which sleeps in TcpClient::wait() on its connections, its UDP
// socket and the tunnel's packets; the tree follows it from the device's
// task. The node's keys stay in the device's secrets (section 6.4), with
// the auth key.
class Tailscale : public Service, private TailscaleHost {
public:
    // The engine task's stack: measured on an S3 (psram, 2026-12-23) at
    // most 4,196 B used, under a WireGuard handshake in a ping burst; join,
    // DERP rejoin, disable/enable and logout peaked at 3,956 B or less, so
    // 6 KB keeps about half again the worst peak.
    static constexpr uint32_t kTaskStack = 6 * 1024;
    // What a plain connection to the control server reserves from
    // TesserAPI's byte budget (its connecting task's stack and lwIP's
    // buffers); a relay's TLS reserves kTlsBytes.
    static constexpr size_t kPlainBytes = 6 * 1024;
    // The packets the IP stack hands the tunnel, queued for the engine task
    // (CONFIG_TESSERKIT_TAILSCALE_QUEUE_PACKETS, default 8). Their buffers
    // come from PSRAM when there is some (packetBufferAlloc), so a longer
    // queue does not take internal RAM.
#ifdef CONFIG_TESSERKIT_TAILSCALE_QUEUE_PACKETS
    static constexpr size_t kQueuedPackets = CONFIG_TESSERKIT_TAILSCALE_QUEUE_PACKETS;
#else
    static constexpr size_t kQueuedPackets = 8;
#endif
    // The largest datagram the UDP socket hands the engine: WireGuard's
    // 1280-byte packets with their headers, and DERP-sized disco messages.
    static constexpr size_t kDatagramBytes = 1500;
    // The engine's packets: Tailscale's MTU.
    static constexpr uint16_t kMtu = 1280;
    // The tunnel's subnet: every tailnet address is in 100.64.0.0/10.
    static constexpr uint8_t kTailnetPrefix = 10;
    // The longest the engine task sleeps, so it sees settings and the link.
    static constexpr uint32_t kMaxWaitMs = 1000;
    // The longest auth key the engine takes.
    static constexpr size_t kMaxAuthKey = 127;
    static constexpr size_t kMaxTags = 95;
    // Relays at once, at most (TailscaleLimits::maxRelays).
    static constexpr uint8_t kMaxRelays = 4;
    // What the devices on tsesp's engine say they run (its Hostinfo): the
    // only ones worth asking for this device's group.
    static constexpr const char* kNodeOs = "esp32";

    explicit Tailscale(Device& dev) : Service(dev, "tailscale") {}
    ~Tailscale() override;

    // Factory defaults, before Device::begin().
    Tailscale& enable(bool on);
    // An auth key for a device that has none stored: a tagged, reusable one
    // for a fleet (from a gitignored header, never committed). A key written
    // to /sys/tailscale/authKey replaces it.
    Tailscale& authKey(const char* key);
    Tailscale& ephemeral(bool on);
    // Tags to ask for when joining, "tag:sensor,tag:home": the tailnet's
    // policy must let whoever logs in, or the key, own them.
    Tailscale& tags(const char* tags);
    Tailscale& limits(const TailscaleLimits& l);
    // Looks for the nodes of this device's group (/sys/peers/group) among
    // the tailnet's devices, for UdpApi to mount under /peers (default true;
    // nothing is looked for without a group).
    Tailscale& findNodes(bool on);

    void describe(tesser::Object& o) override;

    // A peer's tailnet address by name ("host" or its MagicDNS name), as
    // (a << 24) | ...: false if no peer has it. From any task; it waits for
    // the engine's step under way (a handshake's crypto: up to ~400 ms on a
    // classic ESP32).
    bool resolve(const char* name, uint32_t& ip);
    // The device's tailnet address, 0 without one.
    uint32_t address() const { return address_.load(); }

    // The engine task's one pass: what the device's task asked, the tunnel's
    // packets, the UDP socket's datagrams, then the engine's tick. Returns
    // how long the task may sleep. Tests call it in place of the task.
    uint32_t step(uint32_t nowMs);

protected:
    void start() override;
    void tick(uint32_t nowMs) override;
    void factoryReset() override;

private:
    // What the device's task asks of the engine task, under mutex_.
    struct Wanted {
        bool on = false;
        uint32_t generation = 0;  // grows when the configuration changes
        TailscaleConfig config;
        uint32_t linkIp = 0;
        bool logout = false;
        bool list = false;  // the tailnet's devices, for the list action
    };
    // What the engine task reports, under mutex_.
    struct Report {
        uint32_t version = 0;  // grows with every change
        TailscaleStatus status;
        std::string loginUrl;
        size_t memory = 0;
        bool noMemory = false;   // init() failed
        bool loggedOut = false;  // a logout finished
        std::vector<uint32_t> nodes;  // the online peers that may be TesserKIT devices
        bool listed = false;          // `devices` is an answer to the list action
        std::vector<TailscalePeer> devices;
    };
    struct Packet {
        uint8_t* data = nullptr;  // kMtu bytes
        size_t len = 0;
    };

    // TailscaleHost, in the engine task under engineMutex_.
    int streamOpen(bool relay, const char* host, uint16_t port) override;
    int streamRead(int handle, uint8_t* buf, size_t cap) override;
    int streamWrite(int handle, const uint8_t* data, size_t len) override;
    void streamClose(int handle) override;
    void udpSend(uint32_t ip, uint16_t port, const uint8_t* data, size_t len) override;
    void tunnelOutput(const uint8_t* packet, size_t len) override;
    void onEvent(const TailscaleEvent& e) override;
    int stateLoad(uint8_t* buf, size_t cap) override;
    bool stateSave(const uint8_t* data, size_t len) override;
    void random(uint8_t* out, size_t len) override;
    int64_t unixTime() override;
    void log(int level, const char* message) override;

    // In the engine task.
    TcpStream* stream(int handle);
    void bringUp(uint32_t nowMs, const Wanted& want);
    void bringDown();
    void raiseTunnel(uint32_t nowMs);
    void drainTunnel(uint32_t nowMs);
    void drainUdp(uint32_t nowMs);
    void report();
    void listNodes();
    void listDevices();
    // The IP stack's task: a packet for the tunnel's subnet.
    void queuePacket(const uint8_t* packet, size_t len);

    // In the device's task.
    void ask();
    void spawn();
    void show(const Report& r);
    void seek();
    bool storeKey(const std::string& key);

    // Settings.
    bool enabled_ = false;
    std::string tags_;
    bool ephemeral_ = false;
    bool findNodes_ = true;
    std::string defaultKey_;
    TailscaleLimits limits_;
    std::string key_;  // the auth key in use: the stored one, else the default
    uint32_t keyGeneration_ = 0;
    Fingerprint settings_;
    tesser::Node* enabledNode_ = nullptr;

    // Status, in the device's task.
    std::string state_ = "off";
    std::string error_;
    std::string addressText_;
    std::string name_;
    std::string relay_;
    std::string expiry_;
    std::string loginUrl_;
    uint32_t peers_ = 0, online_ = 0, direct_ = 0, relayed_ = 0, dropped_ = 0;
    uint32_t memory_ = 0;
    bool keyStored_ = false;
    uint32_t shown_ = 0;          // Report::version as last shown
    uint32_t spawnFailedAt_ = 0;  // the task couldn't be created, then (0: it could)
    tesser::Node* status_ = nullptr;
    // What UdpApi's transport was last told (seek()).
    std::vector<uint32_t> nodes_, sought_;
    uint32_t soughtFrom_ = 0;
    // The tailnet's devices, as last listed, until kKeepListMs later.
    std::vector<TailscalePeer> devices_;
    uint32_t devicesAt_ = 0;
    tesser::Node* devicesNode_ = nullptr;
    size_t atOnce_ = 0;  // nodes the engine has sessions for

    // Shared.
    tesser::Mutex mutex_{tesser::kRankLeaf, "tailscale"};  // wanted_, report_, taskRunning_
    Wanted wanted_;
    Report report_;
    bool taskRunning_ = false;
    std::atomic<uint32_t> address_{0};

    // The engine task's. engineMutex_ is held over every engine call
    // (resolve() too); never with the API lock taken inside it.
    tesser::Mutex engineMutex_{tesser::kRankRemote + 5, "tailscale engine"};
    TailscaleNode* node_ = nullptr;
    TcpClient* tcp_ = nullptr;
    Tunnel* tunnel_ = nullptr;
    std::unique_ptr<UdpSocket> udp_;
    bool running_ = false;  // the engine is built and started
    uint32_t generation_ = 0;  // Wanted::generation it was built for
    uint32_t linkIp_ = 0;
    std::unique_ptr<TcpStream> streams_[1 + kMaxRelays];  // the control connection, then the relays
    uint8_t* datagram_ = nullptr;  // kDatagramBytes
    uint8_t* scratch_ = nullptr;   // kMtu: a packet from the tunnel's queue
    bool changed_ = false;         // the report has news
    bool peersChanged_ = false;    // the engine's peer table changed
    uint32_t reportedAt_ = 0;
    uint32_t tunnelIp_ = 0;        // the address the engine has: address_ once the tunnel is up
    uint32_t tunnelTriedAt_ = 0;
    uint32_t initFailedAt_ = 0;    // init() found no memory, then (0: it didn't)

    // The secrets records, from the engine task (stateSave) and the device's
    // task (storeKey, factoryReset). Once a factory reset sets reset_, no
    // save writes the keys back.
    tesser::Mutex stateMutex_{tesser::kRankLeaf, "tailscale state"};
    bool reset_ = false;

    // The tunnel's queue, from the IP stack's task.
    tesser::Mutex queueMutex_{tesser::kRankLeaf, "tailscale queue"};
    Packet queue_[kQueuedPackets];
    size_t queueHead_ = 0, queueLen_ = 0;
    std::atomic<uint32_t> queueDropped_{0};  // incremented from the IP stack's task
    std::atomic<uint32_t> filtered_{0};      // TailscaleStatus::filtered, as last read
};

}  // namespace tesserkit
