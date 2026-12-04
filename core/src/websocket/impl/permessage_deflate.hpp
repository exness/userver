#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include <zlib.h>
#include <boost/circular_buffer.hpp>

#include <userver/utils/span.hpp>
#include <userver/websocket/connection.hpp>

USERVER_NAMESPACE_BEGIN

namespace websocket::impl {

inline constexpr int kMinDeflateLevel = Z_BEST_SPEED;
inline constexpr int kMaxDeflateLevel = Z_BEST_COMPRESSION;
inline constexpr int kDefaultDeflateLevel = 6;

// zlib cannot produce raw DEFLATE with an 8-bit window.
inline constexpr int kMinServerWindowBits = 9;
inline constexpr int kMaxWindowBits = 15;
inline constexpr int kDefaultMemLevel = 8;

// Throws std::runtime_error that tells how to fix an invalid combination of the handler static config options.
void CheckDeflateConfig(
    bool enabled,
    bool server_context_takeover,
    int compression_level,
    int server_window_bits,
    int mem_level
);

struct DeflateOffer {
    std::optional<int> server_window_bits{};
    bool server_context_takeover{false};
    bool client_context_takeover{true};
    int compression_level{kDefaultDeflateLevel};
    int mem_level{kDefaultMemLevel};
    std::string Response() const;
};

std::optional<DeflateOffer> NegotiateDeflate(
    std::string_view offers,
    bool server_context_takeover,
    int server_max_window_bits
);

std::shared_ptr<WebSocketConnection> MakeDeflateServerConnection(
    std::unique_ptr<engine::io::RwBase> socket,
    engine::io::Sockaddr peer,
    const Config& config,
    const DeflateOffer& offer
);

// Each direction is used by its own coroutine.
class PerMessageDeflate final {
public:
    explicit PerMessageDeflate(const DeflateOffer& offer);
    ~PerMessageDeflate();
    PerMessageDeflate(const PerMessageDeflate&) = delete;
    PerMessageDeflate& operator=(const PerMessageDeflate&) = delete;

    // An empty result tells the caller to send the original payload uncompressed.
    std::string CompressIfSmaller(utils::span<const std::byte> input);
    CloseStatus StartInflate();
    CloseStatus Inflate(std::string_view input, std::string& output, std::size_t limit);
    CloseStatus FinishInflate();

private:
    // Returns what failed, or an empty string.
    std::string_view DeflateWithHistory(utils::span<const std::byte> input, std::string& result);

    int server_window_bits_;
    int compression_level_;
    int mem_level_;
    bool client_context_takeover_;
    // Last window of plaintext from compressed messages, used to recover after a plain-frame fallback.
    boost::circular_buffer<Bytef> sent_history_;
    bool restore_history_{false};
    // Used only with context takeover, the other connections share a deflater of the current thread.
    z_stream encoder_{};
    z_stream decoder_{};
};

}  // namespace websocket::impl

USERVER_NAMESPACE_END
