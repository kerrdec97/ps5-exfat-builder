#pragma once

// verification.readFromDrive: whether a verification reads what the drive has
// stored or what the system still holds of the image in memory.

#include "jobs/Job.h"

#include <QString>

namespace fw::archive {
class GameFeed;
}

namespace fw::general {

// For build and verify jobs, right before they read `image` back: with the
// setting on "external" (the default) and the image on a USB or other
// external drive, or on "always", the image is dropped from the system's file
// cache first. True when it was.
bool readBackFromDrive(const QString& image, JobContext& ctx);

// The same for the image a conversion reads, before it reads it a second time
// to compare the new image with it: what the system kept of the first time
// would agree with itself. `feed` (optional) is what reads the image's files;
// it closes the image first (the system keeps what somebody has open).
bool readSourceFromDrive(const QString& image, const archive::GameFeed* feed, JobContext& ctx);

} // namespace fw::general
