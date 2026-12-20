#include "mht_archive.hpp"

#include <QFileInfo>
#include <QStringConverter>
#include <QStringDecoder>
#include <QStringList>
#include <QUrl>
#include <QUuid>

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <optional>
#include <utility>

namespace mht {
namespace {

using Headers = std::map<QByteArray, QByteArray>;

struct RawMessage {
    Headers headers;
    QByteArray body;
};

constexpr std::size_t kMaxRfc2046BoundaryLength = 70U;
constexpr qsizetype kBase64LineColumns = 76;
constexpr std::size_t kRawBytesPerBase64Line = 57U; // 57 raw -> 76 base64 chars
constexpr std::size_t kEncodedBytesPerBase64Line = 78U; // 76 base64 chars + "\r\n"
// Exact multiple of both 3 raw bytes (padding-free base64) and 57 raw bytes (76-col wrap).
constexpr qsizetype kBase64EncodeChunkRawBytes = 57 * 18'400; // 1,048,800 bytes (~1 MiB)
constexpr qsizetype kBase64DecodeChunkChars = 4 * 262'144;    // 1,048,576 valid chars (1 MiB)
constexpr qsizetype kCancelPollBytes = 1 << 20;               // 1 MiB

void checkCancelled(const std::stop_token &stop) {
    if (stop.stop_requested()) {
        throw MhtError(ArchiveError::Cancelled, "operation cancelled");
    }
}

bool isBase64DataChar(char ch) noexcept {
    const auto c = static_cast<unsigned char>(ch);
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '+' || c == '/';
}

QByteArray trimTrailingLinearWhitespace(QByteArray line) {
    while (!line.isEmpty() && (line.back() == ' ' || line.back() == '\t')) {
        line.chop(1);
    }
    return line;
}

QString decodeUtf8OrLatin1(const QByteArray &bytes) {
    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::Stateless);
    QString decoded = decoder(bytes);
    if (!decoder.hasError()) {
        return decoded;
    }
    return QString::fromLatin1(bytes);
}

bool isControlChar(QChar ch) noexcept {
    const ushort code = ch.unicode();
    return code < 0x20U || code == 0x7FU;
}

bool hasControlChar(const QString &text) noexcept {
    return std::ranges::any_of(text, isControlChar);
}

QString stripControlChars(const QString &text) {
    QString clean;
    clean.reserve(text.size());
    for (const QChar ch : text) {
        if (!isControlChar(ch)) {
            clean.append(ch);
        }
    }
    return clean;
}

bool isDrivePrefixSegment(const QString &segment) noexcept {
    return segment.size() == 2 && segment[0].unicode() < 0x80U &&
           std::isalpha(static_cast<unsigned char>(segment[0].toLatin1())) != 0 &&
           segment[1] == u':';
}

QString stripLeadingDrivePrefix(QString segment) {
    if (segment.size() >= 2 && segment[0].unicode() < 0x80U &&
        std::isalpha(static_cast<unsigned char>(segment[0].toLatin1())) != 0 &&
        segment[1] == u':') {
        segment.remove(0, 2);
    }
    return segment;
}

QString defaultNameForType(const QByteArray &type) {
    const std::map<QByteArray, QString> names{
        {"text/html", QStringLiteral("index.html")},
        {"text/css", QStringLiteral("style.css")},
        {"image/png", QStringLiteral("image.png")},
        {"image/jpeg", QStringLiteral("image.jpg")},
        {"application/javascript", QStringLiteral("script.js")},
        {"text/javascript", QStringLiteral("script.js")},
    };
    const auto found = names.find(type.toLower());
    return found == names.end() ? QStringLiteral("part") : found->second;
}

struct HeaderSplit {
    qsizetype headerEnd = -1;
    qsizetype bodyStart = -1;
};

HeaderSplit findHeaderBodyBoundary(const QByteArray &bytes) noexcept {
    const qsizetype crlfBlank = bytes.indexOf("\r\n\r\n");
    const qsizetype lfBlank = bytes.indexOf("\n\n");
    if (crlfBlank < 0 && lfBlank < 0) {
        return {};
    }
    if (crlfBlank >= 0 && (lfBlank < 0 || crlfBlank < lfBlank)) {
        return {.headerEnd = crlfBlank, .bodyStart = crlfBlank + 4};
    }
    return {.headerEnd = lfBlank, .bodyStart = lfBlank + 2};
}

RawMessage splitHeaders(const QByteArray &bytes, std::size_t maxHeaderBytes) {
    const HeaderSplit split = findHeaderBodyBoundary(bytes);
    if (split.headerEnd < 0) {
        if (std::cmp_greater(bytes.size(), maxHeaderBytes)) {
            throw MhtError(ArchiveError::LimitExceeded, "MIME headers exceed maximum size");
        }
        return {.headers = {}, .body = bytes};
    }
    if (std::cmp_greater(split.headerEnd, maxHeaderBytes)) {
        throw MhtError(ArchiveError::LimitExceeded, "MIME headers exceed maximum size");
    }

    RawMessage message{.headers = {}, .body = bytes.mid(split.bodyStart)};
    QByteArray headerBlock = bytes.first(split.headerEnd);
    headerBlock.replace("\r\n", "\n");

    QByteArray lastKey;
    for (const QByteArray &line : headerBlock.split('\n')) {
        if (line.startsWith(' ') || line.startsWith('\t')) {
            if (!lastKey.isEmpty()) {
                message.headers[lastKey].append(line.trimmed());
            }
            continue;
        }
        const qsizetype colon = line.indexOf(':');
        if (colon < 0) {
            continue;
        }
        lastKey = line.first(colon).trimmed().toLower();
        message.headers[lastKey] = line.mid(colon + 1).trimmed();
    }
    return message;
}

QByteArray extractBoundary(const QByteArray &contentTypeHeader) {
    const QByteArray prefix("boundary=");
    for (const QByteArray &piece : contentTypeHeader.split(';')) {
        const QByteArray parameter = piece.trimmed();
        if (!parameter.toLower().startsWith(prefix)) {
            continue;
        }
        QByteArray value = parameter.mid(prefix.size()).trimmed();
        if (value.size() >= 2 && value.startsWith('"') && value.endsWith('"')) {
            value = value.mid(1, value.size() - 2);
        }
        if (!value.isEmpty()) {
            return value;
        }
    }
    throw MhtError(ArchiveError::NoBoundary, "has no MIME boundary");
}

bool isValidBoundaryToken(const QByteArray &boundary) noexcept {
    if (boundary.isEmpty() || std::cmp_greater(boundary.size(), kMaxRfc2046BoundaryLength)) {
        return false;
    }
    for (const char ch : boundary) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20U || c >= 0x7FU || c == '"') {
            return false;
        }
    }
    return boundary.back() != ' ';
}

bool boundaryCollidesWithHeaders(const QByteArray &boundary, const std::vector<Part> &parts) {
    const QByteArray marker = QByteArray("--") + boundary;
    for (const Part &part : parts) {
        if (part.contentType.contains(marker) ||
            MhtArchive::encodeLocation(part.path).contains(marker)) {
            return true;
        }
    }
    return false;
}

bool isValidContentTypeToken(const QByteArray &type) noexcept {
    if (type.isEmpty()) {
        return false;
    }
    for (const char ch : type) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20U || c >= 0x7FU) {
            return false;
        }
    }
    return true;
}

Part decodePart(RawMessage message, std::set<QString> &usedLower, const std::stop_token &stop) {
    checkCancelled(stop);
    QByteArray type = message.headers["content-type"].split(';').first().trimmed().toLower();
    if (type.isEmpty()) {
        type = "text/plain";
    }
    const QByteArray location = message.headers.contains("content-location")
                                    ? message.headers["content-location"]
                                    : message.headers["content-id"];
    const QByteArray encoding = message.headers["content-transfer-encoding"].trimmed().toLower();
    if (encoding == "base64") {
        message.body = MhtArchive::decodeBase64(message.body, stop);
    } else if (encoding == "quoted-printable") {
        message.body = MhtArchive::decodeQuotedPrintable(message.body, stop);
    }
    const QString path = MhtArchive::uniquePath(MhtArchive::sanitizeLocation(location, type),
                                                usedLower);
    return Part{.path = path, .contentType = std::move(type), .body = std::move(message.body)};
}

std::optional<int> hexNibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
    }
    if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
    }
    return std::nullopt;
}

void appendWrappedBase64(QByteArray &out, const QByteArray &body, const std::stop_token &stop) {
    if (body.isEmpty()) {
        out.append("\r\n");
        return;
    }
    for (qsizetype offset = 0; offset < body.size(); offset += kBase64EncodeChunkRawBytes) {
        checkCancelled(stop);
        const qsizetype chunkLen = std::min(kBase64EncodeChunkRawBytes, body.size() - offset);
        const QByteArray encoded = QByteArray::fromRawData(body.constData() + offset, chunkLen)
                                       .toBase64();
        for (qsizetype col = 0; col < encoded.size(); col += kBase64LineColumns) {
            const qsizetype lineLen = std::min(kBase64LineColumns, encoded.size() - col);
            out.append(encoded.constData() + col, lineLen);
            out.append("\r\n");
        }
    }
}

} // namespace

MhtError::MhtError(ArchiveError code, std::string message)
    : std::runtime_error(std::move(message)), code_(code) {}

std::size_t MhtArchive::encodedBodySize(std::size_t rawBytes) noexcept {
    if (rawBytes == 0U) {
        return 2U; // "\r\n"
    }
    constexpr std::size_t kMaxSafeRaw = (std::numeric_limits<std::size_t>::max() / 4U) - 4U;
    if (rawBytes > kMaxSafeRaw) {
        return std::numeric_limits<std::size_t>::max();
    }
    const std::size_t b64Len = ((rawBytes + 2U) / 3U) * 4U;
    const std::size_t lines = (b64Len + static_cast<std::size_t>(kBase64LineColumns) - 1U) /
                              static_cast<std::size_t>(kBase64LineColumns);
    if (b64Len > std::numeric_limits<std::size_t>::max() - (lines * 2U)) {
        return std::numeric_limits<std::size_t>::max();
    }
    return b64Len + (lines * 2U);
}

std::size_t MhtArchive::encodedPartOverhead(std::size_t boundaryBytes,
                                            const QByteArray &contentType,
                                            const QByteArray &encodedLocation) noexcept {
    // "--" + boundary + "\r\n" (4 + boundary)
    // "Content-Type: " + ct + "\r\n" (16 + ct)
    // "Content-Transfer-Encoding: base64\r\n" (35)
    // "Content-Location: " + loc + "\r\n\r\n" (22 + loc)
    return 77U + boundaryBytes + static_cast<std::size_t>(contentType.size()) +
           static_cast<std::size_t>(encodedLocation.size());
}

std::size_t MhtArchive::documentFramingOverhead(std::size_t boundaryBytes,
                                                std::size_t rootEncodedLocationBytes,
                                                bool hasParts) noexcept {
    // "MIME-Version: 1.0\r\n" (19)
    // "Content-Type: multipart/related; boundary=\"" (43) + boundary + "\"\r\n" (3)
    // [optional] "Content-Location: " (18) + rootLoc + "\r\n" (2)
    // "\r\n" (2)
    // "--" (2) + boundary + "--\r\n" (4)
    const std::size_t base = 73U + (2U * boundaryBytes);
    return hasParts ? (base + 20U + rootEncodedLocationBytes) : base;
}

std::size_t MhtArchive::maxRawBytesForEncodedBudget(std::size_t encodedBudgetBytes) noexcept {
    if (encodedBudgetBytes < 6U) {
        return 0U;
    }
    const std::size_t fullLines = encodedBudgetBytes / kEncodedBytesPerBase64Line;
    const std::size_t remEncoded = encodedBudgetBytes % kEncodedBytesPerBase64Line;
    std::size_t raw = fullLines * kRawBytesPerBase64Line;
    if (remEncoded >= 6U) {
        const std::size_t extraGroups = (remEncoded - 2U) / 4U;
        raw += extraGroups * 3U;
    }
    return raw;
}

QByteArray MhtArchive::encodeLocation(const QString &path) {
    return QUrl::toPercentEncoding(path, "/");
}

QString MhtArchive::sanitizeLocation(const QByteArray &location, const QByteArray &contentType) {
    QString text = decodeUtf8OrLatin1(location).trimmed();
    if (text.size() >= 2 && text.startsWith(u'<') && text.endsWith(u'>')) {
        text = text.mid(1, text.size() - 2).trimmed();
    }

    // Extract path while still percent-encoded so literal '?'/'#' strip URL query/fragment,
    // whereas percent-encoded %3F / %23 from our writer survive single percent-decoding.
    QString encodedCandidate;
    const QUrl url(text, QUrl::TolerantMode);
    if (url.isValid() && !url.scheme().isEmpty()) {
        if (!url.host().isEmpty()) {
            encodedCandidate = url.path(QUrl::FullyEncoded);
        } else if (url.scheme().size() == 1 && url.scheme()[0].unicode() < 0x80U &&
                   std::isalpha(static_cast<unsigned char>(url.scheme()[0].toLatin1())) != 0) {
            // Windows drive prefix parsed as single-letter scheme (e.g. "C:/Windows/win.ini").
            encodedCandidate = url.path(QUrl::FullyEncoded);
        } else {
            encodedCandidate = url.path(QUrl::FullyEncoded);
        }
    } else {
        encodedCandidate = text.section(u'?', 0, 0).section(u'#', 0, 0);
    }

    // Single percent-decode, then decode UTF-8 with Latin-1 fallback.
    const QByteArray decodedBytes = QByteArray::fromPercentEncoding(encodedCandidate.toUtf8());
    QString candidate = decodeUtf8OrLatin1(decodedBytes);

    // Post-decode security filtering: strip NUL/control chars, normalize '\' -> '/'.
    candidate = stripControlChars(candidate);
    candidate.replace(u'\\', u'/');

    if (candidate.isEmpty() || candidate.endsWith(u'/')) {
        candidate += defaultNameForType(contentType);
    }

    QStringList safe;
    const QStringList rawSegments = candidate.split(u'/');
    for (qsizetype i = 0; i < rawSegments.size(); ++i) {
        QString segment = rawSegments[i];
        if (safe.isEmpty() && isDrivePrefixSegment(segment)) {
            continue;
        }
        if (safe.isEmpty()) {
            segment = stripLeadingDrivePrefix(std::move(segment));
        }
        if (segment.isEmpty() || segment == QStringLiteral(".") ||
            segment == QStringLiteral("..")) {
            continue;
        }
        safe.push_back(std::move(segment));
    }

    return safe.isEmpty() ? defaultNameForType(contentType) : safe.join(u'/');
}

QString MhtArchive::sanitizePackPath(const QString &pathInArchive, bool savePaths) {
    if (hasControlChar(pathInArchive)) {
        throw MhtError(ArchiveError::InvalidLocation, "invalid MIME location");
    }

    QString normalized = pathInArchive;
    normalized.replace(u'\\', u'/');

    QStringList safe;
    for (const QString &raw : normalized.split(u'/')) {
        QString segment = raw;
        if (safe.isEmpty() && isDrivePrefixSegment(segment)) {
            continue;
        }
        if (safe.isEmpty()) {
            segment = stripLeadingDrivePrefix(std::move(segment));
        }
        if (segment.isEmpty() || segment == QStringLiteral(".") ||
            segment == QStringLiteral("..")) {
            continue;
        }
        safe.push_back(std::move(segment));
    }

    if (safe.isEmpty()) {
        throw MhtError(ArchiveError::InvalidLocation, "invalid MIME location");
    }
    return savePaths ? safe.join(u'/') : safe.back();
}

QString MhtArchive::uniquePath(const QString &path, std::set<QString> &usedLower) {
    QString candidate = path;
    const qsizetype dot = path.lastIndexOf(u'.');
    const qsizetype slash = path.lastIndexOf(u'/');
    const bool hasSuffix = dot > slash + 1;
    const QString base = hasSuffix ? path.first(dot) : path;
    const QString suffix = hasSuffix ? path.mid(dot) : QString{};

    for (int counter = 2; usedLower.contains(candidate.toLower()); ++counter) {
        candidate = base + u'-' + QString::number(counter) + suffix;
    }
    usedLower.insert(candidate.toLower());
    return candidate;
}

QByteArray MhtArchive::contentTypeForFileName(const QString &fileName) {
    const std::map<QString, QByteArray> types{
        {QStringLiteral("html"), "text/html"},
        {QStringLiteral("htm"), "text/html"},
        {QStringLiteral("css"), "text/css"},
        {QStringLiteral("js"), "application/javascript"},
        {QStringLiteral("mjs"), "application/javascript"},
        {QStringLiteral("json"), "application/json"},
        {QStringLiteral("png"), "image/png"},
        {QStringLiteral("jpg"), "image/jpeg"},
        {QStringLiteral("jpeg"), "image/jpeg"},
        {QStringLiteral("gif"), "image/gif"},
        {QStringLiteral("webp"), "image/webp"},
        {QStringLiteral("svg"), "image/svg+xml"},
        {QStringLiteral("txt"), "text/plain"},
    };
    const auto found = types.find(QFileInfo(fileName).suffix().toLower());
    return found == types.end() ? QByteArray("application/octet-stream") : found->second;
}

QByteArray MhtArchive::decodeBase64(const QByteArray &encoded, std::stop_token stop) {
    checkCancelled(stop);
    QByteArray out;
    out.reserve((encoded.size() / 4) * 3);

    QByteArray filtered;
    filtered.reserve(std::min<qsizetype>(encoded.size(), kBase64DecodeChunkChars));

    const auto flushCompleteQuanta = [&]() {
        const qsizetype usable = (filtered.size() / 4) * 4;
        if (usable <= 0) {
            return;
        }
        out.append(QByteArray::fromBase64(QByteArray::fromRawData(filtered.constData(), usable)));
        const qsizetype rem = filtered.size() - usable;
        if (rem > 0) {
            filtered = filtered.mid(usable);
        } else {
            filtered.clear();
        }
    };

    for (qsizetype i = 0; i < encoded.size(); ++i) {
        if ((i & (kCancelPollBytes - 1)) == 0) {
            checkCancelled(stop);
        }
        const char ch = encoded[i];
        if (isBase64DataChar(ch)) {
            filtered.append(ch);
            if (filtered.size() >= kBase64DecodeChunkChars) {
                flushCompleteQuanta();
            }
        }
        // '=' and non-base64 bytes (whitespace/CRLF) are ignored identically to
        // Qt's QByteArray::fromBase64(Base64Encoding), which skips invalid chars and '='.
    }
    checkCancelled(stop);
    if (!filtered.isEmpty()) {
        out.append(QByteArray::fromBase64(filtered));
    }
    return out;
}

QByteArray MhtArchive::decodeQuotedPrintable(const QByteArray &encoded, std::stop_token stop) {
    checkCancelled(stop);
    QByteArray result;
    result.reserve(encoded.size());

    for (qsizetype index = 0; index < encoded.size(); ++index) {
        if ((index & (kCancelPollBytes - 1)) == 0) {
            checkCancelled(stop);
        }
        if (encoded[index] == '=') {
            // RFC 2045 §6.7 soft line break: '=' followed by optional spaces/tabs then CRLF or LF.
            qsizetype scan = index + 1;
            while (scan < encoded.size() && (encoded[scan] == ' ' || encoded[scan] == '\t')) {
                ++scan;
            }
            if (scan < encoded.size() && encoded[scan] == '\n') {
                index = scan;
                continue;
            }
            if (scan + 1 < encoded.size() && encoded[scan] == '\r' && encoded[scan + 1] == '\n') {
                index = scan + 1;
                continue;
            }
            if (index + 2 < encoded.size()) {
                const auto hi = hexNibble(encoded[index + 1]);
                const auto lo = hexNibble(encoded[index + 2]);
                if (hi && lo) {
                    result.append(static_cast<char>((*hi << 4) | *lo));
                    index += 2;
                    continue;
                }
            }
        }
        result.append(encoded[index]);
    }
    return result;
}

std::vector<Part> MhtArchive::parse(const QByteArray &document,
                                    const Limits &limits,
                                    std::stop_token stop) {
    checkCancelled(stop);
    if (std::cmp_greater(document.size(), limits.maxArchiveBytes)) {
        throw MhtError(ArchiveError::LimitExceeded, "archive exceeds maximum supported size");
    }

    const RawMessage message = splitHeaders(document, limits.maxHeaderBytes);
    const auto typeIt = message.headers.find("content-type");
    const QByteArray contentType = typeIt == message.headers.end() ? QByteArray{} : typeIt->second;
    if (!contentType.toLower().contains("multipart/")) {
        throw MhtError(ArchiveError::NotMultipart, "is not an MHTML document");
    }
    const QByteArray boundary = extractBoundary(contentType);
    const QByteArray marker = QByteArray("--") + boundary;
    const QByteArray closeMarker = marker + "--";

    std::vector<Part> result;
    std::set<QString> usedLower;

    const QByteArray &body = message.body;
    bool insidePart = false;
    qsizetype partStart = 0;
    qsizetype prevLineBreakStart = 0;

    qsizetype pos = 0;
    while (pos <= body.size()) {
        checkCancelled(stop);
        const qsizetype lfPos = body.indexOf('\n', pos);
        const bool hasNewline = lfPos >= 0;
        const qsizetype nextPos = hasNewline ? (lfPos + 1) : (body.size() + 1);
        qsizetype lineEnd = hasNewline ? lfPos : body.size();
        const bool hasCr = lineEnd > pos && body[lineEnd - 1] == '\r';
        if (hasCr) {
            --lineEnd;
        }

        const QByteArray trimmedLine = trimTrailingLinearWhitespace(
            body.mid(pos, lineEnd - pos));
        const bool isBoundary = (trimmedLine == marker);
        const bool isClose = (trimmedLine == closeMarker);

        if (isBoundary || isClose) {
            if (insidePart) {
                // RFC 2046 §5.1.1: the single line break preceding a boundary belongs to the
                // boundary delimiter, never to the extracted part payload.
                const qsizetype sliceEnd = std::max(partStart, prevLineBreakStart);
                if (sliceEnd > partStart) {
                    RawMessage partMsg = splitHeaders(body.mid(partStart, sliceEnd - partStart),
                                                      limits.maxHeaderBytes);
                    if (!partMsg.headers.empty()) {
                        if (result.size() >= limits.maxPartCount) {
                            throw MhtError(ArchiveError::LimitExceeded,
                                           "archive exceeds maximum part count");
                        }
                        result.push_back(decodePart(std::move(partMsg), usedLower, stop));
                    }
                }
            }
            if (isClose) {
                break;
            }
            insidePart = true;
            partStart = hasNewline ? (lfPos + 1) : body.size();
            prevLineBreakStart = partStart;
        } else if (insidePart) {
            prevLineBreakStart = lineEnd;
        }

        if (!hasNewline) {
            break;
        }
        pos = nextPos;
    }

    return result;
}

QByteArray MhtArchive::makeBoundary(const std::vector<Part> &parts) {
    for (int attempt = 0; attempt < 32; ++attempt) {
        const QByteArray candidate =
            QByteArray("----=_tc4linux_") + QUuid::createUuid().toByteArray(QUuid::Id128);
        if (!boundaryCollidesWithHeaders(candidate, parts)) {
            return candidate;
        }
    }
    throw MhtError(ArchiveError::InvalidBoundary, "could not generate collision-free boundary");
}

QByteArray MhtArchive::build(std::vector<Part> parts,
                             const Limits &limits,
                             std::stop_token stop) {
    const QByteArray boundary = makeBoundary(parts);
    return build(std::move(parts), boundary, limits, std::move(stop));
}

QByteArray MhtArchive::build(std::vector<Part> parts,
                             const QByteArray &boundary,
                             const Limits &limits,
                             std::stop_token stop) {
    checkCancelled(stop);
    if (parts.size() > limits.maxPartCount) {
        throw MhtError(ArchiveError::LimitExceeded, "archive exceeds maximum part count");
    }
    if (!isValidBoundaryToken(boundary) || boundaryCollidesWithHeaders(boundary, parts)) {
        throw MhtError(ArchiveError::InvalidBoundary, "invalid or colliding MIME boundary");
    }

    // RFC 2557 multipart/related convention: place the root HTML document first.
    std::ranges::stable_sort(parts, [](const Part &left, const Part &right) {
        const bool leftRoot = left.contentType.toLower() == "text/html";
        const bool rightRoot = right.contentType.toLower() == "text/html";
        return leftRoot != rightRoot ? leftRoot : left.path < right.path;
    });

    const auto boundaryLen = static_cast<std::size_t>(boundary.size());
    std::vector<QByteArray> encodedLocations;
    encodedLocations.reserve(parts.size());

    std::size_t projected = 0U;
    for (const Part &part : parts) {
        checkCancelled(stop);
        if (hasControlChar(part.path) || part.path.isEmpty()) {
            throw MhtError(ArchiveError::InvalidLocation, "invalid MIME location");
        }
        if (!isValidContentTypeToken(part.contentType)) {
            throw MhtError(ArchiveError::InvalidLocation, "invalid MIME content type");
        }
        QByteArray loc = encodeLocation(part.path);
        const std::size_t partHeader = encodedPartOverhead(boundaryLen, part.contentType, loc);
        const std::size_t partBody = encodedBodySize(static_cast<std::size_t>(part.body.size()));
        if (partHeader > limits.maxArchiveBytes || partBody > limits.maxArchiveBytes ||
            projected > limits.maxArchiveBytes - partHeader ||
            projected + partHeader > limits.maxArchiveBytes - partBody) {
            throw MhtError(ArchiveError::LimitExceeded,
                           "packed archive exceeds maximum supported size");
        }
        projected += partHeader + partBody;
        encodedLocations.push_back(std::move(loc));
    }

    const std::size_t rootLocLen =
        encodedLocations.empty() ? 0U : static_cast<std::size_t>(encodedLocations.front().size());
    const std::size_t framing =
        documentFramingOverhead(boundaryLen, rootLocLen, !encodedLocations.empty());
    if (framing > limits.maxArchiveBytes || projected > limits.maxArchiveBytes - framing) {
        throw MhtError(ArchiveError::LimitExceeded,
                       "packed archive exceeds maximum supported size");
    }
    const std::size_t totalBytes = framing + projected;

    QByteArray document;
    document.reserve(static_cast<qsizetype>(totalBytes));
    document.append("MIME-Version: 1.0\r\nContent-Type: multipart/related; boundary=\"");
    document.append(boundary);
    document.append("\"\r\n");
    if (!encodedLocations.empty()) {
        document.append("Content-Location: ");
        document.append(encodedLocations.front());
        document.append("\r\n");
    }
    document.append("\r\n");

    const QByteArray marker = QByteArray("--") + boundary;
    const bool checkEncodedBodyCollision = !boundary.contains('-') && !boundary.contains('_');

    for (std::size_t i = 0; i < parts.size(); ++i) {
        checkCancelled(stop);
        const Part &part = parts[i];
        document.append("--");
        document.append(boundary);
        document.append("\r\nContent-Type: ");
        document.append(part.contentType);
        document.append("\r\nContent-Transfer-Encoding: base64\r\nContent-Location: ");
        document.append(encodedLocations[i]);
        document.append("\r\n\r\n");

        const qsizetype bodyStart = document.size();
        appendWrappedBase64(document, part.body, stop);
        if (checkEncodedBodyCollision &&
            QByteArray::fromRawData(document.constData() + bodyStart,
                                    document.size() - bodyStart)
                .contains(marker)) {
            throw MhtError(ArchiveError::InvalidBoundary, "MIME boundary collides with part body");
        }
    }

    document.append("--");
    document.append(boundary);
    document.append("--\r\n");
    return document;
}

} // namespace mht
