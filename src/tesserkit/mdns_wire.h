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
// unicast-response bit (RFC 6762 section 5.4); in a record's class, it is
// the cache-flush bit (section 10.2) -- the same position, so the two
// constants are equal on purpose.
constexpr uint16_t kClassIn = 1;
constexpr uint16_t kQu = 0x8000;
constexpr uint16_t kFlush = 0x8000;

// Tesser's TTLs: host records (A) and service records (PTR, SRV, TXT),
// RFC 6762 section 9.
constexpr uint32_t kHostTtl = 120;
constexpr uint32_t kServiceTtl = 4500;

// A legacy unicast response's records keep their TTLs at this or below
// (RFC 6762 section 6.7): the querier is a plain DNS client that caches them.
constexpr uint32_t kLegacyUnicastTtl = 10;

// All mDNS names are case-insensitive (RFC 6762 section 2).
bool equalName(std::string_view a, std::string_view b);

// One question of a query message (RFC 1035 section 4.1.2): the name,
// expanded; the type; and the unicast-response bit from the class field.
struct Question {
    std::string name;
    Type type = Type::A;
    bool qu = false;
};

// The questions of a Multicast DNS query: the 12-byte header, then QDCOUNT
// questions, with compression pointers followed loop-safely. False if the
// bytes hold fewer than that, a name runs past the end or loops, or the
// message is not an mDNS query (the QR bit set, or -- when `legacy` is false
// -- a non-zero ID: RFC 6762 sections 18.4 and 6.7). The other sections --
// a query's known answers -- are never read.
bool parseQuestions(const uint8_t* data, size_t n, std::vector<Question>& out, bool legacy = false);

// A record of a response's Answer Section (RFC 1035 section 4.1.3): the
// owner name expanded; and for an A record, its IPv4 address as
// (a << 24) | ... in `ip` (all zero for the other types).
struct Record {
    std::string name;
    Type type = Type::A;
    uint32_t ttl = 0;
    uint32_t ip = 0;
};

// The records of a response's Answer Section: the questions are skipped,
// then ANCOUNT records, with compression pointers followed loop-safely.
// False if the bytes hold fewer than that, a name runs past the end or
// loops, an A record's rdata is not four bytes, or the message is not an
// mDNS response (a non-zero ID, or the QR bit clear). `out` is cleared
// first.
bool parseAnswers(const uint8_t* data, size_t n, std::vector<Record>& out);

class Message;

// What a Tesser node registers over mDNS (DESIGN section 5.2): its host
// record and one set of records per service.
struct Service {
    std::string type;  // "_http._tcp": without the .local suffix
    uint16_t port = 0;
    std::vector<std::string> txt;  // "api=/api", ...
};

struct Host {
    std::string name;  // the hostname, without the .local suffix
    uint32_t ip = 0;   // a.b.c.d as (a << 24) | (b << 16) | (c << 8) | d
    std::vector<Service> services;
};

// The probe of RFC 6762 section 8.1: one question per unique name -- the
// host name and each instance name -- of type ANY with the unicast-response
// bit, and in the Authority Section the proposed records (section 8.2):
// exactly the records the announcement will carry, so a simultaneous probe
// is tiebroken on the rdata that will be used. A service without TXT
// strings gets no TXT record: an empty one must not be created (RFC 6763
// section 6). False if a name is invalid; `out` is left untouched then.
bool probe(const Host& host, Message& out);

// The announcement of RFC 6762 section 8.3: an unsolicited response whose
// Answer Section holds the service-type PTR records (shared: no cache-flush
// bit, section 10.2) and the unique records -- the host's A record and each
// instance's SRV and TXT -- with the cache-flush bit set. False if a name
// is invalid; `out` is left untouched then.
bool announce(const Host& host, Message& out);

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

    // The header's ID (RFC 1035 section 4.1.1): zero in every multicast DNS
    // message (RFC 6762 section 18.4), and the echoed query's ID in a legacy
    // unicast response (RFC 6762 section 6.7).
    void setId(uint16_t id);

    bool addQuestion(std::string_view name, Type type, bool qu = false);

    // An A record (RFC 1035 section 3.4): the IPv4 address in the rdata.
    // The cache-flush bit goes on the class of unique records only (RFC
    // 6762 section 10.2).
    bool addA(Section section, std::string_view name, const uint8_t ip[4], uint32_t ttl, bool flush);

    // A PTR record (RFC 1035 section 3.3): the pointer target, a domain
    // name written compressed in the rdata. The service-type record
    // (_http._tcp.local) is shared and its class has no cache-flush bit
    // (RFC 6762 section 10.2); an instance's PTR is unique.
    bool addPtr(Section section, std::string_view name, std::string_view target, uint32_t ttl, bool flush);

    // An SRV record (RFC 6762 section 6.3): priority, weight and port as
    // two-byte fields, then the target's domain name compressed in the
    // rdata. Unique: its class carries the cache-flush bit.
    bool addSrv(Section section, std::string_view name, std::string_view target, uint16_t priority, uint16_t weight, uint16_t port, uint32_t ttl, bool flush);

    // A TXT record (RFC 6763 section 6): character strings, each at most
    // 255 bytes, length-prefixed. An empty list is refused: a responder
    // must not create an empty TXT record. Unique: its class carries the
    // cache-flush bit.
    bool addTxt(Section section, std::string_view name, const std::vector<std::string>& items, uint32_t ttl, bool flush);

    // An NSEC record in the restricted mDNS form (RFC 6762 section 6.1):
    // the 'next domain name' is the record's own name, so it takes exactly
    // two bytes as a pointer; one type bit map, block zero only; the
    // bitmap lists the types that exist at the owner name -- present must
    // not be empty, and the NSEC and ANY bits must stay clear. The ttl is
    // what the missing record would have had. Unique: its class carries
    // the cache-flush bit.
    bool addNsec(Section section, std::string_view name, const std::vector<Type>& present, uint32_t ttl, bool flush);

    const std::vector<uint8_t>& bytes() const { return buf_; }

private:
    // Writes `name` at the buffer's end, compressed against what is already
    // in it (RFC 1035 section 4.1.4). False if it has an empty label or is
    // longer than 255 bytes.
    bool name(std::string_view name);
    // A record's fixed fields (RFC 1035 section 4.1.3): the owner name,
    // compressed; type; class with the cache-flush bit when `flush`; TTL;
    // and a zeroed rdlength, whose offset is reported in `rdlengthAt`.
    bool recordHeader(std::string_view owner, Type type, uint32_t ttl, bool flush, size_t& rdlengthAt);
    // Patches the rdlength of the rdata written since `rdataStart`, counts
    // the record in its section and patches the header.
    void finishRecord(Section section, size_t rdlengthAt, size_t rdataStart);
    // One resource record with fixed rdata bytes. False if the name can't
    // be written or the rdata would not fit an rdlength.
    bool record(Section section, std::string_view owner, Type type, uint32_t ttl, bool flush, const uint8_t* rdata, size_t n);
    void patchHeader();
    void patch16(size_t at, uint16_t v);
    void push16(uint16_t v);
    void push32(uint32_t v);

    std::vector<uint8_t> buf_;                      // the message, its 12-byte header first
    uint16_t flags_ = 0;
    uint16_t counts_[4] = {0, 0, 0, 0};            // questions, answers, authorities, additionals
    std::vector<std::pair<std::string, size_t>> names_;  // lowercased name -> its offset
};

}  // namespace mdns
}  // namespace tesserkit
