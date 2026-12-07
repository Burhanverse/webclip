#include "image_echo_guard.hpp"

#include <QBuffer>
#include <QImageReader>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace webclip {

QString ImageFingerprint::computeRawHash(const QByteArray& data) {
    const int64_t len = data.size();
    if (len == 0) {
        return QString();
    }
    uint64_t hash = 14695981039346656037ULL;
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(data.constData());

    if (len > 65536) {
        const int64_t headLen = 8192;
        for (int64_t i = 0; i < headLen; i += 8) {
            uint64_t w;
            std::memcpy(&w, ptr + i, 8);
            hash ^= w;
            hash *= 1099511628211ULL;
        }
        const int64_t tailStart = len - 8192;
        for (int64_t i = tailStart; i + 8 <= len; i += 8) {
            uint64_t w;
            std::memcpy(&w, ptr + i, 8);
            hash ^= w;
            hash *= 1099511628211ULL;
        }
        const int64_t midSpan = tailStart - headLen;
        if (midSpan > 0) {
            const int64_t step = std::max<int64_t>(8, (midSpan / 1024) & ~7ULL);
            for (int64_t i = headLen; i + 8 <= tailStart; i += step) {
                uint64_t w;
                std::memcpy(&w, ptr + i, 8);
                hash ^= w;
                hash *= 1099511628211ULL;
            }
        }
    } else {
        int64_t i = 0;
        for (; i + 8 <= len; i += 8) {
            uint64_t w;
            std::memcpy(&w, ptr + i, 8);
            hash ^= w;
            hash *= 1099511628211ULL;
        }
        for (; i < len; ++i) {
            hash ^= ptr[i];
            hash *= 1099511628211ULL;
        }
    }
    return QString::number(hash, 16) + QLatin1Char('-') + QString::number(len);
}

QImage ImageFingerprint::decodeNormalizedImage(const QByteArray& bytes) {
    if (bytes.isEmpty()) {
        return QImage();
    }
    QImageReader reader;
    reader.setAutoTransform(true);
    QBuffer buf;
    buf.setBuffer(const_cast<QByteArray*>(&bytes));
    buf.open(QIODevice::ReadOnly);
    reader.setDevice(&buf);
    return reader.read();
}

ImageFingerprint ImageFingerprint::fromImage(const QImage& img, const QString& rawHash) {
    ImageFingerprint fp;
    fp.rawHash = rawHash;
    if (img.isNull() || img.width() <= 0 || img.height() <= 0) {
        return fp;
    }

    constexpr int kMaxSampleDim = 256;
    QSize target = img.size();
    if (target.width() > kMaxSampleDim || target.height() > kMaxSampleDim) {
        target.scale(kMaxSampleDim, kMaxSampleDim, Qt::KeepAspectRatio);
    }
    if (target.width() <= 0) target.setWidth(1);
    if (target.height() <= 0) target.setHeight(1);

    const QImage sampled = (target == img.size())
        ? img
        : img.scaled(target, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    const QImage rgba = sampled.convertToFormat(QImage::Format_RGBA8888);
    if (rgba.isNull() || rgba.width() <= 0 || rgba.height() <= 0) {
        return fp;
    }

    const int sw = rgba.width();
    const int sh = rgba.height();
    std::array<uint64_t, kGridDim * kGridDim> sumR{};
    std::array<uint64_t, kGridDim * kGridDim> sumG{};
    std::array<uint64_t, kGridDim * kGridDim> sumB{};
    std::array<uint64_t, kGridDim * kGridDim> counts{};

    for (int y = 0; y < sh; ++y) {
        const int gy = std::min(kGridDim - 1, (y * kGridDim) / sh);
        const uint8_t* row = rgba.constScanLine(y);
        for (int x = 0; x < sw; ++x) {
            const int gx = std::min(kGridDim - 1, (x * kGridDim) / sw);
            const int cell = gy * kGridDim + gx;
            const uint8_t* px = row + x * 4;
            const int a = px[3];
            const int invA = 255 - a;
            const int r = (px[0] * a + 255 * invA + 127) / 255;
            const int g = (px[1] * a + 255 * invA + 127) / 255;
            const int b = (px[2] * a + 255 * invA + 127) / 255;
            sumR[cell] += static_cast<uint64_t>(r);
            sumG[cell] += static_cast<uint64_t>(g);
            sumB[cell] += static_cast<uint64_t>(b);
            counts[cell] += 1;
        }
    }

    for (int cell = 0; cell < kGridDim * kGridDim; ++cell) {
        const uint64_t c = counts[cell];
        if (c > 0) {
            fp.rgbGrid[cell * 3 + 0] = static_cast<uint8_t>((sumR[cell] + c / 2) / c);
            fp.rgbGrid[cell * 3 + 1] = static_cast<uint8_t>((sumG[cell] + c / 2) / c);
            fp.rgbGrid[cell * 3 + 2] = static_cast<uint8_t>((sumB[cell] + c / 2) / c);
        }
    }

    fp.width = img.width();
    fp.height = img.height();
    fp.hasPixels = true;
    return fp;
}

ImageFingerprint ImageFingerprint::fromBytes(const QByteArray& bytes, const QString& rawHash) {
    QString effectiveRaw = rawHash.isEmpty() ? computeRawHash(bytes) : rawHash;
    QImage img = decodeNormalizedImage(bytes);
    return fromImage(img, effectiveRaw);
}

bool ImageFingerprint::isValid() const {
    return !rawHash.isEmpty() || hasPixels;
}

bool ImageFingerprint::matches(const ImageFingerprint& other) const {
    if (!rawHash.isEmpty() && rawHash == other.rawHash) {
        return true;
    }
    if (!hasPixels || !other.hasPixels || width <= 0 || height <= 0 || other.width <= 0 || other.height <= 0) {
        return false;
    }
    const int64_t lhs = static_cast<int64_t>(width) * static_cast<int64_t>(other.height);
    const int64_t rhs = static_cast<int64_t>(other.width) * static_cast<int64_t>(height);
    const int64_t maxArea = std::max(lhs, rhs);
    if (std::abs(lhs - rhs) * 50 > maxArea) {
        return false;
    }

    int64_t sumDiff = 0;
    int maxDiff = 0;
    int64_t sumYDiff = 0;
    int maxYDiff = 0;
    for (int cell = 0; cell < kGridDim * kGridDim; ++cell) {
        const int r1 = rgbGrid[cell * 3 + 0];
        const int g1 = rgbGrid[cell * 3 + 1];
        const int b1 = rgbGrid[cell * 3 + 2];
        const int r2 = other.rgbGrid[cell * 3 + 0];
        const int g2 = other.rgbGrid[cell * 3 + 1];
        const int b2 = other.rgbGrid[cell * 3 + 2];
        const int dr = std::abs(r1 - r2);
        const int dg = std::abs(g1 - g2);
        const int db = std::abs(b1 - b2);
        sumDiff += dr + dg + db;
        maxDiff = std::max({maxDiff, dr, dg, db});
        const int y1 = (77 * r1 + 150 * g1 + 29 * b1) >> 8;
        const int y2 = (77 * r2 + 150 * g2 + 29 * b2) >> 8;
        const int dy = std::abs(y1 - y2);
        sumYDiff += dy;
        if (dy > maxYDiff) {
            maxYDiff = dy;
        }
    }
    return (sumYDiff <= kGridDim * kGridDim * 3) && (maxYDiff <= 16)
        && (sumDiff <= kGridBytes * 5) && (maxDiff <= 36);
}

QString ImageFingerprint::summaryKey() const {
    if (hasPixels) {
        uint64_t hash = 14695981039346656037ULL;
        hash ^= static_cast<uint64_t>(width);
        hash *= 1099511628211ULL;
        hash ^= static_cast<uint64_t>(height);
        hash *= 1099511628211ULL;
        for (int i = 0; i < kGridBytes; ++i) {
            hash ^= static_cast<uint64_t>(rgbGrid[i] >> 4);
            hash *= 1099511628211ULL;
        }
        return QStringLiteral("px:") + QString::number(width) + QLatin1Char('x')
            + QString::number(height) + QLatin1Char('-') + QString::number(hash, 16);
    }
    if (!rawHash.isEmpty()) {
        return QStringLiteral("raw:") + rawHash;
    }
    return QString();
}

void ImageEchoGuard::recordKnown(const ImageFingerprint& fp) {
    if (!fp.isValid()) {
        return;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    for (auto it = recent_.begin(); it != recent_.end(); ++it) {
        if (it->matches(fp)) {
            recent_.erase(it);
            break;
        }
    }
    recent_.push_back(fp);
    while (recent_.size() > kMaxRecentEntries) {
        recent_.pop_front();
    }
}

bool ImageEchoGuard::isKnownEcho(const ImageFingerprint& fp) const {
    if (!fp.isValid()) {
        return false;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    for (const auto& known : recent_) {
        if (known.matches(fp)) {
            return true;
        }
    }
    return false;
}

bool ImageEchoGuard::tryBeginOutgoingPush(const ImageFingerprint& fp, int64_t nowMs, bool& loopTripped) {
    loopTripped = false;
    if (!fp.isValid()) {
        return true;
    }
    std::lock_guard<std::mutex> guard(mutex_);
    while (!pushHistory_.empty() && (nowMs - pushHistory_.front().timestampMs) > kLoopWindowMs) {
        pushHistory_.pop_front();
    }
    int count = 0;
    for (const auto& entry : pushHistory_) {
        if (entry.fp.matches(fp)) {
            ++count;
        }
    }
    if (count >= kMaxPushesPerWindow) {
        loopTripped = true;
        return false;
    }
    pushHistory_.push_back({fp, nowMs});
    for (auto it = recent_.begin(); it != recent_.end(); ++it) {
        if (it->matches(fp)) {
            recent_.erase(it);
            break;
        }
    }
    recent_.push_back(fp);
    while (recent_.size() > kMaxRecentEntries) {
        recent_.pop_front();
    }
    return true;
}

void ImageEchoGuard::clearKnown() {
    std::lock_guard<std::mutex> guard(mutex_);
    recent_.clear();
}

}
