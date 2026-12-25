#pragma once

// SHA-256 with the processor's own SHA instructions where the system offers
// them: Windows' CNG, macOS' CommonCrypto, and on Linux a few lines of
// intrinsics when the processor has them. QCryptographicHash computes it in
// plain C++ (about 230 MB/s on a machine whose processor does 2 GB/s), which
// made the fingerprint of an image take longer than building it. Falls back
// to QCryptographicHash; the digest is the same either way.

#include <QByteArray>
#include <QByteArrayView>

#include <memory>

namespace fw {

class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    void addData(QByteArrayView data);
    // The digest (32 bytes) of everything added. Call it once, last.
    QByteArray result();

    static QByteArray hash(QByteArrayView data);
    // What does the work here, for the log and the tests: "cng",
    // "commoncrypto", "sha-ni" or "qt".
    static const char* backend();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};

} // namespace fw
