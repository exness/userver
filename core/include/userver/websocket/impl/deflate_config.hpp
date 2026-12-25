#pragma once

USERVER_NAMESPACE_BEGIN

namespace websocket::impl {

inline constexpr int kDefaultDeflateLevel = 3;
inline constexpr bool kDefaultServerContextTakeover = true;
inline constexpr int kDefaultServerWindowBits = 12;
inline constexpr int kDefaultMemLevel = 5;

struct DeflateConfig final {
    bool enabled{false};
    bool server_context_takeover{kDefaultServerContextTakeover};
    int compression_level{kDefaultDeflateLevel};
    int server_window_bits{kDefaultServerWindowBits};
    int mem_level{kDefaultMemLevel};

    void Validate() const;
};

}  // namespace websocket::impl

USERVER_NAMESPACE_END
