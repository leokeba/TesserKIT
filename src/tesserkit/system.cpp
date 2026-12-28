#include "tesserkit/system.h"

#include <stdio.h>

#include <memory>

#include "tesserkit/limits.h"

namespace tesserkit {

using tesser::Access;
using tesser::Check;
using tesser::Status;

namespace {

// Streams the stored core dump.
class CoredumpSource : public tesser::FileSource {
public:
    explicit CoredumpSource(Coredump& dump) : dump_(dump), size_(dump.size()) {}
    int64_t size() const override { return size_; }
    int read(uint8_t* buf, size_t cap) override {
        if (offset_ >= size_) return 0;
        size_t n = size_ - offset_ < cap ? size_ - offset_ : cap;
        int got = dump_.read(offset_, buf, n);
        if (got > 0) offset_ += static_cast<uint32_t>(got);
        return got;
    }

private:
    Coredump& dump_;
    uint32_t size_;
    uint32_t offset_ = 0;
};

}  // namespace

void System::describe(tesser::Object& o) {
    Device& dev = dev_;
    const BootInfo& info = dev.info();
    resetReason_ = info.resetReason;

    // The device's name (docs/DESIGN.md section 4.4): empty, the label.
    // TesserUI's nodeName: it reads the root's label again after a write,
    // and apply to all leaves it out.
    o.value("name", [&dev] { return dev.nameSetting(); }, [&dev](const std::string& n) { dev.name(n); })
        .validate([](const std::string& n) {
            for (char c : n) {
                if (static_cast<unsigned char>(c) < 0x20) return Check::fail(Status::InvalidValue, "no control characters");
            }
            return limits::length<limits::kName>(n);
        })
        .persist()
        .writeAccess(Access::Admin)
        .annotate(TESSER_META(doc("Shown by the interface and in its tabs; the hostname follows it")))
        .ui("placeholder", dev.defaultName().c_str())
        .ui("nodeName");

    auto& s = o.object("status")
        .annotate(TESSER_META(label("Status").ui("icon", "info").ui("group", "Device").ui("summary", "state")));
    static const char* const kState[] = {"booting", "provisioning", "connecting", "online", "updating", "error"};
    dev.stateNode(&s.value("state", dev.stateVar(), kState)
                       .readOnly());
    s.value("uptime", [&dev] { return static_cast<uint32_t>(dev.core().uptimeMs() / 1000); })
        .annotate(TESSER_META(unit("s"))).watch();
    // Internal RAM, what runs out; PSRAM apart below.
    s.value("heap", [&dev] { return dev.core().freeHeap(); })
        .annotate(TESSER_META(label("Free heap").unit("B").ui("widget", "chart"))).watch();
    s.value("minHeap", [&dev] { return dev.core().minFreeHeap(); })
        .annotate(TESSER_META(label("Lowest free heap").unit("B"))).watch();
    s.value("maxBlock", [&dev] { return dev.core().largestFreeBlock(); })
        .annotate(TESSER_META(
            label("Largest free block")
            .unit("B")
            .doc("The largest allocation the heap can serve now; far below the free heap, it is fragmented")
            .ui("advanced")));
    // Settings kept in NVS although the application has Files, or a record too
    // large for NVS (docs/DESIGN.md sections 6.1 and 11).
    s.value("settings", [&dev] { return dev.settingsStatus(); })
        .annotate(TESSER_META(label("Settings").ui("style", "warning").ui("visibleWhen", "settings!=")))
        .watch();
    if (info.psram) {
        s.value("psram", [&dev] { return dev.core().freePsram(); })
            .annotate(TESSER_META(label("Free PSRAM").unit("B"))).watch();
        s.value("minPsram", [&dev] { return dev.core().minFreePsram(); })
            .annotate(TESSER_META(label("Lowest free PSRAM").unit("B").ui("advanced")));
    }
    static const char* const kResetReasons[] = {"power-on", "software", "panic", "watchdog", "brownout", "deep-sleep",
                                                "other"};
    s.value("resetReason", resetReason_, kResetReasons)
        .readOnly()
        .annotate(TESSER_META(label("Last reset")));
    s.value("chip", info.chip);
    s.value("flash", info.flashSize).annotate(TESSER_META(label("Flash size").unit("B")));
    s.value("appSize", info.appSize).annotate(TESSER_META(label("Firmware size").unit("B")));
    s.value("appSlot", info.slotSize).annotate(TESSER_META(label("Firmware slot").unit("B")));
    s.value("idf", info.idf).annotate(TESSER_META(label("ESP-IDF")));
    char mac[18];
    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", info.mac[0], info.mac[1], info.mac[2], info.mac[3],
             info.mac[4], info.mac[5]);
    mac_ = mac;
    s.value("mac", static_cast<const std::string&>(mac_)).annotate(TESSER_META(label("MAC")));
    float celsius = 0;
    if (dev.core().temperature(celsius)) {
        s.value("temperature", [&dev] {
             float t = 0;
             dev.core().temperature(t);
             return t;
         })
            .annotate(TESSER_META(unit("°C").ui("precision", 1)))
            .watch();
    }

    o.action("restart", [&dev] { dev.restartIn(Device::kReplyMs); })
        .writeAccess(Access::Admin)
        .annotate(TESSER_META(
            ui("confirm", "Restart the device?")
            .ui("style", "danger")
            .ui("placement", "node")));  // in TesserUI's node menu, on every page
    // Replies at once; the device's task erases, then restarts.
    o.action("factoryReset", [&dev] { dev.factoryReset(); })
        .annotate(TESSER_META(
            label("Factory reset")
            .ui("confirm", "Erase every setting and restart?")
            .ui("style", "danger")
            .ui("advanced")))
        .writeAccess(Access::Admin);

    Platform& p = dev.platform();
    if (!p.coredump) p.coredump = espCoredump();
    if (Coredump* dump = p.coredump) {
        o.file("coredump")
            .annotate(TESSER_META(label("Core dump").ui("advanced")))
            .readAccess(Access::Admin)
            .download([dump, &dev](tesser::FileRequest& r) -> std::unique_ptr<tesser::FileSource> {
                if (!dump->size()) {
                    r.refuse(tesser::Status::NotFound, "no core dump");
                    return nullptr;
                }
                r.filename = dev.hostname() + "-coredump.bin";
                return std::unique_ptr<tesser::FileSource>(new CoredumpSource(*dump));
            });
        tesser::Node* present =
            &o.value("coredumpPresent", [dump] { return dump->size() > 0; })
                .annotate(TESSER_META(label("Core dump present").ui("advanced")));
        o.action("clearCoredump",
                 [dump, present] {
                     bool erased = dump->erase();
                     present->changed();  // a getter: subscribers are told only so
                     return erased ? tesser::Status::Ok : tesser::Status::Internal;
                 })
            .annotate(TESSER_META(label("Clear the core dump").ui("advanced")))
            .writeAccess(Access::Admin);
    }
}

}  // namespace tesserkit
