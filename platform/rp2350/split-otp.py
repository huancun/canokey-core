#!/usr/bin/env python3
"""Split picotool's OTP file so secure boot is not enabled by the first write."""
import json
import sys

src, boot_path, enable_path = sys.argv[1:]
with open(src, encoding="utf-8") as fh:
    otp = json.load(fh)

enable = {"crit1": {"secure_boot_enable": 1}}
crit1 = otp.get("crit1")
if isinstance(crit1, dict):
    crit1.pop("secure_boot_enable", None)
    if not crit1:
        otp.pop("crit1", None)

with open(boot_path, "w", encoding="utf-8") as fh:
    json.dump(otp, fh, indent=4)
    fh.write("\n")
with open(enable_path, "w", encoding="utf-8") as fh:
    json.dump(enable, fh, indent=4)
    fh.write("\n")
