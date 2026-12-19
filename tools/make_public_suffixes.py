# Copyright (c) 2026 Philipp Orlov
# SPDX-License-Identifier: Apache-2.0
# Writes src/net/public_suffixes.cpp: the rules of the Public Suffix List (https://publicsuffix.org/list/), sorted for a
# binary search. The names are in the form that a URL has (lower case, Punycode).
# Usage: python3 tools/make_public_suffixes.py public_suffix_list.dat src/net/public_suffixes.cpp
import sys

def label(text):
    if text.isascii():
        return text
    try:
        return text.encode("idna").decode()
    except UnicodeError:
        return "xn--" + text.encode("punycode").decode()

version = ""
rules = set()
for line in open(sys.argv[1], encoding="utf-8"):
    line = line.strip()
    if line.startswith("// VERSION:"):
        version = line[len("// VERSION:"):].strip()
    if not line or line.startswith("//"):
        continue
    rule = line.split()[0].lower()
    mark = ""
    if rule.startswith("!"):
        mark, rule = "!", rule[1:]
    rules.add(mark + ".".join("*" if part == "*" else label(part) for part in rule.split(".")))
rules = sorted(rules, key=lambda rule: rule.encode())
out = ["// Copyright (c) 2026 Philipp Orlov", "// SPDX-License-Identifier: Apache-2.0", "",
       "// Made by tools/make_public_suffixes.py from the Public Suffix List, version %s." % version,
       "// The list is subject to the terms of the Mozilla Public License, v. 2.0 (https://mozilla.org/MPL/2.0/).",
       "// The rules are sorted for a binary search. \"!\" starts an exception, \"*.\" a wildcard.", "",
       '#include "net/public_suffix.hpp"', "", "namespace webkit {", "", "namespace {", "", "const char* const kRules[] = {"]
row = "   "
for rule in rules:
    item = ' "%s",' % rule
    if len(row) + len(item) > 138:
        out.append(row)
        row = "   "
    row += item
out.append(row)
out += ["};", "", "}  // namespace", "",
        "const char* const* publicSuffixRulesBegin() { return kRules; }",
        "const char* const* publicSuffixRulesEnd() { return kRules + sizeof(kRules) / sizeof(kRules[0]); }", "",
        "}  // namespace webkit", ""]
open(sys.argv[2], "w").write("\n".join(out))
print(len(rules))
