#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace drawing {

inline constexpr size_t kMaxUrlBytes = 1024;
inline constexpr size_t kMaxTitleBytes = 96;
inline constexpr size_t kMaxBytes = 512 * 1024;
inline constexpr int kDefaultSeconds = 90;
inline constexpr int kMinSeconds = 10;
inline constexpr int kMaxSeconds = 300;

inline bool IsAllowedUrl(std::string_view url, std::string_view prefix) {
    constexpr std::string_view loopback = "http://127.0.0.1:";
    if (prefix.empty() || url.size() > kMaxUrlBytes || !url.starts_with(prefix) ||
        url.size() == prefix.size()) {
        return false;
    }
    for (unsigned char c : url) {
        if (c <= 0x20 || c >= 0x7f || c == '#' || c == '\\' || c == '@') {
            return false;
        }
    }
    // Require a complete authority boundary. The test prefix ending in ':' must be
    // followed by a numeric port, not credentials, a second host or an empty port.
    if (prefix.starts_with(loopback)) {
        const size_t slash = url.find('/', loopback.size());
        if (slash == url.npos ||
            (prefix != loopback && prefix.size() != slash && !prefix.ends_with('/'))) {
            return false;
        }
        uint16_t port = 0;
        auto parsed = std::from_chars(url.data() + loopback.size(), url.data() + slash, port);
        if (parsed.ec != std::errc{} || parsed.ptr != url.data() + slash || !port) {
            return false;
        }
    } else if (!prefix.starts_with("https://") || !prefix.ends_with('/') || prefix.size() <= 8 ||
               prefix[8] == '/') {
        return false;
    }
    // Media IDs are URL-safe ASCII. Never let a client or proxy normalize a path
    // out of the allowlisted directory; query strings may still carry signatures.
    auto path = url.substr(url.find('/', 8));
    path = path.substr(0, path.find('?'));
    return !path.ends_with('/') && path.find("/.") == path.npos && path.find("//") == path.npos &&
           path.find('%') == path.npos;
}

inline bool ValidFormat(std::string_view format) { return format == "png" || format == "gif"; }

inline bool HasMagic(std::span<const uint8_t> data, std::string_view format) {
    if (format == "png") {
        return data.size() >= 8 && std::memcmp(data.data(), "\x89PNG\r\n\x1a\n", 8) == 0;
    }
    return format == "gif" && data.size() >= 6 &&
           (std::memcmp(data.data(), "GIF89a", 6) == 0 ||
            std::memcmp(data.data(), "GIF87a", 6) == 0);
}

inline uint16_t GifDimension(const uint8_t* p) { return p[0] | (p[1] << 8); }

// A compressed-byte limit alone doesn't bound the decoded canvas. These drawings
// are rendered at native resolution on a 320 x 240 panel. LVGL's bundled LodePNG
// allocates a four-byte-per-pixel intermediate, so never feed it 16-bit channels.
inline bool ValidImageHeader(std::span<const uint8_t> data, std::string_view format) {
    if (data.size() > kMaxBytes || !HasMagic(data, format)) {
        return false;
    }
    uint32_t width, height;
    if (format == "png") {
        if (data.size() < 45 || std::memcmp(data.data() + 8, "\0\0\0\rIHDR", 8) != 0 ||
            data[24] > 8 || std::memcmp(data.data() + data.size() - 8, "IEND", 4) != 0) {
            return false;
        }
        auto be32 = [&](size_t i) {
            return (uint32_t{data[i]} << 24) | (uint32_t{data[i + 1]} << 16) |
                   (uint32_t{data[i + 2]} << 8) | uint32_t{data[i + 3]};
        };
        width = be32(16);
        height = be32(20);
    } else {
        if (data.size() < 14 || !(data[10] & 0x80) || data.back() != ';' ||
            data.size() <= 13 + 3 * (2u << (data[10] & 7))) {
            return false;
        }
        width = GifDimension(data.data() + 6);
        height = GifDimension(data.data() + 8);
    }
    return width > 0 && width <= 320 && height > 0 && height <= 240;
}

// length==0 means unknown/chunked. The EOF probe uses one separate byte, never
// writes past the allocation and distinguishes exactly 512 KiB from 512 KiB + 1.
inline size_t BodyCapacity(size_t length) {
    return length > kMaxBytes ? 0 : (length == 0 ? kMaxBytes : length);
}

template <typename Read>
size_t ReadBody(std::span<uint8_t> dest, size_t length, Read read) {
    if (dest.empty() || dest.size() != BodyCapacity(length)) {
        return 0;
    }
    size_t used = 0;
    while (used < dest.size()) {
        const size_t count = std::min<size_t>(4096, dest.size() - used);
        int n = read(reinterpret_cast<char*>(dest.data() + used), count);
        if (n < 0 || static_cast<size_t>(n) > count) {
            return 0;
        }
        if (n == 0) {
            return length == 0 ? used : 0;
        }
        used += n;
    }
    char probe;
    return read(&probe, 1) == 0 ? used : 0;
}

// Serialized by DrawingOverlay. Generation 0 means no touch target. Expiry runs
// from successful display, not the MCP response or the start of a slow download.
class Lifecycle {
public:
    uint32_t Begin() {
        Clear();
        loading_ = true;
        return generation_;
    }

    void Clear() {
        if (++generation_ == 0) {
            ++generation_;
        }
        loading_ = false;
        deadline_ms_ = 0;
    }

    bool Current(uint32_t generation) const { return generation_ == generation && loading_; }
    bool Finish(uint32_t generation, bool ok, int64_t now_ms, int duration_s) {
        if (!Current(generation)) {
            return false;
        }
        loading_ = false;
        deadline_ms_ = ok ? now_ms + 1000LL * duration_s : 0;
        return true;
    }

    bool Loading() const { return loading_; }
    bool Active() const { return deadline_ms_ != 0; }
    uint32_t VisibleGeneration() const { return Active() ? generation_ : 0; }
    bool Expired(int64_t now_ms) const { return Active() && now_ms >= deadline_ms_; }
    int Remaining(int64_t now_ms) const {
        return Active() && !Expired(now_ms) ? static_cast<int>((deadline_ms_ - now_ms + 999) / 1000)
                                            : 0;
    }

private:
    uint32_t generation_ = 0;
    bool loading_ = false;
    int64_t deadline_ms_ = 0;
};

}  // namespace drawing
