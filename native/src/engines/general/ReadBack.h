#pragma once

// verification.readFromDrive: whether a verification reads what the drive has
// stored or what the system still holds of the image in memory.

#include "jobs/Job.h"

#include <QString>

namespace fw::general {

// For build and verify jobs, right before they read `image` back: with the
// setting on "external" (the default) and the image on a USB or other
// external drive, or on "always", the image is dropped from the system's file
// cache first. True when it was.
bool readBackFromDrive(const QString& image, JobContext& ctx);

} // namespace fw::general
