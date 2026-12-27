#include "tesserkit/timeline.h"

#include <stdio.h>
#include <string.h>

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
    o.value("at", p.at).doc("The network time (µs) to start at; 0: now");
    o.value("from", p.from).unit("ms").doc("The position to start from");
}

void describe(tesser::Object& o, TimelineCue& c) {
    o.value("ms", c.ms).unit("ms").doc("The position to move to");
}

void Timeline::attach(tesser::Object& sys) {
    (void)sys;  // the application's: at the root, beside its own tree
    describe(dev_.api().object(name()));
}

void Timeline::describe(tesser::Object& o) {
    o.label("Timeline")
        .doc("A node's part, played on network time")
        .ui("icon", "play");
    o.value("file", file_)
        .validate(limits::atMost<limits::kPath>)
        .label("Part file")
        .doc("The part's file, a path on Files: one write per line, \"<ms> <path> <json>\", sorted by time")
        .writeAccess(tesser::Access::Admin)
        .persist();
    o.value("loop", loop_)
        .label("Loop")
        .doc("Play the part again from its start when it ends (looping on network time is later)")
        .writeAccess(tesser::Access::Admin)
        .persist();
    o.action("play", [this](const TimelinePlay& a) { return requestPlay(a); })
        .label("Play")
        .doc("Play the part from a network time (0: now) and a position")
        .writeAccess(tesser::Access::User);
    o.action("stop", [this] { return requestStop(); })
        .label("Stop")
        .doc("Stop the part; what the clock holds goes on until its time")
        .writeAccess(tesser::Access::User);
    o.action("cue", [this](const TimelineCue& c) { return requestCue(c); })
        .label("Cue")
        .doc("Move the position while playing; the part goes on from there")
        .writeAccess(tesser::Access::User);
    o.value("state", [this] { return stateName(); }).label("State").watch();
    o.value("position", [this] { return positionMs_; }).unit("ms").label("Position").watch();
    o.value("length", [this] { return lengthMs_; })
        .unit("ms")
        .label("Length")
        .doc("The part's length, its last line's time, once it is read through");
    o.value("startedAt", [this] { return startedAt_; })
        .unit("µs")
        .label("Started at")
        .doc("The network time the part began");
    o.value("missed", [this] { return missed_; })
        .label("Missed")
        .doc("Lines the clock dropped as late")
        .watch();
    o.value("error", [this] { return error_; }).label("Error").watch();
}

void Timeline::start() {
    // Admin, as the Sequencer's client: the part's writes run with full
    // access — a part may set anything its author could.
    client_.reset(new tesser::LocalClient(dev_.api()));
}

void Timeline::tick(uint32_t nowMs) {
    NetworkClock* clock = dev_.networkClock();
    nowUs_ = clock ? clock->networkTimeUs() : (uint64_t)nowMs * 1000;

    int64_t offset = clock ? (int64_t)nowUs_ - clock->localTimeUs(nowUs_) : 0;
    int64_t step = offset - offsetUs_;
    offsetUs_ = offset;
    if (step > kTimeStepUs || step < -kTimeStepUs) timeStepped(step);

    // Requests from the actions, in order: a stop cancels what is pending
    // and ends a part; a play takes over; a cue moves a playing part.
    if (stopPending_) {
        stopPending_ = false;
        playPending_ = false;
        cuePending_ = false;
        endPart();
    }
    if (playPending_) {
        playPending_ = false;
        beginPlay(playAtUs_, playFromMs_);
    }
    if (cuePending_) {
        cuePending_ = false;
        if (mode_ == Mode::Playing) {
            baseAtUs_ = nowUs_;
            baseMs_ = cueMs_;
            positionMs_ = cueMs_;
            reader_.seek(cueMs_);
            haveHeld_ = false;  // the line held is behind the cue
            atEnd_ = false;
            lengthMs_ = 0;  // read through again from there
        }
    }
    // Replies that came after their write was sent: a remote path's (§5.19).
    if (client_) client_->process();
    if (mode_ == Mode::Waiting) {
        // The window fills before the start, so the first lines are queued
        // ahead of their time, not at it.
        advance();
        if (mode_ != Mode::Waiting) return;  // a fault took over
        if (nowUs_ >= baseAtUs_) mode_ = Mode::Playing;
    }
    if (mode_ == Mode::Playing) {
        advance();
        if (mode_ != Mode::Playing) return;  // a fault took over
        uint64_t elapsed = nowUs_ >= baseAtUs_ ? (nowUs_ - baseAtUs_) / 1000 : 0;
        uint64_t pos = (uint64_t)baseMs_ + elapsed;
        if (atEnd_ && pos > lengthMs_) pos = lengthMs_;
        positionMs_ = pos > UINT32_MAX ? UINT32_MAX : (uint32_t)pos;
        if (atEnd_ && nowUs_ >= endUs_) {
            reader_.close();
            mode_ = Mode::Ended;
            positionMs_ = lengthMs_;
        }
    }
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
        at = (clock ? clock->networkTimeUs() : 0) + (uint64_t)kWindowLeadMs * 1000;
    }
    playAtUs_ = at;
    playFromMs_ = p.from;
    playPending_ = true;
    return tesser::Check::ok();
}

tesser::Check Timeline::requestStop() {
    stopPending_ = true;
    return tesser::Check::ok();
}

tesser::Check Timeline::requestCue(const TimelineCue& c) {
    if (mode_ != Mode::Playing) return tesser::Check::fail(tesser::Status::NotAllowed, "not playing");
    cueMs_ = c.ms;
    cuePending_ = true;
    return tesser::Check::ok();
}

bool Timeline::beginPlay(uint64_t at, uint32_t from) {
    // A path on Files, below its root; without Files, the path as it is.
    std::string path = file_;
    if (Files* files = dev_.files()) path = files->root() + file_;
    if (!reader_.open(path.c_str())) {
        failed(reader_.error());
        return false;
    }
    uint64_t startAt = at;
    uint32_t startMs = from;
    if (at > nowUs_) {
        // Waits for its start: the part begins at `at`, from `from`.
        mode_ = Mode::Waiting;
        startedAt_ = at;
    } else {
        // At now or past: it starts from the position network time gives.
        // Folding the lines behind it into their last value is later.
        startAt = nowUs_;
        uint64_t pos = (uint64_t)from + (nowUs_ - at) / 1000;
        startMs = pos > UINT32_MAX ? UINT32_MAX : (uint32_t)pos;
        mode_ = Mode::Playing;
        startedAt_ = nowUs_;
    }
    baseAtUs_ = startAt;
    baseMs_ = startMs;
    positionMs_ = startMs;
    reader_.seek(startMs);
    lengthMs_ = 0;
    atEnd_ = false;
    haveHeld_ = false;
    missed_ = 0;
    error_.clear();
    return true;
}

void Timeline::endPart() {
    mode_ = Mode::Idle;
    reader_.close();
    atEnd_ = false;
    haveHeld_ = false;
}

void Timeline::failed(const std::string& error) {
    error_ = error;  // before close(): it may be the reader's own
    mode_ = Mode::Error;
    reader_.close();  // LittleFS refuses to replace a file that is open
    haveHeld_ = false;
    tesser::logWarning("tesserkit: %s: %s", name(), error_.c_str());
}

void Timeline::timeStepped(int64_t stepUs) {
    if (mode_ != Mode::Waiting && mode_ != Mode::Playing) return;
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
    int64_t started = (int64_t)startedAt_ + stepUs;
    startedAt_ = started > 0 ? (uint64_t)started : 0;
}

uint64_t Timeline::lineAtUs(uint32_t ms) const {
    int64_t rest = (int64_t)ms - (int64_t)baseMs_;
    return rest >= 0 ? baseAtUs_ + (uint64_t)rest * 1000 : baseAtUs_ - (uint64_t)(-rest) * 1000;
}

void Timeline::advance() {
    // What the clock has passed is no longer ahead of it: those writes are
    // applied or dropped, and free the window's room. The entries are not in
    // time order after a cue, so all of them are looked at, not just the
    // first: the count only ever overestimates what waits, which is safe.
    // One beyond the lead was queued before network time went back (its
    // reference restarted): kept, it would hold the window for as long.
    const uint64_t leadUs = nowUs_ + (uint64_t)kWindowLeadMs * 1000;
    size_t n = 0;
    for (size_t i = 0; i < pendingCount_; i++) {
        if (nowUs_ < pending_[i] && pending_[i] <= leadUs) pending_[n++] = pending_[i];
    }
    pendingCount_ = n;

    for (;;) {
        if (!haveHeld_) {
            if (!reader_.next(held_)) {
                if (!reader_.error().empty()) {
                    failed(reader_.error());
                    return;
                }
                // The end of the part: its length is known from here, and
                // the last line's network time is when it ends.
                atEnd_ = true;
                lengthMs_ = reader_.length();
                int64_t rest = (int64_t)lengthMs_ - (int64_t)baseMs_;
                endUs_ = rest > 0 ? baseAtUs_ + (uint64_t)rest * 1000 : baseAtUs_;
                return;
            }
            haveHeld_ = true;
        }
        uint64_t atUs = lineAtUs(held_.ms);
        if (atUs > leadUs) return;  // beyond the window
        if (pendingCount_ >= kWindowWrites) return;                  // the window is full
        if (!queueHeld()) return;  // the clock's queue is full: next period; or a fault
    }
}

bool Timeline::queueHeld() {
    tesser::Query q;
    q.at = lineAtUs(held_.ms);
    q.persist = false;  // as the Sequencer's steps: the part drives the tree, it doesn't rewrite it
    // The reply usually comes within set() and process() below: the clock
    // decides at once. A remote path's (/peers/...) comes later, in a later
    // period's process(), so the callback keeps nothing of this frame: it
    // fills the members while this write is the one being decided, and
    // otherwise only counts a late drop.
    const uint32_t gen = ++sendGen_;
    replied_ = false;
    if (!client_->set(held_.path, held_.json,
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
        return false;
    }
    client_->process();
    if (!replied_) {
        // Decided later (a remote path): the line counts as queued, and a
        // late drop is counted when its reply comes.
        sendGen_++;  // its reply is no longer this write's decision
        pending_[pendingCount_++] = q.at;
        haveHeld_ = false;
        return true;
    }
    switch (got_) {
        case tesser::Status::Ok:
            pending_[pendingCount_++] = q.at;
            haveHeld_ = false;
            return true;
        case tesser::Status::Timeout:
            // The clock dropped it as late: its time passed before it was
            // queued, a task held the device up or the window was full.
            missed_++;
            haveHeld_ = false;
            return true;
        case tesser::Status::Busy:
            return false;  // the clock's queue is full: the line waits, held
        case tesser::Status::NotAllowed:
            // No clock in the firmware, or it is not synchronized: a timed
            // write is refused before it (§5.26).
            failed("clock not synchronized");
            return false;
        default:
            // The write was refused for its own sake: a path the tree hasn't,
            // a value it refuses.
            failed(why_.empty() ? tesser::toString(got_) : why_);
            return false;
    }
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
