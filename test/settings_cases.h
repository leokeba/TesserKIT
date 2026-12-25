// Where the settings live (docs/DESIGN.md section 6.1): files in /.settings
// on the Files service's filesystem when it mounts, moved there from NVS at
// the first boot; NVS otherwise.
#pragma once

#include <dirent.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <map>

#include "rig.h"

namespace settings_cases {

using rig::Status;

// A device with Files and the default storage: fake.nvs stands for NVS.
struct SettingsRig : rig::Rig {
    tesserkit::System system{dev};
    tesserkit::Time time{dev};
    tesserkit::Files files{dev};
    tesserkit::Backup backup{dev};
    int level = 3;
    std::string note;
    // `dir`: a filesystem kept from an earlier boot (keepDir()).
    explicit SettingsRig(const std::string& dir = "") : rig::Rig(true, false) {
        if (!dir.empty()) {
            rmdir(fake.fs.dir.c_str());
            fake.fs.dir = dir;
        }
        files.root(fake.fs.dir.c_str());
        auto& app = dev.api().object("app");
        app.value("level", level).range(0, 10).persist();
        app.value("note", note).persist();
    }
    // The filesystem's directory, kept for the next boot's rig, which
    // removes it.
    std::string keepDir() {
        std::string d = fake.fs.dir;
        fake.fs.dir.clear();
        return d;
    }
    std::string path(const std::string& rel) const { return fake.fs.dir + "/" + rel; }
    bool onDisk(const std::string& rel) const {
        struct stat st;
        return stat(path(rel).c_str(), &st) == 0;
    }
    std::string file(const std::string& rel) const {
        std::string out;
        if (FILE* f = fopen(path(rel).c_str(), "rb")) {
            char buf[256];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
            fclose(f);
        }
        return out;
    }
    // The records in /.settings, as "name,name" (without .json).
    std::string records() const {
        std::vector<std::string> names;
        if (DIR* d = opendir(path(".settings").c_str())) {
            while (struct dirent* e = readdir(d)) {
                std::string n = e->d_name;
                if (n.size() > 5 && n.compare(n.size() - 5, 5, ".json") == 0) names.push_back(n.substr(0, n.size() - 5));
            }
            closedir(d);
        }
        std::sort(names.begin(), names.end());
        std::string out;
        for (const std::string& n : names) out += (out.empty() ? "" : ",") + n;
        return out;
    }
};

TEST(settings_on_the_filesystem) {
    SettingsRig r;
    CHECK(r.dev.begin());
    CHECK(r.dev.settingsOnFiles());
    CHECK(r.files.holdsSettings());
    CHECK_EQ(r.value("/sys/status/settings"), "\"\"");
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    CHECK_EQ(r.set("/app/level", "7").status, Status::Ok);
    r.run(2500);
    CHECK(r.file(".settings/sys.json").find("EST5EDT") != std::string::npos);
    CHECK_EQ(r.file(".settings/app.json"), "{\"level\":7}");
    CHECK_EQ(r.records(), "@moved,@version,app,sys");
    // NVS gets the move's marker only.
    CHECK_EQ(r.fake.nvs.records.size(), 1u);
    CHECK_EQ(r.fake.nvs.records["@moved"], "1");
    CHECK_EQ(r.fake.nvs.saves, 1);
    std::string dir = r.keepDir();

    // The next boot loads them from there.
    SettingsRig next(dir);
    CHECK(next.dev.begin());
    CHECK_EQ(next.value("/sys/time/tz"), "\"EST5EDT\"");
    CHECK_EQ(next.value("/app/level"), "7");
}

// The first boot with a filesystem moves NVS's records there. NVS keeps its
// copy, no longer written: the device's fallback if the filesystem ever
// doesn't mount.
TEST(settings_moved_from_nvs) {
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
        {"app", "{\"level\":4}"},
        {"gone", "{\"x\":1}"},  // no such node any more: not TesserKIT's to touch
    };
    std::string dir;
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        CHECK(r.dev.begin());
        CHECK(r.dev.settingsOnFiles());
        CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
        CHECK_EQ(r.value("/app/level"), "4");
        CHECK_EQ(r.records(), "@moved,@version,app,sys");
        CHECK_EQ(r.file(".settings/sys.json"), nvs["sys"]);
        CHECK_EQ(r.file(".settings/app.json"), nvs["app"]);
        nvs["@moved"] = "1";  // the move's marker
        CHECK(r.fake.nvs.records == nvs);  // kept, as they were
        CHECK_EQ(r.value("/sys/status/settings"), "\"\"");
        // Saved to the filesystem from now on, not to NVS.
        CHECK_EQ(r.set("/sys/time/tz", "\"PST8PDT\"").status, Status::Ok);
        r.run(2500);
        CHECK(r.file(".settings/sys.json").find("PST8PDT") != std::string::npos);
        CHECK(r.fake.nvs.records == nvs);
        dir = r.keepDir();
    }
    // Moved before: the filesystem's copy is the one used, whatever NVS holds.
    SettingsRig next(dir);
    next.fake.nvs.records = nvs;
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.value("/sys/time/tz"), "\"PST8PDT\"");
    CHECK(next.fake.nvs.records == nvs);
}

// Moved, then the filesystem doesn't mount one day: the device starts from
// the copy NVS kept (its network among them), not from defaults.
TEST(settings_fall_back_to_nvs_copy) {
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
    };
    std::string dir;
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        CHECK(r.dev.begin());
        CHECK(r.dev.settingsOnFiles());
        nvs = r.fake.nvs.records;  // what NVS holds after the move
        dir = r.keepDir();
    }
    SettingsRig next(dir);
    next.fake.nvs.records = nvs;
    next.fake.fs.present = false;
    CHECK(next.dev.begin());
    CHECK(!next.dev.settingsOnFiles());
    CHECK_EQ(next.value("/sys/time/tz"), "\"EST5EDT\"");
    CHECK_EQ(next.value("/sys/status/settings"),
             "\"in NVS: the filesystem didn't mount; NVS's copy is older than the filesystem's\"");
}

// A LittleFS that doesn't mount (a power cut, no memory at boot) isn't
// formatted: this boot runs on NVS's older copy and says so, and the next
// boot that mounts it finds the newer settings there.
TEST(settings_unmountable_filesystem_kept) {
    std::string dir;
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
    };
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        CHECK(r.dev.begin());
        CHECK(r.dev.settingsOnFiles());
        CHECK_EQ(r.set("/sys/time/tz", "\"PST8PDT\"").status, Status::Ok);
        r.run(2500);
        nvs = r.fake.nvs.records;
        dir = r.keepDir();
    }
    {
        SettingsRig r(dir);
        r.fake.nvs.records = nvs;
        r.fake.fs.unmountable = true;
        CHECK(r.dev.begin());
        CHECK(!r.dev.settingsOnFiles());
        CHECK_EQ(r.fake.fs.formats, 0);
        CHECK(r.file(".settings/sys.json").find("PST8PDT") != std::string::npos);
        CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");  // NVS's
        CHECK_EQ(r.value("/sys/status/settings"),
                 "\"in NVS: the filesystem didn't mount (its LittleFS didn't mount, left as it is); NVS's copy is "
                 "older than the filesystem's\"");
        nvs = r.fake.nvs.records;
        dir = r.keepDir();
    }
    SettingsRig next(dir);
    next.fake.nvs.records = nvs;
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.value("/sys/time/tz"), "\"PST8PDT\"");
    CHECK_EQ(next.value("/sys/status/settings"), "\"\"");
}

// A filesystem that lost the settings after the move (formatted, its
// superblock gone) has no marker, but NVS has one: NVS's older copy is moved
// again, and the boot says what was lost rather than looking like a first
// move.
TEST(settings_lost_by_the_filesystem_reported) {
    std::string dir;
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
    };
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        CHECK(r.dev.begin());
        CHECK_EQ(r.set("/sys/time/tz", "\"PST8PDT\"").status, Status::Ok);
        r.run(2500);
        nvs = r.fake.nvs.records;
        CHECK_EQ(nvs["@moved"], "1");
        // Lost.
        for (const char* f : {"@moved", "@version", "sys"}) unlink(r.path(std::string(".settings/") + f + ".json").c_str());
        dir = r.keepDir();
    }
    SettingsRig next(dir);
    next.fake.nvs.records = nvs;
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.value("/sys/time/tz"), "\"EST5EDT\"");
    CHECK_EQ(next.value("/sys/status/settings"),
             "\"the filesystem had lost the settings: NVS's older copy restored\"");
    CHECK_EQ(next.records(), "@moved,@version,sys");
}

// A device moved before NVS got markers gets one at its next boot.
TEST(settings_nvs_marker_added_later) {
    std::string dir;
    {
        SettingsRig r;
        CHECK(r.dev.begin());
        r.run(2500);
        r.fake.nvs.records.clear();
        dir = r.keepDir();
    }
    SettingsRig next(dir);
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.fake.nvs.records["@moved"], "1");
    CHECK_EQ(next.value("/sys/status/settings"), "\"\"");
}

// A marker that can't be read isn't "not moved": the filesystem's settings
// are left as they are, and this boot runs on NVS's copy.
TEST(settings_unreadable_marker_kept) {
    SettingsRig r;
    r.fake.nvs.records = {{"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"}, {"@moved", "1"}};
    FILE* f = fopen(r.path(".settings").c_str(), "wb");  // not a directory: ENOTDIR
    CHECK(f != nullptr);
    if (f) {
        fputs("x", f);
        fclose(f);
    }
    CHECK(r.dev.begin());
    CHECK(!r.dev.settingsOnFiles());
    CHECK_EQ(r.file(".settings"), "x");
    CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
    CHECK_EQ(r.value("/sys/status/settings"),
             "\"in NVS: the settings on the filesystem couldn't be read; NVS's copy is older than the "
             "filesystem's\"");
}

// A move that fails midway leaves NVS as it was and the filesystem empty:
// the settings stay in NVS for this boot, and move at the next.
TEST(settings_move_failing_midway_keeps_nvs) {
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
        {"app", "{\"note\":\"" + std::string(2000, 'n') + "\"}"},
    };
    std::string dir;
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        {
            // Room for the small records' copies, not for app's.
            rig::BudgetLimit limit(tesserkit::kFileWriteBytes + 1000);
            CHECK(r.dev.begin());
        }
        CHECK(!r.dev.settingsOnFiles());
        CHECK(!r.files.holdsSettings());
        CHECK(r.fake.nvs.records == nvs);
        CHECK_EQ(r.records(), "");
        CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");  // loaded from NVS
        CHECK_EQ(r.value("/sys/status/settings"),
                 "\"in NVS: moving them to the filesystem failed (no memory to move \\\"app\\\")\"");
        // Saved to NVS meanwhile.
        CHECK_EQ(r.set("/app/level", "5").status, Status::Ok);
        r.run(2500);
        CHECK_EQ(r.records(), "");
        CHECK(r.fake.nvs.records["app"].find("\"level\":5") != std::string::npos);
        nvs = r.fake.nvs.records;
        dir = r.keepDir();
    }
    SettingsRig next(dir);
    next.fake.nvs.records = nvs;
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.records(), "@moved,@version,app,sys");
    CHECK_EQ(next.value("/app/level"), "5");
    nvs["@moved"] = "1";
    CHECK(next.fake.nvs.records == nvs);  // NVS keeps its copy, and gets the marker
}

// The move succeeds, but NVS refuses the move's marker, as a full or worn
// NVS would: the settings are on the filesystem and the boot says nothing,
// while NVS keeps its records without "@moved" — the warning "NVS couldn't
// keep the settings' move marker" (SettingsStore's move) goes to the log,
// which on the host is stderr: the harness captures it, and
// settings_move_marker_warning_logged below checks the captured line. The
// next boot, with NVS writable again, adds the marker it missed.
TEST(settings_move_marker_nvs_save_failed) {
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
    };
    std::string dir;
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        r.fake.nvs.refuseSave = tesserkit::SettingsStore::kMoved;
        CHECK(r.dev.begin());
        CHECK(r.dev.settingsOnFiles());
        CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
        CHECK_EQ(r.records(), "@moved,@version,sys");
        // The marker was refused: NVS keeps its old copy, without it.
        CHECK(r.fake.nvs.records.count(tesserkit::SettingsStore::kMoved) == 0);
        CHECK_EQ(r.fake.nvs.records["sys"], nvs["sys"]);
        CHECK_EQ(r.value("/sys/status/settings"), "\"\"");  // the move stands
        dir = r.keepDir();
    }
    // The next boot, with NVS writable again, adds the marker it missed.
    SettingsRig next(dir);
    CHECK(next.dev.begin());
    CHECK_EQ(next.fake.nvs.records[tesserkit::SettingsStore::kMoved], "1");
    CHECK_EQ(next.value("/sys/time/tz"), "\"EST5EDT\"");
}

// The move succeeds, but NVS refuses the move's marker, as a full or worn
// NVS would: SettingsStore's move reports it with tesser::logWarning, "NVS
// couldn't keep the settings' move marker", which on the host is stderr.
// The harness captures each case's output and the rig exposes the lines it
// wrote: this case checks the captured text.
TEST(settings_move_marker_warning_logged) {
    std::map<std::string, std::string> nvs = {
        {"@version", std::to_string(tesserkit::Device::kSettingsVersion)},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"},
    };
    SettingsRig r;
    r.fake.nvs.records = nvs;
    r.fake.nvs.refuseSave = tesserkit::SettingsStore::kMoved;
    CHECK(r.dev.begin());
    CHECK(r.dev.settingsOnFiles());
    CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
    // The marker was refused: NVS keeps its old copy, without it.
    CHECK(r.fake.nvs.records.count(tesserkit::SettingsStore::kMoved) == 0);
    // The move reported it (settings_store.cpp's markNvs, the line quoted
    // there); logv's host format is "W tesser: " + the message + a newline.
    const std::vector<std::string> lines = r.recentLines();
    CHECK(std::find(lines.begin(), lines.end(),
                    "W tesser: tesserkit: NVS couldn't keep the settings' move marker") != lines.end());
}

// The filesystem can't be written — its settings directory is a dangling
// link, as a corrupted root leaves one — and NVS holds nothing to move yet
// (only a record for a node that is gone), so the move reaches the marker's
// save and fails there (SettingsStore's move): the boot says the
// filesystem couldn't be written, NVS keeps its records, and the settings
// run from NVS. (A read-only directory would do the same, but only for a
// user it belongs to: root writes through it, as the gcc:14 container runs.)
TEST(settings_move_marker_fs_save_failed) {
    std::map<std::string, std::string> nvs = {{"gone", "{\"x\":1}"}};  // no such node: not a key
    std::string dir;
    {
        SettingsRig r;
        r.fake.nvs.records = nvs;
        // The marker's record isn't there (ENOENT, as after a format) and
        // nothing can be saved under the link.
        CHECK_EQ(symlink("lost", r.path(".settings").c_str()), 0);
        CHECK(r.dev.begin());
        CHECK(!r.dev.settingsOnFiles());
        CHECK(!r.files.holdsSettings());
        CHECK_EQ(r.value("/sys/status/settings"),
                 "\"in NVS: moving them to the filesystem failed (the filesystem couldn't be written)\"");
        // The move reported it (settings_store.cpp:182, moveSettings' fail);
        // logError's host format is "E tesser: " + the message + a newline.
        const std::vector<std::string> lines = r.recentLines();
        CHECK(std::find(lines.begin(), lines.end(),
                        "E tesser: tesserkit: settings stay in NVS: the filesystem couldn't be written") !=
              lines.end());
        CHECK_EQ(r.fake.nvs.records["gone"], nvs["gone"]);  // the older copy, kept
        CHECK_EQ(r.fake.nvs.records["@version"], std::to_string(tesserkit::Device::kSettingsVersion));
        CHECK_EQ(r.records(), "");  // nothing written, the marker's save refused
        // The link gone: the next boot finds a clean root.
        CHECK_EQ(unlink(r.path(".settings").c_str()), 0);
        dir = r.keepDir();
    }
    // The next boot, with the root clean, moves on and marks NVS.
    SettingsRig next(dir);
    next.fake.nvs.records = nvs;
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.value("/sys/status/settings"), "\"\"");
    CHECK_EQ(next.fake.nvs.records[tesserkit::SettingsStore::kMoved], "1");
}

TEST(settings_in_nvs_without_a_filesystem) {
    SettingsRig r;
    r.fake.fs.present = false;
    r.fake.nvs.records = {{"sys", "{\"time\":{\"tz\":\"EST5EDT\"}}"}};
    CHECK(r.dev.begin());
    CHECK(!r.dev.settingsOnFiles());
    CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
    CHECK_EQ(r.value("/sys/status/settings"), "\"in NVS: the filesystem didn't mount\"");
    CHECK_EQ(r.set("/app/level", "6").status, Status::Ok);
    r.run(2500);
    CHECK_EQ(r.fake.nvs.records["app"], "{\"level\":6}");

    // Without Files, NVS is where they belong: nothing to say.
    struct Plain : rig::Rig {
        tesserkit::System system{dev};
        tesserkit::Time time{dev};
        Plain() : rig::Rig(true, false) {}
    } p;
    CHECK(p.dev.begin());
    CHECK(!p.dev.settingsOnFiles());
    CHECK_EQ(p.value("/sys/status/settings"), "\"\"");
    CHECK_EQ(p.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    p.run(2500);
    CHECK(p.fake.nvs.records["sys"].find("EST5EDT") != std::string::npos);
}

// /.settings is out of reach of /sys/files and of Files' helpers.
TEST(settings_hidden_from_files) {
    SettingsRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    r.run(2500);
    std::string sys = r.file(".settings/sys.json");
    CHECK(!sys.empty());
    CHECK_EQ(r.uploadNamed("/sys/files/file", "/a.txt", "A").status, Status::Ok);
    std::string listed = rig::at(r.set("/sys/files/list", "\"/\"").body, "entries");
    CHECK(listed.find("a.txt") != std::string::npos);
    CHECK_EQ(listed.find("settings"), std::string::npos);
    CHECK_EQ(rig::at(listed, "1"), "<missing>");
    CHECK_EQ(r.uploadNamed("/sys/files/file", "/.settings", "x").status, Status::InvalidValue);
    CHECK_EQ(r.uploadNamed("/sys/files/file", "/.settings/sys.json", "x").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/files/list", "\"/.settings\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/files/mkdir", "\"/.settings\"").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/files/move", "{\"from\":\"/a.txt\",\"to\":\"/.settings\"}").status, Status::InvalidValue);
    CHECK_EQ(r.set("/sys/files/delete", "\"/.settings\"").status, Status::InvalidValue);
    std::string text;
    CHECK_EQ(r.files.read(".settings/sys.json", text, 100000).status, Status::NotFound);
    CHECK_EQ(r.files.write(".settings/sys.json", "{}").status, Status::InvalidValue);
    CHECK_EQ(r.files.remove(".settings").status, Status::InvalidValue);
    CHECK_EQ(r.files.rename(".settings", "s").status, Status::InvalidValue);
    // A file named "settings": its upload's temporary file isn't the
    // settings' directory.
    CHECK_EQ(r.uploadNamed("/sys/files/file", "/settings", "mine").status, Status::Ok);
    CHECK(r.files.write("settings", "again").isOk());
    CHECK_EQ(r.file("settings"), "again");
    CHECK_EQ(r.file(".settings/sys.json"), sys);
}

// Formatting erases every file but the settings.
TEST(settings_kept_by_format) {
    SettingsRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    r.run(2500);
    std::string sys = r.file(".settings/sys.json");
    r.set("/sys/files/mkdir", "\"/logs\"");
    r.uploadNamed("/sys/files/file", "/logs/x.log", "x");
    r.uploadNamed("/sys/files/file", "/a.txt", "A");
    CHECK_EQ(r.set("/sys/files/format").status, Status::Ok);
    CHECK_EQ(r.fake.fs.formats, 0);
    CHECK(!r.onDisk("logs"));
    CHECK(!r.onDisk("a.txt"));
    CHECK_EQ(r.file(".settings/sys.json"), sys);
    CHECK_EQ(r.records(), "@moved,@version,sys");
    CHECK_EQ(rig::at(r.set("/sys/files/list", "\"/\"").body, "entries"), "[]");
    // Still saved there.
    CHECK_EQ(r.set("/app/level", "8").status, Status::Ok);
    r.run(2500);
    CHECK_EQ(r.file(".settings/app.json"), "{\"level\":8}");
}

// Files keeps room for the settings: an upload or a write that would leave
// less than the reserve is refused.
TEST(settings_reserve) {
    SettingsRig r;
    CHECK(r.dev.begin());
    r.run(2500);
    uint64_t room = r.files.freeBytes() - tesserkit::Files::kSettingsReserve;
    CHECK_EQ(r.files.roomBytes(), room);
    rig::Reply u = r.uploadNamed("/sys/files/file", "/big.bin", std::string(room + 1, 'b'));
    CHECK_EQ(u.status, Status::TooLarge);
    CHECK(u.body.find("kept for the settings") != std::string::npos);
    CHECK(!r.onDisk("big.bin"));
    CHECK_EQ(r.files.write("big.bin", std::string(room + 1, 'b')).status, Status::TooLarge);
    // An upload that announces less than it sends is stopped as it writes.
    tesser::Client c;
    tesser::FileRequest req(c);
    std::unique_ptr<tesser::FileSink> s = r.files.sink("sneaky.bin", req);
    CHECK(s != nullptr);
    std::string chunk(4096, 's');
    tesser::Check last = tesser::Check::ok();
    for (uint64_t sent = 0; last.isOk() && sent <= room; sent += chunk.size()) {
        last = s->write(reinterpret_cast<const uint8_t*>(chunk.data()), chunk.size());
    }
    CHECK_EQ(last.status, Status::TooLarge);
    s.reset();
    CHECK(!r.onDisk("sneaky.bin"));
    // Within the room: fine.
    CHECK_EQ(r.uploadNamed("/sys/files/file", "/fits.bin", std::string(room - 4096, 'f')).status, Status::Ok);
}

TEST(settings_factory_reset_erases_them) {
    SettingsRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    CHECK_EQ(r.set("/app/level", "9").status, Status::Ok);
    r.run(2500);
    CHECK_EQ(r.records(), "@moved,@version,app,sys");
    r.uploadNamed("/sys/files/file", "/keep.txt", "data");
    r.fake.nvs.records["sys"] = "{\"time\":{\"tz\":\"EST5EDT\"}}";  // a copy a move left behind
    r.dev.factoryReset();
    r.step();
    CHECK_EQ(r.records(), "");
    CHECK(r.fake.nvs.records.empty());
    CHECK(r.onDisk("keep.txt"));  // files are data: they stay
    r.run(2500);
    CHECK_EQ(r.records(), "");  // nothing saved after the reset
    std::string dir = r.keepDir();

    SettingsRig next(dir);
    CHECK(next.dev.begin());
    CHECK(next.dev.settingsOnFiles());
    CHECK_EQ(next.value("/sys/time/tz"), "\"UTC0\"");
    CHECK_EQ(next.value("/app/level"), "3");
}

// A save without the heap for the filesystem's buffers waits: tried again
// until there is.
TEST(settings_save_waits_for_memory) {
    SettingsRig r;
    CHECK(r.dev.begin());
    r.run(2500);
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    {
        rig::BudgetLimit limit(512);  // under the write's buffers
        r.run(2500);
        CHECK(r.file(".settings/sys.json").find("EST5EDT") == std::string::npos);
        // Told, not silent: a change not saved yet is lost at a restart.
        CHECK_EQ(r.value("/sys/status/settings"), "\"\\\"sys\\\" waiting to be saved: not enough free memory\"");
        // The wait reported it (settings_store.cpp:106, SettingsStore::wait);
        // logError's host format is "E tesser: " + the message + a newline.
        const std::vector<std::string> lines = r.recentLines();
        CHECK(std::find(lines.begin(), lines.end(),
                        "E tesser: tesserkit: settings \"sys\" waiting to be saved: not enough free memory") !=
              lines.end());
    }
    r.run(200);
    CHECK(r.file(".settings/sys.json").find("EST5EDT") != std::string::npos);
    CHECK_EQ(r.value("/sys/status/settings"), "\"\"");
}

// A restore whose save waits for memory is applied all the same: ok, with
// "saved": false, no restart (which would lose it), and saved once memory
// allows (seen on DEVKIT-V3 over its serial line, 2026-10-15).
TEST(settings_restore_waits_for_memory) {
    SettingsRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    r.run(2500);
    rig::Reply d = r.download("/sys/backup/settings");
    CHECK_EQ(d.status, Status::Ok);
    CHECK_EQ(r.set("/sys/time/tz", "\"CET-1CEST\"").status, Status::Ok);
    r.run(2500);
    rig::Reply u;
    {
        // Room for the restore's document, not for the save's write.
        rig::BudgetLimit limit(2 * d.body.size() + 256);
        u = r.upload("/sys/backup/settings", d.body);
        CHECK_EQ(u.status, Status::Ok);
        CHECK(u.body.find("\"saved\":false") != std::string::npos);
        CHECK(u.body.find("\"restart\":false") != std::string::npos);
        CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");  // applied
        CHECK(r.value("/sys/status/settings").find("waiting to be saved") != std::string::npos);
    }
    r.run(2500);  // TesserAPI's debounce
    CHECK(r.file(".settings/sys.json").find("EST5EDT") != std::string::npos);
    CHECK_EQ(r.value("/sys/status/settings"), "\"\"");
    CHECK_EQ(r.fake.core.restarts, 0);
}

// Backups work the same with the settings on the filesystem.
TEST(settings_backup_and_restore_on_files) {
    SettingsRig r;
    CHECK(r.dev.begin());
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    CHECK_EQ(r.set("/sys/backup/restartAfter", "false").status, Status::Ok);
    r.run(2500);
    rig::Reply d = r.download("/sys/backup/settings");
    CHECK_EQ(d.status, Status::Ok);
    CHECK_EQ(r.set("/sys/time/tz", "\"CET-1CEST\"").status, Status::Ok);
    r.run(2500);
    CHECK(r.file(".settings/sys.json").find("CET-1CEST") != std::string::npos);
    CHECK_EQ(r.upload("/sys/backup/settings", d.body).status, Status::Ok);
    CHECK(r.file(".settings/sys.json").find("EST5EDT") != std::string::npos);  // saved at once
    CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
    // Stored backups sit beside them, as files of their own.
    CHECK_EQ(r.set("/sys/backup/save", "\"one\"").status, Status::Ok);
    CHECK(r.onDisk("backups/one.json"));
}

// A restart waits, a few seconds at most, for a save waiting for memory:
// the change isn't lost.
TEST(settings_restart_waits_for_a_save) {
    SettingsRig r;
    CHECK(r.dev.begin());
    r.run(2500);
    CHECK_EQ(r.set("/sys/time/tz", "\"EST5EDT\"").status, Status::Ok);
    {
        rig::BudgetLimit limit(512);  // under the write's buffers
        r.dev.restartIn(0);
        r.run(1000);
        CHECK_EQ(r.fake.core.restarts, 0);
        CHECK(r.file(".settings/sys.json").find("EST5EDT") == std::string::npos);
    }
    r.run(300);
    CHECK_EQ(r.fake.core.restarts, 1);
    CHECK(r.file(".settings/sys.json").find("EST5EDT") != std::string::npos);
}

// A record waiting to be saved stays told until it is saved, whatever other
// records save meanwhile.
TEST(settings_waiting_is_per_record) {
    struct Failing : tesser::MemoryStorage {
        std::string failing;
        bool save(std::string_view key, const std::string& data) override {
            return key != failing && tesser::MemoryStorage::save(key, data);
        }
    } inner;
    tesserkit::SettingsStore store;
    store.wrap(&inner, 0);
    inner.failing = "sys";
    CHECK(!store.save("sys", "{}"));
    std::string sys = "\"sys\" waiting to be saved: the write failed";
    CHECK_EQ(store.waiting(), sys);
    CHECK(store.save("app", "{}"));
    CHECK_EQ(store.waiting(), sys);  // still waiting
    inner.failing = "app";
    CHECK(!store.save("app", "{}"));
    CHECK(store.waiting() != "");
    inner.failing = "";
    CHECK(store.save("app", "{}"));
    CHECK_EQ(store.waiting(), sys);
    CHECK(store.save("sys", "{}"));
    CHECK_EQ(store.waiting(), "");
    // A record removed waits no more.
    inner.failing = "sys";
    CHECK(!store.save("sys", "{}"));
    CHECK(store.remove("sys"));
    CHECK_EQ(store.waiting(), "");
}

// An update that changes the settings version migrates and rewrites every
// record at its first boot, before its image is confirmed. The records as
// they were are kept first as a stored backup, which the older firmware
// restores after a rollback (docs/DESIGN.md section 6.3).
TEST(settings_kept_before_an_update) {
    struct AuthRig : SettingsRig {
        tesserkit::Auth auth{dev};
        using SettingsRig::SettingsRig;
    };
    std::string key(64, 'a');
    std::map<std::string, std::string> nvs = {
        {"@version", "2"},
        {"sys", "{\"time\":{\"tz\":\"EST5EDT\"},\"auth\":{\"key\":\"" + key + "\",\"boots\":7},\"gone\":1}"},
        {"app", "{\"level\":4}"},
    };
    std::string dir;
    {
        AuthRig r;
        r.fake.nvs.records = nvs;
        CHECK(r.dev.begin());
        std::string kept = r.file("backups/before-update.json");
        CHECK(kept.find("\"@version\":2") == 1);
        CHECK(kept.find("\"tz\":\"EST5EDT\"") != std::string::npos);
        CHECK(kept.find("\"boots\":7") != std::string::npos);  // as stored, for the firmware that stored it
        CHECK(kept.find("\"gone\":1") != std::string::npos);
        CHECK(kept.find("\"app\":{\"level\":4}") != std::string::npos);
        CHECK(kept.find(key) != std::string::npos);  // copied as stored; a restore skips it
        CHECK(r.value("/sys/backup/stored").find("before-update") != std::string::npos);
        // Migrated meanwhile.
        CHECK(r.file(".settings/sys.json").find("boots") == std::string::npos);
        CHECK_EQ(r.value("/sys/auth/sessionHours"), "168");
        // Restorable: what the older firmware would do after a rollback.
        CHECK_EQ(r.set("/sys/backup/stored/before-update/restore").status, Status::Ok);
        CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");
        // Not counted by keep.
        r.backup.keep(1);
        CHECK_EQ(r.set("/sys/backup/save", "\"a\"").status, Status::Ok);
        CHECK_EQ(r.set("/sys/backup/save", "\"b\"").status, Status::Ok);
        CHECK(r.onDisk("backups/before-update.json"));
        unlink(r.path("backups/before-update.json").c_str());
        r.run(2500);
        dir = r.keepDir();
    }
    // The same version at the next boot: nothing to keep.
    AuthRig next(dir);
    CHECK(next.dev.begin());
    CHECK(!next.onDisk("backups/before-update.json"));
    // Nor on a new device.
    AuthRig fresh;
    CHECK(fresh.dev.begin());
    CHECK(!fresh.onDisk("backups/before-update.json"));
}

// A migration cut short at the update's first boot (the partition refused
// a record) is finished at a later one, the stored version still the old
// one. The records it rewrote carry the new version: they aren't the
// records as they were, so the backup the first boot kept stays.
TEST(settings_kept_before_an_update_not_twice) {
    SettingsRig r;
    r.fake.nvs.records = {
        {"@version", "2"},
        {"sys", "{\"@version\":" + std::to_string(tesserkit::Device::kSettingsVersion) +
                    ",\"@value\":{\"time\":{\"tz\":\"EST5EDT\"}}}"},
        {"app", "{\"level\":4}"},
    };
    const std::string first = "{\"@version\":2,\"sys\":{\"time\":{\"tz\":\"EST5EDT\"}},\"app\":{\"level\":4}}";
    mkdir(r.path("backups").c_str(), 0755);
    if (FILE* f = fopen(r.path("backups/before-update.json").c_str(), "wb")) {
        fwrite(first.data(), 1, first.size(), f);
        fclose(f);
    }
    CHECK(r.dev.begin());
    CHECK_EQ(r.file("backups/before-update.json"), first);
    CHECK_EQ(r.value("/sys/time/tz"), "\"EST5EDT\"");  // read through its stamp
    CHECK_EQ(r.value("/app/level"), "4");
}

// A record NVS refused is erased once every value is back at its default
// (persistence removes the record then). The refusal must go with it: a
// status that still says "not saved" would tell of a record no longer there.
TEST(settings_refusal_goes_with_the_erased_record) {
    SettingsRig r;
    r.fake.fs.present = false;  // the settings in NVS, where the capacity is
    r.dev.settingsCapacity(8192);
    CHECK(r.dev.begin());
    CHECK(!r.dev.settingsOnFiles());
    r.run(2500);
    CHECK_EQ(r.set("/app/note", "\"hello\"").status, Status::Ok);
    r.run(2500);
    CHECK_EQ(r.fake.nvs.records.count("app"), 1u);
    // A note NVS couldn't rewrite beside the other records: refused, and the
    // stored one stays.
    CHECK_EQ(r.set("/app/note", "\"" + std::string(2000, 'n') + "\"").status, Status::Ok);
    r.run(2500);
    CHECK(r.value("/sys/status/settings").find("not saved") != std::string::npos);
    CHECK(r.fake.nvs.records["app"].find("hello") != std::string::npos);
    // Every value back at its default: the record goes, and the refusal
    // with it: no status for a record no longer there.
    CHECK_EQ(r.set("/app/note", "\"\"").status, Status::Ok);
    r.run(2500);
    CHECK_EQ(r.fake.nvs.records.count("app"), 0u);
    CHECK(r.value("/sys/status/settings").find("not saved") == std::string::npos);
}

}  // namespace settings_cases
