#pragma once

// The platform layer (docs/DESIGN.md section 3.3): what services need from
// the chip, as narrow interfaces. src/tesserkit/platform/esp/ implements them
// on ESP-IDF (which Arduino-ESP32 3.x ships); test/fake_platform.* in memory.
//
// Each service takes the interfaces it uses from the device's Platform, and
// installs the ESP implementation when none was given, so an interface whose
// service isn't instantiated isn't linked.

#include <stddef.h>
#include <stdint.h>

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "tesser/budget.h"
#include "tesser/value_types.h"

namespace tesser {
class Api;
class DatagramEndpoint;
class Object;
class Storage;
class UdpLink;
struct PeerAddress;
}  // namespace tesser

namespace nowtp {
class TimeSync;
}  // namespace nowtp

namespace tesserkit {

// Something a platform task reports (Wi-Fi, SNTP, MQTT). Posted to the device,
// which hands it to every service in its own task, under the API lock. The
// device's queue is bounded (Device::post()), so an event can be lost: a
// service keeps no state that only an edge would correct, and reads the
// platform's state back instead (Network's link and addresses).
struct Event {
    enum class Type : uint8_t {
        ScanDone,         // Wifi::scan() finished
        StaAssociated,    // the station joined a network; its address comes next (StaGotIp)
        StaGotIp,         // the station joined and has an address
        StaDisconnected,  // value: a StaReason; text: the platform's own code, for logs
        ApClients,        // value: stations joined to the access point
        TimeSynced,       // SNTP set the clock
        MqttConnected,    // value: the session
        MqttDisconnected, // value: the session; text: why
        MqttMessage,      // value: the session; text: the topic; data: the payload (at most 8 queued)
        NowTpPeers,       // nodes were found or lost (one queued at most)
        NowTpChannel,     // value: the channel ESP-NOW moved to
        NowTpPairing,     // value: 0 if the pairing succeeded; text: the other node, or why not
        EthLink,          // value: 1 when the cable's link came up, 0 when it went down
        EthGotIp,         // Ethernet has an address
        PeersChanged,     // a node under /peers was mounted, got a route, or changed state or route (one queued at most)
        DeviceLost,       // text: the MAC of a device an endpoint lost (Peers::watch()); value: tesser::PeerLoss
        PeerRefused,      // text: the MAC of a device that refused this device's token
        DnsEmpty,         // an interface changed and the DNS servers' list is empty (IpStack; one queued at most)
    };
    Type type;
    int32_t value = 0;
    std::string text;
    std::string data;
};

// Why the station left a network or couldn't join it (StaDisconnected's
// value), translated by the platform from its own codes.
enum class StaReason : int32_t {
    Left,           // asked to (Wifi::disconnect()): not a failure
    NotFound,       // no access point of that name (or none that matches)
    Handshake,      // the handshake failed: a wrong key, the access point's stale session of the station's MAC, or memory
    Refused,        // the access point refused the connection
    Full,           // the access point has as many stations as it takes (a phone's hotspot: about 5)
    Other,          // lost (beacons gone), or anything else: the event's text says which
};
using EventSink = std::function<void(Event)>;

enum class ResetReason : uint8_t { PowerOn, Software, Panic, Watchdog, Brownout, DeepSleep, Other };

// Facts fixed at boot.
struct BootInfo {
    std::string chip;        // "ESP32-D0WD-V3 rev 3.0, 2 cores, 240 MHz"
    std::string target;      // "esp32"
    uint16_t imageChipId = 0;  // the chip id app images must declare
    uint32_t flashSize = 0;    // bytes
    std::string idf;         // ESP-IDF version
    uint8_t mac[6] = {};     // station MAC
    ResetReason resetReason = ResetReason::Other;
    bool psram = false;
    // The running image.
    std::string version, project, built;
    std::string slot;        // "ota_0"
    uint32_t slotSize = 0;   // bytes
    uint32_t appSize = 0;    // bytes
};

// The chip: always present.
class Core {
public:
    virtual ~Core() = default;
    virtual void info(BootInfo& out) = 0;
    virtual uint64_t uptimeMs() = 0;
    // Internal RAM, which is what runs out (Wi-Fi, lwIP, DMA and the stacks
    // need it): PSRAM apart, where the chip has some.
    virtual uint32_t freeHeap() = 0;
    virtual uint32_t minFreeHeap() = 0;
    // The largest block one allocation can get: a fragmented heap aborts on
    // a large one with plenty free in all.
    virtual uint32_t largestFreeBlock() = 0;
    virtual uint32_t freePsram() = 0;
    virtual uint32_t minFreePsram() = 0;
    // False on chips without a sensor.
    virtual bool temperature(float& celsius) = 0;
    // Leaves the station's session with its access point, before a restart:
    // the AP would hold a session for this MAC, and the rejoin can fail the
    // 4-way handshake against the stale one. Bounded (a short wait for the
    // driver's disconnect event), and does nothing when the station is not
    // joined.
    virtual void deauth() = 0;
    virtual void restart() = 0;
    // Cryptographically random bytes (salts, keys).
    virtual void random(uint8_t* out, size_t len) = 0;
    // Runs `fn` in a task of its own (downloads), which ends with it.
    virtual bool spawn(const char* name, uint32_t stackBytes, std::function<void()> fn) = 0;
};

// One access point a scan heard.
struct ScanResult {
    std::string ssid;
    uint8_t bssid[6] = {};
    int8_t rssi = 0;
    uint8_t channel = 0;
    bool secure = false;
};

// An interface's IPv4 setup: DHCP, or a static address.
struct IpConfig {
    bool staticIp = false;
    uint32_t ip = 0, mask = 0, gateway = 0, dns = 0;  // a.b.c.d as (a << 24) | ...

    bool operator==(const IpConfig& o) const {
        return staticIp == o.staticIp && ip == o.ip && mask == o.mask && gateway == o.gateway && dns == o.dns;
    }
    bool operator!=(const IpConfig& o) const { return !(*this == o); }
};

struct StaConfig : IpConfig {
    std::string ssid, password;
    // Only this access point of the network (several can share its name).
    bool bssidSet = false;
    uint8_t bssid[6] = {};
    // Only access points on this channel (Network's wifi/channel): the
    // driver looks there first. 0: any.
    uint8_t channel = 0;
};

struct StaInfo {
    std::string ssid;
    uint32_t ip = 0;
    int8_t rssi = 0;
    uint8_t channel = 0;
    uint8_t bssid[6] = {};
};

// The station's power save: none (lowest latency), modem sleep between
// beacons (ESP-IDF's default), or maximum (sleeps through several).
enum class PowerSave : uint8_t { None, Min, Max };

struct ApConfig {
    std::string ssid, password;  // an empty password makes an open network
    uint8_t channel = 1;
    bool hidden = false;
    uint8_t maxConnections = 4;  // stations the access point accepts (1-10)
};

// Wi-Fi and IP: Network's.
class Wifi {
public:
    virtual ~Wifi() = default;
    // Starts the radio in station mode; events go to `sink` from then on.
    virtual void begin(const char* hostname, EventSink sink) = 0;
    virtual void hostname(const char* name) = 0;
    virtual void txPower(int8_t dBm) = 0;
    // The current maximum transmit power in dBm (0: unknown): what the
    // driver runs now, whatever set it.
    virtual int8_t txPower() const = 0;
    virtual void powerSave(PowerSave mode) = 0;
    // Asynchronous: Event::ScanDone, then scanResults(): one per access
    // point heard, hidden networks left out. Called once per ScanDone,
    // wanted or not: the platform frees its own list then.
    virtual bool scan() = 0;
    // One channel only: the same ScanDone/scanResults() contract, the
    // results only from that channel. Network steps channel by channel
    // beside a service that needs the station awake (docs/DESIGN.md
    // section 5.2), gathering the results before it reads any of them.
    virtual bool scan(uint8_t channel) = 0;
    virtual std::vector<ScanResult> scanResults() = 0;
    // Asynchronous: Event::StaAssociated then Event::StaGotIp, or
    // Event::StaDisconnected.
    virtual bool connect(const StaConfig& config) = 0;
    virtual void disconnect() = 0;
    // False while not connected: the station's state as the platform keeps
    // it, whatever events the device's queue lost.
    virtual bool staInfo(StaInfo& out) = 0;
    virtual bool startAp(const ApConfig& config) = 0;
    virtual void stopAp() = 0;
    virtual uint32_t apIp() = 0;
    // Stations joined to the access point now (0 while it is down).
    virtual int32_t apClients() = 0;
    // A DNS server answering every name with the access point's address, and
    // the HTTP server's 404 handler redirecting to the interface.
    virtual void captivePortal(bool on) = 0;
};

// How a board wires its Ethernet: a PHY on the ESP32's internal MAC (RMII),
// or a module with its own MAC on SPI (W5500), for chips without that MAC.
// Fixed by the hardware. Presets for known boards are in network.h.
struct EthernetBoard {
    // PHYs the driver knows by name; any other works as Generic (the
    // registers IEEE 802.3 standardizes). W5500: WIZnet's MAC and PHY in one
    // chip on SPI, wired by the SPI fields below (the RMII ones unused).
    enum class Phy : uint8_t { Generic, Lan8720, Ip101, Rtl8201, Dp83848, Ksz8081, W5500 };
    // The 50 MHz RMII clock: from an oscillator on the board into GPIO 0, or
    // out of the ESP32 on GPIO 0, 16 or 17 (unstable with Wi-Fi on, the
    // ESP32's errata say).
    enum class Clock : uint8_t { In, Out };

    Phy phy = Phy::Generic;
    int8_t address = -1;  // on the MDIO bus; -1 finds it
    int8_t mdc = 23, mdio = 18;
    int8_t power = -1;  // a GPIO powering the PHY or its oscillator, -1 if none
    Clock clock = Clock::In;
    int8_t clockGpio = 0;
    // A module on SPI: the bus's pins (SPI2), its chip select, its interrupt
    // (-1: polled every 10 ms) and reset (-1 if none) pins, the bus's clock.
    int8_t sck = -1, miso = -1, mosi = -1, cs = -1, irq = -1, reset = -1;
    uint8_t spiMhz = 20;

    bool spi() const { return phy == Phy::W5500; }
    // Whether the wiring takes `pin`: its own pins, and on RMII the ESP32's
    // fixed data pins (19, 21, 22, 25, 26, 27), so nothing else drives them.
    bool uses(int8_t pin) const;
};

struct EthInfo {
    bool link = false;
    uint32_t ip = 0;     // 0 until it has one
    uint32_t gateway = 0;  // the lease's router, or the static one; 0 if none
    uint16_t mbps = 0;   // 10 or 100 with a link
    bool fullDuplex = false;
    uint8_t mac[6] = {};
};

// Ethernet: Network's, when the application declares a board.
class Ethernet {
public:
    virtual ~Ethernet() = default;
    // Starts the MAC and the PHY; events go to `sink` from then on: EthLink,
    // EthGotIp. False if the hardware didn't answer.
    virtual bool begin(const EthernetBoard& board, const char* hostname, const IpConfig& ip, EventSink sink) = 0;
    virtual void hostname(const char* name) = 0;
    // DHCP or a static address, from now on. With DHCP, an address may
    // also appear without an event: a link-local one (169.254/16), where the
    // stack has AutoIP, while DHCP keeps asking.
    virtual void address(const IpConfig& ip) = 0;
    // Stops the MAC and the PHY (no link), or starts them again.
    virtual void enabled(bool on) = 0;
    // False before begin(). The link and the address as they are now,
    // whatever events the device's queue lost.
    virtual bool info(EthInfo& out) = 0;
};

// The interfaces whose addresses Network manages.
enum class NetIf : uint8_t { Station, Ethernet, AccessPoint };

// What the IP stack shares between the interfaces: Network's, which decides
// both (docs/DESIGN.md section 5.2).
// - One list of DNS servers. A DHCP lease's acknowledgement writes its
//   servers there; the stack empties it when an interface starts its DHCP
//   client (a station associating, a cable's link) or takes a static address.
// - One default route, which traffic beyond the interfaces' own subnets takes.
class IpStack {
public:
    virtual ~IpStack() = default;
    // Events go to `sink` from then on: DnsEmpty, when an interface's state
    // changed (an address, up or down) and left the list empty.
    virtual void begin(EventSink sink) = 0;
    // The first server, 0 if none.
    virtual uint32_t dnsServer() = 0;
    virtual void setDnsServer(uint32_t ip) = 0;
    // Renews the interface's DHCP lease now, whose acknowledgement writes the
    // lease's servers again (asynchronously): false if it has no lease.
    virtual bool renewLease(NetIf n) = 0;
    // The interface the default route goes through, from now on, whatever
    // addresses come and go: Network sets it again when it should change.
    virtual void setDefault(NetIf n) = 0;
};

// The transport of TesserKIT's light mDNS responder (MdnsLight): one UDP
// socket on 5353 per interface, each joined to 224.0.0.251 on its own. Polled
// from the device's task, so nothing crosses into lwIP's threads
// (docs/DESIGN.md section 5.2).
class MdnsSocket {
public:
    virtual ~MdnsSocket() = default;
    // The next datagram heard on interface `n`, without blocking: its length
    // (truncated to `cap`), or 0 if none. `fromIp` is a.b.c.d as
    // (a << 24) | ...
    virtual size_t receive(NetIf& n, uint8_t* buf, size_t cap, uint32_t& fromIp, uint16_t& fromPort) = 0;
    // One datagram out of interface `n`.
    virtual bool send(NetIf n, uint32_t ip, uint16_t port, const uint8_t* data, size_t len) = 0;
};

// mDNS: Network's, unless built with TESSERKIT_NO_MDNS.
class Mdns {
public:
    virtual ~Mdns() = default;
    // <hostname>.local with _http._tcp and _tesser._tcp services on `port`
    // (none if 0); off when `on` is false.
    virtual void set(bool on, const char* hostname, const char* version, uint16_t port) = 0;
    // The discovery groups in the services' TXT records (`group=`), from
    // now on; empty: none (Peers, docs/DESIGN.md section 5.19).
    virtual void group(const char* groups) = 0;
    // The name actually announced now: the hostname, or a `-N` rename after
    // a conflict (the light responder); empty when the responder keeps the
    // configured hostname (the ESP-IDF component, and the host's fake).
    // The strict mode's Host check accepts it too (docs/DESIGN.md section 7).
    virtual std::string announced() const { return std::string(); }
    // Interface `n` has address `ip` now (0 when it went down): the light
    // responder re-probes and re-announces there, or says goodbye; the
    // ESP-IDF component manages its interfaces itself.
    virtual void address(NetIf, uint32_t) {}
    // The protocol's timers, from Network's tick (every 20 ms on the device):
    // the light responder sends what is due through its socket; the ESP-IDF
    // one does nothing.
    virtual void tick(uint32_t) {}
};

// The clock and SNTP: Time's.
class Clock {
public:
    virtual ~Clock() = default;
    virtual void begin(EventSink sink) = 0;
    virtual int64_t epochMs() = 0;
    virtual void setEpochMs(int64_t ms) = 0;
    // A POSIX TZ string, applied to localtime() everywhere in the firmware.
    virtual void timezone(const char* posix) = 0;
    // Asynchronous: Event::TimeSynced on each synchronization.
    virtual void sntp(bool on, const char* server) = 0;
};

// The OTA slots: Firmware's. One update at a time.
class Ota {
public:
    virtual ~Ota() = default;
    // Size of the slot the next update goes to.
    virtual uint32_t nextSlotSize() = 0;
    // Starts writing the next slot; `size` 0 if unknown.
    virtual tesser::Check open(uint32_t size) = 0;
    virtual tesser::Check write(const uint8_t* data, size_t len) = 0;
    // Verifies the image and makes it boot next.
    virtual tesser::Check finish() = 0;
    virtual void abort() = 0;
    // The running image is new and not confirmed yet (rollback enabled).
    virtual bool pending() = 0;
    virtual bool confirm() = 0;
    // Makes the previous image boot next.
    virtual tesser::Check rollback() = 0;
    // The running image, for Firmware's updates of the peers that run the
    // same firmware (docs/DESIGN.md section 5.4): its length in bytes as the
    // image says (0 if it can't be read), and up to `len` of its bytes at
    // `offset` (how many, or -1). Any task.
    virtual uint32_t runningSize() { return 0; }
    virtual int readRunning(uint32_t offset, uint8_t* buf, size_t len) {
        (void)offset;
        (void)buf;
        (void)len;
        return -1;
    }
};

// A response to HttpClient::get(), its body read as it arrives.
class HttpResponse {
public:
    virtual ~HttpResponse() = default;
    virtual int status() = 0;
    // The body's length, -1 if unknown.
    virtual int64_t length() = 0;
    // Up to `len` bytes of the body: how many, 0 at its end, -1 if the
    // transfer failed or was cut short.
    virtual int read(uint8_t* buf, size_t len) = 0;
};

// A blocking HTTP(S) client for a platform task: Firmware's downloads and
// release checks.
class HttpClient {
public:
    virtual ~HttpClient() = default;
    // GETs `url`, following redirects, and hands the response (whatever its
    // status) to `fn`, whose result get() returns. Fails without calling
    // `fn` when no response came.
    virtual tesser::Check get(const char* url, const std::function<tesser::Check(HttpResponse&)>& fn) = 0;
};

// The core dump partition: System's.
class Coredump {
public:
    virtual ~Coredump() = default;
    // Bytes of the stored dump, 0 if none.
    virtual uint32_t size() = 0;
    virtual int read(uint32_t offset, uint8_t* buf, size_t len) = 0;
    virtual bool erase() = 0;
};

// A flash filesystem (LittleFS): Files'. Files themselves are read and written
// through stdio and dirent below the mount point, the same on the host.
class Filesystem {
public:
    virtual ~Filesystem() = default;
    // Mounts the partition labelled `label` (null: "files", else "spiffs")
    // at `root`. True if it is mounted, by this call or before it (an
    // application's LittleFS.begin()). A partition that holds no LittleFS
    // (blank, or another filesystem) is formatted first. One that holds a
    // LittleFS that doesn't mount (a power cut, no memory, a newer on-disk
    // version) is never formatted: it may hold the settings. False then,
    // with `why` saying what happened ("" when there is no partition).
    virtual bool mount(const char* label, const char* root, std::string& why) = 0;
    // Bytes of the partition, and in use.
    virtual bool usage(uint64_t& total, uint64_t& used) = 0;
    // Erases every file; mounted again after.
    virtual bool format() = 0;
};

// A datagram as it arrived: its bytes (up to 640), its sender, and when
// (Core::uptimeMs()'s clock, in µs).
using UdpReceiver = std::function<void(const uint8_t* data, size_t len, uint32_t fromIp, uint64_t atUs)>;

// A UDP socket bound to a port: ArtNet's and Sacn's. Used from the device's
// task, but for what listen() runs.
class UdpSocket {
public:
    virtual ~UdpSocket() = default;
    // The next waiting datagram, without blocking: its length (truncated to
    // `cap`), or 0 if none. `fromIp` is a.b.c.d as (a << 24) | ...
    virtual size_t receive(uint8_t* buf, size_t cap, uint32_t& fromIp, uint16_t& fromPort) = 0;
    virtual bool send(uint32_t ip, uint16_t port, const uint8_t* data, size_t len) = 0;
    // The address and MAC of the interface a datagram to `to` leaves by, as
    // the IP stack routes it: the first interface up whose subnet holds
    // `to`, else the default route's. False if there is none.
    virtual bool source(uint32_t to, uint32_t& ip, uint8_t mac[6]) = 0;
    // Hands each datagram to `fn` as it arrives, from a task of the
    // socket's (`name`, at `priority`, on `core`, -1 either, with
    // `stackBytes`) until the socket is destroyed, which waits for the task
    // to end; receive() then has nothing. False if there is no such task.
    virtual bool listen(const char* name, uint8_t priority, int8_t core, uint32_t stackBytes, UdpReceiver fn) = 0;
};

class Udp {
public:
    virtual ~Udp() = default;
    // A socket receiving on `port` (unicast, broadcast, and the groups
    // UdpGroups joined for it), or null.
    virtual std::unique_ptr<UdpSocket> open(uint16_t port) = 0;
};

// IPv4 multicast groups for UDP sockets: Sacn's. Apart from Udp, so a
// build without it doesn't link IGMP.
class UdpGroups {
public:
    virtual ~UdpGroups() = default;
    // The groups `socket` receives, joined on every interface with IGMP and
    // left when no longer listed (an empty list before the socket closes).
    // The same list again joins the interfaces that appeared since. While a
    // socket has groups, Ethernet passes every multicast frame on (the ESP32
    // MAC filters seven addresses, which the system's groups mostly take).
    virtual bool set(UdpSocket& socket, const std::vector<uint32_t>& groups) = 0;
};

// What the IP stack routes to a Tunnel: one IPv4 packet, whole. Called from
// the IP stack's task: copy what is kept, and return soon, without calling
// the Tunnel (up() and down() wait for that task).
using TunnelOutput = std::function<void(const uint8_t* packet, size_t len)>;

// An IP interface with no link layer: packets in and out as bytes (a VPN's
// tunnel, Tailscale's). It never takes the default route: the IP stack sends
// it what its subnet holds, and nothing else. No mDNS, no DHCP.
class Tunnel {
public:
    virtual ~Tunnel() = default;
    // Brings the interface up at `ip` with a /`prefix` subnet (Tailscale:
    // 100.64.0.0/10) and packets of up to `mtu` bytes, handing what the IP
    // stack routes to it to `out`; again with other values, it moves. False
    // if it couldn't (no memory).
    virtual bool up(uint32_t ip, uint8_t prefix, uint16_t mtu, TunnelOutput out) = 0;
    // Takes the interface away; `out` isn't called after it returns.
    virtual void down() = 0;
    // Hands one IPv4 packet to the IP stack as if it had arrived on the
    // interface, from any task: false if it was dropped (down, no memory).
    virtual bool input(const uint8_t* packet, size_t len) = 0;
};

// A TCP connection, plain or with TLS, that stays open (Tailscale's control
// channel and relays). Read and written without blocking from one task,
// which sleeps in TcpClient::wait() between.
class TcpStream {
public:
    enum class State : uint8_t { Connecting, Open, Closed };
    // Closes it; one still connecting ends in the client's task, unseen.
    virtual ~TcpStream() = default;
    virtual State state() = 0;
    // Why it closed, or never opened: empty until then.
    virtual std::string error() = 0;
    // The bytes received, up to `cap`, without blocking: their count, 0 if
    // none are waiting, -1 once closed. Read until 0 before waiting:
    // wait() only sees what the connection hasn't received yet.
    virtual int read(uint8_t* buf, size_t cap) = 0;
    // Takes what the connection has room for now, without blocking: the
    // count of bytes taken from the front of `data` (perhaps fewer than
    // `len`; 0 when it has no room), -1 once closed. Offer the rest again
    // later. Bytes taken go out in order; with TLS some may wait inside the
    // stream for the socket (a record it hasn't taken whole): any read() or
    // write() pushes them on, and wait() ends when the socket has room.
    virtual int write(const uint8_t* data, size_t len) = 0;
};

// Opens TcpStreams, and puts the task using them to sleep until one has
// something for it.
class TcpClient {
public:
    virtual ~TcpClient() = default;
    // A connection to `host`:`port`: with TLS, the server's certificate
    // checked against the certificate bundle for `host`, when `tls`; plain
    // TCP otherwise. The name lookup, connection and handshake run in a task
    // of the client's, for at most `timeoutMs`; the stream is Connecting
    // until they end, which wakes wait(). `memory`: the connection's bytes
    // from TesserAPI's byte budget (kTlsBytes with TLS, or reserveTls()),
    // settled once its buffers exist and held until it is destroyed. Null if
    // it couldn't start (no task).
    virtual std::unique_ptr<TcpStream> connect(const char* host, uint16_t port, bool tls, uint32_t timeoutMs,
                                               tesser::Reservation memory) = 0;
    // Blocks the calling task until one of this client's streams has bytes
    // or closed, one holding bytes write() took has room to send them, a
    // connection's attempt ended, `udp` (read with receive()) has a datagram,
    // wake() was called, or `timeoutMs` passed. One task waits at a time.
    virtual void wait(uint32_t timeoutMs, UdpSocket* udp = nullptr) = 0;
    // Ends the wait under way, or else the next one, from any task.
    virtual void wake() = 0;
};

// A Tailscale node (docs/DESIGN.md section 5.28): tsesp's engine (ts_node),
// which owns no task, socket or clock. It calls its TailscaleHost for them,
// from inside its own calls, on the caller's task; every call to it comes
// from one task at a time.
struct TailscaleLimits {
    uint16_t maxPeers = 0;           // peer records kept from the netmap (~210 B each); 0: 32, 64 with PSRAM
    uint16_t maxSessions = 0;        // peers with a WireGuard session (~1 KB each); 0: 8, 24 with PSRAM
    // Access rules (ACLs) that apply to this node, 16 B each: one per rule,
    // plus one per source range and per destination port range. A rule for a
    // group of 50 devices takes about 50. Beyond it, every new connection to
    // the node is refused.
    uint16_t maxFilterEntries = 64;
    uint16_t maxFlows = 16;          // UDP flows this node opened, whose replies pass the filter
    uint8_t maxRelays = 1;           // DERP relays at once: a TLS session each (kTlsBytes)
    uint8_t stagedPackets = 4;       // outbound packets held per handshake in progress
};

struct TailscaleConfig {
    std::string hostname;
    std::string authKey;  // empty: interactive login (TailscaleEvent::LoginUrl)
    std::string tags;     // "tag:sensor,tag:home" to ask for when registering; empty: none
    bool ephemeral = false;
    uint16_t udpPort = 41641;
    TailscaleLimits limits;
};

enum class TailscaleState : uint8_t {
    Stopped,
    NoLink,       // setLink() said the network is down
    Connecting,   // to the control server
    Registering,
    NeedsLogin,   // no auth key: waiting for someone at the login URL
    Running,      // in the tailnet, with an address
    Backoff,      // waiting to try again after a failure
    KeyExpired,   // registering again
    LoggedOut,
    Failed,       // trying again won't help: the status's error says why
};

struct TailscaleEvent {
    enum class Kind : uint8_t {
        State,      // `state`
        Address,    // the node's tailnet address (`ip`, `prefix`), or 0 when it lost it
        LoginUrl,   // a login URL is waiting (TailscaleNode::loginUrl())
        Peers,      // the peer table changed
        Relay,      // a relay connected (`region`), or none (0)
        KeyExpiry,  // `keyExpiry` changed
        LoggedOut,  // logout() finished; the stored state is erased
    };
    Kind kind = Kind::State;
    TailscaleState state = TailscaleState::Stopped;
    uint32_t ip = 0;  // a.b.c.d as (a << 24) | ...
    uint8_t prefix = 0;
    uint16_t region = 0;
    int64_t keyExpiry = 0;  // Unix seconds; 0: never
};

struct TailscaleStatus {
    TailscaleState state = TailscaleState::Stopped;
    std::string error;    // the last error, in words; empty: none
    uint32_t ip = 0;      // the node's tailnet address, 0 without one
    std::string name;     // its MagicDNS name, "host.tailnet.ts.net"
    std::string relay;    // the relay's region code ("fra"), empty without one
    int64_t keyExpiry = 0;
    uint16_t peers = 0, online = 0, dropped = 0, direct = 0, relayed = 0;
    uint32_t txPackets = 0, rxPackets = 0;
    uint32_t filtered = 0;  // packets from peers the access rules refused
};

// Another device of the tailnet.
struct TailscalePeer {
    uint32_t ip = 0;      // its tailnet address
    bool online = false;  // connected to the control server
    std::string os;       // "linux", "iOS"; a device on tsesp's engine says "esp32"; empty: not told
    std::string name{};   // its short name
    // How it is reached, once they talk: neither when they don't.
    bool direct = false, relayed = false;
    uint16_t latencyMs = 0;  // the direct path's last round trip; 0: not measured
};

enum class TailscaleTx : uint8_t { Sent, Staged, NoRoute, NoPath, Dropped };

// What a TailscaleNode asks of its integrator, from inside its own calls.
// Streams: a handle >= 0 per connection; reads and writes return a count,
// 0 for a stream's clean end (reads only), kWouldBlock or kError.
class TailscaleHost {
public:
    static constexpr int kError = -1;
    static constexpr int kWouldBlock = -2;
    virtual ~TailscaleHost() = default;
    // Starts a connection and returns at once: a handle, or kError if none
    // can start now. `relay`: TLS, checked against `host`; plain TCP else.
    virtual int streamOpen(bool relay, const char* host, uint16_t port) = 0;
    virtual int streamRead(int handle, uint8_t* buf, size_t cap) = 0;
    virtual int streamWrite(int handle, const uint8_t* data, size_t len) = 0;
    virtual void streamClose(int handle) = 0;
    virtual void udpSend(uint32_t ip, uint16_t port, const uint8_t* data, size_t len) = 0;
    // A packet from the tailnet that passed the filter, for the IP stack.
    virtual void tunnelOutput(const uint8_t* packet, size_t len) = 0;
    virtual void onEvent(const TailscaleEvent& e) = 0;
    // The node's stored state, an opaque blob of at most 256 bytes: its
    // length, 0 if none, -1 on error. Saving an empty one erases it.
    virtual int stateLoad(uint8_t* buf, size_t cap) = 0;
    virtual bool stateSave(const uint8_t* data, size_t len) = 0;
    virtual void random(uint8_t* out, size_t len) = 0;
    // Unix seconds, 0 while the clock isn't set.
    virtual int64_t unixTime() = 0;
    // Never holds a key or a login URL.
    virtual void log(int level, const char* message) = 0;  // 0 error, 1 warning, 2 info, 3 debug
};

class TailscaleNode {
public:
    virtual ~TailscaleNode() = default;
    // Builds the node for `config` (its memory, from PSRAM when there is
    // some): false if there wasn't enough. Makes no callback. Again after
    // release(), to change the configuration.
    virtual bool init(const TailscaleConfig& config, TailscaleHost& host) = 0;
    // Gives its memory back, after stop().
    virtual void release() = 0;
    // The bytes it holds: 0 before init() and after release().
    virtual size_t memoryBytes() const = 0;
    virtual void start(uint32_t nowMs) = 0;
    // Closes every stream; keeps the identity and registration.
    virtual void stop() = 0;
    // The local network's address and prefix, or 0 when it went down.
    virtual void setLink(uint32_t nowMs, uint32_t ip, uint8_t prefix) = 0;
    // Leaves the tailnet, then erases the stored state (Event LoggedOut).
    virtual void logout(uint32_t nowMs) = 0;
    // Does what is due: the time of the next deadline, in the same clock
    // (wrap-safe: wait int32_t(next - now) ms, now if that's <= 0).
    virtual uint32_t tick(uint32_t nowMs) = 0;
    // A datagram from the UDP socket; `buf` may be decrypted in place.
    virtual void udpInput(uint32_t nowMs, uint32_t ip, uint16_t port, uint8_t* buf, size_t len) = 0;
    // A packet from the IP stack for a tailnet address.
    virtual TailscaleTx tunnelInput(uint32_t nowMs, const uint8_t* packet, size_t len) = 0;
    // A peer's address by name ("host", "host.tailnet.ts.net"): false if
    // no such peer is known. Makes no callback, changes nothing.
    virtual bool resolve(const char* name, uint32_t& ip) = 0;
    virtual void status(TailscaleStatus& out) = 0;
    // The other devices by index, from 0: false past the last.
    virtual bool peer(int index, TailscalePeer& out) {
        (void)index;
        (void)out;
        return false;
    }
    // The interactive login's URL, or empty: it grants a login, so it
    // never goes to a log.
    virtual std::string loginUrl() = 0;
};

struct MqttConfig {
    std::string uri;  // "mqtt://host:1883", "mqtts://...", "ws://...", "wss://..."
    std::string user, password, clientId;
    // Published by the broker if the connection is lost, retained.
    std::string willTopic, willPayload;
    // Subscribed to (QoS 1) on each connection.
    std::vector<std::string> subscriptions;
};

// An MQTT client: Mqtt's. One session at a time.
class MqttClient {
public:
    virtual ~MqttClient() = default;
    // Connects, and reconnects whenever the connection is lost, until
    // stop(). Events carry the session's number in `value`: MqttConnected,
    // MqttDisconnected, MqttMessage. Returns the session (> 0), or 0.
    // `memory`: the session's bytes, from TesserAPI's byte budget, held
    // until the session has ended and freed what it took (after stop()
    // returned), and settled once its buffers are allocated.
    virtual int32_t start(const MqttConfig& config, EventSink sink, tesser::Reservation memory) = 0;
    // Publishes the will (a clean disconnection doesn't), then ends the
    // session, without blocking. Its events may still be in the device's
    // queue: they carry its number.
    virtual void stop() = 0;
    // Queues a message (QoS 0) without blocking, its strings moved in;
    // false if it can't (the queue full, or the byte budget short).
    virtual bool publish(std::string topic, std::string payload, bool retain) = 0;
    // Whether the running session is connected now, for when the device's
    // queue lost its events; false if the client can't tell.
    virtual bool connectedNow(bool& connected) {
        (void)connected;
        return false;
    }
};

// Bluetooth LE: Bluetooth's. TesserAPI's BleTransport (the Nordic UART
// Service) on the API, one client at a time.
class Ble {
public:
    virtual ~Ble() = default;
    // Starts the stack and advertises under `name`, again after end().
    // False if it couldn't.
    virtual bool begin(tesser::Api& api, const char* name) = 0;
    // Stops the stack and gives its memory back, dropping the client. False
    // if the transport can't (advertise(false) is what's left).
    virtual bool end() = 0;
    // Before the first begin(), for a device that boots with Bluetooth off:
    // gives the memory the build sets aside for Bluetooth from the start (on
    // ESP-IDF, the controller's reserved DRAM and the stack's static data)
    // to the heap. begin() then fails until the next restart. False if the
    // build can't.
    virtual bool release() { return false; }
    // Stops advertising and drops the client, or advertises again. False if
    // the transport can't do it while running (it then applies at the next
    // boot).
    virtual bool advertise(bool on) = 0;
    // The advertised name, from the next advertisement. False if it can't
    // change while running.
    virtual bool name(const char* name) = 0;
    virtual bool connected() = 0;
    // The client's address ("" if unknown or none).
    virtual std::string client() = 0;
};

// The PHY rate ESP-NOW uses for its frames, in NowTP's PhyRate order so the
// two line up one to one (its kRateNames names them): Default is the
// driver's (1 Mbps), and the Long Range rates need longRange on both ends.
enum class Rate : uint8_t {
    Default, B1M, B2M, B5_5M, B11M, G6M, G9M, G12M, G18M, G24M, G36M, G48M, G54M,
    MCS0, MCS1, MCS2, MCS3, MCS4, MCS5, MCS6, MCS7, LR250K, LR500K,
};
inline bool isLongRange(Rate r) { return r == Rate::LR250K || r == Rate::LR500K; }

// Diagnostics (docs/DESIGN.md section 5.11): what a link diagnosis and an
// optimize() find, as plain host-independent structs. Rate indexes NowTP's
// PhyRate, whose kRateNames names them.

// Frames delivered for one probing configuration, in one direction.
struct ProbeResult {
    Rate rate = Rate::Default;
    float txPowerDbm = 0;  // 0: the driver's
    uint8_t sent = 0;
    uint8_t received = 0;
    int8_t rssi = 0;  // average at the receiver, dBm; 0 if nothing arrived
    float ratio() const { return sent ? static_cast<float>(received) / sent : 0.0f; }
};

// Highest transmit power at which a node's frames are still received.
struct TxCeiling {
    float limitDbm = 0;       // highest power the node's driver accepts
    float dsssDbm = -1;       // 802.11b rates; -1 if no tested power worked
    float ofdmDbm = -1;       // 802.11g/n rates; -1 if no tested power worked
    float powerResponse = 0;  // RSSI change per dB of power setting (0: not measured)
};

// One issue found by a link diagnosis.
struct LinkIssue {
    enum class Kind : uint8_t {
        PeerUnresponsive,
        DoesNotHearUs,
        HearsUsOnlyAtLowerPower,
        TxPowerLimited,
        OfdmPowerLimited,
        PowerControlIneffective,
        RateFailsForward,
        RateFailsReverse,
        WeakSignal,
        OtherChannel,
        OtherNetworkId,
        OtherProtocolVersion,
        LongRangeOnly,
        LongRangeUnavailable,
        SmallFramesOnly,
        ChannelScanUnavailable,
        ForeignTraffic,
    };
    Kind kind = Kind::PeerUnresponsive;
    bool local = false;   // about this node rather than the peer
    float value = 0;      // power in dBm, channel, network id... depending on the kind
    Rate rate = Rate::Default;
    std::string detail;   // human-readable explanation and suggested fix
};

// What a link diagnosis found, us and the peer.
struct LinkDiagnosis {
    std::array<uint8_t, 6> peer = {};
    bool responds = false;
    float requestPowerDbm = 0;  // our power at which the peer answered
    float replyPowerDbm = 0;    // the peer's power at which its answer arrived
    TxCeiling ours, theirs;
    std::vector<ProbeResult> forward, reverse;  // rate tables, us to peer / peer to us
    int8_t forwardRssi = 0;                     // at 1 Mbps
    int8_t reverseRssi = 0;
    std::vector<LinkIssue> issues;
};

// The settings chosen for one link.
struct LinkProfile {
    std::array<uint8_t, 6> peer = {};
    Rate rateToPeer = Rate::Default;
    Rate rateFromPeer = Rate::Default;
    float txPowerDbm = 0;      // ours
    float peerTxPowerDbm = 0;  // the peer's
    float deliveryToPeer = 0;
    float deliveryFromPeer = 0;
    bool applied = false;
    bool verified = false;  // a reliable message went through with the new settings
};

struct NowTpConfig {
    std::string name;      // announced to nodes nearby (the hostname)
    uint8_t channel = 1;   // when neither the station nor the access point fixes it
    bool longRange = false;
    float txPower = 0;     // dBm, 0: the driver's (else 2–21 in 0.25 steps)
    Rate broadcastRate = Rate::Default;  // for broadcast frames
    Rate unicastRate = Rate::Default;    // for unicast frames to each node
    // Two letters ("US", "FR", "JP", "01" for world-safe), or empty for the
    // driver's own: the allowed channels and power limits.
    std::string countryCode;
    // Lower the power when a peer doesn't acknowledge (NowTP's fallback):
    // what lets a weak link work.
    bool autoPowerFallback = true;
    std::string pairingCode;
    size_t maxCalls = 8;   // calls in flight to other nodes (one per node streamed to)
    // false: no worker task; the transport's messages are handled in poll(),
    // and `queued` runs (from NowTP's task) when one arrives.
    bool runTask = true;
    std::function<void()> queued;
    // Network time (NowTP's TimeSync): "auto" (a candidate: the nodes elect
    // a reference among themselves), "this" (this node's clock is the
    // network time), or the MAC of the node to follow.
    std::string timeReference = "auto";
    uint32_t timeIntervalMs = 5000;  // between synchronization rounds once synchronized
    // A network clock's TimeSync (NetworkClock, docs/DESIGN.md section 5.25):
    // ESP-NOW becomes one of its carriers instead of running its own, and
    // the time settings above are ignored. `timeWake` runs (in NowTP's task,
    // holding its lock: it must not wait) when there is something for the
    // core's tick().
    nowtp::TimeSync* timeCore = nullptr;
    std::function<void()> timeWake;
};

struct NowTpPeer {
    std::string name;
    uint8_t mac[6] = {};
    int8_t rssi = 0;
    uint8_t channel = 0;
    bool otherChannel = false;  // not on ours: its access point holds it elsewhere, out of reach
    bool tesser = false;  // a TesserAPI node, mounted under /peers when asked
    bool authenticated = false;
};

struct NowTpStatus {
    bool started = false;
    uint8_t channel = 0;
    float txPowerDbm = 0;         // set in the driver now (0: the driver's)
    float txPowerLimitDbm = 0;    // highest power the driver accepts on this chip
    Rate broadcastRate = Rate::Default;  // what it runs for broadcasts now
    bool secured = false;
    bool timeSynced = false, timeReference = false;  // synchronized; this node acts as the reference
    std::string timeReferenceMac;                    // the node whose clock is the network time
    int64_t timeOffsetUs = 0;                        // network time minus the local clock
    uint32_t timeRoundTripUs = 0;                    // the last round's shortest
    float timeDriftPpm = 0;
    uint32_t timeRounds = 0;                         // with the current reference
    uint32_t timeAgeMs = 0;                          // since the last successful round
    uint32_t sent = 0, received = 0, failed = 0;
    float learnedTxCeilingDbm = 0;  // power found to work by the fallback or optimize() (0: none)
    bool stationConnected = false;     // connected to an AP (channel follows it)
    bool softApActive = false;         // running a soft-AP (channel follows it)
    bool wifiStartedByNowTP = false;   // NowTP initialized/started Wi-Fi and will stop it
    std::string interface = "";         // "station" or "soft-AP": the interface ESP-NOW is bound to
};

// ESP-NOW through NowTP: the NowTp service's. The API is served to the nodes
// nearby (TesserAPI's NowTpTransport), which are mounted under a parent
// object when one is given.
class NowTpRadio {
public:
    virtual ~NowTpRadio() = default;
    // Starts ESP-NOW on the running Wi-Fi, discovery and the API's transport.
    // Events: NowTpPeers, NowTpChannel, NowTpPairing.
    virtual bool begin(tesser::Api& api, tesser::Object* peers, const NowTpConfig& config, EventSink sink) = 0;
    virtual void end() = 0;
    // Calls `each` with every node nearby, without a copy of the list.
    virtual void peers(const std::function<void(const NowTpPeer&)>& each) = 0;
    virtual NowTpStatus status() = 0;
    // Changes the channel ESP-NOW uses when nothing fixes it, telling the
    // nodes nearby; false if an access point fixes it.
    virtual bool channel(uint8_t ch) = 0;
    // Tells the nodes nearby that we are about to move to `ch`, without
    // switching: call before connecting the station to an access point on
    // another channel, or starting a soft-AP there. False if the radio is
    // not started.
    virtual bool announceChannelChange(uint8_t ch) = 0;
    virtual bool longRange(bool on) = 0;
    // The radio's settings, at once while started (the status' live values
    // follow them): the transmit power in dBm (0: the driver's), and the PHY
    // rates for broadcast and unicast frames.
    virtual bool txPower(float dbm) = 0;
    virtual bool broadcastRate(Rate r) = 0;
    virtual bool unicastRate(Rate r) = 0;
    // Asynchronous: Event::NowTpPairing. Joins the installation of a node
    // whose pairing window is open, or opens ours for `timeoutMs`.
    virtual bool pair(uint32_t timeoutMs) = 0;
    virtual bool acceptPairing(uint32_t timeoutMs) = 0;
    // Whether a pairing still runs, until its NowTpPairing is posted:
    // stopping the radio or forgetting the key then would pull NowTP from
    // under it, and another can't start.
    virtual bool pairing() { return false; }
    // Whether a diagnostic runs (in the radio's own task): stopping the
    // radio then would pull it from under the diagnosis, so the service
    // waits.
    virtual bool diagnosing() { return false; }
    // Forgets the installation key, here and in storage, started or not:
    // unsecured again.
    virtual bool forgetKey() = 0;
    // TesserAPI's endpoint: null before the first begin(), then kept.
    virtual tesser::DatagramEndpoint* endpoint() = 0;
    // Diagnostics (blocking for up to a few seconds each: the radio runs
    // them in a task of its own and calls `done` from that task with the
    // result). False if the radio is off, or a diagnostic is already running.
    // A peer that never answers is a result, not a failure: its diagnosis
    // (responds false, an issue) comes with Ok.
    virtual bool diagnose(const std::array<uint8_t, 6>& mac,
                          const std::function<void(tesser::Status, const LinkDiagnosis&)>& done) = 0;
    virtual bool optimize(const std::array<uint8_t, 6>& mac,
                          const std::function<void(tesser::Status, const LinkProfile&)>& done) = 0;
    // Network time, in µs; the local clock's (esp_timer's) while stopped or
    // unsynchronized. From any task.
    virtual uint64_t networkTimeUs() = 0;
    // The local clock's value at network time `networkUs`.
    virtual int64_t localTimeUs(uint64_t networkUs) = 0;
    // Change NowTpConfig::timeReference and timeIntervalMs while started.
    virtual bool timeReference(const std::string& ref) = 0;
    virtual bool timeInterval(uint32_t ms) = 0;
    // Without a worker task (NowTpConfig::runTask false): handles what
    // arrived, and expires calls. In the device's task.
    virtual void poll() = 0;
};

// TesserAPI's API over UDP (its UdpTransport): UdpApi's. The protocol is
// TesserAPI's own tesser::UdpLink, platform-independent; this owns its
// socket and tasks.
class UdpApiTransport {
public:
    virtual ~UdpApiTransport() = default;
    // Opens the socket on `port` and starts the link, advertising as
    // `name`; the transport is created on the first call. False if it
    // couldn't.
    // `maxCalls`: calls in flight to other nodes, fixed when the transport
    // is created. Without `ownTask`, no worker task: the messages are
    // handled in poll(), and `queued` runs (from the receive task) when one
    // arrives.
    // `interfaces`: a mask of TesserAPI's UdpTransport::kEthernet, kWifi and
    // kAp, the only interfaces used (one: the socket is bound to it).
    virtual bool begin(tesser::Api& api, uint16_t port, const std::string& name, size_t maxCalls, bool ownTask,
                       std::function<void()> queued, uint8_t interfaces) = 0;
    // Without a worker task: handles what arrived, retransmits, advertises.
    // In the device's task, when `queued` ran and at least every 20 ms.
    virtual void poll() = 0;
    // Says goodbye, closes the socket and forgets the peers; begin() again
    // to restart. Safe from a request that came over UDP.
    virtual void end() = 0;
    // The link: null before the first begin().
    virtual tesser::UdpLink* link() = 0;
    // TesserAPI's side channel (UdpLink::onSide()): given to the link before
    // each begin() starts it. In the transport's receive task, quick.
    using SideFn = std::function<void(const tesser::PeerAddress& from, const tesser::PeerAddress& device,
                                      const uint8_t* data, size_t len, uint64_t rxUs)>;
    virtual void onSide(SideFn fn) = 0;
    // A VPN's interface that UDP reaches nodes through (UdpLink::setTunnel();
    // prefix 0: none), and the addresses there to look for the device's group
    // at, `atOnce` of them without wearing the VPN out (UdpLink::seek()).
    // Any time, kept across begin().
    virtual void tunnel(uint32_t ip, uint8_t prefix, uint16_t mtu, const std::vector<uint32_t>& seek,
                        size_t atOnce) {
        (void)ip;
        (void)prefix;
        (void)mtu;
        (void)seek;
        (void)atOnce;
    }
};

// A task of its own, above the device's, that runs a function at given
// times of the local µs clock (esp_timer's): NetworkClock's timed writes
// (docs/DESIGN.md section 5.26). Without one (the host), they are applied
// in the device's task, every period.
class Alarm {
public:
    virtual ~Alarm() = default;
    // Creates the task, once; `fire` runs in it. False if it couldn't.
    virtual bool begin(std::function<void()> fire) = 0;
    // `fire` runs at `localUs`, or at once if that is past; replaces the
    // time set before. From any task.
    virtual void at(uint64_t localUs) = 0;
    // The local µs clock.
    virtual uint64_t nowUs() = 0;
};

// The log's output (ESP-IDF's esp_log, which TesserAPI's warnings use too):
// Log's. Lines still go to the console; captured ones wait here for the
// device's task.
class LogOutput {
public:
    virtual ~LogOutput() = default;
    // Captures the log's lines from now on into one ring of `bytes`
    // (tesserkit::LogRing), allocated here once: lines wait there until
    // next() takes them, then stay as the recent history until newer ones
    // need the room. A line that finds the ring full of lines not taken yet
    // is counted in dropped(). False if it can't.
    virtual bool begin(size_t bytes) = 0;
    // The level the whole firmware logs at, the console included: 0 none,
    // 1 error, 2 warn, 3 info, 4 debug, 5 verbose.
    virtual uint8_t level() = 0;
    virtual void level(uint8_t level) = 0;
    // The most verbose level the build keeps (CONFIG_LOG_MAXIMUM_LEVEL):
    // above it, lines aren't compiled in.
    virtual uint8_t maxLevel() = 0;
    // The oldest captured line, without colours or its newline: "W (1234)
    // wifi: ...". False if there is none.
    virtual bool next(std::string& line) = 0;
    // The bytes kept (lines ending with newlines), and a copy of them, oldest
    // first: the newest `cap` bytes if there are more. Returns the bytes
    // copied.
    virtual size_t recentSize() = 0;
    virtual size_t recent(char* out, size_t cap) = 0;
    // Lines lost because nothing took them in time.
    virtual uint32_t dropped() = 0;
    // While muted, what the calling task logs isn't captured (the console
    // still has it): the Log service's own emission can't feed itself.
    virtual void mute(bool on) = 0;
};

// How the device last woke from deep sleep.
enum class WakeCause : uint8_t { None, Timer, Pin, Other };

// Deep sleep: Sleep's.
class Power {
public:
    virtual ~Power() = default;
    // Why this boot happened, if it was a wake from deep sleep.
    virtual WakeCause wakeCause() = 0;
    // Whether `pin` can wake the chip from deep sleep.
    virtual bool wakePin(int8_t pin) = 0;
    // Deep sleep until `us` have passed (0: no timer) or `pin` (-1: none) is
    // at the `high` level, held there by the chip's pull resistor when
    // `pull`. Returns only if the chip couldn't sleep.
    virtual void deepSleep(uint64_t us, int8_t pin, bool high, bool pull) = 0;
};

// GPIO inputs: Battery's.
class Pins {
public:
    virtual ~Pins() = default;
    // Prepares `pin` for analogMv(); false if it has no ADC that works beside
    // Wi-Fi (ADC1 on the ESP32).
    virtual bool analogBegin(int8_t pin) = 0;
    // The pin's voltage, calibrated, in millivolts.
    virtual bool analogMv(int8_t pin, uint32_t& mv) = 0;
    // Prepares `pin` as a digital input, held by the chip's pull-up or
    // pull-down resistor, or by none.
    enum class Pull : uint8_t { None, Up, Down };
    virtual bool inputBegin(int8_t pin, Pull pull) = 0;
    virtual bool input(int8_t pin) = 0;
    // Prepares `pin` as a digital output, low; false if it can't be one
    // (input-only, the flash's or PSRAM's, or reserved by another driver).
    virtual bool outputBegin(int8_t pin) = 0;
    virtual void output(int8_t pin, bool high) = 0;
};

// What a device runs on. Null members are filled with the ESP
// implementations by the services that use them.
struct Platform {
    Core* core = nullptr;
    Wifi* wifi = nullptr;
    Ethernet* ethernet = nullptr;
    IpStack* ipStack = nullptr;
    Mdns* mdns = nullptr;
    Clock* clock = nullptr;
    Ota* ota = nullptr;
    HttpClient* http = nullptr;
    Coredump* coredump = nullptr;  // stays null without a core dump partition
    Udp* udp = nullptr;
    UdpGroups* udpGroups = nullptr;
    MqttClient* mqtt = nullptr;
    Ble* ble = nullptr;
    NowTpRadio* nowtp = nullptr;
    Filesystem* fs = nullptr;
    LogOutput* log = nullptr;
    Power* power = nullptr;
    Pins* pins = nullptr;
    UdpApiTransport* udpApi = nullptr;
    Alarm* alarm = nullptr;
    Tunnel* tunnel = nullptr;
    TcpClient* tcp = nullptr;
    TailscaleNode* tailscale = nullptr;
    // NVS, where the settings are kept without a filesystem (docs/DESIGN.md
    // section 6.1): on ESP, TesserAPI's NvsStorage in the "tesserkit"
    // namespace; on the host, none unless a test gives one.
    tesser::Storage* nvs = nullptr;
    // A service's secrets: keys that are the device's identity, never in
    // the tree, its settings or a backup (docs/DESIGN.md section 6.4). On
    // ESP, an NvsStorage in the "tk-secrets" namespace, which a factory
    // reset erases; on the host, none unless a test gives one.
    tesser::Storage* secrets = nullptr;
};

// The ESP implementations (null on the host).
Core* espCore();
Wifi* espWifi();
Ethernet* espEthernet();  // null without the internal MAC or a W5500 driver
IpStack* espIpStack();
Mdns* espMdns();
Mdns* espMdnsLight();  // null on the host; the light responder, with its socket
Clock* espClock();
Ota* espOta();
HttpClient* espHttpClient();
Coredump* espCoredump();
Udp* espUdp();
UdpGroups* espUdpGroups();
MqttClient* espMqtt();     // null if the build has no MQTT client
MqttClient* espMqttTls();  // the same, verifying brokers with the certificate bundle
Ble* espBle();             // null if the build has no Bluetooth LE (NimBLE, or Arduino's BLE)
NowTpRadio* espNowTp();    // null if the build has no NowTP
Filesystem* espFilesystem();  // null if the build has no LittleFS
LogOutput* espLog();
Power* espPower();
// The chip's pins. espDigitalPins() is the same object without the ADC, so
// that its driver isn't linked; espPins() adds it.
Pins* espPins();
Pins* espDigitalPins();
UdpApiTransport* espUdpApi();
Alarm* espAlarm();
Tunnel* espTunnel();
TcpClient* espTcpClient();
TailscaleNode* espTailscale();  // null if the build has no tsesp (CONFIG_TESSERKIT_TAILSCALE)
// A tunnel queue packet's buffer: PSRAM when the chip has some, else
// internal RAM (a plain malloc would land in internal RAM under the
// psram profile's CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL). Paired: free the
// result with packetBufferFree.
void* packetBufferAlloc(size_t len);
void packetBufferFree(void* buffer);

}  // namespace tesserkit
