// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>

#include <algorithm>
#include <cstring>

#include "rtc/keys.hpp"

namespace webkit::rtc {

namespace {

struct EccBlob
{
    BCRYPT_ECCKEY_BLOB head;
    std::uint8_t point[64];
};

class WindowsKey final : public PrivateKey
{
public:
    bool open(bool forSignature)
    {
        return BCryptOpenAlgorithmProvider(&algorithm_, forSignature ? BCRYPT_ECDSA_P256_ALGORITHM : BCRYPT_ECDH_P256_ALGORITHM, nullptr, 0) >= 0 &&
               BCryptGenerateKeyPair(algorithm_, &key_, 256, 0) >= 0 && BCryptFinalizeKeyPair(key_, 0) >= 0;
    }
    ~WindowsKey() override
    {
        if (key_)
            BCryptDestroyKey(key_);
        if (algorithm_)
            BCryptCloseAlgorithmProvider(algorithm_, 0);
    }

    Bytes publicPoint() const override
    {
        EccBlob blob{};
        ULONG size = 0;
        if (BCryptExportKey(key_, nullptr, BCRYPT_ECCPUBLIC_BLOB, reinterpret_cast<PUCHAR>(&blob), sizeof blob, &size, 0) < 0)
            return {};
        Bytes out{4};
        out.insert(out.end(), std::begin(blob.point), std::end(blob.point));
        return out;
    }

    Bytes sign(View digest) const override
    {
        Bytes out(64);
        ULONG size = 0;
        if (BCryptSignHash(key_, nullptr, const_cast<PUCHAR>(digest.data()), ULONG(digest.size()), out.data(), ULONG(out.size()), &size, 0) < 0 || size != 64)
            return {};
        return out;
    }

    Bytes agree(View point) const override
    {
        if (point.size() != 65 || point[0] != 4)
            return {};
        EccBlob blob{{BCRYPT_ECDH_PUBLIC_P256_MAGIC, 32}, {}};
        std::memcpy(blob.point, point.data() + 1, 64);
        BCRYPT_KEY_HANDLE peer = nullptr;
        BCRYPT_SECRET_HANDLE secret = nullptr;
        Bytes out(32);
        ULONG size = 0;
        const bool ok = BCryptImportKeyPair(algorithm_, nullptr, BCRYPT_ECCPUBLIC_BLOB, &peer, reinterpret_cast<PUCHAR>(&blob), sizeof blob, 0) >= 0 &&
                        BCryptSecretAgreement(key_, peer, &secret, 0) >= 0 &&
                        BCryptDeriveKey(secret, BCRYPT_KDF_RAW_SECRET, nullptr, out.data(), ULONG(out.size()), &size, 0) >= 0 && size == 32;
        if (secret)
            BCryptDestroySecret(secret);
        if (peer)
            BCryptDestroyKey(peer);
        if (!ok)
            return {};
        std::reverse(out.begin(), out.end());  // (the system gives the last byte first)
        return out;
    }

private:
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
};

}  // namespace

std::unique_ptr<PrivateKey> makeKey(bool forSignature)
{
    auto key = std::make_unique<WindowsKey>();
    return key->open(forSignature) ? std::move(key) : nullptr;
}

}  // namespace webkit::rtc
