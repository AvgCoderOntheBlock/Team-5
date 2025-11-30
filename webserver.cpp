// webserver.cpp
// A multithreaded HTTP/1.1 web server with thread pool, safe path handling,
// and synchronized logging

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

// Configuration constants
constexpr int DEFAULT_PORT = 8080;
constexpr int DEFAULT_THREADS = 8;
constexpr int BACKLOG = 10;
constexpr int MAX_QUEUE_SIZE = 100;
constexpr int SOCKET_TIMEOUT_SEC = 5;

// Global configuration
struct Config {
    int port = DEFAULT_PORT;
    std::string docroot = "./www";
    int num_threads = DEFAULT_THREADS;
    std::string logfile = "server.log";
};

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

// Thread pool
class ThreadPool {
private:
    std::vector<std::thread> threads_;
    BoundedBlockingQueue<int> queue_;
    std::atomic<bool> stop_;
    Config config_;
    Logger* logger_;

    void worker_thread() {
        while (!stop_) {
            int client_fd = -1;
            if (queue_.pop(client_fd)) {
                if (client_fd == -1) {
                    // Shutdown signal
                    break;
                }
                handle_client(client_fd);
            }
        }
    }

    void handle_client(int client_fd) {
        // Set socket timeout
        struct timeval timeout;
        timeout.tv_sec = SOCKET_TIMEOUT_SEC;
        timeout.tv_usec = 0;
        setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        char buffer[4096] = {0};
        ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer) - 1);
        
        if (bytes_read <= 0) {
            close(client_fd);
            return;
        }

        buffer[bytes_read] = '\0';
        std::string request(buffer);

        // Parse HTTP request
        std::istringstream request_stream(request);
        std::string method, path, version;
        request_stream >> method >> path >> version;

        logger_->log("Request: " + method + " " + path);

        // Handle POST requests
        if (method == "POST") {
            
            // Only support the /echo endpoint
            if (path != "/echo") {
                send_error(client_fd, 404, "Not Found");
                close(client_fd);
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
                        send_error(client_fd, 400, "Bad Request");
                        close(client_fd);
                        return;
                    }
                    break;
                }
            }

            if (content_length < 0) {
                send_error(client_fd, 400, "Bad Request");
                close(client_fd);
                return;
            }

            // Read if body is bigger than buffer
            while ((int)body.size() < content_length) {
                ssize_t bytes_read = read(client_fd, buffer, sizeof(buffer));
                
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
            send(client_fd, response_str.c_str(), response_str.size(), 0);
            close(client_fd);
            return;
        }

        // Handle GET and HEAD requests
        if (method == "GET" || method == "HEAD") {
            serve_file(client_fd, path, method == "HEAD");
        } else {
            send_error(client_fd, 501, "Not Implemented");
        }

        close(client_fd);
    }

    void serve_file(int client_fd, const std::string& request_path, bool head_only) {
        // Normalize path
        std::string path = request_path;
        if (path == "/") {
            path = "/index.html";
        }

        // Prevent directory traversal
        std::string safe_path = sanitize_path(path);
        if (safe_path.empty()) {
            send_error(client_fd, 403, "Forbidden");
            return;
        }

        std::string full_path = config_.docroot + safe_path;

        // Check if file exists
        struct stat file_stat;
        if (stat(full_path.c_str(), &file_stat) != 0 || !S_ISREG(file_stat.st_mode)) {
            send_error(client_fd, 404, "Not Found");
            return;
        }

        // Determine Content-Type
        std::string content_type = get_content_type(full_path);

        // Read file if not HEAD request
        std::string content;
        if (!head_only) {
            std::ifstream file(full_path, std::ios::binary);
            if (!file) {
                send_error(client_fd, 500, "Internal Server Error");
                return;
            }
            std::ostringstream oss;
            oss << file.rdbuf();
            content = oss.str();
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
        send(client_fd, response_str.c_str(), response_str.size(), 0);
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
        if (clean_path.front() == '/') {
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
        };

        auto it = content_types.find(extension);
        return (it != content_types.end()) ? it->second : "application/octet-stream";
    }

    void send_error(int client_fd, int code, const std::string& message) {
        std::ostringstream response;
        response << "HTTP/1.1 " << code << " " << message << "\r\n";
        response << "Content-Type: text/plain\r\n";
        response << "Content-Length: " << message.length() << "\r\n";
        response << "Connection: close\r\n";
        response << "\r\n";
        response << message;

        std::string response_str = response.str();
        send(client_fd, response_str.c_str(), response_str.size(), 0);
    }

public:
    ThreadPool(const Config& config, Logger* logger) 
        : queue_(MAX_QUEUE_SIZE), stop_(false), config_(config), logger_(logger) {
        for (int i = 0; i < config.num_threads; ++i) {
            threads_.emplace_back(&ThreadPool::worker_thread, this);
        }
    }

    ~ThreadPool() {
        stop_ = true;
        // Wake up all threads
        for (size_t i = 0; i < threads_.size(); ++i) {
            int dummy = -1;
            queue_.push(dummy);
        }
        for (auto& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    bool submit(int client_fd) {
        if (queue_.size() >= MAX_QUEUE_SIZE) {
            return false; // Queue full - backpressure
        }
        return queue_.push(client_fd);
    }
};

// Parse command-line arguments
Config parse_args(int argc, char* argv[]) {
    Config config;
    
    for (int i = 1; i < argc; i += 2) {
        if (i + 1 >= argc) break;
        
        std::string arg = argv[i];
        std::string value = argv[i + 1];
        
        if (arg == "--port") {
            config.port = std::stoi(value);
        } else if (arg == "--docroot") {
            config.docroot = value;
        } else if (arg == "--threads") {
            config.num_threads = std::stoi(value);
        } else if (arg == "--log") {
            config.logfile = value;
        }
    }
    
    return config;
}

int main(int argc, char* argv[]) {
    Config config = parse_args(argc, argv);
    
    Logger logger(config.logfile);
    logger.log("Starting web server on port " + std::to_string(config.port));
    logger.log("Document root: " + config.docroot);
    logger.log("Threads: " + std::to_string(config.num_threads));

    // Create socket
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == -1) {
        perror("socket failed");
        exit(EXIT_FAILURE);
    }

    // Allow address reuse
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt failed");
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    // Bind to port
    struct sockaddr_in address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(config.port);

    if (bind(server_fd, (struct sockaddr*)&address, sizeof(address)) < 0) {
        perror("bind failed");
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    // Listen for connections
    if (listen(server_fd, BACKLOG) < 0) {
        perror("listen failed");
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    logger.log("Server listening on port " + std::to_string(config.port));

    // Create thread pool
    ThreadPool pool(config, &logger);

    // Accept connections
    while (true) {
        struct sockaddr_in client_address;
        socklen_t addrlen = sizeof(client_address);
        
        int client_fd = accept(server_fd, (struct sockaddr*)&client_address, &addrlen);
        if (client_fd < 0) {
            perror("accept failed");
            continue;
        }

        // Submit to thread pool
        if (!pool.submit(client_fd)) {
            // Queue full - send 503 Service Unavailable
            std::string error_response = 
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: text/plain\r\n"
                "Content-Length: 19\r\n"
                "Connection: close\r\n"
                "\r\n"
                "Service Unavailable\n";
            send(client_fd, error_response.c_str(), error_response.size(), 0);
            close(client_fd);
            logger.log("Queue full - rejected connection");
        }
    }

    close(server_fd);
    return 0;
}

