#!/usr/bin/env python3
"""Embed release/dinput8.dll and the default gwg_shim.ini (read from shim_src/shim.c) into index.html
(the web patcher hands both back to the user).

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
# DEFAULT_INI is a run of C string literals: join them and undo the escapes
src = open(os.path.join(root, "shim_src", "shim.c"), encoding="utf-8").read()
block = re.search(r'static const char DEFAULT_INI\[\] =\s*((?:"(?:[^"\\\n]|\\.)*"\s*)+);', src)
if not block:
    raise SystemExit("DEFAULT_INI not found in shim_src/shim.c")
ini = "".join(re.findall(r'"((?:[^"\\\n]|\\.)*)"', block.group(1))).encode().decode("unicode_escape").encode("ascii")
new, n = re.subn(r'(// INI_B64_BEGIN\r?\n)const INI_B64 = "[A-Za-z0-9+/=]*";(\r?\n// INI_B64_END)',
                 lambda m: m.group(1) + 'const INI_B64 = "' + base64.b64encode(ini).decode() + '";' + m.group(2), new)
if n != 1:
    raise SystemExit("ini markers not found in index.html")
open(page_path, "w", newline="").write(new)
print("embedded", len(dll), "bytes of dinput8.dll and", len(ini), "bytes of gwg_shim.ini into index.html")
