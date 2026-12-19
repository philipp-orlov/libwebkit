// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The query parameters whose only purpose is to track a click from one site to the next (fbclid, gclid, utm_...). The
// page takes them out of the address of a navigation of the main frame; subresources and form submissions keep theirs.
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#include "base/url.hpp"

namespace webkit {

/// True for a query parameter whose only purpose is to track a click.
inline bool isTrackingParameter(std::string_view name)
{
    static const std::string_view exact[] = {"fbclid", "gclid", "gbraid", "wbraid", "dclid", "msclkid", "twclid",
                                             "igshid", "mc_eid", "yclid", "_hsenc", "_hsmi", "oly_enc_id", "oly_anon_id"};
    for (std::string_view e : exact)
        if (name == e)
            return true;
    return name.rfind("utm_", 0) == 0;
}

/// Takes the tracking parameters out of the query of `url`. The other parameters keep their order; a query with no
/// parameter left goes away with its "?". True when the URL changed.
inline bool removeTrackingParameters(Url& url)
{
    if (!url.isHttp() || !url.hasQuery || url.query.empty())
        return false;
    std::string kept;
    bool changed = false, first = true;
    const std::string_view query = url.query;
    for (std::size_t at = 0; at <= query.size();) {
        const std::size_t end = std::min(query.find('&', at), query.size());
        const std::string_view parameter = query.substr(at, end - at);
        if (isTrackingParameter(parameter.substr(0, parameter.find('=')))) {
            changed = true;
        } else {
            if (!first)
                kept += '&';
            kept += parameter;
            first = false;
        }
        at = end + 1;
    }
    if (!changed)
        return false;
    url.query = kept;
    url.hasQuery = !kept.empty();
    return true;
}

}  // namespace webkit
