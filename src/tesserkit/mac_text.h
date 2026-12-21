#pragma once

// MAC address text: "aa:bb:cc:dd:ee:ff", either case in, lowercase out.
//
// Network shows a saved network's access point (bssid, docs/DESIGN.md
// section 5.2), a scan's access points and the joined one as this text,
// and reads it back from the tree and the logs.
// One grammar for all of them: header-only, so each .cpp that needs it
// includes it instead of keeping its own copy.

#include <stdint.h>
#include <stdio.h>

#include <string>
#include <string_view>

namespace tesserkit {

// "aa:bb:cc:dd:ee:ff": lowercase, colons.
inline std::string formatMac(const uint8_t* mac) {
    char b[18];
    snprintf(b, sizeof(b), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return b;
}

// True when `text` is a MAC in that form: exactly 17 characters, colons at
// 2, 5, 8, 11 and 14, hex digits elsewhere, either case.
// False for anything else, the colon-less "aabbccddeeff" among them.
inline bool parseMac(std::string_view text, uint8_t* out) {
    if (text.size() != 17) return false;
    auto value = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < 6; i++) {
        size_t at = i * 3;
        if (i < 5 && text[at + 2] != ':') return false;
        int hi = value(text[at]);
        int lo = value(text[at + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>(hi * 16 + lo);
    }
    return true;
}

}  // namespace tesserkit