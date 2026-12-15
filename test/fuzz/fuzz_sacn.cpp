// Sacn::received(): raw datagrams on port 5568, as the host tests send them
// (test/sacn_cases.h). One device runs for the whole session: a fake
// platform, an E1.31 node with one mapping to a plain value, and whatever
// bytes the fuzzer gives delivered to its socket. The input's first 4 bytes
// are the sender's IP; the rest is the datagram.
#include "fuzz_common.h"

#include <stdint.h>

#include <string>

#include "fake_platform.h"
#include "tesserkit/sacn.h"

namespace {

struct Rig {
    fake::Platform fake;
    tesser::MemoryStorage storage;
    tesserkit::Device dev{"Fuzz"};
    fuzz::NoopSink sink;
    tesserkit::Sacn sacn{dev};
    int brightness = 0;

    Rig() {
        fake.install(dev);
        dev.task(false);
        dev.storage(storage);
        auto& led = dev.api().object("led");
        led.value("brightness", brightness).range(0, 255);
        tesserkit::DmxMapping m;
        m.path = "/led/brightness";
        m.coarse = 1;
        sacn.map(m);
        sacn.sink(&sink);
        if (!dev.begin()) fuzz::fail("the device didn't begin", "");
        for (int i = 0; i < 100 && !fake.udp.open_[tesserkit::Sacn::kPort]; ++i) step(20);
        if (!fake.udp.open_[tesserkit::Sacn::kPort]) fuzz::fail("the socket didn't open", "");
    }

    void step(uint32_t ms) {
        fake.core.now += ms;
        fake.chaos.release();
        dev.loop();
    }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    static Rig rig;
    uint32_t ip = 0xC0A80164u;
    const uint8_t* pkt = data;
    size_t n = size;
    if (size >= 4) {
        ip = (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
             (uint32_t(data[2]) << 8) | uint32_t(data[3]);
        pkt = data + 4;
        n = size - 4;
    }
    rig.fake.udp.deliver(tesserkit::Sacn::kPort, std::string(reinterpret_cast<const char*>(pkt), n), ip);
    rig.step(60);
    return 0;
}
