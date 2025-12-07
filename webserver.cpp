// webserver.cpp
// A multithreaded HTTP/1.1 web server with thread pool, safe path handling,
// synchronized logging, file caching, and HTTPS support

#include <iostream>
#include <string>
#include <cstring>
#include <cstdlib>
#include <unistd.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <vector>
#include <thread>
#include <queue>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <ctime>
#include <iomanip>
#include <map>
#include <list>
#include <chrono>
#include <openssl/ssl.h>
#include <openssl/err.h>

// Configuration constants
constexpr int DEFAULT_PORT = 8080;
constexpr int DEFAULT_SSL_PORT = 8443;
constexpr int DEFAULT_THREADS = 8;
constexpr int BACKLOG = 10;
constexpr int MAX_QUEUE_SIZE = 100;
constexpr int SOCKET_TIMEOUT_SEC = 5;

// Cache configuration
constexpr size_t DEFAULT_MAX_CACHE_SIZE = 10 * 1024 * 1024;  // 10 MB total cache
constexpr size_t DEFAULT_MAX_FILE_SIZE = 1 * 1024 * 1024;    // 1 MB max per file

// Global configuration
struct Config {
    int port = DEFAULT_PORT;
    int ssl_port = DEFAULT_SSL_PORT;
    std::string docroot = "./www";
    int num_threads = DEFAULT_THREADS;
    std::string logfile = "server.log";
    std::string ssl_cert = "";
    std::string ssl_key = "";
    bool enable_ssl = false;
    size_t max_cache_size = DEFAULT_MAX_CACHE_SIZE;
    size_t max_file_size = DEFAULT_MAX_FILE_SIZE;
    bool enable_cache = true;
};

// Runtime metrics (simple atomics)
static std::atomic<uint64_t> g_total_requests{0};
static std::atomic<uint64_t> g_total_responses{0};
static std::atomic<uint64_t> g_total_bytes_sent{0};
static std::atomic<uint64_t> g_active_connections{0};
static auto g_start_time = std::chrono::steady_clock::now();
// Path-level metrics: count and total latency in ms
static std::mutex g_metrics_mutex;
static std::map<std::string, std::pair<uint64_t, uint64_t>> g_path_stats; // path -> (count, total_latency_ms)
static std::atomic<uint64_t> g_total_latency_ms{0};

// Basic JSON string escaper for double quotes and backslashes
static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else out += c;
    }
    return out;
}

// Thread-safe logger
class Logger {
private:
    std::ofstream log_file;
    std::mutex log_mutex;

public:
    Logger(const std::string& filename) {
        log_file.open(filename, std::ios::app);
    }

    ~Logger() {
        if (log_file.is_open()) {
            log_file.close();
        }
    }

    void log(const std::string& message) {
        std::lock_guard<std::mutex> lock(log_mutex);
        auto now = std::time(nullptr);
        auto tm = *std::localtime(&now);
        
        log_file << "[" << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "] "
                 << message << std::endl;
        log_file.flush();
        
        // Also print to console
        std::cout << "[" << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "] "
                  << message << std::endl;
    }
};

// Cached file entry
struct CacheEntry {
    std::string content;
    std::string content_type;
    time_t mtime;           // File modification time for invalidation
    size_t size;
};

// Thread-safe LRU File Cache
class FileCache {
private:
    size_t max_cache_size_;
    size_t max_file_size_;
    size_t current_size_;
    
    // LRU list: front = most recently used, back = least recently used
    std::list<std::string> lru_list_;
    
    // Map from path to (cache entry, iterator into lru_list)
    std::map<std::string, std::pair<CacheEntry, std::list<std::string>::iterator>> cache_;
    
    std::mutex mutex_;
    Logger* logger_;

    void evict_if_needed(size_t needed_space) {
        while (current_size_ + needed_space > max_cache_size_ && !lru_list_.empty()) {
            // Evict least recently used
            std::string& lru_path = lru_list_.back();
            auto it = cache_.find(lru_path);
            if (it != cache_.end()) {
                current_size_ -= it->second.first.size;
                logger_->log("Cache evict: " + lru_path);
                cache_.erase(it);
            }
            lru_list_.pop_back();
        }
    }

public:
    FileCache(size_t max_cache_size, size_t max_file_size, Logger* logger)
        : max_cache_size_(max_cache_size), max_file_size_(max_file_size),
          current_size_(0), logger_(logger) {}

    // Try to get file from cache. Returns true if found and valid.
    bool get(const std::string& path, time_t current_mtime, CacheEntry& entry) {
        std::lock_guard<std::mutex> lock(mutex_);
        
        auto it = cache_.find(path);
        if (it == cache_.end()) {
            return false;  // Not in cache
        }
        
        // Check if file was modified
        if (it->second.first.mtime != current_mtime) {
            // File changed, invalidate cache entry
            current_size_ -= it->second.first.size;
            lru_list_.erase(it->second.second);
            cache_.erase(it);
            logger_->log("Cache invalidate (modified): " + path);
            return false;
        }
        
        // Cache hit - move to front of LRU list
        lru_list_.erase(it->second.second);
        lru_list_.push_front(path);
        it->second.second = lru_list_.begin();
        
        entry = it->second.first;
        logger_->log("Cache hit: " + path);
        return true;
    }

    // Add file to cache
    void put(const std::string& path, const CacheEntry& entry) {
        std::lock_guard<std::mutex> lock(mutex_);
        
        // Don't cache files that are too large
        if (entry.size > max_file_size_) {
            logger_->log("Cache skip (too large): " + path);
            return;
        }
        
        // Remove existing entry if present
        auto it = cache_.find(path);
        if (it != cache_.end()) {
            current_size_ -= it->second.first.size;
            lru_list_.erase(it->second.second);
            cache_.erase(it);
        }
        
        // Evict if necessary
        evict_if_needed(entry.size);
        
        // Insert new entry
        lru_list_.push_front(path);
        cache_[path] = std::make_pair(entry, lru_list_.begin());
        current_size_ += entry.size;
        
        logger_->log("Cache store: " + path + " (" + std::to_string(entry.size) + " bytes)");
    }

    size_t size() const {
        return current_size_;
    }

    size_t count() const {
        return cache_.size();
    }
};

// Bounded blocking queue for connection handling
template<typename T>
class BoundedBlockingQueue {
private:
    std::queue<T> queue_;
    std::mutex mutex_;
    std::condition_variable not_full_;
    std::condition_variable not_empty_;
    size_t max_size_;

public:
    BoundedBlockingQueue(size_t max_size) : max_size_(max_size) {}

    bool push(const T& item) {
        std::unique_lock<std::mutex> lock(mutex_);
        if (queue_.size() >= max_size_) {
            return false; // Queue full
        }
        queue_.push(item);
        not_empty_.notify_one();
        return true;
    }

    bool pop(T& item) {
        std::unique_lock<std::mutex> lock(mutex_);
        not_empty_.wait(lock, [this] { return !queue_.empty(); });
        item = queue_.front();
        queue_.pop();
        not_full_.notify_one();
        return true;
    }

    size_t size() {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }
};

// Connection info passed to thread pool
struct Connection {
    int fd;
    SSL* ssl;  // nullptr for non-SSL connections
    bool is_ssl;
};

// Thread pool
class ThreadPool {
private:
    std::vector<std::thread> threads_;
    BoundedBlockingQueue<Connection> queue_;
    std::atomic<bool> stop_;
    Config config_;
    Logger* logger_;
    FileCache* cache_;

    // Read from connection (handles both SSL and plain)
    ssize_t conn_read(Connection& conn, char* buffer, size_t len) {
        if (conn.is_ssl && conn.ssl) {
            return SSL_read(conn.ssl, buffer, len);
        }
        return read(conn.fd, buffer, len);
    }

    // Write to connection (handles both SSL and plain)
    ssize_t conn_write(Connection& conn, const char* buffer, size_t len) {
        ssize_t ret = 0;
        if (conn.is_ssl && conn.ssl) {
            ret = SSL_write(conn.ssl, buffer, (int)len);
        } else {
            ret = send(conn.fd, buffer, len, 0);
        }
        if (ret > 0) {
            g_total_bytes_sent += static_cast<uint64_t>(ret);
        }
        return ret;
    }

    void worker_thread() {
        while (!stop_) {
            Connection conn;
            conn.fd = -1;
            conn.ssl = nullptr;
            conn.is_ssl = false;
            
            if (queue_.pop(conn)) {
                if (conn.fd == -1) {
                    // Shutdown signal
                    break;
                }
                handle_client(conn);
            }
        }
    }

    void handle_client(Connection& conn) {
        auto req_start = std::chrono::steady_clock::now();
        // Set socket timeout
        struct timeval timeout;
        timeout.tv_sec = SOCKET_TIMEOUT_SEC;
        timeout.tv_usec = 0;
        setsockopt(conn.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(conn.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        char buffer[4096] = {0};
        ssize_t bytes_read = conn_read(conn, buffer, sizeof(buffer) - 1);
        
        if (bytes_read <= 0) {
            cleanup_connection(conn);
            return;
        }

        buffer[bytes_read] = '\0';
        std::string request(buffer);

        // Parse HTTP request
        std::istringstream request_stream(request);
        std::string method, path, version;
        request_stream >> method >> path >> version;

        std::string protocol = conn.is_ssl ? "HTTPS" : "HTTP";
        logger_->log(protocol + " Request: " + method + " " + path);

        // Update basic metrics
        g_total_requests++;
        g_active_connections++;

        // Expose runtime metrics at /metrics or /api/metrics
        if (method == "GET" && (path == "/metrics" || path == "/api/metrics")) {
            send_metrics(conn);
            cleanup_connection(conn);
            return;
        }

        // Handle POST requests
        if (method == "POST") {
            
            // Only support the /echo endpoint
            if (path != "/echo") {
                send_error(conn, 404, "Not Found");
                // record small latency for this path
                auto req_end = std::chrono::steady_clock::now();
                auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(req_end - req_start).count();
                {
                    std::lock_guard<std::mutex> lock(g_metrics_mutex);
                    g_path_stats[path].first += 1;
                    g_path_stats[path].second += ms;
                }
                g_total_latency_ms += ms;
                cleanup_connection(conn);
                return;
            }

            // Header ends with \r\n\r\n in HTTP, split headers and body
            size_t header_end = request.find("\r\n\r\n");
            std::string headers, body;

            if (header_end != std::string::npos) {
                headers = request.substr(0, header_end);
                // Ignore the \r\n\r\n sequence for the body
                if (header_end + 4 < request.size()) {
                    body = request.substr(header_end + 4);
                }
            } else {
                headers = request;
            }

            // Find the Content Length header
            int content_length = 0;
            std::istringstream header_stream(headers);
            std::string line;

            while(std::getline(header_stream, line)) {
                // remove carriage return character
                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }

                // Find the Content Length header
                std::string label = "Content-Length:";
                bool match = true;

                if (line.size() < label.size()) {
                    match = false;
                } else {

                    for(size_t i = 0; i < label.size(); i++) {
                        if (std::tolower(line[i]) != std::tolower(label[i])) {
                            match = false;
                            break;
                        }
                    }
                }

                // Retrieve the content length value
                if (match) {
                    std::string length = line.substr(label.size());

                    try {
                        content_length = std::stoi(length);
                    } catch (...) {
                        send_error(conn, 400, "Bad Request");
                        cleanup_connection(conn);
                        return;
                    }
                    break;
                }
            }

            if (content_length < 0) {
                send_error(conn, 400, "Bad Request");
                cleanup_connection(conn);
                return;
            }

            // Read if body is bigger than buffer
            while ((int)body.size() < content_length) {
                ssize_t bytes_read = conn_read(conn, buffer, sizeof(buffer));
                
                if (bytes_read <= 0)
                {
                    break; // issue with read or client
                }

                body.append(buffer, buffer + bytes_read);
            }
            
            // Create echo response
            std::ostringstream response;
            response << "HTTP/1.1 200 OK\r\n";
            response << "Content-Type: text/plain\r\n";
            response << "Content-Length: " << content_length << "\r\n";
            response << "Connection: close\r\n";
            response << "\r\n";
            response << body;

            std::string response_str = response.str();
            conn_write(conn, response_str.c_str(), response_str.size());
            g_total_responses++;
            // record latency for POST /echo
            auto req_end = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(req_end - req_start).count();
            {
                std::lock_guard<std::mutex> lock(g_metrics_mutex);
                g_path_stats[path].first += 1;
                g_path_stats[path].second += ms;
            }
            g_total_latency_ms += ms;
            cleanup_connection(conn);
            return;
        }

        // Handle GET and HEAD requests
        if (method == "GET" || method == "HEAD") {
            // serve_file will measure and record latency for the requested path
            serve_file(conn, path, method == "HEAD");
        } else {
            send_error(conn, 501, "Not Implemented");
            auto req_end = std::chrono::steady_clock::now();
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(req_end - req_start).count();
            {
                std::lock_guard<std::mutex> lock(g_metrics_mutex);
                g_path_stats[path].first += 1;
                g_path_stats[path].second += ms;
            }
            g_total_latency_ms += ms;
        }

        cleanup_connection(conn);
    }

    void cleanup_connection(Connection& conn) {
        if (conn.ssl) {
            SSL_shutdown(conn.ssl);
            SSL_free(conn.ssl);
        }
        close(conn.fd);
        // Decrement active connection counter
        if (g_active_connections > 0) {
            g_active_connections--;
        }
    }

    // Send a small JSON object with runtime metrics
    void send_metrics(Connection& conn) {
        using namespace std::chrono;
        auto uptime = duration_cast<seconds>(steady_clock::now() - g_start_time).count();
        uint64_t total_req = g_total_requests.load();
        uint64_t active_conn = g_active_connections.load();
        uint64_t bytes_sent = g_total_bytes_sent.load();
        size_t cache_bytes = cache_ ? cache_->size() : 0;
        size_t cache_count = cache_ ? cache_->count() : 0;
        size_t queue_sz = queue_.size();
        int threads = config_.num_threads;

        std::ostringstream body;
        body << "{";
        body << "\"uptime_seconds\":" << uptime << ",";
        body << "\"total_requests\":" << total_req << ",";
        body << "\"active_connections\":" << active_conn << ",";
        body << "\"total_bytes_sent\":" << bytes_sent << ",";
        body << "\"cache_bytes\":" << cache_bytes << ",";
        body << "\"cache_entries\":" << cache_count << ",";
        body << "\"queue_size\":" << queue_sz << ",";
        body << "\"threads\":" << threads << ",";
        // global latency
        uint64_t total_resp = g_total_responses.load();
        uint64_t total_latency = g_total_latency_ms.load();
        double avg_latency = total_resp > 0 ? (double)total_latency / (double)total_resp : 0.0;
        body << "\"avg_latency_ms\":" << avg_latency << ",";

        // per-path stats
        body << "\"paths\":{";
        {
            std::lock_guard<std::mutex> lock(g_metrics_mutex);
            bool first = true;
            for (const auto& kv : g_path_stats) {
                if (!first) body << ",";
                first = false;
                const std::string& p = kv.first;
                uint64_t cnt = kv.second.first;
                uint64_t tot_ms = kv.second.second;
                double avg = cnt > 0 ? (double)tot_ms / (double)cnt : 0.0;
                std::string esc = json_escape(p);
                body << "\"" << esc << "\":{\"count\":" << cnt << ",\"avg_ms\":" << avg << "}";
            }
        }
        body << "}";
        body << "}";

        std::string body_str = body.str();
        std::ostringstream response;
        response << "HTTP/1.1 200 OK\r\n";
        response << "Content-Type: application/json\r\n";
        response << "Content-Length: " << body_str.size() << "\r\n";
        response << "Connection: close\r\n";
        response << "\r\n";
        response << body_str;

        std::string response_str = response.str();
        conn_write(conn, response_str.c_str(), response_str.size());
        g_total_responses++;
    }

    void serve_file(Connection& conn, const std::string& request_path, bool head_only) {
        auto file_start = std::chrono::steady_clock::now();
        // Normalize path
        std::string path = request_path;
        if (path == "/") {
            path = "/index.html";
        }

        // Prevent directory traversal
        std::string safe_path = sanitize_path(path);
        if (safe_path.empty()) {
            send_error(conn, 403, "Forbidden");
            return;
        }

        std::string full_path = config_.docroot + safe_path;

        // Check if file exists
        struct stat file_stat;
        if (stat(full_path.c_str(), &file_stat) != 0 || !S_ISREG(file_stat.st_mode)) {
            send_error(conn, 404, "Not Found");
            return;
        }

        // Try to get from cache first
        CacheEntry cache_entry;
        bool from_cache = false;

        if (config_.enable_cache && cache_) {
            from_cache = cache_->get(full_path, file_stat.st_mtime, cache_entry);
        }

        std::string content;
        std::string content_type;
        
        if (from_cache) {
            content = cache_entry.content;
            content_type = cache_entry.content_type;
        } else {
            // Determine Content-Type
            content_type = get_content_type(full_path);

            // Read file if not HEAD request
        if (!head_only) {
            std::ifstream file(full_path, std::ios::binary);
            if (!file) {
                    send_error(conn, 500, "Internal Server Error");
                return;
            }
            std::ostringstream oss;
            oss << file.rdbuf();
            content = oss.str();
                
                // Store in cache
                if (config_.enable_cache && cache_) {
                    CacheEntry new_entry;
                    new_entry.content = content;
                    new_entry.content_type = content_type;
                    new_entry.mtime = file_stat.st_mtime;
                    new_entry.size = content.size();
                    cache_->put(full_path, new_entry);
                }
            }
        }

        // Send HTTP response
        std::ostringstream response;
        response << "HTTP/1.1 200 OK\r\n";
        response << "Content-Type: " << content_type << "\r\n";
        response << "Content-Length: " << file_stat.st_size << "\r\n";
        response << "Connection: close\r\n";
        response << "\r\n";
        
        if (!head_only) {
            response << content;
        }

        std::string response_str = response.str();
        conn_write(conn, response_str.c_str(), response_str.size());

        // record latency for this served path
        auto file_end = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(file_end - file_start).count();
        {
            std::lock_guard<std::mutex> lock(g_metrics_mutex);
            g_path_stats[request_path].first += 1;
            g_path_stats[request_path].second += ms;
        }
        g_total_latency_ms += ms;
        g_total_responses++;
    }

    std::string sanitize_path(const std::string& path) {
        // Remove query string
        size_t query_pos = path.find('?');
        std::string clean_path = (query_pos != std::string::npos) ? 
                                 path.substr(0, query_pos) : path;

        // Remove leading slash for path construction
        if (clean_path.front() == '/') {
            clean_path = clean_path.substr(1);
        }

        // Prevent directory traversal
        if (clean_path.find("..") != std::string::npos) {
            return "";
        }

        // Prevent absolute paths
        if (!clean_path.empty() && clean_path.front() == '/') {
            return "";
        }

        return "/" + clean_path;
    }

    std::string get_content_type(const std::string& file_path) {
        size_t dot_pos = file_path.find_last_of('.');
        if (dot_pos == std::string::npos) {
            return "application/octet-stream";
        }

        std::string extension = file_path.substr(dot_pos + 1);
        std::transform(extension.begin(), extension.end(), extension.begin(), ::tolower);

        static std::map<std::string, std::string> content_types = {
            {"html", "text/html"},
            {"htm", "text/html"},
            {"css", "text/css"},
            {"js", "application/javascript"},
            {"json", "application/json"},
            {"png", "image/png"},
            {"jpg", "image/jpeg"},
            {"jpeg", "image/jpeg"},
            {"gif", "image/gif"},
            {"svg", "image/svg+xml"},
            {"txt", "text/plain"},
            {"pdf", "application/pdf"},
            {"xml", "application/xml"},
            {"ico", "image/x-icon"},
            {"woff", "font/woff"},
            {"woff2", "font/woff2"},
            {"ttf", "font/ttf"},
        };

        auto it = content_types.find(extension);
        return (it != content_types.end()) ? it->second : "application/octet-stream";
    }

    void send_error(Connection& conn, int code, const std::string& message) {
        std::ostringstream response;
        response << "HTTP/1.1 " << code << " " << message << "\r\n";
        response << "Content-Type: text/plain\r\n";
        response << "Content-Length: " << message.length() << "\r\n";
        response << "Connection: close\r\n";
        response << "\r\n";
        response << message;

        std::string response_str = response.str();
        conn_write(conn, response_str.c_str(), response_str.size());
        g_total_responses++;
    }

public:
    ThreadPool(const Config& config, Logger* logger, FileCache* cache) 
        : queue_(MAX_QUEUE_SIZE), stop_(false), config_(config), logger_(logger), cache_(cache) {
        for (int i = 0; i < config.num_threads; ++i) {
            threads_.emplace_back(&ThreadPool::worker_thread, this);
        }
    }

    ~ThreadPool() {
        stop_ = true;
        // Wake up all threads
        for (size_t i = 0; i < threads_.size(); ++i) {
            Connection dummy;
            dummy.fd = -1;
            dummy.ssl = nullptr;
            dummy.is_ssl = false;
            queue_.push(dummy);
        }
        for (auto& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    bool submit(const Connection& conn) {
        if (queue_.size() >= MAX_QUEUE_SIZE) {
            return false; // Queue full - backpressure
        }
        return queue_.push(conn);
    }
};

// Initialize OpenSSL
void init_openssl() {
    SSL_load_error_strings();
    OpenSSL_add_ssl_algorithms();
}

// Cleanup OpenSSL
void cleanup_openssl() {
    EVP_cleanup();
}

// Create SSL context
SSL_CTX* create_ssl_context() {
    const SSL_METHOD* method = TLS_server_method();
    SSL_CTX* ctx = SSL_CTX_new(method);
    
    if (!ctx) {
        ERR_print_errors_fp(stderr);
        return nullptr;
    }
    
    return ctx;
}

// Configure SSL context with certificate and key
bool configure_ssl_context(SSL_CTX* ctx, const std::string& cert_file, const std::string& key_file) {
    if (SSL_CTX_use_certificate_file(ctx, cert_file.c_str(), SSL_FILETYPE_PEM) <= 0) {
        ERR_print_errors_fp(stderr);
        return false;
    }
    
    if (SSL_CTX_use_PrivateKey_file(ctx, key_file.c_str(), SSL_FILETYPE_PEM) <= 0) {
        ERR_print_errors_fp(stderr);
        return false;
    }
    
    // Verify private key matches certificate
    if (!SSL_CTX_check_private_key(ctx)) {
        std::cerr << "Private key does not match the public certificate" << std::endl;
        return false;
    }
    
    return true;
}

// Parse command-line arguments
Config parse_args(int argc, char* argv[]) {
    Config config;
    
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        
        if (arg == "--port" && i + 1 < argc) {
            config.port = std::stoi(argv[++i]);
        } else if (arg == "--ssl-port" && i + 1 < argc) {
            config.ssl_port = std::stoi(argv[++i]);
        } else if (arg == "--docroot" && i + 1 < argc) {
            config.docroot = argv[++i];
        } else if (arg == "--threads" && i + 1 < argc) {
            config.num_threads = std::stoi(argv[++i]);
        } else if (arg == "--log" && i + 1 < argc) {
            config.logfile = argv[++i];
        } else if (arg == "--ssl-cert" && i + 1 < argc) {
            config.ssl_cert = argv[++i];
            config.enable_ssl = true;
        } else if (arg == "--ssl-key" && i + 1 < argc) {
            config.ssl_key = argv[++i];
        } else if (arg == "--max-cache-size" && i + 1 < argc) {
            config.max_cache_size = std::stoul(argv[++i]);
        } else if (arg == "--max-file-size" && i + 1 < argc) {
            config.max_file_size = std::stoul(argv[++i]);
        } else if (arg == "--no-cache") {
            config.enable_cache = false;
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: webserver [options]\n"
                      << "Options:\n"
                      << "  --port <number>        HTTP port (default: 8080)\n"
                      << "  --ssl-port <number>    HTTPS port (default: 8443)\n"
                      << "  --docroot <path>       Document root (default: ./www)\n"
                      << "  --threads <number>     Worker threads (default: 8)\n"
                      << "  --log <filename>       Log file (default: server.log)\n"
                      << "  --ssl-cert <path>      SSL certificate file (enables HTTPS)\n"
                      << "  --ssl-key <path>       SSL private key file\n"
                      << "  --max-cache-size <bytes>  Max cache size (default: 10MB)\n"
                      << "  --max-file-size <bytes>   Max file size to cache (default: 1MB)\n"
                      << "  --no-cache             Disable file caching\n"
                      << "  --help, -h             Show this help\n";
            exit(0);
        }
    }
    
    return config;
}

// Create and bind a server socket
int create_server_socket(int port) {
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1) {
        perror("socket failed");
        return -1;
    }

    // Allow address reuse
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt failed");
        close(server_fd);
        return -1;
    }

    // Bind to port
    struct sockaddr_in address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr*)&address, sizeof(address)) < 0) {
        perror("bind failed");
        close(server_fd);
        return -1;
    }

    // Listen for connections
    if (listen(server_fd, BACKLOG) < 0) {
        perror("listen failed");
        close(server_fd);
        return -1;
    }

    return server_fd;
}

// Accept thread for HTTP connections
void http_accept_thread(int server_fd, ThreadPool* pool, Logger* logger) {
    while (true) {
        struct sockaddr_in client_address;
        socklen_t addrlen = sizeof(client_address);
        
        int client_fd = accept(server_fd, (struct sockaddr*)&client_address, &addrlen);
        if (client_fd < 0) {
            perror("HTTP accept failed");
            continue;
        }

        Connection conn;
        conn.fd = client_fd;
        conn.ssl = nullptr;
        conn.is_ssl = false;

        // Submit to thread pool
        if (!pool->submit(conn)) {
            // Queue full - send 503 Service Unavailable
            std::string error_response = 
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: text/plain\r\n"
                "Content-Length: 19\r\n"
                "Connection: close\r\n"
                "\r\n"
                "Service Unavailable";
            send(client_fd, error_response.c_str(), error_response.size(), 0);
            close(client_fd);
            logger->log("HTTP queue full - rejected connection");
        }
    }
}

// Accept thread for HTTPS connections
void https_accept_thread(int server_fd, SSL_CTX* ssl_ctx, ThreadPool* pool, Logger* logger) {
    while (true) {
        struct sockaddr_in client_address;
        socklen_t addrlen = sizeof(client_address);
        
        int client_fd = accept(server_fd, (struct sockaddr*)&client_address, &addrlen);
        if (client_fd < 0) {
            perror("HTTPS accept failed");
            continue;
        }

        // Create SSL connection
        SSL* ssl = SSL_new(ssl_ctx);
        SSL_set_fd(ssl, client_fd);

        // Perform SSL handshake
        if (SSL_accept(ssl) <= 0) {
            ERR_print_errors_fp(stderr);
            logger->log("HTTPS handshake failed");
            SSL_free(ssl);
            close(client_fd);
            continue;
        }

        Connection conn;
        conn.fd = client_fd;
        conn.ssl = ssl;
        conn.is_ssl = true;

        // Submit to thread pool
        if (!pool->submit(conn)) {
            // Queue full - send 503 Service Unavailable
            std::string error_response = 
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: text/plain\r\n"
                "Content-Length: 19\r\n"
                "Connection: close\r\n"
                "\r\n"
                "Service Unavailable";
            SSL_write(ssl, error_response.c_str(), error_response.size());
            SSL_shutdown(ssl);
            SSL_free(ssl);
            close(client_fd);
            logger->log("HTTPS queue full - rejected connection");
        }
    }
}

int main(int argc, char* argv[]) {
    Config config = parse_args(argc, argv);
    
    Logger logger(config.logfile);
    logger.log("Starting web server");
    logger.log("Document root: " + config.docroot);
    logger.log("Threads: " + std::to_string(config.num_threads));
    
    if (config.enable_cache) {
        logger.log("Cache enabled: max " + std::to_string(config.max_cache_size / 1024 / 1024) + 
                   " MB, max file " + std::to_string(config.max_file_size / 1024) + " KB");
    } else {
        logger.log("Cache disabled");
    }

    // Initialize file cache
    FileCache* cache = nullptr;
    if (config.enable_cache) {
        cache = new FileCache(config.max_cache_size, config.max_file_size, &logger);
    }

    // Create HTTP socket
    int http_fd = create_server_socket(config.port);
    if (http_fd == -1) {
        logger.log("Failed to create HTTP socket");
        exit(EXIT_FAILURE);
    }
    logger.log("HTTP server listening on port " + std::to_string(config.port));

    // Initialize SSL if enabled
    SSL_CTX* ssl_ctx = nullptr;
    int https_fd = -1;
    
    if (config.enable_ssl) {
        if (config.ssl_key.empty()) {
            logger.log("SSL key file not specified (use --ssl-key)");
            close(http_fd);
            exit(EXIT_FAILURE);
        }
        
        init_openssl();
        ssl_ctx = create_ssl_context();
        
        if (!ssl_ctx) {
            logger.log("Failed to create SSL context");
            close(http_fd);
            exit(EXIT_FAILURE);
        }
        
        if (!configure_ssl_context(ssl_ctx, config.ssl_cert, config.ssl_key)) {
            logger.log("Failed to configure SSL context - check certificate and key files");
            SSL_CTX_free(ssl_ctx);
            close(http_fd);
            exit(EXIT_FAILURE);
        }
        
        https_fd = create_server_socket(config.ssl_port);
        if (https_fd == -1) {
            logger.log("Failed to create HTTPS socket");
            SSL_CTX_free(ssl_ctx);
            close(http_fd);
            exit(EXIT_FAILURE);
        }
        
        logger.log("HTTPS server listening on port " + std::to_string(config.ssl_port));
    }

    // Create thread pool
    ThreadPool pool(config, &logger, cache);

    // Start accept threads
    std::thread http_thread(http_accept_thread, http_fd, &pool, &logger);
    
    std::thread* https_thread = nullptr;
    if (config.enable_ssl) {
        https_thread = new std::thread(https_accept_thread, https_fd, ssl_ctx, &pool, &logger);
    }

    // Wait for threads (they run forever)
    http_thread.join();
    if (https_thread) {
        https_thread->join();
        delete https_thread;
    }

    // Cleanup
    close(http_fd);
    if (https_fd != -1) {
        close(https_fd);
    }
    if (ssl_ctx) {
        SSL_CTX_free(ssl_ctx);
        cleanup_openssl();
    }
    if (cache) {
        delete cache;
    }

    return 0;
}
