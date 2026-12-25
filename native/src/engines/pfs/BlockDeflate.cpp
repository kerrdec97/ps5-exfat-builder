// See BlockDeflate.h: an altered version of parts of zlib 1.4 (deflate.c,
// trees.c), Copyright (C) 1995-2026 Jean-loup Gailly and Mark Adler, under the
// zlib licence.

#include "engines/pfs/BlockDeflate.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace fw::pfs {

namespace {

static_assert(std::endian::native == std::endian::little);

constexpr uint32_t kSize = BlockDeflater::kBlock;
constexpr uint32_t kMinMatch = 3, kMaxMatch = 258;
constexpr uint32_t kWindow = 32768, kWindowMask = kWindow - 1;
constexpr uint32_t kMaxDist = kWindow - (kMaxMatch + kMinMatch + 1); // zlib's MAX_DIST
constexpr uint32_t kTooFar = 4096;
constexpr uint32_t kHashSize = 32768;      // memLevel 8: 15 bits, shift 5
constexpr uint32_t kSymbols = 16384 - 1;   // a deflate block ends after this many
constexpr uint32_t kRankedFrom = 128;      // the chain length from which ranks pay
constexpr uint32_t kOffsetsTried = 4, kOffsetStep = 3, kWorthALook = 8; // longerThan()

constexpr int kMaxBits = 15, kMaxLenBits = 7;
constexpr int kLiterals = 256, kEndBlock = 256, kLengthCodes = 29, kLCodes = kLiterals + 1 + kLengthCodes;
constexpr int kDCodes = 30, kBlCodes = 19, kHeapSize = 2 * kLCodes + 1;
constexpr int kRep3To6 = 16, kRepZero3To10 = 17, kRepZero11To138 = 18;

constexpr uint8_t kExtraLen[kLengthCodes] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
constexpr uint8_t kExtraDist[kDCodes] = {0, 0, 0, 0, 1, 1, 2,  2,  3,  3,  4,  4,  5,  5,  6,
                                         6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
constexpr uint8_t kExtraBl[kBlCodes] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 7};
constexpr uint8_t kBlOrder[kBlCodes] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

struct Config {
    uint16_t good, lazy, nice, chain;
    bool slow;
};
constexpr Config kConfig[10] = {
    {0, 0, 0, 0, false},         {4, 4, 8, 4, false},        {4, 5, 16, 8, false},       {4, 6, 32, 32, false},
    {4, 4, 16, 16, true},        {8, 16, 32, 32, true},      {8, 16, 128, 128, true},    {8, 32, 128, 256, true},
    {32, 128, 258, 1024, true},  {32, 258, 258, 4096, true},
};

struct Code {
    uint16_t bits = 0;
    uint16_t len = 0;
};

constexpr uint16_t reversed(unsigned code, int len)
{
    unsigned r = 0;
    for (; len > 0; --len, code >>= 1)
        r = r << 1 | (code & 1);
    return uint16_t(r);
}

// zlib's tr_static_init().
struct Tables {
    std::array<uint8_t, 256> lengthCode{}; // of match length - 3
    std::array<uint8_t, kLengthCodes> baseLength{};
    std::array<uint8_t, 512> distCode{};   // of distance - 1: < 256, else 256 + (it >> 7)
    std::array<uint16_t, kDCodes> baseDist{};
    std::array<Code, kLCodes + 2> lit{};
    std::array<Code, kDCodes> dist{};

    constexpr Tables()
    {
        int length = 0;
        for (int code = 0; code < kLengthCodes - 1; ++code) {
            baseLength[size_t(code)] = uint8_t(length);
            for (int n = 0; n < (1 << kExtraLen[code]); ++n)
                lengthCode[size_t(length++)] = uint8_t(code);
        }
        lengthCode[255] = kLengthCodes - 1; // 258 has a code of its own
        baseLength[kLengthCodes - 1] = 0;

        int dst = 0, code = 0;
        for (; code < 16; ++code) {
            baseDist[size_t(code)] = uint16_t(dst);
            for (int n = 0; n < (1 << kExtraDist[code]); ++n)
                distCode[size_t(dst++)] = uint8_t(code);
        }
        dst >>= 7;
        for (; code < kDCodes; ++code) {
            baseDist[size_t(code)] = uint16_t(dst << 7);
            for (int n = 0; n < (1 << (kExtraDist[code] - 7)); ++n)
                distCode[size_t(256 + dst++)] = uint8_t(code);
        }
        for (int n = 0; n < kLCodes + 2; ++n) {
            // 7 bits: 256..279 from 0; 8: 0..143 from 0x30, 280..287 from 0xC0; 9: 144..255 from 0x190
            const int len = n <= 143 ? 8 : n <= 255 ? 9 : n <= 279 ? 7 : 8;
            const int bits = n <= 143 ? 0x30 + n : n <= 255 ? 0x190 + n - 144 : n <= 279 ? n - 256 : 0xC0 + n - 280;
            lit[size_t(n)] = {reversed(unsigned(bits), len), uint16_t(len)};
        }
        for (int n = 0; n < kDCodes; ++n)
            dist[size_t(n)] = {reversed(unsigned(n), 5), 5};
    }
    constexpr unsigned codeOfDistance(unsigned d) const { return d < 256 ? distCode[d] : distCode[256 + (d >> 7)]; }
};
constexpr Tables kT;

inline uint32_t load32(const uint8_t* p)
{
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint64_t load64(const uint8_t* p)
{
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

class BitWriter {
public:
    void start(uint8_t* p)
    {
        m_p = p;
        m_buf = 0;
        m_n = 0;
    }
    // At most 48 bits between two calls of flush().
    void put(uint32_t bits, unsigned count)
    {
        m_buf |= uint64_t(bits) << m_n;
        m_n += count;
    }
    void put(Code c) { put(c.bits, c.len); }
    void flush()
    {
        std::memcpy(m_p, &m_buf, 8);
        m_p += m_n >> 3;
        m_buf >>= m_n & ~7u;
        m_n &= 7;
    }
    void align() // to the next byte
    {
        m_n = (m_n + 7) & ~7u;
        flush();
    }
    void bytes(const uint8_t* p, uint32_t n) // aligned
    {
        std::memcpy(m_p, p, n);
        m_p += n;
    }
    uint8_t* position() const { return m_p; }

private:
    uint8_t* m_p = nullptr;
    uint64_t m_buf = 0;
    unsigned m_n = 0;
};

// One Huffman tree (zlib's tree_desc and its ct_data).
template <int Elems, int MaxLength>
struct Tree {
    std::array<uint32_t, 2 * Elems + 1> freq{};
    std::array<uint8_t, 2 * Elems + 1> len{};
    std::array<Code, Elems> codes{};
    int maxCode = -1;

    void clear() { std::fill_n(freq.begin(), Elems, 0u); }
};

} // namespace

struct BlockDeflater::State {
    // The block, and zeros behind it: matches are compared by whole words.
    alignas(64) uint8_t window[kSize + 64];
    alignas(64) uint16_t head[kHashSize];
    alignas(64) uint16_t prev[kWindow];
    alignas(64) uint16_t rank[kSize]; // how many strings are in a position's chain before it
    uint16_t symDist[kSymbols + 1];
    uint8_t symByte[kSymbols + 1];
    uint32_t symbols = 0;
    bool matches = false; // any among them

    Tree<kLCodes, kMaxBits> lit;
    Tree<kDCodes, kMaxBits> dist;
    Tree<kBlCodes, kMaxLenBits> bl;
    int64_t optLen = 0, staticLen = 0;

    // Tree building.
    uint32_t key[kHeapSize]; // frequency and depth: zlib's smaller() is <=
    uint16_t dad[kHeapSize];
    int heap[kHeapSize];

    BitWriter out;
    uint32_t blockStart = 0;
    Config config{};
    uint8_t header[2] = {};

    // ---- matches ---------------------------------------------------------------------

    static uint32_t hashOf(uint32_t bytes) // of the first three
    {
        return ((bytes & 0xFF) << 10 ^ (bytes >> 8 & 0xFF) << 5 ^ (bytes >> 16 & 0xFF)) & (kHashSize - 1);
    }
    template <bool Ranked>
    uint32_t insert(uint32_t pos)
    {
        uint16_t& h = head[hashOf(load32(window + pos))];
        const uint32_t before = h;
        prev[pos & kWindowMask] = uint16_t(before);
        if constexpr (Ranked)
            rank[pos] = uint16_t(rank[before] + 1); // rank[0] is -1
        h = uint16_t(pos);
        return before;
    }

    // What longest_match() looks for at one position.
    struct Search {
        const uint8_t* window;
        const uint8_t* scan;
        uint32_t cap;   // no match is longer
        uint32_t nice;  // the search ends with one this long
        uint32_t limit; // matches start behind it

        // How far the bytes at `match` are the same, `n` of them known to be.
        uint32_t length(uint32_t match, uint32_t n) const
        {
            const uint8_t* const m = window + match;
            for (; n < cap; n += 8)
                if (const uint64_t x = load64(scan + n) ^ load64(m + n))
                    return std::min(n + (uint32_t(std::countr_zero(x)) >> 3), cap);
            return cap;
        }
        // The last four bytes of a match longer than `best`: they differ most often.
        bool maybeLonger(uint32_t match, uint32_t best) const { return load32(window + match + best - 3) == load32(scan + best - 3); }
    };

    // longest_match(): a match longer than `best`, or `best` itself. Of equally
    // long ones the first in the chain, that is the nearest, wins; only the
    // first `chain` ones are looked at.
    template <bool Ranked>
    uint32_t longest(uint32_t pos, uint32_t cur, uint32_t best, uint32_t& start) const
    {
        uint32_t chain = best >= config.good ? config.chain >> 2 : config.chain;
        const uint32_t left = kSize - pos;
        const Search s{window, window + pos, std::min(kMaxMatch, left), std::min<uint32_t>(config.nice, left),
                       pos > kMaxDist ? pos - kMaxDist : 0};
        if (best >= s.cap)
            return best; // nothing longer is possible
        const uint32_t lastRank = Ranked ? uint32_t(rank[cur]) - chain : 0; // of the first one not looked at any more

        if (best < kMinMatch) {
            // Any three equal bytes will do.
            const uint32_t first = load32(s.scan);
            for (;;) {
                const bool found = ((load32(window + cur) ^ first) & 0xFFFFFF) == 0;
                if (found) {
                    best = s.length(cur, 3);
                    start = cur;
                    if (best >= s.nice || best >= s.cap)
                        return best;
                    if constexpr (Ranked)
                        return longerThan(pos, cur, best, start, s, int32_t(lastRank));
                }
                cur = prev[cur & kWindowMask];
                if (cur <= s.limit || --chain == 0)
                    return best;
                if (found)
                    break;
            }
        } else if constexpr (Ranked) {
            // (The first string of the chain may lie exactly at the limit, and
            // is then the only one looked at.)
            if (cur > s.limit)
                return longerThan(pos, pos, best, start, s, int32_t(lastRank));
        }
        for (;;) {
            if (s.maybeLonger(cur, best)) {
                if (const uint32_t n = s.length(cur, 0); n > best) {
                    best = n;
                    start = cur;
                    if (n >= s.nice || n >= s.cap)
                        return best;
                }
            }
            cur = prev[cur & kWindowMask];
            if (cur <= s.limit || --chain == 0)
                return best;
        }
    }

    // The rest of a search that has a match of `best` bytes: the longer ones
    // that start before `from`, which is that match, or `pos` when the match
    // is the one of the position before.
    //
    // zlib walks the chain of the strings that begin like this one. A longer
    // match also has the same three bytes at every other offset up to its end,
    // so any of those chains leads to it, in the same order, and the shortest
    // is the quickest way. The rank of a string in its own chain tells whether
    // zlib would still have looked at it.
    uint32_t longerThan(uint32_t pos, uint32_t from, uint32_t best, uint32_t& start, const Search& s, int32_t lastRank) const
    {
        for (;;) {
            // The strings left in the first chain, and where to go on in it.
            uint32_t offset = 0, at = prev[from & kWindowMask];
            uint32_t fewest = uint32_t(int32_t(rank[from]) - std::max(lastRank, -1));
            if (at <= s.limit)
                return best;
            if (fewest > kWorthALook) {
                // The three bytes that end where a longer match must go on:
                // the latest string with them (strings are in the chains up to
                // `pos`; what starts less than `offset` back is not found by
                // it and is looked at along the first chain).
                const auto fromHead = [&](uint32_t i) {
                    const uint32_t h = head[hashOf(load32(s.scan + i))];
                    const uint32_t near = from + i > pos ? from + i - pos : 0;
                    const uint32_t n = (h == 0 ? 0 : uint32_t(rank[h]) + 1) + near / 2;
                    if (n < fewest) {
                        fewest = n;
                        offset = i;
                        at = h;
                    }
                };
                fromHead(best - 2);
                // Inside the match just found: the string there continues the
                // same chain.
                for (uint32_t i = best - 2, tries = 0; i > kOffsetStep && tries < kOffsetsTried && fewest > kWorthALook; ++tries) {
                    i -= tries == 0 ? 1 : kOffsetStep;
                    const uint32_t q = from + i;
                    if (q > pos || from == pos) {
                        fromHead(i);
                    } else if (rank[q] < fewest) {
                        fewest = rank[q];
                        offset = i;
                        at = prev[q & kWindowMask];
                    }
                }
            }
            uint32_t found = 0;
            if (offset > 0 && from + offset > pos + 1) {
                for (uint32_t c = prev[from & kWindowMask]; c > s.limit && c + offset > pos; c = prev[c & kWindowMask]) {
                    if (int32_t(rank[c]) <= lastRank)
                        return best;
                    if (s.maybeLonger(c, best)) {
                        if (const uint32_t n = s.length(c, 0); n > best) {
                            best = n;
                            found = c;
                            break;
                        }
                    }
                }
            }
            if (found == 0) {
                for (; at > offset; at = prev[at & kWindowMask]) {
                    const uint32_t c = at - offset;
                    if (c <= s.limit)
                        return best;
                    if (c >= from || !s.maybeLonger(c, best))
                        continue;
                    const uint32_t n = s.length(c, 0);
                    if (n < kMinMatch)
                        continue; // not in the first chain
                    if (int32_t(rank[c]) <= lastRank)
                        return best;
                    if (n > best) {
                        best = n;
                        found = c;
                        break;
                    }
                }
                if (found == 0)
                    return best;
            }
            start = found;
            if (best >= s.nice || best >= s.cap)
                return best;
            from = found;
        }
    }

    // ---- symbols ---------------------------------------------------------------------

    bool literal(uint8_t c)
    {
        symDist[symbols] = 0;
        symByte[symbols++] = c;
        ++lit.freq[c];
        return symbols == kSymbols;
    }
    bool match(uint32_t distance, uint32_t length)
    {
        symDist[symbols] = uint16_t(distance);
        symByte[symbols++] = uint8_t(length - kMinMatch);
        ++lit.freq[size_t(kT.lengthCode[length - kMinMatch]) + kLiterals + 1];
        ++dist.freq[kT.codeOfDistance(distance - 1)];
        matches = true;
        return symbols == kSymbols;
    }

    // deflate_slow(). Every string is inserted, up to the current one.
    template <bool Ranked>
    void slow()
    {
        rank[0] = uint16_t(-2); // -1 once it is inserted: 0 means "no string" in the chains
        uint32_t pos = 0, matchLen = kMinMatch - 1, matchStart = 0;
        bool available = false;
        while (pos < kSize) {
            const uint32_t chainHead = kSize - pos >= kMinMatch ? insert<Ranked>(pos) : 0;
            const uint32_t prevLen = matchLen, prevMatch = matchStart;
            matchLen = kMinMatch - 1;
            if (chainHead != 0 && prevLen < config.lazy && pos - chainHead <= kMaxDist) {
                matchLen = longest<Ranked>(pos, chainHead, prevLen, matchStart);
                if (matchLen == kMinMatch && pos - matchStart > kTooFar)
                    matchLen = kMinMatch - 1;
            }
            if (prevLen >= kMinMatch && matchLen <= prevLen) {
                const bool full = match(pos - 1 - prevMatch, prevLen);
                const uint32_t end = pos + prevLen - 1; // pos - 1 and pos are inserted
                for (uint32_t p = pos + 1, stop = std::min(end, kSize - kMinMatch + 1); p < stop; ++p)
                    insert<Ranked>(p);
                pos = end;
                available = false;
                matchLen = kMinMatch - 1;
                if (full)
                    endBlock(pos, false);
            } else if (available) {
                if (literal(window[pos - 1]))
                    endBlock(pos, false);
                ++pos;
            } else {
                available = true;
                ++pos;
            }
        }
        if (available)
            literal(window[pos - 1]);
        endBlock(kSize, true);
    }

    // deflate_fast()
    void fast()
    {
        uint32_t pos = 0;
        while (pos < kSize) {
            const uint32_t chainHead = kSize - pos >= kMinMatch ? insert<false>(pos) : 0;
            uint32_t matchLen = 0, matchStart = 0;
            if (chainHead != 0 && pos - chainHead <= kMaxDist)
                matchLen = longest<false>(pos, chainHead, kMinMatch - 1, matchStart);
            bool full;
            if (matchLen >= kMinMatch) {
                full = match(pos - matchStart, matchLen);
                const uint32_t end = pos + matchLen;
                if (matchLen <= config.lazy && kSize - end >= kMinMatch)
                    for (uint32_t p = pos + 1; p < end; ++p)
                        insert<false>(p);
                pos = end;
            } else {
                full = literal(window[pos]);
                ++pos;
            }
            if (full)
                endBlock(pos, false);
        }
        endBlock(kSize, true);
    }

    // ---- trees -----------------------------------------------------------------------

    void sink(int k, int heapLen)
    {
        const int v = heap[k];
        const uint32_t vk = key[v];
        for (int j = k << 1; j <= heapLen; j <<= 1) {
            if (j < heapLen && key[heap[j + 1]] <= key[heap[j]])
                ++j;
            if (vk <= key[heap[j]])
                break;
            heap[k] = heap[j];
            k = j;
        }
        heap[k] = v;
    }

    // build_tree(), gen_bitlen() and gen_codes()
    template <int Elems, int MaxLength, typename StaticLen>
    void build(Tree<Elems, MaxLength>& t, const uint8_t* extra, int extraBase, StaticLen staticLenOf)
    {
        constexpr int kEnd = 2 * Elems + 1;
        int heapLen = 0, heapMax = kEnd, maxCode = -1;
        for (int n = 0; n < Elems; ++n) {
            if (t.freq[size_t(n)] != 0) {
                heap[++heapLen] = maxCode = n;
                key[n] = t.freq[size_t(n)] << 8;
            } else {
                t.len[size_t(n)] = 0;
            }
        }
        while (heapLen < 2) { // at least two codes
            const int node = heap[++heapLen] = maxCode < 2 ? ++maxCode : 0;
            t.freq[size_t(node)] = 1;
            key[node] = 1u << 8;
            --optLen;
            staticLen -= staticLenOf(node);
        }
        t.maxCode = maxCode;
        for (int n = heapLen / 2; n >= 1; --n)
            sink(n, heapLen);

        int node = Elems;
        do {
            const int n = heap[1];
            heap[1] = heap[heapLen--];
            sink(1, heapLen);
            const int m = heap[1];
            heap[--heapMax] = n;
            heap[--heapMax] = m;
            const uint32_t depth = std::max(key[n] & 0xFF, key[m] & 0xFF) + 1;
            key[node] = ((key[n] >> 8) + (key[m] >> 8)) << 8 | (depth & 0xFF);
            dad[n] = dad[m] = uint16_t(node);
            heap[1] = node++;
            sink(1, heapLen);
        } while (heapLen >= 2);
        heap[--heapMax] = heap[1];

        uint32_t count[kMaxBits + 1] = {};
        int overflow = 0;
        t.len[size_t(heap[heapMax])] = 0;
        int h = heapMax + 1;
        for (; h < kEnd; ++h) {
            const int n = heap[h];
            int bits = t.len[dad[n]] + 1;
            if (bits > MaxLength) {
                bits = MaxLength;
                ++overflow;
            }
            t.len[size_t(n)] = uint8_t(bits);
            if (n > maxCode)
                continue; // not a leaf
            ++count[bits];
            const int x = n >= extraBase ? extra[n - extraBase] : 0;
            optLen += int64_t(t.freq[size_t(n)]) * (bits + x);
            staticLen += int64_t(t.freq[size_t(n)]) * staticLenOf(n) + int64_t(t.freq[size_t(n)]) * (staticLenOf(n) ? x : 0);
        }
        if (overflow > 0) {
            do {
                int bits = MaxLength - 1;
                while (count[bits] == 0)
                    --bits;
                --count[bits];
                count[bits + 1] += 2;
                --count[MaxLength];
                overflow -= 2;
            } while (overflow > 0);
            for (int bits = MaxLength; bits != 0; --bits) {
                for (uint32_t n = count[bits]; n != 0;) {
                    const int m = heap[--h];
                    if (m > maxCode)
                        continue;
                    if (t.len[size_t(m)] != bits) {
                        optLen += (int64_t(bits) - t.len[size_t(m)]) * int64_t(t.freq[size_t(m)]);
                        t.len[size_t(m)] = uint8_t(bits);
                    }
                    --n;
                }
            }
        }

        unsigned next[kMaxBits + 1] = {}, code = 0;
        for (int bits = 1; bits <= kMaxBits; ++bits) {
            code = (code + count[bits - 1]) << 1;
            next[bits] = code;
        }
        for (int n = 0; n <= maxCode; ++n)
            if (const int len = t.len[size_t(n)])
                t.codes[size_t(n)] = {reversed(next[len]++, len), uint16_t(len)};
    }

    // scan_tree() and send_tree(): the lengths of a tree's codes, run-length coded.
    template <typename Emit>
    static void runs(const uint8_t* len, int maxCode, Emit emit)
    {
        int prevLen = -1, nextLen = len[0], count = 0, most = 7, least = 4;
        if (nextLen == 0)
            most = 138, least = 3;
        for (int n = 0; n <= maxCode; ++n) {
            const int cur = nextLen;
            nextLen = n < maxCode ? len[n + 1] : 0xFFFF;
            if (++count < most && cur == nextLen)
                continue;
            if (count < least) {
                for (; count != 0; --count)
                    emit(cur, 0, 0);
            } else if (cur != 0) {
                if (cur != prevLen) {
                    emit(cur, 0, 0);
                    --count;
                }
                emit(kRep3To6, count - 3, 2);
            } else if (count <= 10) {
                emit(kRepZero3To10, count - 3, 3);
            } else {
                emit(kRepZero11To138, count - 11, 7);
            }
            count = 0;
            prevLen = cur;
            if (nextLen == 0)
                most = 138, least = 3;
            else if (cur == nextLen)
                most = 6, least = 3;
            else
                most = 7, least = 4;
        }
    }

    // compress_block()
    void send(const Code* litCodes, const Code* distCodes)
    {
        // A length's code and its extra bits in one.
        struct {
            uint32_t bits;
            uint32_t count;
        } lengths[256];
        if (matches)
            for (int l = 0; l < 256; ++l) {
                const int c = kT.lengthCode[size_t(l)];
                const Code code = litCodes[c + kLiterals + 1];
                lengths[l] = {uint32_t(code.bits) | uint32_t(kExtraLen[c] ? l - kT.baseLength[size_t(c)] : 0) << code.len,
                              uint32_t(code.len) + kExtraLen[c]};
            }
        BitWriter w = out;
        int room = 0; // literals that still fit before a flush
        for (uint32_t i = 0; i < symbols; ++i) {
            const uint32_t back = symDist[i];
            const uint8_t c = symByte[i];
            if (back == 0) {
                if (room == 0) {
                    w.flush();
                    room = 3;
                }
                --room;
                w.put(litCodes[c]);
            } else {
                w.flush();
                room = 0;
                w.put(lengths[c].bits, lengths[c].count);
                const unsigned dc = kT.codeOfDistance(back - 1);
                const Code code = distCodes[dc];
                w.put(uint32_t(code.bits) | (back - 1 - kT.baseDist[dc]) << code.len, code.len + kExtraDist[dc]);
            }
        }
        w.flush();
        w.put(litCodes[kEndBlock]);
        w.flush();
        out = w;
    }

    // _tr_flush_block() for the bytes from blockStart to `end`.
    void endBlock(uint32_t end, bool last)
    {
        const uint32_t stored = end - blockStart;
        lit.freq[kEndBlock] = 1;
        optLen = staticLen = 0;
        build(lit, kExtraLen, kLiterals + 1, [](int n) { return int(kT.lit[size_t(n)].len); });
        build(dist, kExtraDist, 0, [](int n) { return int(kT.dist[size_t(n)].len); });
        bl.clear();
        const auto count = [this](int symbol, int, int) { ++bl.freq[size_t(symbol)]; };
        runs(lit.len.data(), lit.maxCode, count);
        runs(dist.len.data(), dist.maxCode, count);
        build(bl, kExtraBl, 0, [](int) { return 0; });
        int lastBl = kBlCodes - 1;
        while (lastBl >= 3 && bl.len[kBlOrder[lastBl]] == 0)
            --lastBl;
        optLen += 3 * (int64_t(lastBl) + 1) + 5 + 5 + 4;

        int64_t optBytes = (optLen + 3 + 7) >> 3;
        const int64_t staticBytes = (staticLen + 3 + 7) >> 3;
        optBytes = std::min(optBytes, staticBytes);
        out.flush();
        if (int64_t(stored) + 4 <= optBytes) {
            out.put(0u + last, 3);
            out.align();
            out.put(stored & 0xFFFF, 16);
            out.put(~stored & 0xFFFF, 16);
            out.flush();
            out.bytes(window + blockStart, stored);
        } else if (staticBytes == optBytes) {
            out.put(2u + last, 3);
            send(kT.lit.data(), kT.dist.data());
        } else {
            out.put(4u + last, 3);
            out.put(uint32_t(lit.maxCode + 1 - 257), 5);
            out.put(uint32_t(dist.maxCode), 5);
            out.put(uint32_t(lastBl + 1 - 4), 4);
            out.flush();
            for (int i = 0; i <= lastBl; ++i) {
                out.put(bl.len[kBlOrder[i]], 3);
                out.flush();
            }
            const auto put = [this](int symbol, int extra, int bits) {
                out.put(bl.codes[size_t(symbol)]);
                out.put(uint32_t(extra), unsigned(bits));
                out.flush();
            };
            runs(lit.len.data(), lit.maxCode, put);
            runs(dist.len.data(), dist.maxCode, put);
            send(lit.codes.data(), dist.codes.data());
        }
        if (last)
            out.align();
        lit.clear();
        dist.clear();
        symbols = 0;
        matches = false;
        blockStart = end;
    }
};

BlockDeflater::BlockDeflater(int level) : d(std::make_unique<State>())
{
    level = std::clamp(level, 1, 9);
    d->config = kConfig[level];
    unsigned h = (8u + (7u << 4)) << 8 | (level < 2 ? 0u : level < 6 ? 1u : level == 6 ? 2u : 3u) << 6;
    h += 31 - h % 31;
    d->header[0] = uint8_t(h >> 8);
    d->header[1] = uint8_t(h);
}

BlockDeflater::~BlockDeflater() = default;

int BlockDeflater::compress(const char* in, char* out)
{
    State& s = *d;
    std::memcpy(s.window, in, kSize); // the zeros behind it stay
    std::memset(s.head, 0, sizeof s.head);
    s.symbols = 0;
    s.matches = false;
    s.blockStart = 0;
    s.lit.clear();
    s.dist.clear();
    auto* const o = reinterpret_cast<uint8_t*>(out);
    o[0] = s.header[0];
    o[1] = s.header[1];
    s.out.start(o + 2);
    if (!s.config.slow)
        s.fast();
    else if (s.config.chain >= kRankedFrom)
        s.slow<true>();
    else
        s.slow<false>();
    uint8_t* p = s.out.position();
    const uLong sum = adler32(adler32(0, nullptr, 0), reinterpret_cast<const Bytef*>(in), kSize);
    for (int shift = 24; shift >= 0; shift -= 8)
        *p++ = uint8_t(sum >> shift);
    return int(p - o);
}

} // namespace fw::pfs
