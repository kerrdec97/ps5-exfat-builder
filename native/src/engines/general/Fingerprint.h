#pragma once

// The image fingerprint: the SHA-256 of a finished image in a small text file
// beside it, `<image name>.sha256` ("Game.exfat.sha256").
//
// A build's verification says the image holds the game's files. It says
// nothing about the file a month later, after a copy to a USB drive or an
// upload: the fingerprint does. A build writes it when
// verification.writeFingerprint is on (off by default: the image is read once
// more), and every Verify job compares an image with the fingerprint that
// lies beside it, whoever wrote it.
//
// The file is what `sha256sum` writes and checks ("<hash> *<name>", one line,
// LF), so it can be checked without this app: `sha256sum -c Game.exfat.sha256`.
// Comment lines carry what this app adds: that it wrote the file, and the
// image's size and date at that moment. A fingerprint this app wrote is this
// app's to replace or remove when it replaces or edits the image; one from
// elsewhere is the user's file and is only ever read.

#include "jobs/Job.h"

#include <QDateTime>

#include <optional>

namespace fw::general {

namespace fingerprint {

struct Record {
    QString sha256;     // 64 lowercase hex digits
    QString fileName;   // the name on the hash line (not compared: the file beside the image is the image's)
    qint64 size = -1;   // the image's size when the fingerprint was made; -1: not recorded
    QDateTime modified; // its date then (UTC, to the second); invalid: not recorded
    bool ours = false;  // written by this app
};

// `<image>.sha256`.
QString sidecarPath(const QString& image);
// The text of a fingerprint file this app writes.
QByteArray format(const Record& record);
// Reads a fingerprint file's text: this app's, `sha256sum`'s (also with the
// escaped names it writes), BSD's "SHA256 (name) = hash" or a bare hash.
// CorruptData when there is no SHA-256 in it.
Result<Record> parse(const QByteArray& text);
// The fingerprint beside `image`: none when there is no such file.
Result<std::optional<Record>> read(const QString& image);

} // namespace fingerprint

// For build jobs, once the image has its final name. With
// verification.writeFingerprint on, reads the image and writes its
// fingerprint; a step of the running phase ("Writing fingerprint"). A
// fingerprint this app wrote for the image that was just replaced is removed
// first, setting on or off. Never an error: the image is finished, so a
// fingerprint that could not be written (cancelled, no space, a file of the
// user's in its place) is a warning of the outcome.
void writeFingerprintAfterBuild(const QString& image, JobContext& ctx, JobOutcome& outcome);

// For edit jobs, once the edited image is in place: a fingerprint this app
// wrote is written again (setting on) or removed (setting off), as it no
// longer fits. A fingerprint from elsewhere stays.
void refreshFingerprintAfterEdit(const QString& image, JobContext& ctx, JobOutcome& outcome);

// For a job that deleted an image it was told to delete (the source of a
// verified conversion): this app's fingerprint of it goes too, so that no
// file is left that describes nothing. A fingerprint from elsewhere stays.
void removeFingerprintOfDeletedImage(const QString& image, JobContext& ctx);

// For verify jobs, after their own checks passed (does nothing otherwise, or
// when no fingerprint lies beside the image): reads the image and compares; a
// step of the running phase ("Checking fingerprint"). A difference makes the
// verification fail; a fingerprint file that cannot be read is a warning.
// Cancelled when the job is cancelled meanwhile.
Status checkFingerprint(const QString& image, JobContext& ctx, JobOutcome& outcome);

} // namespace fw::general
