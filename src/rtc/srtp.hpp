// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// SRTP and SRTCP with AES128_CM_HMAC_SHA1_80 (RFC 3711), in one direction.
#pragma once

#include <map>

#include "rtc/bytes.hpp"

namespace webkit::rtc {

class Srtp
{
public:
    /// `key`: 16 bytes, `salt`: 14 bytes.
    Srtp(View key, View salt);

    /// The RTP packet, sealed.
    Bytes protect(View packet);
    Bytes protectControl(View packet);
    /// False: it is not of the peer, or a copy.
    bool open(View packet, Bytes& out);
    bool openControl(View packet, Bytes& out);

private:
    struct Stream
    {
        bool begun = false;
        std::uint64_t highest = 0;  ///< the sequence number with the rollover counter
        std::uint64_t window = 0;
    };
    /// Runs the cipher over `data` for the packet `index` of `ssrc`.
    void crypt(View key, View salt, std::uint32_t ssrc, std::uint64_t index, std::uint8_t* data, std::size_t size) const;
    static bool fresh(Stream& s, std::uint64_t index, bool commit);

    Bytes key_, salt_, authentication_, controlKey_, controlSalt_, controlAuthentication_;
    std::map<std::uint32_t, Stream> streams_, controls_;
    std::uint32_t controlIndex_ = 0;
};

/// The size of the header of an RTP packet (with the sources and the extension); 0: it is not valid.
std::size_t rtpHeaderSize(View packet);

}  // namespace webkit::rtc
