#pragma once

#include <string>
#include <vector>

#include "tesserkit/device.h"

namespace tesserkit {

// /sys/nowtp: the nodes nearby over ESP-NOW (docs/DESIGN.md section 5.11),
// through NowTP and TesserAPI's NowTpTransport. The device serves its tree to
// them, and mounts the TesserAPI nodes it finds under /peers, so its
// interface shows a page per node (a UI host). Pairing hands nodes the
// installation key; nodes holding it are trusted (Admin).
class NowTp : public Service {
public:
    // How the Wi-Fi station keeps to `channel` (channelLock): it follows
    // its network (Off), joins on the channel when an access point is heard
    // there (Prefer), or only there (Strict).
    enum class Lock : uint8_t { Off, Prefer, Strict };

    static constexpr size_t kMaxNodes = 20;  // ESP-NOW's peers
    static constexpr uint32_t kPairingMs = 60000;

    explicit NowTp(Device& dev) : Service(dev, "nowtp") {}

    // Factory defaults, before Device::begin().
    NowTp& enable(bool on);
    // Mount the nodes found under /peers (default true).
    NowTp& mountPeers(bool on);
    NowTp& channel(uint8_t ch);
    NowTp& channelLock(Lock lock);
    NowTp& longRange(bool on);
    // The transmit power in dBm: 0 the driver's, else 2–21 in 0.25 steps.
    NowTp& txPower(float dBm);
    // The PHY rates (platform.h's Rate): Default the driver's (1 Mbps); the
    // Long Range rates need longRange on.
    NowTp& broadcastRate(Rate r);
    NowTp& unicastRate(Rate r);
    // The country code ("US", "FR", "JP", "01" for world-safe), or empty
    // for the driver's own: the allowed channels and power limits.
    NowTp& countryCode(const char* code);
    // Lower the power when a peer doesn't acknowledge (default true).
    NowTp& autoPowerFallback(bool on);
    NowTp& pairingCode(const char* code);
    // Calls in flight to other nodes (default 8): at least the number of
    // nodes a master streams to at once (RemoteNode::stream()).
    NowTp& maxCalls(size_t n);
    // By default (false), no worker task of its own: requests from the nodes
    // are handled in the device's task, woken as they arrive, which saves
    // 6 KB of heap at no measurable latency. true: a worker task.
    NowTp& ownTask(bool own);
    // Network time: "auto" (default), "this", or the MAC of the node whose
    // clock is the network time (docs/DESIGN.md section 5.11).
    NowTp& timeReference(const char* ref);
    // Between synchronization rounds once synchronized (default 5 s).
    NowTp& timeInterval(uint32_t seconds);

    void describe(tesser::Object& o) override;

    bool started() const { return started_; }

    // Network time in µs: the reference node's clock, the same instant on
    // every synchronized node. The local clock's while NowTP is off or
    // unsynchronized. From any task.
    uint64_t networkTimeUs() const;
    // The local clock's value (esp_timer_get_time()) at network time
    // `networkUs`: an action scheduled there happens at the same instant on
    // every synchronized node.
    int64_t localTimeUs(uint64_t networkUs) const;
    // Synchronized with the reference, or the reference: as of the last
    // second (the service polls the radio), under the API lock.
    bool timeSynced() const;

protected:
    void start() override;
    void tick(uint32_t nowMs) override;
    void event(const Event& e) override;
    void factoryReset() override;
    // ESP-NOW loses frames while the station's modem sleeps: Network's power
    // save defaults to none (docs/DESIGN.md section 5.2).
    bool needsStationAwake() const override { return true; }
    ChannelLock channelLock() const override;

private:
    // An element of /sys/nowtp/nodes, updated in place each second: only a node
    // coming, going or changing, or its signal moving by kRssiStepDb since
    // the list was last notified, notifies the list (its subscribers get it
    // whole).
    struct Node {
        std::string name;
        uint8_t mac[6] = {};  // shown "aa:bb:cc:dd:ee:ff"
        int32_t rssi = 0;
        int32_t rssiShown = 0;  // as last notified
        uint8_t channel = 0;
        bool otherChannel = false, tesser = false, authenticated = false;
        bool seen = false;  // in this refresh
    };
    static constexpr int32_t kRssiStepDb = 10;

    uint32_t restartGen() const;
    bool settled(uint32_t nowMs) const;
    void begin();
    void refresh();
    void setPairing(const std::string& s);
    void applyTimeReference();
    void describeTime(tesser::Object& o);
    tesser::Check pairing(bool accept);
    // A pairing runs: stopping and forgetting the key wait for it.
    bool pairingRuns() const;
    // A link diagnosis, or with `tune` an optimization: deferred, replied
    // when the radio's task has the result.
    void diagnoseLink(const std::string& mac, tesser::Call& call, bool tune);

    bool enabled_ = true;
    bool mountPeers_ = true;
    uint8_t channel_ = 1;
    Lock lock_ = Lock::Off;
    bool longRange_ = false;
    float txPower_ = 0;  // dBm, 0: the driver's
    Rate broadcastRate_ = Rate::Default;
    Rate unicastRate_ = Rate::Default;
    std::string countryCode_;  // "US", "FR", "JP", "01" for world-safe; empty: the driver's
    bool autoPowerFallback_ = true;
    size_t maxCalls_ = 8;
    bool ownTask_ = false;
    std::string pairingCode_;
    std::string timeReference_ = "auto";
    uint32_t timeInterval_ = 5;  // s

    NowTpRadio* radio_ = nullptr;
    tesser::Object* peersObject_ = nullptr;
    bool started_ = false;
    bool begun_ = false;    // the first start, once the network settled
    bool restart_ = false;  // a change waits for a restart
    std::string pairing_;
    NowTpStatus status_;
    std::vector<Node> nodes_;

    tesser::Node* enabledNode_ = nullptr;
    tesser::Node* channelNode_ = nullptr;
    tesser::Node* longRangeNode_ = nullptr;
    tesser::Node* txPowerNode_ = nullptr;
    tesser::Node* broadcastRateNode_ = nullptr;
    tesser::Node* unicastRateNode_ = nullptr;
    tesser::Node* countryCodeNode_ = nullptr;
    tesser::Node* autoPowerFallbackNode_ = nullptr;
    tesser::Node* nodesNode_ = nullptr;
    tesser::Node* statusNode_ = nullptr;
    tesser::Node* timeNode_ = nullptr;
    tesser::Node* timeReferenceNode_ = nullptr;
    tesser::Node* timeIntervalNode_ = nullptr;
    tesser::Node* pairingNode_ = nullptr;
    tesser::Node* restartNode_ = nullptr;
    std::vector<tesser::Node*> restartSettings_;  // what applies at the next boot
    uint32_t enabledGen_ = 0, channelGen_ = 0, longRangeGen_ = 0, txPowerGen_ = 0, broadcastRateGen_ = 0, unicastRateGen_ = 0,
             timeReferenceGen_ = 0, timeIntervalGen_ = 0;
    uint32_t restartGen_ = 0;
    uint32_t polledAtMs_ = 0;
    uint32_t startMs_ = 0;
};

}  // namespace tesserkit
