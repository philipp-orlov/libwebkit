// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The site of a host: its registrable domain by the Public Suffix List ("www.example.co.uk" → "example.co.uk"). Two
// hosts with the same site are the same party for cookies and for the storage.
#pragma once

#include <string>
#include <string_view>

namespace webkit {

/// The registrable domain of `host` (lower case, Punycode): the public suffix and one label more. A numeric address, a
/// host of one label and a host that is a public suffix itself are their own site.
std::string registrableDomain(std::string_view host);
/// True when `host` is a public suffix ("com", "co.uk", "github.io"): a cookie cannot have it as its domain.
bool isPublicSuffix(std::string_view host);

// The table (public_suffixes.cpp, made by tools/make_public_suffixes.py).
const char* const* publicSuffixRulesBegin();
const char* const* publicSuffixRulesEnd();

}  // namespace webkit
