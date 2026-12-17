# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0
# Writes src/html/entities.cpp: the named character references of HTML, from Python's html.entities.html5.
import html.entities, sys
items = sorted(html.entities.html5.items(), key=lambda kv: kv[0].encode())
out = ["// Copyright (c) 2026 Philipp Orlov", "// SPDX-License-Identifier: Apache-2.0", "",
       "// Made by tools/make_entities.py: the named character references of HTML, sorted for a binary search.",
       "// A name without its semicolon is one of the legacy references that the tokenizer accepts without one.", "",
       '#include "html/entities.hpp"', "", "#include <algorithm>", "#include <cstring>", "", "namespace webkit {", "",
       "namespace {", "", "const Entity kEntities[] = {"]
def cstr(s):
    return '"' + ''.join('\\x%02x' % b if (b < 0x20 or b >= 0x7f or b in (0x22, 0x5c, 0x3f)) else chr(b) for b in s.encode()) + '"'
for name, value in items:
    out.append("    {%s, %s}," % (cstr(name), cstr(value)))
out += ["};", "", "}  // namespace", "",
        "const Entity* entitiesBegin() { return kEntities; }",
        "const Entity* entitiesEnd() { return kEntities + sizeof(kEntities) / sizeof(kEntities[0]); }", "",
        "}  // namespace webkit", ""]
open(sys.argv[1], "w").write("\n".join(out))
print(len(items))
