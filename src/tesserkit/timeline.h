#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>

namespace tesserkit {

// The reader of a timeline part (docs/DESIGN.md section 5.27): a file of
// timed writes, one per line, "<ms> <path> <json>", sorted by time.
// It reads block at a time through stdio into a fixed buffer, never the
// whole file, so a part of any length fits in a small heap; lines are
// handed out one at a time, without an allocation per line.
class TimelineReader {
public:
    // The buffer's length in bytes: a line (its text and its newline) that
    // needs more is the file's "too long" error.
    static constexpr size_t kLineBytes = 256;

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

    // What stopped it, or "" while it reads.
    const std::string& error() const { return error_; }

private:
    void fail(const char* what);

    FILE* file_ = nullptr;
    char buf_[kLineBytes];
    unsigned lines_ = 0;  // the lines handed out
    uint32_t lastMs_ = 0;  // the last line's time: the part goes back if one is less
    bool haveLast_ = false;
    std::string error_;
};

}  // namespace tesserkit
