#!/usr/bin/env python3
"""The tables of the cipher that Wii Remote extensions (and the Wii U Pro Controller) use for their data.

The emulated Pro Controller needs them (src/remote); they are Nintendo's and are not in this repository. The
console's own controller library holds them, so they are taken from the memory of a running console:

  tools/headless.sh start; (wait for the Wii U Menu); tools/headless.sh cmd dump; tools/headless.sh stop
  python3 tools/extension_cipher.py [statedump] [data_root]   # writes <data_root>/system/console/extension_cipher.bin

The file: 7 rows of 6 bytes, then 9 tables of 256 bytes.
"""
import os, sys
default_root = os.path.expanduser("~/Library/Application Support/Virtual Wii U")
root = sys.argv[2] if len(sys.argv) > 2 else default_root
dump = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, "statedump")
mem = open(os.path.join(dump, "mem2.bin"), "rb").read()
at = mem.find(bytes.fromhex("a877a6e0f7435a3585e2"))
if at < 0: sys.exit("the tables are not in this dump (is a title that uses controllers running?)")
rows, boxes = mem[at:at + 42], mem[at + 0x58:at + 0x58 + 9 * 256]
if any(len(set(boxes[i * 256:(i + 1) * 256])) != 256 for i in range(9)): sys.exit("the tables do not look right")
out = os.path.join(root, "system", "console", "extension_cipher.bin")
open(out, "wb").write(rows + boxes)
print("wrote", os.path.normpath(out))
