# A built-in font's TTF bytes back out of its binary_to_compressed_c -u8 header - the stb_compress stream that
# pyco_base/src/text/face.cpp decompresses - checked by the stream's Adler-32.  unpack_builtin.py <font_x.hpp> <out.ttf>
import re
import sys

text = open(sys.argv[1]).read()
body = text[text.index("{", text.index("_compressed_data[")) + 1:text.rindex("}")]
data = bytes(int(value) for value in re.findall(r"\d+", body))


def in2(at):
    return (data[at] << 8) + data[at + 1]


def in3(at):
    return (data[at] << 16) + in2(at + 1)


def in4(at):
    return (data[at] << 24) + in3(at + 1)


assert in4(0) == 0x57BC0000 and in4(4) == 0
length = in4(8)
out = bytearray()


def match(distance, count):
    start = len(out) - distance
    assert start >= 0
    for index in range(count):  # overlapping by design
        out.append(out[start + index])


at = 16
while True:
    byte = data[at]
    if byte >= 0x80:
        match(data[at + 1] + 1, byte - 0x80 + 1)
        at += 2
    elif byte >= 0x40:
        match(in2(at) - 0x4000 + 1, data[at + 2] + 1)
        at += 3
    elif byte >= 0x20:
        count = byte - 0x20 + 1
        out += data[at + 1:at + 1 + count]
        at += 1 + count
    elif byte >= 0x18:
        match(in3(at) - 0x180000 + 1, data[at + 3] + 1)
        at += 4
    elif byte >= 0x10:
        match(in3(at) - 0x100000 + 1, in2(at + 3) + 1)
        at += 5
    elif byte >= 0x08:
        count = in2(at) - 0x0800 + 1
        out += data[at + 2:at + 2 + count]
        at += 2 + count
    elif byte == 0x07:
        count = in2(at + 1) + 1
        out += data[at + 3:at + 3 + count]
        at += 3 + count
    elif byte == 0x06:
        match(in3(at + 1) + 1, data[at + 4] + 1)
        at += 5
    elif byte == 0x04:
        match(in3(at + 1) + 1, in2(at + 4) + 1)
        at += 6
    elif byte == 0x05 and data[at + 1] == 0xFA:
        break
    else:
        raise SystemExit("unknown token 0x%02x at %d" % (byte, at))

first, second = 1, 0
for value in out:
    first = (first + value) % 65521
    second = (second + first) % 65521
assert len(out) == length, (len(out), length)
assert (second << 16) + first == in4(at + 2), "adler32"
open(sys.argv[2], "wb").write(bytes(out))
print("%s: %d bytes, adler32 checked" % (sys.argv[2], len(out)))
