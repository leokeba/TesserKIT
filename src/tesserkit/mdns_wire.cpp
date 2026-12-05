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

// False if `name` has an empty label, a label over 63 characters, or is
// longer than 255 bytes encoded (RFC 1035 section 4.1.3).
bool validName(std::string_view name) {
    size_t start = 0;
    size_t total = 0;
    for (size_t i = 0; i <= name.size(); i++) {
        if (i == name.size() || name[i] == '.') {
            if (i == start) return false;  // an empty label, or a trailing dot
            if (i - start > 63) return false;
            total += 1 + (i - start);
            start = i + 1;
        }
    }
    return total <= 255;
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

bool Message::addPtr(Section section, std::string_view owner, std::string_view target, uint32_t ttl, bool flush) {
    if (!validName(target)) return false;  // before anything is written
    size_t rdlengthAt = 0;
    if (!recordHeader(owner, Type::PTR, ttl, flush, rdlengthAt)) return false;
    size_t rdataStart = buf_.size();
    name(target);  // can't fail: validated above
    finishRecord(section, rdlengthAt, rdataStart);
    return true;
}

bool Message::addSrv(Section section, std::string_view owner, std::string_view target, uint16_t priority, uint16_t weight, uint16_t port, uint32_t ttl, bool flush) {
    if (!validName(target)) return false;  // before anything is written
    size_t rdlengthAt = 0;
    if (!recordHeader(owner, Type::SRV, ttl, flush, rdlengthAt)) return false;
    size_t rdataStart = buf_.size();
    push16(priority);
    push16(weight);
    push16(port);
    name(target);  // can't fail: validated above
    finishRecord(section, rdlengthAt, rdataStart);
    return true;
}

bool Message::addTxt(Section section, std::string_view owner, const std::vector<std::string>& items, uint32_t ttl, bool flush) {
    if (items.empty()) return false;  // an empty TXT record must not be created (RFC 6763 section 6)
    for (const auto& item : items)
        if (item.size() > 0xFF) return false;  // a character string's length is one byte
    size_t rdlengthAt = 0;
    if (!recordHeader(owner, Type::TXT, ttl, flush, rdlengthAt)) return false;
    size_t rdataStart = buf_.size();
    for (const auto& item : items) {
        buf_.push_back(static_cast<uint8_t>(item.size()));
        buf_.insert(buf_.end(), item.begin(), item.end());
    }
    finishRecord(section, rdlengthAt, rdataStart);
    return true;
}

bool Message::addNsec(Section section, std::string_view owner, const std::vector<Type>& present, uint32_t ttl, bool flush) {
    if (present.empty()) return false;  // a block with no types must not be included (RFC 4034 section 4.1.2)
    unsigned maxType = 0;
    for (Type t : present) {
        if (t == Type::NSEC || t == Type::ANY) return false;  // those bits must stay clear
        unsigned v = static_cast<unsigned>(t);
        if (v > maxType) maxType = v;
    }
    size_t rdlengthAt = 0;
    if (!recordHeader(owner, Type::NSEC, ttl, flush, rdlengthAt)) return false;
    size_t rdataStart = buf_.size();
    name(owner);  // the 'next domain name' is the owner itself: a two-byte pointer
    buf_.push_back(0);  // window block zero only (RFC 6762 section 6.1)
    unsigned len = maxType / 8 + 1;  // trailing zero octets are omitted
    buf_.push_back(static_cast<uint8_t>(len));
    std::vector<uint8_t> bitmap(len, 0);
    for (Type t : present) {
        unsigned off = static_cast<unsigned>(t);
        bitmap[off / 8] |= static_cast<uint8_t>(0x80 >> (off % 8));  // network bit order
    }
    buf_.insert(buf_.end(), bitmap.begin(), bitmap.end());
    finishRecord(section, rdlengthAt, rdataStart);
    return true;
}

bool Message::record(Section section, std::string_view owner, Type type, uint32_t ttl, bool flush, const uint8_t* rdata, size_t n) {
    if (n > 0xFFFF) return false;
    size_t rdlengthAt = 0;
    if (!recordHeader(owner, type, ttl, flush, rdlengthAt)) return false;
    size_t rdataStart = buf_.size();
    buf_.insert(buf_.end(), rdata, rdata + n);
    finishRecord(section, rdlengthAt, rdataStart);
    return true;
}

bool Message::recordHeader(std::string_view owner, Type type, uint32_t ttl, bool flush, size_t& rdlengthAt) {
    if (!name(owner)) return false;
    push16(static_cast<uint16_t>(type));
    push16(flush ? static_cast<uint16_t>(kClassIn | kFlush) : kClassIn);
    push32(ttl);
    rdlengthAt = buf_.size();
    push16(0);  // patched by finishRecord when the rdata is in
    return true;
}

void Message::finishRecord(Section section, size_t rdlengthAt, size_t rdataStart) {
    patch16(rdlengthAt, static_cast<uint16_t>(buf_.size() - rdataStart));
    counts_[static_cast<size_t>(section)]++;
    patchHeader();
}

void Message::patch16(size_t at, uint16_t v) {
    buf_[at] = static_cast<uint8_t>(v >> 8);
    buf_[at + 1] = static_cast<uint8_t>(v & 0xFF);
}

bool Message::name(std::string_view name) {
    if (!validName(name)) return false;
    std::vector<std::string> labels;
    std::vector<size_t> pos;
    size_t start = 0;
    for (size_t i = 0; i <= name.size(); i++) {
        if (i == name.size() || name[i] == '.') {
            labels.emplace_back(name.substr(start, i - start));
            pos.push_back(start);
            start = i + 1;
        }
    }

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
