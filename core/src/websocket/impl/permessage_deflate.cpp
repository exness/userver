#include "permessage_deflate.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <limits>
#include <stdexcept>

#include <fmt/format.h>

#include <userver/compiler/thread_local.hpp>
#include <userver/logging/log.hpp>
#include <userver/utils/text_light.hpp>

USERVER_NAMESPACE_BEGIN

namespace websocket::impl {
namespace {

constexpr int kMinWindowBits = 8;
// A fixed Huffman block header plus its end-of-block code: what short text costs
// while the shared dictionary has nothing to match it against yet.
constexpr std::size_t kDictionarySeedOverhead = 2;
constexpr std::size_t kBufferSize = 8192;
constexpr std::array<unsigned char, 4> kFlushTail{0, 0, 0xff, 0xff};

// Delimiters inside a quoted extension parameter belong to that parameter.
std::string_view NextPart(std::string_view& list, char delimiter) {
    bool quoted = false;
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto c = list[i];
        if (quoted && c == '\\' && i + 1 < list.size()) {
            ++i;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted && c == delimiter) {
            const auto part = list.substr(0, i);
            list.remove_prefix(i + 1);
            return utils::text::TrimView(part);
        }
    }
    const auto part = list;
    list = {};
    return utils::text::TrimView(part);
}

std::optional<int> WindowBits(std::string_view value) {
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = value.substr(1, value.size() - 2);
    }
    if (value.empty() || value.front() == '0') {
        return {};
    }
    int bits = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), bits);
    if (error != std::errc{} || end != value.data() + value.size() || bits < kMinWindowBits || bits > kMaxWindowBits) {
        return {};
    }
    return bits;
}

std::optional<DeflateOffer> ParseOffer(
    std::string_view offer,
    bool server_context_takeover,
    int server_max_window_bits
) {
    if (offer.empty() || offer.back() == ';' || NextPart(offer, ';') != "permessage-deflate") {
        return {};
    }
    constexpr std::array<std::string_view, 4> kNames{
        "server_no_context_takeover",
        "client_no_context_takeover",
        "server_max_window_bits",
        "client_max_window_bits"
    };
    std::array<bool, kNames.size()> seen{};
    DeflateOffer result;
    result.server_context_takeover = server_context_takeover;
    if (server_max_window_bits < kMaxWindowBits) {
        result.server_window_bits = server_max_window_bits;
    }
    while (!offer.empty()) {
        auto parameter = NextPart(offer, ';');
        const auto pos = parameter.find('=');
        const auto name = utils::text::TrimView(parameter.substr(0, pos));
        const auto it = std::find(kNames.begin(), kNames.end(), name);
        if (it == kNames.end()) {
            return {};
        }
        auto& already_seen = seen[it - kNames.begin()];
        if (already_seen) {
            return {};
        }
        already_seen = true;
        if (name == "server_no_context_takeover" || name == "client_no_context_takeover") {
            if (pos != parameter.npos) {
                return {};
            }
            if (name == "server_no_context_takeover") {
                result.server_context_takeover = false;
            } else {
                result.client_context_takeover = false;
            }
        } else if (pos == parameter.npos) {
            if (name != "client_max_window_bits") {
                return {};
            }
        } else {
            const auto bits = WindowBits(utils::text::TrimView(parameter.substr(pos + 1)));
            if (!bits) {
                return {};
            }
            if (name == "server_max_window_bits") {
                if (*bits < kMinServerWindowBits) {
                    return {};
                }
                result.server_window_bits = std::min(*bits, server_max_window_bits);
            }
        }
    }
    return result;
}

// Makes the deflater ready for a stream that shares nothing with the previous one.
// Returns what failed, or an empty string.
std::string_view StartDeflateStream(z_stream& deflater, int level, int window_bits, int mem_level) {
    if (deflater.state) {
        return deflateReset(&deflater) == Z_OK ? std::string_view{} : "cannot reset the deflater";
    }
    const auto status = deflateInit2(&deflater, level, Z_DEFLATED, -window_bits, mem_level, Z_DEFAULT_STRATEGY);
    return status == Z_OK ? std::string_view{} : "cannot initialize the deflater";
}

// Appends the message compressed up to a sync flush. Returns what failed, or an empty string.
std::string_view DeflateMessage(z_stream& deflater, utils::span<const std::byte> input, std::string& result) {
    std::array<unsigned char, kBufferSize> buffer;
    do {
        const auto count = std::min<std::size_t>(input.size(), std::numeric_limits<uInt>::max());
        deflater.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data()));
        deflater.avail_in = static_cast<uInt>(count);
        input = input.subspan(count);
        const int flush = input.empty() ? Z_SYNC_FLUSH : Z_NO_FLUSH;
        do {
            deflater.next_out = buffer.data();
            deflater.avail_out = buffer.size();
            if (deflate(&deflater, flush) != Z_OK) {
                return "deflate failed";
            }
            result.append(reinterpret_cast<const char*>(buffer.data()), buffer.size() - deflater.avail_out);
        } while (deflater.avail_in || deflater.avail_out == 0);
    } while (!input.empty());
    return {};
}

// A connection without context takeover keeps nothing between messages, so such connections share one deflater
// per thread instead of holding about 256 KiB of zlib state each.
class ThreadDeflater final {
public:
    ThreadDeflater() = default;
    ThreadDeflater(const ThreadDeflater&) = delete;
    ThreadDeflater& operator=(const ThreadDeflater&) = delete;

    ~ThreadDeflater() {
        if (stream_.state) {
            deflateEnd(&stream_);
        }
    }

    std::string_view Deflate(
        int level,
        int window_bits,
        int mem_level,
        utils::span<const std::byte> input,
        std::string& result
    ) {
        if (stream_.state && (level != level_ || window_bits != window_bits_ || mem_level != mem_level_)) {
            // Reset retains the original buffer sizes and compression settings.
            deflateEnd(&stream_);
        }
        level_ = level;
        window_bits_ = window_bits;
        mem_level_ = mem_level;
        if (const auto failure = StartDeflateStream(stream_, level, window_bits, mem_level); !failure.empty()) {
            return failure;
        }
        return DeflateMessage(stream_, input, result);
    }

private:
    z_stream stream_{};
    int level_{};
    int window_bits_{};
    int mem_level_{};
};

compiler::ThreadLocal local_deflater = [] { return ThreadDeflater{}; };

}  // namespace

void CheckDeflateConfig(
    bool enabled,
    bool server_context_takeover,
    int compression_level,
    int server_window_bits,
    int mem_level
) {
    if (server_context_takeover && !enabled) {
        throw std::runtime_error(
            "'permessage-deflate-server-context-takeover: true' has no effect without compression. "
            "Set 'permessage-deflate: true' or remove 'permessage-deflate-server-context-takeover'."
        );
    }
    if (compression_level < kMinDeflateLevel || compression_level > kMaxDeflateLevel) {
        throw std::runtime_error(
            fmt::format(
                "'permessage-deflate-level' is {}, but zlib accepts levels from {} (fastest) to {} (smallest output). "
                "Set a level from that range or remove the option to use the default {}.",
                compression_level,
                kMinDeflateLevel,
                kMaxDeflateLevel,
                kDefaultDeflateLevel
            )
        );
    }
    if (server_window_bits < kMinServerWindowBits || server_window_bits > kMaxWindowBits) {
        throw std::runtime_error(
            fmt::format(
                "Set 'permessage-deflate-server-max-window-bits' to a value from {} to {} (got {}).",
                kMinServerWindowBits,
                kMaxWindowBits,
                server_window_bits
            )
        );
    }
    if (mem_level < 1 || mem_level > MAX_MEM_LEVEL) {
        throw std::runtime_error(
            fmt::format(
                "Set 'permessage-deflate-mem-level' to a value from 1 to {} (got {}).",
                MAX_MEM_LEVEL,
                mem_level
            )
        );
    }
}

std::optional<DeflateOffer> NegotiateDeflate(
    std::string_view offers,
    bool server_context_takeover,
    int server_max_window_bits
) {
    while (!offers.empty()) {
        if (auto match = ParseOffer(NextPart(offers, ','), server_context_takeover, server_max_window_bits)) {
            return match;
        }
    }
    return {};
}

std::string DeflateOffer::Response() const {
    std::string result = "permessage-deflate";
    if (!server_context_takeover) {
        result += "; server_no_context_takeover";
    }
    if (!client_context_takeover) {
        result += "; client_no_context_takeover";
    }
    if (server_window_bits) {
        result += "; server_max_window_bits=" + std::to_string(*server_window_bits);
    }
    return result;
}

PerMessageDeflate::PerMessageDeflate(const DeflateOffer& offer)
    : server_window_bits_(offer.server_window_bits.value_or(kMaxWindowBits)),
      compression_level_(offer.compression_level),
      mem_level_(offer.mem_level),
      client_context_takeover_(offer.client_context_takeover),
      sent_history_(offer.server_context_takeover ? std::size_t{1} << server_window_bits_ : 0) {}

PerMessageDeflate::~PerMessageDeflate() {
    if (encoder_.state) {
        deflateEnd(&encoder_);
    }
    if (decoder_.state) {
        inflateEnd(&decoder_);
    }
}

std::string PerMessageDeflate::CompressIfSmaller(utils::span<const std::byte> payload) {
    if (payload.size() <= 1) {
        return {};
    }
    const bool takeover = sent_history_.capacity() != 0;
    std::string result;
    std::string_view failure;
    if (takeover) {
        failure = DeflateWithHistory(payload, result);
    } else {
        // Logging may switch the coroutine to another thread, so it waits until the deflater is released.
        auto deflater = local_deflater.Use();
        failure = deflater->Deflate(compression_level_, server_window_bits_, mem_level_, payload, result);
    }
    if (!failure.empty()) {
        // A plain frame is always valid, so a zlib failure must not fail the send.
        LOG_LIMITED_WARNING() << "Sending a WebSocket message uncompressed: " << failure;
        return {};
    }
    result.resize(result.size() - kFlushTail.size());
    // With context takeover short text is sent compressed even at a small loss: it cannot shrink until the peer
    // has it in the dictionary. Incompressible data grows by more than that and stays plain.
    const auto max_size = takeover ? payload.size() + kDictionarySeedOverhead : payload.size() - 1;
    if (result.size() > max_size) {
        return {};
    }
    if (takeover) {
        const auto tail = payload.last(std::min(payload.size(), sent_history_.capacity()));
        const auto* begin = reinterpret_cast<const Bytef*>(tail.data());
        sent_history_.insert(sent_history_.end(), begin, begin + tail.size());
        restore_history_ = false;
    }
    return result;
}

std::string_view PerMessageDeflate::DeflateWithHistory(utils::span<const std::byte> input, std::string& result) {
    if (!encoder_.state || restore_history_) {
        const auto failure = StartDeflateStream(encoder_, compression_level_, server_window_bits_, mem_level_);
        if (!failure.empty()) {
            return failure;
        }
        if (!sent_history_.empty() &&
            deflateSetDictionary(&encoder_, sent_history_.linearize(), static_cast<uInt>(sent_history_.size())) != Z_OK)
        {
            return "cannot restore the deflate history";
        }
    }
    // If the trial falls back to a plain frame, the peer never sees its dictionary updates.
    restore_history_ = true;
    return DeflateMessage(encoder_, input, result);
}

CloseStatus PerMessageDeflate::StartInflate() {
    if (decoder_.state && client_context_takeover_) {
        return CloseStatus::kNone;
    }
    const auto status = decoder_.state ? inflateReset(&decoder_) : inflateInit2(&decoder_, -kMaxWindowBits);
    return status == Z_OK ? CloseStatus::kNone : CloseStatus::kServerError;
}

CloseStatus PerMessageDeflate::Inflate(std::string_view input, std::string& output, std::size_t limit) {
    if (input.empty()) {
        return CloseStatus::kNone;
    }
    std::array<unsigned char, kBufferSize> buffer;
    // The frame reader supplies one bounded chunk at a time.
    decoder_.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(input.data()));
    decoder_.avail_in = static_cast<uInt>(input.size());
    do {
        decoder_.next_out = buffer.data();
        decoder_.avail_out = buffer.size();
        const auto status = inflate(&decoder_, Z_NO_FLUSH);
        const auto count = buffer.size() - decoder_.avail_out;
        if (count > limit - output.size()) {
            return CloseStatus::kTooBigData;
        }
        output.append(reinterpret_cast<const char*>(buffer.data()), count);
        if (status == Z_STREAM_END) {
            // RFC 7692 allows another byte-aligned DEFLATE stream after BFINAL, sharing the same window.
            if (inflateResetKeep(&decoder_) != Z_OK) {
                return CloseStatus::kServerError;
            }
        } else if (status == Z_BUF_ERROR && !decoder_.avail_in) {
            break;
        } else if (status != Z_OK) {
            return CloseStatus::kBadMessageData;
        }
    } while (decoder_.avail_in || !decoder_.avail_out);
    return CloseStatus::kNone;
}

CloseStatus PerMessageDeflate::FinishInflate() {
    // At the stripped sync-flush boundary zlib is waiting for LEN and NLEN
    // of an empty stored block. A truncated Huffman block must not be accepted.
    if (inflateSyncPoint(&decoder_) != 1) {
        return CloseStatus::kBadMessageData;
    }
    decoder_.next_in = const_cast<Bytef*>(kFlushTail.data());
    decoder_.avail_in = kFlushTail.size();
    unsigned char unused;
    decoder_.next_out = &unused;
    decoder_.avail_out = 1;
    const auto status = inflate(&decoder_, Z_SYNC_FLUSH);
    // The stripped empty block may itself be the final one of a DEFLATE stream.
    if (status == Z_STREAM_END && inflateResetKeep(&decoder_) != Z_OK) {
        return CloseStatus::kServerError;
    }
    return (status == Z_OK || status == Z_STREAM_END) && !decoder_.avail_in && decoder_.avail_out == 1
               ? CloseStatus::kNone
               : CloseStatus::kBadMessageData;
}

}  // namespace websocket::impl

USERVER_NAMESPACE_END
