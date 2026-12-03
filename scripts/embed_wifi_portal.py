#!/usr/bin/env python3
"""Embed web/index.html into src/wifi_portal_html.h."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
src = (ROOT / "web" / "index.html").read_text(encoding="utf-8")
# Normalize trailing newlines so the raw string stays tidy.
if not src.endswith("\n"):
    src += "\n"
out = ROOT / "src" / "wifi_portal_html.h"
out.write_text(
    "#pragma once\n"
    "// Auto-generated from web/index.html — do not edit by hand.\n"
    "// Run: python3 scripts/embed_wifi_portal.py\n"
    'static const char WIFI_PORTAL_HTML[] = R"WIFIHTML(\n'
    + src
    + ')WIFIHTML";\n',
    encoding="utf-8",
)
print(f"Wrote {out}")
