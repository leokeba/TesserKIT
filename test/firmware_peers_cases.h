// Firmware's updates of peers (docs/DESIGN.md section 5.4, "Fleets"): the
// running image sent over UDP to a node under /peers that runs the same
// firmware, through TesserAPI's tesser::Upload and relay.
#pragma once

#include <memory>
#include <string>

#include "udp_cases.h"

namespace firmware_peers_cases {

using rig::at;
using rig::Status;

// The device with Firmware's peer updates, and the other node with a
// /sys/firmware of its own whose image is kept when uploaded.
struct PeerFwRig : udp_cases::UdpRig {
    tesserkit::Firmware fw{dev};
    std::string peerProject = "test", peerVersion = "0.9.0", peerVariant = "test-esp32";
    std::string received;  // the image the other node got
    bool installed = false;

    struct Sink : tesser::FileSink {
        PeerFwRig& r;
        explicit Sink(PeerFwRig& rig) : r(rig) {}
        tesser::Check write(const uint8_t* data, size_t len) override {
            r.received.append(reinterpret_cast<const char*>(data), len);
            return tesser::Check::ok();
        }
        tesser::Check finish(tesser::JsonWriter&) override {
            r.installed = true;
            return tesser::Check::ok();
        }
    };

    explicit PeerFwRig(bool withVariant = true) {
        fw.peerUpdates();
        fake.ota.running = fake::image(0, 40000);
        auto& f = peerApi.object("sys").object("firmware");
        f.value("project", peerProject);
        f.value("version", peerVersion);
        if (withVariant) f.value("variant", peerVariant);
        f.file("image").upload([this](tesser::FileRequest& req) -> std::unique_ptr<tesser::FileSink> {
            received.clear();
            (void)req;
            return std::unique_ptr<tesser::FileSink>(new Sink(*this));
        });
    }
    // Asks for an update and runs both nodes until it ends.
    rig::Reply update(const char* name = "") {
        rig::Reply r = call("/sys/firmware/peers/update", (std::string("\"") + name + "\"").c_str());
        for (int i = 0; i < 400 && value("/sys/firmware/peers/busy") == "true"; i++) pump(20);
        CHECK(rig::drainBackground());
        return r;
    }
    std::string result() { return value("/sys/firmware/peers/nodes/lamp-f37c/result"); }
};

TEST(firmware_peers_tree) {
    PeerFwRig r;
    r.online();
    CHECK_EQ(r.value("/sys/firmware/variant"), "\"test-esp32\"");
    CHECK_EQ(r.value("/sys/firmware/peers/state"), "\"idle\"");
    CHECK_EQ(r.value("/sys/firmware/peers/nodes"), "[]");
    CHECK(rig::drainBackground());
}

TEST(firmware_peers_sends_the_running_image) {
    PeerFwRig r;
    r.online();
    rig::Reply u = r.update();
    CHECK_EQ(u.status, Status::Ok);
    CHECK_EQ(r.result(), "\"updated\"");
    CHECK(r.installed);
    CHECK(r.received == r.fake.ota.running);
    CHECK_EQ(r.value("/sys/firmware/peers/nodes/lamp-f37c/version"), "\"0.9.0\"");
    CHECK_EQ(r.value("/sys/firmware/peers/state"), "\"done: 1 updated, 0 failed, 0 skipped\"");
}

TEST(firmware_peers_never_overwrite_another_firmware) {
    PeerFwRig r;
    r.peerProject = "pixled";
    r.online();
    CHECK_EQ(r.update().status, Status::Ok);
    CHECK_EQ(r.result(), "\"skipped: another firmware\"");
    CHECK(!r.installed);
    // Asked for by name, it is still another firmware.
    CHECK_EQ(r.update("lamp-f37c").status, Status::Ok);
    CHECK_EQ(r.result(), "\"skipped: another firmware\"");
    CHECK(!r.installed);
}

TEST(firmware_peers_never_overwrite_another_variant) {
    // The same project built for another board or profile.
    PeerFwRig r;
    r.peerVariant = "test-gledopto-esp32";
    r.online();
    CHECK_EQ(r.update().status, Status::Ok);
    CHECK_EQ(r.result(), "\"skipped: another variant (test-gledopto-esp32)\"");
    CHECK(!r.installed);
}

TEST(firmware_peers_only_older_versions) {
    PeerFwRig r;
    r.peerVersion = "1.0.0";
    r.online();
    CHECK_EQ(r.update().status, Status::Ok);
    CHECK_EQ(r.result(), "\"skipped: up to date\"");
    r.peerVersion = "1.2.0";
    CHECK_EQ(r.update().status, Status::Ok);
    CHECK_EQ(r.result(), "\"skipped: newer\"");
    CHECK(!r.installed);
}

TEST(firmware_peers_older_node_only_by_name) {
    // A node whose firmware predates the variant: the same project, but
    // which build can't be told, so only when asked for by name.
    PeerFwRig r(false);
    r.online();
    CHECK_EQ(r.update().status, Status::Ok);
    CHECK_EQ(r.result(), "\"skipped: too old to say its variant; update it by name\"");
    CHECK(!r.installed);
    CHECK_EQ(r.update("lamp-f37c").status, Status::Ok);
    CHECK_EQ(r.result(), "\"updated\"");
    CHECK(r.received == r.fake.ota.running);
}

TEST(firmware_peers_refusals) {
    PeerFwRig r;
    r.online();
    CHECK_EQ(r.update("nobody").status, Status::NotFound);
    CHECK(!r.installed);
}

// An image that isn't kept yet isn't spread: it may roll back.
TEST(firmware_peers_unconfirmed_image_isnt_sent) {
    PeerFwRig r;
    r.fake.ota.pendingImage = true;
    r.online();
    CHECK_EQ(r.update().status, Status::NotAllowed);
    CHECK(!r.installed);
}

// A cancelled update's answer must not be taken for the next node's:
// ask lamp-f37c, cancel before its answer is carried, start an update of
// the silent beta, then let lamp-f37c's late answer arrive while beta is
// being checked. The answer belongs to the cancelled round, so beta must
// stay "checking" and nothing must be sent to it.
TEST(firmware_peers_late_answer_after_cancel) {
    PeerFwRig r;
    r.online();
    r.pump(1000);
    // A second node, silent: mounted, never answering.
    const uint8_t mac[6] = {0x24, 0x6f, 0x28, 0, 0, 1};
    r.link()->endpoint().peerSeen(udp_cases::ip(98), "beta", 0x4321, tesser::PeerAddress::fromBytes(mac, 6));
    r.pump(100);
    CHECK(tesserkit::findNode(r.dev.api(), "/peers/beta") != nullptr);
    CHECK_EQ(r.set("/sys/firmware/peers/update", "\"lamp-f37c\"").status, Status::Ok);
    r.step(20);  // lamp-f37c is asked: its answer isn't carried yet
    CHECK_EQ(r.value("/sys/firmware/peers/state"), "\"checking lamp-f37c (1 of 1)\"");
    CHECK_EQ(r.set("/sys/firmware/peers/cancel", "null").status, Status::Ok);
    CHECK_EQ(r.set("/sys/firmware/peers/update", "\"beta\"").status, Status::Ok);
    r.step(20);  // beta is asked
    CHECK_EQ(r.value("/sys/firmware/peers/state"), "\"checking beta (1 of 1)\"");
    r.pump(200);  // lamp-f37c's answer arrives; beta said nothing
    CHECK_EQ(r.value("/sys/firmware/peers/nodes/beta/result"), "\"checking\"");
    CHECK_EQ(r.value("/sys/firmware/peers/nodes/beta/version"), "\"\"");
    CHECK_EQ(r.set("/sys/firmware/peers/cancel", "null").status, Status::Ok);
    CHECK(rig::drainBackground());
    CHECK(!r.installed);
    CHECK(r.received.empty());
}

// Cancelling while a node is being checked: the round ends at once, the
// node is marked skipped, and when its answer is later carried nothing
// is sent to it.
TEST(firmware_peers_cancel) {
    PeerFwRig r;
    r.online();
    r.pump(1000);
    auto reply = std::make_shared<rig::Reply>();
    r.admin.request(rig::Op::Set, "/sys/firmware/peers/update", "\"\"",
                    [reply](Status s, JsonVariantConst) { reply->status = s; reply->done = true; });
    r.admin.process();
    r.step(20);  // asks the lamp; its answer isn't carried yet
    CHECK_EQ(r.set("/sys/firmware/peers/cancel", "null").status, Status::Ok);
    CHECK_EQ(r.value("/sys/firmware/peers/state"), "\"cancelled\"");
    for (int i = 0; i < 100; i++) r.pump(20);
    CHECK(rig::drainBackground());
    CHECK_EQ(r.value("/sys/firmware/peers/busy"), "false");
    CHECK_EQ(r.result(), "\"skipped: cancelled\"");
    CHECK(!r.installed);
    CHECK(r.received.empty());
}

}  // namespace firmware_peers_cases
