#pragma once

#include <QByteArray>
#include <QString>

#include <cstddef>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

namespace mht {

// One part of an MHTML (RFC 2557) multipart/related archive.
struct Part {
    QString path;           // Safe relative path (e.g. "images/logo.png")
    QByteArray contentType; // Lowercased MIME media type without parameters (e.g. "image/png")
    QByteArray body;        // Decoded payload bytes

    friend bool operator==(const Part &, const Part &) = default;
};

enum class ArchiveError : std::uint8_t {
    NotMultipart,
    NoBoundary,
    InvalidBoundary,
    InvalidLocation,
    LimitExceeded,
    Cancelled,
};

class MhtError : public std::runtime_error {
  public:
    MhtError(ArchiveError code, std::string message);

    [[nodiscard]] ArchiveError code() const noexcept { return code_; }

  private:
    ArchiveError code_;
};

// Resource caps protecting archive parsing and packing against exhaustion.
struct Limits {
    std::size_t maxArchiveBytes = std::size_t{256} << 20U; // 256 MiB
    std::size_t maxPartCount = 10'000U;
    std::size_t maxHeaderBytes = std::size_t{256} << 10U; // 256 KiB
};

// Pure Qt6::Core + C++23 MHTML parser and writer with zero third-party or SDK dependencies.
class MhtArchive {
  public:
    static constexpr std::size_t kGeneratedBoundaryBytes = 47U; // "----=_tc4linux_" (15) + 32 hex

    // Parses an MHTML document into decoded parts with sanitized relative paths.
    // Polls `stop` per part and roughly every 1 MiB during base64 / quoted-printable decoding.
    [[nodiscard]] static std::vector<Part> parse(const QByteArray &document,
                                                 const Limits &limits = {},
                                                 std::stop_token stop = {});

    // Generates a collision-free MIME boundary token (<= 70 ASCII chars per RFC 2046).
    [[nodiscard]] static QByteArray makeBoundary(const std::vector<Part> &parts = {});

    // Builds an MHTML multipart/related document with the first text/html part placed first.
    // Polls `stop` per part and roughly every 1 MiB during base64 encoding.
    [[nodiscard]] static QByteArray build(std::vector<Part> parts,
                                          const Limits &limits = {},
                                          std::stop_token stop = {});
    [[nodiscard]] static QByteArray build(std::vector<Part> parts,
                                          const QByteArray &boundary,
                                          const Limits &limits = {},
                                          std::stop_token stop = {});

    // Exact encoded output byte projections used to keep pack budgets within maxArchiveBytes.
    [[nodiscard]] static std::size_t encodedBodySize(std::size_t rawBytes) noexcept;
    [[nodiscard]] static std::size_t encodedPartOverhead(std::size_t boundaryBytes,
                                                         const QByteArray &contentType,
                                                         const QByteArray &encodedLocation) noexcept;
    [[nodiscard]] static std::size_t
    documentFramingOverhead(std::size_t boundaryBytes,
                            std::size_t rootEncodedLocationBytes,
                            bool hasParts) noexcept;
    [[nodiscard]] static std::size_t
    maxRawBytesForEncodedBudget(std::size_t encodedBudgetBytes) noexcept;

    // MIME location encoding, sanitization, deduplication, and content-transfer decoders.
    [[nodiscard]] static QByteArray encodeLocation(const QString &path);
    [[nodiscard]] static QString sanitizeLocation(const QByteArray &location,
                                                  const QByteArray &contentType);
    [[nodiscard]] static QString sanitizePackPath(const QString &pathInArchive, bool savePaths);
    [[nodiscard]] static QString uniquePath(const QString &path, std::set<QString> &usedLower);
    [[nodiscard]] static QByteArray contentTypeForFileName(const QString &fileName);
    [[nodiscard]] static QByteArray decodeBase64(const QByteArray &encoded,
                                                 std::stop_token stop = {});
    [[nodiscard]] static QByteArray decodeQuotedPrintable(const QByteArray &encoded,
                                                          std::stop_token stop = {});
};

} // namespace mht
