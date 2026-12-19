# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0
# Writes src/net/tracker_hosts.cpp: the hosts of the trackers that the engine can block, one host for each line, from
# EasyPrivacy (https://easylist.to/easylist/easyprivacy.txt). It takes the rules that name a whole host ("||host^", with
# no option other than third-party and resource types), and leaves out the hosts of the exceptions ("@@||host^").
# Usage: python3 tools/make_blocklist.py easyprivacy.txt src/net/tracker_hosts.cpp
import re
import sys

version = ""
hosts, allowed = set(), set()
rule = re.compile(r"^(@@)?\|\|([a-z0-9][a-z0-9.-]*\.[a-z]{2,})\^(?:\$([a-z0-9,-]+))?$")
types = {"third-party", "3p", "script", "image", "xmlhttprequest", "subdocument", "ping", "other", "media", "font",
         "stylesheet", "websocket", "object", "important"}
for line in open(sys.argv[1], encoding="utf-8"):
    line = line.strip()
    if line.startswith("! Version:"):
        version = line[len("! Version:"):].strip()
    m = rule.match(line)
    if not m or not set(m.group(3).split(",") if m.group(3) else []) <= types:
        continue
    (allowed if m.group(1) else hosts).add(m.group(2))
hosts = sorted(hosts - allowed)
out = ["// Copyright (c) 2026 Philipp Orlov", "// SPDX-License-Identifier: Apache-2.0", "",
       "// Made by tools/make_blocklist.py from EasyPrivacy, version %s." % version,
       "// The list is by the EasyList authors (https://easylist.to/), under the Creative Commons Attribution-ShareAlike 3.0",
       "// Unported license (https://creativecommons.org/licenses/by-sa/3.0/) or the GNU General Public License version 3.",
       "// The text: one host for each line, in pieces of about 4000 bytes that each compiler takes.", "",
       '#include "net/blocklist.hpp"', "", "namespace webkit {", "", "namespace {", "", "const char* const kPieces[] = {"]
pieces, piece = [], []
for host in hosts:
    if sum(len(h) + 1 for h in piece) + len(host) > 4000:
        pieces.append(piece)
        piece = []
    piece.append(host)
pieces.append(piece)
for piece in pieces:
    row = ""
    for host in piece:
        if len(row) + len(host) > 124:
            out.append('    "%s"' % row)
            row = ""
        row += host + "\\n"
    out.append('    "%s",' % row)
out += ["};", "", "}  // namespace", "",
        "const char* const* trackerHostsBegin() { return kPieces; }",
        "const char* const* trackerHostsEnd() { return kPieces + sizeof(kPieces) / sizeof(kPieces[0]); }", "",
        "}  // namespace webkit", ""]
open(sys.argv[2], "w").write("\n".join(out))
print(len(hosts))
