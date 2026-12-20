#include "mht_archive.hpp"

#include <catch2/catch_test_macros.hpp>

#include <QByteArray>
#include <QString>

#include <algorithm>
#include <cstdint>
#include <random>
#include <set>
#include <stop_token>
#include <vector>

namespace {

using mht::ArchiveError;
using mht::Limits;
using mht::MhtArchive;
using mht::MhtError;
using mht::Part;

const QByteArray kSavedPage =
    "From: <Saved by tc4linux>\r\n"
    "Subject: Example\r\n"
    "MIME-Version: 1.0\r\n"
    "Content-Type: multipart/related;\r\n"
    "\tboundary=\"----=_NextPart_000_0000\";\r\n"
    "\ttype=\"text/html\"\r\n"
    "\r\n"
    "------=_NextPart_000_0000\r\n"
    "Content-Type: text/html; charset=\"utf-8\"\r\n"
    "Content-Transfer-Encoding: quoted-printable\r\n"
    "Content-Location: https://example.com/index.html\r\n"
    "\r\n"
    "<html><body><p>Caf=C3=A9 =\r\n"
    "time</p></body></html>\r\n"
    "------=_NextPart_000_0000\r\n"
    "Content-Type: image/png\r\n"
    "Content-Transfer-Encoding: base64\r\n"
    "Content-Location: https://example.com/images/logo.png?v=3\r\n"
    "\r\n"
    "UE5HIGRhdGE=\r\n"
    "------=_NextPart_000_0000--\r\n"
    "\r\n"
    "epilogue that is not a part\r\n";

} // namespace

TEST_CASE("MhtArchive parses browser-saved MHTML with folded headers, QP, base64, and epilogue",
          "[mht][archive]") {
    const std::vector<Part> parts = MhtArchive::parse(kSavedPage);
    REQUIRE(parts.size() == 2U);

    CHECK(parts[0].path == QStringLiteral("index.html"));
    CHECK(parts[0].contentType == "text/html");
    CHECK(parts[0].body == QByteArray("<html><body><p>Caf\xC3\xA9 time</p></body></html>"));

    CHECK(parts[1].path == QStringLiteral("images/logo.png"));
    CHECK(parts[1].contentType == "image/png");
    CHECK(parts[1].body == "PNG data");
}

TEST_CASE("MhtArchive treats the line break before a MIME boundary as part of the boundary",
          "[mht][archive][boundary]") {
    SECTION("CRLF without trailing payload newline") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=B\r\n\r\n"
            "--B\r\nContent-Type: text/plain\r\nContent-Location: a.txt\r\n\r\n"
            "hello\r\n"
            "--B--\r\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].body == "hello");
    }

    SECTION("LF without trailing payload newline") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=B\n\n"
            "--B\nContent-Type: text/plain\nContent-Location: a.txt\n\n"
            "hello\n"
            "--B--\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].body == "hello");
    }

    SECTION("CRLF with intentional trailing payload CRLF preserved") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=B\r\n\r\n"
            "--B\r\nContent-Type: text/plain\r\nContent-Location: a.txt\r\n\r\n"
            "hello\r\n\r\n"
            "--B--\r\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].body == "hello\r\n");
    }

    SECTION("LF with intentional trailing payload LF preserved") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=B\n\n"
            "--B\nContent-Type: text/plain\nContent-Location: a.txt\n\n"
            "hello\n\n"
            "--B--\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].body == "hello\n");
    }

    SECTION("8bit/binary internal CRLF preserved verbatim") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=B\r\n\r\n"
            "--B\r\nContent-Type: text/plain\r\nContent-Transfer-Encoding: 8bit\r\n"
            "Content-Location: lines.txt\r\n\r\n"
            "line1\r\nline2\r\n"
            "--B--\r\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].body == "line1\r\nline2");
    }

    SECTION("boundary trailing linear whitespace honored; mid-line or prefix boundary ignored") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=BOUND\r\n\r\n"
            "--BOUND   \t\r\n"
            "Content-Type: text/plain\r\n"
            "Content-Location: tricky.txt\r\n\r\n"
            "prefix --BOUND inline\r\n"
            "--BOUND2\r\n"
            "--BOUND--  \r\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].body == "prefix --BOUND inline\r\n--BOUND2");
    }

    SECTION("0-byte empty part round-trips cleanly") {
        const QByteArray doc = MhtArchive::build(
            {Part{.path = QStringLiteral("empty.bin"),
                  .contentType = "application/octet-stream",
                  .body = QByteArray{}}});
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 1U);
        CHECK(parts[0].path == QStringLiteral("empty.bin"));
        CHECK(parts[0].body.isEmpty());
    }
}

TEST_CASE("MhtArchive Content-Location sanitization blocks traversal and preserves UTF-8/special chars",
          "[mht][archive][security]") {
    // Traversal, absolute, backslash, drive prefix, percent-encoded traversal, NUL/control chars.
    CHECK(MhtArchive::sanitizeLocation("https://evil.test/../../../etc/passwd", "text/plain") ==
          QStringLiteral("etc/passwd"));
    CHECK(MhtArchive::sanitizeLocation("/../../secret", "text/plain") == QStringLiteral("secret"));
    CHECK(MhtArchive::sanitizeLocation("..\\..\\etc\\passwd", "text/plain") ==
          QStringLiteral("etc/passwd"));
    CHECK(MhtArchive::sanitizeLocation("%2e%2e/%2e%2e/secret", "text/plain") ==
          QStringLiteral("secret"));
    CHECK(MhtArchive::sanitizeLocation("https://evil.test/%2e%2e/%2e%2e/etc/passwd",
                                       "text/plain") == QStringLiteral("etc/passwd"));
    CHECK(MhtArchive::sanitizeLocation("foo%5C..%5Cbar.txt", "text/plain") ==
          QStringLiteral("foo/bar.txt"));
    CHECK(MhtArchive::sanitizeLocation("C:\\Windows\\win.ini", "text/plain") ==
          QStringLiteral("Windows/win.ini"));
    CHECK(MhtArchive::sanitizeLocation("C:/foo/bar.txt", "text/plain") ==
          QStringLiteral("foo/bar.txt"));
    CHECK(MhtArchive::sanitizeLocation("file:///etc/hosts", "text/plain") ==
          QStringLiteral("etc/hosts"));

    // Post-decode NUL & control-character blocking.
    CHECK(MhtArchive::sanitizeLocation("foo%00bar.txt", "text/plain") ==
          QStringLiteral("foobar.txt"));
    CHECK(MhtArchive::sanitizeLocation("%00", "text/plain") == QStringLiteral("part"));
    CHECK(MhtArchive::sanitizeLocation("a%0db%0ac.txt", "text/plain") ==
          QStringLiteral("abc.txt"));

    // Single percent-decoding only (no double-decode).
    CHECK(MhtArchive::sanitizeLocation("%252e%252e/x.txt", "text/plain") ==
          QStringLiteral("%2e%2e/x.txt"));

    // Empty / traversal-only / host-only URL / trailing slash fallbacks.
    CHECK(MhtArchive::sanitizeLocation("", "text/html") == QStringLiteral("index.html"));
    CHECK(MhtArchive::sanitizeLocation("../../..", "text/plain") == QStringLiteral("part"));
    CHECK(MhtArchive::sanitizeLocation("%2e%2e/%2e%2e", "text/css") == QStringLiteral("style.css"));
    CHECK(MhtArchive::sanitizeLocation("https://example.com", "text/html") ==
          QStringLiteral("index.html"));
    CHECK(MhtArchive::sanitizeLocation("https://example.com/", "text/css") ==
          QStringLiteral("style.css"));
    CHECK(MhtArchive::sanitizeLocation("<logo@example.com>", "image/png") ==
          QStringLiteral("logo@example.com"));
}

TEST_CASE("MhtArchive round-trips UTF-8, #, ?, %, spaces, and arbitrary binary bytes",
          "[mht][archive][roundtrip]") {
    QByteArray allBytes;
    allBytes.resize(256);
    for (int i = 0; i < 256; ++i) {
        allBytes[i] = static_cast<char>(i);
    }

    const std::vector<Part> original{
        Part{.path = QString::fromUtf8("caf\xC3\xA9.html"),
             .contentType = "text/html",
             .body = QByteArray("<h1>Caf\xC3\xA9</h1>")},
        Part{.path = QStringLiteral("a#b.txt"), .contentType = "text/plain", .body = "hash"},
        Part{.path = QStringLiteral("what?.txt"), .contentType = "text/plain", .body = "query"},
        Part{.path = QStringLiteral("100%.txt"), .contentType = "text/plain", .body = "percent"},
        Part{.path = QStringLiteral("my folder/hello world.txt"),
             .contentType = "text/plain",
             .body = "spaces"},
        Part{.path = QStringLiteral("images/all-bytes.png"),
             .contentType = "image/png",
             .body = allBytes},
    };

    const QByteArray document = MhtArchive::build(original);
    const std::vector<Part> parsed = MhtArchive::parse(document);
    REQUIRE(parsed.size() == original.size());

    // text/html root is placed first.
    CHECK(parsed.front().path == QString::fromUtf8("caf\xC3\xA9.html"));

    for (const Part &expected : original) {
        const auto found = std::ranges::find_if(parsed, [&](const Part &candidate) {
            return candidate.path == expected.path;
        });
        REQUIRE(found != parsed.end());
        CHECK(found->contentType == expected.contentType);
        CHECK(found->body == expected.body);
    }
}

TEST_CASE("MhtArchive places HTML root first and disambiguates duplicate names without collisions",
          "[mht][archive]") {
    SECTION("HTML root first") {
        const QByteArray doc = MhtArchive::build(
            {Part{.path = QStringLiteral("a.png"), .contentType = "image/png", .body = "x"},
             Part{.path = QStringLiteral("page.html"), .contentType = "text/html", .body = "y"}},
            "BOUND");
        const auto parsed = MhtArchive::parse(doc);
        REQUIRE(parsed.size() == 2U);
        CHECK(parsed[0].path == QStringLiteral("page.html"));
        CHECK(parsed[1].path == QStringLiteral("a.png"));
    }

    SECTION("duplicate Content-Locations in parsed archive") {
        const QByteArray doc =
            "Content-Type: multipart/related; boundary=B\r\n\r\n"
            "--B\r\nContent-Type: text/plain\r\nContent-Location: http://a.test/note.txt\r\n\r\n"
            "first\r\n"
            "--B\r\nContent-Type: text/plain\r\nContent-Location: http://b.test/Note.txt\r\n\r\n"
            "second\r\n"
            "--B--\r\n";
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 2U);
        CHECK(parts[0].path == QStringLiteral("note.txt"));
        CHECK(parts[1].path == QStringLiteral("Note-2.txt"));
    }

    SECTION("uniquePath reserves generated names against real dup-2.txt in both orders") {
        {
            std::set<QString> used;
            CHECK(MhtArchive::uniquePath(QStringLiteral("dup-2.txt"), used) ==
                  QStringLiteral("dup-2.txt"));
            CHECK(MhtArchive::uniquePath(QStringLiteral("dup.txt"), used) ==
                  QStringLiteral("dup.txt"));
            CHECK(MhtArchive::uniquePath(QStringLiteral("dup.txt"), used) ==
                  QStringLiteral("dup-3.txt"));
        }
        {
            std::set<QString> used;
            CHECK(MhtArchive::uniquePath(QStringLiteral("dup.txt"), used) ==
                  QStringLiteral("dup.txt"));
            CHECK(MhtArchive::uniquePath(QStringLiteral("dup.txt"), used) ==
                  QStringLiteral("dup-2.txt"));
            CHECK(MhtArchive::uniquePath(QStringLiteral("dup-2.txt"), used) ==
                  QStringLiteral("dup-2-2.txt"));
        }
        {
            std::set<QString> used;
            CHECK(MhtArchive::uniquePath(QStringLiteral("README"), used) ==
                  QStringLiteral("README"));
            CHECK(MhtArchive::uniquePath(QStringLiteral("README"), used) ==
                  QStringLiteral("README-2"));
        }
    }

    SECTION("file-vs-directory-prefix collisions preserve both entries cleanly") {
        const QByteArray doc = MhtArchive::build(
            {Part{.path = QStringLiteral("a"), .contentType = "text/plain", .body = "file"},
             Part{.path = QStringLiteral("a/b.txt"), .contentType = "text/plain", .body = "nested"}});
        const auto parts = MhtArchive::parse(doc);
        REQUIRE(parts.size() == 2U);
        CHECK(parts[0].path == QStringLiteral("a"));
        CHECK(parts[1].path == QStringLiteral("a/b.txt"));
    }
}

TEST_CASE("MhtArchive quoted-printable handles soft breaks, trailing whitespace, and lone '='",
          "[mht][archive][qp]") {
    CHECK(MhtArchive::decodeQuotedPrintable("Hello=20=\r\nWorld=21") == "Hello World!");
    CHECK(MhtArchive::decodeQuotedPrintable("Line= \t\nJoined") == "LineJoined");
    CHECK(MhtArchive::decodeQuotedPrintable("Caf=c3=A9 =ZZ =") == "Caf\xC3\xA9 =ZZ =");
}

TEST_CASE("MhtArchive chunked base64 decoder matches QByteArray::fromBase64 differentially",
          "[mht][archive][base64]") {
    std::mt19937 rng(0x5443344DU); // deterministic seed
    std::uniform_int_distribution<int> byteDist(0, 255);
    std::uniform_int_distribution<int> wsDist(0, 5);

    const std::vector<std::size_t> rawSizes{0, 1, 2, 3, 4, 57, 58, 1024, 4099, 1'048'577, 2'200'003};
    for (const std::size_t rawSize : rawSizes) {
        QByteArray raw;
        raw.resize(static_cast<qsizetype>(rawSize));
        for (std::size_t i = 0; i < rawSize; ++i) {
            raw[static_cast<qsizetype>(i)] = static_cast<char>(byteDist(rng));
        }

        // Inject random CRLF, LF, spaces, tabs, and occasional embedded '=' around chunk edges.
        QByteArray b64 = raw.toBase64();
        QByteArray noisy;
        noisy.reserve(b64.size() + (b64.size() / 32) * 3);
        for (qsizetype i = 0; i < b64.size(); ++i) {
            noisy.append(b64[i]);
            if (i > 0 && (i % 76 == 0 || i == 1'048'575 || i == 1'048'576 || i == 1'048'577)) {
                switch (wsDist(rng)) {
                case 0:
                    noisy.append("\r\n");
                    break;
                case 1:
                    noisy.append('\n');
                    break;
                case 2:
                    noisy.append(" \t\r\n");
                    break;
                case 3:
                    noisy.append(' ');
                    break;
                default:
                    noisy.append("\r\n ");
                    break;
                }
            }
        }

        const QByteArray expected = QByteArray::fromBase64(noisy);
        const QByteArray actual = MhtArchive::decodeBase64(noisy);
        REQUIRE(actual == expected);
        REQUIRE(actual == raw);
    }

    // Explicit embedded '=' padding parity check against single-shot QByteArray::fromBase64.
    const std::vector<QByteArray> embeddedPadCases{
        "YQ==Yg==",
        "YQ==\r\nYg==",
        "AAAA==\r\nBBBB=",
        "TQ==\t\nYQ==\r\nbg==",
        QByteArray(1'048'574, 'A') + "==" + QByteArray(10, 'B') + "==",
    };
    for (const QByteArray &sample : embeddedPadCases) {
        CHECK(MhtArchive::decodeBase64(sample) == QByteArray::fromBase64(sample));
    }
}

TEST_CASE("MhtArchive rejects malformed MIME, invalid boundaries, and limit violations",
          "[mht][archive][errors]") {
    auto expectCode = [](auto &&fn, ArchiveError expected) {
        try {
            fn();
            FAIL("expected MhtError");
        } catch (const MhtError &err) {
            CHECK(err.code() == expected);
        }
    };

    expectCode([] { static_cast<void>(MhtArchive::parse("")); }, ArchiveError::NotMultipart);
    expectCode(
        [] { static_cast<void>(MhtArchive::parse("Content-Type: text/plain\r\n\r\nhello")); },
        ArchiveError::NotMultipart);
    expectCode(
        [] { static_cast<void>(MhtArchive::parse("Content-Type: multipart/related\r\n\r\nbody")); },
        ArchiveError::NoBoundary);
    expectCode(
        [] {
            static_cast<void>(
                MhtArchive::parse("Content-Type: multipart/related; boundary=\"\"\r\n\r\nbody"));
        },
        ArchiveError::NoBoundary);

    // Invalid / colliding explicit boundary.
    expectCode(
        [] {
            static_cast<void>(MhtArchive::build(
                {Part{.path = QStringLiteral("a.txt"), .contentType = "text/plain", .body = "hi"}},
                ""));
        },
        ArchiveError::InvalidBoundary);
    expectCode(
        [] {
            static_cast<void>(MhtArchive::build(
                {Part{.path = QStringLiteral("a.txt"), .contentType = "text/plain", .body = "hi"}},
                QByteArray(71, 'x')));
        },
        ArchiveError::InvalidBoundary);
    expectCode(
        [] {
            static_cast<void>(MhtArchive::build(
                {Part{.path = QStringLiteral("x--COLLIDE.txt"),
                      .contentType = "text/plain",
                      .body = "hi"}},
                "COLLIDE"));
        },
        ArchiveError::InvalidBoundary);

    // Limits: archive size, part count, header size.
    const QByteArray smallDoc = MhtArchive::build(
        {Part{.path = QStringLiteral("a.txt"), .contentType = "text/plain", .body = "hello"},
         Part{.path = QStringLiteral("b.txt"), .contentType = "text/plain", .body = "world"}});
    expectCode(
        [&] {
            static_cast<void>(MhtArchive::parse(
                smallDoc, Limits{.maxArchiveBytes = static_cast<std::size_t>(smallDoc.size() - 1)}));
        },
        ArchiveError::LimitExceeded);
    expectCode(
        [&] {
            static_cast<void>(MhtArchive::parse(smallDoc, Limits{.maxPartCount = 1U}));
        },
        ArchiveError::LimitExceeded);
    expectCode(
        [&] {
            static_cast<void>(MhtArchive::parse(smallDoc, Limits{.maxHeaderBytes = 16U}));
        },
        ArchiveError::LimitExceeded);
}

TEST_CASE("MhtArchive honors std::stop_token cancellation in parse and build",
          "[mht][archive][cancel]") {
    const QByteArray payload(2'200'000, 'Z'); // > 2 MiB to span multiple 1 MiB cancel-poll chunks
    const std::vector<Part> parts{
        Part{.path = QStringLiteral("big.bin"),
             .contentType = "application/octet-stream",
             .body = payload},
    };
    const QByteArray built = MhtArchive::build(parts);

    SECTION("build cancels on stop_token") {
        std::stop_source stopSource;
        stopSource.request_stop();
        try {
            static_cast<void>(MhtArchive::build(parts, Limits{}, stopSource.get_token()));
            FAIL("expected MhtError::Cancelled");
        } catch (const MhtError &err) {
            CHECK(err.code() == ArchiveError::Cancelled);
        }
    }

    SECTION("parse cancels on stop_token") {
        std::stop_source stopSource;
        stopSource.request_stop();
        try {
            static_cast<void>(MhtArchive::parse(built, Limits{}, stopSource.get_token()));
            FAIL("expected MhtError::Cancelled");
        } catch (const MhtError &err) {
            CHECK(err.code() == ArchiveError::Cancelled);
        }
    }

    SECTION("decodeBase64 and decodeQuotedPrintable cancel on stop_token") {
        std::stop_source stopSource;
        stopSource.request_stop();
        const QByteArray b64 = payload.toBase64();
        try {
            static_cast<void>(MhtArchive::decodeBase64(b64, stopSource.get_token()));
            FAIL("expected MhtError::Cancelled");
        } catch (const MhtError &err) {
            CHECK(err.code() == ArchiveError::Cancelled);
        }
        try {
            static_cast<void>(MhtArchive::decodeQuotedPrintable(payload, stopSource.get_token()));
            FAIL("expected MhtError::Cancelled");
        } catch (const MhtError &err) {
            CHECK(err.code() == ArchiveError::Cancelled);
        }
    }
}
