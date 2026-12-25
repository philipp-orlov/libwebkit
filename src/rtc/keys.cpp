// Copyright (c) 2026 Philipp Orlov
// SPDX-License-Identifier: Apache-2.0

#include "rtc/keys.hpp"

#include <array>
#include <ctime>

#include "crypt/p256.hpp"
#include "crypt/random.hpp"
#include "crypt/rsa.hpp"
#include "hash/digests.hpp"

namespace webkit::rtc {

namespace {

// ---------------------------------------------------------------------------------------------------- DER ---

Bytes der(std::uint8_t tag, View content)
{
    Writer w;
    w.u8(tag);
    if (content.size() < 128)
        w.u8(content.size());
    else if (content.size() < 256)
        w.u8(0x81).u8(content.size());
    else
        w.u8(0x82).u16(content.size());
    w.add(content);
    return std::move(w.out);
}

Bytes join(std::initializer_list<Bytes> parts)
{
    Bytes out;
    for (const Bytes& p : parts)
        out.insert(out.end(), p.begin(), p.end());
    return out;
}

/// A positive number, as few bytes as it needs.
Bytes derInteger(View number)
{
    while (number.size() > 1 && number[0] == 0)
        number = number.subspan(1);
    Bytes v(number.begin(), number.end());
    if (v[0] & 0x80)
        v.insert(v.begin(), 0);
    return der(2, v);
}

const std::uint8_t kEcdsaSha256[] = {6, 8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 4, 3, 2};
const std::uint8_t kEcKey[] = {6, 7, 0x2a, 0x86, 0x48, 0xce, 0x3d, 2, 1, 6, 8, 0x2a, 0x86, 0x48, 0xce, 0x3d, 3, 1, 7};
const std::uint8_t kRsaKey[] = {6, 9, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 1, 1, 1};

/// The next element; `content`: what is in it.
bool element(Reader& r, std::uint8_t tag, View& content)
{
    if (r.u8() != tag)
        return false;
    std::size_t size = r.u8();
    if (size & 0x80) {
        if ((size & 0x7f) > 3)
            return false;
        size = std::size_t(r.number(int(size & 0x7f)));
    }
    content = r.take(size);
    return r.ok;
}

/// The algorithm and the key bits of a certificate.
bool publicKeyOf(View certificate, View& algorithm, View& bits)
{
    Reader all(certificate);
    View outer, body, skip, info;
    if (!element(all, 0x30, outer))
        return false;
    Reader o(outer);
    if (!element(o, 0x30, body))
        return false;
    Reader b(body);
    if (!b.empty() && b.left[0] == 0xa0 && !element(b, 0xa0, skip))  // (the version)
        return false;
    // The serial number, the algorithm, the issuer, the validity, the subject.
    if (!element(b, 2, skip) || !element(b, 0x30, skip) || !element(b, 0x30, skip) || !element(b, 0x30, skip) || !element(b, 0x30, skip) ||
        !element(b, 0x30, info))
        return false;
    Reader i(info);
    if (!element(i, 0x30, algorithm) || !element(i, 3, bits) || bits.size() < 2 || bits[0] != 0)
        return false;
    bits = bits.subspan(1);
    return true;
}

Bytes time(std::time_t t)
{
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char text[20];
    const std::size_t size = std::strftime(text, sizeof text, "%y%m%d%H%M%SZ", &tm);
    return der(0x17, View(reinterpret_cast<std::uint8_t*>(text), size));
}

}  // namespace

Bytes sha256(View data)
{
    hash::Sha256 h;
    h.update(data.data(), data.size());
    Bytes out(32);
    h.finish(out.data());
    return out;
}

Bytes signDer(const PrivateKey& key, View data)
{
    const Bytes raw = key.sign(sha256(data));
    if (raw.size() != 64)
        return {};
    return der(0x30, join({derInteger(View(raw).first(32)), derInteger(View(raw).last(32))}));
}

bool verifyWith(View certificate, std::uint16_t algorithm, View data, View signature)
{
    View kind, bits;
    if (!publicKeyOf(certificate, kind, bits))
        return false;
    const auto is = [&](View oid) { return kind.size() >= oid.size() && std::equal(oid.begin(), oid.end(), kind.begin()); };
    View inner, a, b;
    if (algorithm == 0x0403) {
        Reader s(signature);
        if (!is(kEcKey) || bits.size() != crypto::kP256PointBytes || bits[0] != 4 || !element(s, 0x30, inner))
            return false;
        Reader n(inner);
        return element(n, 2, a) && element(n, 2, b) && crypto::p256Verify(bits.data(), data.data(), data.size(), a.data(), a.size(), b.data(), b.size());
    }
    if (algorithm == 0x0401) {
        Reader k(bits);
        if (!is(kRsaKey) || !element(k, 0x30, inner))
            return false;
        Reader n(inner);
        if (!element(n, 2, a) || !element(n, 2, b))
            return false;
        while (!a.empty() && a[0] == 0)
            a = a.subspan(1);
        return crypto::rsaVerify(a.data(), a.size(), b.data(), b.size(), crypto::RsaDigest::Sha256, data.data(), data.size(), signature.data(), signature.size());
    }
    return false;
}

#if !defined(_WIN32)
// (Pages have no RTCPeerConnection here yet: bindings_window.cpp.)
std::unique_ptr<PrivateKey> makeKey(bool) { return nullptr; }
#endif

std::shared_ptr<const Certificate> makeCertificate()
{
    auto out = std::make_shared<Certificate>();
    out->key = makeKey(true);
    if (!out->key)
        return nullptr;
    Bytes serial(8);
    crypto::randomBytes(serial.data(), serial.size());
    serial[0] = std::uint8_t(serial[0] & 0x7f) | 1;
    const Bytes algorithm = der(0x30, Bytes(std::begin(kEcdsaSha256), std::end(kEcdsaSha256)));
    // CN=WebRTC
    const std::string_view text = "WebRTC";
    const Bytes name = der(0x30, der(0x31, der(0x30, join({{6, 3, 0x55, 4, 3}, der(12, viewOf(text))}))));
    const std::time_t now = std::time(nullptr);
    const Bytes point = out->key->publicPoint();
    const Bytes info = der(0x30, join({der(0x30, Bytes(std::begin(kEcKey), std::end(kEcKey))), der(3, join({{0}, point}))}));
    const Bytes body = der(0x30, join({derInteger(serial), algorithm, name, der(0x30, join({time(now - 86400), time(now + 30 * 86400)})), name, info}));
    out->der = der(0x30, join({body, algorithm, der(3, join({{0}, signDer(*out->key, body)}))}));
    out->fingerprint = sha256(out->der);
    return out;
}

}  // namespace webkit::rtc
