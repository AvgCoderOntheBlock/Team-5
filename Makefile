# Makefile for multithreaded web server with SSL support

CXX = g++
CXXFLAGS = -std=c++11 -Wall -Wextra -O2 -pthread

# OpenSSL flags
# macOS with Homebrew OpenSSL
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
    # Homebrew OpenSSL paths (both Intel and Apple Silicon)
    OPENSSL_PREFIX := $(shell brew --prefix openssl 2>/dev/null || echo /usr/local/opt/openssl)
    CXXFLAGS += -I$(OPENSSL_PREFIX)/include
    LDFLAGS = -L$(OPENSSL_PREFIX)/lib -lssl -lcrypto
else
    # Linux - OpenSSL usually in standard paths
    LDFLAGS = -lssl -lcrypto
endif

TARGET = webserver
SOURCE = webserver.cpp

$(TARGET): $(SOURCE)
	$(CXX) $(CXXFLAGS) -o $(TARGET) $(SOURCE) $(LDFLAGS)

clean:
	rm -f $(TARGET)

# Generate self-signed certificate for testing
cert:
	openssl req -x509 -newkey rsa:4096 -keyout server.key -out server.crt -days 365 -nodes \
		-subj "/C=US/ST=State/L=City/O=Organization/CN=localhost"
	@echo "Generated server.crt and server.key for testing"

.PHONY: clean cert
