#pragma once

// Queue jobs of the PFS engine.
//
//   image.pfs.build   {source, output, format?, replaceExisting?, timestamp?, title?, findGameRoot?, innerName?}
//                     phases Scanning → Compressing and writing → Verifying
//   image.pfs.verify  {image, source?, depth?, findGameRoot?, innerName?}
//   image.pfs.extract {image, output, deep?, overwrite?}
//
// `format` is "ffpfsc" (compressed container) or "ffpfs" (folder image);
// without it the output extension decides (.ffpfs → folder image).
// `timestamp` pins the inode time (seconds) for reproducible builds.
// `findGameRoot` (default true): a folder without eboot.bin / sce_sys/param.json
// is searched for the game folder inside it, as Lazy_MkPFS pack_folder does.
// `fromImage`: `source` is an image whose files go into this one (archive::
// listImageGame), for the conversion job; not with per-file compression.
// `innerName` (a file source only): the name the file gets inside the image
// (plain ASCII, as PFS names must be); defaults to the source's own file name,
// so an image called "Ghost of Yōtei.exfat" can be packed as "PPSA01234.exfat".

#include "jobs/Job.h"
#include "jobs/Module.h"

#include "engines/pfs/PfsBuilder.h"

namespace fw::pfs {

void registerJobs(ModuleContext& ctx);

// An archived dump as the source (GitHub #37): "" when the build streams it
// (an uncompressed .ffpfs, files stored raw, from any archive; an .ffpfsc
// from a ZIP), else why it is unpacked to the job's temporary folder first
// (unpackFirstLogLine). `zip`: archive::isZipFormatArchive().
QString archiveStreamProblem(OutputFormat format, const BuildOptions& options, bool zip);

class PfsBuildJob final : public Job {
public:
    explicit PfsBuildJob(QJsonObject params);
    QString kind() const override;
    QString title() const override;
    QString subtitle() const override;
    QStringList phases() const override;
    QList<double> phaseWeights() const override { return {0.05, 0.6, 0.35}; }
    // Verifying takes no share when checking PFS images is off.
    QList<double> phaseWeights(const SettingsValues& settings) const override;
    QJsonObject parameters() const override { return m_params; }
    Status validate(const SettingsValues& settings) const override;
    Result<JobOutcome> run(JobContext& ctx) override;

    OutputFormat format() const;
    QString innerName() const; // file sources: the name inside the image

private:
    QJsonObject m_params;
    QString m_source;
    QString m_output;
};

class PfsVerifyJob final : public Job {
public:
    explicit PfsVerifyJob(QJsonObject params);
    QString kind() const override;
    QString title() const override;
    QStringList phases() const override;
    QJsonObject parameters() const override { return m_params; }
    Status validate(const SettingsValues& settings) const override;
    Result<JobOutcome> run(JobContext& ctx) override;

private:
    QJsonObject m_params;
    QString m_image;
    QString m_source;
};

class PfsExtractJob final : public Job {
public:
    explicit PfsExtractJob(QJsonObject params);
    QString kind() const override;
    QString title() const override;
    QStringList phases() const override;
    QJsonObject parameters() const override { return m_params; }
    Status validate(const SettingsValues& settings) const override;
    Result<JobOutcome> run(JobContext& ctx) override;

private:
    QJsonObject m_params;
    QString m_image;
    QString m_output;
};

} // namespace fw::pfs
