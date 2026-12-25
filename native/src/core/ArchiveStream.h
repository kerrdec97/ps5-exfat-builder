#pragma once

// Streaming an archived dump straight into an image (GitHub #37), with no
// copy of the game on disk.
//
// An image builder plans its layout from the archive's list alone
// (listArchiveGame(), ArchiveSource.h: names, sizes and times are listed
// without decoding anything), writes everything but the files' data, and
// then calls streamGameInto(): ONE sequential pass through the archive (what
// a solid 7z or RAR needs) that writes each file's bytes at the offsets the
// plan gave it, in whatever order the archive stores them. A ZIP, which can
// be read in any order, is read in the order of the image instead.
//
// Every entry's checksum is verified while it is decoded (CRC-32 of a ZIP
// entry, the 7z and RAR checksums), as when unpacking; an entry that is
// damaged, larger or smaller than listed, not listed or listed twice fails
// the pass. While a file is written its bytes are digested (ContentDigest):
// the build reads the finished image back and compares each file with that
// digest, since there is no folder to compare it with.
//
// Memory: one write buffer of `bufferBytes` (plus what the decoder of the
// archive's method needs, as when unpacking, and what waits unpacked from a
// ZIP: zip::EntriesAhead). Nothing is written anywhere but
// into the image.

#include "core/ArchiveSource.h"
#include "core/Cancellation.h"
#include "core/Progress.h"
#include "core/Result.h"

#include <QString>

#include <functional>
#include <memory>
#include <vector>

namespace fw::archive {

// A run of one file's bytes in the image.
struct Extent {
    qint64 fileOffset = 0;  // where the run starts in the file
    qint64 imageOffset = 0; // where it goes in the image
    qint64 length = 0;
};

// Where an item of GameListing::items goes. `write` false: not in the image
// (excluded, or replaced by a file the build made); it is passed over. The
// extents of a written file cover it exactly, in file order (none for an
// empty file).
struct Placement {
    bool write = false;
    std::vector<Extent> extents;
};

// A 64-bit digest of a file's bytes, the same however they are cut into
// pieces: CRC-32 and Adler-32 (zlib) side by side. It tells a file that was
// written or read back wrongly from the one decoded from the archive; it is
// not meant to stand against someone forging data.
class ContentDigest {
public:
    void add(const char* data, qint64 size);
    quint64 value() const { return of(m_crc, m_adler); }
    // From the two sums, when they are known already.
    static quint64 of(quint32 crc, quint32 adler) { return (quint64(crc) << 32) | adler; }

private:
    quint32 m_crc = 0;
    quint32 m_adler = 1;
};

struct StreamStats {
    qint64 files = 0;            // files written
    qint64 bytes = 0;            // their bytes
    std::vector<quint64> digests; // per item; 0 for an item not written
    qint64 elapsedMs = 0;
};

// One pass through the game's files, for a build that does something else
// with the bytes than writing them into an image (the zstd packer, GamePack.h).
// `wanted` lists items of game.items (files), each once; a ZIP is read in that
// order, a 7z or RAR in the order it stores them. Every wanted item is
// delivered exactly once: begin(item), its bytes in order through data(), then
// end(). The checks are streamGameInto()'s: checksums verified while decoded,
// an entry larger or smaller than listed, missing, unlisted or listed twice
// fails the pass (CorruptData); items not wanted are passed over. `digest`,
// if set, gets the ContentDigest of each file's bytes, just before end().
// `threads`: how many files of a ZIP are unpacked at the same time (they are
// still delivered one by one); 1 when the archive is on a hard disk
// (general::readersAtOnce()). A 7z or RAR has one stream.
struct GameFileVisitor {
    std::function<Status(int item)> begin;
    std::function<Status(const char* data, qint64 size)> data;
    std::function<Status()> end;
    std::function<void(quint64 digest)> digest = {};
};
Status visitGameFiles(const GameListing& game, const std::vector<int>& wanted, const GameFileVisitor& visitor,
                      const CancellationToken& token, int threads = 1);

// An archive carries a checksum of every file, checked while it is decoded.
// An image does not: what a drive or a cable got wrong while it was read once
// would go into the new image, and be verified there as if it were right. So
// the files of an image (GameListing::feed) are read a second time during the
// new image's verification and compared with `digests`, one per item as
// StreamStats gives them. With `threads` > 1 that runs beside the
// verification from the constructor on; else (a hard disk, which would seek
// between the two images) before it, in readFirst().
// `wanted` false, or the game is an archive's: nothing is read.
class SecondReading {
public:
    SecondReading(const GameListing& game, std::vector<quint64> digests, bool wanted, const CancellationToken& token, int threads);
    ~SecondReading(); // gives up what is left
    SecondReading(const SecondReading&) = delete;
    SecondReading& operator=(const SecondReading&) = delete;
    // Reads now what the constructor did not start to read, as a step of the
    // reporter's current phase; the caller begins that phase again for what
    // follows. VerificationFailed: a file did not read the same twice.
    Status readFirst(ProgressReporter* progress);
    // Waits for the end; the same failure.
    Status finish();
    // Gives up what is left. VerificationFailed when a file had already not
    // read the same twice: a cancel does not make that image good.
    Status giveUp();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

// Writes the game's files into `image`, an existing file that already has its
// full length (the builder's metadata pass made it). Placements are indexed
// like game.items. Runs of zeros of 1 MiB or more are left as they are (the
// image is new, so they read back as zeros). Progress: bytes and files
// written. The image is flushed, not synced to the device. `threads` as for
// visitGameFiles().
Result<StreamStats> streamGameInto(const GameListing& game, const std::vector<Placement>& placements, const QString& image,
                                   qint64 bufferBytes, const CancellationToken& token, ProgressReporter* progress = nullptr,
                                   int threads = 1);

// What a build log says about a streamed archive: "Building straight from
// Game.7z (one pass, nothing is unpacked to disk)".
QString streamingLogLine(const QString& archive);
// And about an image that is converted.
QString convertingLogLine(const QString& image);
// What the log of a build with zstd packs says (packGameFromArchive): from a
// ZIP nothing is written but the packs and the loose files; from a 7z or RAR
// (`zip` false) the packs' compressed chunks wait in the job's temporary
// folder until the packs are written in their own order. Starts like
// streamingLogLine().
QString packingLogLine(const QString& archive, bool zip);
// What it says when the archive is unpacked first, and why.
QString unpackFirstLogLine(const QString& archive, const QString& why);

} // namespace fw::archive
