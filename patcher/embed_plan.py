#!/usr/bin/env python3
"""Copies the patch plan from patcher/make_patch.py (section body + hooks) into index.html.

Run it after any change to make_patch.py, bullet_cancel.c (then patcher/build_cancel.sh first) or the
shim-independent constants. The page then applies exactly what make_patch.py applies.
"""
import json, os, re, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_patch as m

root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
page = os.path.join(root, "index.html")
body, hooks = m.build_plan()
plan = {
    "sectionVa": m.SECTION_VA, "sectionVsize": m.SECTION_VSIZE, "sectionRaw": m.SECTION_RAW,
    "body": body.hex(),
    "hooks": [{"va": va, "orig": o.hex(), "new": n.hex()} for va, o, n in hooks],
}
text = "const PLAN = " + json.dumps(plan, separators=(",", ":")) + ";"
s = open(page, newline="").read()
nl = "\r\n" if "\r\n" in s else "\n"
a, b = "// PLAN_BEGIN", "// PLAN_END"
i, j = s.index(a) + len(a), s.index(b)
s = s[:i] + nl + text + nl + s[j:]
open(page, "w", newline="").write(s)
print("plan embedded: body", len(body), "bytes,", len(hooks), "hooks")
