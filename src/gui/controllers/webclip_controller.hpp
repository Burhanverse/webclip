#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QColor>
#include <QTimer>
#include <QThread>
#include <QSettings>
#include <QClipboard>
#include <QGuiApplication>
#include <QProcess>
#include <QStandardPaths>
#include <QCryptographicHash>
#include <QImage>
#include <QSet>
#include <memory>
#include <atomic>
#include <mutex>
#include <deque>
#include <unordered_set>
#include <unordered_map>
#include "../models/clipboard_history_model.hpp"
#include "../theme/matugen_watcher.hpp"
#include "../../clipboard/clipboard.hpp"
#include "../../net/http_client.hpp"
#include "../../net/file_download_manager.hpp"
#include "../../net/file_upload_manager.hpp"
#include "../../version.hpp"

namespace webclip {

class WebClipController : public QObject {
    Q_OBJECT

    Q_PROPERTY(bool connected READ connected NOTIFY connectedChanged)
    Q_PROPERTY(bool connecting READ connecting NOTIFY connectingChanged)
    Q_PROPERTY(QString host READ host WRITE setHost NOTIFY hostChanged)
    Q_PROPERTY(int port READ port WRITE setPort NOTIFY portChanged)
    Q_PROPERTY(QString code READ code WRITE setCode NOTIFY codeChanged)
    Q_PROPERTY(bool useHttps READ useHttps WRITE setUseHttps NOTIFY useHttpsChanged)
    Q_PROPERTY(bool insecure READ insecure WRITE setInsecure NOTIFY insecureChanged)
    Q_PROPERTY(bool autoConnect READ autoConnect WRITE setAutoConnect NOTIFY autoConnectChanged)
    Q_PROPERTY(bool autoSync READ autoSync WRITE setAutoSync NOTIFY autoSyncChanged)
    Q_PROPERTY(bool askReceiveFiles READ askReceiveFiles WRITE setAskReceiveFiles NOTIFY askReceiveFilesChanged)
    Q_PROPERTY(double pollInterval READ pollInterval WRITE setPollInterval NOTIFY pollIntervalChanged)
    Q_PROPERTY(QString clipboardBackend READ clipboardBackend CONSTANT)
    Q_PROPERTY(int themeMode READ themeMode WRITE setThemeMode NOTIFY themeModeChanged)
    Q_PROPERTY(QString accentPreset READ accentPreset WRITE setAccentPreset NOTIFY accentPresetChanged)
    Q_PROPERTY(QColor customColor READ customColor WRITE setCustomColor NOTIFY customColorChanged)
    Q_PROPERTY(double displayScale READ displayScale WRITE setDisplayScale NOTIFY displayScaleChanged)
    Q_PROPERTY(bool scanningLan READ scanningLan NOTIFY scanningLanChanged)
    Q_PROPERTY(QString downloadDirectory READ downloadDirectory WRITE setDownloadDirectory NOTIFY downloadDirectoryChanged)
    Q_PROPERTY(ClipboardHistoryModel* clipModel READ clipModel CONSTANT)
    Q_PROPERTY(QString appVersion READ appVersion CONSTANT)
    Q_PROPERTY(QString qtVersion READ qtVersion CONSTANT)

public:
    explicit WebClipController(QObject* parent = nullptr);
    ~WebClipController() override;

    bool connected() const { return connected_; }
    bool connecting() const { return connecting_; }
    QString host() const { return host_; }
    int port() const { return port_; }
    QString code() const { return code_; }
    QStringList knownHosts() const { return knownHosts_; }
    bool useHttps() const { return useHttps_; }
    bool insecure() const { return insecure_; }
    bool autoConnect() const { return autoConnect_; }
    bool autoSync() const { return autoSync_; }
    bool askReceiveFiles() const { return askReceiveFiles_; }
    double pollInterval() const { return pollInterval_; }
    QString clipboardBackend() const;
    int themeMode() const { return themeMode_; }
    QString accentPreset() const { return accentPreset_; }
    QColor customColor() const { return customColor_; }
    double displayScale() const { return displayScale_; }
    QString matugenThemePath() const;
    bool matugenAutoReload() const;
    MatugenWatcher* matugenWatcher() { return &matugenWatcher_; }
    bool scanningLan() const { return scanningLan_; }
    QString downloadDirectory() const;
    bool restartRequested() const { return restartRequested_; }
    bool debugLogging() const { return debugLogging_; }
    ClipboardHistoryModel* clipModel() { return &clipModel_; }
    QString appVersion() const { return QString::fromUtf8(VERSION_STRING.data(), VERSION_STRING.size()); }
    QString qtVersion() const { return QString::fromLatin1(qVersion()); }

    Q_INVOKABLE void openUrl(const QString& urlStr);

    void setHost(const QString& host);
    void setPort(int port);
    void setCode(const QString& code);
    void setUseHttps(bool useHttps);
    void setInsecure(bool insecure);
    void setAutoConnect(bool autoConnect);
    void setAutoSync(bool autoSync);
    Q_INVOKABLE void setAskReceiveFiles(bool ask);
    void setPollInterval(double interval);
    void setDebugLogging(bool enabled);
    Q_INVOKABLE void setDownloadDirectory(const QString& dir);
    Q_INVOKABLE void setThemeMode(int mode);
    Q_INVOKABLE void setAccentPreset(const QString& preset);
    Q_INVOKABLE void setCustomColor(const QColor& color);
    Q_INVOKABLE void setDisplayScale(double scale);
    Q_INVOKABLE void setMatugenThemePath(const QString& path);
    Q_INVOKABLE void setMatugenAutoReload(bool autoReload);
    Q_INVOKABLE void reloadMatugenTheme();
    Q_INVOKABLE void restartApplication();

    Q_INVOKABLE void connectToPortal();
    Q_INVOKABLE void disconnectFromPortal();
    Q_INVOKABLE void toggleConnection();
    Q_INVOKABLE void autoConnectOnStartup();
    Q_INVOKABLE void discoverPhoneOnLan(bool knownHostsOnly = false, bool silent = false);
    Q_INVOKABLE void clearKnownHosts();
    Q_INVOKABLE bool pushClipboard(const QString& text, const QString& clipId = "");
    Q_INVOKABLE bool pushImage(const QString& filePathOrDataUrl);
    Q_INVOKABLE bool pushImageBytes(const QByteArray& bytes, const QString& mimeType = "image/png", const QString& clipId = "");
    Q_INVOKABLE bool pushCurrentClipboard();
    Q_INVOKABLE bool uploadFiles(const QStringList& filePaths);
    Q_INVOKABLE void retryFileUpload(const QString& clipId);
    Q_INVOKABLE void cancelTransfers();
    Q_INVOKABLE bool hasActiveTransfers() const;
    Q_INVOKABLE void acceptFileOffer(const QString& batchId);
    Q_INVOKABLE void declineFileOffer(const QString& batchId);
    Q_INVOKABLE void copyToClipboard(const QString& text);
    Q_INVOKABLE void copyImageToClipboard(int index);
    Q_INVOKABLE bool saveImage(int index, const QString& destinationPath);
    Q_INVOKABLE void saveSettings();
    Q_INVOKABLE void loadSettings();
    Q_INVOKABLE void notifyMinimizedToTray();

signals:
    void connectedChanged();
    void connectingChanged();
    void hostChanged();
    void knownHostsChanged();
    void portChanged();
    void codeChanged();
    void useHttpsChanged();
    void insecureChanged();
    void autoConnectChanged();
    void autoSyncChanged();
    void askReceiveFilesChanged();
    void pollIntervalChanged();
    void debugLoggingChanged();
    void themeModeChanged();
    void accentPresetChanged();
    void customColorChanged();
    void displayScaleChanged();
    void scanningLanChanged();
    void discoveryProgress(const QString& status);
    void discoveryFinished(bool found, const QString& host, int port, bool useHttps);
    void clipReceived(const QString& text, const QString& source);
    void showToast(const QString& message, bool isError);
    void showTrayNotification(const QString& title, const QString& message);
    void showOfferBanner(const QString& batchId, const QString& title, const QString& details);
    void hideOfferBanner();
    void activeTransfersChanged(bool active);
    void downloadDirectoryChanged();
    void minimizedToTray();
    void matugenThemePathChanged();
    void matugenAutoReloadChanged();
    void matugenStatusChanged();

private slots:
    void onPollTimer();
    void onClipboardDataChanged();

private:
    struct PollReadResult {
        bool ok = false;
        bool hasImage = false;
        std::vector<uint8_t> image;
        std::string mime = "image/png";
        std::string text;
    };
    void handleNativeImage(ClipboardImage img);
    void handleNativeText(QString text);
    void processPollReadResult(PollReadResult result);

    bool connected_ = false;
    bool connecting_ = false;
    QString host_ = "192.168.1.50";
    int port_ = 8081;
    QString code_ = "";
    bool useHttps_ = true;
    bool insecure_ = true;
    bool autoConnect_ = false;
    bool autoSync_ = true;
    bool debugLogging_ = false;
    double pollInterval_ = 1.0;
    int themeMode_ = 0;
    QString accentPreset_ = "purple";
    QColor customColor_ = QColor("#6750A4");
    double displayScale_ = 0.0;
    QString downloadDirectory_;

    ClipboardHistoryModel clipModel_;
    std::unique_ptr<IClipboard> nativeClipboard_;
    std::shared_ptr<HttpClient> httpClient_;
    std::shared_ptr<FileDownloadManager> downloadManager_;
    std::shared_ptr<FileUploadManager> uploadManager_;
    int lastAnnouncedUploadIndex_ = -1;
    int lastAnnouncedDownloadIndex_ = -1;

    QTimer* pollTimer_ = nullptr;
    QTimer* reconnectTimer_ = nullptr;
    int reconnectAttempts_ = 0;
    bool wantConnected_ = false;
    bool hasOfflineCopy_ = false;
    bool restartRequested_ = false;
    quint64 connectGeneration_ = 0;

    QStringList knownHosts_;
    bool scanningLan_ = false;
    std::shared_ptr<std::atomic<bool>> lanScanCancel_;

    std::shared_ptr<std::atomic<bool>> sseStopFlag_;
    std::unique_ptr<std::thread> sseThread_;
    std::mutex syncLock_;
    std::string clientId_;
    std::atomic<bool> suppressNextLocalChange_{false};
    std::atomic<int64_t> suppressUntilMs_{0};
    QString lastRemoteText_;
    QString lastLocalText_;
    int64_t lastTextTimeMs_ = 0;
    QString lastRemoteImgHash_;
    QString lastLocalImgHash_;
    QString lastRemotePixelFp_;
    QString lastLocalPixelFp_;
    int64_t lastImgTimeMs_ = 0;

    std::deque<std::string> handledClipIds_;
    std::unordered_set<std::string> handledClipIdSet_;

    void setConnected(bool c);
    void setConnecting(bool c);
    void setScanningLan(bool s);
    void startSseListener();
    void stopSseListener();
    void onConnectionLost();
    void captureClipboardToHistory();
    void scheduleReconnect();
    void sanitizeHostInput();
    static QString computeImageHash(const QByteArray& data);
    static QString computePixelFingerprint(const QImage& img);
    static QString computePixelFingerprint(const QByteArray& encodedBytes);
    static std::string generateClipId();
    static QString normalizeText(const QString& text);
    static QString escapeForLog(const QString& text, int maxLen = 80);
    bool isClipIdHandled(const std::string& clipId);
    void markClipIdHandled(const std::string& clipId);
    bool shouldSuppressText(const QString& text, int64_t nowMs, int64_t windowMs = 3000);
    void markTextApplied(const QString& text, int64_t nowMs);
    bool shouldSuppressImage(const QString& hash, const QString& pixelFp, int64_t nowMs, int64_t windowMs = 3000);
    void markImageApplied(const QString& hash, const QString& pixelFp, int64_t nowMs);

    QProcess* waylandWatcherProcess_ = nullptr;
    QProcess* wlCopyProcess_ = nullptr;
    QTimer* waylandRestartTimer_ = nullptr;
    QByteArray waylandWatcherBuffer_;
    std::unordered_map<std::string, int64_t> recentRemoteHashes_;
    bool useWaylandWatcher_ = false;
    bool shuttingDown_ = false;
    int waylandRestartBackoffMs_ = 1000;

    void startWaylandWatcher(bool initial = true);
    void scheduleWaylandWatcherRestart();
    void restartWaylandWatcher();
    void onWaylandWatcherReadyRead();
    void writeWaylandClipboard(const QString& text);
    void recordRecentRemoteText(const QString& text, int64_t nowMs);
    void applyRemoteTextToClipboard(const QString& text);

    struct IncomingBatchContext {
        QString batchId;
        int expectedTotal = 0;
        std::vector<FileOfferTask> tasks;
        int64_t totalBytes = 0;
        QTimer* debounceTimer = nullptr;
        QTimer* expiryTimer = nullptr;
        bool debounced = false;
        QSet<QString> seenTokens;
    };

    struct PendingOfferBanner {
        QString batchId;
        QString title;
        QString details;
    };

    bool askReceiveFiles_ = true;
    QHash<QString, std::shared_ptr<IncomingBatchContext>> pendingIncomingBatches_;
    QList<PendingOfferBanner> offerBannerQueue_;
    QString activeOfferBannerBatchId_;

    void onIncomingFileOfferReceived(const FileOfferTask& task);
    void onIncomingBatchDebounced(const QString& batchId);
    void onIncomingBatchExpired(const QString& batchId);
    void showNextOfferBanner();
    void dismissOfferBannerForBatch(const QString& batchId);

    MatugenWatcher matugenWatcher_;
};

}
