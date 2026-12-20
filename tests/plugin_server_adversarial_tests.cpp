// Phase 2 adversarial verification of the spawned Mht plugin over real SDK 2 pipes.
//
// Covers handshake capability honesty, NotSupported for every non-packer method, negotiated
// keep-alives on long archive.extract / archive.pack, mid-flight cancellation latency against the
// tc4linux 500 ms drain grace with a single final Cancelled frame, and malformed inputs.

#include "mht_archive.hpp"
#include "pipe_test_client.hpp"

#include <tc4/pluginsdk/payloads.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <catch2/catch_test_macros.hpp>

#include <QFile>
#include <QTemporaryDir>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using mht::MhtArchive;
using mht::Part;
using mht::testutil::PipeTestClient;
using namespace tc4::pluginsdk;
using Clock = std::chrono::steady_clock;

constexpr auto kCancelDrainGrace = std::chrono::milliseconds{500};
constexpr int kAllServices = hostsvc::singleReplyKeepAlive | hostsvc::requestCancellation;

fs::path pluginExecutable() {
    return fs::path(TC4_SAMPLE_MHT_BUNDLE_DIR) / "Contents" / "Linux" / "Mht";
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

std::vector<std::string> listDir(const fs::path &dir) {
    std::vector<std::string> names;
    for (const auto &entry : fs::directory_iterator(dir)) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

QByteArray bigArchive(qsizetype rawBytes) {
    return MhtArchive::build({Part{.path = QStringLiteral("index.html"),
                                   .contentType = "text/html",
                                   .body = "<p>root</p>"},
                              Part{.path = QStringLiteral("big.bin"),
                                   .contentType = "application/octet-stream",
                                   .body = QByteArray(rawBytes, 'Y')}});
}

// Reads frames until silence; returns every frame observed.
std::vector<Response> drainFrames(PipeTestClient &client, std::chrono::milliseconds quiet) {
    std::vector<Response> frames;
    while (const auto frame = client.readResponse(quiet)) {
        frames.push_back(*frame);
    }
    return frames;
}

struct CancelOutcome {
    std::vector<Response> frames; // every frame for the cancelled id (first progress included)
    std::chrono::milliseconds latency{0};
    std::vector<Response> stray; // frames for the cancelled id after its final frame
};

CancelOutcome cancelAfterFirstProgress(PipeTestClient &client, int requestId, int cancelId) {
    CancelOutcome outcome;
    const auto first = client.readResponse();
    REQUIRE(first.has_value());
    REQUIRE(first->id == requestId);
    REQUIRE_FALSE(first->isFinal);
    REQUIRE_FALSE(first->error.has_value());
    outcome.frames.push_back(*first);

    const auto cancelSent = Clock::now();
    client.sendRequest(cancelId, method::cancel, Cancel{.id = requestId});
    for (;;) {
        const auto frame = client.readResponse(std::chrono::seconds{10});
        REQUIRE(frame.has_value());
        if (frame->id != requestId) {
            continue;
        }
        outcome.frames.push_back(*frame);
        if (frame->isFinal || frame->error) {
            outcome.latency = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - cancelSent);
            break;
        }
    }
    for (const Response &late : drainFrames(client, std::chrono::milliseconds{300})) {
        if (late.id == requestId) {
            outcome.stray.push_back(late);
        }
    }
    return outcome;
}

void checkSingleFinalCancelled(const CancelOutcome &outcome) {
    const auto finals = std::ranges::count_if(
        outcome.frames, [](const Response &r) { return r.isFinal || r.error.has_value(); });
    CHECK(finals == 1);
    REQUIRE_FALSE(outcome.frames.empty());
    CHECK(outcome.frames.back().isFinal);
    REQUIRE(outcome.frames.back().error.has_value());
    CHECK(outcome.frames.back().error->kind == ErrorKind::Cancelled);
    CHECK(outcome.stray.empty());
    CHECK(outcome.latency < kCancelDrainGrace);
}

} // namespace

TEST_CASE("Adversarial wire: hello is honest and every non-packer method is NotSupported",
          "[adversarial][wire][hello]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path archive = dir / "ok.mht";
    writeBytes(archive, MhtArchive::build({Part{.path = QStringLiteral("index.html"),
                                                .contentType = "text/html",
                                                .body = "<p>ok</p>"}}));

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());
    const Hello hello = client.sendHello(kAllServices);
    CHECK(hello.sdkVersion == 2);
    CHECK(hello.sdkVersion == kSdkVersion);
    CHECK(hello.packerCapabilities == std::optional<int>(pkcap::create));
    CHECK(hello.packerExtensions == std::optional<std::vector<std::string>>({"mht", "mhtml"}));
    CHECK_FALSE(hello.fileSystemCapabilities.has_value());

    // Built-in archive extensions are never claimed.
    for (const char *builtin : {"zip", "tar", "tgz", "txz", "tbz2", "rar", "7z"}) {
        INFO(builtin);
        CHECK(std::ranges::find(*hello.packerExtensions, std::string(builtin)) ==
              hello.packerExtensions->end());
    }

    const QByteArray pathPayload = encodePayload(Path{.path = dir.string()});
    const std::vector<std::string> unsupported{
        method::list,         method::stat,          method::openRead,   method::readChunk,
        method::closeRead,    method::openWrite,     method::writeChunk, method::commitWrite,
        method::abortWrite,   method::makeDirectory, method::remove,     method::rename,
        method::probe,        method::execute,       method::viewerPriority,
        method::viewerRender, method::contentFields, method::contentValue,
        "archive.delete",     "archive.test",        "bogus.method"};
    int id = 10;
    for (const std::string &name : unsupported) {
        INFO(name);
        client.sendRequest(id, name, pathPayload);
        const auto replies = client.readAllFor(id);
        REQUIRE(replies.size() == 1U);
        CHECK(replies[0].isFinal);
        REQUIRE(replies[0].error.has_value());
        CHECK(replies[0].error->kind == ErrorKind::NotSupported);
        ++id;
    }

    // Still healthy after a barrage of unsupported calls.
    client.sendRequest(id, method::archiveEntries, Path{.path = archive.string()});
    const auto ok = client.readAllFor(id);
    REQUIRE(ok.size() == 1U);
    CHECK_FALSE(ok[0].error.has_value());
    client.closeInput();
    CHECK(client.readTrailingStdout().isEmpty());
    CHECK(client.waitServer() == 0);
}

TEST_CASE("Adversarial wire: keep-alives on long extract/pack follow negotiated services",
          "[adversarial][wire][keepalive]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path archive = dir / "big.mht";
    writeBytes(archive, bigArchive(8 << 20));
    const fs::path source = dir / "src.bin";
    writeBytes(source, QByteArray(8 << 20, 'K'));

    for (const int services : {0, kAllServices}) {
        INFO("services=" << services);
        const fs::path out = dir / ("out-" + std::to_string(services));
        fs::create_directories(out);

        PipeTestClient client;
        client.launchProcess(pluginExecutable().string());
        static_cast<void>(client.sendHello(services));

        client.sendRequest(2,
                           method::archiveExtract,
                           Extract{.archive = archive.string(),
                                   .entry = "big.bin",
                                   .destination = (out / "big.bin").string()});
        const auto extractReplies = client.readAllFor(2, std::chrono::seconds{60});
        REQUIRE_FALSE(extractReplies.empty());
        CHECK(extractReplies.back().isFinal);
        CHECK_FALSE(extractReplies.back().error.has_value());
        CHECK(fs::file_size(out / "big.bin") == std::uintmax_t{8} << 20U);

        client.sendRequest(3,
                           method::archivePack,
                           Pack{.archive = (out / "packed.mht").string(),
                                .files = {PackInput{.source = source.string(),
                                                    .pathInArchive = "src.bin"}}});
        const auto packReplies = client.readAllFor(3, std::chrono::seconds{60});
        REQUIRE_FALSE(packReplies.empty());
        CHECK(packReplies.back().isFinal);
        CHECK_FALSE(packReplies.back().error.has_value());

        if (services == 0) {
            // No keep-alive service negotiated: exactly one final frame, zero progress frames.
            CHECK(extractReplies.size() == 1U);
            CHECK(packReplies.size() == 1U);
        } else {
            for (const auto *replies : {&extractReplies, &packReplies}) {
                REQUIRE(replies->size() >= 2U);
                for (std::size_t i = 0; i + 1 < replies->size(); ++i) {
                    const Response &frame = (*replies)[i];
                    CHECK_FALSE(frame.isFinal);
                    CHECK_FALSE(frame.error.has_value());
                    if (frame.payload && !frame.payload->isEmpty()) {
                        CHECK(decodePayload<WireProgress>(*frame.payload).has_value());
                    }
                }
            }
        }
        CHECK(listDir(out) == std::vector<std::string>{"big.bin", "packed.mht"});
        CHECK(client.finish() == 0);
    }
}

TEST_CASE("Adversarial wire: mid-extract cancel yields one final Cancelled within 500 ms",
          "[adversarial][wire][cancel]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path archive = dir / "huge.mht";
    writeBytes(archive, bigArchive(48 << 20));
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());
    static_cast<void>(client.sendHello(kAllServices));

    client.sendRequest(3,
                       method::archiveExtract,
                       Extract{.archive = archive.string(),
                               .entry = "big.bin",
                               .destination = (outDir / "big.bin").string()});
    const CancelOutcome outcome = cancelAfterFirstProgress(client, 3, 4);
    checkSingleFinalCancelled(outcome);
    CHECK(listDir(outDir).empty());

    // Plugin stays healthy afterwards.
    client.sendRequest(5,
                       method::archiveExtract,
                       Extract{.archive = archive.string(),
                               .entry = "index.html",
                               .destination = (outDir / "index.html").string()});
    const auto followUp = client.readAllFor(5, std::chrono::seconds{60});
    REQUIRE_FALSE(followUp.empty());
    CHECK_FALSE(followUp.back().error.has_value());
    CHECK(readBytes(outDir / "index.html") == "<p>root</p>");
    CHECK(client.finish() == 0);
}

TEST_CASE("Adversarial wire: mid-pack cancel of a large file yields one final Cancelled",
          "[adversarial][wire][cancel]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path source = dir / "big.bin";
    writeBytes(source, QByteArray(48 << 20, 'P'));
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());
    static_cast<void>(client.sendHello(kAllServices));

    client.sendRequest(
        3,
        method::archivePack,
        Pack{.archive = (outDir / "big.mht").string(),
             .files = {PackInput{.source = source.string(), .pathInArchive = "big.bin"}}});
    const CancelOutcome outcome = cancelAfterFirstProgress(client, 3, 4);
    checkSingleFinalCancelled(outcome);
    CHECK(listDir(outDir).empty()); // zero destination and zero QSaveFile .XXXXXX temp files
    CHECK(client.finish() == 0);
}

TEST_CASE("Adversarial wire: malformed archives return clean typed errors and keep serving",
          "[adversarial][wire][malformed]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();

    const QByteArray valid = MhtArchive::build(
        {Part{.path = QStringLiteral("index.html"), .contentType = "text/html", .body = "<p/>"}},
        "BB");
    writeBytes(dir / "truncated.mht", valid.first(valid.size() / 2));
    writeBytes(dir / "noclose.mht",
               "Content-Type: multipart/related; boundary=B\r\n\r\n"
               "--B\r\nContent-Type: text/plain\r\nContent-Location: a.txt\r\n\r\na\r\n"
               "--B\r\nContent-Type: text/plain\r\nContent-Location: b.txt\r\n\r\nb");
    writeBytes(dir / "empty.mht", "Content-Type: multipart/related; boundary=B\r\n\r\n--B--\r\n");
    writeBytes(dir / "zero.mht", "");
    writeBytes(dir / "nomime.mht", "<html>not mime</html>");
    writeBytes(dir / "noboundary.mht", "Content-Type: multipart/related\r\n\r\n--B--\r\n");
    writeBytes(dir / "huge.mht", {});
    REQUIRE(::truncate((dir / "huge.mht").c_str(), (off_t{256} << 20) + 1) == 0);

    PipeTestClient client;
    client.launchProcess(pluginExecutable().string());
    static_cast<void>(client.sendHello(kAllServices));

    auto entriesOf = [&](int id, const fs::path &path) {
        client.sendRequest(id, method::archiveEntries, Path{.path = path.string()});
        const auto replies = client.readAllFor(id);
        REQUIRE_FALSE(replies.empty());
        CHECK(replies.back().isFinal);
        return replies;
    };
    auto countEntries = [](const std::vector<Response> &replies) {
        std::size_t total = 0;
        for (const Response &r : replies) {
            if (r.payload && !r.payload->isEmpty()) {
                const auto batch = decodePayload<ArchiveEntries>(*r.payload);
                REQUIRE(batch.has_value());
                total += batch->entries.size();
            }
        }
        return total;
    };

    // Truncated / unterminated / empty: clean success with only fully terminated parts.
    {
        const auto r = entriesOf(2, dir / "truncated.mht");
        CHECK_FALSE(r.back().error.has_value());
        CHECK(countEntries(r) == 0U);
    }
    {
        const auto r = entriesOf(3, dir / "noclose.mht");
        CHECK_FALSE(r.back().error.has_value());
        CHECK(countEntries(r) == 1U);
    }
    {
        const auto r = entriesOf(4, dir / "empty.mht");
        CHECK_FALSE(r.back().error.has_value());
        CHECK(countEntries(r) == 0U);
    }

    // Typed Failed errors prefixed with the archive's file name.
    int id = 10;
    for (const char *name : {"zero.mht", "nomime.mht", "noboundary.mht", "huge.mht"}) {
        INFO(name);
        const auto r = entriesOf(id++, dir / name);
        REQUIRE(r.back().error.has_value());
        CHECK(r.back().error->kind == ErrorKind::Failed);
        if (std::string(name) != "huge.mht") {
            CHECK(r.back().error->detail.find(name) != std::string::npos);
        }
    }

    // Missing archive -> NotFound; directory -> Failed.
    {
        const auto r = entriesOf(id++, dir / "missing.mht");
        REQUIRE(r.back().error.has_value());
        CHECK(r.back().error->kind == ErrorKind::NotFound);
    }
    {
        const auto r = entriesOf(id++, dir);
        REQUIRE(r.back().error.has_value());
        CHECK(r.back().error->kind == ErrorKind::Failed);
    }

    // Garbage payload for a supported method -> clean error, plugin keeps serving.
    client.sendRequest(id, method::archiveEntries, QByteArray("{not json"));
    const auto garbage = client.readAllFor(id++);
    REQUIRE(garbage.size() == 1U);
    CHECK(garbage[0].error.has_value());

    {
        const auto r = entriesOf(id++, dir / "noclose.mht");
        CHECK_FALSE(r.back().error.has_value());
    }
    client.closeInput();
    CHECK(client.readTrailingStdout().isEmpty());
    CHECK(client.waitServer() == 0);
}
