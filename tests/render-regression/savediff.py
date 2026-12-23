#!/usr/bin/env python3
"""
Compares two single-player save games (.sav) chunk by chunk, e.g. one written
with rdsp-vanilla and one written with rd-vulkan at the same moment of the
same scripted scene, to check that both renderers write the same format.

A save is a sequence of chunks (qcommon/ojk_saved_game.cpp, write_chunk):
    uint32 id, int32 size (negative: RLE-compressed, -size bytes uncompressed),
    [uint32 compressed size, compressed bytes] or [size bytes],
    uint32 checksum of the uncompressed data.
JK2_MODE saves (checksum before the data, magic value after) aren't handled.

Prints whether the chunk sequences (ids and sizes) match, and which chunks
differ in content, with the first differing 32-bit words of each.

Usage:
    python3 savediff.py a.sav b.sav
"""

import argparse
import struct
import sys
from collections import Counter


def rle_decompress(src, size):
	out = bytearray()
	i = 0
	while len(out) < size:
		count = struct.unpack("b", src[i:i + 1])[0]
		i += 1
		if count > 0:
			out += bytes([src[i]]) * count
			i += 1
		elif count < 0:
			out += src[i:i - count]
			i += -count
	return bytes(out)


def read_chunks(path):
	data = open(path, "rb").read()
	pos = 0
	chunks = []
	while pos + 8 <= len(data):
		chunk_id = data[pos:pos + 4][::-1].decode("latin1")
		size = struct.unpack("<i", data[pos + 4:pos + 8])[0]
		pos += 8
		if size < 0:
			compressed = struct.unpack("<I", data[pos:pos + 4])[0]
			pos += 4
			body = rle_decompress(data[pos:pos + compressed], -size)
			pos += compressed
		else:
			body = data[pos:pos + size]
			pos += size
		pos += 4  # checksum
		chunks.append((chunk_id, body))
	return chunks


def main():
	parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	parser.add_argument("a")
	parser.add_argument("b")
	parser.add_argument("--words", type=int, default=4, help="differing 32-bit words to show per chunk")
	args = parser.parse_args()

	a = read_chunks(args.a)
	b = read_chunks(args.b)
	layout_a = [(cid, len(body)) for cid, body in a]
	layout_b = [(cid, len(body)) for cid, body in b]
	print("%d / %d chunks, %d chunk types" % (len(a), len(b), len(Counter(cid for cid, _ in a))))
	if layout_a == layout_b:
		print("chunk ids and sizes: identical")
	else:
		print("chunk ids and sizes: DIFFERENT")
		for index, (la, lb) in enumerate(zip(layout_a, layout_b)):
			if la != lb:
				print("  first difference at chunk %d: %s vs %s" % (index, la, lb))
				break

	differing = Counter()
	for index, ((id_a, body_a), (id_b, body_b)) in enumerate(zip(a, b)):
		if id_a != id_b or body_a == body_b:
			continue
		differing[id_a] += 1
		words = sorted({k // 4 for k, (x, y) in enumerate(zip(body_a, body_b)) if x != y})
		shown = ", ".join(
			"@%d %d/%d" % (w * 4, struct.unpack("<i", body_a[w * 4:w * 4 + 4].ljust(4, b"\0"))[0],
				struct.unpack("<i", body_b[w * 4:w * 4 + 4].ljust(4, b"\0"))[0])
			for w in words[:args.words])
		print("  chunk %d %s (%d bytes): %s" % (index, id_a, len(body_a), shown))
	print("chunks with different content:", dict(differing) if differing else "none")
	return 0 if layout_a == layout_b else 1


if __name__ == "__main__":
	sys.exit(main())
