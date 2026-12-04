// The mDNS wire format (RFC 6762 on RFC 1035's DNS messages): names with
// compression, and the messages an announce-only responder builds or
// receives. Platform-independent: bytes in, bytes out, no sockets (DESIGN
// section 5.2).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tesserkit {
namespace mdns {

enum class Type : uint16_t { A = 1, PTR = 12, TXT = 16, SRV = 33, NSEC = 47, ANY = 255 };

// The Internet class (RFC 1035). In a question, its top bit is the
// unicast-response bit (RFC 6762 section 5.4); in an answer's class, it is
// the cache-flush bit (section 10.2).
constexpr uint16_t kClassIn = 1;
constexpr uint16_t kQu = 0x8000;

// Tesser's TTLs: host records (A) and service records (PTR, SRV, TXT),
// RFC 6762 section 9.
constexpr uint32_t kHostTtl = 120;
constexpr uint32_t kServiceTtl = 4500;

// All mDNS names are case-insensitive (RFC 6762 section 2).
bool equalName(std::string_view a, std::string_view b);

class Message {
public:
    enum class Section : uint8_t { Question, Answer, Authority, Additional };

    // The 12-byte header (RFC 1035 section 4.1.1), patched as the message grows.
    Message() { buf_.resize(12); }

    // A Multicast DNS query: ID zero, QR=0, no other flags (RFC 6762
    // sections 18.4 and 18.6 to 18.8).
    void query();
    // A response with the authoritative bit set (announcements, RFC 6762
    // section 8.3).
    void answer(bool authoritative = true);

    bool addQuestion(std::string_view name, Type type, bool qu = false);

    const std::vector<uint8_t>& bytes() const { return buf_; }

private:
    // Writes `name` at the buffer's end, compressed against what is already
    // in it (RFC 1035 section 4.1.4). False if it has an empty label or is
    // longer than 255 bytes.
    bool name(std::string_view name);
    void patchHeader();
    void push16(uint16_t v);

    std::vector<uint8_t> buf_;                      // the message, its 12-byte header first
    uint16_t flags_ = 0;
    uint16_t counts_[4] = {0, 0, 0, 0};            // questions, answers, authorities, additionals
    std::vector<std::pair<std::string, size_t>> names_;  // lowercased name -> its offset
};

}  // namespace mdns
}  // namespace tesserkit
