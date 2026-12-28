#include "tesserkit/nowtp.h"

#include "tesserkit/network_clock.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>

#include "tesserkit/limits.h"
#include "tesserkit/peers.h"
#include "tesser/datagram.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

namespace {

constexpr uint32_t kPollMs = 1000;    // the radio's status and the nodes nearby
constexpr uint32_t kSettleMs = 20000;  // at the latest: the access point is up by then

// "aa:bb:cc:dd:ee:ff", either case.
bool isMacText(const std::string& v) {
    if (v.size() != 17) return false;
    for (size_t i = 0; i < v.size(); i++) {
        char c = v[i];
        if (i % 3 == 2 ? c != ':' : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            return false;
        }
    }
    return true;
}

// "auto", "this", or a MAC ("aa:bb:cc:dd:ee:ff", either case).
Check checkTimeReference(const std::string& v) {
    if (v == "auto" || v == "this") return Check::ok();
    return isMacText(v) ? Check::ok()
                        : Check::fail(Status::InvalidValue, "auto, this, or a node's MAC (aa:bb:cc:dd:ee:ff)");
}

Check checkMac(const std::string& v) {
    return isMacText(v) ? Check::ok() : Check::fail(Status::InvalidValue, "a node's MAC (aa:bb:cc:dd:ee:ff)");
}

std::array<uint8_t, 6> parseMac(const std::string& s) {
    std::array<uint8_t, 6> m = {};
    unsigned b[6] = {};
    sscanf(s.c_str(), "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]);
    for (size_t i = 0; i < 6; i++) m[i] = static_cast<uint8_t>(b[i]);
    return m;
}

std::string macText(const uint8_t* m) {
    char b[18];
    snprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    return b;
}

// The rates' names, in Rate's order: a mirror of NowTP's kRateNames
// (radio.cpp), whose PhyRate indexes the same table. The nodes offer them
// as their options.
const char* const kRateNames[] = {
    "default (1 Mbps)", "1 Mbps", "2 Mbps", "5.5 Mbps", "11 Mbps", "6 Mbps", "9 Mbps", "12 Mbps",
    "18 Mbps", "24 Mbps", "36 Mbps", "48 Mbps", "54 Mbps", "MCS0 (6.5 Mbps)", "MCS1 (13 Mbps)",
    "MCS2 (19.5 Mbps)", "MCS3 (26 Mbps)", "MCS4 (39 Mbps)", "MCS5 (52 Mbps)", "MCS6 (58.5 Mbps)",
    "MCS7 (65 Mbps)", "LR 250 kbps", "LR 500 kbps",
};
constexpr size_t kRateCount = sizeof(kRateNames) / sizeof(kRateNames[0]);

const char* rateName(Rate r) {
    size_t i = static_cast<size_t>(r);
    return i < kRateCount ? kRateNames[i] : "unknown";
}

// The diagnosis issues, in LinkIssue::Kind's order: a mirror of NowTP's
// toString(IssueKind) (diagnostics.cpp).
const char* const kIssueNames[] = {
    "PeerUnresponsive", "DoesNotHearUs", "HearsUsOnlyAtLowerPower", "TxPowerLimited", "OfdmPowerLimited",
    "PowerControlIneffective", "RateFailsForward", "RateFailsReverse", "WeakSignal", "OtherChannel",
    "OtherNetworkId", "OtherProtocolVersion", "LongRangeOnly", "LongRangeUnavailable", "SmallFramesOnly",
    "ChannelScanUnavailable", "ForeignTraffic",
};

// dBm have a 0.25 step, and a ratio a few hundredths: four significant
// digits keep both exact enough (%.*g, as the writer formats numbers).
void writeCeiling(tesser::JsonWriter& w, const TxCeiling& c) {
    w.beginObject();
    w.key("limitDbm");
    w.number(c.limitDbm, 4);
    w.key("dsssDbm");
    w.number(c.dsssDbm, 4);
    w.key("ofdmDbm");
    w.number(c.ofdmDbm, 4);
    w.key("powerResponse");
    w.number(c.powerResponse, 4);
    w.endObject();
}

void writeProbes(tesser::JsonWriter& w, const std::vector<ProbeResult>& list) {
    w.beginArray();
    for (const ProbeResult& r : list) {
        w.beginObject();
        w.key("rate");
        w.string(rateName(r.rate));
        w.key("txPowerDbm");
        w.number(r.txPowerDbm, 4);
        w.key("sent");
        w.uinteger(r.sent);
        w.key("received");
        w.uinteger(r.received);
        w.key("rssi");
        w.integer(r.rssi);
        w.key("delivery");
        w.number(r.ratio(), 4);
        w.endObject();
    }
    w.endArray();
}

void writeIssues(tesser::JsonWriter& w, const std::vector<LinkIssue>& issues) {
    w.beginArray();
    for (const LinkIssue& i : issues) {
        w.beginObject();
        w.key("kind");
        size_t k = static_cast<size_t>(i.kind);
        w.string(k < sizeof(kIssueNames) / sizeof(kIssueNames[0]) ? kIssueNames[k] : "Unknown");
        w.key("local");
        w.boolean(i.local);
        w.key("value");
        w.number(i.value, 4);
        w.key("rate");
        w.string(rateName(i.rate));
        w.key("detail");
        w.string(i.detail);
        w.endObject();
    }
    w.endArray();
}

void writeDiagnosis(tesser::JsonWriter& w, const LinkDiagnosis& d) {
    w.beginObject();
    w.key("peer");
    w.string(macText(d.peer.data()));
    w.key("responds");
    w.boolean(d.responds);
    w.key("requestPowerDbm");
    w.number(d.requestPowerDbm, 4);
    w.key("replyPowerDbm");
    w.number(d.replyPowerDbm, 4);
    w.key("ours");
    writeCeiling(w, d.ours);
    w.key("theirs");
    writeCeiling(w, d.theirs);
    w.key("forward");
    writeProbes(w, d.forward);
    w.key("reverse");
    writeProbes(w, d.reverse);
    w.key("forwardRssi");
    w.integer(d.forwardRssi);
    w.key("reverseRssi");
    w.integer(d.reverseRssi);
    w.key("issues");
    writeIssues(w, d.issues);
    w.endObject();
}

// What to tell a client when a diagnosis fails.
const char* diagFailure(Status s) {
    switch (s) {
        case Status::Timeout: return "no answer from the node";
        case Status::Busy: return "the node is busy with another diagnosis: try again";
        case Status::NotAllowed: return "NowTP stopped";
        default: return "the diagnosis failed";
    }
}

void writeProfile(tesser::JsonWriter& w, const LinkProfile& p) {
    w.beginObject();
    w.key("peer");
    w.string(macText(p.peer.data()));
    w.key("rateToPeer");
    w.string(rateName(p.rateToPeer));
    w.key("rateFromPeer");
    w.string(rateName(p.rateFromPeer));
    w.key("txPowerDbm");
    w.number(p.txPowerDbm, 4);
    w.key("peerTxPowerDbm");
    w.number(p.peerTxPowerDbm, 4);
    w.key("deliveryToPeer");
    w.number(p.deliveryToPeer, 4);
    w.key("deliveryFromPeer");
    w.number(p.deliveryFromPeer, 4);
    w.key("applied");
    w.boolean(p.applied);
    w.key("verified");
    w.boolean(p.verified);
    w.endObject();
}

}  // namespace

NowTp& NowTp::enable(bool on) {
    enabled_ = on;
    return *this;
}

NowTp& NowTp::ownTask(bool own) {
    ownTask_ = own;
    return *this;
}

NowTp& NowTp::maxCalls(size_t n) {
    maxCalls_ = n;
    return *this;
}

NowTp& NowTp::mountPeers(bool on) {
    mountPeers_ = on;
    return *this;
}

NowTp& NowTp::channel(uint8_t ch) {
    channel_ = ch;
    return *this;
}

NowTp& NowTp::channelLock(Lock lock) {
    lock_ = lock;
    return *this;
}

ChannelLock NowTp::channelLock() const {
    ChannelLock l;
    if (!enabled_ || lock_ == Lock::Off) return l;
    l.channel = channel_;
    l.strict = lock_ == Lock::Strict;
    return l;
}

NowTp& NowTp::longRange(bool on) {
    longRange_ = on;
    return *this;
}

NowTp& NowTp::txPower(float dBm) {
    txPower_ = dBm;
    return *this;
}

NowTp& NowTp::broadcastRate(Rate r) {
    broadcastRate_ = r;
    return *this;
}

NowTp& NowTp::unicastRate(Rate r) {
    unicastRate_ = r;
    return *this;
}

NowTp& NowTp::countryCode(const char* code) {
    countryCode_ = code ? code : "";
    return *this;
}

NowTp& NowTp::autoPowerFallback(bool on) {
    autoPowerFallback_ = on;
    return *this;
}

NowTp& NowTp::timeReference(const char* ref) {
    timeReference_ = ref ? ref : "auto";
    return *this;
}

NowTp& NowTp::timeInterval(uint32_t seconds) {
    timeInterval_ = seconds;
    return *this;
}

uint64_t NowTp::networkTimeUs() const {
    if (NetworkClock* clock = dev_.networkClock()) return clock->networkTimeUs();
    if (radio_) return radio_->networkTimeUs();
    return dev_.core().uptimeMs() * 1000;
}

bool NowTp::timeSynced() const {
    if (NetworkClock* clock = dev_.networkClock()) return clock->timeSynced();
    return status_.timeSynced;
}

int64_t NowTp::localTimeUs(uint64_t networkUs) const {
    if (NetworkClock* clock = dev_.networkClock()) return clock->localTimeUs(networkUs);
    if (radio_) return radio_->localTimeUs(networkUs);
    return static_cast<int64_t>(networkUs);
}

NowTp& NowTp::pairingCode(const char* code) {
    pairingCode_ = code ? code : "";
    return *this;
}

void NowTp::describeTime(tesser::Object& o) {
    auto& t = o.object("time")
        .annotate(TESSER_META(
            label("Network time")
            .doc(
                 "A clock shared by the nodes nearby, the reference node's: actions started at the same instant on each")));
    timeNode_ = &t;
    timeReferenceNode_ = &t.value("reference", timeReference_)
                              .validate(checkTimeReference)
                              .persist()
                              .annotate(TESSER_META(
                                  label("Reference")
                                  .doc("auto: the nodes elect one among themselves; this: this node's clock; or the "
                                       "MAC of the node to follow")
                                  // "this" applied to all would make every node the reference.
                                  .ui("perNode")));
    timeIntervalNode_ = &t.value("interval", timeInterval_)
                             .annotate(TESSER_META(
                                 range(1, 600)
                                 .unit("s")
                                 .label("Interval")
                                 .doc("Between synchronization rounds, once synchronized")
                                 .ui("advanced")))
                             .persist();
    t.value("synced", [this] { return status_.timeSynced; }).annotate(TESSER_META(label("Synchronized")));
    t.value("isReference", [this] { return status_.timeReference; })
        .annotate(TESSER_META(label("This node is the reference")));
    t.value("source", [this] { return status_.timeReferenceMac; })
        .annotate(TESSER_META(label("Reference node").doc("The MAC of the node whose clock is the network time")));
    t.value("offset", [this] { return status_.timeOffsetUs; })
        .annotate(TESSER_META(unit("µs").label("Offset").doc("Network time minus this node's clock").ui("advanced")));
    t.value("roundTrip", [this] { return status_.timeRoundTripUs; })
        .annotate(TESSER_META(
            unit("µs")
            .label("Round trip")
            .doc("The shortest of the last round's exchanges with the reference")
            .ui("advanced")));
    t.value("drift", [this] { return status_.timeDriftPpm; })
        .annotate(TESSER_META(
            unit("ppm")
            .label("Drift")
            .doc("How fast the offset grows: the two crystals' difference")
            .ui("advanced")));
    t.value("rounds", [this] { return status_.timeRounds; })
        .annotate(TESSER_META(
            label("Rounds")
            .doc("Synchronization rounds with the current reference")
            .ui("advanced")));
    t.value("age", [this] { return status_.timeAgeMs; })
        .annotate(TESSER_META(unit("ms").label("Last round").doc("Since the last successful round").ui("advanced")));
}

void NowTp::describe(tesser::Object& o) {
    o.annotate(TESSER_META(
        label("NowTP")
        .ui("group", "Nodes")
        .ui("summary", "enabled")
        .ui("icon", "target")
        .doc("Nodes nearby over ESP-NOW, with no network in common: their pages here, this device on theirs")))
        .writeAccess(Access::Admin);
    enabledNode_ = &o.value("enabled", enabled_)
                        .validate([this](bool on) {
                            // Stopped under a pairing task, NowTP would be
                            // pulled from under it.
                            return on || !pairingRuns() ? Check::ok()
                                                 : Check::fail(Status::Busy, "a pairing is in progress (up to 60 s)");
                        })
                        .persist();
    restartSettings_.clear();
    restartSettings_.add(&o.value("mountPeers", mountPeers_)
                                    .persist()
                                    .annotate(TESSER_META(
                                        label("Show nodes nearby")
                                        .doc("Mounts the TesserAPI nodes found nearby under /peers, each with its page"))));
    channelNode_ = &o.value("channel", channel_)
                        .annotate(TESSER_META(
                            range(1, 13)
                            .doc("When neither a Wi-Fi network nor the access point fixes it; nodes nearby follow")
                            .ui("advanced")))
                        .persist();
    static const char* const kChannelLock[] = {"off", "prefer", "strict"};
    o.value("channelLock", lock_, kChannelLock)
        .persist()
        .annotate(TESSER_META(
            label("Keep to the channel")
            .doc("The Wi-Fi station joins access points on this channel: prefer, when one is heard there (else any); "
                 "strict, only there (none heard: the station stays away and keeps looking). The access point "
                 "starts on it too. For a group whose network has access points on several channels")
            .ui("labels", "No: follow the network,Prefer,Only this channel")
            .ui("advanced")));
    longRangeNode_ = &o.value("longRange", [this] { return longRange_; },
                             [this](bool on) -> Check {
                                 // Off with a Long Range rate set would persist a state
                                 // NowTP refuses at boot.
                                 if (!on && (isLongRange(broadcastRate_) || isLongRange(unicastRate_))) {
                                     return Check::fail(Status::InvalidValue, "change the rates away from Long Range first");
                                 }
                                 longRange_ = on;
                                 return Check::ok();
                             })
                          .persist()
                          .annotate(TESSER_META(
                              label("Long range")
                              .doc("Espressif's Long Range mode, besides 802.11b/g/n: farther, slower")
                              .ui("advanced")));
    txPowerNode_ = &o.value("txPower", [this] { return txPower_; },
                            [this](float dbm) -> Check {
                                // The driver's units are 0.25 dBm (NowTP's quarterDbm): a value it
                                // would round is not the one that gets set.
                                if (dbm > 0 && (dbm < 2 || dbm * 4 != static_cast<float>(static_cast<int>(dbm * 4)))) {
                                    return Check::fail(Status::InvalidValue, "the driver's (0), or 2–21 dBm in 0.25 steps");
                                }
                                txPower_ = dbm;
                                return Check::ok();
                            })
                     .annotate(TESSER_META(
                         range(0, 21)
                         .step(0.25)
                         .unit("dBm")
                         .label("Transmit power")
                         .doc("How hard the radio sends; lower reaches less far")
                         .ui("advanced")))
                     .persist();
    broadcastRateNode_ = &o.value("broadcastRate", [this] { return broadcastRate_; },
                                 [this](Rate r) -> Check {
                                     if (isLongRange(r) && !longRange_) {
                                         return Check::fail(Status::InvalidValue, "Long Range rates need long range on");
                                     }
                                     broadcastRate_ = r;
                                     return Check::ok();
                                 },
                                 kRateNames)
                            .persist()
                            .annotate(TESSER_META(
                                label("Broadcast rate")
                                .doc("The PHY rate of frames sent to all the nodes nearby; Default: the driver's (1 Mbps)")
                                .ui("advanced")));
    unicastRateNode_ = &o.value("unicastRate", [this] { return unicastRate_; },
                                [this](Rate r) -> Check {
                                    if (isLongRange(r) && !longRange_) {
                                        return Check::fail(Status::InvalidValue, "Long Range rates need long range on");
                                    }
                                    unicastRate_ = r;
                                    return Check::ok();
                                },
                                kRateNames)
                           .persist()
                           .annotate(TESSER_META(
                               label("Unicast rate")
                               .doc("The PHY rate of frames sent to each node individually; Default: the driver's (1 Mbps)")
                               .ui("advanced")));
    countryCodeNode_ = &o.value("countryCode", countryCode_)
                            .validate([](const std::string& v) {
                                if (v.empty()) return Check::ok();
                                if (v.size() != 2) return Check::fail(Status::InvalidValue, "two letters, or empty");
                                for (char c : v) {
                                    if (!(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9')) {
                                        return Check::fail(Status::InvalidValue, "two letters, or empty");
                                    }
                                }
                                return Check::ok();
                            })
                            .persist()
                            .annotate(TESSER_META(
                                label("Country code")
                                .doc("The two-letter code ('US', 'FR', 'JP', '01' for world-safe) selecting the allowed channels and power limits; empty: the driver's own")
                                .ui("advanced")));
    restartSettings_.add(countryCodeNode_);
    autoPowerFallbackNode_ = &o.value("autoPowerFallback", autoPowerFallback_)
                                  .persist()
                                  .annotate(TESSER_META(
                                      label("Automatic power fallback")
                                      .doc("Lower the transmit power when a peer doesn't acknowledge, so a weak link works")
                                      .ui("advanced")));
    restartSettings_.add(autoPowerFallbackNode_);
    restartSettings_.add(&o.value("pairingCode", pairingCode_)
                                    .validate(limits::atMost<limits::kSecret>)
                                    .secret()
                                    .persist()
                                    .annotate(TESSER_META(
                                        label("Pairing code")
                                        .doc("Both sides of a pairing must know it, so a node can't join the wrong "
                                             "installation")
                                        .ui("advanced"))));
    restartNode_ = &o.value("restartNeeded", [this] { return restart_; }).annotate(TESSER_META(ui("hidden")));
    o.value("restartWarning", "Some changes apply after a restart.")
        .annotate(TESSER_META(
            label("Restart needed")
            .ui("style", "warning")
            .ui("visibleWhen", "restartNeeded=true")));

    auto& sec = o.object("pairing")
        .annotate(TESSER_META(
            label("Pairing")
            .doc(
                 "Nodes holding the installation key trust each other (Admin); messages without it are dropped")));
    sec.value("secured", [this] { return status_.secured; }).annotate(TESSER_META(label("Paired")));
    pairingNode_ = &sec.value("state", static_cast<const std::string&>(pairing_))
        .annotate(TESSER_META(label("Pairing")));
    sec.action("pair", [this] { return pairing(false); })
        .annotate(TESSER_META(
            label("Join")
            .doc("Takes the installation key from a node whose pairing window is open (60 s)")));
    sec.action("accept", [this] { return pairing(true); })
        .annotate(TESSER_META(label("Let a node join").doc("Opens this node's pairing window for 60 s")));
    sec.action("forget", [this]() -> Check {
           if (!radio_ || !started_) return Check::fail(Status::NotAllowed, "NowTP is off");
           if (pairingRuns()) return Check::fail(Status::Busy, "a pairing is in progress (up to 60 s)");
           if (!radio_->forgetKey()) return Check::fail(Status::Internal, "the key couldn't be removed");
           setPairing("");
           refresh();
           return Check::ok();
       })
        .annotate(TESSER_META(
            label("Forget the key")
            .ui("style", "danger")
            .ui("confirm", "Leave the installation? Its nodes won't trust this one any more.")
            .ui("advanced")));

    auto& dg = o.object("diagnostics")
        .annotate(TESSER_META(
            label("Diagnostics")
            .doc(
                 "Measures the link to a node nearby, and tunes it (Admin; the radio is busy for a few seconds)")));
    dg.action("diagnose", [this](const std::string& mac, tesser::Call& call) { diagnoseLink(mac, call, false); })
        .annotate(TESSER_META(
            label("Diagnose a link")
            .doc("Probes every rate and power toward a paired node, and reports delivery, signal and issues")
            .ui("advanced")));
    dg.action("optimize", [this](const std::string& mac, tesser::Call& call) { diagnoseLink(mac, call, true); })
        .annotate(TESSER_META(
            label("Tune a link")
            .doc("Diagnoses the link, then applies the fastest reliable rate and the lowest working power to both ends")
            .ui("advanced")));

    nodesNode_ = &o.list("nodes", nodes_,
                         [](tesser::Object& e, Node& n) {
                             e.value("name", static_cast<const std::string&>(n.name));
                             e.value("mac", [&n] { return macText(n.mac); }).annotate(TESSER_META(label("MAC")));
                             e.value("rssi", static_cast<const int32_t&>(n.rssi))
                                 .annotate(TESSER_META(unit("dBm").label("Signal")));
                             e.value("channel", static_cast<const uint8_t&>(n.channel));
                             // Its access point holds it on another channel:
                             // seen, but no message reaches it.
                             e.value("otherChannel", static_cast<const bool&>(n.otherChannel))
                                 .annotate(TESSER_META(
                                     label("On another channel")
                                     .ui("style", "warning")
                                     .ui("visibleWhen", "otherChannel=true")));
                             e.value("tesser", static_cast<const bool&>(n.tesser))
                                 .annotate(TESSER_META(label("TesserAPI")));
                             e.value("authenticated", static_cast<const bool&>(n.authenticated))
                                 .annotate(TESSER_META(label("Paired")));
                         })
                      .key("mac")
                      .maxSize(kMaxNodes)
                      .readOnly()
                      .annotate(TESSER_META(label("Nodes nearby")));

    // With a NetworkClock, network time is its (/sys/clock): NowTP serves
    // its core instead of running its own.
    if (!dev_.networkClock()) describeTime(o);

    auto& s = o.object("status").annotate(TESSER_META(label("Status")));
    statusNode_ = &s;
    s.value("started", [this] { return status_.started; }).annotate(TESSER_META(label("Running")));
    s.value("channel", [this] { return status_.channel; });
    // The radio's settings as they run: the driver's power (0: its own), the
    // highest it accepts, and the broadcast rate.
    s.value("txPower", [this] { return status_.txPowerDbm; })
        .annotate(TESSER_META(unit("dBm").label("Transmit power")));
    s.value("txPowerLimit", [this] { return status_.txPowerLimitDbm; })
        .annotate(TESSER_META(unit("dBm").label("Maximum transmit power").ui("advanced")));
    s.value("broadcastRate", [this] { return status_.broadcastRate; }, kRateNames)
        .annotate(TESSER_META(label("Broadcast rate").ui("advanced")));
    // The radio as it runs: what the link supports, and the Wi-Fi state
    // ESP-NOW is bound to.
    s.value("learnedTxCeilingDbm", [this] { return status_.learnedTxCeilingDbm; })
        .annotate(TESSER_META(
            unit("dBm")
            .label("Power found to work")
            .doc("The power found to work by the fallback or optimize() (0: none)")
            .ui("advanced")));
    s.value("interface", [this] { return status_.interface; })
        .annotate(TESSER_META(
            label("Interface")
            .doc("The Wi-Fi interface ESP-NOW is bound to: the station's while it runs, else the access point's")
            .ui("advanced")));
    s.value("stationConnected", [this] { return status_.stationConnected; })
        .annotate(TESSER_META(label("Connected to an access point").ui("advanced")));
    s.value("softApActive", [this] { return status_.softApActive; })
        .annotate(TESSER_META(label("Running a soft-AP").ui("advanced")));
    s.value("wifiStartedByNowTP", [this] { return status_.wifiStartedByNowTP; })
        .annotate(TESSER_META(
            label("Wi-Fi started by NowTP")
            .doc("NowTP initialized and started Wi-Fi and will stop it")
            .ui("advanced")));
    s.value("sent", [this] { return status_.sent; }).annotate(TESSER_META(label("Messages sent").ui("advanced")));
    s.value("received", [this] { return status_.received; })
        .annotate(TESSER_META(label("Messages received").ui("advanced")));
    s.value("failed", [this] { return status_.failed; })
        .annotate(TESSER_META(label("Messages failed").ui("advanced")));
    // The link's endpoint call table (TesserAPI's DatagramEndpoint): the calls
    // in flight, the ones refused because the table was full (maxCalls), and the
    // most in flight at once. The refusals are silent, so these are the only view
    // a running board has of the relay table's fullness. Read when asked: they
    // move with the traffic, and are not part of the refresh()'s change check.
    s.value("calls", [this] {
            tesser::DatagramEndpoint* ep = radio_ ? radio_->endpoint() : nullptr;
            return ep ? static_cast<uint32_t>(ep->pendingCalls()) : 0u;
        })
        .annotate(TESSER_META(
            label("Calls in flight")
            .doc("The endpoint's calls in flight to the nodes nearby")
            .ui("advanced")));
    s.value("callsFull", [this] {
            tesser::DatagramEndpoint* ep = radio_ ? radio_->endpoint() : nullptr;
            return ep ? ep->stats().callsFull : 0u;
        })
        .annotate(TESSER_META(
            label("Calls refused")
            .doc("Calls refused because the call table was full (maxCalls)")
            .ui("advanced")));
    s.value("callsPeak", [this] {
            tesser::DatagramEndpoint* ep = radio_ ? radio_->endpoint() : nullptr;
            return ep ? ep->stats().callsPeak : 0u;
        })
        .annotate(TESSER_META(
            label("Peak calls in flight")
            .doc("The most calls the endpoint has had in flight at once")
            .ui("advanced")));
#if defined(ESP_PLATFORM)
    // TesserAPI's HTTP server relay fallback counter: a file op below a remote
    // node whose dispatch found both tesser_remote workers busy runs on a
    // tesser_relay task instead of a worker (relayAsync), and that path logs
    // nothing, so -- like the call stats above -- this is the only view a
    // running board has of how often it happened. The counter lives on the
    // HttpServer, which only exists on ESP (Device::http() below).
    s.value("relayFallbacks", [this] { return dev_.http().relayFallbacks(); })
        .annotate(TESSER_META(
            label("Relay fallbacks")
            .doc("File ops below a remote node that ran on a tesser_relay task because both tesser_remote workers were busy")
            .ui("advanced")));
#endif
}

void NowTp::start() {
    Platform& p = dev_.platform();
    if (!p.nowtp) p.nowtp = espNowTp();
    radio_ = p.nowtp;
    if (!radio_) tesser::logError("tesserkit: NowTp has no NowTP in this build");
    if (radio_ && !ownTask_) {
        NowTpRadio* radio = radio_;
        dev_.poller([radio] { radio->poll(); });
    }
    enabledGen_ = enabledNode_->generation();
    channelGen_ = channelNode_->generation();
    longRangeGen_ = longRangeNode_->generation();
    txPowerGen_ = txPowerNode_->generation();
    broadcastRateGen_ = broadcastRateNode_->generation();
    unicastRateGen_ = unicastRateNode_->generation();
    if (timeReferenceNode_) {
        timeReferenceGen_ = timeReferenceNode_->generation();
        timeIntervalGen_ = timeIntervalNode_->generation();
    }
    restartSettings_.seen();
    // Nodes found are mounted at the root, beside the application's tree,
    // where TesserUI's menu shows them (TesserUI's DESIGN.md section 6.3).
    if (mountPeers_) peersObject_ = &dev_.api().object("peers")
                                         .annotate(TESSER_META(label("Nodes nearby").ui("icon", "target")));
    // The radio starts in tick(), once the network has settled.
    startMs_ = static_cast<uint32_t>(dev_.core().uptimeMs());
}

bool NowTp::settled(uint32_t nowMs) const {
    // While the station scans and joins, ESP-NOW can't hold a channel (the
    // driver warns on every frame); joined, or on its own access point, the
    // channel is fixed and nodes nearby can follow it. Ethernet alone (a
    // link-local address without DHCP) makes the device Online while the
    // station still joins, so Online isn't enough: networkSettled() says the
    // channel is fixed. A network that never answers keeps the device
    // connecting: the fallback access point is up by kSettleMs.
    State s = dev_.state();
    bool online = s != State::Booting && s != State::Connecting && dev_.networkSettled();
    return online || nowMs - startMs_ >= kSettleMs;
}

void NowTp::begin() {
    if (!radio_ || started_) return;
    NowTpConfig c;
    c.name = dev_.hostname();
    c.channel = channel_;
    c.longRange = longRange_;
    c.txPower = txPower_;
    c.broadcastRate = broadcastRate_;
    c.unicastRate = unicastRate_;
    c.countryCode = countryCode_;
    c.autoPowerFallback = autoPowerFallback_;
    c.pairingCode = pairingCode_;
    c.maxCalls = maxCalls_;
    c.runTask = ownTask_;
    c.timeReference = timeReference_;
    c.timeIntervalMs = timeInterval_ * 1000;
    if (!ownTask_) c.queued = [&dev = dev_] { dev.wake(); };
    if (NetworkClock* clock = dev_.networkClock()) {
        c.timeCore = clock->core();
        c.timeWake = [&dev = dev_] { dev.wake(); };
    }
    Device& dev = dev_;
    bool had = radio_->endpoint() != nullptr;
    started_ = radio_->begin(dev.api(), peersObject_, c, [&dev](Event e) { dev.post(std::move(e)); });
    if (!started_) tesser::logError("tesserkit: NowTP didn't start");
    if (!had && radio_->endpoint()) Peers::watch(dev, *radio_->endpoint());
    refresh();
}

void NowTp::refresh() {
    if (!radio_) return;
    NowTpStatus st = started_ ? radio_->status() : NowTpStatus();
    bool changed = st.started != status_.started || st.channel != status_.channel || st.secured != status_.secured ||
                   st.txPowerDbm != status_.txPowerDbm || st.txPowerLimitDbm != status_.txPowerLimitDbm ||
                   st.broadcastRate != status_.broadcastRate || st.sent != status_.sent ||
                   st.received != status_.received || st.failed != status_.failed ||
                   st.learnedTxCeilingDbm != status_.learnedTxCeilingDbm || st.stationConnected != status_.stationConnected ||
                   st.softApActive != status_.softApActive || st.wifiStartedByNowTP != status_.wifiStartedByNowTP ||
                   st.interface != status_.interface;
    // The offset, drift and age move all the time: read when asked, announced
    // with a round.
    bool timeChanged = st.timeSynced != status_.timeSynced || st.timeReference != status_.timeReference ||
                       st.timeReferenceMac != status_.timeReferenceMac || st.timeRounds != status_.timeRounds;
    status_ = std::move(st);
    if (changed) statusNode_->changed();
    if (timeChanged && timeNode_) timeNode_->changed();
    // The list in place: no copy of it each second, and the signal, which
    // moves most seconds, notifies only past kRssiStepDb.
    for (Node& n : nodes_) n.seen = false;
    bool listChanged = false;
    if (started_) {
        radio_->peers([this, &listChanged](const NowTpPeer& p) {
            Node* n = nullptr;
            for (Node& m : nodes_) {
                if (memcmp(m.mac, p.mac, sizeof(m.mac)) == 0) n = &m;
            }
            if (!n) {
                if (nodes_.size() >= kMaxNodes) return;
                nodes_.emplace_back();
                n = &nodes_.back();
                memcpy(n->mac, p.mac, sizeof(n->mac));
                n->rssiShown = p.rssi;
                listChanged = true;
            }
            n->seen = true;
            if (n->name != p.name || n->channel != p.channel || n->otherChannel != p.otherChannel ||
                n->tesser != p.tesser || n->authenticated != p.authenticated) {
                n->name = p.name;
                n->channel = p.channel;
                n->otherChannel = p.otherChannel;
                n->tesser = p.tesser;
                n->authenticated = p.authenticated;
                listChanged = true;
            }
            n->rssi = p.rssi;
            int32_t moved = n->rssi - n->rssiShown;
            if (moved >= kRssiStepDb || -moved >= kRssiStepDb) listChanged = true;
        });
    }
    size_t before = nodes_.size();
    nodes_.erase(std::remove_if(nodes_.begin(), nodes_.end(), [](const Node& n) { return !n.seen; }), nodes_.end());
    if (nodes_.size() != before) listChanged = true;
    if (listChanged) {
        for (Node& n : nodes_) n.rssiShown = n.rssi;
        nodesNode_->changed();
    }
}

bool NowTp::pairingRuns() const {
    // The radio's word, not a flag its NowTpPairing clears: that event can
    // be lost in a full queue, and the flag would stay set.
    return started_ && radio_ && radio_->pairing();
}

void NowTp::setPairing(const std::string& s) {
    if (s == pairing_) return;
    pairing_ = s;
    pairingNode_->changed();
}

Check NowTp::pairing(bool accept) {
    if (!radio_ || !started_) return Check::fail(Status::NotAllowed, "NowTP is off");
    if (pairingRuns()) return Check::fail(Status::Busy, "a pairing is in progress");
    if (radio_->diagnosing()) return Check::fail(Status::Busy, "a diagnosis is running");
    if (!(accept ? radio_->acceptPairing(kPairingMs) : radio_->pair(kPairingMs))) {
        return Check::fail(Status::Internal, "the pairing couldn't start");
    }
    setPairing(accept ? "Waiting for a node to join" : "Looking for a node with an open pairing window");
    return Check::ok();
}

void NowTp::applyTimeReference() {
    if (!started_ || !timeReferenceNode_) return;
    if (!radio_->timeReference(timeReference_)) tesser::logError("tesserkit: NowTP refused the time reference");
    refresh();
}

void NowTp::tick(uint32_t nowMs) {
    if (enabled_ && !started_ && !begun_ && settled(nowMs)) {
        begun_ = true;  // once: a radio that won't start isn't retried every period
        begin();
    }
    uint32_t gen = enabledNode_->generation();
    // A diagnosis runs in the radio's own task: ending the radio now would
    // pull it from under the diagnosis. Tried again next tick.
    if (gen != enabledGen_ && !(!enabled_ && started_ && radio_->diagnosing())) {
        enabledGen_ = gen;
        if (enabled_ && !started_) {
            begin();
        } else if (!enabled_ && started_) {
            radio_->end();
            started_ = false;
            setPairing("");
            refresh();
        }
    }
    gen = channelNode_->generation();
    if (gen != channelGen_) {
        channelGen_ = gen;
        if (started_) radio_->channel(channel_);
    }
    gen = longRangeNode_->generation();
    if (gen != longRangeGen_) {
        longRangeGen_ = gen;
        if (started_) radio_->longRange(longRange_);
    }
    // The power and the rates run live: NowTP applies them to the driver.
    gen = txPowerNode_->generation();
    if (gen != txPowerGen_) {
        txPowerGen_ = gen;
        if (started_) radio_->txPower(txPower_);
    }
    gen = broadcastRateNode_->generation();
    if (gen != broadcastRateGen_) {
        broadcastRateGen_ = gen;
        if (started_) radio_->broadcastRate(broadcastRate_);
    }
    gen = unicastRateNode_->generation();
    if (gen != unicastRateGen_) {
        unicastRateGen_ = gen;
        if (started_) radio_->unicastRate(unicastRate_);
    }
    if (timeReferenceNode_) {
        gen = timeReferenceNode_->generation();
        if (gen != timeReferenceGen_) {
            timeReferenceGen_ = gen;
            applyTimeReference();
        }
    }
    if (timeIntervalNode_) {
        gen = timeIntervalNode_->generation();
        if (gen != timeIntervalGen_) {
            timeIntervalGen_ = gen;
            if (started_) radio_->timeInterval(timeInterval_ * 1000);
        }
    }
    if (restartSettings_.changed()) {
        if (!restart_) {
            restart_ = true;
            restartNode_->changed();
        }
    }
    if (nowMs - polledAtMs_ >= kPollMs) {
        polledAtMs_ = nowMs;
        refresh();
    }
}

void NowTp::event(const Event& e) {
    switch (e.type) {
        case Event::Type::NowTpPeers:
        case Event::Type::NowTpChannel:
            refresh();
            return;
        case Event::Type::NowTpPairing:
            setPairing(e.value == 0 ? "Paired with " + e.text : "Not paired: " + e.text);
            refresh();
            return;
        default:
            return;
    }
}

// A link diagnosis or an optimization (docs/DESIGN.md section 5.11): the
// radio runs it in a task of its own, for up to a few seconds, and calls
// back with the result, which the client gets in its reply.
void NowTp::diagnoseLink(const std::string& mac, tesser::Call& call, bool tune) {
    if (!radio_ || !started_) return call.fail(Status::NotAllowed, "NowTP is off");
    if (pairingRuns()) return call.fail(Status::Busy, "a pairing is in progress");
    Check c = checkMac(mac);
    if (!c.isOk()) return call.fail(c.status, c.message);
    tesser::Pending p = call.defer();
    if (!p) return;  // refused (too many pending, or a transport that can't wait): the call says why
    std::array<uint8_t, 6> peer = parseMac(mac);
    bool ok;
    if (tune) {
        ok = radio_->optimize(peer, [p](Status s, const LinkProfile& profile) mutable {
            if (s != Status::Ok) return p.fail(s, diagFailure(s));
            p.replyWith([&profile](tesser::JsonWriter& w) { writeProfile(w, profile); });
        });
    } else {
        ok = radio_->diagnose(peer, [p](Status s, const LinkDiagnosis& d) mutable {
            if (s != Status::Ok) return p.fail(s, diagFailure(s));
            p.replyWith([&d](tesser::JsonWriter& w) { writeDiagnosis(w, d); });
        });
    }
    if (!ok) p.fail(Status::Busy, "the diagnosis couldn't start: NowTP is off, or another runs");
}

// The key lives in NowTP's own storage, which the device's erase doesn't reach.
void NowTp::factoryReset() {
    if (radio_) radio_->forgetKey();
}

}  // namespace tesserkit
