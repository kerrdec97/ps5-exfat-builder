#pragma once

// What kind of drive a path lives on, for one decision: is working on several
// files at the same time faster there (a solid-state drive) or slower (a hard
// disk, whose head has to travel between them)?

#include <QString>

namespace fw {

enum class DriveKind {
    Unknown,    // a network folder, a drive that does not say (many USB enclosures)
    SolidState, // the drive reports that seeking costs nothing
    HardDisk,
};

// Asks the drive that holds `path`, or the nearest existing folder above it.
// Reads nothing from the drive and needs no administrator rights. A drive that
// does not answer is Unknown, never guessed.
DriveKind driveKind(const QString& path);

// "SSD", "hard disk", "unknown", for the log.
QString driveKindName(DriveKind kind);

// An identity of the physical drive holding `path`, equal for two folders on
// the same drive (also on two partitions of it); empty when it cannot be told.
QString physicalDriveId(const QString& path);

// True for a USB stick, a USB or FireWire enclosure and a memory card: what is
// unplugged and carried to another device. False for a network folder and for
// a drive that does not say.
bool isExternalDrive(const QString& path);

// Makes driveKind() answer `kind` for every path until cleared (tests).
void overrideDriveKindForTests(DriveKind kind);
void clearDriveKindOverride();

} // namespace fw
