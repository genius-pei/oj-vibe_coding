#include "http/rate_limit.hpp"

#include "http/middleware.hpp"
#include "http/rate_limiter.hpp"

#include <cstdlib>
#include <string>

namespace minioj::http {

namespace {

int envInt(const char* key, int fallback) {
    if (const char* v = std::getenv(key); v != nullptr && *v != '\0') {
        try { return std::stoi(v); } catch (...) { return fallback; }
    }
    return fallback;
}

double envDouble(const char* key, double fallback) {
    if (const char* v = std::getenv(key); v != nullptr && *v != '\0') {
        try { return std::stod(v); } catch (...) { return fallback; }
    }
    return fallback;
}

RateLimiter& limiter() {
    static RateLimiter instance(RateLimiter::Config{
        static_cast<std::size_t>(envInt("RATE_LIMIT_CAPACITY", 60)),
        envDouble("RATE_LIMIT_REFILL_PER_SEC", 1.0),
    });
    return instance;
}

}

namespace {

std::string trim(const std::string& value) {
    std::size_t begin = 0;
    std::size_t end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t')) ++begin;
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t')) --end;
    return value.substr(begin, end - begin);
}

}  // namespace

std::string clientKey(const httplib::Request& req) {
    // The rate limit bucket must be keyed by an address the client cannot choose.
    // Both proxies in front of the backend (nginx, and the Cloudflare tunnel behind
    // it) set X-Real-IP themselves, so prefer it. X-Forwarded-For is only a
    // fallback, and then the *last* entry must be used: nginx appends the address it
    // observed to whatever the client sent, so the first entry is client-controlled
    // and using it would let a client pick a fresh bucket per request (bypass) and
    // grow the bucket map without bound (memory exhaustion).
    const std::string real_ip = trim(req.get_header_value("X-Real-IP"));
    if (!real_ip.empty() && real_ip != "unknown") {
        return real_ip;
    }

    const std::string xff = req.get_header_value("X-Forwarded-For");
    if (!xff.empty()) {
        const auto comma = xff.rfind(',');
        const std::string last = trim(comma == std::string::npos ? xff : xff.substr(comma + 1));
        if (!last.empty()) return last;
    }

    return req.remote_addr;
}

httplib::Server::HandlerResponse checkRateLimit(const httplib::Request& req,
                                                 httplib::Response& res) {
    auto decision = limiter().check(clientKey(req));
    if (!decision.allowed) {
        res.set_header("Retry-After", std::to_string(decision.retry_after.count()));
        writeError(res, 429, "rate limit exceeded");
        return httplib::Server::HandlerResponse::Handled;
    }
    res.set_header("X-RateLimit-Remaining",
                   std::to_string(static_cast<int>(decision.remaining)));
    return httplib::Server::HandlerResponse::Unhandled;
}

}