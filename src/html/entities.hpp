// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string_view>

namespace webkit {

struct Entity
{
    const char* name;   ///< with its semicolon, or without one for a legacy reference
    const char* value;  ///< UTF-8
};

const Entity* entitiesBegin();
const Entity* entitiesEnd();
/// The entity named exactly `name` (with or without its semicolon), or null.
const Entity* findEntity(std::string_view name);

}  // namespace webkit
