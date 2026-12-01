// DmxService::mapped(): the value a mapping writes for a DMX frame. Pure, so
// no device: the input is coarse (2 LE), fine (2 LE), min and max (one byte
// each, /4 − 1), threshold, kind (mod 4), then the frame's bytes.
#include "fuzz_common.h"

#include <stdint.h>
#include <stdlib.h>

#include <string>

#include "tesserkit/dmx.h"

namespace {

bool isNumber(const std::string& s) {
    const char* p = s.c_str();
    char* end = nullptr;
    strtod(p, &end);
    return end != p && *end == '\0';
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 8) return 0;
    tesserkit::DmxMapping m;
    m.coarse = static_cast<uint16_t>(uint16_t(data[0]) | (uint16_t(data[1]) << 8));
    m.fine = static_cast<uint16_t>(uint16_t(data[2]) | (uint16_t(data[3]) << 8));
    m.min = data[4] / 4.0 - 1.0;
    m.max = data[5] / 4.0 - 1.0;
    m.threshold = data[6];
    tesser::ValueKind kind = static_cast<tesser::ValueKind>(data[7] % 4);

    std::string v = tesserkit::DmxService::mapped(m, data + 8, size - 8, kind);
    // "" (the frame doesn't reach its channels) or a value the tree takes:
    // a boolean, or a number.
    if (!v.empty() && v != "true" && v != "false" && !isNumber(v))
        fuzz::fail("mapped() gives a value the tree can't take", v);
    return 0;
}
