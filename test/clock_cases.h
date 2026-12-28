// NetworkClock (docs/DESIGN.md sections 5.25 and 5.26): network time over
// UDP from another node's TimeSync, and timed writes applied at their time.
#pragma once

#include <memory>
#include <vector>

#include "alloc_cap.h"
#include "nowtp/timesync.h"
#include "rig.h"
#include "tesserkit/network_clock.h"
#include "udp_cases.h"

namespace clock_cases {

using rig::Op;
using rig::Status;
using tesser::PeerAddress;

const uint8_t kPeerMac[6] = {0x10, 0x52, 0x1c, 0x75, 0xf3, 0x7c};

// The other node of udp_cases, with a TimeSync of its own over its UDP link:
// its clock `skewUs` ahead of the device's.
struct PeerClock : nowtp::TimeCarrier {
    tesser::UdpLink& link;
    uint64_t skewUs;
    const uint64_t& nowMs;
    std::unique_ptr<nowtp::TimeSync> core;
    struct In {
        nowtp::Mac from;
        std::vector<uint8_t> data;
        uint64_t rxUs;
    };
    std::vector<In> inbox;
    std::vector<std::pair<uint32_t, uint64_t>> sent;
    uint32_t tokens = 0;

    PeerClock(tesser::UdpLink& l, uint64_t skew, const uint64_t& now, nowtp::TimeRole role)
        : link(l), skewUs(skew), nowMs(now) {
        link.setMicros([this] { return local(); });
        link.onSide([this](const PeerAddress&, const PeerAddress& device, const uint8_t* d, size_t n, uint64_t rx) {
            if (device.length == 6) inbox.push_back(In{nowtp::Mac::from(device.bytes), {d, d + n}, rx});
        });
        nowtp::TimeSyncConfig c;
        c.role = role;
        core.reset(new nowtp::TimeSync([this] { return local(); }, c, nowtp::Mac::from(kPeerMac),
                                       [this] { return static_cast<uint32_t>(nowMs); }));
        core->addCarrier(*this);
        core->start(static_cast<uint32_t>(nowMs));
    }
    uint64_t local() const { return nowMs * 1000 + skewUs; }
    void tick() { core->tick(static_cast<uint32_t>(nowMs)); }

    const char* name() const override { return "udp"; }
    nowtp::Status send(const nowtp::Mac& device, const uint8_t* data, size_t len, uint32_t* token) override {
        PeerAddress to;
        if (!device.isBroadcast() && !link.addressOf(PeerAddress::fromBytes(device.bytes, 6), to)) {
            return nowtp::Status::LinkError;
        }
        uint64_t us = 0;
        if (!link.sendSide(to, data, len, &us)) return nowtp::Status::LinkError;
        *token = ++tokens;
        sent.push_back({tokens, us});
        return nowtp::Status::Ok;
    }
    bool reaches(const nowtp::Mac& device) const override {
        return link.endpoint().deviceOnline(PeerAddress::fromBytes(device.bytes, 6));
    }
    void poll(nowtp::TimeSync& c) override {
        auto s = std::move(sent);
        sent.clear();
        auto in = std::move(inbox);
        inbox.clear();
        for (auto& x : s) c.sent(*this, x.first, x.second);
        for (auto& x : in) c.received(*this, x.from, x.data.data(), x.data.size(), x.rxUs);
    }
    bool pending() const override { return !sent.empty() || !inbox.empty(); }
};

struct ClockRig : udp_cases::UdpRig {
    tesserkit::NetworkClock clock{dev, &udp};
    // Runs both nodes for `ms`, the peer's clock ticking with the device's.
    void runBoth(PeerClock& p, uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 20) {
            pump(20);
            p.tick();
        }
    }
};

TEST(clock_follows_a_reference_over_udp) {
    ClockRig r;
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    CHECK_EQ(r.value("/sys/clock/status/synced"), "false");
    r.runBoth(peer, 15000);
    CHECK_EQ(r.value("/sys/clock/status/synced"), "true");
    CHECK_EQ(r.value("/sys/clock/status/isReference"), "false");
    CHECK_EQ(r.value("/sys/clock/status/source"), "\"10:52:1c:75:f3:7c\"");
    CHECK_EQ(r.value("/sys/clock/status/carrier"), "\"udp\"");
    CHECK(r.clock.timeSynced());
    // Within the fake network's 20 ms steps.
    int64_t error = static_cast<int64_t>(r.clock.networkTimeUs()) - static_cast<int64_t>(peer.local());
    CHECK(error > -25000 && error < 25000);
    CHECK(r.fake.udpApi.link()->stats().sideSent > 0);
}

TEST(clock_carriers_left_out_are_not_used) {
    ClockRig r;
    r.clock.carriers("nowtp");
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    r.runBoth(peer, 15000);
    // No NowTP here: alone, it took over as the reference.
    CHECK_EQ(r.value("/sys/clock/status/isReference"), "true");
    CHECK_EQ(r.fake.udpApi.link()->stats().sideSent, 0u);
    CHECK(r.set("/sys/clock/carriers", "\"udp, radio\"").status != Status::Ok);
    CHECK(r.set("/sys/clock/carriers", "\"\"").status != Status::Ok);
    CHECK_EQ(r.set("/sys/clock/carriers", "\"nowtp,udp\"").status, Status::Ok);
    r.runBoth(peer, 15000);
    CHECK_EQ(r.value("/sys/clock/status/source"), "\"10:52:1c:75:f3:7c\"");
}

// Writes to /sys/clock/reference through the tree: "auto", "this" and a MAC
// are accepted; anything else is refused by checkReference with its message.
TEST(clock_reference_refuses_bad_values) {
    ClockRig r;
    r.online();
    CHECK_EQ(r.set("/sys/clock/reference", "\"auto\"").status, Status::Ok);
    CHECK_EQ(r.value("/sys/clock/reference"), "\"auto\"");
    CHECK_EQ(r.set("/sys/clock/reference", "\"this\"").status, Status::Ok);
    CHECK_EQ(r.value("/sys/clock/reference"), "\"this\"");
    CHECK_EQ(r.set("/sys/clock/reference", "\"10:52:1c:75:f3:7c\"").status, Status::Ok);
    CHECK_EQ(r.value("/sys/clock/reference"), "\"10:52:1c:75:f3:7c\"");
    const char* message = "auto, this, or a device's MAC (aa:bb:cc:dd:ee:ff)";
    auto bad = r.set("/sys/clock/reference", "\"AA:bb\"");
    CHECK_EQ(bad.status, Status::InvalidValue);
    CHECK(bad.body.find(message) != std::string::npos);
    bad = r.set("/sys/clock/reference", "\"nobody\"");
    CHECK_EQ(bad.status, Status::InvalidValue);
    CHECK(bad.body.find(message) != std::string::npos);
    CHECK_EQ(r.value("/sys/clock/reference"), "\"10:52:1c:75:f3:7c\"");  // unchanged
}

// A device that is its own reference: synchronized at once, its network
// time its own clock.
struct TimedRig : rig::Rig {
    tesserkit::NetworkClock clock{dev, nullptr};
    bool lamp = false;
    std::string label;
    std::vector<bool> seen;  // every value the lamp was set to
    TimedRig() {
        clock.reference("this");
        dev.api().object("lamp").value("on", [this] { return lamp; }, [this](bool on) {
            lamp = on;
            seen.push_back(on);
        });
        dev.api().object("lamp").value("label", [this] { return label; },
                                   [this](const std::string& value) { label = value; });
    }
    void begin() {
        CHECK(dev.begin());
        run(100);
    }
    // A set at network time `at`, through the admin client.
    Status timedSet(const char* path, const char* body, uint64_t at) {
        auto st = std::make_shared<Status>(Status::Internal);
        tesser::Query q;
        q.at = at;
        admin.set(path, body, [st](Status s, JsonVariantConst) { *st = s; }, q);
        admin.process();
        return *st;
    }
};

// The builder's setters reach the tree as the nodes' values: interval used
// as given, late clamped to kMaxLateMs.
TEST(clock_builder_setters_show_in_the_tree) {
    TimedRig r;
    r.clock.interval(30);
    r.clock.late(tesserkit::NetworkClock::kMaxLateMs + 500);
    r.begin();
    CHECK_EQ(r.value("/sys/clock/interval"), "30");
    CHECK_EQ(r.value("/sys/clock/late"), std::to_string(tesserkit::NetworkClock::kMaxLateMs));
}

// A reference 3 s ahead: network time converts to local through the offset,
// and back (advancing this clock advances the network time). Before begin()
// there is no core yet: the conversions are the identity.
TEST(clock_converts_network_time_to_local_and_back) {
    // No core yet (before begin): the conversions are the identity, and the
    // network time is the device's own uptime.
    TimedRig unsynced;
    CHECK_EQ(unsynced.clock.localTimeUs(1234567), static_cast<int64_t>(1234567));
    CHECK_EQ(unsynced.clock.networkTimeUs(), unsynced.dev.core().uptimeMs() * 1000);

    ClockRig r;
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    r.runBoth(peer, 15000);
    CHECK(r.clock.timeSynced());
    // The peer is 3 s ahead: converting the current network time to local
    // lands on the device's own time scale (an identity conversion would be
    // off by the whole skew).
    uint64_t net = r.clock.networkTimeUs();
    int64_t local = r.clock.localTimeUs(net);
    int64_t nowUs = static_cast<int64_t>(r.fake.core.now) * 1000;
    CHECK(local > nowUs - 100000 && local < nowUs + 100000);
    // And back: advancing this clock advances the network time with it.
    r.run(100);
    int64_t advanced = static_cast<int64_t>(r.clock.networkTimeUs()) - static_cast<int64_t>(net);
    CHECK(advanced > 50000 && advanced < 150000);
}

TEST(clock_applies_timed_writes_at_their_time) {
    TimedRig r;
    r.begin();
    CHECK(r.clock.timeSynced());
    CHECK_EQ(r.value("/sys/clock/status/isReference"), "true");
    uint64_t now = r.clock.networkTimeUs();
    CHECK_EQ(r.timedSet("/lamp/on", "true", now + 200000), Status::Ok);
    CHECK(!r.lamp);  // queued, not applied
    CHECK_EQ(r.value("/sys/clock/writes/queued"), "1");
    r.run(140);
    CHECK(!r.lamp);
    r.run(100);
    CHECK(r.lamp);
    r.run(1000);
    CHECK_EQ(r.value("/sys/clock/writes/applied"), "1");
    CHECK_EQ(r.value("/sys/clock/writes/queued"), "0");
}

// Writes to one path at one time aren't merged, and keep their order: a
// note-on and its note-off both happen.
TEST(clock_timed_writes_keep_their_order) {
    TimedRig r;
    r.begin();
    uint64_t at = r.clock.networkTimeUs() + 100000;
    CHECK_EQ(r.timedSet("/lamp/on", "true", at + 1), Status::Ok);
    CHECK_EQ(r.timedSet("/lamp/on", "false", at + 2), Status::Ok);
    CHECK_EQ(r.timedSet("/lamp/on", "true", at - 50000), Status::Ok);  // earlier: goes first
    r.run(300);
    CHECK_EQ(r.seen.size(), 3u);
    if (r.seen.size() == 3) {
        CHECK(r.seen[0]);
        CHECK(r.seen[1]);
        CHECK(!r.seen[2]);
    }
    CHECK(!r.lamp);
}

TEST(clock_late_writes_are_dropped) {
    TimedRig r;
    r.begin();
    uint64_t now = r.clock.networkTimeUs();
    CHECK_EQ(r.timedSet("/lamp/on", "true", now - 1000), Status::Timeout);
    r.run(100);
    CHECK(!r.lamp);
    CHECK_EQ(r.value("/sys/clock/writes/late"), "1");
    // Within /sys/clock/late, applied.
    CHECK_EQ(r.set("/sys/clock/late", "5").status, Status::Ok);
    r.run(20);
    now = r.clock.networkTimeUs();
    CHECK_EQ(r.timedSet("/lamp/on", "true", now - 1000), Status::Ok);
    r.run(40);
    CHECK(r.lamp);
}

// The reference restarted, and writes on its new network time reach a device
// that still follows the old one: their time is before this device's start,
// so late, not far ahead (they would fill the queue for good).
TEST(clock_writes_from_before_the_start_are_late) {
    ClockRig r;
    PeerClock peer(*r.peer, 3600000000ull, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    r.runBoth(peer, 15000);
    CHECK(r.clock.timeSynced());
    Status st = Status::Internal;
    tesser::Query q;
    q.at = 5000000;
    r.admin.set("/lamp/on", "true", [&st](Status s, JsonVariantConst) { st = s; }, q);
    r.admin.process();
    CHECK_EQ(st, Status::Timeout);
    CHECK_EQ(r.clock.writes().late, 1u);
    CHECK_EQ(r.clock.writes().queued, 0u);
}

// Too far ahead (stamped on the network time of before the reference
// restarted): refused, or 64 of them would hold the queue for hours.
TEST(clock_refuses_writes_far_ahead) {
    TimedRig r;
    CHECK(r.dev.begin());
    r.run(100);
    tesser::LocalClient admin(r.dev.api());
    Status st = Status::Internal;
    auto write = [&](uint64_t aheadUs) {
        tesser::Query q;
        q.at = r.clock.networkTimeUs() + aheadUs;
        admin.set("/lamp/on", "true", [&st](Status s, JsonVariantConst) { st = s; }, q);
        admin.process();
        return st;
    };
    uint64_t lead = uint64_t(tesserkit::NetworkClock::kMaxLeadMs) * 1000;
    CHECK_EQ(write(lead + 1000000), Status::InvalidValue);
    CHECK_EQ(r.clock.writes().queued, 0u);
    CHECK_EQ(write(lead - 1000000), Status::Ok);
    CHECK_EQ(r.clock.writes().queued, 1u);
}

// A write whose time has come while its task waits for the API lock, dropped
// meanwhile: not applied once the lock is free.
struct ManualAlarm : tesserkit::Alarm {
    const uint64_t& nowMs;
    std::function<void()> fire;
    explicit ManualAlarm(const uint64_t& now) : nowMs(now) {}
    uint64_t nowUs() override { return nowMs * 1000; }
    bool begin(std::function<void()> fn) override {
        fire = std::move(fn);
        return true;
    }
    void at(uint64_t) override {}
};

TEST(clock_a_dropped_write_is_not_applied) {
    TimedRig r;
    ManualAlarm alarm(r.fake.core.now);
    r.dev.platform().alarm = &alarm;
    r.begin();
    tesser::LocalClient player(r.dev.api());
    tesser::Query q;
    q.at = r.clock.networkTimeUs() + 50000;
    player.set("/lamp/on", "true", nullptr, q);
    CHECK_EQ(r.timedSet("/lamp/label", "\"kept\"", q.at + 1), Status::Ok);
    CHECK_EQ(r.clock.drop(0), 0u);  // every transport's: none
    CHECK_EQ(r.clock.writes().queued, 2u);
    r.fake.core.now += 60;
    std::thread task;
    {
        tesser::Lock lock(r.dev.api());
        task = std::thread([&] { alarm.fire(); });
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // it waits for the lock
        CHECK_EQ(r.clock.drop(player.id()), 1u);
    }
    task.join();
    CHECK(!r.lamp);
    CHECK_EQ(r.label, "kept");
    CHECK_EQ(r.clock.writes().queued, 0u);
    CHECK_EQ(r.clock.writes().applied, 1u);
}

TEST(clock_refuses_timed_writes_unsynchronized_or_full) {
    TimedRig r;
    r.clock.reference("aa:bb:cc:dd:ee:ff");  // a reference that never answers
    r.begin();
    CHECK(!r.clock.timeSynced());
    CHECK_EQ(r.timedSet("/lamp/on", "true", r.clock.networkTimeUs() + 100000), Status::NotAllowed);

    TimedRig full;
    full.begin();
    uint64_t at = full.clock.networkTimeUs() + 60000000;
    for (size_t i = 0; i < tesserkit::NetworkClock::kMaxQueued; i++) {
        CHECK_EQ(full.timedSet("/lamp/on", "true", at), Status::Ok);
    }
    CHECK_EQ(full.timedSet("/lamp/on", "true", at), Status::Busy);
    full.run(1000);
    CHECK_EQ(full.value("/sys/clock/writes/busy"), "1");
}

TEST(clock_queue_bounds_payload_independently_of_entry_layout) {
    TimedRig r;
    r.begin();
    const uint64_t at = r.clock.networkTimeUs() + 60000000;
    const std::string body = "\"" + std::string(200, 'x') + "\"";
    size_t queued = 0;
    for (; queued < tesserkit::NetworkClock::kMaxQueued; queued++) {
        Status s = r.timedSet("/lamp/label", body.c_str(), at);
        if (s == Status::Busy) break;
        CHECK_EQ(s, Status::Ok);
    }
    CHECK(queued > 0);
    CHECK(queued < tesserkit::NetworkClock::kMaxQueued);
    CHECK_EQ(r.clock.writes().busy, 1u);
}

// The queue's vector grows on the request path: under a 6,144 B heap
// (1,024 B floor), queuing 40 small writes far in the future doubles the
// vector past what the heap can hand out, and a plain allocation aborts on
// ESP-IDF. Growth should come from the byte budget instead: the write that
// cannot fit is refused Status::Busy, counted, and no allocation overruns.
TEST(clock_queue_growth_refused_when_heap_is_short) {
    TimedRig r;
    r.begin();
    alloccap::Heap h(6144, 1024);
    const uint64_t at = r.clock.networkTimeUs() + 60000000;
    size_t ok = 0, busy = 0;
    for (size_t i = 0; i < 40; i++) {
        Status s = r.timedSet("/lamp/on", "true", at);
        if (s == Status::Ok) {
            ok++;
        } else if (s == Status::Busy) {
            busy++;
        } else {
            CHECK_EQ(s, Status::Ok);  // only Ok or Busy: no other refusal
        }
    }
    CHECK(ok > 0);
    CHECK(busy > 0);
    CHECK_EQ(r.clock.writes().busy, busy);
    CHECK(h.overruns().empty());
}

// A timed write whose value is valid when queued but can no longer be
// applied at its time (the setter refuses) fails and is counted in
// /sys/clock/writes/failed; the queue moves on to later writes.
TEST(clock_counts_timed_writes_that_cant_apply) {
    TimedRig r;
    int dim = 0;
    bool refuse = false;
    r.dev.api().object("lamp").value("dim", [&dim] { return dim; }, [&dim, &refuse](int v) -> Status {
        if (refuse) return Status::Busy;
        dim = v;
        return Status::Ok;
    });
    r.begin();
    uint64_t now = r.clock.networkTimeUs();
    CHECK_EQ(r.timedSet("/lamp/dim", "40", now + 200000), Status::Ok);  // valid when queued
    refuse = true;  // by the time it is due, it can no longer be applied
    r.run(300);
    CHECK_EQ(r.value("/sys/clock/writes/failed"), "1");
    CHECK_EQ(r.value("/sys/clock/writes/applied"), "0");
    CHECK_EQ(r.value("/sys/clock/writes/queued"), "0");
    // The queue moves on: a later write still applies.
    refuse = false;
    now = r.clock.networkTimeUs();
    CHECK_EQ(r.timedSet("/lamp/on", "true", now + 200000), Status::Ok);
    r.run(300);
    CHECK(r.lamp);
    CHECK_EQ(r.value("/sys/clock/writes/applied"), "1");
}

// The reference validator parses MACs case-insensitively: an uppercase one
// is accepted and followed like its lowercase spelling.
TEST(clock_reference_accepts_uppercase_mac) {
    ClockRig r;
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    CHECK_EQ(r.set("/sys/clock/reference", "\"10:52:1C:75:F3:7C\"").status, Status::Ok);
    r.runBoth(peer, 15000);
    CHECK_EQ(r.value("/sys/clock/status/synced"), "true");
    CHECK_EQ(r.value("/sys/clock/status/source"), "\"10:52:1c:75:f3:7c\"");
}

// The bare form goes through the tree too (Leo, 2026-12-19: both forms
// everywhere): 12 digits in either case are followed like the coloned
// spelling, and status/source shows the coloned one.
TEST(clock_reference_takes_the_bare_form) {
    ClockRig r;
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    CHECK_EQ(r.set("/sys/clock/reference", "\"10521C75F37C\"").status, Status::Ok);
    r.runBoth(peer, 15000);
    CHECK_EQ(r.value("/sys/clock/status/synced"), "true");
    CHECK_EQ(r.value("/sys/clock/status/source"), "\"10:52:1c:75:f3:7c\"");
}

// A reference changed through the tree after begin is re-applied by tick():
// a follower that becomes "this" turns into the acting reference.
TEST(clock_reference_changed_at_runtime_is_reapplied) {
    ClockRig r;
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    r.runBoth(peer, 15000);
    CHECK_EQ(r.value("/sys/clock/status/synced"), "true");
    CHECK_EQ(r.value("/sys/clock/status/isReference"), "false");
    CHECK_EQ(r.set("/sys/clock/reference", "\"this\"").status, Status::Ok);
    // tick() re-applies the new reference; the status node refreshes at most a second later.
    r.runBoth(peer, 1500);
    CHECK_EQ(r.value("/sys/clock/status/isReference"), "true");
}

// An interval changed through the tree after begin is re-applied by tick():
// rounds then come at the new pace.
TEST(clock_interval_changed_at_runtime_is_reapplied) {
    ClockRig r;
    PeerClock peer(*r.peer, 3000000, r.fake.core.now, nowtp::TimeRole::Reference);
    r.online();
    r.runBoth(peer, 15000);
    CHECK_EQ(r.value("/sys/clock/status/synced"), "true");
    uint64_t before = std::stoull(r.value("/sys/clock/status/rounds"));
    CHECK_EQ(r.set("/sys/clock/interval", "1").status, Status::Ok);  // from the default 5 s
    r.runBoth(peer, 5000);
    // At one second a round completes every step; at five seconds at most one fits.
    CHECK(std::stoull(r.value("/sys/clock/status/rounds")) >= before + 3);
}

// With a NetworkClock, NowTp serves its core: /sys/nowtp/time goes.
TEST(clock_takes_nowtps_time_over) {
    struct R : rig::Rig {
        tesserkit::NowTp nowtp{dev};
        tesserkit::NetworkClock clock{dev, nullptr};
    } r;
    CHECK(r.dev.begin());
    r.run(100);
    CHECK_EQ(r.get("/sys/nowtp/time").status, Status::NotFound);
    CHECK_EQ(r.get("/sys/clock/reference").body, "\"auto\"");
}

}  // namespace clock_cases
