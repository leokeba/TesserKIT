#!/usr/bin/env python3
"""Seed corpora for the fuzz harnesses, from the host tests' packet builders.

    python3 test/fuzz/seeds.py <out-dir>

writes <out-dir>/{artnet,sacn,mapped}/: Art-Net and E1.31 packets as
test/artnet_cases.h and test/sacn_cases.h build them (the e2e load test's
senders use the same layouts), plus frames for DmxService::mapped(). The
datagram seeds carry a 4-byte sender IP first, as the harnesses take it.
"""
import hashlib
import pathlib
import sys

IP = bytes([192, 168, 1, 100])


def art_dmx(universe, channels, seq=1, proplen=None):
    # test/artnet_cases.h::dmx(); proplen overrides the length field the
    # packet claims to carry, which need not match what follows it.
    p = b"Art-Net\0" + b"\x00\x50" + b"\x00\x0e" + bytes([seq, 0])
    p += bytes([universe & 0xFF, (universe >> 8) & 0xFF])
    n = len(channels) + (len(channels) & 1)
    if proplen is not None:
        n = proplen
    p += bytes([n >> 8, n & 0xFF]) + channels
    if len(channels) & 1:
        p += b"\x00"
    return p


def art_poll():
    return b"Art-Net\0" + b"\x00\x20" + b"\x00\x0e" + b"\x00\x00"


def art_sync():
    return b"Art-Net\0" + b"\x00\x52" + b"\x00\x0e" + b"\x00\x00"


def sacn_data(universe=1, channels=b"", seq=0, priority=100, cid=1, options=0, sync=0, start_code=0, count=None):
    # test/sacn_cases.h::data(); count overrides the number of channels the
    # packet claims to carry, which need not match the bytes that follow it.
    p = bytearray(126 + len(channels))
    p[1] = 0x10  # preamble size
    p[4:16] = b"ASC-E1.17\0\0\0"

    def length(at):
        n = len(p) - at
        p[at] = 0x70 | (n >> 8)
        p[at + 1] = n & 0xFF

    length(16)
    p[21] = 0x04  # VECTOR_ROOT_E131_DATA
    for i in range(16):
        p[22 + i] = cid
    length(38)
    p[43] = 0x02  # VECTOR_E131_DATA_PACKET
    p[44:51] = b"console"
    p[108] = priority
    p[109] = sync >> 8
    p[110] = sync & 0xFF
    p[111] = seq
    p[112] = options
    p[113] = universe >> 8
    p[114] = universe & 0xFF
    length(115)
    p[117] = 0x02  # VECTOR_DMP_SET_PROPERTY
    p[118] = 0xA1
    p[122] = 1  # address increment
    if count is None:
        count = len(channels) + 1
    p[123] = count >> 8
    p[124] = count & 0xFF
    p[125] = start_code
    p[126:126 + len(channels)] = channels
    return bytes(p)


def sacn_sync(address):
    # test/sacn_cases.h::syncPacket()
    p = bytearray(49)
    p[1] = 0x10
    p[4:16] = b"ASC-E1.17\0\0\0"
    p[16] = 0x70
    p[17] = 49 - 16
    p[21] = 0x08  # VECTOR_ROOT_E131_EXTENDED
    for i in range(16):
        p[22 + i] = 1
    p[38] = 0x70
    p[39] = 49 - 38
    p[43] = 0x01  # VECTOR_E131_EXTENDED_SYNCHRONIZATION
    p[45] = address >> 8
    p[46] = address & 0xFF
    return bytes(p)


def mapped_seed(coarse, fine, min_b, max_b, threshold, kind, frame):
    # fuzz_mapped.cpp's input layout.
    return bytes([coarse & 0xFF, coarse >> 8, fine & 0xFF, fine >> 8, min_b, max_b, threshold, kind]) + frame


def main():
    out = pathlib.Path(sys.argv[1])
    sets = {k: set() for k in ("artnet", "sacn", "mapped")}

    for u in (0, 1, 64, 32767):
        for n in (1, 2, 3, 512):
            sets["artnet"].add(IP + art_dmx(u, bytes(range(256))[:n]))
    # A proplen past the bytes that arrived: without the clamp in
    # ArtNet::received(), DmxService::take() reads the frame past the
    # datagram (docs/DESIGN.md section 5.9). The other seeds always carry
    # as many bytes as they claim, so none reaches that path.
    sets["artnet"].add(IP + art_dmx(0, b"\x42", proplen=512))
    sets["artnet"].add(IP + art_poll())
    sets["artnet"].add(IP + art_sync())
    sets["artnet"].add(b"Art-Net")  # too short
    sets["artnet"].add(IP + b"Not-Art\0xxxxxxxxxxxxxxxxxx")  # another protocol

    for u in (1, 64, 63999):
        for n in (1, 2, 3, 512):
            sets["sacn"].add(IP + sacn_data(u, bytes(range(256))[:n], seq=1))
    sets["sacn"].add(IP + sacn_data(1, bytes([200] * 8), priority=0))
    sets["sacn"].add(IP + sacn_data(1, bytes([200] * 8), priority=255))
    sets["sacn"].add(IP + sacn_data(1, bytes([200] * 8), sync=63999))
    # A count past the bytes that arrived: without the clamp in
    # Sacn::received(), DmxService::take() reads the frame past the
    # datagram (docs/DESIGN.md section 5.22). Universe 1 because only that
    # universe's track is mapped (dmx.cpp's `t.mapped = u == universe_`).
    sets["sacn"].add(IP + sacn_data(1, b"\x42", count=513))
    sets["sacn"].add(IP + sacn_sync(63999))
    sets["sacn"].add(b"ASC-E1.17")  # too short

    for kind in range(4):
        for threshold in (0, 128):
            for n in (0, 1, 3, 8):
                sets["mapped"].add(mapped_seed(1, 0, 0, 63, threshold, kind, bytes(range(n))))
    sets["mapped"].add(mapped_seed(512, 512, 1, 62, 0, 2, bytes([9] * 600)))  # fine beyond the frame
    sets["mapped"].add(mapped_seed(0, 0, 0, 0, 0, 3, b"\xff"))  # unused

    for kind, seeds in sets.items():
        d = out / kind
        d.mkdir(parents=True, exist_ok=True)
        for s in seeds:
            (d / hashlib.sha1(s).hexdigest()).write_bytes(s)
        print(f"{kind}: {len(seeds)} seeds")


if __name__ == "__main__":
    main()
