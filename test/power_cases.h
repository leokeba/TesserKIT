// Log, Battery and Sleep (docs/DESIGN.md section 5.14).
#pragma once

#include "alloc_cap.h"
#include "rig.h"

namespace power_cases {

using rig::at;
using rig::Op;
using rig::Status;

// Log.

struct LogRig : rig::Rig {
    tesserkit::Log log{dev};
};

TEST(log_lines_are_events) {
    LogRig r;
    CHECK(r.dev.begin());
    CHECK(r.fake.log.began);
    rig::Events ev(r, "/sys/log/line");
    r.fake.log.write("W (1200) wifi: lost");
    r.fake.log.write("E (1300) tesser: oops");
    r.step();
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(2));
    if (got.size() == 2) {
        CHECK_EQ(got[0], "\"W (1200) wifi: lost\"");
        CHECK_EQ(got[1], "\"E (1300) tesser: oops\"");
    }
    CHECK(!r.fake.log.muted);  // muted only while emitting
}

TEST(log_keeps_recent_lines_for_download) {
    LogRig r;
    r.log.history(1024);
    CHECK(r.dev.begin());
    CHECK_EQ(r.fake.log.capacity, size_t(1024));  // one ring for both
    for (int i = 0; i < 100; i++) {
        r.fake.log.write("I (" + std::to_string(i) + ") app: line");
        if (i % 10 == 9) r.step();
    }
    rig::Reply d = r.download("/sys/log/recent");
    CHECK_EQ(d.status, Status::Ok);
    // The last lines that fit whole, oldest first.
    CHECK(d.body.size() <= 1024);
    CHECK(d.body.size() > 1024 - 18);
    CHECK_EQ(d.body.substr(d.body.size() - 34), "I (98) app: line\nI (99) app: line\n");
    CHECK_EQ(d.body.substr(0, 3), "I (");
    CHECK_EQ(r.download("/sys/log/recent", false).status, Status::Unauthorized);
    CHECK_EQ(r.as(tesser::Access::User, Op::Get, "/sys/log/level").status, Status::Unauthorized);
}

// Keeping lines allocates nothing: on a short heap, a log line (often about
// that very shortage) mustn't be what aborts the device (a Gledopto did,
// 2026-10-15, in Log::keep's copy). And the ring wraps, line by line.
TEST(log_keeps_lines_without_allocating) {
    LogRig r;
    r.log.history(64);
    CHECK(r.dev.begin());
    CHECK_EQ(r.fake.log.capacity, size_t(512));  // the least, for lines waiting
    r.step();
    {
        alloccap::Heap h(1024, 0);
        for (int i = 0; i < 50; i++) {
            r.fake.log.write("W (" + std::to_string(i) + ") app: a line of some length");
            if (i % 5 == 4) r.step();
        }
        CHECK(h.overruns().empty());
        if (!h.overruns().empty()) printf("%s\n", h.report().c_str());
    }
    std::string recent = r.log.recent();
    CHECK(recent.size() <= 512);
    CHECK(recent.size() > 512 - 35);
    CHECK_EQ(recent.substr(recent.size() - 34), "W (49) app: a line of some length\n");
    CHECK_EQ(recent.find("W (0) "), std::string::npos);
    CHECK_EQ(recent.substr(0, 3), "W (");  // whole lines only
    // A line longer than the history is cut to fit.
    r.fake.log.write(std::string(600, 'x'));
    r.step();
    CHECK_EQ(r.log.recent(), std::string(511, 'x') + "\n");
    // Lines not taken yet aren't dropped for newer ones: the newer ones are.
    for (int i = 0; i < 20; i++) r.fake.log.write("W (" + std::to_string(i) + ") app: a line of some length");
    CHECK(r.fake.log.lost > 0);
    rig::Events ev(r, "/sys/log/line");
    r.step();
    std::vector<std::string> got = ev.take();
    CHECK(!got.empty());
    if (!got.empty()) CHECK_EQ(got[0], "\"W (0) app: a line of some length\"");
}

TEST(log_level_applies_and_persists) {
    LogRig r;
    r.fake.log.lvl = 3;  // the firmware's at boot
    r.fake.log.max = 4;
    CHECK(r.dev.begin());
    CHECK_EQ(r.value("/sys/log/level"), "\"info\"");
    CHECK_EQ(r.set("/sys/log/level", "\"debug\"").status, Status::Ok);
    r.step();
    CHECK_EQ(r.fake.log.lvl, 4);
    rig::Reply above = r.set("/sys/log/level", "\"verbose\"");
    CHECK_EQ(above.status, Status::InvalidValue);
    CHECK_EQ(r.fake.log.lvl, 4);
    r.run(2100);  // persisted
    LogRig again;
    again.storage.records = r.storage.records;
    again.fake.log.lvl = 3;
    CHECK(again.dev.begin());
    CHECK_EQ(again.fake.log.lvl, 4);
}

TEST(log_default_level_and_dropped) {
    LogRig r;
    r.log.level(tesserkit::LogLevel::Error);
    CHECK(r.dev.begin());
    CHECK_EQ(r.fake.log.lvl, 1);
    for (int i = 0; i < 400; i++) r.fake.log.write("W (1) flood: a line of some length");
    r.step();
    CHECK(r.value("/sys/log/dropped") != "0");
    // Lines are taken a few per period: the rest come with the next ones.
    rig::Events ev(r, "/sys/log/line");
    r.run(400);
    CHECK(!ev.take().empty());
}

// The recent lines' download is refused when the heap can't hold a copy of
// them, and its source reports how many bytes it will send.
TEST(log_download_refused_when_the_heap_is_short) {
    LogRig r;
    CHECK(r.dev.begin());
    for (int i = 0; i < 40; i++) {
        r.fake.log.write("I (" + std::to_string(i) + ") app: a line of some length");
        if (i % 5 == 4) r.step();
    }
    rig::Reply d = r.download("/sys/log/recent");
    CHECK_EQ(d.status, Status::Ok);
    CHECK(!d.body.empty());
    {
        // Its source reports the size it will send.
        tesser::FileTransfer t(r.dev.api());
        tesser::Client c;
        c.authenticated = true;
        tesser::StringReply reply;
        CHECK(t.openDownload("/sys/log/recent", c, reply) == tesser::FileTransfer::Open::Ok);
        CHECK_EQ(t.size(), static_cast<int64_t>(d.body.size()));
    }
    {
        rig::BudgetLimit low(d.body.size() / 2);  // less than the copy
        rig::Reply refused = r.download("/sys/log/recent");
        CHECK_EQ(refused.status, Status::Busy);
        JsonDocument doc;
        deserializeJson(doc, refused.body);
        CHECK_EQ(doc["message"].as<std::string>(), "not enough free memory for the log now");
    }
    // The heap is back: the next download goes.
    CHECK_EQ(r.download("/sys/log/recent").status, Status::Ok);
}

// Without a log output in the build, or when the ring can't be captured,
// the service starts without keeping lines: writes are lost, nothing to
// download.
TEST(log_start_without_output_or_memory) {
    // A build without a log output (espLog() is null on the host too).
    {
        LogRig r;
        r.dev.platform().log = nullptr;
        CHECK(r.dev.begin());
        CHECK(!r.fake.log.began);
        CHECK_EQ(r.log.recent(), std::string());
        rig::Reply d = r.download("/sys/log/recent");
        CHECK_EQ(d.status, Status::Ok);
        CHECK_EQ(d.body, std::string());  // nothing was kept
    }
    // An output that can't capture (no memory for the ring): same.
    {
        LogRig r;
        r.fake.log.failBegin = true;
        CHECK(r.dev.begin());
        CHECK(!r.fake.log.began);
        r.fake.log.write("W (1) app: a line");
        CHECK(r.fake.log.lost > 0);
        CHECK_EQ(r.log.recent(), std::string());
    }
}

// Battery.

struct BatteryRig : rig::Rig {
    tesserkit::Battery battery{dev};
};

TEST(battery_reads_an_adc_through_a_divider) {
    BatteryRig r;
    r.fake.pins.mv[34] = 2100;  // 4.2 V halved
    r.battery.adc(34, 2.0f);
    CHECK(r.dev.begin());
    r.step();
    CHECK_EQ(r.value("/sys/battery/soc"), "100");
    CHECK_EQ(r.value("/sys/battery/voltage"), "4.2");
    CHECK_EQ(r.get("/sys/battery/charging").status, Status::NotFound);  // nothing tells
    CHECK_EQ(at(r.schema("/sys/battery/soc").body, "ui/widget"), "\"gauge\"");
    r.fake.pins.mv[34] = 1920;  // 3.84 V: half
    r.run(40000);               // smoothed over the samples
    CHECK_EQ(r.value("/sys/battery/soc"), "50");
    CHECK_EQ(r.as(tesser::Access::User, Op::Set, "/sys/battery/low", "20").status, Status::Unauthorized);
}

TEST(battery_curves) {
    BatteryRig r;
    CHECK_EQ(r.battery.socOf(4.3f), 100);
    CHECK_EQ(r.battery.socOf(3.0f), 0);
    CHECK_EQ(r.battery.socOf(3.70f), 13);  // between 3.69 (10) and 3.71 (15)
    r.battery.linear(2.0f, 3.0f);         // two alkaline cells
    CHECK_EQ(r.battery.socOf(2.5f), 50);
    CHECK_EQ(r.battery.socOf(3.2f), 100);
    CHECK_EQ(r.battery.socOf(1.8f), 0);
}

TEST(battery_charging_pin) {
    BatteryRig r;
    r.fake.pins.mv[35] = 1950;
    r.fake.pins.level[4] = true;  // CHRG high: not charging
    r.battery.adc(35).chargingPin(4);
    CHECK(r.dev.begin());
    CHECK(r.fake.pins.pulled[4] == tesserkit::Pins::Pull::Up);
    r.step();
    CHECK_EQ(r.value("/sys/battery/charging"), "false");
    r.fake.pins.level[4] = false;
    r.run(1100);
    CHECK_EQ(r.value("/sys/battery/charging"), "true");
}

// A charge pin the build can't read (no digital pins): the service starts
// without it, and the tree keeps its defaults.
TEST(battery_charge_pin_unreadable) {
    BatteryRig r;
    r.battery.chargingPin(4);
    r.dev.platform().pins = nullptr;  // a build without digital pins
    CHECK(r.dev.begin());
    r.step();
    CHECK_EQ(r.value("/sys/battery/charging"), "false");  // the node stays, nothing reads it
    CHECK_EQ(r.value("/sys/battery/soc"), "0");
    CHECK_EQ(r.value("/sys/battery/voltage"), "0");
}

// A battery with only an ADC pin in a build without Pins: describe() links the
// ADC driver (espPins(), null on the host), so start() finds no voltage source
// (adcOk_ false) and tick() never samples. battery.cpp:76.
TEST(battery_adc_without_pins) {
    BatteryRig r;
    r.battery.adc(34);
    r.dev.platform().pins = nullptr;  // a build without Pins
    CHECK(r.dev.begin());
    r.step();
    CHECK_EQ(r.value("/sys/battery/soc"), "0");
    CHECK_EQ(r.value("/sys/battery/voltage"), "0");
    CHECK_EQ(r.get("/sys/battery/charging").status, Status::NotFound);
}

// The ADC stops answering after a first sample (a divider that died, or a pin
// the build lost): tick() still updates charging, holding voltage and soc.
// battery.cpp:127-128.
TEST(battery_adc_read_fails_after_a_sample) {
    BatteryRig r;
    r.fake.pins.mv[35] = 1950;
    r.fake.pins.level[4] = true;  // CHRG high: not charging
    r.battery.adc(35).chargingPin(4);
    CHECK(r.dev.begin());
    r.step();
    CHECK_EQ(r.value("/sys/battery/charging"), "false");
    auto v0 = r.value("/sys/battery/voltage");
    auto s0 = r.value("/sys/battery/soc");
    r.fake.pins.mv.erase(35);  // analogMv now fails (fake_platform.h:904-906)
    r.fake.pins.level[4] = false;
    r.run(1100);
    CHECK_EQ(r.value("/sys/battery/charging"), "true");
    CHECK_EQ(r.value("/sys/battery/voltage"), v0);
    CHECK_EQ(r.value("/sys/battery/soc"), s0);
}

TEST(battery_from_the_application_and_low_warning) {
    BatteryRig r;
    r.battery.lowAt(20);
    CHECK(r.dev.begin());
    rig::Events ev(r, "/sys/battery/lowBattery");
    CHECK_EQ(at(r.schema("/sys/battery/lowBattery").body, "ui/toast"), "\"warn\"");
    r.battery.update(3.9f, 60, 0);
    CHECK_EQ(r.value("/sys/battery/soc"), "60");
    CHECK_EQ(r.value("/sys/battery/charging"), "false");
    r.battery.update(3.7f, 19, 0);
    r.battery.update(3.7f, 18, 0);  // once
    std::vector<std::string> got = ev.take();
    CHECK_EQ(got.size(), size_t(1));
    if (!got.empty()) CHECK_EQ(got[0], "19");
    r.battery.update(3.7f, 18, 1);   // charging: armed again
    r.battery.update(3.7f, 17, 0);
    CHECK_EQ(ev.take().size(), size_t(1));
    r.battery.update(3.6f, -1, -1);  // the charge from the voltage
    CHECK_EQ(r.value("/sys/battery/soc"), "5");
    CHECK_EQ(r.value("/sys/battery/charging"), "false");  // unchanged
}

// Sleep.

struct SleepRig : rig::Rig {
    tesserkit::Sleep sleep{dev};
};

TEST(sleep_for_a_time) {
    SleepRig r;
    int parked = 0;
    r.dev.onSleep([&parked] { parked++; });
    CHECK(r.dev.begin());
    CHECK_EQ(r.value("/sys/sleep/wakeCause"), "\"none\"");
    CHECK_EQ(r.set("/sys/sleep/sleep", "60").status, Status::Ok);
    r.run(400);
    CHECK_EQ(r.fake.power.sleeps, 0);  // the reply first
    r.run(200);
    CHECK_EQ(r.fake.power.sleeps, 1);
    CHECK_EQ(parked, 1);
    CHECK_EQ(r.fake.power.us, uint64_t(60000000));
    CHECK_EQ(r.fake.power.pin, -1);
}

TEST(sleep_until_a_pin) {
    SleepRig r;
    r.fake.power.cause = tesserkit::WakeCause::Pin;
    CHECK(r.dev.begin());
    CHECK_EQ(r.value("/sys/sleep/wakeCause"), "\"pin\"");
    CHECK_EQ(r.set("/sys/sleep/sleep", "0").status, Status::InvalidValue);  // nothing would wake it
    CHECK_EQ(r.set("/sys/sleep/wakePin", "24").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/sleep/wakePin", "0").status, Status::Ok);
    CHECK_EQ(r.set("/sys/sleep/wakeLevel", "\"high\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/sleep/wakePull", "false").status, Status::Ok);
    CHECK_EQ(r.set("/sys/sleep/sleep", "0").status, Status::Ok);
    r.run(600);
    CHECK_EQ(r.fake.power.sleeps, 1);
    CHECK_EQ(r.fake.power.us, uint64_t(0));
    CHECK_EQ(r.fake.power.pin, 0);
    CHECK(r.fake.power.high);
    CHECK(!r.fake.power.pull);
    CHECK_EQ(r.as(tesser::Access::User, Op::Set, "/sys/sleep/sleep", "10").status, Status::Unauthorized);
}

// A Gledopto's GPIO 0 is the RMII clock input: as a wake pin it woke the chip
// at once (HIL, 2026-11-27: "woken by pin" after a timer sleep).
TEST(sleep_refuses_ethernets_pins) {
    struct Rig : rig::Rig {
        tesserkit::Network net{dev};
        tesserkit::Sleep sleep{dev, &net};
    } r;
    r.net.ethernet(tesserkit::boards::gledopto());
    r.sleep.wakePin(0);  // set in code: begin() logs it, a sleep refuses it
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/sleep/sleep", "8").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/sleep/wakePin", "23").status, Status::InvalidValue);  // MDC
    CHECK_EQ(r.set("/sys/sleep/wakePin", "-1").status, Status::Ok);
    CHECK_EQ(r.set("/sys/sleep/wakePin", "0").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/sleep/wakePin", "4").status, Status::Ok);
    CHECK_EQ(r.set("/sys/sleep/sleep", "8").status, Status::Ok);
    r.run(600);
    CHECK_EQ(r.fake.power.sleeps, 1);
    CHECK_EQ(r.fake.power.pin, 4);
}

TEST(sleep_waits_for_an_update_and_saves) {
    SleepRig r;
    r.sleep.wakePin(4);
    CHECK(r.dev.begin());
    r.dev.updating(true);
    r.step();
    CHECK_EQ(r.set("/sys/sleep/sleep", "0").status, Status::Busy);
    r.dev.updating(false);
    r.step();
    // A setting changed just before still reaches storage.
    CHECK_EQ(r.set("/sys/sleep/wakeLevel", "\"high\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/sleep/sleep", "0").status, Status::Ok);
    r.run(600);
    CHECK_EQ(r.fake.power.sleeps, 1);
    SleepRig again;
    again.sleep.wakePin(4);  // the same firmware
    again.storage.records = r.storage.records;
    CHECK(again.dev.begin());
    CHECK_EQ(again.value("/sys/sleep/wakeLevel"), "\"high\"");
    CHECK_EQ(again.value("/sys/sleep/wakePin"), "4");
}

}  // namespace power_cases
