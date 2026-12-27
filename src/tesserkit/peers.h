#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "tesserkit/device.h"

namespace tesser {
class DatagramEndpoint;
class LocalClient;
class RemoteNode;
struct PeerAddress;
enum class PeerLoss : uint8_t;
}  // namespace tesser

namespace tesserkit {

// An element of /sys/peers/nodes: what is set for one device, by its id.
struct PeerSettings {
    std::string id;       // the device's station MAC: 12 hex digits (colons allowed)
    std::string name;     // its node's name under /peers when declared by address (empty: from the id)
    std::string order;    // "udp, nowtp": its own route order; empty: /sys/peers/order
    std::string address;  // "192.168.1.97" or "192.168.1.97:8484": reached over UDP without being discovered
    std::string user;     // this device's account on that node (empty: /sys/peers/account)
    std::string password;
};
void describe(tesser::Object& o, PeerSettings& s);

// /sys/peers/account: the account this device signs in with on the nodes.
struct PeerAccount {
    std::string name;  // empty: none
    std::string password;
};
void describe(tesser::Object& o, PeerAccount& a);

// /sys/peers: how this device reaches the nodes under /peers (docs/DESIGN.md
// section 5.19). A device reached over UDP and NowTP has one node there with
// a route per transport (TesserAPI's RemoteNode); this sets the order the
// routes are tried in, for every node and per device, declares devices by
// address, signs in to the nodes with an account, shows each node's state,
// and tells the application when a device that wrote here is gone from every
// transport.
class Peers : public Service {
public:
    static constexpr size_t kMaxNodes = 16;  // settings, and nodes shown
    static constexpr uint32_t kRefreshMs = 1000;
    // A node's status with its text (names, routes, sign-in), reserved per node.
    static constexpr size_t kStateBytes = sizeof(void*) * 32 + 192;
    // A sign-in that failed for a passing reason (no answer, too many
    // attempts) is tried again after this; so is one whose token is refused
    // soon after it was given.
    static constexpr uint32_t kSignInRetryMs = 30000;
    static constexpr uint32_t kMaxGraceMs = 60000;
    static constexpr uint32_t kDefaultProbeMs = 5000;  // TesserAPI's

    // `device` is the MAC of a device gone from every transport (UDP's and
    // NowTP's), or that restarted (whatever it held is gone, even though it
    // is back at once), and why (tesser::toString(reason)). In the device's
    // task, under the API lock.
    using DeviceLostHandler = std::function<void(const tesser::PeerAddress& device, tesser::PeerLoss reason)>;

    explicit Peers(Device& dev);
    ~Peers() override;

    // Factory default of the discovery group: "ballet", or "ballet,fluante".
    // Only nodes advertising one of them are mounted under /peers, besides
    // the devices in /sys/peers/nodes; empty (the default): every node.
    // Before Device::begin().
    Peers& group(const char* groups);
    // Factory default of the route order: "udp, nowtp", before Device::begin().
    Peers& order(const char* order);
    // Factory default of the account signed in with on every node.
    Peers& account(const char* name, const char* password);
    // A device that wrote here (a master) is gone: the application undoes
    // what it did. It owns UdpApi's and NowTp's DatagramEndpoint::onPeerLost().
    Peers& onDeviceLost(DeviceLostHandler fn);
    // Factory default of /sys/peers/grace: how long a device lost from every
    // transport (failed, lost, silent) may be away before onDeviceLost()
    // hears of it; back within it, it was never lost. A goodbye or a restart
    // is told at once. 0 (the default): at once.
    Peers& grace(uint32_t ms);
    // Factory default of /sys/peers/probe: how soon a route that lost its
    // node asks whether it answers again (TesserAPI's RemoteNode::probe();
    // the wait doubles after each probe, up to a minute). 0: never; 5000
    // by default. A short one brings this device's writes back soon after a
    // short loss, within its nodes' grace.
    Peers& probe(uint32_t ms);

    void describe(tesser::Object& o) override;

    // The object the nodes are mounted under (/peers), with UdpApi and NowTp.
    tesser::Object& nodes();

    // UdpApi and NowTp report the peers their endpoint loses through this,
    // once the endpoint exists.
    static void watch(Device& dev, tesser::DatagramEndpoint& endpoint);

protected:
    void start() override;
    void tick(uint32_t nowMs) override;
    void event(const Event& e) override;

private:
    // An element of /sys/peers/status, updated in place each refresh.
    struct State {
        std::string id, name;  // id: 12 hex digits, within the string's own buffer
        bool online = false;
        bool seen = false;   // in this refresh
        std::string route;   // the transport in use
        std::string routes;  // every transport that reaches it, in the order tried
        uint32_t rtt = 0;    // ms, smoothed, on the route in use (0: no call yet)
        int32_t heard = -1;  // s since the device was last heard (-1: never)
        // As the list was last notified: rtt and heard notify it only when
        // they move far from these.
        uint32_t rttShown = 0;
        int32_t heardShown = -1;
        std::string access;  // the level the node grants this device's token ("" without one)
        std::string signIn;  // how signing in went: "signed in as show", "wrong name or password"
    };
    // Signing in to one device.
    struct SignIn {
        std::string id;
        std::string credentials;  // name and password signed in with, or being
        enum class Phase : uint8_t { Needed, Pending, Done, Stopped } phase = Phase::Needed;
        uint32_t attempt = 0;  // the login awaited: a reply to an older one is ignored
        uint32_t retryAtMs = 0;
        uint32_t signedInMs = 0;
        bool hasToken = false;
        std::string text;
    };

    void refresh(uint32_t nowMs);
    // Signs in to `node` (its id) when needed; its outcome in `state`, if
    // the status is being updated: true if that changed it.
    bool signIn(tesser::RemoteNode& node, const PeerSettings* settings, uint32_t nowMs, const std::string& id,
                State* state);
    static bool setSignIn(State& state, const char* text, const char* access);
    void login(const std::string& nodeName, const std::string& id, const std::string& user,
               const std::string& password);
    SignIn& signInFor(const std::string& id);
    void declare();
    void applyDefaultOrder();
    // The group and the mount filter on each endpoint: all of them when
    // `force`, else those that don't have the group yet (one UdpApi made
    // since). The group in mDNS.
    void applyGroup(bool force);
    void keepDeclared();
    const PeerSettings* settingsFor(const tesser::PeerAddress& device) const;
    std::vector<tesser::DatagramEndpoint*> endpoints() const;
    bool deviceOnline(const tesser::PeerAddress& device) const;
    // Tells onDeviceLost() of the losses whose grace ran out, and forgets the
    // devices back since.
    void releaseLosses(uint32_t nowMs);

    // The devices in /sys/peers/nodes, mounted whatever their group: the
    // endpoints' mount filter reads it in process(), under the API lock,
    // and keeps it alive.
    struct Kept;

    std::string group_;
    std::shared_ptr<Kept> kept_;
    Mdns* mdnsGrouped_ = nullptr;
    std::string order_;
    std::vector<PeerSettings> settings_;
    std::vector<State> states_;
    PeerAccount account_;
    std::vector<SignIn> signIns_;
    std::unique_ptr<tesser::LocalClient> client_;  // signs in, Admin
    DeviceLostHandler lost_;
    uint32_t graceMs_ = 0;
    uint32_t probeMs_ = kDefaultProbeMs;
    // A device lost from every transport, waiting out the grace period.
    struct Losing {
        std::string device;  // its MAC's bytes
        tesser::PeerLoss reason;
        uint32_t dueMs;
    };
    std::vector<Losing> losing_;
    // Devices told lost in the current event-processing pass (one device task
    // round, its loopMs()): a same-tick loss on two endpoints is told once,
    // the first reason standing, as the grace path dedups in losing_.
    // Restarts are told every time, so they don't enter it.
    std::vector<std::string> toldThisPass_;
    uint32_t toldPassMs_ = 0;

    std::vector<std::string> declared_; // "id address" pairs done (nodes are never removed)
    tesser::Object* peers_ = nullptr;
    bool dirty_ = false;
    uint32_t stateHook_ = 0, accessHook_ = 0;  // ids in the Api's RemoteHooks
    uint32_t refreshedMs_ = 0;

    tesser::Node* groupNode_ = nullptr;
    tesser::Node* probeNode_ = nullptr;
    tesser::Node* orderNode_ = nullptr;
    tesser::Node* settingsNode_ = nullptr;
    tesser::Node* accountNode_ = nullptr;
    tesser::Node* statusNode_ = nullptr;
    tesser::EventNode* lostEvent_ = nullptr;
    tesser::EventNode* reachedEvent_ = nullptr;
    uint32_t groupGen_ = 0, probeGen_ = 0, orderGen_ = 0, settingsGen_ = 0, accountGen_ = 0;
};

}  // namespace tesserkit
