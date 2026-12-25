// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// What the scripts see of the service workers and of their clients (page/service_worker.hpp has the workers).
#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace webkit {

/// What a script sees of a registration at one moment.
struct ServiceWorkerView
{
    struct Worker
    {
        std::uint64_t id = 0;
        std::string url, state;
    };
    std::uint64_t id = 0;
    std::string scope;
    std::optional<Worker> workers[3];  ///< installing, waiting, active
};

struct ServiceWorkerClient
{
    std::string id, url;
    bool top = false, visible = false, focused = false;
};

}  // namespace webkit
