// Phase 2 adversarial verification for MhtArchive and MhtPackerPlugin (in-process).
//
// Covers gaps beyond the baseline suites: dependency hygiene, byte-exact boundary handling,
// Content-Location decoding / traversal neutralization, pack caps with zero leftover temp files,
// threaded mid-operation cancellation latency, and malformed / truncated / fuzzed inputs.

#include "mht_packer_plugin.hpp"

#include <tc4/pluginsdk/host_services.hpp>
#include <tc4/pluginsdk/wire.hpp>

#include <catch2/catch_test_macros.hpp>

#include <QByteArray>
#include <QFile>
#include <QString>
#include <QTemporaryDir>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <random>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using mht::ArchiveError;
using mht::Limits;
using mht::MhtArchive;
using mht::MhtError;
using mht::MhtPackerPlugin;
using mht::Part;
using namespace tc4::pluginsdk;
using Clock = std::chrono::steady_clock;

// tc4linux drains a cancelled request for at most 500 ms before tearing the plugin down.
constexpr auto kCancelDrainGrace = std::chrono::milliseconds{500};

class AdversarialHostServices final : public HostServices {
  public:
    bool report(const Progress &progress) override {
        static_cast<void>(progress);
        ++reports_;
        return !stopSource_.stop_requested();
    }
    void log(const LogEvent & /*event*/) override {}
    std::optional<std::string> request(const Prompt & /*prompt*/) override { return std::nullopt; }
    std::optional<std::string> secret(const SecretOperation & /*operation*/) override {
        return std::nullopt;
    }
    [[nodiscard]] std::stop_token stopToken() const noexcept override {
        return stopSource_.get_token();
    }

    void cancel() { stopSource_.request_stop(); }
    [[nodiscard]] int reports() const { return reports_.load(); }

  private:
    std::stop_source stopSource_;
    std::atomic<int> reports_{0};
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

std::vector<std::string> listDir(const fs::path &dir) {
    std::vector<std::string> names;
    for (const auto &entry : fs::directory_iterator(dir)) {
        names.push_back(entry.path().filename().string());
    }
    std::ranges::sort(names);
    return names;
}

void makeSparseFile(const fs::path &path, std::uint64_t size) {
    writeBytes(path, {});
    REQUIRE(::truncate(path.c_str(), static_cast<off_t>(size)) == 0);
    REQUIRE(fs::file_size(path) == size);
}

std::vector<ArchiveEntry> listAll(MhtPackerPlugin &plugin,
                                  const fs::path &archive,
                                  HostServices &services) {
    std::vector<ArchiveEntry> out;
    plugin.listEntries(
        archive.string(),
        [&](ArchiveEntry entry) {
            out.push_back(std::move(entry));
            return true;
        },
        services);
    return out;
}

template <typename Fn> ErrorKind pluginErrorKind(Fn &&fn) {
    try {
        fn();
    } catch (const PluginError &err) {
        return err.kind();
    }
    FAIL("expected PluginError");
    return ErrorKind::Failed;
}

// tc4linux host-side component rule (VFSName.isSafeComponent parity): no "", ".", "..",
// backslash, NUL, or control characters in any component, and never absolute.
bool isHostSafeRelativePath(const QString &path) {
    if (path.isEmpty() || path.startsWith(u'/') || path.contains(u'\\')) {
        return false;
    }
    for (const QChar ch : path) {
        if (ch.unicode() < 0x20U || ch.unicode() == 0x7FU) {
            return false;
        }
    }
    for (const QString &segment : path.split(u'/')) {
        if (segment.isEmpty() || segment == QStringLiteral(".") ||
            segment == QStringLiteral("..")) {
            return false;
        }
    }
    return true;
}

QByteArray deterministicBytes(qsizetype size, std::uint32_t seed) {
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> dist(0, 255);
    QByteArray out;
    out.resize(size);
    for (qsizetype i = 0; i < size; ++i) {
        out[i] = static_cast<char>(dist(rng));
    }
    return out;
}

QByteArray singlePart8bit(const QByteArray &newline, const QByteArray &payload) {
    return "Content-Type: multipart/related; boundary=B" + newline + newline + "--B" + newline +
           "Content-Type: application/octet-stream" + newline +
           "Content-Transfer-Encoding: binary" + newline + "Content-Location: p.bin" + newline +
           newline + payload + newline + "--B--" + newline;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// Area 1: zero internal knobs & dependency hygiene
// ---------------------------------------------------------------------------------------------

TEST_CASE("Adversarial: repository carries zero internal fault-injection knobs",
          "[adversarial][hygiene]") {
    const fs::path root = TC4_SAMPLE_MHT_SOURCE_DIR;
    REQUIRE(fs::is_regular_file(root / "CMakeLists.txt"));

    // Built from two halves so this very file never matches the forbidden token.
    const std::string forbidden = std::string("TC4_") + "MHT_";
    const std::string envLookup = std::string("get") + "env";
    std::vector<fs::path> scanned;
    const std::vector<fs::path> roots{root / "src", root / "tests", root / ".github"};
    for (const fs::path &dir : roots) {
        if (!fs::exists(dir)) {
            continue;
        }
        for (const auto &entry : fs::recursive_directory_iterator(dir)) {
            if (entry.is_regular_file()) {
                scanned.push_back(entry.path());
            }
        }
    }
    for (const char *file : {"CMakeLists.txt", "make-plugin.sh", "manifest.json", "README.md"}) {
        scanned.push_back(root / file);
    }
    REQUIRE(scanned.size() >= 10U);

    for (const fs::path &file : scanned) {
        std::ifstream in(file, std::ios::binary);
        REQUIRE(in.good());
        const std::string text((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        INFO(file.string());
        CHECK(text.find(forbidden) == std::string::npos);
        CHECK(text.find(envLookup) == std::string::npos);
    }
}

TEST_CASE("Adversarial: build links only Qt6::Core and tc4::pluginsdk 1.0.0",
          "[adversarial][hygiene]") {
    const fs::path root = TC4_SAMPLE_MHT_SOURCE_DIR;
    std::ifstream in(root / "CMakeLists.txt");
    REQUIRE(in.good());
    const std::string cmake((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    CHECK(cmake.find("find_package(Qt6 REQUIRED COMPONENTS Core)") != std::string::npos);
    CHECK(cmake.find("find_package(tc4pluginsdk 1.0 CONFIG") != std::string::npos);
    // tc4linux-plugin-sdk 1.0.0 release commit.
    CHECK(cmake.find("c49251b81e75b3c96a28e90a631e1682cd1edbe6") != std::string::npos);

    // Every Qt6:: target reference is Qt6::Core.
    std::size_t pos = 0;
    std::size_t qtRefs = 0;
    while ((pos = cmake.find("Qt6::", pos)) != std::string::npos) {
        CHECK(cmake.compare(pos, 9, "Qt6::Core") == 0);
        ++qtRefs;
        pos += 5;
    }
    CHECK(qtRefs >= 1U);

    // The shipped executable's dynamic section names libQt6Core only.
    const fs::path exe = fs::path(TC4_SAMPLE_MHT_BUNDLE_DIR) / "Contents" / "Linux" / "Mht";
    std::ifstream bin(exe, std::ios::binary);
    REQUIRE(bin.good());
    const std::string image((std::istreambuf_iterator<char>(bin)), std::istreambuf_iterator<char>());
    CHECK(image.find("libQt6Core.so.6") != std::string::npos);
    for (const char *forbiddenLib : {"libQt6Gui.so", "libQt6Widgets.so", "libQt6Network.so",
                                     "libQt6Xml.so", "libQt6Concurrent.so", "libQt6DBus.so"}) {
        INFO(forbiddenLib);
        CHECK(image.find(forbiddenLib) == std::string::npos);
    }
}

// ---------------------------------------------------------------------------------------------
// Area 3: MIME boundary & byte-exactness
// ---------------------------------------------------------------------------------------------

TEST_CASE("Adversarial: 8bit payload trailing newline variants are byte-exact in CRLF and LF docs",
          "[adversarial][boundary]") {
    struct Case {
        const char *name;
        QByteArray payload;
    };
    const std::vector<Case> cases{
        {"zero newlines", "sentinel-no-newline"},
        {"one LF", "line\n"},
        {"one CRLF", "line\r\n"},
        {"two CRLF", "line\r\n\r\n"},
        {"embedded boundary prefix mid-line", "x --B y\r\n--Bz\r\n --B"},
        {"embedded close-ish marker", "--B--x\r\n---B--"},
        {"single space", " "},
    };
    for (const QByteArray &newline : {QByteArray("\r\n"), QByteArray("\n")}) {
        for (const Case &c : cases) {
            INFO(c.name << (newline == "\n" ? " (LF doc)" : " (CRLF doc)"));
            const auto parts = MhtArchive::parse(singlePart8bit(newline, c.payload));
            REQUIRE(parts.size() == 1U);
            CHECK(parts[0].body == c.payload);
        }
    }
}

TEST_CASE("Adversarial: build/parse round-trips hostile raw binary bodies byte-for-byte",
          "[adversarial][boundary][roundtrip]") {
    const QByteArray boundary = "B";
    const QByteArray generated = MhtArchive::makeBoundary();
    std::vector<QByteArray> bodies{
        QByteArray{},
        QByteArray("x"),
        QByteArray("x\n"),
        QByteArray("x\r\n"),
        QByteArray("x\r"),
        QByteArray("\r\n"),
        QByteArray("\n\n\n"),
        QByteArray("\r\n--B\r\n"),
        QByteArray("\r\n--B--\r\n"),
        "\r\n--" + generated + "\r\nContent-Type: text/html\r\n\r\n",
        "--" + generated + "--",
        QByteArray(1, '\0'),
        QByteArray("\0\r\n\0", 4),
        deterministicBytes(4099, 7U),
        deterministicBytes(57 * 3 + 1, 11U),
    };
    QByteArray allBytes;
    for (int i = 0; i < 256; ++i) {
        allBytes.append(static_cast<char>(i));
    }
    bodies.push_back(allBytes);

    std::vector<Part> parts;
    for (std::size_t i = 0; i < bodies.size(); ++i) {
        parts.push_back(Part{.path = QStringLiteral("b/%1.bin").arg(i, 3, 10, QChar(u'0')),
                             .contentType = "application/octet-stream",
                             .body = bodies[i]});
    }

    for (const QByteArray *maybeBoundary : {&boundary, static_cast<const QByteArray *>(nullptr)}) {
        const QByteArray doc = maybeBoundary != nullptr ? MhtArchive::build(parts, *maybeBoundary)
                                                        : MhtArchive::build(parts);
        const auto parsed = MhtArchive::parse(doc);
        REQUIRE(parsed.size() == parts.size());
        for (std::size_t i = 0; i < parts.size(); ++i) {
            INFO("body index " << i);
            CHECK(parsed[i].path == parts[i].path);
            CHECK(parsed[i].body == parts[i].body);
        }
    }
}

TEST_CASE("Adversarial: plugin pack -> extract preserves trailing-newline and binary files on disk",
          "[adversarial][boundary][plugin]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();

    const std::vector<std::pair<std::string, QByteArray>> files{
        {"no-newline.txt", "exact-bytes-no-newline"},
        {"lf.txt", "ends with lf\n"},
        {"crlf.txt", "ends with crlf\r\n"},
        {"binary.bin",
         QByteArray("\r\n--boundary\r\n\x00\xff\r\n--", 20) + MhtArchive::makeBoundary() + "--"},
        {"random.bin", deterministicBytes(70'001, 0xC0FFEEU)},
    };
    std::vector<PackInput> inputs;
    for (const auto &[name, bytes] : files) {
        writeBytes(dir / "src" / name, bytes);
        inputs.push_back(PackInput{.source = (dir / "src" / name).string(), .pathInArchive = name});
    }

    MhtPackerPlugin plugin;
    AdversarialHostServices services;
    const fs::path archive = dir / "out.mht";
    plugin.pack(archive.string(), inputs, PackerOptions{}, services);

    const auto entries = listAll(plugin, archive, services);
    REQUIRE(entries.size() == files.size());
    for (const auto &[name, bytes] : files) {
        INFO(name);
        const fs::path out = dir / "x" / name;
        fs::create_directories(out.parent_path());
        plugin.extract(archive.string(), name, out.string(), services);
        CHECK(readBytes(out) == bytes);
        CHECK(fs::file_size(out) == static_cast<std::uintmax_t>(bytes.size()));
    }
}

// ---------------------------------------------------------------------------------------------
// Area 4: Content-Location encoding & traversal hardening
// ---------------------------------------------------------------------------------------------

TEST_CASE("Adversarial: Content-Location decodes UTF-8, Latin-1 percent and raw Latin-1 bytes",
          "[adversarial][location]") {
    const QString cafe = QString::fromUtf8("caf\xC3\xA9.html");
    CHECK(MhtArchive::sanitizeLocation("caf%C3%A9.html", "text/html") == cafe);
    CHECK(MhtArchive::sanitizeLocation("caf%E9.html", "text/html") == cafe);   // Latin-1 percent
    CHECK(MhtArchive::sanitizeLocation("caf\xE9.html", "text/html") == cafe);  // raw Latin-1 byte
    CHECK(MhtArchive::sanitizeLocation("caf\xC3\xA9.html", "text/html") == cafe); // raw UTF-8
    CHECK(MhtArchive::sanitizeLocation("https://example.com/caf%E9.html?x=1#frag", "text/html") ==
          cafe);

    // Writer output for special names survives a single decode untouched.
    for (const QString &name : {QStringLiteral("a#b.txt"), QStringLiteral("what?.txt"),
                                QStringLiteral("100%.txt"), cafe}) {
        INFO(name.toStdString());
        CHECK(MhtArchive::sanitizeLocation(MhtArchive::encodeLocation(name), "text/plain") == name);
    }

    // Full parse with a Latin-1 percent-encoded location.
    const QByteArray doc =
        "Content-Type: multipart/related; boundary=B\r\n\r\n"
        "--B\r\nContent-Type: text/html\r\nContent-Location: caf%E9.html\r\n\r\n"
        "<p>latin1</p>\r\n"
        "--B--\r\n";
    const auto parts = MhtArchive::parse(doc);
    REQUIRE(parts.size() == 1U);
    CHECK(parts[0].path == cafe);
}

TEST_CASE("Adversarial: percent-decoding happens exactly once (no double-decode traversal)",
          "[adversarial][location][security]") {
    CHECK(MhtArchive::sanitizeLocation("%252e%252e/x", "text/plain") == QStringLiteral("%2e%2e/x"));
    CHECK(MhtArchive::sanitizeLocation("%252e%252e/%252e%252e/secret", "text/plain") ==
          QStringLiteral("%2e%2e/%2e%2e/secret"));
    CHECK(MhtArchive::sanitizeLocation("%25252e%25252e/x", "text/plain") ==
          QStringLiteral("%252e%252e/x"));
    CHECK(MhtArchive::sanitizeLocation("..%252f..%252fetc", "text/plain") ==
          QStringLiteral("..%2f..%2fetc"));
    CHECK(MhtArchive::sanitizeLocation("%255c..%255cx", "text/plain") ==
          QStringLiteral("%5c..%5cx"));

    // The resulting names never decode further when re-encoded and re-parsed.
    const QString once = MhtArchive::sanitizeLocation("%252e%252e/x.txt", "text/plain");
    const QByteArray doc = MhtArchive::build(
        {Part{.path = once, .contentType = "text/plain", .body = "double"}});
    const auto parsed = MhtArchive::parse(doc);
    REQUIRE(parsed.size() == 1U);
    CHECK(parsed[0].path == QStringLiteral("%2e%2e/x.txt"));
}

TEST_CASE("Adversarial: post-decode neutralization of traversal, NUL, control chars, '\\', '/'",
          "[adversarial][location][security]") {
    CHECK(MhtArchive::sanitizeLocation("%2e%2e/%2e%2e/secret", "text/plain") ==
          QStringLiteral("secret"));
    CHECK(MhtArchive::sanitizeLocation("%2E%2E%2F%2E%2E%2Fsecret", "text/plain") ==
          QStringLiteral("secret"));
    CHECK(MhtArchive::sanitizeLocation("foo%5C..%5Cbar.txt", "text/plain") ==
          QStringLiteral("foo/bar.txt"));
    CHECK(MhtArchive::sanitizeLocation("evil%00.txt", "text/plain") == QStringLiteral("evil.txt"));
    CHECK(MhtArchive::sanitizeLocation("/etc/passwd", "text/plain") == QStringLiteral("etc/passwd"));
    CHECK(MhtArchive::sanitizeLocation("//server/share/x.txt", "text/plain") ==
          QStringLiteral("server/share/x.txt"));
    CHECK(MhtArchive::sanitizeLocation("a\\b\\..\\..\\..\\c.txt", "text/plain") ==
          QStringLiteral("a/b/c.txt"));
    CHECK(MhtArchive::sanitizeLocation(".%2e/x.txt", "text/plain") == QStringLiteral("x.txt"));
    CHECK(MhtArchive::sanitizeLocation("%2e%00%2e/x.txt", "text/plain") == QStringLiteral("x.txt"));
    CHECK(MhtArchive::sanitizeLocation("%2e%01%2e/x.txt", "text/plain") == QStringLiteral("x.txt"));

    // Every control char 0x01..0x1F and DEL is stripped, percent-encoded or raw.
    for (int code = 0x01; code <= 0x1F; ++code) {
        INFO("control 0x" << std::hex << code);
        const QByteArray encoded = "a%" + QByteArray::number(code, 16).rightJustified(2, '0') +
                                   "b.txt";
        CHECK(MhtArchive::sanitizeLocation(encoded, "text/plain") == QStringLiteral("ab.txt"));
        if (code != '\r' && code != '\n' && code != '\t') {
            const QByteArray raw = "a" + QByteArray(1, static_cast<char>(code)) + "b.txt";
            CHECK(MhtArchive::sanitizeLocation(raw, "text/plain") == QStringLiteral("ab.txt"));
        }
    }
    CHECK(MhtArchive::sanitizeLocation("a%7Fb.txt", "text/plain") == QStringLiteral("ab.txt"));
}

TEST_CASE("Adversarial: names that normalize to the same path are de-duplicated",
          "[adversarial][location]") {
    const QByteArray doc =
        "Content-Type: multipart/related; boundary=B\r\n\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: secret.txt\r\n\r\none\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: %2e%2e/%2e%2e/secret.txt\r\n\r\ntwo\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: /secret.txt\r\n\r\nthree\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: ..\\SECRET.txt\r\n\r\nfour\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: secret%00.txt\r\n\r\nfive\r\n"
        "--B--\r\n";
    const auto parts = MhtArchive::parse(doc);
    REQUIRE(parts.size() == 5U);
    CHECK(parts[0].path == QStringLiteral("secret.txt"));
    CHECK(parts[1].path == QStringLiteral("secret-2.txt"));
    CHECK(parts[2].path == QStringLiteral("secret-3.txt"));
    CHECK(parts[3].path == QStringLiteral("SECRET-4.txt"));
    CHECK(parts[4].path == QStringLiteral("secret-5.txt"));
    std::set<QString> lower;
    for (const Part &part : parts) {
        CHECK(lower.insert(part.path.toLower()).second);
        CHECK(isHostSafeRelativePath(part.path));
    }
    CHECK(parts[1].body == "two");
    CHECK(parts[4].body == "five");
}

TEST_CASE("Adversarial: randomized hostile Content-Location always yields a host-safe path",
          "[adversarial][location][fuzz]") {
    const std::vector<QByteArray> atoms{
        ".",   "..",  "/",   "\\",  "%2e", "%2E", "%2f", "%2F", "%5c", "%5C", "%25", "%00",
        "%01", "%1f", "%7f", "\x01", "\x1f", "\x7f", "C:",  "c:",  "?",   "#",   " ",   "<",
        ">",   "a",   "\xC3\xA9", "\xE9", "file://", "https://h/", "%",  "%%", "%G1", "//"};
    std::mt19937 rng(0x7C4A11U);
    std::uniform_int_distribution<std::size_t> atomDist(0, atoms.size() - 1U);
    std::uniform_int_distribution<int> lenDist(0, 14);
    const std::vector<QByteArray> types{"text/plain", "text/html", "image/png", "x/unknown"};

    for (int iteration = 0; iteration < 20'000; ++iteration) {
        QByteArray location;
        const int len = lenDist(rng);
        for (int i = 0; i < len; ++i) {
            location += atoms[atomDist(rng)];
        }
        const QByteArray &type = types[static_cast<std::size_t>(iteration) % types.size()];
        const QString safe = MhtArchive::sanitizeLocation(location, type);
        if (!isHostSafeRelativePath(safe)) {
            FAIL("unsafe path " << safe.toStdString() << " from location '"
                                << location.toPercentEncoding().toStdString() << "'");
        }
    }
}

TEST_CASE("Adversarial: plugin lists hostile-traversal archive with only host-safe entries",
          "[adversarial][location][plugin]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path archive = dir / "hostile.mht";
    writeBytes(archive,
               "MIME-Version: 1.0\r\n"
               "Content-Type: multipart/related; boundary=\"H\"\r\n\r\n"
               "--H\r\nContent-Type: text/plain\r\nContent-Location: %2e%2e/%2e%2e/secret.txt\r\n\r\n"
               "s\r\n"
               "--H\r\nContent-Type: text/plain\r\nContent-Location: foo%5C..%5Cbar.txt\r\n\r\n"
               "b\r\n"
               "--H\r\nContent-Type: text/plain\r\nContent-Location: evil%00.txt\r\n\r\n"
               "e\r\n"
               "--H\r\nContent-Type: text/plain\r\nContent-Location: %252e%252e/x.txt\r\n\r\n"
               "x\r\n"
               "--H\r\nContent-Type: text/plain\r\nContent-Location: /etc/passwd\r\n\r\n"
               "p\r\n"
               "--H--\r\n");

    MhtPackerPlugin plugin;
    AdversarialHostServices services;
    const auto entries = listAll(plugin, archive, services);
    std::vector<std::string> paths;
    for (const ArchiveEntry &entry : entries) {
        paths.push_back(entry.path);
        CHECK(isHostSafeRelativePath(QString::fromStdString(entry.path)));
    }
    CHECK(paths == std::vector<std::string>{"secret.txt", "foo/bar.txt", "evil.txt",
                                            "%2e%2e/x.txt", "etc/passwd"});

    // Extract writes exactly to the requested destination, never to a traversal target.
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);
    plugin.extract(archive.string(), "%2e%2e/x.txt", (outDir / "x.txt").string(), services);
    CHECK(readBytes(outDir / "x.txt") == "x");
    CHECK(listDir(outDir) == std::vector<std::string>{"x.txt"});
    CHECK_FALSE(fs::exists(dir / "secret.txt"));
    CHECK_FALSE(fs::exists(dir.parent_path() / "x.txt"));

    // Requesting the raw hostile names fails NotFound rather than resolving them.
    for (const char *raw : {"../../secret.txt", "../x.txt", "/etc/passwd", "foo\\..\\bar.txt"}) {
        INFO(raw);
        CHECK(pluginErrorKind([&] {
                  plugin.extract(archive.string(), raw, (outDir / "nope").string(), services);
              }) == ErrorKind::NotFound);
    }
    CHECK(listDir(outDir) == std::vector<std::string>{"x.txt"});
}

// ---------------------------------------------------------------------------------------------
// Area 5: pack size cap & atomic QSaveFile write
// ---------------------------------------------------------------------------------------------

TEST_CASE("Adversarial: > 256 MiB inputs fail fast with zero destination or temp files",
          "[adversarial][limits]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const std::uint64_t over = (std::uint64_t{256} << 20U) + 1U;

    MhtPackerPlugin plugin; // default Limits: maxArchiveBytes = 256 MiB
    AdversarialHostServices services;

    // Oversized (sparse) archive is refused before being read.
    const fs::path hugeArchive = dir / "huge.mht";
    makeSparseFile(hugeArchive, over);
    const auto started = Clock::now();
    CHECK(pluginErrorKind([&] { static_cast<void>(listAll(plugin, hugeArchive, services)); }) ==
          ErrorKind::Failed);
    CHECK(pluginErrorKind([&] {
              plugin.extract(hugeArchive.string(), "x", (dir / "x").string(), services);
          }) == ErrorKind::Failed);
    CHECK(Clock::now() - started < std::chrono::seconds{2});
    CHECK_FALSE(fs::exists(dir / "x"));

    // Oversized (sparse) pack source is refused before an un-reopenable archive exists.
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);
    const fs::path hugeSource = dir / "huge.bin";
    makeSparseFile(hugeSource, over);
    CHECK(pluginErrorKind([&] {
              plugin.pack((outDir / "huge.mht").string(),
                          {PackInput{.source = hugeSource.string(), .pathInArchive = "huge.bin"}},
                          PackerOptions{},
                          services);
          }) == ErrorKind::Failed);
    CHECK(listDir(outDir).empty());

    // A source exactly at maxArchiveBytes is still too big once base64 framing is added.
    const fs::path capSource = dir / "cap.bin";
    makeSparseFile(capSource, std::uint64_t{256} << 20U);
    CHECK(pluginErrorKind([&] {
              plugin.pack((outDir / "cap.mht").string(),
                          {PackInput{.source = capSource.string(), .pathInArchive = "cap.bin"}},
                          PackerOptions{},
                          services);
          }) == ErrorKind::Failed);
    CHECK(listDir(outDir).empty());
}

TEST_CASE("Adversarial: cumulative pack overflow and mid-list failures leave no residue",
          "[adversarial][limits][atomic]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);

    constexpr std::size_t kCap = 8192U;
    MhtPackerPlugin plugin(Limits{.maxArchiveBytes = kCap});
    AdversarialHostServices services;

    // Each file fits alone, but not together.
    const fs::path a = dir / "a.bin";
    const fs::path b = dir / "b.bin";
    writeBytes(a, QByteArray(3000, 'a'));
    writeBytes(b, QByteArray(3000, 'b'));
    plugin.pack((dir / "alone.mht").string(),
                {PackInput{.source = a.string(), .pathInArchive = "a.bin"}},
                PackerOptions{},
                services);
    CHECK(fs::file_size(dir / "alone.mht") <= kCap);

    // Pre-existing destination survives every failure byte-for-byte.
    const fs::path destination = outDir / "existing.mht";
    const QByteArray sentinel = "pre-existing archive bytes";
    writeBytes(destination, sentinel);

    CHECK(pluginErrorKind([&] {
              plugin.pack(destination.string(),
                          {PackInput{.source = a.string(), .pathInArchive = "a.bin"},
                           PackInput{.source = b.string(), .pathInArchive = "b.bin"}},
                          PackerOptions{},
                          services);
          }) == ErrorKind::Failed);
    CHECK(readBytes(destination) == sentinel);
    CHECK(listDir(outDir) == std::vector<std::string>{"existing.mht"});

    // Second source missing -> NotFound, nothing written.
    CHECK(pluginErrorKind([&] {
              plugin.pack((outDir / "new.mht").string(),
                          {PackInput{.source = a.string(), .pathInArchive = "a.bin"},
                           PackInput{.source = (dir / "missing.bin").string(),
                                     .pathInArchive = "missing.bin"}},
                          PackerOptions{},
                          services);
          }) == ErrorKind::NotFound);
    CHECK(listDir(outDir) == std::vector<std::string>{"existing.mht"});

    // A directory as a pack source is refused.
    CHECK(pluginErrorKind([&] {
              plugin.pack((outDir / "new.mht").string(),
                          {PackInput{.source = dir.string(), .pathInArchive = "dir"}},
                          PackerOptions{},
                          services);
          }) == ErrorKind::Failed);
    CHECK(listDir(outDir) == std::vector<std::string>{"existing.mht"});

    // Pack into a missing parent directory fails cleanly.
    CHECK(pluginErrorKind([&] {
              plugin.pack((dir / "no-such-dir" / "x.mht").string(),
                          {PackInput{.source = a.string(), .pathInArchive = "a.bin"}},
                          PackerOptions{},
                          services);
          }) != ErrorKind::Cancelled);
    CHECK_FALSE(fs::exists(dir / "no-such-dir"));

    // Destination that is a directory is refused.
    CHECK(pluginErrorKind([&] {
              plugin.pack(outDir.string(),
                          {PackInput{.source = a.string(), .pathInArchive = "a.bin"}},
                          PackerOptions{},
                          services);
          }) == ErrorKind::Failed);
    CHECK(listDir(outDir) == std::vector<std::string>{"existing.mht"});
}

TEST_CASE("Adversarial: read-only destination directory fails without temp files",
          "[adversarial][atomic]") {
    if (::geteuid() == 0) {
        SKIP("permission checks are bypassed for root");
    }
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path src = dir / "a.txt";
    writeBytes(src, "a");
    const fs::path locked = dir / "locked";
    fs::create_directories(locked);
    fs::permissions(locked, fs::perms::owner_read | fs::perms::owner_exec);

    MhtPackerPlugin plugin;
    AdversarialHostServices services;
    const ErrorKind kind = pluginErrorKind([&] {
        plugin.pack((locked / "x.mht").string(),
                    {PackInput{.source = src.string(), .pathInArchive = "a.txt"}},
                    PackerOptions{},
                    services);
    });
    CHECK((kind == ErrorKind::PermissionDenied || kind == ErrorKind::Failed));
    fs::permissions(locked, fs::perms::owner_all);
    CHECK(listDir(locked).empty());
}

TEST_CASE("Adversarial: extract replaces an existing destination atomically, failures keep it",
          "[adversarial][atomic]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const fs::path archive = dir / "a.mht";
    writeBytes(archive, MhtArchive::build({Part{.path = QStringLiteral("index.html"),
                                                .contentType = "text/html",
                                                .body = "<p>new</p>"}}));
    const fs::path outDir = dir / "out";
    const fs::path dest = outDir / "index.html";
    writeBytes(dest, "old contents that are longer than the new ones");

    MhtPackerPlugin plugin;
    AdversarialHostServices services;
    CHECK(pluginErrorKind([&] {
              plugin.extract(archive.string(), "missing.html", dest.string(), services);
          }) == ErrorKind::NotFound);
    CHECK(readBytes(dest) == "old contents that are longer than the new ones");

    plugin.extract(archive.string(), "index.html", dest.string(), services);
    CHECK(readBytes(dest) == "<p>new</p>");
    CHECK(listDir(outDir) == std::vector<std::string>{"index.html"});
}

// ---------------------------------------------------------------------------------------------
// Area 6: threaded mid-operation cancellation latency
// ---------------------------------------------------------------------------------------------

namespace {

// Starts `work` on a thread, requests stop once it is running, and returns the latency between
// request_stop() and the moment `work` observed cancellation.
template <typename Work> std::chrono::milliseconds cancelMidFlight(Work &&work, bool &cancelled) {
    std::stop_source source;
    std::atomic<bool> started{false};
    std::atomic<std::int64_t> finishedNs{0};
    cancelled = false;
    bool sawCancel = false;

    std::thread worker([&] {
        started.store(true);
        sawCancel = work(source.get_token());
        finishedNs.store(Clock::now().time_since_epoch().count());
    });
    while (!started.load()) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds{3});
    const auto stopAt = Clock::now();
    source.request_stop();
    worker.join();
    cancelled = sawCancel;
    const auto finishedAt = Clock::time_point(Clock::duration(finishedNs.load()));
    return std::chrono::duration_cast<std::chrono::milliseconds>(finishedAt - stopAt);
}

} // namespace

TEST_CASE("Adversarial: mid-parse and mid-build cancellation stops within the 500 ms drain grace",
          "[adversarial][cancel]") {
    const QByteArray payload(32 << 20, 'Z'); // 32 MiB
    const std::vector<Part> parts{Part{.path = QStringLiteral("big.bin"),
                                       .contentType = "application/octet-stream",
                                       .body = payload}};
    const QByteArray doc = MhtArchive::build(parts);

    bool cancelled = false;
    const auto parseLatency = cancelMidFlight(
        [&](std::stop_token stop) {
            try {
                static_cast<void>(MhtArchive::parse(doc, Limits{}, std::move(stop)));
            } catch (const MhtError &err) {
                return err.code() == ArchiveError::Cancelled;
            }
            return false;
        },
        cancelled);
    CHECK(cancelled);
    CHECK(parseLatency < kCancelDrainGrace);

    const auto buildLatency = cancelMidFlight(
        [&](std::stop_token stop) {
            try {
                static_cast<void>(MhtArchive::build(parts, Limits{}, std::move(stop)));
            } catch (const MhtError &err) {
                return err.code() == ArchiveError::Cancelled;
            }
            return false;
        },
        cancelled);
    CHECK(cancelled);
    CHECK(buildLatency < kCancelDrainGrace);
}

TEST_CASE("Adversarial: plugin extract and pack cancelled from another thread leave no files",
          "[adversarial][cancel][plugin]") {
    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    const QByteArray payload(32 << 20, 'Q');
    const fs::path archive = dir / "big.mht";
    writeBytes(archive, MhtArchive::build({Part{.path = QStringLiteral("big.bin"),
                                                .contentType = "application/octet-stream",
                                                .body = payload}}));
    const fs::path source = dir / "big.bin";
    writeBytes(source, payload);
    const fs::path outDir = dir / "out";
    fs::create_directories(outDir);

    MhtPackerPlugin plugin;

    auto runCancelled = [&](auto &&op) {
        AdversarialHostServices services;
        std::optional<ErrorKind> kind;
        std::atomic<std::int64_t> finishedNs{0};
        std::thread worker([&] {
            try {
                op(services);
            } catch (const PluginError &err) {
                kind = err.kind();
            }
            finishedNs.store(Clock::now().time_since_epoch().count());
        });
        while (services.reports() == 0) {
            std::this_thread::yield();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{2});
        const auto stopAt = Clock::now();
        services.cancel();
        worker.join();
        const auto latency = Clock::time_point(Clock::duration(finishedNs.load())) - stopAt;
        CHECK(kind == std::optional<ErrorKind>(ErrorKind::Cancelled));
        CHECK(latency < kCancelDrainGrace);
        CHECK(listDir(outDir).empty());
    };

    runCancelled([&](AdversarialHostServices &services) {
        plugin.extract(archive.string(), "big.bin", (outDir / "big.bin").string(), services);
    });
    runCancelled([&](AdversarialHostServices &services) {
        plugin.pack((outDir / "packed.mht").string(),
                    {PackInput{.source = source.string(), .pathInArchive = "big.bin"}},
                    PackerOptions{},
                    services);
    });
}

// ---------------------------------------------------------------------------------------------
// Area 7: malformed & boundary MHTML inputs
// ---------------------------------------------------------------------------------------------

TEST_CASE("Adversarial: empty 0-part archive lists nothing and extract is NotFound",
          "[adversarial][malformed]") {
    const QByteArray empty = "Content-Type: multipart/related; boundary=B\r\n\r\n--B--\r\n";
    CHECK(MhtArchive::parse(empty).empty());
    CHECK(MhtArchive::parse("Content-Type: multipart/related; boundary=B\r\n\r\n").empty());
    CHECK(MhtArchive::parse(MhtArchive::build({})).empty());

    QTemporaryDir temp;
    REQUIRE(temp.isValid());
    const fs::path dir = temp.path().toStdString();
    writeBytes(dir / "empty.mht", empty);
    MhtPackerPlugin plugin;
    AdversarialHostServices services;
    CHECK(listAll(plugin, dir / "empty.mht", services).empty());
    CHECK(pluginErrorKind([&] {
              plugin.extract((dir / "empty.mht").string(), "index.html", (dir / "o").string(),
                             services);
          }) == ErrorKind::NotFound);
    CHECK_FALSE(fs::exists(dir / "o"));
    CHECK(pluginErrorKind([&] {
              static_cast<void>(listAll(plugin, dir / "missing.mht", services));
          }) == ErrorKind::NotFound);
    CHECK(pluginErrorKind([&] { static_cast<void>(listAll(plugin, dir, services)); }) !=
          ErrorKind::Cancelled);
}

TEST_CASE("Adversarial: missing closing delimiter drops only the unterminated trailing part",
          "[adversarial][malformed]") {
    // Parity with the tc4linux internal MHT parser: an unterminated final part is not emitted,
    // terminated parts before it are returned intact.
    const QByteArray doc =
        "Content-Type: multipart/related; boundary=B\r\n\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: one.txt\r\n\r\nfirst\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: two.txt\r\n\r\nsecond, never closed";
    const auto parts = MhtArchive::parse(doc);
    REQUIRE(parts.size() == 1U);
    CHECK(parts[0].path == QStringLiteral("one.txt"));
    CHECK(parts[0].body == "first");
}

TEST_CASE("Adversarial: every truncation of a valid archive parses to an exact subset or errors",
          "[adversarial][malformed][fuzz]") {
    const std::vector<Part> original{
        Part{.path = QStringLiteral("index.html"), .contentType = "text/html", .body = "<h1>x</h1>"},
        Part{.path = QStringLiteral("a.bin"),
             .contentType = "application/octet-stream",
             .body = deterministicBytes(300, 3U)},
        Part{.path = QStringLiteral("z.txt"), .contentType = "text/plain", .body = "tail\r\n"},
    };
    const QByteArray doc = MhtArchive::build(original, "BOUNDARY");
    for (qsizetype cut = 0; cut <= doc.size(); ++cut) {
        INFO("cut at " << cut);
        try {
            const auto parsed = MhtArchive::parse(doc.first(cut));
            REQUIRE(parsed.size() <= original.size());
            for (std::size_t i = 0; i < parsed.size(); ++i) {
                CHECK(parsed[i] == original[i]);
            }
        } catch (const MhtError &err) {
            CHECK((err.code() == ArchiveError::NotMultipart ||
                   err.code() == ArchiveError::NoBoundary));
        }
    }
}

TEST_CASE("Adversarial: missing/duplicate locations and invalid base64 are handled cleanly",
          "[adversarial][malformed]") {
    const QByteArray doc =
        "Content-Type: multipart/related; boundary=B\r\n\r\n"
        "--B\r\nContent-Type: text/html\r\n\r\n<p>no location</p>\r\n"
        "--B\r\nContent-Type: text/html\r\n\r\n<p>no location 2</p>\r\n"
        "--B\r\nContent-Type: image/png\r\nContent-ID: <img@x>\r\n\r\npng\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: d.txt\r\n\r\n1\r\n"
        "--B\r\nContent-Type: text/plain\r\nContent-Location: d.txt\r\n\r\n2\r\n"
        "--B\r\nContent-Type: application/octet-stream\r\nContent-Transfer-Encoding: base64\r\n"
        "Content-Location: bad.bin\r\n\r\n!!!*** not base64 @@@ ===\r\n"
        "--B\r\nContent-Type: application/octet-stream\r\nContent-Transfer-Encoding: base64\r\n"
        "Content-Location: odd.bin\r\n\r\nQUJD\r\nRA\r\n"
        "--B\r\nContent-Transfer-Encoding: quoted-printable\r\nContent-Location: qp.txt\r\n\r\n"
        "=ZZ=4=\r\n"
        "--B--\r\n";
    const auto parts = MhtArchive::parse(doc);
    REQUIRE(parts.size() == 8U);
    CHECK(parts[0].path == QStringLiteral("index.html"));
    CHECK(parts[1].path == QStringLiteral("index-2.html"));
    CHECK(parts[2].path == QStringLiteral("img@x"));
    CHECK(parts[3].path == QStringLiteral("d.txt"));
    CHECK(parts[4].path == QStringLiteral("d-2.txt"));
    CHECK(parts[4].body == "2");
    CHECK(parts[5].body == QByteArray::fromBase64("!!!*** not base64 @@@ ==="));
    CHECK(parts[6].body == "ABCD");
    CHECK(parts[7].contentType == "text/plain");
    CHECK(parts[7].body == "=ZZ=4=");
    for (const Part &part : parts) {
        CHECK(isHostSafeRelativePath(part.path));
    }
}

TEST_CASE("Adversarial: random byte mutations never crash the parser",
          "[adversarial][malformed][fuzz]") {
    const QByteArray seedDoc = MhtArchive::build(
        {Part{.path = QStringLiteral("index.html"), .contentType = "text/html", .body = "<p>x</p>"},
         Part{.path = QString::fromUtf8("caf\xC3\xA9/a#b?.txt"),
              .contentType = "text/plain",
              .body = deterministicBytes(200, 9U)}},
        "M");
    const QByteArray alphabet("-\r\n=%:;\"<>/\\.Bb \t\x00\xff", 19);
    std::mt19937 rng(0xF022U);
    std::uniform_int_distribution<int> opDist(0, 3);
    std::uniform_int_distribution<int> countDist(1, 8);
    std::uniform_int_distribution<qsizetype> alphaDist(0, alphabet.size() - 1);

    int parsedOk = 0;
    for (int iteration = 0; iteration < 3000; ++iteration) {
        QByteArray doc = seedDoc;
        const int mutations = countDist(rng);
        for (int m = 0; m < mutations && !doc.isEmpty(); ++m) {
            std::uniform_int_distribution<qsizetype> posDist(0, doc.size() - 1);
            const qsizetype pos = posDist(rng);
            switch (opDist(rng)) {
            case 0:
                doc[pos] = alphabet[alphaDist(rng)];
                break;
            case 1:
                doc.insert(pos, alphabet[alphaDist(rng)]);
                break;
            case 2:
                doc.remove(pos, 1);
                break;
            default:
                doc.insert(pos, "\r\n--M\r\n");
                break;
            }
        }
        try {
            const auto parts = MhtArchive::parse(doc, Limits{.maxPartCount = 64U});
            ++parsedOk;
            for (const Part &part : parts) {
                if (!isHostSafeRelativePath(part.path)) {
                    FAIL("unsafe path " << part.path.toStdString());
                }
            }
        } catch (const MhtError &) {
            // Clean, typed rejection is acceptable.
        }
    }
    CHECK(parsedOk > 0);
}
