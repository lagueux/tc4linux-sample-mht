#include "mht_packer_plugin.hpp"

#include <tc4/pluginsdk/host_services.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <catch2/catch_test_macros.hpp>

#include <QFile>
#include <QTemporaryDir>

#include <filesystem>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using mht::Limits;
using mht::MhtArchive;
using mht::MhtPackerPlugin;
using mht::Part;
using namespace tc4::pluginsdk;

class RecordingHostServices final : public HostServices {
  public:
    explicit RecordingHostServices(std::size_t allowReports = std::numeric_limits<std::size_t>::max())
        : allowReports_(allowReports) {}

    bool report(const Progress &progress) override {
        updates_.push_back(progress);
        if (updates_.size() > allowReports_) {
            stopSource_.request_stop();
            return false;
        }
        return !stopSource_.stop_requested();
    }

    void log(const LogEvent &event) override { logs_.push_back(event); }
    std::optional<std::string> request(const Prompt & /*prompt*/) override { return std::nullopt; }
    std::optional<std::string> secret(const SecretOperation & /*operation*/) override {
        return std::nullopt;
    }

    [[nodiscard]] std::stop_token stopToken() const noexcept override {
        return stopSource_.get_token();
    }

    void cancel() { stopSource_.request_stop(); }
    [[nodiscard]] const std::vector<Progress> &updates() const { return updates_; }
    [[nodiscard]] const std::vector<LogEvent> &logs() const { return logs_; }

  private:
    std::size_t allowReports_;
    std::stop_source stopSource_;
    std::vector<Progress> updates_;
    std::vector<LogEvent> logs_;
};

void writeBytes(const fs::path &path, const QByteArray &bytes) {
    fs::create_directories(path.parent_path());
    QFile file(QString::fromStdString(path.string()));
    REQUIRE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    REQUIRE(file.write(bytes) == bytes.size());
    file.close();
}

QByteArray readBytes(const fs::path &path) {
    QFile file(QString::fromStdString(path.string()));
    REQUIRE(file.open(QIODevice::ReadOnly));
    return file.readAll();
}

} // namespace

TEST_CASE("MhtPackerPlugin advertises non-built-in extensions and pkcap::create",
          "[mht][plugin]") {
    MhtPackerPlugin plugin;
    CHECK(plugin.extensions() == std::vector<std::string>{"mht", "mhtml"});
    CHECK(packerCapabilitiesOf(plugin) == pkcap::create);
}

TEST_CASE("MhtPackerPlugin lists and extracts with progress and honors cancellation",
          "[mht][plugin][extract]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path archive = dir / "page.mht";
    const fs::path destination = dir / "index.html";

    const QByteArray body = "<h1>hello</h1>";
    writeBytes(archive,
               MhtArchive::build({Part{.path = QStringLiteral("index.html"),
                                       .contentType = "text/html",
                                       .body = body},
                                  Part{.path = QStringLiteral("style.css"),
                                       .contentType = "text/css",
                                       .body = "body{}"}}));

    MhtPackerPlugin plugin;
    RecordingHostServices services;
    std::vector<ArchiveEntry> entries;
    plugin.listEntries(
        archive.string(),
        [&](ArchiveEntry entry) {
            entries.push_back(std::move(entry));
            return true;
        },
        services);
    REQUIRE(entries.size() == 2U);
    CHECK(entries[0].path == "index.html");
    CHECK(entries[0].size == std::optional<std::int64_t>(body.size()));
    CHECK(entries[0].method == std::optional<std::string>("text/html"));
    CHECK(entries[0].modifiedUnixSeconds.has_value());

    // Early sink stop returns cleanly without error.
    std::vector<ArchiveEntry> firstOnly;
    plugin.listEntries(
        archive.string(),
        [&](ArchiveEntry entry) {
            firstOnly.push_back(std::move(entry));
            return false;
        },
        services);
    CHECK(firstOnly.size() == 1U);

    // Extract reports [0, 100] progress and writes exact bytes.
    plugin.extract(archive.string(), "index.html", destination.string(), services);
    CHECK(readBytes(destination) == body);
    REQUIRE(services.updates().size() == 2U);
    CHECK(services.updates()[0].percent == std::optional<int>(0));
    CHECK(services.updates()[1].percent == std::optional<int>(100));

    // Missing entry -> NotFound.
    try {
        plugin.extract(archive.string(), "missing.txt", (dir / "x").string(), services);
        FAIL("expected PluginError::NotFound");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::NotFound);
    }

    // Cancel on 100% progress aborts before touching destination.
    const fs::path cancelledDest = dir / "cancelled.html";
    RecordingHostServices cancelOnSecond(1);
    try {
        plugin.extract(archive.string(), "index.html", cancelledDest.string(), cancelOnSecond);
        FAIL("expected PluginError::Cancelled");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::Cancelled);
    }
    CHECK_FALSE(fs::exists(cancelledDest));

    // Symlink destination is refused without modifying symlink target.
    const fs::path target = dir / "sentinel.txt";
    const fs::path link = dir / "link.html";
    writeBytes(target, "untouched");
    fs::create_symlink(target, link);
    try {
        plugin.extract(archive.string(), "index.html", link.string(), services);
        FAIL("expected PluginError::Failed on symlink destination");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::Failed);
    }
    CHECK(readBytes(target) == "untouched");
}

TEST_CASE("MhtPackerPlugin packs UTF-8 and special-character filenames with full round-trip",
          "[mht][plugin][pack]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();

    const std::vector<std::pair<std::string, QByteArray>> inputs{
        {"caf\xC3\xA9.html", "<h1>Caf\xC3\xA9</h1>"},
        {"a#b.txt", "hash content"},
        {"what?.txt", "question content"},
        {"100%.txt", "percent content"},
    };
    std::vector<PackInput> packFiles;
    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const fs::path src = dir / ("src-" + std::to_string(i));
        writeBytes(src, inputs[i].second);
        packFiles.push_back(PackInput{.source = src.string(), .pathInArchive = inputs[i].first});
    }

    const fs::path archive = dir / "special.mht";
    MhtPackerPlugin plugin;
    RecordingHostServices services;
    plugin.pack(archive.string(), packFiles, PackerOptions{.savePaths = true}, services);

    std::vector<ArchiveEntry> listed;
    plugin.listEntries(
        archive.string(),
        [&](ArchiveEntry entry) {
            listed.push_back(std::move(entry));
            return true;
        },
        services);
    REQUIRE(listed.size() == inputs.size());

    for (std::size_t i = 0; i < inputs.size(); ++i) {
        const fs::path out = dir / ("out-" + std::to_string(i));
        plugin.extract(archive.string(), inputs[i].first, out.string(), services);
        CHECK(readBytes(out) == inputs[i].second);
    }
}

TEST_CASE("MhtPackerPlugin handles savePaths=false collision disambiguation and savePaths=true",
          "[mht][plugin][pack]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();

    const fs::path a = dir / "a.txt";
    const fs::path b = dir / "b.txt";
    const fs::path c = dir / "c.txt";
    writeBytes(a, "from-a");
    writeBytes(b, "from-b");
    writeBytes(c, "real-dup-2");

    const std::vector<PackInput> files{
        PackInput{.source = c.string(), .pathInArchive = "dup-2.txt"},
        PackInput{.source = a.string(), .pathInArchive = "dir-a/dup.txt"},
        PackInput{.source = b.string(), .pathInArchive = "dir-b/dup.txt"},
    };

    MhtPackerPlugin plugin;
    RecordingHostServices services;

    // savePaths = false: flatten to basenames and disambiguate without colliding with real dup-2.txt.
    const fs::path flatArchive = dir / "flat.mht";
    plugin.pack(flatArchive.string(), files, PackerOptions{.savePaths = false}, services);
    std::vector<std::string> flatPaths;
    plugin.listEntries(
        flatArchive.string(),
        [&](ArchiveEntry entry) {
            flatPaths.push_back(entry.path);
            return true;
        },
        services);
    REQUIRE(flatPaths.size() == 3U);
    CHECK(flatPaths == std::vector<std::string>{"dup-2.txt", "dup-3.txt", "dup.txt"});

    // savePaths = true: keep relative folder structure.
    const fs::path nestedArchive = dir / "nested.mht";
    plugin.pack(nestedArchive.string(), files, PackerOptions{.savePaths = true}, services);
    std::vector<std::string> nestedPaths;
    plugin.listEntries(
        nestedArchive.string(),
        [&](ArchiveEntry entry) {
            nestedPaths.push_back(entry.path);
            return true;
        },
        services);
    CHECK(nestedPaths == std::vector<std::string>{"dir-a/dup.txt", "dir-b/dup.txt", "dup-2.txt"});
}

TEST_CASE("MhtPackerPlugin pack budget matches maxArchiveBytes so exact-cap archives re-open cleanly",
          "[mht][plugin][limits]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();

    constexpr std::size_t kCap = 4096U;
    const QString path = QStringLiteral("payload.bin");
    const QByteArray ct = MhtArchive::contentTypeForFileName(path);
    const QByteArray loc = MhtArchive::encodeLocation(path);
    const std::size_t overhead =
        MhtArchive::documentFramingOverhead(MhtArchive::kGeneratedBoundaryBytes,
                                            static_cast<std::size_t>(loc.size()), true) +
        MhtArchive::encodedPartOverhead(MhtArchive::kGeneratedBoundaryBytes, ct, loc);
    REQUIRE(overhead < kCap);
    const std::size_t exactMaxRaw = MhtArchive::maxRawBytesForEncodedBudget(kCap - overhead);
    REQUIRE(exactMaxRaw > 0U);

    MhtPackerPlugin plugin(Limits{.maxArchiveBytes = kCap});
    RecordingHostServices services;

    // Packing right at the exact cap succeeds and re-opens via listEntries + extract.
    const fs::path exactSrc = dir / "exact.bin";
    const QByteArray exactPayload(static_cast<qsizetype>(exactMaxRaw), 'A');
    writeBytes(exactSrc, exactPayload);
    const fs::path exactArchive = dir / "exact.mht";

    plugin.pack(exactArchive.string(),
                {PackInput{.source = exactSrc.string(), .pathInArchive = "payload.bin"}},
                PackerOptions{},
                services);
    REQUIRE(fs::file_size(exactArchive) <= kCap);

    std::vector<ArchiveEntry> entries;
    plugin.listEntries(
        exactArchive.string(),
        [&](ArchiveEntry entry) {
            entries.push_back(std::move(entry));
            return true;
        },
        services);
    REQUIRE(entries.size() == 1U);
    CHECK(entries[0].size == std::optional<std::int64_t>(exactMaxRaw));

    const fs::path extracted = dir / "extracted.bin";
    plugin.extract(exactArchive.string(), "payload.bin", extracted.string(), services);
    CHECK(readBytes(extracted) == exactPayload);

    // Packing 1 byte past the cap fails cleanly without leaving a corrupt archive.
    const fs::path overSrc = dir / "over.bin";
    writeBytes(overSrc, QByteArray(static_cast<qsizetype>(exactMaxRaw + 1U), 'B'));
    const fs::path overArchive = dir / "over.mht";
    try {
        plugin.pack(overArchive.string(),
                    {PackInput{.source = overSrc.string(), .pathInArchive = "payload.bin"}},
                    PackerOptions{},
                    services);
        FAIL("expected PluginError::Failed when exceeding maxArchiveBytes");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::Failed);
    }
    CHECK_FALSE(fs::exists(overArchive));
}

TEST_CASE("MhtPackerPlugin cancel mid-pack preserves existing destination and cleans up temp files",
          "[mht][plugin][cancel]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path srcDir = dir / "src";
    const fs::path outDir = dir / "out";
    fs::create_directories(srcDir);
    fs::create_directories(outDir);

    const fs::path f1 = srcDir / "one.html";
    const fs::path f2 = srcDir / "two.txt";
    writeBytes(f1, "<h1>one</h1>");
    writeBytes(f2, "two");

    const fs::path destination = outDir / "existing.mht";
    const QByteArray sentinel = "existing archive bytes";
    writeBytes(destination, sentinel);

    MhtPackerPlugin plugin;
    // Allow file progress reports (2) and cancel on the 100% pre-write report (3rd).
    RecordingHostServices cancelBeforeCommit(2);
    try {
        plugin.pack(destination.string(),
                    {PackInput{.source = f1.string(), .pathInArchive = "one.html"},
                     PackInput{.source = f2.string(), .pathInArchive = "two.txt"}},
                    PackerOptions{},
                    cancelBeforeCommit);
        FAIL("expected PluginError::Cancelled");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::Cancelled);
    }

    // Pre-existing destination bytes are completely untouched.
    CHECK(readBytes(destination) == sentinel);

    // Zero orphaned temporary files remain in outDir.
    std::vector<std::string> remainingFiles;
    for (const auto &entry : fs::directory_iterator(outDir)) {
        remainingFiles.push_back(entry.path().filename().string());
    }
    CHECK(remainingFiles == std::vector<std::string>{"existing.mht"});
}

TEST_CASE("MhtPackerPlugin rejects invalid pack inputs and symlink archive destinations",
          "[mht][plugin][errors]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path src = dir / "ok.txt";
    writeBytes(src, "ok");

    MhtPackerPlugin plugin;
    RecordingHostServices services;

    // Missing source -> NotFound.
    try {
        plugin.pack((dir / "out.mht").string(),
                    {PackInput{.source = (dir / "missing.txt").string(),
                               .pathInArchive = "missing.txt"}},
                    PackerOptions{},
                    services);
        FAIL("expected NotFound");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::NotFound);
    }

    // CR/LF header injection in pathInArchive -> Failed.
    try {
        plugin.pack((dir / "out.mht").string(),
                    {PackInput{.source = src.string(),
                               .pathInArchive = "bad.txt\r\nX-Injected: yes"}},
                    PackerOptions{},
                    services);
        FAIL("expected Failed on CRLF pathInArchive");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::Failed);
    }

    // Symlink archive destination -> Failed without modifying target.
    const fs::path target = dir / "target.mht";
    const fs::path link = dir / "link.mht";
    writeBytes(target, "keep");
    fs::create_symlink(target, link);
    try {
        plugin.pack(link.string(),
                    {PackInput{.source = src.string(), .pathInArchive = "ok.txt"}},
                    PackerOptions{},
                    services);
        FAIL("expected Failed on symlink archive destination");
    } catch (const PluginError &err) {
        CHECK(err.kind() == ErrorKind::Failed);
    }
    CHECK(readBytes(target) == "keep");
}
