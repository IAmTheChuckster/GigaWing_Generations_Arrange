#!/usr/bin/env python3
"""Embed release/dinput8.dll into index.html (the web patcher hands it back to the user).

Run after every shim rebuild:  python patcher/embed_dll.py
"""
import base64, os, re

root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
dll = open(os.path.join(root, "release", "dinput8.dll"), "rb").read()
page_path = os.path.join(root, "index.html")
page = open(page_path, newline="").read()
b64 = base64.b64encode(dll).decode()
new, n = re.subn(r'(// DLL_B64_BEGIN\r?\n)const DLL_B64 = "[A-Za-z0-9+/=]*";(\r?\n// DLL_B64_END)',
                 lambda m: m.group(1) + 'const DLL_B64 = "' + b64 + '";' + m.group(2), page)
if n != 1:
    raise SystemExit("markers not found in index.html")
open(page_path, "w", newline="").write(new)
print("embedded", len(dll), "bytes of dinput8.dll into index.html")
