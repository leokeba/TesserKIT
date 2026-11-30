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

    char* got = fgets(buf_, sizeof buf_, file_);
    if (!got) return false;  // the end of the part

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
    return true;
}

}  // namespace tesserkit
