// Telemetry client implementation: simple HTTP polling of /v1/telemetry.

#include "panel/telemetry_client.hpp"
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include <cstring>
#include <sstream>
#include <iostream>

namespace ariadne::panel {

TelemetryClient::TelemetryClient(const std::string& host, int port)
    : host_(host), port_(port) {}

bool TelemetryClient::http_get(const std::string& path, std::string& out) {
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return false;
    
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port_);
    inet_pton(AF_INET, host_.c_str(), &addr.sin_addr);
    
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(sock);
        return false;
    }
    
    std::ostringstream req;
    req << "GET " << path << " HTTP/1.1\r\n"
        << "Host: " << host_ << ":" << port_ << "\r\n"
        << "Connection: close\r\n"
        << "\r\n";
    
    std::string request = req.str();
    if (send(sock, request.c_str(), request.size(), 0) < 0) {
        close(sock);
        return false;
    }
    
    char buf[8192];
    out.clear();
    while (true) {
        ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, n);
    }
    
    close(sock);
    
    // Find the end of headers and extract body.
    size_t header_end = out.find("\r\n\r\n");
    if (header_end == std::string::npos) return false;
    
    out = out.substr(header_end + 4);
    return true;
}

bool TelemetryClient::poll(TelemetrySnapshot& out) {
    std::string body;
    if (!http_get("/v1/telemetry", body)) {
        return false;
    }
    
    // Parse JSON (minimal parser for the telemetry shape).
    // For now, just store the raw JSON and let the renderer parse it.
    // TODO: proper JSON parsing
    
    out.recent.clear();
    out.events.clear();
    out.slots.clear();
    out.sampled_at = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
    
    connected_ = true;
    last_ = out;
    return true;
}

}  // namespace ariadne::panel