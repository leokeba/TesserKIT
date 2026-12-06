// The mDNS wire format (RFC 6762 on RFC 1035's DNS messages).
#include "tesserkit/mdns_wire.h"

#include <cctype>

namespace tesserkit {
namespace mdns {

namespace {

constexpr uint16_t kFlagQr = 0x8000;
constexpr uint16_t kFlagAuthoritative = 0x0400;
constexpr uint16_t kPointer = 0xC000;  // a name pointer's top two bits (RFC 1035 section 4.1.4)

unsigned lowerAt(char c) { return static_cast<unsigned>(tolower(static_cast<unsigned char>(c))); }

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

uint16_t get16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<unsigned>(p[0]) << 8) | p[1]);
}

// Reads one name at `at` in `data`, following compression pointers
// (RFC 1035 section 4.1.4), into `out` with dots between the labels; the
// offset after the name is reported in `next`. Once a pointer is followed,
// the chain may end inside another record, so `next` is the offset after
// the pointer itself. False if a label runs past the end, or a pointer
// points past the end or loops back on itself.
bool readName(const uint8_t* data, size_t n, size_t at, std::string& out, size_t& next) {
    std::vector<size_t> followed;  // offsets jumped to: a second visit is a loop
    size_t resume = 0;  // where the name ends in this record, after the pointer
    bool jumped = false;
    bool terminated = false;
    while (!terminated) {
        if (at >= n) return false;
        uint8_t len = data[at];
        if ((len & 0xC0) == 0xC0) {
            if (at + 1 >= n) return false;
            size_t off = static_cast<size_t>((len & 0x3F) << 8) | data[at + 1];
            for (size_t seen : followed)
                if (seen == off) return false;
            followed.push_back(off);
            if (!jumped) {
                resume = at + 2;
                jumped = true;
            }
            at = off;
            continue;
        }
        if (len == 0) {
            terminated = true;
            at += 1;
            break;
        }
        if (at + 1 + len > n) return false;
        if (!out.empty()) out.push_back('.');  // a separator before each further label
        out.append(reinterpret_cast<const char*>(data + at + 1), len);
        at += 1 + len;
    }
    next = jumped ? resume : at;
    return true;
}

}  // namespace

bool equalName(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (lowerAt(a[i]) != lowerAt(b[i])) return false;
    }
    return true;
}

bool parseQuestions(const uint8_t* data, size_t n, std::vector<Question>& out, bool legacy) {
    if (n < 12) return false;
    // mDNS IDs are zero (RFC 6762 section 18.4); a legacy unicast query
    // carries its own (section 6.7).
    if (!legacy && (data[0] != 0 || data[1] != 0)) return false;
    if (data[2] & 0x80) return false;  // the QR bit: a response, not a query
    out.clear();
    size_t at = 12;
    for (uint16_t i = 0; i < get16(data + 4); i++) {
        Question q;
        size_t next = 0;
        if (!readName(data, n, at, q.name, next)) return false;
        at = next;
        if (at + 4 > n) return false;
        q.type = static_cast<Type>(get16(data + at));
        q.qu = (get16(data + at + 2) & kQu) != 0;
        at += 4;
        out.push_back(std::move(q));
    }
    return true;
}

bool parseAnswers(const uint8_t* data, size_t n, std::vector<Record>& out) {
    if (n < 12) return false;
    if (data[0] != 0 || data[1] != 0) return false;  // mDNS IDs are zero (RFC 6762 section 18.4)
    if (!(data[2] & 0x80)) return false;  // the QR bit: a response, not a query
    out.clear();
    size_t at = 12;
    for (uint16_t i = 0; i < get16(data + 4); i++) {  // skip the questions
        std::string name;
        size_t next = 0;
        if (!readName(data, n, at, name, next)) return false;
        at = next;
        if (at + 4 > n) return false;
        at += 4;
    }
    for (uint16_t i = 0; i < get16(data + 6); i++) {  // the answers
        Record r;
        size_t next = 0;
        if (!readName(data, n, at, r.name, next)) return false;
        at = next;
        if (at + 10 > n) return false;  // type, class, ttl and rdlength
        r.type = static_cast<Type>(get16(data + at));
        r.ttl = (static_cast<uint32_t>(data[at + 4]) << 24) | (static_cast<uint32_t>(data[at + 5]) << 16) |
                (static_cast<uint32_t>(data[at + 6]) << 8) | data[at + 7];
        uint16_t rdlength = get16(data + at + 8);
        at += 10;
        if (at + rdlength > n) return false;
        if (r.type == Type::A) {
            if (rdlength != 4) return false;
            r.ip = (static_cast<uint32_t>(data[at]) << 24) | (static_cast<uint32_t>(data[at + 1]) << 16) |
                   (static_cast<uint32_t>(data[at + 2]) << 8) | data[at + 3];
        }
        at += rdlength;
        out.push_back(std::move(r));
    }
    return true;
}

namespace {

// The full mDNS names of a host and one of its services (RFC 6763 section
// 6.3): <hostname>.local, <type>.local and <hostname>.<type>.local.
std::string hostName(const Host& h) { return h.name + ".local"; }
std::string typeName(const Service& s) { return s.type + ".local"; }
std::string instanceName(const Host& h, const Service& s) { return h.name + "." + s.type + ".local"; }

}  // namespace

bool probe(const Host& host, Message& out) {
    Message m;
    m.query();
    // One question per unique name, type ANY so a single question covers all
    // record types at the name (RFC 6762 section 8.1), with the
    // unicast-response bit so a defending host can answer at once.
    if (!m.addQuestion(hostName(host), Type::ANY, true)) return false;
    for (const Service& s : host.services)
        if (!m.addQuestion(instanceName(host, s), Type::ANY, true)) return false;
    // The proposed records: exactly what the announcement will carry, so a
    // simultaneous probe is tiebroken on the rdata that will be used (RFC
    // 6762 section 8.2).
    const uint8_t ip[4] = {static_cast<uint8_t>(host.ip >> 24), static_cast<uint8_t>(host.ip >> 16),
                           static_cast<uint8_t>(host.ip >> 8), static_cast<uint8_t>(host.ip)};
    if (!m.addA(Message::Section::Authority, hostName(host), ip, kHostTtl, true)) return false;
    for (const Service& s : host.services) {
        const std::string instance = instanceName(host, s);
        // A single-instance service: priority and weight zero.
        if (!m.addSrv(Message::Section::Authority, instance, hostName(host), 0, 0, s.port, kServiceTtl, true)) return false;
        if (!s.txt.empty() && !m.addTxt(Message::Section::Authority, instance, s.txt, kServiceTtl, true)) return false;
    }
    out = m;
    return true;
}

bool announce(const Host& host, Message& out) {
    Message m;
    m.answer();  // QR|AA: an unsolicited response (RFC 6762 section 8.3)
    const uint8_t ip[4] = {static_cast<uint8_t>(host.ip >> 24), static_cast<uint8_t>(host.ip >> 16),
                           static_cast<uint8_t>(host.ip >> 8), static_cast<uint8_t>(host.ip)};
    // The host record is unique: the cache-flush bit is set (section 10.2).
    if (!m.addA(Message::Section::Answer, hostName(host), ip, kHostTtl, true)) return false;
    for (const Service& s : host.services) {
        // The service-type PTR is shared: many hosts offer the same type, so
        // its class carries no cache-flush bit (section 10.2).
        if (!m.addPtr(Message::Section::Answer, typeName(s), instanceName(host, s), kServiceTtl, false)) return false;
        const std::string instance = instanceName(host, s);
        // A single-instance service: priority and weight zero.
        if (!m.addSrv(Message::Section::Answer, instance, hostName(host), 0, 0, s.port, kServiceTtl, true)) return false;
        if (!s.txt.empty() && !m.addTxt(Message::Section::Answer, instance, s.txt, kServiceTtl, true)) return false;
    }
    out = m;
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

void Message::setId(uint16_t id) {
    patch16(0, id);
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
    // The flags and the four section counts (RFC 1035 section 4.1.1); the ID
    // stays as constructed or set by setId().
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
