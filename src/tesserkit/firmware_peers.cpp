// /sys/firmware/peers: the running image sent to the peers that run the same
// firmware (docs/DESIGN.md section 5.4, "Fleets"). Linked only when an
// application calls Firmware::peerUpdates().
#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "tesser/client.h"
#include "tesser/upload.h"
#include "tesserkit/firmware.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

class Firmware::PeerUpdates : public Firmware::Sharing {
public:
    explicit PeerUpdates(Firmware& fw) : fw_(fw) {}

    void describe(tesser::Object& o) override;
    void tick(uint32_t nowMs) override;

private:
    // One node and what became of it.
    struct Entry {
        std::string node, project, version;
        std::string result;  // "waiting", "checking", "sending", "updated", "skipped: ...", "failed: ..."
    };
    // An upload's end, set in TesserAPI's background task, read in tick().
    struct Outcome {
        std::atomic<bool> done{false};
        Status status = Status::Ok;
        std::string message;
    };
    enum class Step : uint8_t { Idle, Next, Reading, Sending };

    Check update(const std::string& name);
    void cancel();
    // The node's firmware, read: sends to it, or says why not.
    void decide(Entry& e, Status s, JsonVariantConst body);
    void finish(Entry& e, std::string result);
    void setState(std::string text);
    tesser::Object* peers() const;

    Firmware& fw_;
    std::vector<Entry> entries_;
    size_t at_ = 0;
    uint32_t round_ = 0;  // one per update(): a cancelled round's answer must not land in the next
    bool named_ = false;  // one node asked for by name
    Step step_ = Step::Idle;
    uint32_t size_ = 0;
    std::string state_ = "idle";
    int32_t progress_ = 0;
    std::unique_ptr<tesser::LocalClient> client_;
    std::unique_ptr<tesser::Upload> upload_;
    std::shared_ptr<Outcome> outcome_;
    tesser::Node* stateNode_ = nullptr;
    tesser::Node* progressNode_ = nullptr;
    tesser::Node* nodesNode_ = nullptr;
    tesser::EventNode* finished_ = nullptr;
};

Firmware& Firmware::peerUpdates() {
    sharing_.reset(new PeerUpdates(*this));
    return *this;
}

void Firmware::PeerUpdates::describe(tesser::Object& parent) {
    auto& o = parent.object("peers")
                  .annotate(TESSER_META(
                      label("Update nodes nearby")
                      .doc("Sends this firmware to the nodes nearby that run the same one (project and variant) at an "
                           "older version, one after the other")))
                  .readAccess(Access::Admin);
    o.action("update", [this](const std::string& name) { return update(name); })
        .annotate(TESSER_META(
            label("Update")
            .ui("placeholder", "every node, or one by name")
            .ui("confirm", "Send this firmware to the nodes nearby that run the same one? Each restarts once updated.")))
        .writeAccess(Access::Admin);
    o.action("cancel", [this] { cancel(); })
        .annotate(TESSER_META(label("Cancel").ui("visibleWhen", "busy=true"))).writeAccess(Access::Admin);
    o.value("busy", [this] { return step_ != Step::Idle; }).annotate(TESSER_META(ui("hidden")));
    stateNode_ = &o.value("state", static_cast<const std::string&>(state_)).annotate(TESSER_META(label("State")));
    progressNode_ = &o.value("progress", static_cast<const int32_t&>(progress_))
                         .annotate(TESSER_META(
                             range(0, 100)
                             .unit("%")
                             .ui("widget", "bar")
                             .ui("visibleWhen", "busy=true")));
    nodesNode_ = &o.list("nodes", entries_,
                         [](tesser::Object& e, Entry& n) {
                             e.value("node", static_cast<const std::string&>(n.node))
                                 .annotate(TESSER_META(label("Node")));
                             e.value("project", static_cast<const std::string&>(n.project));
                             e.value("version", static_cast<const std::string&>(n.version));
                             e.value("result", static_cast<const std::string&>(n.result));
                         })
                      .key("node")
                      .readOnly()
                      .annotate(TESSER_META(
                          label("Last update")
                          .doc("The nodes of the last update, and what became of each")));
    finished_ = &o.event("finished").annotate(TESSER_META(label("Nodes updated").ui("toast", "info").ui("hidden")));
}

tesser::Object* Firmware::PeerUpdates::peers() const {
    tesser::Node* n = fw_.dev_.api().child("peers");
    return n && n->type() == tesser::NodeType::Object ? static_cast<tesser::Object*>(n) : nullptr;
}

Check Firmware::PeerUpdates::update(const std::string& name) {
    if (step_ != Step::Idle) return Check::fail(Status::Busy, "an update of the nodes is running");
    if (fw_.pending_) return Check::fail(Status::NotAllowed, "this firmware isn't kept yet: confirm it first");
    if (fw_.state_ != FirmwareState::Idle && fw_.state_ != FirmwareState::Failed) {
        return Check::fail(Status::Busy, "this node is updating");
    }
    size_ = fw_.ota_->runningSize();
    if (!size_) return Check::fail(Status::NotAllowed, "the running firmware can't be read");
    std::vector<Entry> list;
    if (tesser::Object* p = peers()) {
        for (tesser::Node* c = p->first(); c; c = c->next()) {
            if (c->type() != tesser::NodeType::Remote) continue;
            if (!name.empty() && name != c->name()) continue;
            Entry e;
            e.node = c->name();
            e.result = "waiting";
            list.push_back(std::move(e));
        }
    }
    if (list.empty()) {
        return Check::fail(Status::NotFound, name.empty() ? "no nodes nearby" : "no node of that name nearby");
    }
    entries_ = std::move(list);
    nodesNode_->changed();
    named_ = !name.empty();
    at_ = 0;
    round_++;
    if (!client_) client_.reset(new tesser::LocalClient(fw_.dev_.api()));  // Admin: an admin asked
    step_ = Step::Next;
    setState("starting");
    return Check::ok();
}

void Firmware::PeerUpdates::cancel() {
    if (step_ == Step::Idle) return;
    if (upload_) upload_->cancel();
    upload_.reset();
    outcome_.reset();
    for (size_t i = at_; i < entries_.size(); i++) entries_[i].result = "skipped: cancelled";
    nodesNode_->changed();
    step_ = Step::Idle;
    progress_ = 0;
    progressNode_->changed();
    setState("cancelled");
}

void Firmware::PeerUpdates::setState(std::string text) {
    if (text == state_) return;
    state_ = std::move(text);
    stateNode_->changed();
}

void Firmware::PeerUpdates::finish(Entry& e, std::string result) {
    e.result = std::move(result);
    nodesNode_->changed();
    at_++;
    step_ = Step::Next;
    if (progress_) {
        progress_ = 0;
        progressNode_->changed();
    }
}

// Sends only to the same firmware: the same project and variant, so an
// image never lands on a node running another firmware, nor on another
// build of this one (a profile, a board), and only to an older version.
// A node too old to say its variant is sent to only when asked for by name.
void Firmware::PeerUpdates::decide(Entry& e, Status s, JsonVariantConst body) {
    if (s != Status::Ok) {
        const char* why = body["message"] | tesser::toString(s);
        finish(e, std::string("skipped: couldn't read its firmware (") + why + ")");
        return;
    }
    const BootInfo& info = fw_.dev_.info();
    e.project = body["project"] | "";
    e.version = body["version"] | "";
    const char* variant = body["variant"] | "";
    if (e.project != info.project) {
        finish(e, "skipped: another firmware");
        return;
    }
    if (variant[0] && fw_.variant_ != variant) {
        finish(e, std::string("skipped: another variant (") + variant + ")");
        return;
    }
    if (!variant[0] && !named_) {
        finish(e, "skipped: too old to say its variant; update it by name");
        return;
    }
    bool ok = false;
    int order = compareVersions(e.version.c_str(), fw_.dev_.version().c_str(), &ok);
    if (ok ? order >= 0 : e.version == fw_.dev_.version()) {
        finish(e, ok && order > 0 ? "skipped: newer" : "skipped: up to date");
        return;
    }
    e.result = "sending";
    nodesNode_->changed();
    auto outcome = std::make_shared<Outcome>();
    outcome_ = outcome;
    upload_.reset(new tesser::Upload(fw_.dev_.api()));
    Ota* ota = fw_.ota_;
    tesser::UploadOptions options;
    options.filename = "firmware.bin";
    bool started = upload_->start(
        "/peers/" + e.node + "/sys/firmware/image", size_,
        [ota](uint64_t offset, uint8_t* buf, size_t cap) {
            return offset > UINT32_MAX ? -1 : ota->readRunning(static_cast<uint32_t>(offset), buf, cap);
        },
        [outcome](Status st, JsonVariantConst reply) {
            outcome->status = st;
            if (st != Status::Ok) outcome->message = reply["message"] | tesser::toString(st);
            outcome->done.store(true, std::memory_order_release);
        },
        options);
    if (!started) {
        upload_.reset();
        outcome_.reset();
        finish(e, "failed: the upload didn't start");
        return;
    }
    step_ = Step::Sending;
}

void Firmware::PeerUpdates::tick(uint32_t nowMs) {
    (void)nowMs;
    if (step_ == Step::Idle) return;
    if (client_) client_->process();
    char text[96];
    switch (step_) {
        case Step::Idle:
        case Step::Reading:
            break;
        case Step::Next: {
            if (at_ >= entries_.size()) {
                size_t updated = 0, failed = 0;
                for (const Entry& e : entries_) {
                    if (e.result == "updated") updated++;
                    if (e.result.compare(0, 7, "failed:") == 0) failed++;
                }
                snprintf(text, sizeof(text), "done: %u updated, %u failed, %u skipped", static_cast<unsigned>(updated),
                         static_cast<unsigned>(failed), static_cast<unsigned>(entries_.size() - updated - failed));
                step_ = Step::Idle;
                setState(text);
                finished_->emit(text);
                return;
            }
            Entry& e = entries_[at_];
            e.result = "checking";
            nodesNode_->changed();
            snprintf(text, sizeof(text), "checking %s (%u of %u)", e.node.c_str(), static_cast<unsigned>(at_ + 1),
                     static_cast<unsigned>(entries_.size()));
            setState(text);
            step_ = Step::Reading;
            size_t at = at_;
            uint32_t round = round_;
            bool sent = client_->get("/peers/" + e.node + "/sys/firmware", [this, at, round](Status s, JsonVariantConst b) {
                if (round != round_) return;  // an answer from a cancelled round
                if (step_ != Step::Reading || at != at_) return;  // cancelled meanwhile
                decide(entries_[at_], s, b);
            });
            if (!sent) finish(e, "skipped: couldn't ask it (busy)");
            break;
        }
        case Step::Sending: {
            Entry& e = entries_[at_];
            uint64_t acked = upload_->acknowledged();
            int32_t pct = static_cast<int32_t>(size_ ? acked * 100 / size_ : 0);
            if (pct != progress_) {
                progress_ = pct;
                progressNode_->changed();
            }
            snprintf(text, sizeof(text), "sending to %s (%u of %u)", e.node.c_str(), static_cast<unsigned>(at_ + 1),
                     static_cast<unsigned>(entries_.size()));
            setState(text);
            if (!outcome_->done.load(std::memory_order_acquire)) break;
            std::shared_ptr<Outcome> o = std::move(outcome_);
            upload_.reset();
            // A last chunk whose reply was lost fails though the image went
            // in: the node's version, once it is back, tells.
            finish(e, o->status == Status::Ok ? std::string("updated") : "failed: " + o->message);
            break;
        }
    }
}

}  // namespace tesserkit
