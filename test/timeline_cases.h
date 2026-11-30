// The timeline part's reader (docs/DESIGN.md section 5.27): a file of timed
// writes, one per line, "<ms> <path> <json>", sorted by time.
#pragma once

#include <stdio.h>

#include "fake_platform.h"
#include "tesserkit/timeline.h"

namespace timeline_cases {

// Writes `text` to a part under the fake filesystem and returns its path.
std::string part(fake::Filesystem& fs, const char* name, const std::string& text) {
    std::string p = fs.dir + "/" + name;
    FILE* f = fopen(p.c_str(), "w");
    if (f) {
        fputs(text.c_str(), f);
        fclose(f);
    }
    return p;
}

// A well-formed part, read line by line: its times, paths and JSON texts.
TEST(timeline_reads_a_well_formed_part) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl",
        "0 /outputs/1 {\"on\":true}\n"
        "120 /outputs/3 {\"on\":true,\"duty\":78}\n"
        "120 /outputs/4 {\"on\":false}\n"  // the same time, sorted too
        "900 /motor/stop null\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    CHECK_EQ(r.error(), "");
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 0u);
    CHECK_EQ(l.path, "/outputs/1");
    CHECK_EQ(l.json, "{\"on\":true}");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 120u);
    CHECK_EQ(l.path, "/outputs/3");
    CHECK_EQ(l.json, "{\"on\":true,\"duty\":78}");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 120u);
    CHECK_EQ(l.path, "/outputs/4");
    CHECK_EQ(l.json, "{\"on\":false}");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 900u);
    CHECK_EQ(l.path, "/motor/stop");
    CHECK_EQ(l.json, "null");
    CHECK(!r.next(l));  // the end of the part
    CHECK_EQ(r.error(), "");
}

// A line as long as the buffer, its newline in it: read; one character more,
// the file's "too long" error.
TEST(timeline_a_line_as_long_as_the_buffer) {
    fake::Filesystem fs;
    // "0 <path> {}" plus its newline fills the buffer: the path's length.
    const size_t kPath = tesserkit::TimelineReader::kLineBytes - 6;
    std::string p = part(fs, "part.tl", std::string("0 ") + std::string(kPath, 'a') + " {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 0u);
    CHECK_EQ(std::string(l.path).size(), kPath);
    CHECK_EQ(l.json, "{}");
    CHECK(!r.next(l));

    std::string q = part(fs, "long.tl", std::string("0 ") + std::string(kPath + 1, 'a') + " {}\n");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.error(), "line 1: too long");
}

// An empty part: no lines, no error.
TEST(timeline_an_empty_part) {
    fake::Filesystem fs;
    std::string p = part(fs, "empty.tl", "");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "");
}

// The last line without its newline, read too.
TEST(timeline_a_last_line_without_newline) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n900 /b {}");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 0u);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 900u);
    CHECK_EQ(l.path, "/b");
    CHECK(!r.next(l));
}

// No such file: open says so.
TEST(timeline_no_such_file) {
    fake::Filesystem fs;
    tesserkit::TimelineReader r;
    CHECK(!r.open((fs.dir + "/absent.tl").c_str()));
    CHECK_EQ(r.error(), "no such file");
}

// A line that isn't JSON: the earlier lines are still handed out, then the
// reader stops at it.
TEST(timeline_a_line_that_is_not_json) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n100 /b not json\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 0u);
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 2: not JSON");

    // An object left open is not JSON either.
    std::string q = part(fs, "open.tl", "0 /a {}\n100 /b {\n");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(r2.next(l));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.error(), "line 2: not JSON");
}

// A time less than the one before it: the part's "time goes back" (the same
// time is sorted, read in the well-formed case).
TEST(timeline_a_time_that_goes_back) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n100 /b {}\n50 /c {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 0u);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 100u);
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 3: time goes back");
}

// A blank line (a newline with nothing else): the part's "empty" error.
TEST(timeline_an_empty_line) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 2: empty");

    std::string q = part(fs, "just.tl", "\n");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.error(), "line 1: empty");
}

// A line without its path: one field, or a space where it should be.
TEST(timeline_a_line_without_its_path) {
    fake::Filesystem fs;
    std::string p = part(fs, "one.tl", "120\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 1: missing path");

    std::string q = part(fs, "two.tl", "120  {}\n");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.error(), "line 1: missing path");
}

// A line without its JSON value: two fields, or a space with nothing after.
TEST(timeline_a_line_without_its_json) {
    fake::Filesystem fs;
    std::string p = part(fs, "one.tl", "120 /a\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 1: missing json");

    std::string q = part(fs, "two.tl", "120 /a \n");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.error(), "line 1: missing json");
}

// A time that isn't an unsigned millisecond count.
TEST(timeline_a_time_that_is_not_a_time) {
    fake::Filesystem fs;
    std::string p = part(fs, "text.tl", "x /a {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 1: not a time");

    // One more than the largest.
    std::string q = part(fs, "big.tl", "4294967296 /a {}\n");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.error(), "line 1: not a time");

    // No digits at all.
    std::string s = part(fs, "blank.tl", " /a {}\n");
    tesserkit::TimelineReader r3;
    CHECK(r3.open(s.c_str()));
    CHECK(!r3.next(l));
    CHECK_EQ(r3.error(), "line 1: not a time");
}

}  // namespace timeline_cases
