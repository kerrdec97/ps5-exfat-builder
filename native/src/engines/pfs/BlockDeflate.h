#pragma once

// zlib-compresses one 64 KiB block, byte for byte as zlib does, in less time.
//
// Part of the Lazy_MkPFS port's PFSC codec: the blocks must stay what
// zlib.compress(block, level) writes (window 15, memLevel 8, default strategy),
// so this is zlib's own algorithm with every decision left as it is: the same
// hash chains, lazy matching, block splitting and Huffman trees. What differs
// is how the work is done: the block is known whole, so there is no window to
// fill or slide; matches are compared 8 bytes at a time and rejected by 4;
// codes are written through a 64-bit buffer. tst_pfs_deflate compares the
// output with zlib's for every level.
//
// This is an altered version of parts of zlib 1.4 (deflate.c, trees.c),
// Copyright (C) 1995-2026 Jean-loup Gailly and Mark Adler, under the zlib
// licence (native/packaging/THIRD_PARTY_NOTICES-native.md).

#include <cstdint>
#include <memory>

namespace fw::pfs {

class BlockDeflater {
public:
    static constexpr int kBlock = 0x10000;
    // Room compress() needs at `out`: a block that does not shrink is stored
    // (5 bytes for each of its parts), and whole words are written.
    static constexpr int kOutputRoom = kBlock + 256;

    explicit BlockDeflater(int level); // 1..9
    ~BlockDeflater();
    BlockDeflater(const BlockDeflater&) = delete;
    BlockDeflater& operator=(const BlockDeflater&) = delete;

    // `in`: exactly kBlock bytes. Returns the length of the zlib stream.
    int compress(const char* in, char* out);

private:
    struct State;
    std::unique_ptr<State> d;
};

} // namespace fw::pfs
