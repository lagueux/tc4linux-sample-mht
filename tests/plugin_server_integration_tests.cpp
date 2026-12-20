#include "pipe_test_client.hpp"

#include <tc4/pluginsdk/manifest.hpp>
#include <tc4/pluginsdk/payloads.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <catch2/catch_test_macros.hpp>

#include <QFile>
#include <QTemporaryDir>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;
using mht::testutil::PipeTestClient;
using namespace tc4::pluginsdk;

fs::path bundleDir() {
    return fs::path(TC4_SAMPLE_MHT_BUNDLE_DIR);
}

fs::path pluginExecutable() {
    return bundleDir() / "Contents" / "Linux" / "Mht";
}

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

TEST_CASE("Mht.tc4lplugin bundle follows universal Linux layout with zero symlinks",
          "[mht][integration][bundle]") {
    const fs::path root = bundleDir();
    REQUIRE(fs::is_directory(root));
    REQUIRE_FALSE(fs::is_symlink(root));

    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        CHECK_FALSE(entry.is_symlink());
        CHECK((entry.is_directory() || entry.is_regular_file()));
    }

    const fs::path manifestPath = root / "Contents" / "Resources" / "manifest.json";
    REQUIRE(fs::is_regular_file(manifestPath));
    const auto parsed = parseManifest(readBytes(manifestPath));
    REQUIRE(parsed.has_value());
    CHECK(parsed->id == "com.tc4linux.sample.mht");
    CHECK(parsed->displayName == "MHTML archives (sample)");
    CHECK(parsed->types == std::vector<PluginType>{PluginType::Packer});
    CHECK(parsed->extensions == std::vector<std::string>{"mht", "mhtml"});
    CHECK(parsed->executable == std::optional<std::string>("Mht"));

    const fs::path exePath = pluginExecutable();
    REQUIRE(fs::is_regular_file(exePath));
    const auto perms = fs::status(exePath).permissions();
    CHECK((perms & fs::perms::owner_exec) != fs::perms::none);
}

TEST_CASE("Spawned Mht plugin round-trips pack, entries, extract, and isolates stdout/stderr",
          "[mht][integration][wire]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();

    const fs::path htmlFile = dir / "index.html";
    const fs::path specialFile = dir / "special.txt";
    writeBytes(htmlFile, "<html><body>Caf\xC3\xA9</body></html>");
    writeBytes(specialFile, "hash & query & percent");

    const fs::path archive = dir / "site.mht";
    const fs::path extracted = dir / "extracted-special.txt";

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());

    const Hello hello = client.sendHello();
    CHECK(hello.id == "com.tc4linux.sample.mht");
    CHECK(hello.displayName == "MHTML archives (sample)");
    CHECK(hello.sdkVersion == kSdkVersion);
    CHECK(hello.packerCapabilities == std::optional<int>(pkcap::create));
    CHECK(hello.packerExtensions == std::optional<std::vector<std::string>>({"mht", "mhtml"}));

    client.sendRequest(
        2,
        method::archivePack,
        Pack{.archive = archive.string(),
             .files = {PackInput{.source = htmlFile.string(),
                                 .pathInArchive = "caf\xC3\xA9.html"},
                       PackInput{.source = specialFile.string(),
                                 .pathInArchive = "dir/a#b?100%.txt"}},
             .savePaths = true});
    const auto packReplies = client.readAllFor(2);
    REQUIRE_FALSE(packReplies.empty());
    CHECK(packReplies.back().isFinal);
    CHECK_FALSE(packReplies.back().error.has_value());
    CHECK(fs::is_regular_file(archive));

    client.sendRequest(3, method::archiveEntries, Path{.path = archive.string()});
    const auto listReplies = client.readAllFor(3);
    REQUIRE(listReplies.size() == 1U);
    REQUIRE(listReplies[0].payload.has_value());
    const auto entries = decodePayload<ArchiveEntries>(*listReplies[0].payload);
    REQUIRE(entries.has_value());
    REQUIRE(entries->entries.size() == 2U);
    CHECK(entries->entries[0].path == "caf\xC3\xA9.html");
    CHECK(entries->entries[1].path == "dir/a#b?100%.txt");

    client.sendRequest(4,
                       method::archiveExtract,
                       Extract{.archive = archive.string(),
                               .entry = "dir/a#b?100%.txt",
                               .destination = extracted.string()});
    const auto extractReplies = client.readAllFor(4);
    REQUIRE_FALSE(extractReplies.empty());
    CHECK(extractReplies.back().isFinal);
    CHECK_FALSE(extractReplies.back().error.has_value());
    CHECK(readBytes(extracted) == "hash & query & percent");

    // Non-MHTML file produces filename-prefixed Failed error.
    const fs::path broken = dir / "broken.mht";
    writeBytes(broken, "not mime at all");
    client.sendRequest(5, method::archiveEntries, Path{.path = broken.string()});
    const auto errReplies = client.readAllFor(5);
    REQUIRE(errReplies.size() == 1U);
    REQUIRE(errReplies[0].error.has_value());
    CHECK(errReplies[0].error->kind == ErrorKind::Failed);
    CHECK(errReplies[0].error->detail.find("broken.mht") != std::string::npos);

    client.closeInput();
    CHECK(client.readTrailingStdout().isEmpty());
    const QByteArray stderrOutput = client.drainStderr();
    CHECK(stderrOutput.contains("file(s) packed"));
    CHECK(client.waitServer() == 0);
}

TEST_CASE("Spawned Mht plugin streams multi-frame archive.entries past 256-entry batch boundary",
          "[mht][integration][streaming]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path source = dir / "item.txt";
    writeBytes(source, "payload");
    const fs::path archive = dir / "many.mht";

    std::vector<PackInput> files;
    files.reserve(300);
    for (int i = 0; i < 300; ++i) {
        files.push_back(PackInput{.source = source.string(),
                                  .pathInArchive = "items/item-" + std::to_string(i) + ".txt"});
    }

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());
    static_cast<void>(client.sendHello(0));

    client.sendRequest(2, method::archivePack, Pack{.archive = archive.string(), .files = files});
    const auto packReplies = client.readAllFor(2);
    REQUIRE(packReplies.size() == 1U); // services == 0 -> zero keep-alives
    CHECK(packReplies[0].isFinal);
    CHECK_FALSE(packReplies[0].error.has_value());

    client.sendRequest(3, method::archiveEntries, Path{.path = archive.string()});
    const auto listReplies = client.readAllFor(3);
    REQUIRE(listReplies.size() >= 2U);
    CHECK_FALSE(listReplies.front().isFinal);
    CHECK(listReplies.back().isFinal);

    std::size_t totalCount = 0;
    for (const auto &frame : listReplies) {
        CHECK_FALSE(frame.error.has_value());
        REQUIRE(frame.payload.has_value());
        const auto batch = decodePayload<ArchiveEntries>(*frame.payload);
        REQUIRE(batch.has_value());
        totalCount += batch->entries.size();
    }
    CHECK(totalCount == 300U);
    CHECK(client.finish() == 0);
}

TEST_CASE("Spawned Mht plugin gates keep-alives and cancels mid-pack cleanly over real pipes",
          "[mht][integration][keepalive][cancel]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);

    const fs::path source = dir / "source.html";
    writeBytes(source, "<h1>cancel me</h1>");

    // Pre-populate destination with sentinel bytes and create a valid follow-up archive.
    const fs::path destination = outDir / "cancelled.mht";
    const QByteArray sentinel = "pre-existing archive must survive cancel";
    writeBytes(destination, sentinel);

    const fs::path healthyArchive = dir / "healthy.mht";

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());
    static_cast<void>(
        client.sendHello(hostsvc::singleReplyKeepAlive | hostsvc::requestCancellation));

    // Pack one healthy archive first (verifying non-final keep-alive emission with services == 3).
    client.sendRequest(
        2,
        method::archivePack,
        Pack{.archive = healthyArchive.string(),
             .files = {PackInput{.source = source.string(), .pathInArchive = "index.html"}}});
    const auto okReplies = client.readAllFor(2);
    REQUIRE(okReplies.size() >= 2U);
    CHECK_FALSE(okReplies.front().isFinal);
    CHECK(okReplies.back().isFinal);
    CHECK_FALSE(okReplies.back().error.has_value());

    // Size input well above Linux's 64 KiB pipe buffer (~3,000 progress frames > 400 KiB) so
    // the request stays deterministically in flight until we observe a non-final progress frame.
    std::vector<PackInput> manyFiles;
    manyFiles.reserve(3'000);
    for (int i = 0; i < 3'000; ++i) {
        manyFiles.push_back(PackInput{
            .source = source.string(),
            .pathInArchive = "pages/page-" + std::to_string(i) + ".html",
        });
    }

    client.sendRequest(
        3, method::archivePack, Pack{.archive = destination.string(), .files = manyFiles});

    // Explicitly assert a non-final WireProgress frame arrived before sending method::cancel.
    const auto first = client.readResponse();
    REQUIRE(first.has_value());
    REQUIRE(first->id == 3);
    REQUIRE_FALSE(first->isFinal);
    REQUIRE_FALSE(first->error.has_value());
    REQUIRE(first->payload.has_value());
    const auto firstProgress = decodePayload<WireProgress>(*first->payload);
    REQUIRE(firstProgress.has_value());
    CHECK(firstProgress->source == std::optional<std::string>("pages/page-0.html"));

    client.sendRequest(4, method::cancel, Cancel{.id = 3});
    const auto rest = client.readAllFor(3);
    REQUIRE_FALSE(rest.empty());
    CHECK(rest.back().isFinal);
    REQUIRE(rest.back().error.has_value());
    CHECK(rest.back().error->kind == ErrorKind::Cancelled);

    // Pre-existing destination untouched and zero orphaned temp files in outDir.
    CHECK(readBytes(destination) == sentinel);
    std::vector<std::string> outEntries;
    for (const auto &entry : fs::directory_iterator(outDir)) {
        outEntries.push_back(entry.path().filename().string());
    }
    CHECK(outEntries == std::vector<std::string>{"cancelled.mht"});

    // Child process stays healthy for subsequent requests and exits 0 cleanly on EOF.
    client.sendRequest(5, method::archiveEntries, Path{.path = healthyArchive.string()});
    const auto followUp = client.readAllFor(5);
    REQUIRE(followUp.size() == 1U);
    CHECK(followUp[0].isFinal);
    CHECK_FALSE(followUp[0].error.has_value());

    CHECK(client.finish() == 0);
}
