#include "tesserkit/timeline.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <algorithm>

#include "tesser/budget.h"
#include "tesser/file.h"
#include "tesser/json_writer.h"
#include "tesser/platform.h"
#include "tesserkit/files.h"
#include "tesserkit/limits.h"
#include "tesserkit/network_clock.h"

namespace tesserkit {

TimelineReader::~TimelineReader() { close(); }

void TimelineReader::close() {
    if (file_) fclose(file_);
    file_ = nullptr;
    lines_ = 0;
    lastMs_ = 0;
    haveLast_ = false;
    atEnd_ = false;
    lineOffset_ = 0;
    index_.clear();
    error_.clear();
}

bool TimelineReader::open(const char* path) {
    close();
    if (path && (file_ = fopen(path, "r"))) return true;
    error_ = "no such file";
    return false;
}

void TimelineReader::fail(const char* what) {
    error_ = "line " + std::to_string(lines_ + 1) + ": " + what;
}

bool TimelineReader::next(Line& out) {
    if (!error_.empty() || !file_) return false;
    return readLine(out);
}

void TimelineReader::seek(uint32_t ms) {
    if (!file_ || !error_.empty()) return;
    // From the start of the file, or, once it is read through, from the
    // index's last line before ms: every line before that one is earlier
    // than ms too, while lines at ms (a time several lines share) all come
    // after it.
    size_t k = 0;  // index entries before ms
    if (atEnd_) {
        size_t hi = index_.size();
        while (k < hi) {
            size_t mid = (k + hi) / 2;
            if (index_[mid].ms < ms) k = mid + 1;
            else hi = mid;
        }
    }
    // Entry k - 1 is the start of line k * kIndexLines (lines count from 1).
    fseek(file_, k ? index_[k - 1].offset : 0, SEEK_SET);
    lines_ = k ? static_cast<unsigned>(k * kIndexLines - 1) : 0;
    lastMs_ = k ? index_[k - 1].ms : 0;
    haveLast_ = k != 0;
    unsigned before = 0;
    uint32_t beforeMs = 0;
    bool beforeHave = false;
    Line skip;
    bool found = false;
    while (true) {
        before = lines_;
        beforeMs = lastMs_;
        beforeHave = haveLast_;
        if (!readLine(skip)) break;
        if (skip.ms >= ms) {
            found = true;
            break;
        }
    }
    if (found) {
        // Back to the target's start, as if not yet read.
        fseek(file_, lineOffset_, SEEK_SET);
        lines_ = before;
        lastMs_ = beforeMs;
        haveLast_ = beforeHave;
    }
}

bool TimelineReader::readLine(Line& out) {
    lineOffset_ = ftell(file_);
    char* got = fgets(buf_, sizeof buf_, file_);
    if (!got) {
        atEnd_ = true;
        return false;  // the end of the part
    }

    size_t n = strlen(got);
    bool newline = n > 0 && got[n - 1] == '\n';
    if (newline) got[--n] = '\0';
    if (!newline && n == sizeof buf_ - 1) {
        // The buffer is full without its newline: a line that goes on,
        // unless the file ends here or only the newline is left.
        int c = getc(file_);
        if (c != EOF && c != '\n') {
            fail("too long");
            return false;
        }
    }

    if (n == 0) {
        fail("empty");
        return false;
    }

    char* sp1 = strchr(got, ' ');
    const char* timeText = got;
    if (sp1) *sp1 = '\0';
    if (!timeText[0]) {
        fail("not a time");
        return false;
    }
    uint32_t ms = 0;
    for (const char* p = timeText; *p; p++) {
        if (*p < '0' || *p > '9') {
            fail("not a time");
            return false;
        }
        if (ms > (UINT32_MAX - static_cast<unsigned>(*p - '0')) / 10) {
            fail("not a time");
            return false;
        }
        ms = ms * 10 + static_cast<uint32_t>(*p - '0');
    }

    if (!sp1) {
        fail("missing path");
        return false;
    }
    char* rest = sp1 + 1;
    char* sp2 = strchr(rest, ' ');
    if (sp2) *sp2 = '\0';
    const char* pathText = rest;
    if (!pathText[0]) {
        fail("missing path");
        return false;
    }
    if (!sp2) {
        fail("missing json");
        return false;
    }
    const char* jsonText = sp2 + 1;
    if (!jsonText[0]) {
        fail("missing json");
        return false;
    }

    // The part's times never go back (the same time is sorted too).
    if (haveLast_ && ms < lastMs_) {
        fail("time goes back");
        return false;
    }
    JsonDocument doc;
    if (tesser::parseJson(doc, jsonText)) {
        fail("not JSON");
        return false;
    }

    out.ms = ms;
    out.path = pathText;
    out.json = jsonText;
    lastMs_ = ms;
    haveLast_ = true;
    lines_++;
    // The sparse index: line kIndexLines, 2*kIndexLines, ... (a pass always
    // starts at the file's start, so lines_ is the file's line number).
    if (lines_ % kIndexLines == 0 && lines_ / kIndexLines > index_.size()) {
        index_.push_back({ms, lineOffset_});
    }
    return true;
}

void describe(tesser::Object& o, TimelinePlay& p) {
    o.value("at", p.at).annotate(TESSER_META(doc("The network time (µs) to start at; 0: now")));
    o.value("from", p.from).annotate(TESSER_META(unit("ms").doc("The position to start from")));
}

void describe(tesser::Object& o, TimelineCue& c) {
    o.value("ms", c.ms).annotate(TESSER_META(unit("ms").doc("The position to move to")));
}

namespace {

// One path is the other or below it.
bool overlaps(const std::string& a, const std::string& b) {
    const std::string& s = a.size() < b.size() ? a : b;
    const std::string& l = a.size() < b.size() ? b : a;
    return l.compare(0, s.size(), s) == 0 && (l.size() == s.size() || l[s.size()] == '/' || s == "/");
}

// Objects merge, anything else replaces, as TesserAPI's streams do.
void merge(JsonVariant dst, JsonVariantConst patch) {
    if (!patch.is<JsonObjectConst>() || !dst.is<JsonObject>()) {
        dst.set(patch);
        return;
    }
    for (JsonPairConst kv : patch.as<JsonObjectConst>()) {
        JsonVariant child = dst[kv.key()];
        if (child.isNull()) child = dst[kv.key()].to<JsonVariant>();
        merge(child, kv.value());
    }
}

}  // namespace

// An upload to /<name>/content: Files' own (a temporary file, which takes
// the part's place once whole), its CRC-32 taken on the way.
class PartSink : public tesser::FileSink {
public:
    PartSink(Timeline& part, std::unique_ptr<tesser::FileSink> file) : part_(part), file_(std::move(file)) {}
    tesser::Check write(const uint8_t* data, size_t len) override {
        crc_ = tesser::detail::crc32(data, len, crc_);
        return file_->write(data, len);
    }
    tesser::Check finish(tesser::JsonWriter& reply) override {
        tesser::Lock lock(part_.dev_.api());
        // Played since the upload began: the reader has the old file open,
        // which LittleFS won't replace.
        if (part_.active() || part_.playPending_) return tesser::Check::fail(tesser::Status::NotAllowed, "playing");
        part_.reader_.close();
        tesser::Check c = file_->finish(reply);
        if (!c.isOk()) return c;
        part_.crc_ = crc_;
        part_.crcNode_->changed();
        return c;
    }

private:
    Timeline& part_;
    std::unique_ptr<tesser::FileSink> file_;
    uint32_t crc_ = 0;
};

std::unique_ptr<tesser::FileSink> Timeline::openContent(tesser::FileRequest& r) {
    Files* files = dev_.files();
    if (!files) {
        r.refuse(tesser::Status::NotAllowed, "no filesystem");
        return nullptr;
    }
    if (active() || playPending_) {
        r.refuse(tesser::Status::NotAllowed, "playing");
        return nullptr;
    }
    size_t slash = file_.rfind('/');
    if (slash != std::string::npos && slash > 0) files->mkdir(file_.substr(0, slash));
    // No room for both: the old part, about to be replaced, goes first.
    std::string old = files->path(file_);
    struct stat st;
    if (r.size > files->roomBytes() && !old.empty() && stat(old.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
        r.size <= files->roomBytes() + static_cast<uint64_t>(st.st_size)) {
        reader_.close();
        files->remove(file_);
        crc_ = 0;
        crcNode_->changed();
    }
    auto sink = files->sink(file_, r);
    if (!sink) return nullptr;
    return std::unique_ptr<tesser::FileSink>(new PartSink(*this, std::move(sink)));
}

void Timeline::attach(tesser::Object& sys) {
    (void)sys;  // the application's: at the root, beside its own tree
    describe(dev_.api().object(name()));
}

void Timeline::describe(tesser::Object& o) {
    o.annotate(TESSER_META(label("Timeline").doc("A node's part, played on network time").ui("icon", "play")));
    o.value("file", [this] { return file_; },
            [this](const std::string& path) {
                if (path == file_) return;
                file_ = path;
                crc_ = 0;  // another file's
                if (crcNode_) crcNode_->changed();
            })
        .validate(limits::atMost<limits::kPath>)
        .annotate(TESSER_META(
            label("Part file")
            .doc("The part's file, a path on Files: one write per line, \"<ms> <path> <json>\", sorted by time")))
        .writeAccess(tesser::Access::Admin)
        .persist();
    o.file("content")
        .upload([this](tesser::FileRequest& r) { return openContent(r); })
        .download([this](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSource> {
            if (Files* files = dev_.files()) return files->source(file_, r);
            r.refuse(tesser::Status::NotAllowed, "no filesystem");
            return nullptr;
        })
        .contentType("text/plain")
        .readAccess(tesser::Access::Admin)
        .writeAccess(tesser::Access::Admin)
        .annotate(TESSER_META(
            label("Part")
            .doc("The part's file itself: an upload replaces it once complete; refused while it plays")));
    crcNode_ = &o.value("crc", crc_)
                    .readOnly()
                    .persist()
                    .backup(false)
                    .annotate(TESSER_META(
                        ui("advanced")
                        .doc("The CRC-32 of the last part uploaded to content, 0 for none: whether the node has a "
                             "part, without sending it")));
    o.value("loop", loop_)
        .annotate(TESSER_META(
            label("Loop")
            .doc("Play the part again from its start when it ends, at its last line's time")))
        .writeAccess(tesser::Access::Admin)
        .persist();
    o.value("resume", resume_)
        .annotate(TESSER_META(
            label("Resume after a restart")
            .doc("A part that was playing when this node restarted goes on, where network time has it by then")))
        .writeAccess(tesser::Access::Admin)
        .persist();
    playNode_ = &o.action("play", [this](const TimelinePlay& a) { return requestPlay(a); })
                     .annotate(TESSER_META(
                         label("Play")
                         .doc("Play the part from a network time (0: now) and a position")))
                     .writeAccess(tesser::Access::User);
    o.action("stop", [this] { return requestStop(); })
        .annotate(TESSER_META(label("Stop").doc("Stop the part, and drop its writes that wait for their time")))
        .writeAccess(tesser::Access::User);
    o.action("cue", [this](const TimelineCue& c) { return requestCue(c); })
        .annotate(TESSER_META(label("Cue").doc("Move the position while playing; the part goes on from there")))
        .writeAccess(tesser::Access::User);
    o.value("state", [this] { return stateName(); }).annotate(TESSER_META(label("State"))).watch();
    o.value("position", [this] { return positionMs_; }).annotate(TESSER_META(unit("ms").label("Position"))).watch();
    o.value("length", [this] { return lengthMs_; })
        .annotate(TESSER_META(
            unit("ms")
            .label("Length")
            .doc("The part's length, its last line's time, once it is read through")));
    o.value("startedAt", [this] { return startedAt_; })
        .annotate(TESSER_META(
            unit("µs")
            .label("Started at")
            .doc("The network time the part began, or was last moved by a cue")));
    o.value("missed", [this] { return missed_; })
        .annotate(TESSER_META(
            label("Missed")
            .doc("Lines not applied at their time: only the last value of each path was, afterwards")))
        .watch();
    o.value("error", [this] { return error_; }).annotate(TESSER_META(label("Error"))).watch();
    // What a restart goes on from: the start, the position there and the
    // device that asked for it. This node's own: not in its backups.
    sessionNode_ = &o.value("session", session_)
                        .readOnly()
                        .persist()
                        .backup(false)
                        .readAccess(tesser::Access::Admin)
                        .annotate(TESSER_META(ui("hidden")));
}

void Timeline::start() {
    // Admin, as the Sequencer's client: the part's writes run with full
    // access — a part may set anything its author could.
    client_.reset(new tesser::LocalClient(dev_.api()));
    // Its file is gone (the filesystem erased): so is what it was.
    if (crc_ && dev_.files()) {
        struct stat st;
        std::string path = dev_.files()->path(file_);
        if (path.empty() || stat(path.c_str(), &st) != 0) crc_ = 0;
    }
    // The play is its writer's: when that device is lost, the application
    // calls writerLost() (§5.27), which releases what the part wrote, and
    // ends the part here so nothing is written after.
    dev_.api().trackWriter(*playNode_, [this](tesser::Node&, tesser::PeerLoss reason) {
        if (!playPending_ && !active()) return;
        tesser::logWarning("tesserkit: %s: stopped, the device that started it is gone (%s)", name(),
                           tesser::toString(reason));
        requestStop();
    });
    resumePending_ = resume_ && !session_.empty();
    resumeSinceMs_ = dev_.loopMs();
    resumeSeen_ = resume_;
}

uint64_t Timeline::networkNow() const {
    NetworkClock* clock = dev_.networkClock();
    return clock ? clock->networkTimeUs() : dev_.core().uptimeMs() * 1000;
}

void Timeline::tick(uint32_t nowMs) {
    NetworkClock* clock = dev_.networkClock();
    nowUs_ = networkNow();

    int64_t offset = clock ? (int64_t)nowUs_ - clock->localTimeUs(nowUs_) : 0;
    int64_t step = offset - offsetUs_;
    offsetUs_ = offset;
    if (step > kTimeStepUs || step < -kTimeStepUs) {
        timeStepped(step);
        resumeCheck_ = true;
    }

    if (resumePending_ && (!clock || clock->timeSynced())) resumeSession(nowMs);

    // Requests from the actions. A stop dropped the plays and cues before it
    // when it was made: those here came after.
    if (stopPending_) {
        stopPending_ = false;
        endPart();
    }
    if (playPending_) {
        playPending_ = false;
        cuePending_ = false;
        beginPlay();
    }
    if (cuePending_) {
        cuePending_ = false;
        if (mode_ == Mode::Playing) {
            baseAtUs_ = cueAtUs_;
            baseMs_ = cueMs_;
            startedAt_ = cueAtUs_;
            startedFromMs_ = cueMs_;
            reader_.seek(cueMs_);
            haveHeld_ = false;  // the line held is behind the cue
            atEnd_ = false;
            joining_ = true;
            clearFold();
            saveSession();
        }
    }
    if (resume_ != resumeSeen_) {
        resumeSeen_ = resume_;
        saveSession();
    }
    // Replies that came after their write was sent: a remote path's (§5.19).
    if (client_) client_->process();
    if (!active()) return;

    // The window fills before the start too, so the first lines are queued
    // ahead of their time, not at it.
    if (joining_) {
        join();
    } else {
        advance();
        // Late lines (the device's task was held): caught up with at once.
        if (joining_ && active()) join();
    }
    if (!active()) return;  // a fault took over
    if (mode_ == Mode::Waiting && nowUs_ >= startedAt_) mode_ = Mode::Playing;
    if (mode_ != Mode::Playing || joining_) return;
    positionMs_ = positionNow();
    if (atEnd_ && nowUs_ >= endUs_) {
        reader_.close();
        mode_ = Mode::Ended;
        positionMs_ = lengthMs_;
        saveSession();
    }
}

uint32_t Timeline::positionNow() const {
    uint64_t pos;
    if (nowUs_ >= baseAtUs_) {
        pos = (uint64_t)baseMs_ + (nowUs_ - baseAtUs_) / 1000;
        if (atEnd_ && pos > lengthMs_) pos = lengthMs_;
    } else if (lengthMs_ && baseMs_ == 0) {
        // The reading is a pass of the loop ahead, or several of a short one.
        uint64_t left = (baseAtUs_ - nowUs_ + 999) / 1000 % lengthMs_;
        pos = left ? lengthMs_ - left : 0;
    } else {
        pos = baseMs_;
    }
    return pos > UINT32_MAX ? UINT32_MAX : (uint32_t)pos;
}

tesser::Check Timeline::requestPlay(const TimelinePlay& p) {
    NetworkClock* clock = dev_.networkClock();
    if (clock && !clock->timeSynced()) {
        // A part plays on network time: before the clock is synchronized
        // there is none to play on (§5.26's timed writes are refused then).
        failed("clock not synchronized");
        return tesser::Check::fail(tesser::Status::NotAllowed, "clock not synchronized");
    }
    uint64_t at = p.at;
    if (at == 0) {
        // Now: the clock's network time plus the window's lead, so the
        // first line is queued ahead of the clock and is not late.
        at = networkNow() + (uint64_t)kWindowLeadMs * 1000;
    }
    playAtUs_ = at;
    playFromMs_ = p.from;
    // The part is the asking device's until another one plays it, or this
    // node's own when it has none (its page, its serial line).
    playDevice_ = tesser::PeerAddress();
    if (const tesser::Client* c = dev_.api().currentClient()) {
        playDevice_ = tesser::PeerAddress::fromBytes(c->device, c->deviceLength);
    }
    dev_.api().wrote(*playNode_);
    playPending_ = true;
    resumePending_ = false;
    return tesser::Check::ok();
}

tesser::Check Timeline::requestStop() {
    // Its writes now, rather than at the next period: none is applied once
    // the stop is answered.
    dropQueued();
    playPending_ = false;
    cuePending_ = false;
    resumePending_ = false;
    stopPending_ = true;
    return tesser::Check::ok();
}

tesser::Check Timeline::requestCue(const TimelineCue& c) {
    if (mode_ != Mode::Playing) return tesser::Check::fail(tesser::Status::NotAllowed, "not playing");
    dropQueued();
    // The time it was asked at, not the period's that applies it: nodes cued
    // together by a timed write stay together.
    cueAtUs_ = networkNow();
    cueMs_ = c.ms;
    cuePending_ = true;
    return tesser::Check::ok();
}

void Timeline::dropQueued() {
    NetworkClock* clock = dev_.networkClock();
    if (clock && client_) clock->drop(client_->id());
    pendingCount_ = 0;
}

void Timeline::beginPlay() {
    dropQueued();  // of the part it takes over from
    // A path on Files, below its root; without Files, the path as it is.
    std::string path = file_;
    if (Files* files = dev_.files()) path = files->root() + file_;
    if (!reader_.open(path.c_str())) {
        failed(reader_.error());
        return;
    }
    client_->setDevice(playDevice_);
    mode_ = playAtUs_ > nowUs_ ? Mode::Waiting : Mode::Playing;
    startedAt_ = playAtUs_;
    startedFromMs_ = playFromMs_;
    baseAtUs_ = playAtUs_;
    baseMs_ = playFromMs_;
    positionMs_ = playFromMs_;
    reader_.seek(playFromMs_);
    lengthMs_ = 0;
    atEnd_ = false;
    haveHeld_ = false;
    missed_ = 0;
    error_.clear();
    joining_ = true;  // a start that is past: caught up with
    clearFold();
    saveSession();
}

void Timeline::endPart() {
    if (active() || mode_ == Mode::Ended) mode_ = Mode::Idle;
    reader_.close();
    atEnd_ = false;
    haveHeld_ = false;
    joining_ = false;
    clearFold();
    saveSession();
}

void Timeline::failed(const std::string& error) {
    error_ = error;  // before close(): it may be the reader's own
    mode_ = Mode::Error;
    reader_.close();  // LittleFS refuses to replace a file that is open
    haveHeld_ = false;
    joining_ = false;
    saveSession();
    tesser::logWarning("tesserkit: %s: %s", name(), error_.c_str());
}

void Timeline::timeStepped(int64_t stepUs) {
    if (!active()) return;
    // The writes the clock holds are at the device's own times: they stay
    // right, and so does the window's count.
    for (size_t i = 0; i < pendingCount_; i++) pending_[i] += (uint64_t)stepUs;
    if (mode_ == Mode::Playing) {
        // From the position it is at: the part's start may be before the new
        // time's own.
        uint64_t before = nowUs_ - (uint64_t)stepUs;
        uint64_t elapsedMs = before > baseAtUs_ ? (before - baseAtUs_) / 1000 : 0;
        baseMs_ += (uint32_t)elapsedMs;
        baseAtUs_ += elapsedMs * 1000;
    }
    baseAtUs_ += (uint64_t)stepUs;
    endUs_ += (uint64_t)stepUs;
    if (mode_ == Mode::Playing) {
        startedAt_ = nowUs_;
        startedFromMs_ = positionNow();
    } else {
        int64_t started = (int64_t)startedAt_ + stepUs;
        startedAt_ = started > 0 ? (uint64_t)started : 0;
    }
    saveSession();
}

// ---- after a restart --------------------------------------------------------

void Timeline::saveSession() {
    std::string s;
    if (resume_ && active()) {
        char text[64];
        snprintf(text, sizeof text, "%" PRIu64 " %" PRIu32 " ", startedAt_, startedFromMs_);
        s = text;
        for (uint8_t i = 0; i < playDevice_.length; i++) {
            snprintf(text, sizeof text, "%02x", static_cast<unsigned>(playDevice_.bytes[i]));
            s += text;
        }
    }
    if (s == session_) return;
    session_ = std::move(s);
    sessionNode_->changed();
}

void Timeline::resumeSession(uint32_t nowMs) {
    if (!resumeCheck_) {
        if (nowMs - resumeSinceMs_ < kResumeWaitMs) return;
        resumePending_ = false;
        tesser::logWarning("tesserkit: %s: not resumed, network time has begun again", name());
        saveSession();
        return;
    }
    resumeCheck_ = false;
    char* end = nullptr;
    TimelinePlay p;
    p.at = strtoull(session_.c_str(), &end, 10);
    p.from = static_cast<uint32_t>(strtoul(end, &end, 10));
    // A start still to come is another network time's. This node may be on
    // its own time until it hears the others (it elects itself meanwhile):
    // looked at again when network time changes, for a while. Never when it
    // merely gets there: after a power cut, with network time begun again
    // from 0, that would start the part by itself.
    if (p.at == 0 || p.at > nowUs_) return;
    resumePending_ = false;
    // Played for the device that had asked for it, as it did.
    tesser::PeerAddress device;
    while (*end == ' ') end++;
    if (strlen(end) == 2 * sizeof device.bytes) {
        for (uint8_t& b : device.bytes) {
            const char hex[3] = {end[0], end[1], '\0'};
            b = static_cast<uint8_t>(strtoul(hex, nullptr, 16));
            end += 2;
        }
        device.length = sizeof device.bytes;
    }
    char body[64];
    snprintf(body, sizeof body, "{\"at\":%" PRIu64 ",\"from\":%" PRIu32 "}", p.at, p.from);
    client_->setDevice(device);
    client_->set(std::string("/") + name() + "/play", body);
}

// ---- reading on -------------------------------------------------------------

uint64_t Timeline::lineAtUs(uint32_t ms) const {
    int64_t at = (int64_t)baseAtUs_ + ((int64_t)ms - (int64_t)baseMs_) * 1000;
    return at > 0 ? (uint64_t)at : 0;
}

bool Timeline::readHeld() {
    while (!haveHeld_) {
        if (atEnd_) return false;
        if (reader_.next(held_)) {
            haveHeld_ = true;
            break;
        }
        if (!reader_.error().empty()) {
            failed(reader_.error());
            return false;
        }
        endOfPass();
    }
    return true;
}

void Timeline::endOfPass() {
    lengthMs_ = reader_.length();
    // Its last line's time; a start or a cue beyond it ends there and then.
    uint64_t end = lengthMs_ > baseMs_ ? lineAtUs(lengthMs_) : baseAtUs_;
    if (!loop_ || lengthMs_ == 0) {
        atEnd_ = true;
        endUs_ = end;
        return;
    }
    // Again from 0 at that time, on network time: no loop adds its own delay
    // to the next. Once a whole pass is folded, those after it change
    // nothing: a node that joins hours into a loop skips to the last.
    uint64_t passUs = (uint64_t)lengthMs_ * 1000;
    uint64_t now = networkNow();
    if (joining_ && baseMs_ == 0 && now > end) end += (now - end) / passUs * passUs;
    baseAtUs_ = end;
    baseMs_ = 0;
    reader_.seek(0);
}

void Timeline::advance() {
    // What the clock has passed is no longer ahead of it: those writes are
    // applied or dropped, and free the window's room. The entries are not in
    // time order after a jump, so all of them are looked at, not just the
    // first: the count only ever overestimates what waits, which is safe.
    // One beyond the lead was queued before network time went back (its
    // reference restarted): kept, it would hold the window for as long.
    const uint64_t leadUs = nowUs_ + (uint64_t)kWindowLeadMs * 1000;
    size_t n = 0;
    for (size_t i = 0; i < pendingCount_; i++) {
        if (nowUs_ < pending_[i] && pending_[i] <= leadUs) pending_[n++] = pending_[i];
    }
    pendingCount_ = n;

    while (readHeld()) {
        uint64_t atUs = lineAtUs(held_.ms);
        if (atUs > leadUs) return;                   // beyond the window
        if (pendingCount_ >= kWindowWrites) return;  // the window is full
        switch (send(held_.path, held_.json, atUs)) {
            case Sent::Done:
                pending_[pendingCount_++] = atUs;
                haveHeld_ = false;
                break;
            case Sent::Late:
                // Its time passed before it was queued: this line and any
                // others behind are caught up with.
                joining_ = true;
                return;
            case Sent::Busy: return;  // the clock's queue is full: the line waits, held
            case Sent::Failed: return;
        }
    }
}

void Timeline::join() {
    const uint64_t since = dev_.core().uptimeMs();
    while (readHeld()) {
        if (lineAtUs(held_.ms) > networkNow() + kJoinMarginUs) break;
        if (!foldHeld()) return;  // a fault
        haveHeld_ = false;
        missed_++;
        // A long part: the rest in the next periods, the device's other
        // services and the API's clients between them.
        if (dev_.core().uptimeMs() - since >= kJoinSliceMs) return;
    }
    if (!active()) return;  // a line's fault
    joining_ = false;
    // The lines ahead first, so none of them passes its time while the
    // folded ones are applied. The clock can't apply one before those: this
    // task holds the API lock.
    nowUs_ = networkNow();
    advance();
    applyFold();
}

bool Timeline::foldHeld() {
    std::string path = held_.path;
    JsonDocument body;
    // The reader checked it; it fails only for want of memory.
    bool ok = !tesser::parseJson(body, held_.json);
    size_t bytes = path.size() + strlen(held_.json) + kFoldOverhead;
    if (fold_.size() >= kFoldPaths || foldBytes_ + bytes > kFoldBytes) {
        // More than it keeps: those so far, then the rest. Outputs pass
        // through a few more values, and end the same.
        applyFold();
        if (!active()) return false;
    }
    tesser::Reservation held = tesser::reserveBytes(bytes + (fold_.size() + 8) * sizeof(Fold), true,
                                                    tesser::mallocPool(bytes));
    if (!ok || !held) {
        failed("not enough memory");
        return false;
    }
    // On top of the path's last value, as a stream merges (objects merge),
    // and in its last line's place among the others: a "stop" between two
    // speeds must not end after the second. Not across a write above or
    // below it, whose order with both matters.
    for (size_t i = fold_.size(); i-- > 0;) {
        if (fold_[i].path == path) {
            const tesser::Node* node = findNode(dev_.api(), path);
            if (!node || node->type() != tesser::NodeType::Action) {  // an action's argument is whole
                merge(fold_[i].body.as<JsonVariant>(), body.as<JsonVariantConst>());
                body = std::move(fold_[i].body);
            }
            fold_.erase(fold_.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
        if (overlaps(fold_[i].path, path)) break;
    }
    if (fold_.size() == fold_.capacity()) fold_.reserve(fold_.size() + 8);
    fold_.push_back(Fold{std::move(path), std::move(body)});
    foldBytes_ += bytes;
    return true;
}

void Timeline::applyFold() {
    std::vector<Fold> fold;
    fold.swap(fold_);
    foldBytes_ = 0;
    std::string json;
    for (Fold& f : fold) {
        json.clear();
        serializeJson(f.body, json);
        if (send(f.path.c_str(), json.c_str(), 0) == Sent::Failed) return;
    }
}

void Timeline::clearFold() {
    std::vector<Fold>().swap(fold_);
    foldBytes_ = 0;
}

Timeline::Sent Timeline::send(const char* path, const char* json, uint64_t atUs) {
    tesser::Query q;
    q.at = atUs;
    q.persist = false;  // as the Sequencer's steps: the part drives the tree, it doesn't rewrite it
    // The reply usually comes within set() and process() below: the clock
    // decides at once. A remote path's (/peers/...) comes later, in a later
    // period's process(), so the callback keeps nothing of this frame: it
    // fills the members while this write is the one being decided, and
    // otherwise only counts a late drop.
    const uint32_t gen = ++sendGen_;
    replied_ = false;
    if (!client_->set(path, json,
                      [this, gen](tesser::Status st, JsonVariantConst body) {
                          if (gen != sendGen_ || replied_) {
                              if (st == tesser::Status::Timeout) missed_++;
                              return;
                          }
                          replied_ = true;
                          got_ = st;
                          why_.clear();
                          if (st != tesser::Status::Ok && st != tesser::Status::Busy && st != tesser::Status::Timeout) {
                              why_ = tesser::toString(st);
                              if (const char* m = body["message"]) why_ = why_ + ": " + m;
                          }
                      },
                      q)) {
        failed("not sent");
        return Sent::Failed;
    }
    client_->process();
    if (!replied_) {
        // Decided later (a remote path): the line counts as queued, and a
        // late drop is counted when its reply comes.
        sendGen_++;  // its reply is no longer this write's decision
        return Sent::Done;
    }
    switch (got_) {
        case tesser::Status::Ok: return Sent::Done;
        case tesser::Status::Timeout: return Sent::Late;
        case tesser::Status::Busy: return Sent::Busy;
        case tesser::Status::NotAllowed:
            // No clock in the firmware, or it is not synchronized: a timed
            // write is refused before it (§5.26).
            if (atUs) {
                failed("clock not synchronized");
                return Sent::Failed;
            }
            break;
        default: break;
    }
    // The write was refused for its own sake: a path the tree hasn't, a
    // value it refuses.
    failed(why_.empty() ? tesser::toString(got_) : why_);
    return Sent::Failed;
}

std::string Timeline::stateName() const {
    switch (mode_) {
        case Mode::Idle: return "idle";
        case Mode::Waiting: return "waiting";
        case Mode::Playing: return "playing";
        case Mode::Ended: return "ended";
        case Mode::Error: return "error";
    }
    return "idle";
}

}  // namespace tesserkit
