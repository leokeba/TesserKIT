#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include <string>
#include <vector>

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

}  // namespace tesserkit
