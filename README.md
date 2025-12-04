# Multithreaded Web Server

A high-performance multithreaded HTTP/1.1 web server built with C++11, featuring file caching and HTTPS support.

## Build Instructions

1. Extract the project to a working directory
2. Open a terminal and navigate to the project directory
3. Build the project using the provided Makefile:
   ```bash
   make
   ```

**Note:** OpenSSL development libraries are required for HTTPS support.
- **macOS:** `brew install openssl`
- **Ubuntu/Debian:** `sudo apt-get install libssl-dev`
- **CentOS/RHEL:** `sudo yum install openssl-devel`

## Run Instructions

### Basic HTTP Server

Start the web server with customizable options:

```bash
./webserver --port 8080 --docroot ./www --threads 8 --log server.log
```

Then, open your browser and navigate to:
```
http://localhost:8080/
```

### With HTTPS Support

1. Generate a self-signed certificate for testing:
   ```bash
   make cert
   ```
   This creates `server.crt` and `server.key` files.

2. Start the server with SSL enabled:
   ```bash
   ./webserver --port 8080 --ssl-port 8443 --ssl-cert server.crt --ssl-key server.key
   ```

3. Access the secure server at:
   ```
   https://localhost:8443/
   ```
   (Your browser will warn about the self-signed certificate - this is expected for testing)

## Command-Line Options

| Option | Description | Default |
|--------|-------------|---------|
| `--port <number>` | HTTP port number | 8080 |
| `--ssl-port <number>` | HTTPS port number | 8443 |
| `--docroot <path>` | Document root directory | ./www |
| `--threads <number>` | Number of worker threads | 8 |
| `--log <filename>` | Log file path | server.log |
| `--ssl-cert <path>` | SSL certificate file (enables HTTPS) | - |
| `--ssl-key <path>` | SSL private key file | - |
| `--max-cache-size <bytes>` | Maximum total cache size | 10485760 (10 MB) |
| `--max-file-size <bytes>` | Maximum file size to cache | 1048576 (1 MB) |
| `--no-cache` | Disable file caching | - |
| `--help, -h` | Show help message | - |

## Features Implemented

### Core Features
- HTTP/1.1 support for GET and HEAD requests
- POST request support with `/echo` endpoint
- Thread pool with bounded blocking queue (backpressure returns HTTP 503)
- Safe path handling to prevent directory traversal attacks
- Static file serving with Content-Type and Content-Length headers
- Synchronized logging with timestamps (server.log)
- Socket read/write timeouts for robustness

### File Caching
- LRU (Least Recently Used) cache eviction policy
- Configurable maximum cache size (default: 10 MB)
- Configurable maximum file size for caching (default: 1 MB)
- Automatic cache invalidation when files are modified
- Thread-safe cache access
- Cache can be disabled with `--no-cache` flag

### HTTPS Support
- TLS encryption using OpenSSL
- Separate HTTP and HTTPS ports (both can run simultaneously)
- Certificate and private key file loading
- Secure SSL/TLS handshake handling

## Load Testing

You can test server performance with ApacheBench (ab) or a similar tool:

```bash
# Test HTTP
ab -n 200 -c 20 http://127.0.0.1:8080/

# Test HTTPS (if enabled)
ab -n 200 -c 20 https://127.0.0.1:8443/
```

## Architecture

The server uses:
- **Thread Pool**: A pool of worker threads that handle incoming connections
- **Bounded Blocking Queue**: Limits concurrent requests and provides backpressure
- **LRU File Cache**: Caches frequently accessed small files in memory
- **Safe Path Handling**: Prevents directory traversal attacks by sanitizing paths
- **Synchronized Logging**: Thread-safe logging with timestamps
- **SSL/TLS Support**: Secure connections via OpenSSL

## Example Usage

```bash
# Simple HTTP server
./webserver

# HTTP server on custom port with more threads
./webserver --port 3000 --threads 16

# HTTP + HTTPS server with custom cache settings
./webserver --port 8080 --ssl-port 8443 \
    --ssl-cert server.crt --ssl-key server.key \
    --max-cache-size 52428800 --max-file-size 5242880

# Server without caching
./webserver --no-cache
```

## Notes

- Default document root is `./www`, which includes a sample `index.html`
- Test the server by visiting: `http://localhost:8080/`
- For production use, obtain a proper SSL certificate from a Certificate Authority
- The self-signed certificate (`make cert`) is only for testing purposes
