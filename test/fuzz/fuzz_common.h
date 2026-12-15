// Shared by the libFuzzer harnesses (test/fuzz/README.md). Each harness is
// its own program, so this holds only what they all use.
#pragma once

#include <stdio.h>
#include <stdlib.h>

#include <string>

#include "tesserkit/dmx.h"

namespace fuzz {

// Aborts (a crash libFuzzer keeps) with what broke.
[[noreturn]] inline void fail(const char* what, const std::string& detail) {
    fprintf(stderr, "FUZZ CHECK FAILED: %s\n%s\n", what, detail.c_str());
    abort();
}

// A DmxSink that does nothing, set on a service so its socket listens:
// fake::Udp::deliver() then hands each datagram to received() on the
// datagram's own heap buffer, instead of queueing it for DmxService::
// receive()'s stack buffer where an over-read hides from ASan (the harnesses'
// point; docs/DESIGN.md section 5.9). The mappings' writes come from what
// DmxService::take() copies out of the frame, so frame() has nothing to do.
struct NoopSink : tesserkit::DmxSink {
    void frame(const tesserkit::DmxFrame& f) override { (void)f; }
};

}  // namespace fuzz
