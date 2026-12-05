// The mDNS wire format (docs/DESIGN.md section 5.2): names with compression,
// and the messages an announce-only responder builds or receives.
// The expected packets are built byte by byte from RFC 1035's layout
// (section 4.1) and RFC 6762's rules.
#pragma once

#include <string>
#include <vector>

#include "check.h"
#include "tesserkit/mdns_wire.h"

namespace mdns_wire_cases {

using tesserkit::mdns::kHostTtl;
using tesserkit::mdns::kServiceTtl;
using tesserkit::mdns::Host;
using tesserkit::mdns::Message;
using tesserkit::mdns::Question;
using tesserkit::mdns::Record;
using tesserkit::mdns::Service;
using tesserkit::mdns::Type;
using tesserkit::mdns::announce;
using tesserkit::mdns::parseAnswers;
using tesserkit::mdns::parseQuestions;
using tesserkit::mdns::probe;

std::string hex(uint8_t v) {
    static const char* d = "0123456789abcdef";
    return std::string("0x") + d[v >> 4] + d[v & 0xF];
}

// Appends exactly `n` bytes to `out`: operator+= would stop at the first NUL,
// and a packet's bytes are its bytes.
void raw(std::string& out, const char* p, size_t n) { out.append(p, n); }

// `got` against the expected packet, byte by byte.
void expectBytes(const std::vector<uint8_t>& got, const std::string& want) {
    if (got.size() != want.size()) {
        check::fail(__FILE__, __LINE__, "packet size " + std::to_string(got.size()) + " != " +
                        std::to_string(want.size()));
        return;
    }
    for (size_t i = 0; i < got.size(); i++) {
        if (got[i] != static_cast<uint8_t>(want[i])) {
            check::fail(__FILE__, __LINE__, "byte " + std::to_string(i) + ": got " + hex(got[i]) +
                            ", want " + hex(static_cast<uint8_t>(want[i])));
            return;
        }
    }
}

// What avahi and dns-sd send for `dns-sd -Q myhost.local A`: ID zero, no
// flags (a query), one question, the name in labels, type A, class IN.
TEST(mdns_query_packet) {
    Message m;
    m.query();
    CHECK(m.addQuestion("myhost.local", Type::A));
    std::string want;
    raw(want, "\x00\x00", 2);                 // ID
    raw(want, "\x00\x00", 2);                 // flags: QR=0, nothing else (RFC 6762 section 18)
    raw(want, "\x00\x01"                      // QDCOUNT
               "\x00\x00"                     // ANCOUNT
               "\x00\x00"                     // NSCOUNT
               "\x00\x00", 8);                // ARCOUNT
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);  // the question's name
    raw(want, "\x00\x01", 2);                 // type A
    raw(want, "\x00\x01", 2);                 // class IN
    expectBytes(m.bytes(), want);
}

// The unicast-response (QU) bit is the top bit of a question's class
// (RFC 6762 section 5.4).
TEST(mdns_query_qu_bit) {
    Message m;
    m.query();
    CHECK(m.addQuestion("myhost.local", Type::A, true));
    std::string want;
    raw(want, "\x00\x00" "\x00\x00"
               "\x00\x01" "\x00\x00" "\x00\x00" "\x00\x00", 12);  // ID, flags, counts
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);         // the question's name
    raw(want, "\x00\x01", 2);                                     // type A
    raw(want, "\x80\x01", 2);                                     // class IN | QU
    expectBytes(m.bytes(), want);
}

// Two questions sharing the ".local" suffix: the second name is its first
// label and a pointer to the ".local" already written (RFC 1035 section
// 4.1.4). "local" starts at offset 19 (0x13): after the 12-byte header,
// "myhost" takes 7 bytes.
TEST(mdns_name_compression) {
    Message m;
    m.query();
    CHECK(m.addQuestion("myhost.local", Type::A));
    CHECK(m.addQuestion("otherhost.local", Type::A));
    std::string want;
    raw(want, "\x00\x00" "\x00\x00"
               "\x00\x02" "\x00\x00" "\x00\x00" "\x00\x00", 12);   // ID, flags, counts
    raw(want, "\x06" "myhost" "\x05" "local" "\x00" "\x00\x01" "\x00\x01", 18);
    raw(want, "\x09" "otherhost" "\xC0\x13" "\x00\x01" "\x00\x01", 16);
    expectBytes(m.bytes(), want);
}

// Compression is case-insensitive (RFC 6762 section 2): the second name's
// "LOCAL" is compressed against the first's "local", so the packets are
// identical byte for byte.
TEST(mdns_name_compression_case_insensitive) {
    Message m;
    m.query();
    CHECK(m.addQuestion("myhost.local", Type::A));
    CHECK(m.addQuestion("otherhost.LOCAL", Type::A));
    std::string want;
    raw(want, "\x00\x00" "\x00\x00"
               "\x00\x02" "\x00\x00" "\x00\x00" "\x00\x00", 12);   // ID, flags, counts
    raw(want, "\x06" "myhost" "\x05" "local" "\x00" "\x00\x01" "\x00\x01", 18);
    raw(want, "\x09" "otherhost" "\xC0\x13" "\x00\x01" "\x00\x01", 16);
    expectBytes(m.bytes(), want);
}

// A label over 63 characters, or a name over 255 bytes, is refused, and the
// message is left as it was (RFC 1035 section 4.1.3).
TEST(mdns_name_too_long) {
    Message m;
    m.query();
    CHECK(m.addQuestion("myhost.local", Type::A));
    size_t before = m.bytes().size();
    CHECK(!m.addQuestion(std::string(64, 'a') + ".local", Type::A));
    std::string longName;
    for (int i = 0; i < 30; i++) longName += "abcdefghijklmn.";  // 15 labels of 14: 285 bytes
    CHECK(!m.addQuestion(longName, Type::A));
    CHECK_EQ(m.bytes().size(), before);
}

// Names compare case-insensitively (RFC 6762 section 2).
TEST(mdns_equal_name) {
    using tesserkit::mdns::equalName;
    CHECK(equalName("MyHost.LOCAL", "myhost.local"));
    CHECK(equalName("_HTTP._TCP.local", "_http._tcp.local"));
    CHECK(!equalName("myhost.local", "myhost2.local"));
    CHECK(!equalName("myhost.local", "myhost"));
}

// An A record in the answer section (RFC 1035 section 3.4): owner name,
// type A, class IN with the cache-flush bit (it is a unique record, RFC
// 6762 section 10.2), TTL, rdlength 4, the address.
TEST(mdns_a_record) {
    Message m;
    m.answer();  // QR=1, AA=1 -> flags 0x8400
    const uint8_t ip[4] = {192, 168, 1, 59};
    CHECK(m.addA(Message::Section::Answer, "myhost.local", ip, kHostTtl, true));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"                      // ID, flags: QR=1, AA=1
               "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);  // counts
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);  // owner name
    raw(want, "\x00\x01", 2);                 // type A
    raw(want, "\x80\x01", 2);                 // class IN | cache-flush
    raw(want, "\x00\x00\x00\x78", 4);         // TTL 120 s
    raw(want, "\x00\x04", 2);                 // rdlength
    raw(want, "\xc0\xa8\x01\x3b", 4);         // 192.168.1.59
    expectBytes(m.bytes(), want);
}

// The cache-flush bit is a flag, not a rule: without it the class is plain IN.
TEST(mdns_a_record_no_flush) {
    Message m;
    m.answer();
    const uint8_t ip[4] = {10, 0, 0, 2};
    CHECK(m.addA(Message::Section::Answer, "myhost.local", ip, kHostTtl, false));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"
               "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(want, "\x00\x01", 2);                 // type A
    raw(want, "\x00\x01", 2);                 // class IN
    raw(want, "\x00\x00\x00\x78", 4);         // TTL 120 s
    raw(want, "\x00\x04", 2);                 // rdlength
    raw(want, "\x0a\x00\x00\x02", 4);         // 10.0.0.2
    expectBytes(m.bytes(), want);
}

// A service-type PTR (RFC 6762 section 6.5): the shared record, so its class
// has no cache-flush bit; the target is compressed against the owner name's
// "_http._tcp.local" suffix, which starts at offset 12 (0x0C).
TEST(mdns_ptr_record) {
    Message m;
    m.answer();
    CHECK(m.addPtr(Message::Section::Answer, "_http._tcp.local", "myhost._http._tcp.local", kServiceTtl, false));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"                      // ID, flags: QR=1, AA=1
               "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);  // counts
    raw(want, "\x05" "_http" "\x04" "_tcp" "\x05" "local" "\x00", 18);  // owner name
    raw(want, "\x00\x0c", 2);                 // type PTR
    raw(want, "\x00\x01", 2);                 // class IN (shared: no flush)
    raw(want, "\x00\x00\x11\x94", 4);         // TTL 4500 s
    raw(want, "\x00\x09", 2);                 // rdlength
    raw(want, "\x06" "myhost" "\xC0\x0C", 9); // target: label + pointer to offset 12
    expectBytes(m.bytes(), want);
}

// An instance's PTR is unique (flush set), and its target compresses against
// the owner name's "local" suffix, which starts at offset 30 (0x1E).
TEST(mdns_ptr_instance_record) {
    Message m;
    m.answer();
    CHECK(m.addPtr(Message::Section::Answer, "myhost._http._tcp.local", "myhost.local", kServiceTtl, true));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"
               "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);
    raw(want, "\x06" "myhost" "\x05" "_http" "\x04" "_tcp" "\x05" "local" "\x00", 25);  // owner name
    raw(want, "\x00\x0c", 2);                 // type PTR
    raw(want, "\x80\x01", 2);                 // class IN | cache-flush
    raw(want, "\x00\x00\x11\x94", 4);         // TTL 4500 s
    raw(want, "\x00\x09", 2);                 // rdlength
    raw(want, "\x06" "myhost" "\xC0\x1E", 9); // target: label + pointer to offset 30
    expectBytes(m.bytes(), want);
}

// A bad target is refused before anything is written (RFC 1035 section 4.1.3).
TEST(mdns_ptr_bad_target) {
    Message m;
    m.answer();
    CHECK(!m.addPtr(Message::Section::Answer, "_http._tcp.local", "bad..local", kServiceTtl, true));
    CHECK_EQ(m.bytes().size(), size_t(12));  // the header only
}

// An SRV record (RFC 6762 section 6.3): priority, weight and port as
// two-byte fields, then the target name compressed against the owner's
// "local" suffix at offset 30 (0x1E). Unique: cache-flush set.
TEST(mdns_srv_record) {
    Message m;
    m.answer();
    CHECK(m.addSrv(Message::Section::Answer, "myhost._http._tcp.local", "myhost.local", 10, 5, 8080, kServiceTtl, true));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"
               "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);
    raw(want, "\x06" "myhost" "\x05" "_http" "\x04" "_tcp" "\x05" "local" "\x00", 25);  // owner name
    raw(want, "\x00\x21", 2);                 // type SRV (33)
    raw(want, "\x80\x01", 2);                 // class IN | cache-flush
    raw(want, "\x00\x00\x11\x94", 4);         // TTL 4500 s
    raw(want, "\x00\x0f", 2);                 // rdlength
    raw(want, "\x00\x0a" "\x00\x05" "\x1f\x90", 6);  // priority 10, weight 5, port 8080
    raw(want, "\x06" "myhost" "\xC0\x1E", 9); // target: label + pointer to offset 30
    expectBytes(m.bytes(), want);
}

// A TXT record (RFC 6763 section 6): character strings, each a length byte
// then its bytes. Unique: cache-flush set.
TEST(mdns_txt_record) {
    Message m;
    m.answer();
    const std::vector<std::string> items = {"api=/api", "tesser=1"};
    CHECK(m.addTxt(Message::Section::Answer, "myhost._http._tcp.local", items, kServiceTtl, true));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"
               "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);
    raw(want, "\x06" "myhost" "\x05" "_http" "\x04" "_tcp" "\x05" "local" "\x00", 25);  // owner name
    raw(want, "\x00\x10", 2);                 // type TXT (16)
    raw(want, "\x80\x01", 2);                 // class IN | cache-flush
    raw(want, "\x00\x00\x11\x94", 4);         // TTL 4500 s
    raw(want, "\x00\x12", 2);                 // rdlength
    raw(want, "\x08" "api=/api" "\x08" "tesser=1", 18);  // two character strings
    expectBytes(m.bytes(), want);
}

// An empty TXT record must not be created (RFC 6763 section 6), and a
// character string over 255 bytes has no length byte.
TEST(mdns_txt_refused) {
    Message m;
    m.answer();
    CHECK(!m.addTxt(Message::Section::Answer, "myhost._http._tcp.local", {}, kServiceTtl, true));
    const std::vector<std::string> tooLong{std::string(256, 'x')};
    CHECK(!m.addTxt(Message::Section::Answer, "myhost._http._tcp.local", tooLong, kServiceTtl, true));
    CHECK_EQ(m.bytes().size(), size_t(12));  // the header only
}

// An NSEC in the restricted mDNS form (RFC 6762 section 6.1): the 'next
// domain name' is the owner itself, a two-byte pointer to offset 12; block
// zero only; the bitmap lists what exists at the owner -- here just A, so
// one byte with bit 1 (network bit order: 0x40). The TTL is what the
// missing record would have had.
TEST(mdns_nsec_record) {
    Message m;
    m.answer();
    CHECK(m.addNsec(Message::Section::Additional, "myhost.local", {Type::A}, kHostTtl, true));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"
               "\x00\x00" "\x00\x00" "\x00\x00" "\x00\x01", 12);  // one additional
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);  // owner name
    raw(want, "\x00\x2f", 2);                 // type NSEC (47)
    raw(want, "\x80\x01", 2);                 // class IN | cache-flush
    raw(want, "\x00\x00\x00\x78", 4);         // TTL: what an A record would have had
    raw(want, "\x00\x05", 2);                 // rdlength
    raw(want, "\xC0\x0C" "\x00" "\x01" "\x40", 5);  // pointer to offset 12; block 0, len 1, bit A
    expectBytes(m.bytes(), want);
}

// Two types in the bitmap: TXT (16) sets byte 2's top bit, SRV (33) sets
// byte 4's next bit down; trailing zero octets are omitted, so the length
// is 5.
TEST(mdns_nsec_bitmap) {
    Message m;
    m.answer();
    CHECK(m.addNsec(Message::Section::Additional, "myhost._http._tcp.local", {Type::SRV, Type::TXT}, kServiceTtl, true));
    std::string want;
    raw(want, "\x00\x00" "\x84\x00"
               "\x00\x00" "\x00\x00" "\x00\x00" "\x00\x01", 12);  // one additional
    raw(want, "\x06" "myhost" "\x05" "_http" "\x04" "_tcp" "\x05" "local" "\x00", 25);  // owner name
    raw(want, "\x00\x2f", 2);                 // type NSEC (47)
    raw(want, "\x80\x01", 2);                 // class IN | cache-flush
    raw(want, "\x00\x00\x11\x94", 4);         // TTL 4500 s
    raw(want, "\x00\x09", 2);                 // rdlength
    raw(want, "\xC0\x0C" "\x00" "\x05" "\x00\x00\x80\x00\x40", 9);  // pointer; block 0, len 5
    expectBytes(m.bytes(), want);
}

// A block with no types must not be included, and the NSEC bit itself must
// stay clear of the bitmap (RFC 6762 section 6.1).
TEST(mdns_nsec_refused) {
    Message m;
    m.answer();
    CHECK(!m.addNsec(Message::Section::Additional, "myhost.local", {}, kHostTtl, true));
    const std::vector<Type> withNsec = {Type::A, Type::NSEC};
    CHECK(!m.addNsec(Message::Section::Additional, "myhost.local", withNsec, kHostTtl, true));
    CHECK_EQ(m.bytes().size(), size_t(12));  // the header only
}

// What dns-sd sends for `dns-sd -Q myhost.local A` (RFC 1035 section
// 4.1.2): ID zero, no flags, one question; dns-sd sets the unicast-response
// bit in the class field.
TEST(mdns_query_question) {
    std::string in;
    raw(in, "\x00\x00" "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00" "\x00\x00", 12);
    raw(in, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(in, "\x00\x01" "\x80\x01", 4);  // A, IN | QU
    std::vector<Question> q;
    CHECK(parseQuestions(reinterpret_cast<const uint8_t*>(in.data()), in.size(), q));
    CHECK_EQ(q.size(), size_t(1));
    if (q.empty()) return;  // a failed parse leaves nothing to look at
    CHECK_EQ(q[0].name, std::string("myhost.local"));
    CHECK_EQ(q[0].type, Type::A);
    CHECK(q[0].qu);
}

// A probe whose second question compresses its "local" label against the
// first (it starts at offset 19 = 0x13), as avahi sends one.
TEST(mdns_query_compressed) {
    std::string in;
    raw(in, "\x00\x00" "\x00\x00" "\x00\x02" "\x00\x00" "\x00\x00" "\x00\x00", 12);
    raw(in, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(in, "\x00\x01" "\x80\x01", 4);  // A, IN | QU
    raw(in, "\x05" "other" "\xC0\x13", 8);  // other. + pointer to offset 19
    raw(in, "\x00\x0c" "\x00\x01", 4);  // PTR, IN (no QU)
    std::vector<Question> q;
    CHECK(parseQuestions(reinterpret_cast<const uint8_t*>(in.data()), in.size(), q));
    CHECK_EQ(q.size(), size_t(2));
    if (q.size() != 2) return;
    CHECK_EQ(q[0].name, std::string("myhost.local"));
    CHECK_EQ(q[1].name, std::string("other.local"));
    CHECK_EQ(q[1].type, Type::PTR);
    CHECK(!q[1].qu);
}

// Not a query: shorter than the header, a non-zero ID (RFC 6762 section
// 18.4), the QR bit set -- and a name whose pointer loops on itself.
TEST(mdns_query_refused) {
    std::vector<Question> q;
    auto parse = [](const std::string& in, std::vector<Question>& out) {
        return parseQuestions(reinterpret_cast<const uint8_t*>(in.data()), in.size(), out);
    };

    std::string in;
    raw(in, "\x00\x00" "\x00\x00", 4);
    CHECK(!parse(in, q));  // shorter than the header

    in.clear();
    raw(in, "\x12\x34" "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00" "\x00\x00", 12);
    raw(in, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(in, "\x00\x01" "\x80\x01", 4);
    CHECK(!parse(in, q));  // the ID is not zero

    in[0] = 0;
    in[1] = 0;
    in[2] = static_cast<char>(0x84);
    CHECK(!parse(in, q));  // the QR bit: a response, not a query

    in.clear();
    raw(in, "\x00\x00" "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00" "\x00\x00", 12);
    raw(in, "\xC0\x0C" "\x00\x01" "\x80\x01", 6);  // the name points at itself
    CHECK(!parse(in, q));
}

// The probe of RFC 6762 section 8.1: one ANY question per unique name --
// the host name and each instance name -- with the unicast-response bit; in
// the Authority Section the proposed records (section 8.2), which are
// exactly what the announcement will carry.
TEST(mdns_probe) {
    Host host;
    host.name = "myhost";
    host.ip = 0xC0A8012A;  // 192.168.1.42
    Service http;
    http.type = "_http._tcp";
    http.port = 80;
    http.txt = {"api=/api", "ws=/ws"};
    host.services.push_back(http);

    Message m;
    CHECK(probe(host, m));
    std::string want;
    raw(want, "\x00\x00", 2);  // ID zero (RFC 6762 section 18.4)
    raw(want, "\x00\x00", 2);  // flags: a query
    raw(want, "\x00\x02"       // QDCOUNT: the host name and the instance
               "\x00\x00"      // ANCOUNT
               "\x00\x03"      // NSCOUNT: the proposed A, SRV and TXT
               "\x00\x00", 8); // ARCOUNT
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);  // myhost.local
    raw(want, "\x00\xff" "\x80\x01", 4);  // ANY, IN | QU (section 8.1)
    raw(want, "\x06" "myhost" "\x05" "_http" "\x04" "_tcp" "\xC0\x13", 20);  // the instance; "local" at offset 19
    raw(want, "\x00\xff" "\x80\x01", 4);  // ANY, IN | QU
    raw(want, "\xC0\x0C", 2);             // myhost.local: the proposed A (section 8.2)
    raw(want, "\x00\x01" "\x80\x01" "\x00\x00\x00\x78" "\x00\x04", 10);  // A, flush, TTL 120
    raw(want, "\xC0\xA8\x01\x2A", 4);     // 192.168.1.42
    raw(want, "\xC0\x1E", 2);             // the instance (offset 30): the proposed SRV
    raw(want, "\x00\x21" "\x80\x01" "\x00\x00\x11\x94" "\x00\x08", 10);  // SRV, flush, TTL 4500
    raw(want, "\x00\x00" "\x00\x00" "\x00\x50", 6);  // priority 0, weight 0, port 80
    raw(want, "\xC0\x0C", 2);             // target myhost.local
    raw(want, "\xC0\x1E", 2);             // the instance: the proposed TXT
    raw(want, "\x00\x10" "\x80\x01" "\x00\x00\x11\x94" "\x00\x10", 10);  // TXT, flush, TTL 4500
    raw(want, "\x08" "api=/api" "\x06" "ws=/ws", 16);
    expectBytes(m.bytes(), want);

    // And the questions parse back: both ANY with the unicast-response bit.
    std::vector<Question> q;
    CHECK(parseQuestions(reinterpret_cast<const uint8_t*>(m.bytes().data()), m.bytes().size(), q));
    CHECK_EQ(q.size(), size_t(2));
    if (q.size() != 2) return;
    CHECK_EQ(q[0].name, std::string("myhost.local"));
    CHECK_EQ(q[1].name, std::string("myhost._http._tcp.local"));
    CHECK_EQ(q[0].type, Type::ANY);
    CHECK_EQ(q[1].type, Type::ANY);
    CHECK(q[0].qu);
    CHECK(q[1].qu);
}

// An invalid name refuses the whole message and leaves `out` at its header.
TEST(mdns_probe_refused) {
    Message out;
    Host host;
    host.ip = 0xC0A8012A;
    Service http;
    http.type = "_http._tcp";
    http.port = 80;
    http.txt = {"api=/api"};

    CHECK(!probe(host, out));  // no host name: an empty label in .local
    CHECK_EQ(out.bytes().size(), size_t(12));

    host.name = "myhost";
    host.services.push_back(http);
    Service bad;
    bad.type = "";  // myhost..local has an empty label
    host.services.push_back(bad);
    CHECK(!probe(host, out));
    CHECK_EQ(out.bytes().size(), size_t(12));
}

// The announcement of RFC 6762 section 8.3: an unsolicited response (QR|AA)
// whose Answer Section holds the service-type PTR record -- shared, so no
// cache-flush bit -- and the unique records, the host's A and each
// instance's SRV and TXT, with the cache-flush bit set (section 10.2).
TEST(mdns_announce) {
    Host host;
    host.name = "myhost";
    host.ip = 0xC0A8012A;  // 192.168.1.42
    Service http;
    http.type = "_http._tcp";
    http.port = 80;
    http.txt = {"api=/api", "ws=/ws"};
    host.services.push_back(http);

    Message m;
    CHECK(announce(host, m));
    std::string want;
    raw(want, "\x00\x00", 2);  // ID zero
    raw(want, "\x84\x00", 2);  // flags: QR|AA (an unsolicited response)
    raw(want, "\x00\x00"       // QDCOUNT
               "\x00\x04"      // ANCOUNT: A, PTR, SRV and TXT
               "\x00\x00"      // NSCOUNT
               "\x00\x00", 8); // ARCOUNT
    raw(want, "\x06" "myhost" "\x05" "local" "\x00", 14);  // myhost.local (offset 12)
    raw(want, "\x00\x01" "\x80\x01" "\x00\x00\x00\x78" "\x00\x04", 10);  // A, flush, TTL 120
    raw(want, "\xC0\xA8\x01\x2A", 4);  // 192.168.1.42
    raw(want, "\x05" "_http" "\x04" "_tcp" "\xC0\x13", 13);  // _http._tcp.local; "local" at offset 19
    raw(want, "\x00\x0c" "\x00\x01" "\x00\x00\x11\x94" "\x00\x09", 10);  // PTR, no flush, TTL 4500
    raw(want, "\x06" "myhost" "\xC0\x28", 9);  // target; "_http._tcp.local" at offset 40
    raw(want, "\xC0\x3F", 2);  // the instance (offset 63): SRV
    raw(want, "\x00\x21" "\x80\x01" "\x00\x00\x11\x94" "\x00\x08", 10);  // SRV, flush, TTL 4500
    raw(want, "\x00\x00" "\x00\x00" "\x00\x50", 6);  // priority 0, weight 0, port 80
    raw(want, "\xC0\x0C", 2);  // target myhost.local (offset 12)
    raw(want, "\xC0\x3F", 2);  // the instance: TXT
    raw(want, "\x00\x10" "\x80\x01" "\x00\x00\x11\x94" "\x00\x10", 10);  // TXT, flush, TTL 4500
    raw(want, "\x08" "api=/api" "\x06" "ws=/ws", 16);
    expectBytes(m.bytes(), want);
}

// A host with two services: each gets its own PTR, SRV and TXT, and the
// service-type names share "_tcp.local" once the first is in.
TEST(mdns_announce_two_services) {
    auto makeHost = [](size_t n) {
        Host host;
        host.name = "myhost";
        host.ip = 0xC0A8012A;
        for (size_t i = 0; i < n; i++) {
            Service s;
            s.type = (i == 0 ? "_http._tcp" : "_tesser._tcp");
            s.port = static_cast<uint16_t>(80 + i);
            s.txt = {"api=/api", "ws=/ws"};
            host.services.push_back(s);
        }
        return host;
    };

    Message one, two;
    CHECK(announce(makeHost(1), one));
    CHECK(announce(makeHost(2), two));
    // Seven answer records: A, then PTR/SRV/TXT for each service. The header
    // is ID[0..1], flags[2..3], QDCOUNT[4..5], ANCOUNT[6..7] (RFC 1035 4.1.1).
    CHECK_EQ(two.bytes()[7], uint8_t(0x07));  // ANCOUNT low byte
    CHECK_EQ(two.bytes().size(), size_t(197));  // "_tcp.local" shared between the types
    // Adding a service appends its records: everything before them is unchanged.
    bool same = one.bytes().size() < two.bytes().size();
    for (size_t i = 12; same && i < one.bytes().size(); i++)
        same = one.bytes()[i] == two.bytes()[i];
    CHECK(same);
}

// A response's Answer Section: the question is skipped, the owner name is a
// pointer to it (offset 12 = 0x0C), and the A record's rdata is its address.
TEST(mdns_answer_a_record) {
    std::string in;
    raw(in, "\x00\x00" "\x84\x00" "\x00\x01" "\x00\x01" "\x00\x00" "\x00\x00", 12);  // QR|AA
    raw(in, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(in, "\x00\x01" "\x00\x01", 4);  // A, IN
    raw(in, "\xC0\x0C", 2);             // owner: pointer to the question's name
    raw(in, "\x00\x01" "\x80\x01", 4);  // A, IN | cache-flush
    raw(in, "\x00\x00\x00\x78", 4);     // ttl 120
    raw(in, "\x00\x04" "\xC0\xA8\x01\x64", 6);  // rdlength 4: 192.168.1.100
    std::vector<Record> r;
    CHECK(parseAnswers(reinterpret_cast<const uint8_t*>(in.data()), in.size(), r));
    CHECK_EQ(r.size(), size_t(1));
    if (r.empty()) return;  // a failed parse leaves nothing to look at
    CHECK_EQ(r[0].name, std::string("myhost.local"));
    CHECK_EQ(r[0].type, Type::A);
    CHECK_EQ(r[0].ttl, kHostTtl);
    CHECK_EQ(r[0].ip, 0xC0A80164u);
}

// An uncompressed owner name, and a non-A record whose `ip` stays zero: the
// rdata is skipped whole, whatever it holds.
TEST(mdns_answer_other_types) {
    std::string in;
    raw(in, "\x00\x00" "\x84\x00" "\x00\x01" "\x00\x02" "\x00\x00" "\x00\x00", 12);
    raw(in, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(in, "\x00\x01" "\x00\x01", 4);  // A, IN
    raw(in, "\x05" "other" "\x05" "local" "\x00", 13);  // the owner, in full
    raw(in, "\x00\x01" "\x80\x01", 4);  // A, IN | cache-flush
    raw(in, "\x00\x00\x02\x58", 4);     // ttl 600
    raw(in, "\x00\x04" "\x0A\x00\x00\x01", 6);  // 10.0.0.1
    raw(in, "\xC0\x0C", 2);             // the second owner: a pointer
    raw(in, "\x00\x10" "\x80\x01", 4);  // TXT, IN | cache-flush
    raw(in, "\x00\x00\x11\x94", 4);     // ttl 4500
    raw(in, "\x00\x03" "\x02" "ab", 5);  // one character string, "ab"
    std::vector<Record> r;
    CHECK(parseAnswers(reinterpret_cast<const uint8_t*>(in.data()), in.size(), r));
    CHECK_EQ(r.size(), size_t(2));
    if (r.size() != 2) return;
    CHECK_EQ(r[0].name, std::string("other.local"));
    CHECK_EQ(r[0].type, Type::A);
    CHECK_EQ(r[0].ttl, uint32_t(600));
    CHECK_EQ(r[0].ip, 0x0A000001u);
    CHECK_EQ(r[1].name, std::string("myhost.local"));
    CHECK_EQ(r[1].type, Type::TXT);
    CHECK_EQ(r[1].ttl, kServiceTtl);
    CHECK_EQ(r[1].ip, uint32_t(0));
}

// An announcement's Answer Section parses back into its records: the A
// record and each service's PTR, SRV and TXT (the non-A rdata is not an
// address: `ip` stays zero).
TEST(mdns_answer_round_trip) {
    Host h;
    h.name = "myhost";
    h.ip = 0xC0A80164u;
    Service s;
    s.type = "_http._tcp";
    s.port = 80;
    s.txt = {"api=/api"};
    h.services.push_back(s);
    Message a;
    CHECK(announce(h, a));
    std::vector<Record> r;
    CHECK(parseAnswers(a.bytes().data(), a.bytes().size(), r));
    CHECK_EQ(r.size(), size_t(4));
    if (r.size() != 4) return;
    CHECK_EQ(r[0].name, std::string("myhost.local"));
    CHECK_EQ(r[0].type, Type::A);
    CHECK_EQ(r[0].ip, h.ip);
    CHECK_EQ(r[1].name, std::string("_http._tcp.local"));
    CHECK_EQ(r[1].type, Type::PTR);
    CHECK_EQ(r[2].name, std::string("myhost._http._tcp.local"));
    CHECK_EQ(r[2].type, Type::SRV);
    CHECK_EQ(r[3].name, std::string("myhost._http._tcp.local"));
    CHECK_EQ(r[3].type, Type::TXT);
    CHECK_EQ(r[3].ip, uint32_t(0));
}

// Not a response: the QR bit clear (a query), a non-zero ID -- and a broken
// Answer Section: an A record whose rdata is not four bytes, one that runs
// past the end, and a name whose pointer loops on itself.
TEST(mdns_answer_refused) {
    auto parse = [](const std::string& in, std::vector<Record>& out) {
        return parseAnswers(reinterpret_cast<const uint8_t*>(in.data()), in.size(), out);
    };
    std::string in;
    raw(in, "\x00\x00" "\x84\x00" "\x00\x01" "\x00\x01" "\x00\x00" "\x00\x00", 12);
    raw(in, "\x06" "myhost" "\x05" "local" "\x00", 14);
    raw(in, "\x00\x01" "\x00\x01", 4);
    raw(in, "\xC0\x0C", 2);
    raw(in, "\x00\x01" "\x80\x01", 4);
    raw(in, "\x00\x00\x00\x78", 4);
    std::vector<Record> r;
    CHECK(!parse("\x00\x00" "\x84\x00" "\x00\x01" "\x00", r));  // shorter than the header
    std::string query = in;
    query[2] = 0x00;  // the QR bit clear: a query
    CHECK(!parse(query, r));
    std::string id = in;
    id[1] = 0x01;  // mDNS IDs are zero
    CHECK(!parse(id, r));
    raw(in, "\x00\x03" "\xC0\xA8\x01", 5);  // an A record with a three-byte rdata
    CHECK(!parse(in, r));
    std::string short_ = in.substr(0, in.size() - 2);  // the rdata runs past the end
    CHECK(!parse(short_, r));
    std::string loop;
    raw(loop, "\x00\x00" "\x84\x00" "\x00\x00" "\x00\x01" "\x00\x00" "\x00\x00", 12);
    raw(loop, "\xC0\x0C", 2);  // a pointer to itself
    raw(loop, "\x00\x01" "\x80\x01" "\x00\x00\x00\x78" "\x00\x04" "\xC0\xA8\x01\x64", 14);
    CHECK(!parse(loop, r));
}

}  // namespace mdns_wire_cases
