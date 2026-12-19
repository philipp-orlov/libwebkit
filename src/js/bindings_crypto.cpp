// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

// The primitives under crypto.subtle (the prelude makes the keys, the formats and the promises), on libcrypt:
// __crypto(operation, ...). Span come in as an ArrayBuffer or a view of one, and go out as an ArrayBuffer.
//   ('hmac', hash, key, data) → the code; ('hmac-verify', hash, key, data, code) → bool (in constant time)
//   ('gcm-seal', key, iv, additional, data) → cipher and tag; ('gcm-open', key, iv, additional, cipher and tag) → the
//     data, or null for a bad tag
//   ('ctr', key, counter, length, data) → the data, with the last `length` bits of the counter counting
//   ('ed25519-public', seed), ('ed25519-sign', seed, data), ('ed25519-verify', public key, data, signature) → bool
//   ('x25519-public', private key), ('x25519', private key, public key) → the secret, or null for a weak key
//   ('ecdsa-verify', curve, point, data, r and s) → bool; ('rsa-verify', hash, modulus, exponent, data, signature) → bool
//   ('pbkdf2', hash, password, salt, iterations, bytes), ('hkdf', hash, key, salt, info, bytes)
//   ('random', bytes)
// A size that does not fit throws a TypeError; the prelude checks sizes first and names the error of the standard.

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "crypt/aes.hpp"
#include "crypt/ed25519.hpp"
#include "crypt/hmac.hpp"
#include "crypt/p256.hpp"
#include "crypt/p384.hpp"
#include "crypt/p521.hpp"
#include "crypt/random.hpp"
#include "crypt/rsa.hpp"
#include "crypt/x25519.hpp"
#include "hash/digests.hpp"
#include "js/bindings_internal.hpp"

namespace webkit {

namespace {

using script::CallInfo;

struct Span
{
    const std::uint8_t* data;
    std::size_t size;
};

/// HMAC with the hash `name` (SHA-1, SHA-256, SHA-384 or SHA-512) as `f(hmac)`, with the key set.
template <class F>
bool withHmac(const std::string& name, const Span& key, F&& f)
{
    if (name == "SHA-1") {
        crypto::Hmac<hash::Sha1> h(key.data, key.size);
        f(h);
    } else if (name == "SHA-256") {
        crypto::Hmac<hash::Sha256> h(key.data, key.size);
        f(h);
    } else if (name == "SHA-384" || name == "SHA-512") {
        crypto::Hmac<hash::Sha512> h(key.data, key.size, hash::Sha512(name == "SHA-384" ? 48 : 64));
        f(h);
    } else {
        return false;
    }
    return true;
}

}  // namespace

void Bindings::Impl::installCrypto()
{
    method(global, "__crypto", [this](CallInfo& c) -> Value {
        const std::string op = c.arg(0).toString();
        const auto bytes = [&](int i) -> Span {
            const Value& v = c.arg(i);
            if (!v.isArrayBuffer() && !v.isTypedArray() && !v.isDataView())
                throwType("crypto: not an ArrayBuffer or a view of one");
            const Value::Bytes b = v.bytes();
            return {static_cast<const std::uint8_t*>(b.data), b.size};
        };
        const auto out = [&](const void* data, std::size_t size) {
            Value buffer = ctx.newArrayBuffer(size);
            if (size)
                std::memcpy(buffer.bytes().data, data, size);
            return buffer;
        };
        const auto need = [&](bool ok) {
            if (!ok)
                throwType("crypto: a size does not fit");
        };
        if (op == "hmac" || op == "hmac-verify") {
            const Span key = bytes(2), data = bytes(3);
            std::uint8_t code[64];
            std::size_t n = 0;
            need(withHmac(c.arg(1).toString(), key, [&](auto& h) {
                h.update(data.data, data.size);
                n = h.digestBytes();
                h.finish(code);
            }));
            if (op == "hmac")
                return out(code, n);
            const Span given = bytes(4);
            return Value(given.size == n && crypto::equalConstantTime(code, given.data, n));
        }
        if (op == "gcm-seal" || op == "gcm-open") {
            const Span key = bytes(1), iv = bytes(2), extra = bytes(3), data = bytes(4);
            need((key.size == 16 || key.size == 32) && iv.size == 12 && (op == "gcm-seal" || data.size >= 16));
            const crypto::AesGcm gcm(key.data, key.size);
            if (op == "gcm-seal") {
                std::vector<std::uint8_t> sealed(data.size + 16);
                gcm.seal(sealed.data(), sealed.data() + data.size, iv.data, extra.data, extra.size, data.data, data.size);
                return out(sealed.data(), sealed.size());
            }
            const std::size_t n = data.size - 16;
            std::vector<std::uint8_t> opened(n);
            if (!gcm.open(opened.data(), iv.data, extra.data, extra.size, data.data, n, data.data + n))
                return Value::null();
            return out(opened.data(), n);
        }
        if (op == "cbc-encrypt" || op == "cbc-decrypt") {
            // With the padding of the standard (PKCS #7): 1 to 16 bytes, each with their count.
            const Span key = bytes(1), iv = bytes(2), data = bytes(3);
            need((key.size == 16 || key.size == 32) && iv.size == 16);
            crypto::AesCbc cbc(key.data, key.size, iv.data);
            if (op == "cbc-encrypt") {
                const std::size_t pad = 16 - data.size % 16;
                std::vector<std::uint8_t> result(data.size + pad, std::uint8_t(pad));
                std::memcpy(result.data(), data.data, data.size);
                cbc.encrypt(result.data(), result.data(), result.size());
                return out(result.data(), result.size());
            }
            if (data.size == 0 || data.size % 16 != 0)
                return Value::null();
            std::vector<std::uint8_t> result(data.size);
            cbc.decrypt(result.data(), data.data, data.size);
            const std::size_t pad = result.back();
            if (pad < 1 || pad > 16)
                return Value::null();
            for (std::size_t i = result.size() - pad; i < result.size(); ++i)
                if (result[i] != pad)
                    return Value::null();
            return out(result.data(), result.size() - pad);
        }
        if (op == "ctr") {
            const Span key = bytes(1), counter = bytes(2), data = bytes(4);
            const int length = c.arg(3).toInt();
            need((key.size == 16 || key.size == 32) && counter.size == 16 && length >= 1 && length <= 128);
            // libcrypt counts with all 128 bits; the standard with the last `length`: past their end, the count starts
            // again at zero, in those bits only.
            unsigned __int128 block = 0;
            for (std::size_t i = 0; i < 16; ++i)
                block = (block << 8) | counter.data[i];
            const unsigned __int128 mask = length == 128 ? ~static_cast<unsigned __int128>(0)
                                                         : (static_cast<unsigned __int128>(1) << length) - 1;
            std::vector<std::uint8_t> result(data.size);
            std::size_t done = 0;
            while (done < data.size) {
                const unsigned __int128 left = mask - (block & mask) + 1;  // blocks before the count starts again (0: all)
                std::size_t size = data.size - done;
                if (left != 0 && left < (size + 15) / 16)
                    size = std::size_t(left) * 16;
                std::uint8_t start[16];
                for (int i = 15; i >= 0; --i)
                    start[i] = std::uint8_t(block >> (8 * (15 - i)));
                crypto::AesCtr ctr(key.data, key.size, start);
                ctr.crypt(result.data() + done, data.data + done, size);
                done += size;
                block &= ~mask;
            }
            return out(result.data(), result.size());
        }
        if (op == "ed25519-public" || op == "ed25519-sign") {
            const Span seed = bytes(1);
            need(seed.size == 32);
            const crypto::Ed25519Key key(seed.data);
            if (op == "ed25519-public")
                return out(key.publicKey(), 32);
            const Span data = bytes(2);
            std::uint8_t signature[64];
            key.sign(signature, data.data, data.size);
            return out(signature, 64);
        }
        if (op == "ed25519-verify") {
            const Span key = bytes(1), data = bytes(2), signature = bytes(3);
            need(key.size == 32);
            return Value(signature.size == 64 && crypto::ed25519Verify(key.data, data.data, data.size, signature.data));
        }
        if (op == "x25519-public") {
            const Span key = bytes(1);
            need(key.size == crypto::kX25519Bytes);
            std::uint8_t pub[crypto::kX25519Bytes];
            crypto::x25519Public(pub, key.data);
            return out(pub, sizeof pub);
        }
        if (op == "x25519") {
            const Span key = bytes(1), peer = bytes(2);
            need(key.size == crypto::kX25519Bytes && peer.size == crypto::kX25519Bytes);
            std::uint8_t shared[crypto::kX25519Bytes];
            if (!crypto::x25519(shared, key.data, peer.data))
                return Value::null();
            Value r = out(shared, sizeof shared);
            crypto::secureClear(shared, sizeof shared);
            return r;
        }
        if (op == "ecdsa-verify") {
            const std::string curve = c.arg(1).toString();
            const Span point = bytes(2), data = bytes(3), signature = bytes(4);
            const std::size_t half = signature.size / 2;
            const std::uint8_t* r = signature.data;
            const std::uint8_t* s = signature.data + half;
            if (curve == "P-256" && point.size == crypto::kP256PointBytes)
                return Value(signature.size == 64 && crypto::p256Verify(point.data, data.data, data.size, r, half, s, half));
            if (curve == "P-384" && point.size == 97)
                return Value(signature.size == 96 && crypto::p384Verify(point.data, data.data, data.size, r, half, s, half));
            if (curve == "P-521" && point.size == 133)
                return Value(signature.size == 132 && crypto::p521Verify(point.data, data.data, data.size, r, half, s, half));
            throwType("crypto: a size does not fit");
        }
        if (op == "rsa-verify") {
            const std::string name = c.arg(1).toString();
            const Span modulus = bytes(2), exponent = bytes(3), data = bytes(4), signature = bytes(5);
            need(name == "SHA-256" || name == "SHA-512");
            return Value(crypto::rsaVerify(modulus.data, modulus.size, exponent.data, exponent.size,
                                           name == "SHA-256" ? crypto::RsaDigest::Sha256 : crypto::RsaDigest::Sha512,
                                           data.data, data.size, signature.data, signature.size));
        }
        if (op == "pbkdf2") {
            // RFC 8018: block i is U1 ^ ... ^ Uc, U1 = HMAC(password, salt || i), Uj = HMAC(password, Uj-1).
            const std::string name = c.arg(1).toString();
            const Span password = bytes(2), salt = bytes(3);
            const double iterations = c.arg(4).toDouble(), size = c.arg(5).toDouble();
            need(iterations >= 1 && iterations <= 1e8 && size >= 0 && size <= (1 << 20));
            std::vector<std::uint8_t> result(static_cast<std::size_t>(size));
            need(withHmac(name, password, [&](auto& keyed) {
                const std::size_t n = keyed.digestBytes();
                std::uint8_t u[64], t[64];
                for (std::uint32_t i = 1, done = 0; done < result.size(); ++i) {
                    auto h = keyed;
                    const std::uint8_t index[4] = {std::uint8_t(i >> 24), std::uint8_t(i >> 16), std::uint8_t(i >> 8),
                                                   std::uint8_t(i)};
                    h.update(salt.data, salt.size);
                    h.update(index, 4);
                    h.finish(u);
                    std::memcpy(t, u, n);
                    for (std::uint64_t j = 1; j < std::uint64_t(iterations); ++j) {
                        auto next = keyed;
                        next.update(u, n);
                        next.finish(u);
                        for (std::size_t k = 0; k < n; ++k)
                            t[k] ^= u[k];
                    }
                    const std::size_t take = std::min(n, result.size() - done);
                    std::memcpy(result.data() + done, t, take);
                    done += std::uint32_t(take);
                }
                crypto::secureClear(u, sizeof u);
                crypto::secureClear(t, sizeof t);
            }));
            return out(result.data(), result.size());
        }
        if (op == "hkdf") {
            // RFC 5869: PRK = HMAC(salt, key); T(i) = HMAC(PRK, T(i-1) || info || i).
            const std::string name = c.arg(1).toString();
            const Span key = bytes(2), salt = bytes(3), info = bytes(4);
            const double size = c.arg(5).toDouble();
            need(size >= 0);
            std::vector<std::uint8_t> result(static_cast<std::size_t>(size));
            std::uint8_t prk[64], t[64];
            std::size_t n = 0;
            need(withHmac(name, salt, [&](auto& h) {
                h.update(key.data, key.size);
                n = h.digestBytes();
                h.finish(prk);
            }));
            need(result.size() <= 255 * n);
            std::size_t done = 0, last = 0;
            for (std::uint8_t i = 1; done < result.size(); ++i) {
                withHmac(name, Span{prk, n}, [&](auto& h) {
                    h.update(t, last);
                    h.update(info.data, info.size);
                    h.update(&i, 1);
                    h.finish(t);
                });
                last = n;
                const std::size_t take = std::min(n, result.size() - done);
                std::memcpy(result.data() + done, t, take);
                done += take;
            }
            crypto::secureClear(prk, sizeof prk);
            crypto::secureClear(t, sizeof t);
            return out(result.data(), result.size());
        }
        if (op == "random") {
            const double size = c.arg(1).toDouble();
            need(size >= 0 && size <= 65536);
            std::vector<std::uint8_t> r(static_cast<std::size_t>(size));
            crypto::randomBytes(r.data(), r.size());
            return out(r.data(), r.size());
        }
        throwType("crypto: unknown operation " + op);
    }, 6);
}

}  // namespace webkit
