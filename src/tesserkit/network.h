#pragma once

#include <functional>
#include <string>
#include <vector>

#include "tesserkit/device.h"
#include "tesserkit/fingerprint.h"

namespace tesserkit {

struct StaticIp {
    bool enabled = false;
    std::string ip, mask = "255.255.255.0", gateway, dns;
};

// A saved Wi-Fi network: an element of /sys/network/wifi/networks.
struct WifiNetwork {
    char ssid[33] = "";
    char password[65] = "";
    char bssid[18] = "";  // "3a:07:16:43:fd:24": only this access point of the network; empty: any
    StaticIp ip;
};
void describe(tesser::Object& o, WifiNetwork& n);

enum class ApMode : uint8_t { Always, Fallback, Never };
// The access point held open or closed for a while, whatever its mode
// (Network::overrideAp()).
enum class ApOverride : uint8_t { None, Open, Closed };
// When the station joins a network: always, never, or while Ethernet has no
// DHCP lease (Fallback, the default with a board; Always without).
enum class StationMode : uint8_t { Always, Never, Fallback };

// Ethernet wiring of known boards, for Network::ethernet() (as WLED lists
// them).
namespace boards {
// Gledopto's controllers with Ethernet: LAN8720 at 1, its oscillator powered
// by GPIO 5.
EthernetBoard gledopto();
// WT32-ETH01: LAN8720 at 1, its oscillator powered by GPIO 16.
EthernetBoard wt32Eth01();
// Olimex ESP32-POE and ESP32-POE-ISO: LAN8720 at 0, powered by GPIO 12,
// clocked by the ESP32 on GPIO 17.
EthernetBoard olimexEsp32Poe();
// Espressif's ESP32-Ethernet-Kit: IP101 at 1, powered by GPIO 5.
EthernetBoard esp32EthernetKit();
// A W5500 module on SPI, wired to these GPIOs; without `irq` it is polled.
// spin-sequencer's XIAO ESP32-S3: w5500(7, 8, 9, 44, 43) (D8, D9, D10, D7, D6).
EthernetBoard w5500(int8_t sck, int8_t miso, int8_t mosi, int8_t cs, int8_t irq = -1, int8_t reset = -1);
// A board above by its name, for a board file: "gledopto", "wt32-eth01",
// "olimex-esp32-poe", "esp32-ethernet-kit". False for any other (a W5500
// has no fixed wiring: w5500()).
bool byName(const std::string& name, EthernetBoard& out);
}  // namespace boards

// "a.b.c.d" as (a << 24) | (b << 16) | (c << 8) | d; false if it isn't one.
bool parseIpv4(const std::string& text, uint32_t& out);
std::string formatIpv4(uint32_t ip);

// /sys/network: the Wi-Fi station, Ethernet, the access point and its
// captive portal, mDNS (docs/DESIGN.md section 5.2).
class Network : public Service {
public:
    explicit Network(Device& dev) : Service(dev, "network") {}

    // Factory defaults, before Device::begin(): used when the stored state
    // doesn't set them.
    Network& defaultNetwork(const char* ssid, const char* password);
    Network& apMode(ApMode mode);
    Network& stationMode(StationMode mode);
    Network& apPassword(const char* password);
    Network& apChannel(uint8_t channel);
    // Caps the radio's transmit power (weak supplies brown out at 20 dBm).
    Network& txPower(int8_t dBm);
    // The station's power save (wifi/powerSave): PowerSave::None for the
    // lowest latency, at about 100 mA more.
    Network& powerSave(PowerSave mode);
    // The board's Ethernet (boards::gledopto(), ...): /sys/network/ethernet.
    // The station keeps away while it has a DHCP lease (StationMode::Fallback).
    Network& ethernet(const EthernetBoard& board);
    // The board's Ethernet chosen when Network starts, after the settings
    // are loaded: for an application that keeps its board in its own
    // settings. `choose` fills the board, or returns false for none: then
    // /sys/network/ethernet, which exists from the start, says "no board"
    // and Network runs as without Ethernet. Called once, as Network starts
    // in Device::begin(): in the task that calls it, without the API lock.
    Network& ethernet(std::function<bool(EthernetBoard&)> choose);

    void describe(tesser::Object& o) override;
    std::string connection() const;
    void channelText(char* buf, size_t size) const;
    void migrate(uint32_t from, JsonObject settings) override;

    // The station joined a network.
    bool connected() const { return sta_ == Sta::Connected; }
    bool ethernetConnected() const { return ethOnline_; }
    // Reachable on a network: over Wi-Fi or Ethernet.
    bool online() const { return connected() || ethOnline_; }
    bool apActive() const { return apUp_; }
    // The access point opened, or closed, for `ms`, whatever its mode and the
    // device's connection: Board's button (docs/DESIGN.md section 5.24). Not
    // a setting: when the time is up it follows its mode again, except that
    // an opened one stays while stations are joined to it. None ends it now.
    // Under the API lock.
    void overrideAp(ApOverride o, uint32_t ms);
    ApOverride apOverride() const { return apOverride_; }
    // The board's Ethernet wiring, null without a board: pins nothing else
    // may drive.
    const EthernetBoard* ethernetBoard() const { return ethWanted_ ? &ethBoard_ : nullptr; }

    // Station timing (docs/DESIGN.md section 5.2).
    // An attempt has this long to associate (within a deferred scan's
    // wait), then this long more for an address: DHCP with lwIP's address
    // conflict detection (ESP-IDF's default) takes 5 to 10 s.
    static constexpr uint32_t kConnectTimeoutMs = 10000;
    static constexpr uint32_t kAddressTimeoutMs = 20000;
    static constexpr uint32_t kScanTimeoutMs = 15000;
    static constexpr uint32_t kApFallbackMs = 15000;  // not joined: the AP comes up
    static constexpr uint32_t kApLingerMs = 30000;    // joined: the AP goes down
    static constexpr uint32_t kApRetryMs = 1000;      // a refused AP start is retried this often, not every tick
    // A round that found its network's access point full (a phone's hotspot
    // takes about 5 stations) is tried again after this: each round scans
    // every channel, which the access point's clients and ESP-NOW lose
    // frames to, and a place frees up rarely.
    static constexpr uint32_t kFullRetryMs = 120000;
    // A network's access points tried in one round, when Network chooses them.
    static constexpr uint8_t kApsPerRound = 3;
    // The station waits this long for Ethernet at start and after its link
    // comes up (time for DHCP), before joining a network.
    static constexpr uint32_t kEthWaitMs = 5000;
    // How often the interfaces' state is read back from the platform: the
    // link, the addresses and the access point's clients. Events only make
    // a change known sooner: one the device's queue lost (or an address that
    // came without one, link-local from AutoIP) is caught up within this.
    static constexpr uint32_t kPollMs = 1000;
    // A changed setting is applied once the settings have been still this
    // long: the reply to the write goes out first (TesserAPI sends replies
    // after the API lock, so a new address could otherwise come first), and
    // a few quick patches make one reconnection.
    static constexpr uint32_t kApplyAfterMs = 150;
    // Scans a join makes again when its network is heard without its pinned
    // access point, before it joins any.
    static constexpr uint8_t kPinRescans = 2;
    // Beside a service that needs the station awake, a scan steps channel
    // by channel (kFirstScanChannel to kLastScanChannel), pausing this long
    // on the home channel between two, so NowTP hears the node throughout
    // the scan (docs/DESIGN.md section 5.2).
    static constexpr uint32_t kSplitScanPauseMs = 200;
    static constexpr uint8_t kFirstScanChannel = 1;
    static constexpr uint8_t kLastScanChannel = 13;
    // The records a split scan keeps: what one all-channel scan returns
    // (the platform's own limit, for each channel here).
    static constexpr size_t kMaxGathered = 20;
    // A network the gathered scan never heard (a hidden one) is tried by
    // an all-channel attempt only every this many split rounds: the
    // attempt itself scans every channel, and a hidden network is the
    // only case that needs it.
    static constexpr uint8_t kUnheardEvery = 4;

protected:
    void start() override;
    void tick(uint32_t nowMs) override;
    void event(const Event& e) override;

private:
    enum class Sta : uint8_t { Idle, Scanning, Connecting, Connected, Waiting };

    void join(uint32_t nowMs);
    bool startScan(bool forJoin, uint32_t nowMs);
    // One channel of a split scan (startScan() with splitScanWanted()):
    // the results gather until kLastScanChannel, then scanDone() sees
    // them whole. False resets the split scan, so the caller waits.
    bool startChannelScan(uint8_t channel, uint32_t nowMs);
    // A split scan runs only beside a service that needs the station
    // awake, and while the station is not connected: then an all-channel
    // scan would leave NowTP deaf for its whole duration.
    bool splitScanWanted() const { return dev_.stationAwake() && sta_ != Sta::Connected; }
    void gather(std::vector<ScanResult>& results);
    void scanDone(const std::vector<ScanResult>& results, uint32_t nowMs);
    // Tells NowTP's nodes nearby that the station is about to join `n` on
    // another channel, before the connection is attempted. Best-effort: the
    // radio may not run, and a network the last scan didn't hear has no
    // channel to announce.
    void announceChannel(const WifiNetwork& n);
    void connectNext(uint32_t nowMs);
    // After a failed attempt: the same network's next access point, when
    // Network chose the one that failed, else the next network.
    void connectOther(uint32_t nowMs);
    bool connectTo(const WifiNetwork& n, uint32_t nowMs);
    void wait(uint32_t nowMs);
    void showFailure();
    void connected(uint32_t nowMs);
    void lost(uint32_t nowMs);
    void checkSettings(uint32_t nowMs);
    void updateAp(uint32_t nowMs);
    bool startAp(uint8_t channel, uint32_t nowMs);
    void closeAp();
    // The channel the access point starts on: the channel lock's, else the
    // channel a saved network was last heard on, else its `channel` setting
    // (docs/DESIGN.md section 5.2, "The access point's channel").
    uint8_t apChannelWanted() const;
    void reportState();
    void ethLink(bool up, uint32_t nowMs);
    void ethGotIp(uint32_t nowMs);
    void ethDown(uint32_t nowMs, uint32_t waitMs = 0);
    void ethReaddress(uint32_t nowMs);
    void poll(uint32_t nowMs);
    void setApClients(int32_t n);
    bool stationKeptAway() const;
    bool pinMissed() const;
    // The strongest access point of `n` the last scan heard that the channel
    // lock allows, and the access point `pin` if given.
    const ScanResult* strongest(const WifiNetwork& n, const uint8_t* pin) const;
    bool heard(const WifiNetwork& n) const;
    bool ethWaits(uint32_t nowMs) const;
    void applyStation(uint32_t nowMs);
    void failed(const std::string& why);
    void updateStatus(uint32_t nowMs);
    void updateAddress();
    void applyMdns();
    bool routeVia(NetIf& out) const;
    void updateRoute();
    void refillDns(uint32_t nowMs);
    // `warn`: where the setup is applied, so a static address without its
    // fields is logged once per use, not at every read (refillDns(), each
    // scan).
    StaConfig config(const WifiNetwork& n, bool warn = false) const;
    const WifiNetwork* find(const std::string& ssid) const;
    IpConfig ethConfig(bool warn = false) const;
    std::string apSsid() const { return apSsid_.empty() ? dev_.hostname() : apSsid_; }

    Wifi* wifi_ = nullptr;
    Ethernet* eth_ = nullptr;  // with a board, on a chip that has the MAC
    IpStack* ipStack_ = nullptr;
    Mdns* mdnsService_ = nullptr;

    // Settings (persisted).
    std::vector<WifiNetwork> networks_;
    ApMode apMode_ = ApMode::Fallback;
    std::string apSsid_;  // empty: the hostname
    std::string apPassword_;
    // The access point's password in secure mode while apPassword_ is empty:
    // random, made once per device, readable by admins (docs/DESIGN.md
    // section 5.2).
    std::string apSecret_;
    tesser::Node* apSecretNode_ = nullptr;
    std::string apPasswordInUse();
    uint8_t apChannel_ = 1;
    // The channel the strongest saved network was last heard on since the
    // start (0: none yet): where the nodes that joined it are, so where an
    // access point that came up instead keeps the field together.
    uint8_t heardChannel_ = 0;
    uint8_t apStartedOn_ = 0;  // the channel the access point was started on
    bool apHidden_ = false;
    uint8_t apMaxConnections_ = 4;
    bool mdns_ = true;
    int8_t txPower_ = 0;
    PowerSave powerSave_ = PowerSave::Min;  // none by default beside a service that needs the station awake
    bool powerSaveChosen_ = false;          // set by the application (powerSave())
    StationMode staMode_ = StationMode::Fallback;  // Always without Ethernet
    bool ethWanted_ = false;
    bool ethEnabled_ = true;
    EthernetBoard ethBoard_;
    std::function<bool(EthernetBoard&)> ethChoose_;
    StaticIp ethStatic_;

    // Nodes whose writes the service follows, by generation.
    tesser::Node* networksNode_ = nullptr;
    tesser::Node* apsNode_ = nullptr;
    tesser::Node* mdnsNode_ = nullptr;
    Fingerprint apSettings_;  // what restarts the access point (secure mode included)
    tesser::Node* staStatus_ = nullptr;
    tesser::Node* apStatus_ = nullptr;
    tesser::EventNode* joined_ = nullptr;
    tesser::EventNode* failed_ = nullptr;
    tesser::Node* staModeNode_ = nullptr;
    tesser::Node* powerSaveNode_ = nullptr;
    tesser::Node* ethEnabledNode_ = nullptr;
    Fingerprint ethIpSettings_;  // Ethernet's static address
    tesser::Node* ethStatus_ = nullptr;
    tesser::EventNode* ethJoined_ = nullptr;
    uint32_t networksGen_ = 0, hostnameGen_ = 0, mdnsGen_ = 0;
    // The channel lock applied (Device::channelLock()), and the one last
    // read, applied once the settings are still.
    ChannelLock lock_, lockRead_;
    // Every setting checkSettings() applies, listed in start(): a change to
    // any waits kApplyAfterMs from the last.
    Fingerprint settings_;
    uint32_t settingsAtMs_ = 0;
    uint32_t staModeGen_ = 0, ethEnabledGen_ = 0, powerSaveGen_ = 0;

    // Station.
    Sta sta_ = Sta::Idle;
    uint32_t sinceMs_ = 0;      // the attempt's start, then its association
    bool associated_ = false;   // the attempt waits for its address
    uint32_t retryAtMs_ = 0;
    uint8_t backoff_ = 0;
    bool handshakeRetried_ = false;  // this episode's handshake retry, spent
    std::vector<std::string> candidates_;
    size_t candidate_ = 0;
    StaConfig current_;  // the network being joined or joined
    uint8_t refused_[kApsPerRound - 1][6] = {};  // its access points that failed this round, skipped by strongest()
    uint8_t refusedCount_ = 0;
    std::vector<ScanResult> lastScan_;  // the last scan's results, hidden ones included (empty SSID)
    std::vector<ScanResult> apsScan_;  // lastScan_ without the empty-SSID (hidden) records, for accessPoints
    bool scanning_ = false;   // a scan slice is in flight (one channel, in a split scan)
    bool splitScan_ = false;  // gathering channel by channel, between slices too
    bool scanWasSplit_ = false;  // the scan scanDone() is finishing was split
    uint8_t splitChannel_ = 0;   // the channel of the slice in flight, or last done
    uint32_t splitPauseUntilMs_ = 0;  // next slice starts at this time
    std::vector<ScanResult> gathered_;  // the split scan's results so far
    uint32_t unheardRounds_ = 0;  // rounds since a scan heard a saved network
    bool scanForJoin_ = false;
    uint8_t pinRescans_ = 0;  // scans this join made again for a pinned access point not heard
    bool full_ = false;       // this round found a network's access point full
    bool scanWanted_ = false;
    uint32_t scanStartMs_ = 0;
    std::vector<tesser::Pending> scanWaiters_;
    uint32_t connectedAtMs_ = 0;
    uint32_t lostAtMs_ = 0;
    bool apRefused_ = false;  // the last startAp was refused, at apRefusedAtMs_
    uint32_t apRefusedAtMs_ = 0;
    std::string failure_;      // why the last attempt failed: "\"Home\": not found (reason 201)"
    std::string failureShown_; // the last one toasted
    std::string staState_;     // wifi/status/state

    // Station status.
    bool linkUp_ = false;
    std::string linkSsid_, linkIp_, linkBssid_;
    uint8_t linkChannel_ = 0;

    // Ethernet.
    bool ethLink_ = false;
    bool ethOnline_ = false;  // with an address
    bool ethLease_ = false;   // from DHCP (not static, not link-local)
    bool ethStaticOn_ = false;  // a static address is applied
    uint32_t ethGateway_ = 0;   // its address's gateway: the lease's router, or the static one
    std::string ethState_;      // ethernet/status/state
    uint32_t ethWaitUntilMs_ = 0;  // the station waits for Ethernet until then
    bool ethWaitLeft(uint32_t nowMs) const;
    std::string ethIp_, ethMac_;
    uint16_t ethMbps_ = 0;

    uint32_t polledAtMs_ = 0;  // poll()
    // DNS: when each interface's lease was last renewed to refill the list
    // (by NetIf), so a silent DHCP server isn't asked again at once.
    uint32_t renewedAtMs_[2] = {};
    bool renewed_[2] = {};
    // The default route's interface, as last set (updateRoute()).
    bool routeSet_ = false;
    NetIf route_ = NetIf::Station;

    // Addresses, for Device::address().
    uint32_t staAddr_ = 0, ethAddr_ = 0, apAddr_ = 0;
    uint8_t ethMacBytes_[6] = {};

    // Access point.
    bool apUp_ = false;
    bool captive_ = false;
    std::string apIp_;
    int32_t apClients_ = 0;
    ApOverride apOverride_ = ApOverride::None;
    uint32_t apOverrideUntilMs_ = 0;
};

}  // namespace tesserkit
