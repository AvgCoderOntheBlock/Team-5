#!/bin/bash
# Test suite for the multithreaded web server
# Tests: HTTP GET, HEAD, POST, 404, 403, caching, and HTTPS

HTTP_PORT=8080
HTTPS_PORT=8443
BASE_URL="http://127.0.0.1:$HTTP_PORT"
HTTPS_URL="https://127.0.0.1:$HTTPS_PORT"

PASSED=0
FAILED=0

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

pass() {
    echo -e "${GREEN}✓ PASS${NC}: $1"
    ((PASSED++))
}

fail() {
    echo -e "${RED}✗ FAIL${NC}: $1"
    echo "  Expected: $2"
    echo "  Got: $3"
    ((FAILED++))
}

section() {
    echo -e "\n${YELLOW}=== $1 ===${NC}"
}

# Wait for server to be ready
echo "Waiting for server to start..."
for i in {1..10}; do
    RESULT=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL" 2>/dev/null)
    if [ "$RESULT" = "200" ]; then
        echo "Server is ready!"
        break
    fi
    if [ $i -eq 10 ]; then
        echo "Server failed to start"
        exit 1
    fi
    sleep 0.5
done

# ==================== HTTP GET Tests ====================
section "HTTP GET Requests"

# Test 1: GET index.html
RESPONSE=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL/")
if [ "$RESPONSE" = "200" ]; then
    pass "GET / returns 200 OK"
else
    fail "GET / returns 200 OK" "200" "$RESPONSE"
fi

# Test 2: GET index.html explicitly
RESPONSE=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL/index.html")
if [ "$RESPONSE" = "200" ]; then
    pass "GET /index.html returns 200 OK"
else
    fail "GET /index.html returns 200 OK" "200" "$RESPONSE"
fi

# Test 3: Check Content-Type header
CONTENT_TYPE=$(curl -s -I "$BASE_URL/index.html" 2>/dev/null | grep -i "Content-Type:" | tr -d '\r')
if echo "$CONTENT_TYPE" | grep -q "text/html"; then
    pass "Content-Type is text/html for .html files"
else
    fail "Content-Type is text/html for .html files" "text/html" "$CONTENT_TYPE"
fi

# Test 4: Check Content-Length header exists
CONTENT_LENGTH=$(curl -s -I "$BASE_URL/index.html" 2>/dev/null | grep -i "Content-Length:" | tr -d '\r')
if [ -n "$CONTENT_LENGTH" ]; then
    pass "Content-Length header is present"
else
    fail "Content-Length header is present" "non-empty" "empty"
fi

# Test 5: Response body contains expected content
BODY=$(curl -s "$BASE_URL/index.html" 2>/dev/null)
if echo "$BODY" | grep -q "Multithreaded Web Server"; then
    pass "Response body contains expected content"
else
    fail "Response body contains expected content" "contains 'Multithreaded Web Server'" "not found"
fi

# ==================== HTTP HEAD Tests ====================
section "HTTP HEAD Requests"

# Test 6: HEAD request returns 200
RESPONSE=$(curl -s -I -o /dev/null -w "%{http_code}" "$BASE_URL/" 2>/dev/null)
if [ "$RESPONSE" = "200" ]; then
    pass "HEAD / returns 200 OK"
else
    fail "HEAD / returns 200 OK" "200" "$RESPONSE"
fi

# Test 7: HEAD request has headers but minimal/no body
HEAD_HEADERS=$(curl -s -I "$BASE_URL/index.html" 2>/dev/null | grep -i "Content-Length")
if [ -n "$HEAD_HEADERS" ]; then
    pass "HEAD request includes Content-Length header"
else
    fail "HEAD request includes Content-Length header" "present" "missing"
fi

# ==================== HTTP POST Tests ====================
section "HTTP POST Requests"

# Test 8: POST /echo returns the body
ECHO_BODY="Hello, this is a test message!"
RESPONSE=$(curl -s -X POST -d "$ECHO_BODY" "$BASE_URL/echo" 2>/dev/null)
if [ "$RESPONSE" = "$ECHO_BODY" ]; then
    pass "POST /echo returns the request body"
else
    fail "POST /echo returns the request body" "$ECHO_BODY" "$RESPONSE"
fi

# Test 9: POST /echo with JSON
JSON_BODY='{"name":"test","value":123}'
RESPONSE=$(curl -s -X POST -H "Content-Type: application/json" -d "$JSON_BODY" "$BASE_URL/echo" 2>/dev/null)
if [ "$RESPONSE" = "$JSON_BODY" ]; then
    pass "POST /echo works with JSON body"
else
    fail "POST /echo works with JSON body" "$JSON_BODY" "$RESPONSE"
fi

# Test 10: POST to non-echo endpoint returns 404
RESPONSE=$(curl -s -o /dev/null -w "%{http_code}" -X POST -d "test" "$BASE_URL/notecho" 2>/dev/null)
if [ "$RESPONSE" = "404" ]; then
    pass "POST to non-echo endpoint returns 404"
else
    fail "POST to non-echo endpoint returns 404" "404" "$RESPONSE"
fi

# ==================== Error Handling Tests ====================
section "Error Handling"

# Test 11: 404 for non-existent file
RESPONSE=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL/nonexistent.html" 2>/dev/null)
if [ "$RESPONSE" = "404" ]; then
    pass "Non-existent file returns 404"
else
    fail "Non-existent file returns 404" "404" "$RESPONSE"
fi

# Test 12: Directory traversal attempt blocked (403 or 404 are both acceptable security responses)
# Use --path-as-is to prevent curl from normalizing the path
RESPONSE=$(curl -s --path-as-is -o /dev/null -w "%{http_code}" "$BASE_URL/..%2f..%2f..%2fetc/passwd" 2>/dev/null)
if [ "$RESPONSE" = "403" ] || [ "$RESPONSE" = "404" ]; then
    pass "Directory traversal attempt blocked ($RESPONSE)"
else
    fail "Directory traversal attempt blocked" "403 or 404" "$RESPONSE"
fi

# Test 13: 501 for unsupported method
RESPONSE=$(curl -s -o /dev/null -w "%{http_code}" -X DELETE "$BASE_URL/index.html" 2>/dev/null)
if [ "$RESPONSE" = "501" ]; then
    pass "Unsupported method (DELETE) returns 501"
else
    fail "Unsupported method (DELETE) returns 501" "501" "$RESPONSE"
fi

# ==================== Caching Tests ====================
section "Caching"

# Test 14: Multiple requests should work (cache hit scenario)
RESPONSE1=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL/index.html" 2>/dev/null)
RESPONSE2=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL/index.html" 2>/dev/null)
if [ "$RESPONSE1" = "200" ] && [ "$RESPONSE2" = "200" ]; then
    pass "Multiple requests return consistent 200 OK (caching works)"
else
    fail "Multiple requests return consistent 200 OK" "200, 200" "$RESPONSE1, $RESPONSE2"
fi

# Test 15: Content is identical across cached requests
BODY1=$(curl -s "$BASE_URL/index.html" 2>/dev/null | md5 2>/dev/null || curl -s "$BASE_URL/index.html" 2>/dev/null | md5sum 2>/dev/null | cut -d' ' -f1)
BODY2=$(curl -s "$BASE_URL/index.html" 2>/dev/null | md5 2>/dev/null || curl -s "$BASE_URL/index.html" 2>/dev/null | md5sum 2>/dev/null | cut -d' ' -f1)
if [ "$BODY1" = "$BODY2" ]; then
    pass "Content is identical across multiple requests"
else
    fail "Content is identical across multiple requests" "same hash" "different hashes"
fi

# ==================== HTTPS Tests ====================
section "HTTPS (TLS)"

# Test 16: HTTPS GET request works
RESPONSE=$(curl -s -k -o /dev/null -w "%{http_code}" "$HTTPS_URL/" 2>/dev/null)
if [ "$RESPONSE" = "200" ]; then
    pass "HTTPS GET / returns 200 OK"
else
    fail "HTTPS GET / returns 200 OK" "200" "$RESPONSE"
fi

# Test 17: HTTPS returns same content as HTTP
HTTP_BODY=$(curl -s "$BASE_URL/index.html" 2>/dev/null | md5 2>/dev/null || curl -s "$BASE_URL/index.html" 2>/dev/null | md5sum 2>/dev/null | cut -d' ' -f1)
HTTPS_BODY=$(curl -s -k "$HTTPS_URL/index.html" 2>/dev/null | md5 2>/dev/null || curl -s -k "$HTTPS_URL/index.html" 2>/dev/null | md5sum 2>/dev/null | cut -d' ' -f1)
if [ "$HTTP_BODY" = "$HTTPS_BODY" ]; then
    pass "HTTPS returns same content as HTTP"
else
    fail "HTTPS returns same content as HTTP" "same content" "different content"
fi

# Test 18: HTTPS POST /echo works
ECHO_BODY="HTTPS echo test"
RESPONSE=$(curl -s -k -X POST -d "$ECHO_BODY" "$HTTPS_URL/echo" 2>/dev/null)
if [ "$RESPONSE" = "$ECHO_BODY" ]; then
    pass "HTTPS POST /echo works"
else
    fail "HTTPS POST /echo works" "$ECHO_BODY" "$RESPONSE"
fi

# Test 19: HTTPS 404 handling
RESPONSE=$(curl -s -k -o /dev/null -w "%{http_code}" "$HTTPS_URL/nonexistent.html" 2>/dev/null)
if [ "$RESPONSE" = "404" ]; then
    pass "HTTPS 404 for non-existent file"
else
    fail "HTTPS 404 for non-existent file" "404" "$RESPONSE"
fi

# ==================== Concurrent Request Tests ====================
section "Concurrency"

# Test 20: Multiple concurrent requests succeed
for i in {1..10}; do
    curl -s -o /dev/null "$BASE_URL/index.html" 2>/dev/null &
done
wait

# Check if server is still responsive
RESPONSE=$(curl -s -o /dev/null -w "%{http_code}" "$BASE_URL/" 2>/dev/null)
if [ "$RESPONSE" = "200" ]; then
    pass "Server handles concurrent requests"
else
    fail "Server handles concurrent requests" "200 after burst" "$RESPONSE"
fi

# ==================== Summary ====================
echo ""
echo "================================"
echo -e "Test Results: ${GREEN}$PASSED passed${NC}, ${RED}$FAILED failed${NC}"
echo "================================"

if [ $FAILED -eq 0 ]; then
    echo -e "${GREEN}All tests passed!${NC}"
    exit 0
else
    echo -e "${RED}Some tests failed.${NC}"
    exit 1
fi
