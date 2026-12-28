// The timeline part's reader (docs/DESIGN.md section 5.27): a file of timed
// writes, one per line, "<ms> <path> <json>", sorted by time. Beside it, the
// Timeline service: a node's part played on network time.
#pragma once

#include <fcntl.h>
#include <stdio.h>

#include "alloc_cap.h"
#include "clock_cases.h"
#include "fake_platform.h"
#include "rig.h"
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

// The part's length: its last line's time, known once it is read through;
// an empty part's is 0.
TEST(timeline_the_part_length) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n120 /b {}\n900 /c {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    CHECK_EQ(r.length(), 0u);
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK_EQ(r.length(), 0u);  // not read through yet
    CHECK(r.next(l));
    CHECK(r.next(l));
    CHECK(!r.next(l));
    CHECK_EQ(r.length(), 900u);

    std::string q = part(fs, "empty.tl", "");
    tesserkit::TimelineReader r2;
    CHECK(r2.open(q.c_str()));
    CHECK(!r2.next(l));
    CHECK_EQ(r2.length(), 0u);
}

// A seek lands on the first line at or after its time: before the first
// line, between lines, on a line, and after the last (the end).
TEST(timeline_seek_to_a_time) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "100 /a {}\n200 /b {}\n300 /c {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;

    // Before the first line: from it.
    r.seek(50);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 100u);
    CHECK_EQ(l.path, "/a");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 200u);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 300u);
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "");

    // Between lines: the next one.
    r.seek(150);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 200u);
    CHECK_EQ(l.path, "/b");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 300u);
    CHECK(!r.next(l));

    // On a line: it.
    r.seek(200);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 200u);
    CHECK_EQ(l.path, "/b");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 300u);
    CHECK(!r.next(l));

    // After the last line: the end, no error.
    r.seek(400);
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "");
}

// A seek to a time that several lines share lands on the first of them.
TEST(timeline_seek_to_a_shared_time) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "100 /a {}\n100 /b {}\n200 /c {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    r.seek(100);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 100u);
    CHECK_EQ(l.path, "/a");
    CHECK(r.next(l));
    CHECK_EQ(l.path, "/b");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 200u);
    CHECK(!r.next(l));
}

// A seek back to an earlier time, after the part was read through.
TEST(timeline_seek_backwards) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n500 /b {}\n900 /c {}\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    CHECK(r.next(l));
    CHECK(r.next(l));
    CHECK(r.next(l));
    CHECK(!r.next(l));
    CHECK_EQ(r.length(), 900u);

    r.seek(100);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 500u);
    CHECK_EQ(l.path, "/b");
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 900u);
    CHECK(!r.next(l));

    r.seek(0);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 0u);
    CHECK_EQ(l.path, "/a");
}

// A fault after a seek still names the file's line.
TEST(timeline_a_fault_after_a_seek) {
    fake::Filesystem fs;
    std::string p = part(fs, "part.tl", "0 /a {}\n100 /b {}\n200 /c not json\n");
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    r.seek(50);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 100u);
    CHECK(!r.next(l));
    CHECK_EQ(r.error(), "line 3: not JSON");
}

// A seek with the index (after a read-through) and without it (before any
// read) hand out the same lines.
TEST(timeline_seek_with_and_without_the_index) {
    fake::Filesystem fs;
    // A few hundred lines, 7 ms apart.
    std::string text;
    for (int i = 0; i < 300; i++) {
        char line[32];
        snprintf(line, sizeof line, "%d /n%d {}\n", i * 7, i);
        text += line;
    }
    std::string p = part(fs, "part.tl", text);

    // Before any line, between lines, on a line, on the last, after it.
    const uint32_t targets[] = {3u, 100u, 140u, 2093u, 5000u};
    constexpr size_t kTargets = sizeof targets / sizeof targets[0];

    // Without the index: a fresh reader seeks before it has read through.
    std::vector<std::vector<std::string>> plain(kTargets);
    for (size_t i = 0; i < kTargets; i++) {
        tesserkit::TimelineReader r;
        CHECK(r.open(p.c_str()));
        r.seek(targets[i]);
        tesserkit::TimelineReader::Line l;
        while (r.next(l)) plain[i].push_back(std::to_string(l.ms) + " " + l.path);
    }

    // With it: one reader reads through, then seeks the same times.
    std::vector<std::vector<std::string>> indexed(kTargets);
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    {
        tesserkit::TimelineReader::Line l;
        while (r.next(l)) {
        }
        CHECK_EQ(r.length(), 299 * 7u);
    }
    for (size_t i = 0; i < kTargets; i++) {
        r.seek(targets[i]);
        tesserkit::TimelineReader::Line l;
        while (r.next(l)) indexed[i].push_back(std::to_string(l.ms) + " " + l.path);
    }

    for (size_t i = 0; i < kTargets; i++) {
        CHECK_EQ(plain[i].size(), indexed[i].size());
        for (size_t j = 0; j < plain[i].size(); j++) {
            CHECK_EQ(plain[i][j], indexed[i][j]);
        }
    }
}

// A time that more lines share than the index's step: an indexed seek to it
// still lands on the first of them, not on an indexed line among them.
TEST(timeline_indexed_seek_to_a_time_many_lines_share) {
    fake::Filesystem fs;
    std::string text = "0 /start {}\n";
    for (int i = 0; i < 200; i++) text += "100 /same" + std::to_string(i) + " {}\n";
    text += "200 /end {}\n";
    std::string p = part(fs, "part.tl", text);
    tesserkit::TimelineReader r;
    CHECK(r.open(p.c_str()));
    tesserkit::TimelineReader::Line l;
    while (r.next(l)) {
    }
    CHECK_EQ(r.length(), 200u);
    r.seek(100);
    CHECK(r.next(l));
    CHECK_EQ(l.ms, 100u);
    CHECK_EQ(std::string(l.path), "/same0");
    int count = 1;
    while (r.next(l) && l.ms == 100) count++;
    CHECK_EQ(count, 200);
    CHECK_EQ(std::string(l.path), "/end");
    CHECK(r.error().empty());
}

// ---- the Timeline service (docs/DESIGN.md section 5.27) -------------------

// A device with a clock of its own (its own reference, synced at once), Files
// at the fake filesystem's root, and one Timeline at /part. The clock is
// declared before the part: services tick in construction order, so the clock
// fires what it holds before the part reads on.
struct TimelineRig : rig::Rig {
    tesserkit::NetworkClock clock{dev, nullptr};
    tesserkit::Files files{dev};
    tesserkit::Timeline part{dev, "part"};
    bool lamp = false;

    TimelineRig(bool synced = true) {
        clock.reference(synced ? "this" : "aa:bb:cc:dd:ee:ff");  // false: a reference that never answers
        files.root(fake.fs.dir.c_str());
        dev.api().object("lamp").value("on", [this] { return lamp; }, [this](bool on) { lamp = on; });
    }
    void begin() {
        CHECK(dev.begin());
        run(100);
    }
    // The part's file, below the Files root: /part/file points at it.
    void writePart(const char* name, const std::string& text) { timeline_cases::part(fake.fs, name, text); }
    uint64_t num(std::string_view path) { return std::stoull(value(path)); }
};

// The node and its defaults: the part's file below /timelines, no loop, idle.
TEST(timeline_the_node_and_its_defaults) {
    TimelineRig r;
    r.begin();
    CHECK_EQ(r.value("/part/file"), "\"/timelines/part.tl\"");
    CHECK_EQ(r.value("/part/loop"), "false");
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
    CHECK_EQ(r.num("/part/position"), 0u);
    CHECK_EQ(r.num("/part/length"), 0u);
    CHECK_EQ(r.num("/part/startedAt"), 0u);
    CHECK_EQ(r.num("/part/missed"), 0u);
    CHECK_EQ(r.value("/part/error"), "\"\"");
}

// file and loop are the admin's: a user's write is refused, a path that goes
// on too long is refused, and what is set stays.
TEST(timeline_file_and_loop_are_admin_settings) {
    TimelineRig r;
    r.begin();
    CHECK_EQ(r.as(tesser::Access::User, rig::Op::Set, "/part/file", "\"/other.tl\"").status,
             rig::Status::Unauthorized);
    CHECK_EQ(r.as(tesser::Access::User, rig::Op::Set, "/part/loop", "true").status, rig::Status::Unauthorized);
    CHECK(r.set("/part/file", "\"/other.tl\"").done);
    CHECK_EQ(r.value("/part/file"), "\"/other.tl\"");
    CHECK(r.set("/part/loop", "true").done);
    CHECK_EQ(r.value("/part/loop"), "true");
    std::string tooLong(100, 'a');
    CHECK_EQ(r.set("/part/file", "\"" + tooLong + "\"").status, rig::Status::InvalidValue);
    CHECK_EQ(r.value("/part/file"), "\"/other.tl\"");  // unchanged
}

// A part played at a network time in the future: waiting until its time,
// playing from it, ended at its last line's time. The readouts say so.
TEST(timeline_a_part_goes_through_its_states) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n100 /lamp/on false\n200 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t at = r.clock.networkTimeUs() + 200000;  // 200 ms ahead
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(at) + "}").done);
    CHECK_EQ(r.value("/part/state"), "\"idle\"");  // the request waits for the period
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    CHECK_EQ(r.num("/part/startedAt"), at);
    CHECK_EQ(r.num("/part/position"), 0u);
    r.run(160);  // up to before its start
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    r.run(40);  // 20 ms past it: playing, position 20
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 20u);
    r.run(380);  // past its last line's time: ended
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/position"), 200u);
    CHECK_EQ(r.num("/part/length"), 200u);
}

// A part uploaded to its own node: in place once whole, its directory made,
// its CRC-32 kept across a restart; refused to a user and while it plays.
TEST(timeline_takes_its_part_as_an_upload) {
    TimelineRig r;
    r.begin();
    const std::string text = "0 /lamp/on true\n100 /lamp/on false\n";
    const uint32_t crc = tesser::detail::crc32(reinterpret_cast<const uint8_t*>(text.data()), text.size());
    CHECK_EQ(r.num("/part/crc"), 0u);
    CHECK_EQ(r.upload("/part/content", text, false).status, rig::Status::Unauthorized);
    CHECK_EQ(r.upload("/part/content", text, true, 7).status, rig::Status::Ok);
    CHECK_EQ(r.num("/part/crc"), crc);
    CHECK_EQ(r.download("/part/content").body, text);
    CHECK(r.set("/part/play").done);
    CHECK_EQ(r.upload("/part/content", "0 /lamp/on true\n").status, rig::Status::NotAllowed);  // about to
    r.run(340);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.upload("/part/content", "0 /lamp/on true\n").status, rig::Status::NotAllowed);
    CHECK_EQ(r.num("/part/crc"), crc);
    r.run(200);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    // Cut short: the part it had stays.
    r.upload("/part/content", std::string(4096, ' '), true, 1024, 2048);
    CHECK_EQ(r.download("/part/content").body, text);
    CHECK_EQ(r.num("/part/crc"), crc);
    CHECK_EQ(r.upload("/part/content", "0 /lamp/on true\n").status, rig::Status::Ok);
    CHECK(r.num("/part/crc") != crc);
    // Another file: not what was uploaded.
    CHECK(r.set("/part/file", "\"/other.tl\"").done);
    CHECK_EQ(r.num("/part/crc"), 0u);
}

// No room for the part it has and the next: the old one goes first, and one
// that wouldn't fit even so leaves it.
TEST(timeline_makes_room_for_the_next_part) {
    TimelineRig r;
    r.fake.fs.total = 40000;
    r.begin();
    CHECK_EQ(r.upload("/part/content", std::string(30000, 'a')).status, rig::Status::Ok);
    const uint64_t crc = r.num("/part/crc");
    CHECK_EQ(r.upload("/part/content", std::string(90000, 'b')).status, rig::Status::TooLarge);
    CHECK_EQ(r.num("/part/crc"), crc);
    CHECK_EQ(r.upload("/part/content", std::string(31000, 'c')).status, rig::Status::Ok);
    CHECK_EQ(r.download("/part/content").body.substr(0, 3), "ccc");
}

// Played while its next part arrives: the upload fails at its end, and the
// part plays on.
TEST(timeline_an_upload_overtaken_by_a_play) {
    TimelineRig r;
    r.begin();
    const std::string text = "0 /lamp/on true\n100 /lamp/on false\n";
    CHECK_EQ(r.upload("/part/content", text).status, rig::Status::Ok);
    const uint64_t crc = r.num("/part/crc");
    tesser::FileTransfer t(r.dev.api());
    tesser::Client c;
    c.authenticated = true;
    tesser::StringReply reply;
    CHECK(t.openUpload("/part/content", c, 3, reply) == tesser::FileTransfer::Open::Ok);
    CHECK(r.set("/part/play").done);
    r.run(340);
    CHECK(t.write(reinterpret_cast<const uint8_t*>("0 /"), 3, reply));
    t.finish(reply);
    CHECK_EQ(reply.status, rig::Status::NotAllowed);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK(r.lamp);
    CHECK_EQ(r.num("/part/crc"), crc);
}

// The part it has is known across a restart, unless its file is gone.
TEST(timeline_knows_its_part_after_a_restart) {
    const std::string text = "0 /part {}\n";
    std::string crc;
    std::map<std::string, std::string> records;
    for (int boot = 0; boot < 3; boot++) {
        TimelineRig r;
        r.storage.records = records;
        // The filesystem outlives the first restart, not the second.
        if (boot == 1) r.writePart("part.tl", text);
        r.part.file("/part.tl");
        r.begin();
        if (boot == 0) {
            CHECK_EQ(r.upload("/part/content", text).status, rig::Status::Ok);
            crc = r.value("/part/crc");
            CHECK(crc != "0");
            r.run(4000);  // saved
        } else {
            CHECK_EQ(r.value("/part/crc"), boot == 1 ? crc : "0");
        }
        records = r.storage.records;
    }
}

// An empty part: ended at its start, its length 0.
TEST(timeline_an_empty_part_ends_at_its_start) {
    TimelineRig r;
    r.writePart("part.tl", "");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    r.set("/part/play", "{}");  // now: the clock's time plus the window's lead
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    r.run(320);  // past the lead: playing, and ended at once
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/length"), 0u);
    CHECK_EQ(r.num("/part/position"), 0u);
}

// The files this process holds open.
inline int openFiles() {
    int n = 0;
    for (int fd = 0; fd < 1024; fd++) n += fcntl(fd, F_GETFD) != -1;
    return n;
}

// An ended part, or one stopped by a fault, leaves its file: LittleFS refuses
// to replace one that is open, so a new version couldn't be uploaded.
TEST(timeline_closes_its_file_when_it_ends) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n100 /lamp/on false\n");
    r.writePart("bad.tl", "0 /lamp/on true\nxx /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    int before = openFiles();
    r.set("/part/play", "{}");
    r.step();
    CHECK_EQ(openFiles(), before + 1);
    r.run(1000);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(openFiles(), before);
    r.set("/part/file", "\"/bad.tl\"");
    r.set("/part/play", "{}");
    r.run(1000);
    CHECK_EQ(r.value("/part/error"), "\"line 2: not a time\"");
    CHECK_EQ(openFiles(), before);
}

// No file: the part is an error, and says why.
TEST(timeline_a_missing_file_is_an_error) {
    TimelineRig r;
    r.begin();  // nothing at /timelines/part.tl
    CHECK(r.set("/part/play", "{}").done);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"error\"");
    CHECK_EQ(r.value("/part/error"), "\"no such file\"");
}

// A line that is not a time: the part stops there, in error, and names the
// line.
TEST(timeline_a_bad_line_is_an_error) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\nxx /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(r.clock.networkTimeUs()) + "}").done);
    r.step();  // its time is past: playing from 0; the seek lands past the
               // first line's time, and the second line faults on its read
    CHECK_EQ(r.value("/part/state"), "\"error\"");
    CHECK_EQ(r.value("/part/error"), "\"line 2: not a time\"");
}

// Stop ends a part where it is: idle, its position kept, and it plays again.
TEST(timeline_stop_ends_a_part_and_keeps_its_position) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n1000 /lamp/on false\n2000 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}").done);
    r.step();  // its time is past: playing from 0 (the period's 20 ms in)
    r.run(100);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 120u);  // 20 from the start + 100 played
    CHECK(r.set("/part/stop", "{}").done);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
    CHECK_EQ(r.num("/part/position"), 120u);  // kept
    CHECK_EQ(r.num("/part/length"), 0u);      // not read through: unknown
    // And it plays again.
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(r.clock.networkTimeUs()) + "}").done);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 20u);  // from its start, the period's 20 ms in
}

// A cue moves a playing part: the position jumps, the part goes on from there,
// and the lines behind the cue are skipped.
TEST(timeline_cue_moves_a_playing_part) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n1000 /lamp/on false\n2000 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}").done);
    r.step();
    r.run(100);  // position 120
    CHECK(r.set("/part/cue", "{\"ms\":1500}").done);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");  // the cue waits for the period
    r.step();
    CHECK_EQ(r.num("/part/position"), 1520u);  // from when it was asked, a period ago
    CHECK_EQ(r.num("/part/startedAt"), t0 + 120000u);
    r.run(460);  // 480 ms past the cue: position 1980, the 2000 line not yet
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 1980u);
}

// A cue when not playing is refused.
TEST(timeline_cue_is_refused_when_not_playing) {
    TimelineRig r;
    r.begin();
    auto reply = r.set("/part/cue", "{\"ms\":500}");
    CHECK_EQ(reply.status, rig::Status::NotAllowed);
    CHECK(reply.body.find("not playing") != std::string::npos);
}

// A play from a position: the part starts there, the lines before it are
// behind, and it ends at its last line's time.
TEST(timeline_play_from_a_position) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n1000 /lamp/on false\n2000 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(t0) + ",\"from\":1000}").done);
    r.step();  // its time is past: playing from 1000 + the period's 20 ms
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 1020u);
    r.run(1000);  // the 2000 line is due 980 ms after the start
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/position"), 2000u);
    CHECK_EQ(r.num("/part/length"), 2000u);
}

// A play at a past time starts from the position network time gives: two
// seconds ago here, the part is at its 2020 ms mark, and the lamp as the lines
// behind it left it.
TEST(timeline_a_past_start_begins_where_network_time_puts_it) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n1000 /lamp/on false\n2000 /lamp/on true\n3000 /lamp/on false\n");
    r.begin();
    r.run(2000);  // well past two seconds, so the past time does not wrap
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(t0 - 2000000) + "}").done);
    r.step();  // 20 ms on: 2020 ms into the part
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 2020u);
    CHECK_EQ(r.num("/part/startedAt"), t0 - 2000000u);  // the start it was given
    CHECK(r.lamp);
    CHECK_EQ(r.num("/part/missed"), 3u);
}

// A play with no time: now, the clock's network time plus the window's lead,
// so the first line is queued ahead of the clock and is not late. It waits
// for the lead.
TEST(timeline_play_now_waits_for_the_window_lead) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n100000 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{}").done);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    CHECK_EQ(r.num("/part/startedAt"), t0 + tesserkit::Timeline::kWindowLeadMs * 1000u);
    r.run(260);  // still within the lead
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    r.run(40);  // past it: playing
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
}

// A play at a time ahead: its first line, at the part's start, is queued
// while the part waits, ahead of its time, so the clock applies it rather
// than dropping it as late (its default lateness is 0). The start falls
// between two periods, as it does on a device.
TEST(timeline_the_first_line_is_queued_before_its_time) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n100000 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t at = r.clock.networkTimeUs() + 207000;
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(at) + "}").done);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    CHECK(!r.lamp);
    r.run(260);  // past the start: playing, and the first line applied
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK(r.lamp);
    CHECK_EQ(r.num("/part/missed"), 0u);
}

// A play takes over a part that is playing: it reopens from the new position.
TEST(timeline_play_takes_over_a_playing_part) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n1000 /lamp/on false\n2000 /lamp/on true\n3000 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}").done);
    r.step();
    r.run(100);
    CHECK_EQ(r.num("/part/position"), 120u);
    // Take over from 2000, now.
    uint64_t t1 = r.clock.networkTimeUs();
    CHECK(r.set("/part/play", "{\"at\":" + std::to_string(t1) + ",\"from\":2000}").done);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 2020u);
    CHECK_EQ(r.num("/part/startedAt"), t1);
}

// The writes are applied at their time, not before: queued within the lead,
// applied by the clock when their time comes. (On the host the clock fires
// them in its period, so a line queued in the same period it is due goes one
// period late; on the device the clock's alarm applies it at its time.)
TEST(timeline_writes_are_applied_at_their_time) {
    TimelineRig r;
    r.writePart("part.tl", "100 /lamp/on true\n200 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}");
    r.step();  // playing from 20 ms in: both lines queued (within the lead)
    CHECK(!r.lamp);
    r.run(60);  // t0+80: before the first line's time
    CHECK(!r.lamp);
    r.run(20);  // t0+100: the clock applies the first
    CHECK(r.lamp);
    r.run(80);  // t0+180: before the second line's time
    CHECK(r.lamp);
    r.run(40);  // t0+220: the clock applied the second
    CHECK(!r.lamp);
}

// A play from a position writes from there: the lines behind it are skipped,
// not queued late and dropped.
TEST(timeline_a_play_from_a_position_writes_from_there) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on false\n1000 /lamp/on false\n2000 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    r.set("/part/play", "{\"at\":" + std::to_string(t0) + ",\"from\":1000}");
    r.step();  // playing from 1020 ms: the 2000 line queued, the others behind
    CHECK_EQ(r.num("/part/missed"), 1u);  // the 1000 line, 20 ms late
    r.run(960);  // t0+980: before the 2000 line's time
    CHECK(!r.lamp);
    r.run(40);  // t0+1020: the clock applied it
    CHECK(r.lamp);
    r.run(1000);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/length"), 2000u);
}

// Stop mid-part: nothing more is queued, and what the clock holds is dropped,
// at once: a line due before the device's next period isn't applied either.
TEST(timeline_stop_drops_what_the_clock_holds) {
    TimelineRig r;
    r.writePart("part.tl",
                "0 /lamp/on true\n100 /lamp/on false\n200 /lamp/on true\n"
                "300 /lamp/on false\n600 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}");
    r.run(240);  // the 100 and 200 lines applied, the 300 queued
    CHECK(r.lamp);
    // Another client's write is not the part's to drop.
    tesser::Query q;
    q.at = t0 + 700000;
    r.request(r.admin, rig::Op::Set, "/lamp/on", "false", q);
    uint32_t held = r.clock.writes().queued;
    CHECK(held > 1);
    r.set("/part/stop", "{}");
    CHECK_EQ(r.clock.writes().queued, 1u);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
    r.run(400);  // t0+660: the 300 and 600 lines' times passed
    CHECK(r.lamp);
    CHECK_EQ(r.num("/part/missed"), 1u);  // the 0 line, at the start
    r.run(100);
    CHECK(!r.lamp);  // the other client's
}

// A stop and then a play in one period: the play goes on. The other way
// round, the stop wins.
TEST(timeline_the_last_of_a_stop_and_a_play_wins) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n1000 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    r.set("/part/play", "{}");
    r.run(400);
    r.set("/part/stop", "{}");
    r.set("/part/play", "{}");
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"waiting\"");
    r.set("/part/play", "{}");
    r.set("/part/stop", "{}");
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
    r.run(600);
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
}

// Network time goes back (its reference restarted): what the part queued on
// the old time doesn't hold the window of the next play.
TEST(timeline_plays_after_network_time_went_back) {
    TimelineRig r;
    std::string text;
    for (int i = 0; i < 40; i++) text += std::to_string(5 * i + 5) + (i % 2 ? " /lamp/on true\n" : " /lamp/on false\n");
    r.writePart("part.tl", text);
    r.begin();
    r.run(60000);
    r.set("/part/file", "\"/part.tl\"");
    r.set("/part/play", "{\"at\":0}");
    r.run(200);  // the window is full
    r.set("/part/stop", "{}");
    r.step();
    r.fake.core.now -= 50000;
    r.run(100);
    r.set("/part/play", "{\"at\":0}");
    r.run(2000);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK(r.lamp);
}

// A device whose network time is another's, with a part.
struct FollowerRig : clock_cases::ClockRig {
    tesserkit::Files files{dev};
    tesserkit::Timeline part{dev, "part"};
    bool light = false;
    FollowerRig() {
        files.root(fake.fs.dir.c_str());
        dev.api().object("light").value("on", [this] { return light; }, [this](bool on) { light = on; });
    }
    uint64_t num(std::string_view path) { return std::stoull(value(path)); }
    // The part played to its middle, then the reference restarted (its time
    // begins again) or gave way to one that has been up longer.
    void playThrough(uint64_t before, uint64_t after) {
        std::string text;
        for (int s = 1; s <= 60; s++) text += std::to_string(1000 * s) + (s % 2 ? " /light/on true\n" : " /light/on false\n");
        timeline_cases::part(fake.fs, "part.tl", text);
        auto peer = std::make_unique<clock_cases::PeerClock>(*this->peer, before, fake.core.now, nowtp::TimeRole::Reference);
        online();
        runBoth(*peer, 15000);
        CHECK(clock.timeSynced());
        set("/part/file", "\"/part.tl\"");
        set("/part/play", "{\"at\":0}");
        runBoth(*peer, 20000);
        CHECK_EQ(value("/part/state"), "\"playing\"");
        uint64_t position = num("/part/position"), then = fake.core.now;
        peer.reset();
        peer = std::make_unique<clock_cases::PeerClock>(*this->peer, after - fake.core.now * 1000, fake.core.now,
                                                        nowtp::TimeRole::Reference);
        runBoth(*peer, 20000);
        int64_t error = static_cast<int64_t>(clock.networkTimeUs()) - static_cast<int64_t>(peer->local());
        CHECK(error > -100000 && error < 100000);  // on the new time
        CHECK_EQ(value("/part/state"), "\"playing\"");
        int64_t moved = static_cast<int64_t>(num("/part/position") - position);
        int64_t ran = static_cast<int64_t>(fake.core.now - then);
        CHECK(moved > ran - 50 && moved < ran + 50);
        runBoth(*peer, 25000);
        CHECK_EQ(value("/part/state"), "\"ended\"");
        CHECK_EQ(num("/part/missed"), 0u);
        CHECK(clock.writes().applied >= 59u);
    }
};

TEST(timeline_goes_on_when_network_time_begins_again) {
    FollowerRig r;
    r.playThrough(36000000000ull, 1000000);
}

TEST(timeline_goes_on_when_network_time_leaps_ahead) {
    FollowerRig r;
    r.playThrough(3000000, 36000000000ull);
}

// A cue moves the writes too: the lines behind the cue are skipped, the part
// goes on from the cued position on network time.
TEST(timeline_a_cue_moves_the_writes_too) {
    TimelineRig r;
    r.writePart("part.tl",
                "0 /lamp/on true\n100 /lamp/on false\n1000 /lamp/on false\n"
                "2000 /lamp/on true\n3000 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}");
    r.run(80);  // the 0 line applied, the 100 queued
    CHECK(r.lamp);
    r.set("/part/cue", "{\"ms\":900}");
    CHECK_EQ(r.clock.writes().queued, 0u);  // the 100 line, dropped
    r.run(80);  // t0+160: position 980
    CHECK(r.lamp);
    r.run(40);  // the 1000 line, 100 ms after the cue
    CHECK(!r.lamp);
    // Onto a line: applied then, not dropped as late.
    r.set("/part/cue", "{\"ms\":2000}");
    r.step();
    CHECK(r.lamp);
    r.run(1020);
    CHECK(!r.lamp);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/length"), 3000u);
}

// A part of many times the window: it is read through and played to its end,
// and the heap holds the window, not the file.
TEST(timeline_a_long_part_plays_in_a_small_heap) {
    TimelineRig r;
    std::string text;
    for (int i = 0; i < 2000; i++) {
        text += std::to_string(i * 10) + " /lamp/on " + (i % 2 ? "false" : "true") + "\n";
    }
    r.writePart("part.tl", text);  // ~40 KB, 2000 lines; the window holds 24
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}");
    {
        alloccap::Heap heap(65536);
        r.run(20100);  // the part's length is 19990 ms
        CHECK(heap.overruns().empty());
        CHECK(heap.peak() < 16384);  // the window and the client, not the file
    }
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/length"), 19990u);
    CHECK_EQ(r.num("/part/missed"), 3u);  // the period before it started: 0, 10, 20
    CHECK(!r.lamp);  // the last line (false) applied
}

// A task held up past lines' times: caught up with, as a late start is.
TEST(timeline_catches_up_after_its_task_was_held) {
    TimelineRig r;
    std::string text;
    for (int ms = 0; ms <= 1000; ms += 20) {
        text += std::to_string(ms) + " /lamp/on " + (ms % 40 ? "false" : "true") + "\n";
    }
    r.writePart("part.tl", text);
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    uint64_t t0 = r.clock.networkTimeUs();
    r.set("/part/play", "{\"at\":" + std::to_string(t0) + "}");
    r.step();  // t0+20: the 0 and 20 lines applied, those up to 320 queued
    CHECK_EQ(r.num("/part/missed"), 2u);
    r.step(450);  // the device's task held up: now t0+470, the 340..460 lines due
    CHECK_EQ(r.num("/part/missed"), 9u);
    CHECK(!r.lamp);  // as the 460 line has it
    r.run(1000);     // the rest plays out
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(r.num("/part/missed"), 9u);
}

// What a node that starts late applies: each path's last value once, in the
// order of their last lines, objects merged and actions with their own
// argument.
struct FoldRig : TimelineRig {
    std::vector<std::string> seen;
    int duty = 0, speed = 0;
    bool on = false;
    FoldRig() {
        auto& out = dev.api().object("out");
        out.value("duty", [this] { return duty; }, [this](int v) { duty = v; seen.push_back("duty " + std::to_string(v)); });
        out.value("on", [this] { return on; }, [this](bool v) { on = v; seen.push_back(v ? "on" : "off"); });
        auto& motor = dev.api().object("motor");
        motor.value("speed", [this] { return speed; }, [this](int v) { speed = v; seen.push_back("speed " + std::to_string(v)); });
        motor.action("stop", [this] { speed = 0; seen.push_back("stop"); });
    }
    void playLate(const std::string& text, uint32_t lateMs, bool loops = false) {
        writePart("part.tl", text);
        begin();
        run(lateMs);
        set("/part/file", "\"/part.tl\"");
        if (loops) set("/part/loop", "true");
        set("/part/play", "{\"at\":" + std::to_string(clock.networkTimeUs() - uint64_t(lateMs) * 1000) + "}");
        step();
    }
};
using Seen = std::vector<std::string>;

TEST(timeline_a_late_start_applies_each_paths_last_value) {
    FoldRig r;
    r.playLate("0 /out {\"on\":true,\"duty\":10}\n"
               "100 /motor/speed 5\n"
               "200 /out {\"duty\":20}\n"
               "300 /motor/stop null\n"
               "400 /motor/speed 7\n"
               "9000 /motor/speed 1\n", 2000);
    CHECK((r.seen == Seen{"on", "duty 20", "stop", "speed 7"}));
    CHECK_EQ(r.num("/part/missed"), 5u);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
}

TEST(timeline_a_late_start_keeps_overlapping_writes_in_order) {
    FoldRig r;
    r.playLate("0 /out {\"duty\":10}\n"
               "100 /out/duty 50\n"
               "200 /out {\"on\":true}\n"
               "9000 /out/on false\n", 2000);
    CHECK((r.seen == Seen{"duty 10", "duty 50", "on"}));
}

// More paths than it keeps: applied in several goes, nothing lost.
TEST(timeline_a_late_start_with_many_paths) {
    constexpr int kPaths = 150;
    std::vector<std::string> names;  // outlive the tree, which keeps pointers
    for (int i = 0; i < kPaths; i++) names.push_back(std::to_string(i));
    TimelineRig r;
    std::vector<int> values(kPaths, 0);
    auto& o = r.dev.api().object("n");
    std::string text;
    for (int i = 0; i < kPaths; i++) {
        o.value(names[size_t(i)].c_str(), [&values, i] { return values[size_t(i)]; }, [&values, i](int v) { values[size_t(i)] = v; });
        text += "0 /n/" + std::to_string(i) + " 1\n";
    }
    for (int i = 0; i < kPaths; i++) text += "10 /n/" + std::to_string(i) + " " + std::to_string(i + 2) + "\n";
    text += "9000 /n/0 0\n";
    r.writePart("part.tl", text);
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    r.run(1000);
    r.set("/part/play", "{\"at\":" + std::to_string(r.clock.networkTimeUs() - 500000) + "}");
    r.step();
    int wrong = 0;
    for (int i = 0; i < kPaths; i++) wrong += values[size_t(i)] != i + 2;
    CHECK_EQ(wrong, 0);
    CHECK_EQ(r.num("/part/missed"), 300u);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
}

// A line among those behind that the tree refuses ends the part, as one ahead.
TEST(timeline_a_late_start_with_a_refused_line) {
    FoldRig r;
    r.playLate("0 /nothing 1\n9000 /out/duty 1\n", 1000);
    CHECK_EQ(r.value("/part/state"), "\"error\"");
    CHECK(r.value("/part/error").find("not_found") != std::string::npos);
    CHECK_EQ(r.clock.writes().queued, 0u);
}

// A start whose end is past too: the part is ended, its outputs as it leaves
// them.
TEST(timeline_a_start_after_its_end) {
    FoldRig r;
    r.playLate("0 /out/on true\n500 /out/duty 9\n", 2000);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK((r.seen == Seen{"on", "duty 9"}));
    CHECK_EQ(r.num("/part/position"), 500u);
}

// ---- loops ------------------------------------------------------------------

// Each pass starts at the time the last one ended, to the period: ten passes
// later the lines are where network time has them.
TEST(timeline_loops_on_network_time) {
    TimelineRig r;
    std::vector<uint64_t> ons;
    r.dev.api().object("tick").action("go", [&] { ons.push_back(r.clock.networkTimeUs()); });
    r.writePart("part.tl", "0 /tick/go null\n70 /lamp/on true\n1010 /lamp/on false\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    r.set("/part/loop", "true");
    uint64_t at = r.clock.networkTimeUs() + 100000;
    r.set("/part/play", "{\"at\":" + std::to_string(at) + "}");
    r.run(100 + 10 * 1010 + 200);
    CHECK_EQ(ons.size(), 11u);
    int wrong = 0;
    for (size_t i = 0; i < ons.size(); i++) {
        uint64_t due = at + i * 1010000;
        wrong += ons[i] < due || ons[i] >= due + 20000;
    }
    CHECK_EQ(wrong, 0);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 200u);
    CHECK_EQ(r.num("/part/length"), 1010u);
    CHECK_EQ(r.num("/part/missed"), 0u);
    CHECK(r.lamp);
    // The position while the next pass is being read already.
    r.run(700);
    CHECK_EQ(r.num("/part/position"), 900u);
    // Off: the pass that plays is the last.
    r.run(300);  // 190 ms into the next
    r.set("/part/loop", "false");
    r.run(1100);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
    CHECK_EQ(ons.size(), 12u);
    CHECK(!r.lamp);
}

// A loop shorter than the window ahead; an empty part doesn't loop.
TEST(timeline_loops_a_short_part) {
    TimelineRig r;
    int passes = 0;
    r.dev.api().object("tick").action("go", [&] { passes++; });
    r.writePart("part.tl", "0 /tick/go null\n60 /lamp/on true\n");
    r.writePart("empty.tl", "");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    r.set("/part/loop", "true");
    r.set("/part/play", "{\"at\":" + std::to_string(r.clock.networkTimeUs() + 100000) + "}");
    r.run(1020);  // 920 ms: at 0, 60 .. 900
    CHECK_EQ(passes, 16);
    CHECK_EQ(r.num("/part/position"), 20u);
    CHECK_EQ(r.num("/part/missed"), 0u);
    r.set("/part/file", "\"/empty.tl\"");
    r.set("/part/play", "{}");
    r.run(400);
    CHECK_EQ(r.value("/part/state"), "\"ended\"");
}

// Joined hours into a loop: one pass's values, then where network time has
// it, without reading every pass in between.
TEST(timeline_joins_a_loop_that_has_run_for_hours) {
    FoldRig r;
    r.playLate("0 /out/on true\n400 /out/duty 1\n700 /out/duty 2\n1000 /out/on false\n", 7200500, true);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/position"), 520u);  // a period later
    CHECK(r.on);
    CHECK_EQ(r.duty, 1);
    CHECK(r.num("/part/missed") < 16);
    CHECK(r.seen.size() <= 2);
}

// ---- the device that started it ----------------------------------------------

// A part another device started is its writer's: what it sets is released
// when that device is lost, and the part stops. This node's own is not.
TEST(timeline_stops_when_the_device_that_started_it_is_lost) {
    TimelineRig r;
    r.writePart("part.tl", "0 /lamp/on true\n400 /lamp/on true\n600 /lamp/on true\n5000 /lamp/on true\n");
    r.begin();
    r.set("/part/file", "\"/part.tl\"");
    tesser::Api& api = r.dev.api();
    api.trackWriter(*api.child("lamp"), [&](tesser::Node&, tesser::PeerLoss) { r.lamp = false; });
    const uint8_t a[6] = {1, 2, 3, 4, 5, 6}, b[6] = {1, 2, 3, 4, 5, 7};
    const auto master = tesser::PeerAddress::fromBytes(a, 6), other = tesser::PeerAddress::fromBytes(b, 6);
    tesser::LocalClient from(api);
    from.setDevice(master);  // as its request comes over a link
    from.set("/part/play", "{}");
    r.run(400);
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK(r.lamp);
    // Settings changed here meanwhile don't take the part over.
    r.set("/part/loop", "true");
    r.set("/part/loop", "false");
    api.writerLost(other, tesser::PeerLoss::Lost);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    api.writerLost(master, tesser::PeerLoss::Lost);
    CHECK(!r.lamp);
    CHECK_EQ(r.clock.writes().queued, 0u);
    r.run(1000);
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
    CHECK(!r.lamp);

    // Played again from this node: nobody to lose.
    from.set("/part/play", "{}");
    r.run(100);
    r.set("/part/play", "{}");
    r.run(400);
    api.writerLost(master, tesser::PeerLoss::Lost);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK(r.lamp);
    api.untrackWriter(*api.child("lamp"));
}

// ---- after a restart ----------------------------------------------------------

// A node that plays, then restarts `afterMs` later with what it saved, its
// network time `skewMs` from where it was.
struct Restarted {
    std::unique_ptr<TimelineRig> r;
    uint64_t at = 0;
    static constexpr const char* kPart = "0 /lamp/on true\n1000 /lamp/on false\n60000 /lamp/on true\n";
    explicit Restarted(bool resume, int64_t skewMs, const char* before = nullptr) {
        r.reset(new TimelineRig);
        r->writePart("part.tl", kPart);
        r->part.resume(resume);
        r->begin();
        r->run(20000);
        r->set("/part/file", "\"/part.tl\"");
        {
            tesser::LocalClient from(r->dev.api());
            const uint8_t a[6] = {1, 2, 3, 4, 5, 6};
            from.setDevice(tesser::PeerAddress::fromBytes(a, 6));
            from.set("/part/play", "{}");
        }
        r->run(500);
        if (before) r->set(before, "{}");
        r->run(4000);  // saved
        at = r->num("/part/startedAt");
        auto records = r->storage.records;
        uint64_t now = r->fake.core.now;
        r.reset();
        r.reset(new TimelineRig);
        r->storage.records = records;
        r->writePart("part.tl", kPart);
        r->part.resume(resume);
        r->fake.core.now = static_cast<uint64_t>(static_cast<int64_t>(now) + skewMs);
        r->begin();
    }
};

TEST(timeline_resumes_after_a_restart) {
    Restarted n(true, 3000);
    TimelineRig& r = *n.r;
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.num("/part/startedAt"), n.at);
    CHECK_EQ(r.num("/part/position"), r.clock.networkTimeUs() / 1000 - n.at / 1000);
    // Still for the device that had started it.
    const uint8_t a[6] = {1, 2, 3, 4, 5, 6};
    r.dev.api().writerLost(tesser::PeerAddress::fromBytes(a, 6), tesser::PeerLoss::Lost);
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"idle\"");
}

// Back before it hears the others, a node is its own reference for a while:
// it resumes when it follows theirs again, and not on its own time.
TEST(timeline_resumes_when_it_finds_network_time_again) {
    const std::string text = "0 /light/on true\n1000 /light/on true\n600000 /light/on false\n";
    decltype(tesser::MemoryStorage::records) records;
    constexpr uint64_t kAhead = 3000000000ull;  // the reference, up for 50 min more
    uint64_t at = 0, now = 0;
    {
        FollowerRig r;
        r.part.resume(true);
        timeline_cases::part(r.fake.fs, "part.tl", text);
        clock_cases::PeerClock peer(*r.peer, kAhead, r.fake.core.now, nowtp::TimeRole::Reference);
        r.online();
        r.runBoth(peer, 15000);
        r.set("/part/file", "\"/part.tl\"");
        r.set("/part/play", "{}");
        r.runBoth(peer, 5000);
        CHECK_EQ(r.value("/part/state"), "\"playing\"");
        at = r.num("/part/startedAt");
        records = r.storage.records;
        now = r.fake.core.now;
    }
    for (bool found : {true, false}) {
        FollowerRig r;
        r.part.resume(true);
        r.storage.records = records;
        timeline_cases::part(r.fake.fs, "part.tl", text);
        r.online();
        r.run(20000);
        CHECK(r.clock.timeSynced());  // its own time
        CHECK_EQ(r.value("/part/state"), "\"idle\"");
        if (found) {
            clock_cases::PeerClock peer(*r.peer, kAhead + now * 1000, r.fake.core.now, nowtp::TimeRole::Reference);
            r.runBoth(peer, 20000);
            CHECK_EQ(r.value("/part/state"), "\"playing\"");
            CHECK_EQ(r.num("/part/startedAt"), at);
            CHECK(r.light);
        } else {
            r.run(60000);
            CHECK_EQ(r.value("/part/state"), "\"idle\"");
            CHECK_EQ(r.value("/part/session"), "\"\"");
        }
    }
}

TEST(timeline_resumes_only_when_it_should) {
    // Not asked to; stopped before the restart; network time begun again.
    CHECK_EQ(Restarted(false, 3000).r->value("/part/state"), "\"idle\"");
    CHECK_EQ(Restarted(true, 3000, "/part/stop").r->value("/part/state"), "\"idle\"");
    Restarted n(true, -20000);
    CHECK_EQ(n.r->value("/part/state"), "\"idle\"");
    n.r->run(70000);  // past the start, on the new time
    CHECK_EQ(n.r->value("/part/state"), "\"idle\"");
    CHECK_EQ(n.r->value("/part/session"), "\"\"");
}

// A play before the clock is synchronized is refused: the reply says why,
// and the part is in error until the clock syncs.
TEST(timeline_play_before_the_clock_syncs_is_refused) {
    TimelineRig r(false);  // a reference that never answers
    r.begin();
    r.writePart("part.tl", "0 /lamp/on true\n");
    r.set("/part/file", "\"/part.tl\"");
    auto reply = r.set("/part/play", "{}");
    CHECK_EQ(reply.status, rig::Status::NotAllowed);
    CHECK(reply.body.find("clock not synchronized") != std::string::npos);
    CHECK_EQ(r.value("/part/state"), "\"error\"");
    CHECK_EQ(r.value("/part/error"), "\"clock not synchronized\"");
    CHECK(!r.lamp);  // nothing was queued
}

// Once the clock is synchronized, the same part plays: the error is gone and
// the writes are queued.
TEST(timeline_plays_once_the_clock_syncs) {
    TimelineRig r(false);
    r.begin();
    r.writePart("part.tl", "100 /lamp/on true\n200 /lamp/on false\n");
    r.set("/part/file", "\"/part.tl\"");
    CHECK_EQ(r.set("/part/play", "{}").status, rig::Status::NotAllowed);
    CHECK_EQ(r.value("/part/state"), "\"error\"");
    r.set("/sys/clock/reference", "\"this\"");  // its own reference: synced at once
    r.step();
    CHECK(r.clock.timeSynced());
    r.set("/part/play", "{\"at\":" + std::to_string(r.clock.networkTimeUs()) + "}");
    r.step();
    CHECK_EQ(r.value("/part/state"), "\"playing\"");
    CHECK_EQ(r.value("/part/error"), "\"\"");
    r.run(120);  // the 0 line's time passed
    CHECK(r.lamp);
}

}  // namespace timeline_cases
