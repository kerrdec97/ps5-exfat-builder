#pragma once

// What the system keeps of files in memory. A file that was just written is
// read back from there, so comparing it says what was written, not what the
// drive stored: a USB stick that loses data passes until it is plugged in again.

#include <QString>

namespace fw {

// Makes the system forget the file's data, so that the next read comes from
// the drive. What is not on the drive yet is written first. The file does not
// change, and nothing depends on the result: a system or a file system that
// cannot do it (some network folders) goes on using its memory.
// False when the file could not be opened for it.
bool dropFromFileCache(const QString& path);

} // namespace fw
