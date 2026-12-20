#include "mht_packer_plugin.hpp"

#include <tc4/pluginsdk/wire.hpp>

#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QSaveFile>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <set>
#include <utility>

#include <sys/stat.h>

namespace mht {
namespace {

using tc4::pluginsdk::ArchiveEntry;
using tc4::pluginsdk::ArchiveEntrySink;
using tc4::pluginsdk::ErrorKind;
using tc4::pluginsdk::HostServices;
using tc4::pluginsdk::LogEvent;
using tc4::pluginsdk::PackerOptions;
using tc4::pluginsdk::PackInput;
using tc4::pluginsdk::PluginError;
using tc4::pluginsdk::Progress;

constexpr qsizetype kIoChunkBytes = 256 << 10; // 256 KiB

void validateFilePath(const std::string &path, const char *label) {
    if (path.empty() || path.find('\0') != std::string::npos) {
        throw PluginError(ErrorKind::Failed, std::string("invalid ") + label + " path");
    }
}

[[noreturn]] void rethrowArchiveError(const MhtError &error, const std::string &archiveName) {
    if (error.code() == ArchiveError::Cancelled) {
        throw PluginError(ErrorKind::Cancelled, {});
    }
    if (archiveName.empty()) {
        throw PluginError(ErrorKind::Failed, error.what());
    }
    throw PluginError(ErrorKind::Failed, archiveName + " " + error.what());
}

void rejectUnsafeDestination(const std::string &path) {
    validateFilePath(path, "destination");
    struct stat st {};
    if (::lstat(path.c_str(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            throw PluginError(ErrorKind::Failed, "destination must not be a symbolic link");
        }
        if (S_ISDIR(st.st_mode)) {
            throw PluginError(ErrorKind::Failed, "destination is a directory");
        }
    } else if (errno != ENOENT) {
        const ErrorKind kind =
            (errno == EACCES || errno == EPERM) ? ErrorKind::PermissionDenied : ErrorKind::Failed;
        throw PluginError(kind, std::strerror(errno));
    }
}

QByteArray readRegularFileBounded(const std::string &path,
                                  std::size_t maxBytes,
                                  const HostServices &services) {
    validateFilePath(path, "source");
    services.throwIfCancelled();

    QFile file(QString::fromStdString(path));
    if (!file.open(QIODevice::ReadOnly)) {
        if (!QFileInfo::exists(QString::fromStdString(path))) {
            throw PluginError(ErrorKind::NotFound, path);
        }
        const ErrorKind kind = (file.error() == QFileDevice::PermissionsError)
                                   ? ErrorKind::PermissionDenied
                                   : ErrorKind::Failed;
        throw PluginError(kind, file.errorString().toStdString());
    }

    struct stat st {};
    if (::fstat(file.handle(), &st) != 0) {
        throw PluginError(ErrorKind::Failed, std::strerror(errno));
    }
    if (!S_ISREG(st.st_mode)) {
        throw PluginError(ErrorKind::Failed, "source must be a regular file");
    }
    if (st.st_size < 0 || std::cmp_greater(st.st_size, maxBytes)) {
        throw PluginError(ErrorKind::Failed, "file exceeds maximum supported archive size");
    }

    QByteArray data;
    data.reserve(static_cast<qsizetype>(st.st_size));
    QByteArray chunk;
    chunk.resize(kIoChunkBytes);

    while (true) {
        services.throwIfCancelled();
        const qint64 got = file.read(chunk.data(), chunk.size());
        if (got < 0) {
            throw PluginError(ErrorKind::Failed, file.errorString().toStdString());
        }
        if (got == 0) {
            break;
        }
        const auto currentSize = static_cast<std::size_t>(data.size());
        const auto gotSize = static_cast<std::size_t>(got);
        if (gotSize > maxBytes || currentSize > maxBytes - gotSize) {
            throw PluginError(ErrorKind::Failed, "file exceeds maximum supported archive size");
        }
        data.append(chunk.constData(), static_cast<qsizetype>(got));
    }

    if (file.error() != QFileDevice::NoError) {
        throw PluginError(ErrorKind::Failed, file.errorString().toStdString());
    }
    return data;
}

void writeFileAtomic(const std::string &path,
                     const QByteArray &bytes,
                     const HostServices &services) {
    rejectUnsafeDestination(path);
    services.throwIfCancelled();

    QSaveFile file(QString::fromStdString(path));
    file.setDirectWriteFallback(false);
    if (!file.open(QIODevice::WriteOnly)) {
        const ErrorKind kind = (file.error() == QFileDevice::PermissionsError)
                                   ? ErrorKind::PermissionDenied
                                   : ErrorKind::Failed;
        throw PluginError(kind, file.errorString().toStdString());
    }

    qsizetype written = 0;
    while (written < bytes.size()) {
        if (services.isCancelled()) {
            file.cancelWriting();
            throw PluginError(ErrorKind::Cancelled, {});
        }
        const qsizetype chunkLen = std::min(kIoChunkBytes, bytes.size() - written);
        const qint64 put = file.write(bytes.constData() + written, chunkLen);
        if (put != chunkLen) {
            file.cancelWriting();
            throw PluginError(ErrorKind::Failed, file.errorString().toStdString());
        }
        written += chunkLen;
    }

    if (services.isCancelled()) {
        file.cancelWriting();
        throw PluginError(ErrorKind::Cancelled, {});
    }
    if (!file.commit()) {
        throw PluginError(ErrorKind::Failed, file.errorString().toStdString());
    }
}

std::vector<Part> parseArchiveFile(const std::string &archivePath,
                                   const Limits &limits,
                                   const HostServices &services) {
    const QByteArray bytes = readRegularFileBounded(archivePath, limits.maxArchiveBytes, services);
    try {
        return MhtArchive::parse(bytes, limits, services.stopToken());
    } catch (const MhtError &error) {
        const std::string name =
            QFileInfo(QString::fromStdString(archivePath)).fileName().toStdString();
        rethrowArchiveError(error, name);
    }
}

} // namespace

MhtPackerPlugin::MhtPackerPlugin(Limits limits) : limits_(limits) {}

std::vector<std::string> MhtPackerPlugin::extensions() const {
    return {"mht", "mhtml"};
}

void MhtPackerPlugin::listEntries(const std::string &archivePath,
                                  const ArchiveEntrySink &sink,
                                  HostServices &services) {
    services.throwIfCancelled();
    const std::vector<Part> parts = parseArchiveFile(archivePath, limits_, services);

    const QDateTime modified = QFileInfo(QString::fromStdString(archivePath)).lastModified();
    std::optional<double> modifiedUnixSeconds = std::nullopt;
    if (modified.isValid()) {
        constexpr double kMillisecondsPerSecond = 1000.0;
        modifiedUnixSeconds =
            static_cast<double>(modified.toMSecsSinceEpoch()) / kMillisecondsPerSecond;
    }

    for (const Part &part : parts) {
        services.throwIfCancelled();
        ArchiveEntry entry{
            .path = part.path.toStdString(),
            .isDirectory = false,
            .size = static_cast<std::int64_t>(part.body.size()),
            .packedSize = std::nullopt,
            .modifiedUnixSeconds = modifiedUnixSeconds,
            .isEncrypted = false,
            .method = part.contentType.toStdString(),
        };
        if (!sink(std::move(entry))) {
            services.throwIfCancelled();
            return;
        }
    }
}

void MhtPackerPlugin::extract(const std::string &archivePath,
                              const std::string &entryPath,
                              const std::string &destinationPath,
                              HostServices &services) {
    services.throwIfCancelled();
    validateFilePath(entryPath, "entry");
    rejectUnsafeDestination(destinationPath);

    if (!services.report(Progress{.source = entryPath,
                                  .destination = destinationPath,
                                  .bytesTransferred = std::nullopt,
                                  .totalBytes = std::nullopt,
                                  .percent = 0})) {
        throw PluginError(ErrorKind::Cancelled, {});
    }

    const std::vector<Part> parts = parseArchiveFile(archivePath, limits_, services);
    const auto found = std::ranges::find_if(parts, [&](const Part &candidate) {
        return candidate.path.toStdString() == entryPath;
    });
    if (found == parts.end()) {
        throw PluginError(ErrorKind::NotFound, entryPath);
    }

    const auto totalBytes = static_cast<std::int64_t>(found->body.size());
    if (!services.report(Progress{.source = entryPath,
                                  .destination = destinationPath,
                                  .bytesTransferred = totalBytes,
                                  .totalBytes = totalBytes,
                                  .percent = 100})) {
        throw PluginError(ErrorKind::Cancelled, {});
    }

    writeFileAtomic(destinationPath, found->body, services);
}

void MhtPackerPlugin::pack(const std::string &archivePath,
                           const std::vector<PackInput> &files,
                           const PackerOptions &options,
                           HostServices &services) {
    // MHTML is an uncompressed base64 MIME container; options.compressionLevel is ignored.
    services.throwIfCancelled();
    rejectUnsafeDestination(archivePath);

    if (files.size() > limits_.maxPartCount) {
        throw PluginError(ErrorKind::Failed, "archive exceeds maximum part count");
    }

    const std::string archiveName =
        QFileInfo(QString::fromStdString(archivePath)).fileName().toStdString();
    const std::size_t totalFiles = std::max<std::size_t>(files.size(), 1U);

    std::vector<Part> parts;
    parts.reserve(files.size());
    std::set<QString> usedLower;

    // Track exact projected archive size derived from limits_.maxArchiveBytes so every
    // packed archive is guaranteed to re-open cleanly under listEntries / extract.
    std::size_t runningPartsBytes = 0U;
    bool hasRoot = false;
    bool rootIsHtml = false;
    QString rootPath;
    std::size_t rootEncodedLocBytes = 0U;

    for (std::size_t index = 0; index < files.size(); ++index) {
        services.throwIfCancelled();
        const PackInput &file = files[index];
        const int percent = static_cast<int>((index * 100U) / totalFiles);
        if (!services.report(Progress{.source = file.pathInArchive,
                                      .destination = archiveName,
                                      .bytesTransferred = std::nullopt,
                                      .totalBytes = std::nullopt,
                                      .percent = percent})) {
            throw PluginError(ErrorKind::Cancelled, {});
        }

        QString partPath;
        try {
            partPath = MhtArchive::sanitizePackPath(QString::fromStdString(file.pathInArchive),
                                                    options.savePaths);
        } catch (const MhtError &error) {
            rethrowArchiveError(error, {});
        }
        partPath = MhtArchive::uniquePath(partPath, usedLower);

        const QByteArray contentType = MhtArchive::contentTypeForFileName(partPath);
        const QByteArray encodedLoc = MhtArchive::encodeLocation(partPath);
        const std::size_t partHeaderBytes = MhtArchive::encodedPartOverhead(
            MhtArchive::kGeneratedBoundaryBytes, contentType, encodedLoc);

        const bool candidateIsHtml = (contentType == "text/html");
        bool becomesRoot = !hasRoot;
        if (hasRoot) {
            if (candidateIsHtml != rootIsHtml) {
                becomesRoot = candidateIsHtml;
            } else {
                becomesRoot = (partPath < rootPath);
            }
        }
        const std::size_t nextRootLocBytes =
            becomesRoot ? static_cast<std::size_t>(encodedLoc.size()) : rootEncodedLocBytes;
        const std::size_t framingBytes = MhtArchive::documentFramingOverhead(
            MhtArchive::kGeneratedBoundaryBytes, nextRootLocBytes, /*hasParts=*/true);

        if (framingBytes > limits_.maxArchiveBytes ||
            runningPartsBytes > limits_.maxArchiveBytes - framingBytes ||
            partHeaderBytes > limits_.maxArchiveBytes - framingBytes - runningPartsBytes) {
            throw PluginError(ErrorKind::Failed, "packed archive exceeds maximum supported size");
        }
        const std::size_t remainingEncodedForBody =
            limits_.maxArchiveBytes - framingBytes - runningPartsBytes - partHeaderBytes;
        if (remainingEncodedForBody < 2U) {
            throw PluginError(ErrorKind::Failed, "packed archive exceeds maximum supported size");
        }
        const std::size_t maxRawForFile =
            MhtArchive::maxRawBytesForEncodedBudget(remainingEncodedForBody);

        QByteArray body = readRegularFileBounded(file.source, maxRawForFile, services);
        const std::size_t encodedBody =
            MhtArchive::encodedBodySize(static_cast<std::size_t>(body.size()));
        if (encodedBody > remainingEncodedForBody) {
            throw PluginError(ErrorKind::Failed, "packed archive exceeds maximum supported size");
        }

        runningPartsBytes += partHeaderBytes + encodedBody;
        if (becomesRoot) {
            hasRoot = true;
            rootIsHtml = candidateIsHtml;
            rootPath = partPath;
            rootEncodedLocBytes = static_cast<std::size_t>(encodedLoc.size());
        }

        parts.push_back(Part{
            .path = std::move(partPath),
            .contentType = contentType,
            .body = std::move(body),
        });
    }

    QByteArray document;
    try {
        document = MhtArchive::build(std::move(parts), limits_, services.stopToken());
    } catch (const MhtError &error) {
        rethrowArchiveError(error, {});
    }

    if (!services.report(Progress{.source = archiveName,
                                  .destination = archiveName,
                                  .bytesTransferred = std::nullopt,
                                  .totalBytes = std::nullopt,
                                  .percent = 100})) {
        throw PluginError(ErrorKind::Cancelled, {});
    }

    writeFileAtomic(archivePath, document, services);
    services.log(LogEvent{.kind = LogEvent::Kind::OperationComplete,
                          .message = std::to_string(files.size()) + " file(s) packed"});
}

} // namespace mht
