#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <memory>
#include <string>
#include <vector>

#include "tesser/client.h"
#include "tesserkit/device.h"

namespace tesserkit {

// The reader of a timeline part (docs/DESIGN.md section 5.27): a file of
// timed writes, one per line, "<ms> <path> <json>", sorted by time.
// It reads a line at a time through stdio into a fixed buffer, never the
// whole file, so a part of any length fits in a small heap; lines are
// handed out one at a time, pointing into that buffer (each line's JSON is
// parsed once to check it, which takes a document's worth of heap).
class TimelineReader {
public:
    // The buffer's length in bytes: a line (its text and its newline) that
    // needs more is the file's "too long" error.
    static constexpr size_t kLineBytes = 256;
    // The sparse index's step: every kIndexLines-th line's time and offset,
    // so a seek after a read-through starts near its target.
    static constexpr unsigned kIndexLines = 64;

    // One write of the part: its time from the start, the node to set, and
    // its JSON value. The pointers are into the reader's buffer: valid
    // until the next next().
    struct Line {
        uint32_t ms = 0;
        const char* path = nullptr;
        const char* json = nullptr;
    };

    TimelineReader() = default;
    ~TimelineReader();
    TimelineReader(const TimelineReader&) = delete;
    TimelineReader& operator=(const TimelineReader&) = delete;

    // Opens the part at `path`. On failure, error() says why ("no such file").
    bool open(const char* path);
    // Closes it and forgets what it read.
    void close();

    // The next line after the current position, or false at the end of the
    // part. A malformed file stops here: error() names its first fault.
    bool next(Line& out);

    // The part's length (its last line's time), known once it is read
    // through to the end; 0 until then, or for an empty part.
    uint32_t length() const { return atEnd_ ? lastMs_ : 0; }

    // Repositions to the first line at or after ms (the end, if none). It
    // scans from the start of the file, or, once the part is read through,
    // from the sparse index's last line before ms. A faulted reader keeps
    // its error until close or open.
    void seek(uint32_t ms);

    // What stopped it, or "" while it reads.
    const std::string& error() const { return error_; }

private:
    // A line of the sparse index: its time and file offset.
    struct IndexEntry {
        uint32_t ms = 0;
        long offset = 0;
    };

    void fail(const char* what);
    bool readLine(Line& out);

    FILE* file_ = nullptr;
    char buf_[kLineBytes];
    unsigned lines_ = 0;  // the file's lines read on this pass (the errors' numbers)
    uint32_t lastMs_ = 0;  // the last line's time: the part goes back if one is less
    bool haveLast_ = false;
    bool atEnd_ = false;  // read through to the end: length() is known from then on
    long lineOffset_ = 0;  // the file offset of the line being read
    std::vector<IndexEntry> index_;  // the sparse index, built as lines are read
    std::string error_;
};

// /<name>/play's argument: when to start and from where (docs/DESIGN.md
// section 5.27). Both fields are optional: at 0 means now, from 0 means the
// part's start.
struct TimelinePlay {
    uint64_t at = 0;    // the network time (µs) to start at; 0: now
    uint32_t from = 0;  // the position (ms) to start from
};
void describe(tesser::Object& o, TimelinePlay& p);

// /<name>/cue's argument: the position (ms) to move to; playing goes on from
// there.
struct TimelineCue {
    uint32_t ms = 0;
};
void describe(tesser::Object& o, TimelineCue& c);

// A node's own part, played on network time (docs/DESIGN.md section 5.27): a
// file of timed writes, one per line, started at a network time, each node
// playing its own part on its own clock, so a lost datagram can't delay a
// note and no crystal drifts. Mounted at the root as /<name>, as the
// Sequencer (§5.13), so an application has one per subject:
//   Timeline part(dev, "part");
// Each line becomes a timed write (§5.26) at its network time, through the
// device's NetworkClock, unsaved (persist false, as the Sequencer's steps).
// A window of lines ahead of the clock is queued at a time and refilled from
// the device's task as time passes, so a part of any length plays in a small
// heap: the reader takes a line at a time (§5.27), and only the window is
// held.
class Timeline : public Service {
public:
    // The window ahead of the clock: a line is queued when its network time
    // is within kWindowLeadMs of the clock's, at most kWindowWrites of them
    // waiting — a few hundred ms, a few dozen lines, well inside the clock's
    // queue (64 writes, 8 KB of paths and values, §5.26), which keeps most of
    // its room for other writers.
    static constexpr uint32_t kWindowLeadMs = 300;
    static constexpr size_t kWindowWrites = 24;
    // Network time moving this much at once is another time, not a correction.
    static constexpr int64_t kTimeStepUs = 2000000;

    explicit Timeline(Device& dev, const char* name = "part") : Service(dev, name) {
        file_ = std::string("/timelines/") + name + ".tl";
    }

    void attach(tesser::Object& sys) override;
    void describe(tesser::Object& o) override;

protected:
    void start() override;
    void tick(uint32_t nowMs) override;

private:
    // The part's state, as /<name>/state says it.
    enum class Mode : uint8_t { Idle, Waiting, Playing, Ended, Error };
    tesser::Check requestPlay(const TimelinePlay& p);
    tesser::Check requestStop();
    tesser::Check requestCue(const TimelineCue& c);
    // Applies a play request in the device's task: opens the part, seeks,
    // sets the start. False on an error, which error_ names.
    bool beginPlay(uint64_t at, uint32_t from);
    void endPart();
    void failed(const std::string& error);
    // The network time of a line at `ms` of the part, as the mapping stands.
    uint64_t lineAtUs(uint32_t ms) const;
    // Queues the held line as a timed write, and returns what became of it:
    // false to try again next period (the clock's queue is full), or on a
    // fault, which error_ names.
    bool queueHeld();
    // Reads the part on as the clock passes its lines, queueing each as a
    // timed write within the window's lead, to its end. Called every period
    // while playing.
    void advance();
    std::string stateName() const;
    // Network time jumped by `stepUs` (its reference restarted, or changed):
    // the part goes on at the same moment, by the new time.
    void timeStepped(int64_t stepUs);

    std::string file_;   // the part's path on Files
    bool loop_ = false;  // stored, not acted on: looping is later (§5.27)

    Mode mode_ = Mode::Idle;
    // The mapping of the part's times to network times: a line at `ms` is
    // due at lineAtUs(ms). A play sets it to (at, from); a cue rebases it to
    // (now, ms). startedAt_ is when the part began, kept across cues.
    uint64_t baseAtUs_ = 0;
    uint32_t baseMs_ = 0;
    int64_t offsetUs_ = 0;    // network time minus the device's own, last period
    uint64_t startedAt_ = 0;  // network µs the part began; 0: never played
    uint64_t endUs_ = 0;      // the last line's network time, once known
    uint32_t lengthMs_ = 0;   // the part's length, once read through; 0 before
    uint32_t positionMs_ = 0;
    uint32_t missed_ = 0;  // lines the clock dropped as late
    bool atEnd_ = false;  // the reader read through to the end
    std::string error_;

    // Requests from the actions, applied in the next period, in this order.
    bool stopPending_ = false;
    bool playPending_ = false;
    uint64_t playAtUs_ = 0;
    uint32_t playFromMs_ = 0;
    bool cuePending_ = false;
    uint32_t cueMs_ = 0;

    TimelineReader reader_;
    // The line read ahead, held until its time comes: its text points into
    // the reader's buffer, which holds it until the next read.
    TimelineReader::Line held_;
    bool haveHeld_ = false;
    // Writes queued in the clock's queue and not applied yet: their network
    // times, for the window's count. A cue rebases what follows it, so the
    // entries are not always in time order; the count only ever overestimates
    // what waits, which is safe (the clock refuses with busy beyond its own
    // limit). Kept across stop and play: what the clock holds is still held,
    // and a queued write cannot be dropped by its owner yet.
    uint64_t pending_[kWindowWrites];
    size_t pendingCount_ = 0;
    // The part's writes go through this, as the admin: they run with full
    // access, as the Sequencer's steps do (§5.13).
    std::unique_ptr<tesser::LocalClient> client_;
    // The write queueHeld() is deciding: its generation, and its reply once
    // it came. A reply for an older generation only counts a late drop.
    uint32_t sendGen_ = 0;
    bool replied_ = false;
    tesser::Status got_ = tesser::Status::Internal;
    std::string why_;
    uint64_t nowUs_ = 0;  // the clock's network time, as of the last period
};

}  // namespace tesserkit
