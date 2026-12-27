#!/usr/bin/env python3
"""Build web_page.h: the remote (index.html) and the WiFi setup page (setup.html),
each one gzipped file with its styles, script and letters inside, plus the icon.

  python3 web/embed.py          (no packages needed)

{{name}} in a page pulls in the file of that name; a font comes in as base64.
"""
import base64, gzip, hashlib, pathlib, re

here = pathlib.Path(__file__).parent

def build(name):
    def pull(m):
        f = here / m[1]
        return base64.b64encode(f.read_bytes()).decode() if f.suffix == ".woff2" else build(m[1])
    text = (here / name).read_text(encoding="utf-8")
    text = re.sub(r"^[ \t]+", "", text, flags=re.M)              # indentation is for us
    return re.sub(r"\{\{([\w.-]+)\}\}", pull, text)

def array(symbol, data):
    tag = hashlib.sha1(data).hexdigest()[:12]
    rows = [",".join(map(str, data[i:i + 32])) for i in range(0, len(data), 32)]
    return (f'#define {symbol.split("_")[0]}_TAG "\\"{tag}\\""\n'
            f"static const uint8_t {symbol}[] PROGMEM = {{\n" + ",\n".join(rows) + "};\n")

out = ["// Built by web/embed.py from the files in web/. Don't edit by hand.\n"
       "#pragma once\n#include <Arduino.h>\n"]
for symbol, name in (("INDEX_GZ", "index.html"), ("SETUP_GZ", "setup.html")):
    page = build(name).encode()
    data = gzip.compress(page, 9, mtime=0)
    out.append(array(symbol, data))
    print(f"{name}: {len(page) / 1024:.0f} KB, {len(data) / 1024:.0f} KB gzipped")
out.append(array("ICON_PNG", (here / "icon.png").read_bytes()))
(here.parent / "web_page.h").write_text("\n".join(out), encoding="utf-8")
