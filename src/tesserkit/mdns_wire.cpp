// The mDNS wire format (RFC 6762 on RFC 1035's DNS messages).
#include "tesserkit/mdns_wire.h"

#include <cctype>

namespace tesserkit {
namespace mdns {

namespace {

constexpr uint16_t kFlagQr = 0x8000;
constexpr uint16_t kFlagAuthoritative = 0x0400;
constexpr uint16_t kPointer = 0xC000;  // a name pointer's top two bits (RFC 1035 section 4.1.4)

unsigned lowerAt(char c) { return tolower(static_cast<unsigned char>(c)); }

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(lowerAt(c));
    return s;
}

}  // namespace

bool equalName(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (lowerAt(a[i]) != lowerAt(b[i])) return false;
    }
    return true;
}

void Message::query() {
    flags_ = 0;
    patchHeader();
}

void Message::answer(bool authoritative) {
    flags_ = kFlagQr | (authoritative ? kFlagAuthoritative : 0);
    patchHeader();
}

bool Message::addQuestion(std::string_view n, Type type, bool qu) {
    if (!name(n)) return false;
    push16(static_cast<uint16_t>(type));
    push16(qu ? static_cast<uint16_t>(kClassIn | kQu) : kClassIn);
    counts_[0]++;
    patchHeader();
    return true;
}

bool Message::addA(Section section, std::string_view owner, const uint8_t ip[4], uint32_t ttl, bool flush) {
    return record(section, owner, Type::A, ttl, flush, ip, 4);
}

bool Message::record(Section section, std::string_view owner, Type type, uint32_t ttl, bool flush, const uint8_t* rdata, size_t n) {
    if (n > 0xFFFF) return false;
    if (!name(owner)) return false;
    push16(static_cast<uint16_t>(type));
    push16(flush ? static_cast<uint16_t>(kClassIn | kFlush) : kClassIn);
    push32(ttl);
    push16(static_cast<uint16_t>(n));
    buf_.insert(buf_.end(), rdata, rdata + n);
    counts_[static_cast<size_t>(section)]++;
    patchHeader();
    return true;
}

bool Message::name(std::string_view name) {
    std::vector<std::string> labels;
    std::vector<size_t> pos;
    size_t start = 0;
    for (size_t i = 0; i <= name.size(); i++) {
        if (i == name.size() || name[i] == '.') {
            if (i == start) return false;  // an empty label, or a trailing dot
            labels.emplace_back(name.substr(start, i - start));
            pos.push_back(start);
            start = i + 1;
        }
    }
    if (labels.empty()) return false;
    size_t total = 0;
    for (const std::string& l : labels) {
        if (l.size() > 63) return false;  // a label's limit (RFC 1035 section 4.1.3)
        total += 1 + l.size();
    }
    if (total > 255) return false;

    for (size_t i = 0; i < labels.size(); i++) {
        // The name from this label on: if it is already in the message, a
        // pointer to it replaces it and the rest.
        std::string_view rest = name.substr(pos[i]);
        for (const auto& [n, off] : names_) {
            if (equalName(n, rest)) {
                if (off >= 0x4000) break;  // too far for a pointer's target
                push16(static_cast<uint16_t>(kPointer | static_cast<uint16_t>(off)));
                return true;
            }
        }
        size_t at = buf_.size();
        buf_.push_back(static_cast<uint8_t>(labels[i].size()));
        buf_.insert(buf_.end(), labels[i].begin(), labels[i].end());
        names_.emplace_back(lower(std::string(rest)), at);
    }
    buf_.push_back(0);  // the root label ends the name
    return true;
}

void Message::patchHeader() {
    // ID zero, the flags, and the four section counts (RFC 1035 section 4.1.1).
    buf_[2] = static_cast<uint8_t>(flags_ >> 8);
    buf_[3] = static_cast<uint8_t>(flags_ & 0xFF);
    for (size_t i = 0; i < 4; i++) {
        buf_[4 + 2 * i] = static_cast<uint8_t>(counts_[i] >> 8);
        buf_[5 + 2 * i] = static_cast<uint8_t>(counts_[i] & 0xFF);
    }
}

void Message::push16(uint16_t v) {
    buf_.push_back(static_cast<uint8_t>(v >> 8));
    buf_.push_back(static_cast<uint8_t>(v & 0xFF));
}

void Message::push32(uint32_t v) {
    push16(static_cast<uint16_t>(v >> 16));
    push16(static_cast<uint16_t>(v & 0xFFFF));
}

}  // namespace mdns
}  // namespace tesserkit
