#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>
#include <array>
#include <cstdint>
#include <deque>
#include <mutex>

namespace webclip {

struct ImageFingerprint {
    static constexpr int kGridDim = 16;
    static constexpr int kGridBytes = kGridDim * kGridDim * 3;

    QString rawHash;
    int width = 0;
    int height = 0;
    bool hasPixels = false;
    std::array<uint8_t, kGridBytes> rgbGrid{};

    static QString computeRawHash(const QByteArray& data);
    static QImage decodeNormalizedImage(const QByteArray& bytes);
    static ImageFingerprint fromImage(const QImage& img, const QString& rawHash = QString());
    static ImageFingerprint fromBytes(const QByteArray& bytes, const QString& rawHash = QString());

    bool isValid() const;
    bool matches(const ImageFingerprint& other) const;
    QString summaryKey() const;
};

class ImageEchoGuard {
public:
    static constexpr size_t kMaxRecentEntries = 32;
    static constexpr int kMaxPushesPerWindow = 3;
    static constexpr int64_t kLoopWindowMs = 60000;

    void recordKnown(const ImageFingerprint& fp);
    bool isKnownEcho(const ImageFingerprint& fp) const;
    bool tryBeginOutgoingPush(const ImageFingerprint& fp, int64_t nowMs, bool& loopTripped);
    void clearKnown();

private:
    struct PushRecord {
        ImageFingerprint fp;
        int64_t timestampMs = 0;
    };

    mutable std::mutex mutex_;
    std::deque<ImageFingerprint> recent_;
    std::deque<PushRecord> pushHistory_;
};

}
