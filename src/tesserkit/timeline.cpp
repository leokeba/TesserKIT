#include "tesserkit/timeline.h"

#include <stdio.h>
#include <string.h>

#include "tesser/json_writer.h"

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

}  // namespace tesserkit
