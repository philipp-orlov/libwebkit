// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The P-256 keys of a peer connection: its certificate, and the key exchange of DTLS. The system has the code
// (keys_windows.cpp).
#pragma once

#include <memory>
#include <optional>

#include "rtc/bytes.hpp"

namespace webkit::rtc {

class PrivateKey
{
public:
    virtual ~PrivateKey() = default;
    /// The uncompressed point: 4, x, y.
    virtual Bytes publicPoint() const = 0;
    /// ECDSA of a SHA-256 digest: r and s, 32 bytes each.
    virtual Bytes sign(View digest) const = 0;
    /// ECDH with the point of the peer; empty: the point is not valid.
    virtual Bytes agree(View point) const = 0;
};
/// `forSignature`: for sign(); else for agree(). Null: the system failed.
std::unique_ptr<PrivateKey> makeKey(bool forSignature);

/// The certificate of a peer connection, signed with its own key.
struct Certificate
{
    std::shared_ptr<PrivateKey> key;
    Bytes der;
    Bytes fingerprint;  ///< SHA-256 of `der`
};
std::shared_ptr<const Certificate> makeCertificate();

Bytes sha256(View data);
/// The signature as DER (two integers), as TLS and X.509 have it.
Bytes signDer(const PrivateKey& key, View data);
/// Verifies the signature of `data` with the key of a certificate. `algorithm`: of TLS (0x0403 ECDSA with P-256 and SHA-256,
/// 0x0401 RSA PKCS 1 with SHA-256).
bool verifyWith(View certificate, std::uint16_t algorithm, View data, View signature);

}  // namespace webkit::rtc
