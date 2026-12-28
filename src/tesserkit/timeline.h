#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <memory>
#include <string>
#include <vector>

#include <ArduinoJson.h>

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
// device's NetworkClock, unsaved (persist false, as the Sequencer's steps),
// and as the device that asked for the play: writer tracking then releases
// what it set when that device is lost, and the part stops (the application
// calls Api::writerLost(), from Peers::onDeviceLost()).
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
    // Catching up with lines whose time has passed (a start heard late, a
    // cue, a restart): the last value of up to kFoldPaths paths is kept, and
    // applied when there are more; for at most kJoinSliceMs of a period.
    static constexpr size_t kFoldPaths = 64;
    static constexpr size_t kFoldBytes = 8192;
    static constexpr uint32_t kJoinSliceMs = 10;
    // How long after a restart the network time that a part was playing on
    // may come back.
    static constexpr uint32_t kResumeWaitMs = 60000;

    explicit Timeline(Device& dev, const char* name = "part") : Service(dev, name) {
        file_ = std::string("/timelines/") + name + ".tl";
    }

    // Factory defaults, before Device::begin().
    Timeline& file(const char* path) {
        file_ = path;
        return *this;
    }
    Timeline& loop(bool on) {
        loop_ = on;
        return *this;
    }
    // Go on with a part that was playing when this node restarted. Off by
    // default: a node that has just booted then moves what the part drives.
    Timeline& resume(bool on) {
        resume_ = on;
        return *this;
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
    // What became of a write: taken (or decided later, a remote path's), its
    // time already past, no room in the clock's queue, or refused, which
    // ended the part: error_ says why.
    enum class Sent : uint8_t { Done, Late, Busy, Failed };
    // The last value of a path whose lines are behind.
    struct Fold {
        std::string path;
        JsonDocument body;
    };
    // A line within this of its time counts as past: it would be on the way.
    static constexpr uint64_t kJoinMarginUs = 2000;
    static constexpr size_t kFoldOverhead = 64;  // an entry's allocations, beyond its text

    bool active() const { return mode_ == Mode::Waiting || mode_ == Mode::Playing; }
    uint64_t networkNow() const;
    // Takes back the writes the clock still holds for the part.
    void dropQueued();
    // Applies a play request in the device's task: opens the part, seeks,
    // sets the start.
    void beginPlay();
    void endPart();
    void failed(const std::string& error);
    uint32_t positionNow() const;
    // The network time of a line at `ms` of the part, in the pass being read.
    uint64_t lineAtUs(uint32_t ms) const;
    // Has a line in held_, reading the next if there is none. False at the
    // end of the part, or on a fault.
    bool readHeld();
    // The reader came to the part's end: the next pass when it loops.
    void endOfPass();
    // Reads the part on as the clock passes its lines, queueing each as a
    // timed write within the window's lead, to its end. Called every period
    // while playing. Sets joining_ when it finds lines whose time has passed.
    void advance();
    // Folds the lines whose time has passed into each path's last value, and
    // once none is left (joining_ false) queues what comes next and applies
    // them.
    void join();
    bool foldHeld();
    void applyFold();
    void clearFold();
    // Sets `path` at network time `atUs`; 0: at once.
    Sent send(const char* path, const char* json, uint64_t atUs);
    // Keeps what a restart goes on from in session_, or empties it.
    void saveSession();
    void resumeSession(uint32_t nowMs);
    std::string stateName() const;
    // Network time jumped by `stepUs` (its reference restarted, or changed):
    // the part goes on at the same moment, by the new time.
    void timeStepped(int64_t stepUs);

    // /<name>/content: the part's file itself, uploaded and downloaded.
    std::unique_ptr<tesser::FileSink> openContent(tesser::FileRequest& r);
    friend class PartSink;

    std::string file_;   // the part's path on Files
    // The CRC-32 of the last part uploaded to `content`, 0 for none: a
    // master asks it whether this node has the part it would send.
    uint32_t crc_ = 0;
    tesser::Node* crcNode_ = nullptr;
    bool loop_ = false;
    bool resume_ = false;
    bool resumeSeen_ = false;
    // "<startedAt> <startedFrom> <device>" while a part plays and resume_ is
    // on, else empty. Looked at after a restart, once the clock is
    // synchronized and when network time changes (resumeCheck_).
    std::string session_;
    bool resumePending_ = false;
    bool resumeCheck_ = true;
    uint32_t resumeSinceMs_ = 0;
    tesser::Node* sessionNode_ = nullptr;
    tesser::Node* playNode_ = nullptr;

    Mode mode_ = Mode::Idle;
    // The mapping of the part's times to network times, for the pass being
    // read (the next one, when a loop's end is within the window): a line at
    // `ms` is due at lineAtUs(ms). A play sets it to (at, from), a cue to
    // (now, ms), a loop to (the end, 0).
    uint64_t baseAtUs_ = 0;
    uint32_t baseMs_ = 0;
    int64_t offsetUs_ = 0;    // network time minus the device's own, last period
    // Network µs the part began, or was last cued, and its position then; 0:
    // never played.
    uint64_t startedAt_ = 0;
    uint32_t startedFromMs_ = 0;
    uint64_t endUs_ = 0;      // the last line's network time, once known
    uint32_t lengthMs_ = 0;   // the part's length, once read through; 0 before
    uint32_t positionMs_ = 0;
    uint32_t missed_ = 0;  // lines not applied at their time
    bool atEnd_ = false;  // the reader read through to the end
    std::string error_;

    // Requests from the actions, applied in the next period, in this order; a
    // stop forgets those before it.
    bool stopPending_ = false;
    bool playPending_ = false;
    uint64_t playAtUs_ = 0;
    uint32_t playFromMs_ = 0;
    tesser::PeerAddress playDevice_;  // who asked; empty: this node
    bool cuePending_ = false;
    uint32_t cueMs_ = 0;
    uint64_t cueAtUs_ = 0;  // when it was asked

    TimelineReader reader_;
    // The line read ahead, held until its time comes: its text points into
    // the reader's buffer, which holds it until the next read.
    TimelineReader::Line held_;
    bool haveHeld_ = false;
    bool joining_ = false;
    std::vector<Fold> fold_;  // in the order of each path's last line
    size_t foldBytes_ = 0;
    // Writes queued in the clock's queue and not applied yet: their network
    // times, for the window's count. Only an overestimate of what waits, which
    // is safe (the clock refuses with busy beyond its own limit).
    uint64_t pending_[kWindowWrites];
    size_t pendingCount_ = 0;
    // The part's writes go through this, as the admin: they run with full
    // access, as the Sequencer's steps do (§5.13).
    std::unique_ptr<tesser::LocalClient> client_;
    // The write send() is deciding: its generation, and its reply once
    // it came. A reply for an older generation only counts a late drop.
    uint32_t sendGen_ = 0;
    bool replied_ = false;
    tesser::Status got_ = tesser::Status::Internal;
    std::string why_;
    uint64_t nowUs_ = 0;  // the clock's network time, as of the last period
};

}  // namespace tesserkit
