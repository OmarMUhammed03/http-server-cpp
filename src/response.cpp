#include "response.hpp"
#include "constants.hpp"

HttpResponse::HttpResponse(std::string raw) : raw_(std::move(raw)) {}

HttpResponse HttpResponse::ok(std::string body) {
    // GRILL: Connection: close by design - no keep-alive state machine.
    // Each request = one connection; costs a TCP handshake per request but
    // removes idle-socket timers, pipelining framing, and partial-read
    // boundary bugs. Upgrade path: re-arm EPOLLIN on the same fd instead of
    // closing, keep conn_buffers_ remainder, negotiate via request header.
    std::string response = std::string(constants::HTTP_200_RESPONSE);
    response += "Content-Type: text/plain\r\n";
    response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    response += "Connection: close\r\n";
    response += "\r\n";
    response += body;
    return HttpResponse{std::move(response)};
}

HttpResponse HttpResponse::not_found() {
    std::string response = std::string(constants::HTTP_404_RESPONSE);
    response += "Content-Type: text/plain\r\n";
    response += "Content-Length: 0\r\n";
    response += "Connection: close\r\n";
    response += "\r\n";
    return HttpResponse{std::move(response)};
}

HttpResponse HttpResponse::service_unavailable() {
    std::string response = std::string(constants::HTTP_503_RESPONSE);
    response += "Content-Type: text/plain\r\n";
    response += "Content-Length: 0\r\n";
    response += "Connection: close\r\n";
    response += "Retry-After: 1\r\n";
    response += "\r\n";
    return HttpResponse{std::move(response)};
}

ssize_t HttpResponse::send(const Socket& client) const {
    const char* data = raw_.data();
    size_t total_sent = 0;
    while (total_sent < raw_.size()) {
        ssize_t sent = client.send(data + total_sent, raw_.size() - total_sent);
        if (sent <= 0) {
            return sent;
        }
        total_sent += static_cast<size_t>(sent);
    }
    return static_cast<ssize_t>(total_sent);
}
