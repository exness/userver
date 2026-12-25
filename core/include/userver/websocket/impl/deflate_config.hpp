#pragma once

USERVER_NAMESPACE_BEGIN

namespace websocket::impl {

inline constexpr int kDefaultDeflateLevel = 3;
inline constexpr int kMaxWindowBits = 15;
inline constexpr int kDefaultMemLevel = 8;

struct DeflateConfig final {
    bool enabled{false};
    bool server_context_takeover{false};
    int compression_level{kDefaultDeflateLevel};
    int server_window_bits{kMaxWindowBits};
    int mem_level{kDefaultMemLevel};

    void Validate() const;
};

}  // namespace websocket::impl

USERVER_NAMESPACE_END
