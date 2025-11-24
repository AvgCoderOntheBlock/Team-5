# Multithreaded Web Server

A high-performance multithreaded HTTP/1.1 web server built with C++11.

## Build Instructions

1. Extract the project to a working directory
2. Open a terminal and navigate to the project directory
3. Build the project using the provided Makefile:
   ```bash
   make
   ```

## Run Instructions

Start the web server with customizable options:

```bash
./webserver --port 8080 --docroot ./www --threads 8 --log server.log
```

Then, open your browser and navigate to:
```
http://localhost:8080/
```

## Command-Line Options

- `--port <number>`: Port number to listen on (default: 8080)
- `--docroot <path>`: Document root directory (default: ./www)
- `--threads <number>`: Number of worker threads (default: 8)
- `--log <filename>`: Log file path (default: server.log)

## Features Implemented

- HTTP/1.1 support for GET and HEAD requests
- Thread pool with bounded blocking queue (backpressure returns HTTP 503)
- Safe path handling to prevent directory traversal attacks
- Static file serving with Content-Type and Content-Length headers
- Synchronized logging with timestamps (server.log)
- Socket read/write timeouts for robustness

## Notes

- Default document root is `./www`, which includes a sample `index.html`
- Test the server by visiting: `http://localhost:8080/`

## Load Testing

You can test server performance with ApacheBench (ab) or a similar tool:

```bash
ab -n 200 -c 20 http://127.0.0.1:8080/
```

## Possible Extensions (Optional)

- Add support for POST requests and implement a simple `/echo` endpoint
- Implement caching for frequently accessed small files
- Add HTTPS support using OpenSSL
- Provide a monitoring dashboard (text-based or GUI)

## Architecture

The server uses:
- **Thread Pool**: A pool of worker threads that handle incoming connections
- **Bounded Blocking Queue**: Limits concurrent requests and provides backpressure
- **Safe Path Handling**: Prevents directory traversal attacks by sanitizing paths
- **Synchronized Logging**: Thread-safe logging with timestamps

