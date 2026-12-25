#include "core/Sha256.h"

#include <QCryptographicHash>
#include <QtGlobal>

#include <algorithm>
#include <cstring>
#include <optional>

#if defined(Q_OS_WIN)
#include <windows.h>
#include <bcrypt.h>
#elif defined(Q_OS_MACOS)
#include <CommonCrypto/CommonDigest.h>
#elif defined(__x86_64__) && defined(__GNUC__)
#define FW_SHA_NI 1
#include <cpuid.h>
#include <immintrin.h>
#endif

namespace fw {

#ifdef FW_SHA_NI
namespace {

alignas(16) constexpr quint32 kRound[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

bool cpuHasShaNi()
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 19)) || !(c & (1u << 9))) // SSE4.1, SSSE3
        return false;
    return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 29)); // SHA
}

// The compression function over whole 64-byte blocks, as the instruction set's
// documentation lays it out (state kept as ABEF / CDGH).
__attribute__((target("sha,sse4.1,ssse3"))) void shaNiBlocks(quint32 state[8], const uchar* p, size_t blocks)
{
    const __m128i swap = _mm_set_epi64x(0x0c0d0e0f08090a0bLL, 0x0405060700010203LL);
    __m128i t = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(state)), 0xB1);      // CDAB
    __m128i s1 = _mm_shuffle_epi32(_mm_loadu_si128(reinterpret_cast<const __m128i*>(state + 4)), 0x1B); // EFGH
    __m128i s0 = _mm_alignr_epi8(t, s1, 8);                                                              // ABEF
    s1 = _mm_blend_epi16(s1, t, 0xF0);                                                                   // CDGH
    for (; blocks; --blocks, p += 64) {
        const __m128i was0 = s0, was1 = s1;
        __m128i w[4];
        for (int i = 0; i < 4; ++i)
            w[i] = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 16 * i)), swap);
        for (int r = 0; r < 16; ++r) {
            if (r >= 4) {
                // The next four schedule words out of the last sixteen.
                __m128i x = _mm_sha256msg1_epu32(w[0], w[1]);
                x = _mm_add_epi32(x, _mm_alignr_epi8(w[3], w[2], 4));
                x = _mm_sha256msg2_epu32(x, w[3]);
                w[0] = w[1];
                w[1] = w[2];
                w[2] = w[3];
                w[3] = x;
            }
            const __m128i m = _mm_add_epi32(r < 4 ? w[r] : w[3], _mm_load_si128(reinterpret_cast<const __m128i*>(kRound + 4 * r)));
            s1 = _mm_sha256rnds2_epu32(s1, s0, m);
            s0 = _mm_sha256rnds2_epu32(s0, s1, _mm_shuffle_epi32(m, 0x0E));
        }
        s0 = _mm_add_epi32(s0, was0);
        s1 = _mm_add_epi32(s1, was1);
    }
    t = _mm_shuffle_epi32(s0, 0x1B);        // FEBA
    s1 = _mm_shuffle_epi32(s1, 0xB1);       // DCHG
    s0 = _mm_blend_epi16(t, s1, 0xF0);      // DCBA
    s1 = _mm_alignr_epi8(s1, t, 8);         // HGFE
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state), s0);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(state + 4), s1);
}

const bool kShaNi = cpuHasShaNi();

} // namespace
#endif

struct Sha256::Impl {
    std::optional<QCryptographicHash> qt; // when nothing faster is there
#if defined(Q_OS_WIN)
    BCRYPT_HASH_HANDLE h = nullptr;
    ~Impl()
    {
        if (h)
            BCryptDestroyHash(h);
    }
#elif defined(Q_OS_MACOS)
    CC_SHA256_CTX ctx{};
#elif defined(FW_SHA_NI)
    quint32 state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uchar tail[64] = {};
    size_t tailLen = 0;
    quint64 total = 0;
#endif
};

Sha256::Sha256() : d(std::make_unique<Impl>())
{
#if defined(Q_OS_WIN)
    if (BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &d->h, nullptr, 0, nullptr, 0, 0) >= 0 && d->h)
        return;
    d->h = nullptr;
#elif defined(Q_OS_MACOS)
    if (CC_SHA256_Init(&d->ctx) == 1)
        return;
#elif defined(FW_SHA_NI)
    if (kShaNi)
        return;
#endif
    d->qt.emplace(QCryptographicHash::Sha256);
}

Sha256::~Sha256() = default;

void Sha256::addData(QByteArrayView data)
{
    if (d->qt) {
        d->qt->addData(data);
        return;
    }
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    // Both take 32-bit lengths.
    for (qsizetype at = 0; at < data.size();) {
        const qsizetype n = std::min<qsizetype>(data.size() - at, 1 << 30);
#if defined(Q_OS_WIN)
        // Cannot fail for a valid handle and buffer; a failure must still
        // never pass for a digest, so the handle is given up and result() is empty.
        if (d->h && BCryptHashData(d->h, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data() + at)), ULONG(n), 0) < 0) {
            BCryptDestroyHash(d->h);
            d->h = nullptr;
        }
#else
        CC_SHA256_Update(&d->ctx, data.data() + at, CC_LONG(n));
#endif
        at += n;
    }
#elif defined(FW_SHA_NI)
    const uchar* p = reinterpret_cast<const uchar*>(data.data());
    size_t n = size_t(data.size());
    d->total += n;
    if (d->tailLen) {
        const size_t take = std::min(n, 64 - d->tailLen);
        std::memcpy(d->tail + d->tailLen, p, take);
        d->tailLen += take;
        p += take;
        n -= take;
        if (d->tailLen < 64)
            return;
        shaNiBlocks(d->state, d->tail, 1);
        d->tailLen = 0;
    }
    shaNiBlocks(d->state, p, n / 64);
    p += n / 64 * 64;
    d->tailLen = n % 64;
    if (d->tailLen)
        std::memcpy(d->tail, p, d->tailLen);
#endif
}

QByteArray Sha256::result()
{
    if (d->qt)
        return d->qt->result();
    QByteArray out(32, '\0');
#if defined(Q_OS_WIN)
    if (!d->h || BCryptFinishHash(d->h, reinterpret_cast<PUCHAR>(out.data()), 32, 0) < 0)
        return {};
#elif defined(Q_OS_MACOS)
    CC_SHA256_Final(reinterpret_cast<unsigned char*>(out.data()), &d->ctx);
#elif defined(FW_SHA_NI)
    uchar end[128] = {};
    std::memcpy(end, d->tail, d->tailLen);
    end[d->tailLen] = 0x80;
    const size_t len = d->tailLen < 56 ? 64 : 128;
    const quint64 bits = d->total * 8;
    for (int i = 0; i < 8; ++i)
        end[len - 1 - size_t(i)] = uchar(bits >> (8 * i));
    shaNiBlocks(d->state, end, len / 64);
    for (int i = 0; i < 32; ++i)
        out[i] = char(d->state[i / 4] >> (24 - 8 * (i % 4)));
#endif
    return out;
}

QByteArray Sha256::hash(QByteArrayView data)
{
    Sha256 h;
    h.addData(data);
    return h.result();
}

const char* Sha256::backend()
{
#if defined(Q_OS_WIN)
    return Sha256().d->h ? "cng" : "qt";
#elif defined(Q_OS_MACOS)
    return "commoncrypto";
#elif defined(FW_SHA_NI)
    return kShaNi ? "sha-ni" : "qt";
#else
    return "qt";
#endif
}

} // namespace fw
