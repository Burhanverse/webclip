#include "file_download_manager.hpp"
#include "http_client.hpp"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStorageInfo>
#include <QSettings>
#include <QStandardPaths>
#include <QSet>
#include <QUuid>
#include <QDateTime>
#include <chrono>
#if defined(_WIN32)
#include <cstdio>
#endif

namespace webclip {

namespace {

void write_mark_of_the_web(const QString& target_path) {
#if defined(_WIN32)
    std::wstring ads_path = target_path.toStdWString() + L":Zone.Identifier";
    FILE* f = _wfopen(ads_path.c_str(), L"wb");
    if (f) {
        static const char kZoneData[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
        std::fwrite(kZoneData, 1, sizeof(kZoneData) - 1, f);
        std::fclose(f);
    }
#else
    Q_UNUSED(target_path);
#endif
}

}

FileDownloadManager::FileDownloadManager()
    : FileDownloadManager(nullptr) {
}

FileDownloadManager::FileDownloadManager(std::shared_ptr<HttpClient> client)
    : client_(std::move(client)) {
    worker_thread_ = std::thread(&FileDownloadManager::worker_loop, this);
}

FileDownloadManager::~FileDownloadManager() {
    stop();
}

void FileDownloadManager::set_client(std::shared_ptr<HttpClient> client) {
    std::lock_guard<std::mutex> lock(client_mutex_);
    client_ = std::move(client);
}

void FileDownloadManager::enqueue_task(FileOfferTask task) {
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.push(std::move(task));
    }
    queue_cv_.notify_one();
}

void FileDownloadManager::cancel_current() {
    cancel_current_flag_.store(true);
}

void FileDownloadManager::cancel_all() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    cancel_current_flag_.store(true);
    std::queue<FileOfferTask> empty;
    std::swap(queue_, empty);
}

void FileDownloadManager::stop() {
    stop_flag_.store(true);
    cancel_current_flag_.store(true);
    queue_cv_.notify_all();
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
}

bool FileDownloadManager::is_busy() const {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    return is_processing_.load() || !queue_.empty();
}

void FileDownloadManager::set_progress_callback(ProgressCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    progress_cb_ = std::move(cb);
}

void FileDownloadManager::set_detailed_progress_callback(DetailedProgressCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    detailed_progress_cb_ = std::move(cb);
}

void FileDownloadManager::set_file_completed_callback(FileCompletedCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    file_completed_cb_ = std::move(cb);
}

void FileDownloadManager::set_completion_callback(CompletionCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    completion_cb_ = std::move(cb);
}

void FileDownloadManager::set_completion_callback(SimpleCompletionCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    simple_completion_cb_ = std::move(cb);
}

void FileDownloadManager::set_failure_callback(FailureCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    failure_cb_ = std::move(cb);
}

void FileDownloadManager::set_detailed_failure_callback(DetailedFailureCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    detailed_failure_cb_ = std::move(cb);
}

void FileDownloadManager::set_low_speed_options(long limit_bytes_per_sec, long time_seconds) {
    low_speed_limit_ = limit_bytes_per_sec;
    low_speed_time_ = time_seconds;
}

void FileDownloadManager::worker_loop() {
    while (true) {
        FileOfferTask task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            queue_cv_.wait(lock, [this]() {
                return stop_flag_.load() || !queue_.empty();
            });
            if (stop_flag_.load() && queue_.empty()) {
                break;
            }
            task = std::move(queue_.front());
            queue_.pop();
            cancel_current_flag_.store(false);
            is_processing_.store(true);
        }
        process_single_task(task);
        is_processing_.store(false);
    }
}

HttpClient* FileDownloadManager::resolve_worker_client(const FileOfferTask& task) {
    std::string host = task.host;
    int port = task.port;
    std::string code = task.pairing_code;
    bool use_https = task.use_https;
    bool insecure = task.insecure;
    std::string cid = task.client_id;
    {
        std::lock_guard<std::mutex> lock(client_mutex_);
        if (client_) {
            host = client_->get_host();
            port = client_->get_port();
            code = client_->get_code();
            use_https = client_->get_use_https();
            insecure = client_->get_insecure();
            if (cid.empty()) {
                cid = client_->get_client_id();
            }
        }
    }
    if (host.empty()) {
        return nullptr;
    }
    if (!worker_client_
        || worker_client_->get_host() != host
        || worker_client_->get_port() != port
        || worker_client_->get_code() != code
        || worker_client_->get_use_https() != use_https
        || worker_client_->get_insecure() != insecure
        || worker_client_->get_client_id() != cid) {
        worker_client_ = std::make_unique<HttpClient>(host, port, code, use_https, insecure, cid);
    }
    worker_client_->set_low_speed_options(low_speed_limit_, low_speed_time_);
    return worker_client_.get();
}

bool FileDownloadManager::process_single_task(const FileOfferTask& task) {
    if (cancel_current_flag_.load() || stop_flag_.load()) {
        return false;
    }
    HttpClient* client = resolve_worker_client(task);
    if (!client) {
        report_failure(task, task.name, "No active connection to phone");
        return false;
    }

    QString download_dir = get_download_directory();
    if (!QDir().mkpath(download_dir)) {
        report_failure(task, task.name, "Failed to create download directory");
        return false;
    }

    QString space_err;
    if (!check_storage_space(download_dir, task.size, &space_err)) {
        report_failure(task, task.name, space_err.toStdString());
        return false;
    }

    QString clean_name = sanitize_file_name(QString::fromStdString(task.name));
    QString target_path = resolve_unique_path(download_dir, clean_name);
    QString part_path = task.token.empty()
        ? (target_path + QStringLiteral(".part"))
        : part_file_path(download_dir, QString::fromStdString(task.token));

    QFileInfo part_info(part_path);
    int64_t offset = 0;
    if (part_info.exists()) {
        int64_t part_size = part_info.size();
        if (part_size == task.size) {
            if (QFile::rename(part_path, target_path)) {
                write_mark_of_the_web(target_path);
                handle_file_completed(task, target_path);
                return true;
            }
        } else if (part_size > task.size) {
            QFile::remove(part_path);
            offset = 0;
        } else {
            offset = part_size;
        }
    }

    const int max_retries = 5;
    int retry_count = 0;
    bool download_success = false;

    while (!stop_flag_.load() && !cancel_current_flag_.load() && retry_count < max_retries) {
        HttpClient* live_client = resolve_worker_client(task);
        if (live_client) {
            client = live_client;
        }
        int http_code = 0;
        int retry_after = 0;

        bool ok = client->download_file(
            "/files/" + task.token,
            part_path.toStdString(),
            offset,
            [this, &task, &clean_name](int64_t downloaded, int64_t total) {
                report_progress(task, clean_name, downloaded, total);
            },
            cancel_current_flag_,
            http_code,
            retry_after
        );

        if (ok) {
            QFileInfo fi(part_path);
            if (fi.size() == task.size) {
                if (QFile::rename(part_path, target_path)) {
                    write_mark_of_the_web(target_path);
                    download_success = true;
                    break;
                } else {
                    report_failure(task, clean_name.toStdString(), "Failed to rename .part file");
                    return false;
                }
            }
        }

        if (cancel_current_flag_.load() || stop_flag_.load()) {
            QFile::remove(part_path);
            return false;
        }

        if (http_code == 404 || http_code == 410) {
            QFile::remove(part_path);
            report_failure(task, clean_name.toStdString(), "Offer expired or not found (HTTP " + std::to_string(http_code) + ")");
            return false;
        }

        if (http_code == 416) {
            QFileInfo fi(part_path);
            if (fi.size() == task.size) {
                if (QFile::rename(part_path, target_path)) {
                    write_mark_of_the_web(target_path);
                    download_success = true;
                    break;
                }
            }
            QFile::remove(part_path);
            offset = 0;
            retry_count++;
            continue;
        }

        if (http_code == 503) {
            int wait_sec = (retry_after > 0) ? retry_after : (2 * (retry_count + 1));
            if (wait_sec > 60) wait_sec = 60;
            for (int s = 0; s < wait_sec * 10 && !stop_flag_.load() && !cancel_current_flag_.load(); ++s) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            retry_count++;
            QFileInfo fi(part_path);
            offset = fi.exists() ? fi.size() : 0;
            continue;
        }

        retry_count++;
        int backoff_ms = (1 << retry_count) * 500;
        if (backoff_ms > 8000) backoff_ms = 8000;
        for (int m = 0; m < backoff_ms / 100 && !stop_flag_.load() && !cancel_current_flag_.load(); ++m) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        QFileInfo fi(part_path);
        offset = fi.exists() ? fi.size() : 0;
    }

    if (download_success) {
        handle_file_completed(task, target_path);
        return true;
    }

    if (cancel_current_flag_.load() || stop_flag_.load()) {
        QFile::remove(part_path);
        return false;
    }

    QFileInfo leftover(part_path);
    if (leftover.exists() && leftover.size() != task.size) {
        QFile::remove(part_path);
    }
    report_failure(task, clean_name.toStdString(), "Download failed after retries");
    return false;
}

void FileDownloadManager::report_progress(const FileOfferTask& task, const QString& clean_name, int64_t downloaded, int64_t total) {
    int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now - last_progress_report_ms_ < 100L && downloaded < total) {
        return;
    }
    last_progress_report_ms_ = now;

    ProgressCallback cb;
    DetailedProgressCallback detailed_cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = progress_cb_;
        detailed_cb = detailed_progress_cb_;
    }
    if (cb) {
        cb(task.batch_id, task.index, (task.total > 0 ? task.total : 1), downloaded, total, clean_name.toStdString());
    }
    if (detailed_cb) {
        detailed_cb(task.batch_id, task.token, task.index, (task.total > 0 ? task.total : 1), downloaded, total, clean_name.toStdString());
    }
}

void FileDownloadManager::report_failure(const FileOfferTask& task, const std::string& file_name, const std::string& reason) {
    if (task.batch_id != current_batch_id_) {
        current_batch_id_ = task.batch_id;
        batch_total_ = (task.total > 0) ? task.total : 1;
        batch_completed_ = 0;
        batch_failed_ = 0;
        current_batch_results_.clear();
    }
    batch_failed_++;

    FailureCallback cb;
    DetailedFailureCallback detailed_cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        cb = failure_cb_;
        detailed_cb = detailed_failure_cb_;
    }
    if (cb) {
        cb(file_name, reason);
    }
    if (detailed_cb) {
        detailed_cb(task.batch_id, task.token, file_name, reason);
    }
    finalize_batch_if_done(task);
}

void FileDownloadManager::handle_file_completed(const FileOfferTask& task, const QString& local_path) {
    if (task.batch_id != current_batch_id_) {
        current_batch_id_ = task.batch_id;
        batch_total_ = (task.total > 0) ? task.total : 1;
        batch_completed_ = 0;
        batch_failed_ = 0;
        current_batch_results_.clear();
    }
    batch_completed_++;
    FileDownloadResult res{task.name, local_path.toStdString(), task.size, task.mime_type, task.token};
    current_batch_results_.push_back(res);

    FileCompletedCallback file_cb;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        file_cb = file_completed_cb_;
    }
    if (file_cb) {
        file_cb(task.batch_id, task.index, res);
    }

    finalize_batch_if_done(task);
}

void FileDownloadManager::finalize_batch_if_done(const FileOfferTask& task) {
    bool batch_done = false;
    int processed = batch_completed_ + batch_failed_;
    if (task.total > 0 && processed >= task.total) {
        batch_done = true;
    } else {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        if (queue_.empty() && (task.index >= task.total || task.total <= 1)) {
            batch_done = true;
        }
    }

    if (batch_done) {
        if (!current_batch_results_.empty()) {
            CompletionCallback cb;
            SimpleCompletionCallback simple_cb;
            {
                std::lock_guard<std::mutex> lock(callback_mutex_);
                cb = completion_cb_;
                simple_cb = simple_completion_cb_;
            }
            if (cb) {
                cb(task.batch_id, current_batch_results_);
            }
            if (simple_cb) {
                simple_cb(task.batch_id, batch_completed_);
            }
        }
        current_batch_results_.clear();
        current_batch_id_.clear();
        batch_completed_ = 0;
        batch_failed_ = 0;
        batch_total_ = 0;
    }
}

QString FileDownloadManager::sanitize_file_name(const QString& raw_name) {
    if (raw_name.isEmpty()) {
        return QStringLiteral("download");
    }

    QString s = raw_name.trimmed();
    while (s.endsWith(QLatin1Char('.')) || s.endsWith(QLatin1Char(' '))) {
        s.chop(1);
    }
    if (s.isEmpty()) {
        return QStringLiteral("download");
    }

    s.replace(QLatin1Char('/'), QLatin1Char('_'));
    s.replace(QLatin1Char('\\'), QLatin1Char('_'));

    while (s.contains(QLatin1String(".."))) {
        s.replace(QLatin1String(".."), QLatin1String("_"));
    }

    QString filtered;
    filtered.reserve(s.size());
    for (int i = 0; i < s.size(); ++i) {
        QChar ch = s.at(i);
        ushort u = ch.unicode();
        if (u < 32 || u == 127) {
            continue;
        }
        if (ch == QLatin1Char('<') || ch == QLatin1Char('>') || ch == QLatin1Char(':') ||
            ch == QLatin1Char('"') || ch == QLatin1Char('|') || ch == QLatin1Char('?') ||
            ch == QLatin1Char('*')) {
            continue;
        }
        filtered.append(ch);
    }
    s = filtered;

    while (s.endsWith(QLatin1Char('.')) || s.endsWith(QLatin1Char(' '))) {
        s.chop(1);
    }
    while (s.startsWith(QLatin1Char(' '))) {
        s.remove(0, 1);
    }

    bool all_placeholder = true;
    for (int i = 0; i < s.size(); ++i) {
        QChar ch = s.at(i);
        if (ch != QLatin1Char('_') && ch != QLatin1Char('.') && ch != QLatin1Char(' ')) {
            all_placeholder = false;
            break;
        }
    }
    if (all_placeholder || s.isEmpty()) {
        return QStringLiteral("download");
    }

    int dot_idx = s.lastIndexOf(QLatin1Char('.'));
    QString stem = (dot_idx > 0) ? s.left(dot_idx) : s;
    QString ext = (dot_idx > 0) ? s.mid(dot_idx) : QString();

    int first_dot = s.indexOf(QLatin1Char('.'));
    QString base_prefix = (first_dot > 0) ? s.left(first_dot) : stem;

    QString upper_stem = stem.toUpper();
    QString upper_base = base_prefix.toUpper();
    static const QStringList reserved = {
        QStringLiteral("CON"), QStringLiteral("PRN"), QStringLiteral("AUX"), QStringLiteral("NUL"),
        QStringLiteral("COM1"), QStringLiteral("COM2"), QStringLiteral("COM3"), QStringLiteral("COM4"),
        QStringLiteral("COM5"), QStringLiteral("COM6"), QStringLiteral("COM7"), QStringLiteral("COM8"),
        QStringLiteral("COM9"), QStringLiteral("LPT1"), QStringLiteral("LPT2"), QStringLiteral("LPT3"),
        QStringLiteral("LPT4"), QStringLiteral("LPT5"), QStringLiteral("LPT6"), QStringLiteral("LPT7"),
        QStringLiteral("LPT8"), QStringLiteral("LPT9")
    };
    if (reserved.contains(upper_stem) || reserved.contains(upper_base)) {
        stem = QStringLiteral("_") + stem;
        s = QStringLiteral("_") + s;
    }

    QByteArray ext_utf8 = ext.toUtf8();
    QByteArray stem_utf8 = stem.toUtf8();
    const int max_bytes = 235;

    auto chop_utf8_safe = [](QString& str, int limit) {
        while (!str.isEmpty() && str.toUtf8().size() > limit) {
            str.chop(1);
            if (!str.isEmpty() && str.back().isHighSurrogate()) {
                str.chop(1);
            }
        }
    };

    if (ext_utf8.size() + stem_utf8.size() > max_bytes) {
        if (ext_utf8.size() < max_bytes) {
            chop_utf8_safe(stem, max_bytes - ext_utf8.size());
            s = stem + ext;
        } else {
            chop_utf8_safe(s, max_bytes);
        }
    }

    if (s.isEmpty()) {
        return QStringLiteral("download");
    }

    return s;
}

QString FileDownloadManager::resolve_unique_path(const QString& target_dir, const QString& sanitized_name) {
    QDir dir(target_dir);
    QString base_path = dir.filePath(sanitized_name);
    if (!QFile::exists(base_path)) {
        return base_path;
    }

    int dot_idx = sanitized_name.lastIndexOf(QLatin1Char('.'));
    QString stem = (dot_idx > 0) ? sanitized_name.left(dot_idx) : sanitized_name;
    QString ext = (dot_idx > 0) ? sanitized_name.mid(dot_idx) : QString();

    auto fit_candidate = [](const QString& s_in, const QString& suffix_in, const QString& e_in) -> QString {
        QString s_copy = s_in;
        const int max_candidate_bytes = 250;
        int fixed_bytes = suffix_in.toUtf8().size() + e_in.toUtf8().size();
        while (!s_copy.isEmpty() && s_copy.toUtf8().size() + fixed_bytes > max_candidate_bytes) {
            s_copy.chop(1);
            if (!s_copy.isEmpty() && s_copy.back().isHighSurrogate()) {
                s_copy.chop(1);
            }
        }
        return s_copy + suffix_in + e_in;
    };

    for (int i = 1; i <= 99999; ++i) {
        QString suffix = QStringLiteral(" (%1)").arg(i);
        QString candidate_name = fit_candidate(stem, suffix, ext);
        QString candidate_path = dir.filePath(candidate_name);
        if (!QFile::exists(candidate_path)) {
            return candidate_path;
        }
    }
    QString fallback_suffix = QStringLiteral(" (%1)").arg(QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));
    return dir.filePath(fit_candidate(stem, fallback_suffix, ext));
}

QString FileDownloadManager::part_file_path(const QString& target_dir, const QString& token) {
    QString safe_token;
    safe_token.reserve(64);
    for (int i = 0; i < token.size() && safe_token.size() < 64; ++i) {
        QChar ch = token.at(i);
        if (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_')) {
            safe_token.append(ch);
        } else {
            safe_token.append(QLatin1Char('_'));
        }
    }
    if (safe_token.isEmpty()) {
        safe_token = QStringLiteral("anon");
    }
    return QDir(target_dir).filePath(QStringLiteral(".webclip-%1.part").arg(safe_token));
}

void FileDownloadManager::prune_stale_part_files(const QString& target_dir, qint64 max_age_seconds) {
    QDir dir(target_dir);
    if (!dir.exists()) {
        return;
    }
    const QDateTime now = QDateTime::currentDateTimeUtc();
    const QFileInfoList entries = dir.entryInfoList(
        QStringList() << QStringLiteral(".webclip-*.part") << QStringLiteral("*.part"),
        QDir::Files | QDir::Hidden);
    for (const QFileInfo& fi : entries) {
        if (fi.lastModified().toUTC().secsTo(now) > max_age_seconds) {
            QFile::remove(fi.absoluteFilePath());
        }
    }
}

bool FileDownloadManager::check_storage_space(const QString& target_dir, int64_t needed_bytes, QString* error_msg) {
    QStorageInfo storage(target_dir);
    if (!storage.isValid() || !storage.isReady()) {
        storage.setPath(QDir::homePath());
    }
    qint64 available = storage.bytesAvailable();
    const qint64 safety_buffer = 50LL * 1024LL * 1024LL;
    if (available < safety_buffer || available - safety_buffer < static_cast<qint64>(needed_bytes)) {
        if (error_msg) {
            *error_msg = QStringLiteral("Insufficient disk space on target device");
        }
        return false;
    }
    return true;
}

QString FileDownloadManager::get_download_directory() {
    QSettings settings(QStringLiteral("Burhanverse"), QStringLiteral("WebClip"));
    QString dir = settings.value(QStringLiteral("downloadDirectory"), QString()).toString();
    if (dir.isEmpty()) {
        QString dl_loc = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        if (dl_loc.isEmpty()) {
            dl_loc = QDir::homePath() + QStringLiteral("/Downloads");
        }
        dir = dl_loc + QStringLiteral("/WebClip");
    }
    return dir;
}

bool FileDownloadManager::is_potentially_executable_file(const QString& path) {
    if (path.isEmpty()) {
        return false;
    }
    QFileInfo fi(path);
    const QString ext = fi.suffix().toLower();
    static const QSet<QString> dangerousExts = {
        QStringLiteral("exe"), QStringLiteral("bat"), QStringLiteral("cmd"),
        QStringLiteral("com"), QStringLiteral("msi"), QStringLiteral("msp"),
        QStringLiteral("ps1"), QStringLiteral("vbs"), QStringLiteral("vbe"),
        QStringLiteral("js"), QStringLiteral("jse"), QStringLiteral("wsf"),
        QStringLiteral("wsh"), QStringLiteral("scr"), QStringLiteral("pif"),
        QStringLiteral("lnk"), QStringLiteral("hta"), QStringLiteral("cpl"),
        QStringLiteral("reg"), QStringLiteral("sh"), QStringLiteral("bash"),
        QStringLiteral("zsh"), QStringLiteral("csh"), QStringLiteral("ksh"),
        QStringLiteral("desktop"), QStringLiteral("appimage"), QStringLiteral("run"),
        QStringLiteral("jar"), QStringLiteral("py"), QStringLiteral("pl"),
        QStringLiteral("rb"), QStringLiteral("command"), QStringLiteral("dmg"),
        QStringLiteral("pkg")
    };
    if (!ext.isEmpty() && dangerousExts.contains(ext)) {
        return true;
    }
#if !defined(_WIN32)
    if (fi.exists() && fi.isFile() && fi.isExecutable()) {
        return true;
    }
#endif
    return false;
}

}
