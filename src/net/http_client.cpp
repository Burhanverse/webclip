#include "http_client.hpp"
#include "../util/json.hpp"
#include "../version.hpp"
#include <curl/curl.h>
#include <iostream>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cctype>
#include <string_view>
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace webclip {

namespace {

#if defined(_WIN32)
const std::string CLIENT_USER_AGENT = std::string(APP_NAME) + "/" + std::string(VERSION_STRING) + " (Windows; x86_64)";
#else
const std::string CLIENT_USER_AGENT = std::string(APP_NAME) + "/" + std::string(VERSION_STRING) + " (Linux; x86_64)";
#endif

size_t write_string_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t total = size * nmemb;
    auto* str = static_cast<std::string*>(userdata);
    str->append(static_cast<const char*>(ptr), total);
    return total;
}

size_t write_binary_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t total = size * nmemb;
    auto* vec = static_cast<std::vector<uint8_t>*>(userdata);
    const uint8_t* byte_ptr = static_cast<const uint8_t*>(ptr);
    vec->insert(vec->end(), byte_ptr, byte_ptr + total);
    return total;
}

struct StreamContext {
    SseParser* parser;
    const std::atomic<bool>* stop_flag;
};

size_t stream_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx->stop_flag && ctx->stop_flag->load()) {
        return 0;
    }
    size_t total = size * nmemb;
    ctx->parser->feed(static_cast<const char*>(ptr), total);
    return total;
}

int progress_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    auto* stop_flag = static_cast<const std::atomic<bool>*>(clientp);
    if (stop_flag && stop_flag->load()) {
        return 1;
    }
    return 0;
}

struct FileDownloadContext {
    FILE* file = nullptr;
    int64_t offset = 0;
    int64_t downloaded_bytes = 0;
    int http_status = 0;
    int retry_after = 0;
    bool is_resumed = false;
    bool reset_to_zero = false;
    bool truncate_failed = false;
    bool content_range_mismatch = false;
    const std::atomic<bool>* cancel_flag = nullptr;
    std::function<void(int64_t downloaded, int64_t total)>* progress_cb = nullptr;
};

size_t file_download_write_cb(void* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* ctx = static_cast<FileDownloadContext*>(userdata);
    if (ctx->cancel_flag && ctx->cancel_flag->load()) {
        return 0;
    }
    size_t total = size * nmemb;
    if (total == 0) {
        return 0;
    }
    if (ctx->http_status >= 400) {
        return total;
    }
    size_t written = std::fwrite(ptr, 1, total, ctx->file);
    if (written > 0) {
        ctx->downloaded_bytes += static_cast<int64_t>(written);
    }
    return written;
}

size_t file_download_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t total = size * nitems;
    auto* ctx = static_cast<FileDownloadContext*>(userdata);
    std::string_view line(buffer, total);
    if (line.rfind("HTTP/", 0) == 0) {
        size_t first_space = line.find(' ');
        if (first_space != std::string_view::npos) {
            int code = 0;
            for (size_t i = first_space + 1; i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])); ++i) {
                code = code * 10 + (line[i] - '0');
            }
            ctx->http_status = code;
            if (ctx->is_resumed && code == 200 && !ctx->reset_to_zero) {
                ctx->reset_to_zero = true;
                if (ctx->file) {
                    std::fflush(ctx->file);
#if defined(_WIN32)
                    if (_chsize_s(_fileno(ctx->file), 0) != 0) {
                        ctx->truncate_failed = true;
                        return 0;
                    }
#else
                    if (ftruncate(fileno(ctx->file), 0) != 0) {
                        ctx->truncate_failed = true;
                        return 0;
                    }
#endif
                    if (std::fseek(ctx->file, 0, SEEK_SET) != 0) {
                        ctx->truncate_failed = true;
                        return 0;
                    }
                    ctx->offset = 0;
                    ctx->downloaded_bytes = 0;
                }
            }
        }
    } else if (line.size() >= 12) {
        std::string lower;
        lower.reserve(line.size());
        for (char c : line) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower.rfind("retry-after:", 0) == 0) {
            size_t colon = lower.find(':');
            size_t start = lower.find_first_not_of(" \t", colon + 1);
            if (start != std::string::npos) {
                int seconds = 0;
                for (size_t i = start; i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i])); ++i) {
                    seconds = seconds * 10 + (lower[i] - '0');
                }
                ctx->retry_after = seconds;
            }
        } else if (ctx->http_status == 206 && lower.rfind("content-range:", 0) == 0) {
            size_t bytes_pos = lower.find("bytes");
            if (bytes_pos != std::string::npos) {
                size_t num_start = lower.find_first_of("0123456789", bytes_pos + 5);
                if (num_start != std::string::npos) {
                    int64_t range_start = 0;
                    for (size_t i = num_start; i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i])); ++i) {
                        range_start = range_start * 10 + (lower[i] - '0');
                    }
                    if (range_start != ctx->offset) {
                        ctx->content_range_mismatch = true;
                        return 0;
                    }
                } else {
                    ctx->content_range_mismatch = true;
                    return 0;
                }
            }
        }
    }
    return total;
}

int file_download_xferinfo_cb(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<FileDownloadContext*>(clientp);
    if (ctx->cancel_flag && ctx->cancel_flag->load()) {
        return 1;
    }
    if (ctx->progress_cb && *ctx->progress_cb) {
        int64_t total = (dltotal > 0) ? (ctx->offset + static_cast<int64_t>(dltotal)) : 0;
        int64_t current = ctx->offset + static_cast<int64_t>(dlnow);
        (*ctx->progress_cb)(current, total);
    }
    return 0;
}

#if defined(_WIN32)
std::wstring utf8_to_wide(const std::string& str) {
    if (str.empty()) return std::wstring();
    int len = MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring out(len - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, str.c_str(), -1, out.data(), len);
    return out;
}
#endif

struct FileUploadContext {
    FILE* file = nullptr;
    int64_t start_offset = 0;
    int64_t total_size = 0;
    int64_t uploaded_bytes = 0;
    const std::atomic<bool>* cancel_flag = nullptr;
    std::function<void(int64_t uploaded, int64_t total)>* progress_cb = nullptr;
};

struct FileUploadHeaderContext {
    int http_status = 0;
    int retry_after = 0;
};

size_t file_upload_read_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    auto* ctx = static_cast<FileUploadContext*>(userdata);
    if (ctx->cancel_flag && ctx->cancel_flag->load()) {
        return CURL_READFUNC_ABORT;
    }
    size_t max_bytes = size * nitems;
    if (max_bytes == 0) {
        return 0;
    }
    int64_t remaining = ctx->total_size - (ctx->start_offset + ctx->uploaded_bytes);
    if (remaining <= 0) {
        return 0;
    }
    if (static_cast<int64_t>(max_bytes) > remaining) {
        max_bytes = static_cast<size_t>(remaining);
    }
    size_t read_bytes = std::fread(buffer, 1, max_bytes, ctx->file);
    if (read_bytes > 0) {
        ctx->uploaded_bytes += static_cast<int64_t>(read_bytes);
    }
    return read_bytes;
}

int file_upload_seek_cb(void* userp, curl_off_t offset, int origin) {
    auto* ctx = static_cast<FileUploadContext*>(userp);
    if (!ctx || !ctx->file) {
        return CURL_SEEKFUNC_CANTSEEK;
    }
    int64_t target = 0;
    if (origin == SEEK_SET) {
        target = ctx->start_offset + static_cast<int64_t>(offset);
    } else if (origin == SEEK_CUR) {
#if defined(_WIN32)
        target = _ftelli64(ctx->file) + static_cast<int64_t>(offset);
#else
        target = ftello(ctx->file) + static_cast<int64_t>(offset);
#endif
    } else if (origin == SEEK_END) {
        target = ctx->total_size + static_cast<int64_t>(offset);
    } else {
        return CURL_SEEKFUNC_CANTSEEK;
    }
    if (target < ctx->start_offset || target > ctx->total_size) {
        return CURL_SEEKFUNC_CANTSEEK;
    }
#if defined(_WIN32)
    if (_fseeki64(ctx->file, target, SEEK_SET) != 0) {
        return CURL_SEEKFUNC_CANTSEEK;
    }
#else
    if (fseeko(ctx->file, static_cast<off_t>(target), SEEK_SET) != 0) {
        return CURL_SEEKFUNC_CANTSEEK;
    }
#endif
    ctx->uploaded_bytes = target - ctx->start_offset;
    return CURL_SEEKFUNC_OK;
}

size_t file_upload_header_cb(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t total = size * nitems;
    auto* ctx = static_cast<FileUploadHeaderContext*>(userdata);
    std::string_view line(buffer, total);
    if (line.rfind("HTTP/", 0) == 0) {
        size_t first_space = line.find(' ');
        if (first_space != std::string_view::npos) {
            int code = 0;
            for (size_t i = first_space + 1; i < line.size() && std::isdigit(static_cast<unsigned char>(line[i])); ++i) {
                code = code * 10 + (line[i] - '0');
            }
            ctx->http_status = code;
        }
    } else if (line.size() >= 12) {
        std::string lower;
        lower.reserve(line.size());
        for (char c : line) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        if (lower.rfind("retry-after:", 0) == 0) {
            size_t colon = lower.find(':');
            size_t start = lower.find_first_not_of(" \t", colon + 1);
            if (start != std::string::npos) {
                int seconds = 0;
                for (size_t i = start; i < lower.size() && std::isdigit(static_cast<unsigned char>(lower[i])); ++i) {
                    seconds = seconds * 10 + (lower[i] - '0');
                }
                ctx->retry_after = seconds;
            }
        }
    }
    return total;
}

int file_upload_xferinfo_cb(void* clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t ulnow) {
    auto* ctx = static_cast<FileUploadContext*>(clientp);
    if (ctx->cancel_flag && ctx->cancel_flag->load()) {
        return 1;
    }
    if (ctx->progress_cb && *ctx->progress_cb) {
        int64_t current = ctx->start_offset + static_cast<int64_t>(ulnow);
        int64_t total = ctx->total_size;
        (*ctx->progress_cb)(current, total);
    }
    return 0;
}

}

HttpClient::HttpClient(std::string host, int port, std::string code, bool use_https, bool insecure, std::string client_id)
    : host_(std::move(host)),
      port_(port),
      code_(std::move(code)),
      use_https_(use_https),
      insecure_(insecure),
      client_id_(std::move(client_id)) {

    static const bool curl_initialized = []() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return true;
    }();
    (void)curl_initialized;

    post_url_ = build_url("/clipboard");
}

HttpClient::~HttpClient() {
    reset_connections();
}

void HttpClient::reset_connections() {
    {
        std::lock_guard<std::mutex> guard(post_mutex_);
        if (post_curl_) {
            curl_easy_cleanup(static_cast<CURL*>(post_curl_));
            post_curl_ = nullptr;
        }
        if (post_headers_) {
            curl_slist_free_all(post_headers_);
            post_headers_ = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> tguard(transfer_mutex_);
        if (transfer_curl_) {
            curl_easy_cleanup(static_cast<CURL*>(transfer_curl_));
            transfer_curl_ = nullptr;
        }
    }
}

void HttpClient::update_endpoint(const std::string& host, int port, const std::string& code, bool use_https, bool insecure) {
    {
        std::lock_guard<std::mutex> guard(post_mutex_);
        host_ = host;
        port_ = port;
        code_ = code;
        use_https_ = use_https;
        insecure_ = insecure;
        post_url_ = build_url("/clipboard");
    }
    reset_connections();
}

void HttpClient::set_low_speed_options(long limit_bytes_per_sec, long time_seconds) {
    low_speed_limit_ = limit_bytes_per_sec;
    low_speed_time_ = time_seconds;
}

std::string HttpClient::get_base_url() const {
    std::string scheme = use_https_ ? "https" : "http";
    std::string host_part = host_;
    if (host_part.find(':') != std::string::npos && host_part.front() != '[') {
        host_part = "[" + host_part + "]";
    }
    return scheme + "://" + host_part + ":" + std::to_string(port_);
}

std::string HttpClient::build_url(const std::string& path, const std::string& extra_query) const {
    std::string url = get_base_url() + path;
    std::string query = "code=" + code_;
    if (!extra_query.empty()) {
        query += "&" + extra_query;
    }
    url += (path.find('?') == std::string::npos ? "?" : "&") + query;
    return url;
}

HttpResponse HttpClient::get_state() {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    std::string url = build_url("/state");
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "Connection: keep-alive");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 60L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 30L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        resp.status_code = static_cast<int>(http_code);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse HttpClient::delete_request(const std::string& path, long timeout_s) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    std::string url = build_url(path);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_s);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        resp.status_code = static_cast<int>(http_code);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse HttpClient::get_image(const std::string& path_or_url) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    std::string url;
    if (path_or_url.rfind("http://", 0) == 0 || path_or_url.rfind("https://", 0) == 0) {
        url = path_or_url;
    } else {
        std::string path = path_or_url.empty() ? "/image/latest?source=phone" : path_or_url;
        url = build_url(path);
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    headers = curl_slist_append(headers, "Accept: image/*, */*");
    headers = curl_slist_append(headers, "Connection: keep-alive");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_binary_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.binary_body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 60L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 30L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        resp.status_code = static_cast<int>(http_code);

        char* ct = nullptr;
        curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &ct);
        if (ct) {
            resp.content_type = ct;
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse HttpClient::push_clipboard(const std::string& text, const std::string& clip_id) {
    std::string json_body;
    json_body.reserve(text.size() + client_id_.size() + clip_id.size() + 96);
    json_body += "{\"type\":\"text\",\"text\":\"";
    json_body += JsonValue::escape_string(text);
    json_body += "\",\"clientId\":\"";
    json_body += JsonValue::escape_string(client_id_);
    if (!clip_id.empty()) {
        json_body += "\",\"clipId\":\"";
        json_body += JsonValue::escape_string(clip_id);
    }
    json_body += "\"}";

    return post_json_body(std::move(json_body), 10L, 5L);
}

HttpResponse HttpClient::push_image(const std::vector<uint8_t>& bytes, const std::string& mime_type, const std::string& clip_id) {
    return push_image(bytes.data(), bytes.size(), mime_type, clip_id);
}

HttpResponse HttpClient::push_image(const uint8_t* data, size_t len, const std::string& mime_type, const std::string& clip_id) {
    static const char b64_charset[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string mime = mime_type.empty() ? "image/png" : mime_type;

    const size_t b64_len = ((len + 2) / 3) * 4;
    const size_t prefix_len = 64 + mime.size() * 2 + client_id_.size() + (clip_id.empty() ? 0 : clip_id.size() + 11);
    std::string json_body;
    json_body.reserve(prefix_len + b64_len + 24);

    json_body += "{\"type\":\"image\",\"mimeType\":\"";
    json_body += JsonValue::escape_string(mime);
    json_body += "\",\"data\":\"data:";
    json_body += mime;
    json_body += ";base64,";

    size_t body_start = json_body.size();
    json_body.resize(body_start + b64_len);
    char* out = &json_body[body_start];
    size_t oi = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t b = (static_cast<uint32_t>(data[i]) << 16);
        if (i + 1 < len) b |= (static_cast<uint32_t>(data[i + 1]) << 8);
        if (i + 2 < len) b |= static_cast<uint32_t>(data[i + 2]);

        out[oi++] = b64_charset[(b >> 18) & 0x3F];
        out[oi++] = b64_charset[(b >> 12) & 0x3F];
        out[oi++] = (i + 1 < len) ? b64_charset[(b >> 6) & 0x3F] : '=';
        out[oi++] = (i + 2 < len) ? b64_charset[b & 0x3F] : '=';
    }

    json_body += "\",\"clientId\":\"";
    json_body += JsonValue::escape_string(client_id_);
    if (!clip_id.empty()) {
        json_body += "\",\"clipId\":\"";
        json_body += JsonValue::escape_string(clip_id);
    }
    json_body += "\"}";

    return post_json_body(std::move(json_body), 20L, 6L);
}

HttpResponse HttpClient::push_image_data_url(const std::string& data_url, const std::string& mime_type, const std::string& clip_id) {
    std::string mime = mime_type.empty() ? "image/png" : mime_type;

    std::string json_body;
    json_body.reserve(data_url.size() + mime.size() + client_id_.size() + clip_id.size() + 160);
    json_body += "{\"type\":\"image\",\"mimeType\":\"";
    json_body += JsonValue::escape_string(mime);
    json_body += "\",\"data\":\"";
    json_body += data_url;
    json_body += "\",\"clientId\":\"";
    json_body += JsonValue::escape_string(client_id_);
    if (!clip_id.empty()) {
        json_body += "\",\"clipId\":\"";
        json_body += JsonValue::escape_string(clip_id);
    }
    json_body += "\"}";

    return post_json_body(std::move(json_body), 20L, 6L);
}

HttpResponse HttpClient::post_json_body(std::string json_body, long timeout_s, long connect_timeout_s) {
    std::lock_guard<std::mutex> guard(post_mutex_);
    HttpResponse resp;

    auto t0 = std::chrono::steady_clock::now();

    CURL* curl = static_cast<CURL*>(post_curl_);
    if (!curl) {
        curl = curl_easy_init();
        if (!curl) {
            resp.error = "Failed to initialize CURL";
            return resp;
        }
        if (!post_headers_) {
            post_headers_ = curl_slist_append(post_headers_, "Content-Type: application/json; charset=utf-8");
            post_headers_ = curl_slist_append(post_headers_, ("X-Pairing-Code: " + code_).c_str());
            post_headers_ = curl_slist_append(post_headers_, "Accept: application/json");
            post_headers_ = curl_slist_append(post_headers_, "Connection: keep-alive");
        }
        curl_easy_setopt(curl, CURLOPT_URL, post_url_.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, post_headers_);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 60L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 30L);

        if (insecure_ || use_https_) {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
            if (insecure_) {
                curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
            }
        }
        post_curl_ = curl;
    }

    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.length()));
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_s);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_timeout_s);

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
        curl_easy_cleanup(curl);
        post_curl_ = nullptr;
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        resp.status_code = static_cast<int>(http_code);
    }

    static const bool s_perfLog = (std::getenv("WEBCLIP_PERF") != nullptr || std::getenv("WEBCLIP_DEBUG_PERF") != nullptr);
    if (s_perfLog) {
        auto t1 = std::chrono::steady_clock::now();
        auto durMs = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
        std::cerr << "[PERF] HttpClient::post_json_body took " << durMs << "ms (size=" << json_body.size() << " bytes, status=" << resp.status_code << ")\n";
    }

    return resp;
}

HttpResponse HttpClient::post_json(const std::string& path, const std::string& json_body, long timeout_s) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    std::string url = build_url(path);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "Expect:");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(json_body.size()));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_s > 0 ? timeout_s : 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        resp.status_code = static_cast<int>(http_code);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

HttpResponse HttpClient::get_json(const std::string& path, long timeout_s) {
    HttpResponse resp;
    CURL* curl = curl_easy_init();
    if (!curl) {
        resp.error = "Failed to initialize CURL";
        return resp;
    }

    std::string url = build_url(path);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }
    headers = curl_slist_append(headers, "Accept: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp.body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_s > 0 ? timeout_s : 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    if (res != CURLE_OK) {
        resp.error = curl_easy_strerror(res);
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        resp.status_code = static_cast<int>(http_code);
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return resp;
}

void HttpClient::stream_events(
    std::function<void(const SseEvent&)> on_event,
    std::function<void(const std::string&)> on_status,
    const std::atomic<bool>& stop_flag
) {
    SseParser parser(std::move(on_event));

    while (!stop_flag.load()) {
        parser.reset();
        CURL* curl = curl_easy_init();
        if (!curl) {
            if (on_status) on_status("Failed to initialize CURL for SSE stream");
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }

        std::string url = build_url("/events", "clientId=" + client_id_);
        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, "Accept: text/event-stream");
        headers = curl_slist_append(headers, "Cache-Control: no-cache");
        headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());

        StreamContext ctx{&parser, &stop_flag};

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, stream_write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &stop_flag);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 15L);
        curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 5L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);

        if (insecure_ || use_https_) {
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
            if (insecure_) {
                curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
            }
        }

        if (on_status) {
            on_status("Connecting to SSE stream...");
        }

        CURLcode res = curl_easy_perform(curl);

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        if (stop_flag.load()) {
            break;
        }

        if (res != CURLE_OK && on_status) {
            on_status("SSE connection dropped (" + std::string(curl_easy_strerror(res)) + "); reconnecting...");
        }
        for (int i = 0; i < 20 && !stop_flag.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

bool HttpClient::download_file(
    const std::string& path,
    const std::string& target_part_path,
    int64_t offset,
    std::function<void(int64_t downloaded, int64_t total)> progress_cb,
    const std::atomic<bool>& cancel_flag,
    int& out_http_code,
    int& out_retry_after
) {
    out_http_code = 0;
    out_retry_after = 0;

    if (cancel_flag.load()) {
        return false;
    }

#if defined(_WIN32)
    auto to_win_long_path = [](const std::wstring& wpath) -> std::wstring {
        if (wpath.size() >= 240 && wpath.rfind(L"\\\\?\\", 0) != 0) {
            if (wpath.rfind(L"\\\\", 0) == 0) {
                return L"\\\\?\\UNC\\" + wpath.substr(2);
            }
            return L"\\\\?\\" + wpath;
        }
        return wpath;
    };
    std::wstring wide_part_path = to_win_long_path(utf8_to_wide(target_part_path));
    FILE* file = nullptr;
    if (offset > 0) {
        file = _wfopen(wide_part_path.c_str(), L"r+b");
        if (!file) {
            offset = 0;
            file = _wfopen(wide_part_path.c_str(), L"wb");
        } else if (_fseeki64(file, offset, SEEK_SET) != 0) {
            std::fclose(file);
            return false;
        }
    } else {
        file = _wfopen(wide_part_path.c_str(), L"wb");
    }
#else
    FILE* file = nullptr;
    if (offset > 0) {
        file = std::fopen(target_part_path.c_str(), "r+b");
        if (!file) {
            offset = 0;
            file = std::fopen(target_part_path.c_str(), "wb");
        } else if (fseeko(file, static_cast<off_t>(offset), SEEK_SET) != 0) {
            std::fclose(file);
            return false;
        }
    } else {
        file = std::fopen(target_part_path.c_str(), "wb");
    }
#endif
    if (!file) {
        return false;
    }
    std::setvbuf(file, nullptr, _IOFBF, 512 * 1024);

    std::lock_guard<std::mutex> tguard(transfer_mutex_);
    if (!transfer_curl_) {
        transfer_curl_ = curl_easy_init();
    }
    CURL* curl = static_cast<CURL*>(transfer_curl_);
    if (!curl) {
        std::fclose(file);
        return false;
    }
    curl_easy_reset(curl);

    std::string url;
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
        url = path;
    } else {
        url = build_url(path);
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }
    headers = curl_slist_append(headers, "Connection: keep-alive");

    FileDownloadContext ctx;
    ctx.file = file;
    ctx.offset = offset;
    ctx.is_resumed = (offset > 0);
    ctx.cancel_flag = &cancel_flag;
    ctx.progress_cb = &progress_cb;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, file_download_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, file_download_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, file_download_xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 512L * 1024L);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 15L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, low_speed_limit_);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, low_speed_time_);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    if (offset > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(offset));
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    out_http_code = (http_code > 0) ? static_cast<int>(http_code) : ctx.http_status;
    out_retry_after = ctx.retry_after;

    curl_slist_free_all(headers);
    std::fflush(file);
    std::fclose(file);

    if (out_http_code >= 400 && offset == 0) {
#if defined(_WIN32)
        _wremove(wide_part_path.c_str());
#else
        std::remove(target_part_path.c_str());
#endif
    }

    if (cancel_flag.load() || res == CURLE_ABORTED_BY_CALLBACK || ctx.truncate_failed || ctx.content_range_mismatch) {
        return false;
    }

    return (res == CURLE_OK) && (out_http_code == 200 || out_http_code == 206);
}

bool HttpClient::upload_file(
    const std::string& path,
    const std::string& source_file_path,
    int64_t offset,
    int64_t total_size,
    const std::string& upload_id,
    const std::string& file_name,
    const std::string& batch_id,
    int batch_index,
    int batch_total,
    std::function<void(int64_t uploaded, int64_t total)> progress_cb,
    const std::atomic<bool>& cancel_flag,
    int& out_http_code,
    int& out_retry_after,
    std::string& out_response_body
) {
    out_http_code = 0;
    out_retry_after = 0;
    out_response_body.clear();

    if (cancel_flag.load()) {
        return false;
    }

#if defined(_WIN32)
    std::wstring wide_src_path = utf8_to_wide(source_file_path);
    if (wide_src_path.size() >= 240 && wide_src_path.rfind(L"\\\\?\\", 0) != 0) {
        if (wide_src_path.rfind(L"\\\\", 0) == 0) {
            wide_src_path = L"\\\\?\\UNC\\" + wide_src_path.substr(2);
        } else {
            wide_src_path = L"\\\\?\\" + wide_src_path;
        }
    }
    FILE* file = _wfopen(wide_src_path.c_str(), L"rb");
#else
    FILE* file = std::fopen(source_file_path.c_str(), "rb");
#endif
    if (!file) {
        return false;
    }
    std::setvbuf(file, nullptr, _IOFBF, 512 * 1024);

    if (offset > 0) {
#if defined(_WIN32)
        if (_fseeki64(file, offset, SEEK_SET) != 0) {
            std::fclose(file);
            return false;
        }
#else
        if (fseeko(file, static_cast<off_t>(offset), SEEK_SET) != 0) {
            std::fclose(file);
            return false;
        }
#endif
    }

    int64_t remaining = total_size - offset;
    if (remaining < 0) {
        std::fclose(file);
        return false;
    }

    std::lock_guard<std::mutex> tguard(transfer_mutex_);
    if (!transfer_curl_) {
        transfer_curl_ = curl_easy_init();
    }
    CURL* curl = static_cast<CURL*>(transfer_curl_);
    if (!curl) {
        std::fclose(file);
        return false;
    }
    curl_easy_reset(curl);

    std::string url;
    if (path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0) {
        url = path;
    } else {
        url = build_url(path);
    }

    char* escaped_name = curl_easy_escape(curl, file_name.c_str(), static_cast<int>(file_name.length()));
    std::string encoded_name = escaped_name ? escaped_name : file_name;
    if (escaped_name) {
        curl_free(escaped_name);
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }
    headers = curl_slist_append(headers, ("X-Upload-Id: " + upload_id).c_str());
    headers = curl_slist_append(headers, ("X-File-Name: " + encoded_name).c_str());
    headers = curl_slist_append(headers, ("X-File-Size: " + std::to_string(total_size)).c_str());
    headers = curl_slist_append(headers, ("X-File-Offset: " + std::to_string(offset)).c_str());
    headers = curl_slist_append(headers, ("X-Batch-Id: " + batch_id).c_str());
    headers = curl_slist_append(headers, ("X-Batch-Index: " + std::to_string(batch_index)).c_str());
    headers = curl_slist_append(headers, ("X-Batch-Total: " + std::to_string(batch_total)).c_str());
    headers = curl_slist_append(headers, "Expect:");
    headers = curl_slist_append(headers, "Connection: keep-alive");

    FileUploadContext ctx;
    ctx.file = file;
    ctx.start_offset = offset;
    ctx.total_size = total_size;
    ctx.cancel_flag = &cancel_flag;
    ctx.progress_cb = &progress_cb;

    FileUploadHeaderContext hdr_ctx;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(remaining));
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, file_upload_read_cb);
    curl_easy_setopt(curl, CURLOPT_READDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_SEEKFUNCTION, file_upload_seek_cb);
    curl_easy_setopt(curl, CURLOPT_SEEKDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out_response_body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, file_upload_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdr_ctx);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, file_upload_xferinfo_cb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 512L * 1024L);
    curl_easy_setopt(curl, CURLOPT_UPLOAD_BUFFERSIZE, 512L * 1024L);
    curl_easy_setopt(curl, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPIDLE, 15L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPINTVL, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, low_speed_limit_);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, low_speed_time_);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    out_http_code = (http_code > 0) ? static_cast<int>(http_code) : hdr_ctx.http_status;
    out_retry_after = hdr_ctx.retry_after;

    curl_slist_free_all(headers);
    std::fclose(file);

    if (cancel_flag.load() || res == CURLE_ABORTED_BY_CALLBACK) {
        return false;
    }

    return (res == CURLE_OK) && (out_http_code == 200);
}

bool HttpClient::get_upload_status(
    const std::string& upload_id,
    int64_t& out_offset,
    int64_t& out_size,
    int& out_http_code,
    int& out_retry_after,
    bool& out_complete
) {
    out_offset = 0;
    out_size = 0;
    out_http_code = 0;
    out_retry_after = 0;
    out_complete = false;

    CURL* curl = curl_easy_init();
    if (!curl) {
        return false;
    }

    std::string url = build_url("/files/upload/" + upload_id);
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, ("X-Pairing-Code: " + code_).c_str());
    if (!client_id_.empty()) {
        headers = curl_slist_append(headers, ("X-Client-Id: " + client_id_).c_str());
    }

    std::string resp_body;
    FileUploadHeaderContext hdr_ctx;

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_USERAGENT, CLIENT_USER_AGENT.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_string_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp_body);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, file_upload_header_cb);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &hdr_ctx);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);

    if (insecure_ || use_https_) {
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, insecure_ ? 0L : 1L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, insecure_ ? 0L : 2L);
        if (insecure_) {
            curl_easy_setopt(curl, CURLOPT_SSL_CIPHER_LIST, "DEFAULT@SECLEVEL=0");
        }
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    out_http_code = (http_code > 0) ? static_cast<int>(http_code) : hdr_ctx.http_status;
    out_retry_after = hdr_ctx.retry_after;

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res == CURLE_OK && out_http_code == 200) {
        JsonValue j = JsonValue::parse(resp_body);
        if (j.has("offset")) {
            out_offset = j.get_int64("offset");
        }
        if (j.has("size")) {
            out_size = j.get_int64("size");
        }
        if (j.has("complete")) {
            out_complete = j.get_bool("complete");
        }
        return true;
    }

    return (res == CURLE_OK);
}

bool HttpClient::get_upload_status(
    const std::string& upload_id,
    int64_t& out_offset,
    int64_t& out_size,
    int& out_http_code,
    int& out_retry_after
) {
    bool complete = false;
    return get_upload_status(upload_id, out_offset, out_size, out_http_code, out_retry_after, complete);
}

}
