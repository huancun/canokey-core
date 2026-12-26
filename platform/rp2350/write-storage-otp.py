#!/usr/bin/env python3
"""Write the OTP JSON for the 32-byte flash storage key on page 3."""
import json
import sys

key_path, out_path = sys.argv[1:]
key = open(key_path, "rb").read()
if len(key) != 32:
    raise SystemExit("storage key must be 32 bytes")

# Rows 0xC0..0xCF hold the key. Row 0xD0 holds the magic 0x4B31.
doc = {
    "0xc0": {"ecc": True, "value": list(key)},
    "0xd0": {"ecc": True, "value": [0x31, 0x4B]},
}
with open(out_path, "w", encoding="utf-8") as fh:
    json.dump(doc, fh, indent=4)
    fh.write("\n")
