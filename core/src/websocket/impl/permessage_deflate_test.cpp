#include "permessage_deflate.hpp"

#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <userver/utils/span.hpp>

USERVER_NAMESPACE_BEGIN
namespace websocket::impl {
namespace {

constexpr std::size_t kDecodedLimit = 100000;
constexpr std::string_view kTick = R"({"symbol":"EURUSD","bid":1.08432,"ask":1.08441,"ts":1796200000123})";

std::string Compress(PerMessageDeflate& codec, std::string_view message) {
    return codec.CompressIfSmaller(utils::as_bytes(utils::span<const char>(message)));
}

// Both directions use the same wire format, so a codec can stand in for the peer of another one.
CloseStatus Decompress(PerMessageDeflate& codec, std::string_view compressed, std::string& result) {
    result.clear();
    if (const auto status = codec.StartInflate(); status != CloseStatus::kNone) {
        return status;
    }
    if (const auto status = codec.Inflate(compressed, result, kDecodedLimit); status != CloseStatus::kNone) {
        return status;
    }
    return codec.FinishInflate();
}

std::string RandomBytes(std::size_t size) {
    std::mt19937 generator{71};
    std::string result(size, '\0');
    for (auto& byte : result) {
        byte = static_cast<char>(generator());
    }
    return result;
}

}  // namespace

TEST(WebsocketDeflate, StandardOffers) {
    constexpr std::string_view kResponse = "permessage-deflate; server_no_context_takeover";
    const std::pair<std::string_view, std::string> cases[] = {
        {"permessage-deflate", std::string{kResponse}},
        {"permessage-deflate; client_max_window_bits", std::string{kResponse}},
        {"permessage-deflate; client_no_context_takeover; server_no_context_takeover",
         std::string{kResponse} + "; client_no_context_takeover"},
    };
    for (const auto& [offer, response] : cases) {
        const auto result = NegotiateDeflate(offer, false, kMaxWindowBits);
        ASSERT_TRUE(result) << offer;
        EXPECT_EQ(result->Response(), response) << offer;
    }
    const auto fallback = NegotiateDeflate(
        R"(other; x=",permessage-deflate,", permessage-deflate; server_max_window_bits=8, permessage-deflate; server_max_window_bits="10")",
        false,
        kMaxWindowBits
    );
    ASSERT_TRUE(fallback);
    EXPECT_EQ(fallback->server_window_bits, 10);
    EXPECT_NE(fallback->Response().find("server_max_window_bits=10"), std::string::npos);
}

TEST(WebsocketDeflate, DeclinesUnsupportedParameters) {
    for (const auto offer :
         {"",
          "x-permessage-deflate",
          "permessage-deflate; unknown",
          "permessage-deflate; server_no_context_takeover=0",
          "permessage-deflate; client_max_window_bits=16",
          "permessage-deflate; client_max_window_bits=09",
          "permessage-deflate; client_max_window_bits; client_max_window_bits=12",
          "permessage-deflate; server_max_window_bits",
          "permessage-deflate;"})
    {
        EXPECT_FALSE(NegotiateDeflate(offer, false, kMaxWindowBits)) << offer;
    }
}

TEST(WebsocketDeflate, RfcHelloVectors) {
    PerMessageDeflate codec(DeflateOffer{});
    for (std::string_view input :
         {std::string_view{"\xf2\x48\xcd\xc9\xc9\x07\x00", 7},
          std::string_view{"\xf3\x48\xcd\xc9\xc9\x07\x00\x00", 8},
          // The stripped empty block is the final one of the stream.
          std::string_view{"\xf2\x48\xcd\xc9\xc9\x07\x04", 7}})
    {
        ASSERT_EQ(codec.StartInflate(), CloseStatus::kNone);
        std::string result;
        for (const char& byte : input) {
            ASSERT_EQ(codec.Inflate({&byte, 1}, result, 5), CloseStatus::kNone);
        }
        EXPECT_EQ(codec.FinishInflate(), CloseStatus::kNone);
        EXPECT_EQ(result, "Hello");
    }
}

TEST(WebsocketDeflate, RejectsIncompleteMessage) {
    PerMessageDeflate codec(DeflateOffer{});
    ASSERT_EQ(codec.StartInflate(), CloseStatus::kNone);
    std::string output;
    EXPECT_EQ(codec.Inflate(std::string_view{"\xf2\x48", 2}, output, 100), CloseStatus::kNone);
    EXPECT_EQ(codec.FinishInflate(), CloseStatus::kBadMessageData);
}

TEST(WebsocketDeflate, ContextTakeoverSeedsDictionaryWithShortText) {
    constexpr std::string_view kHeartbeat = R"({"type":"heartbeat"})";
    PerMessageDeflate isolated(DeflateOffer{});
    EXPECT_TRUE(Compress(isolated, kHeartbeat).empty());

    PerMessageDeflate shared(DeflateOffer{.server_context_takeover = true});
    const auto seed = Compress(shared, kHeartbeat);
    ASSERT_FALSE(seed.empty());
    const auto next = Compress(shared, kHeartbeat);
    ASSERT_FALSE(next.empty());
    EXPECT_LT(next.size(), kHeartbeat.size() / 2);

    PerMessageDeflate peer(DeflateOffer{});
    std::string decoded;
    for (const auto& compressed : {seed, next}) {
        ASSERT_EQ(Decompress(peer, compressed, decoded), CloseStatus::kNone);
        EXPECT_EQ(decoded, kHeartbeat);
    }
}

TEST(WebsocketDeflate, PlainFallbackKeepsSharedDictionary) {
    PerMessageDeflate codec(DeflateOffer{.server_context_takeover = true});
    const auto first = Compress(codec, kTick);
    ASSERT_FALSE(first.empty());
    // The peer does not inflate plain frames, so this message must not get into the dictionary.
    EXPECT_TRUE(Compress(codec, RandomBytes(512)).empty());
    const auto second = Compress(codec, kTick);
    ASSERT_FALSE(second.empty());
    EXPECT_LT(second.size(), first.size() / 2);

    PerMessageDeflate peer(DeflateOffer{});
    std::string decoded;
    for (const auto& compressed : {first, second}) {
        ASSERT_EQ(Decompress(peer, compressed, decoded), CloseStatus::kNone);
        EXPECT_EQ(decoded, kTick);
    }
}

TEST(WebsocketDeflate, ClientContextIsResetOnlyWhenNegotiated) {
    PerMessageDeflate sender(DeflateOffer{.server_context_takeover = true});
    const auto first = Compress(sender, kTick);
    const auto second = Compress(sender, kTick);
    ASSERT_FALSE(first.empty());
    ASSERT_FALSE(second.empty());

    PerMessageDeflate receiver(DeflateOffer{.client_context_takeover = false});
    std::string decoded;
    ASSERT_EQ(Decompress(receiver, first, decoded), CloseStatus::kNone);
    EXPECT_EQ(decoded, kTick);
    // The second message refers to the first one, which a reset context no longer has.
    EXPECT_EQ(Decompress(receiver, second, decoded), CloseStatus::kBadMessageData);
}

TEST(WebsocketDeflate, CompressionLevelIsApplied) {
    std::string text;
    for (int i = 0; i < 400; ++i) {
        text += fmt::format(R"({{"id":{},"price":{}.{:05}}},)", i * 7919 % 1000, i % 3 + 1, i * 104729 % 100000);
    }
    PerMessageDeflate fastest(DeflateOffer{.compression_level = kMinDeflateLevel});
    PerMessageDeflate smallest(DeflateOffer{.compression_level = kMaxDeflateLevel});
    const auto fastest_result = Compress(fastest, text);
    const auto smallest_result = Compress(smallest, text);
    ASSERT_FALSE(smallest_result.empty());
    EXPECT_LT(smallest_result.size(), fastest_result.size());
}

TEST(WebsocketDeflate, ConnectionsWithoutTakeoverShareOnlyTheDeflater) {
    constexpr int kNarrowWindowBits = 9;
    std::string text;
    for (int i = 0; i < 40; ++i) {
        text += fmt::format(R"({{"id":{},"price":{}}},)", i, i * 104729 % 100000);
    }
    // The second half repeats the first one farther than a narrow window reaches.
    text += text;

    // The connections take turns on the deflater of this thread: equal parameters reuse it, other ones re-create it.
    const DeflateOffer wide{};
    const DeflateOffer narrow{.server_window_bits = kNarrowWindowBits};
    std::string wide_result;
    std::string narrow_result;
    PerMessageDeflate peer(DeflateOffer{.client_context_takeover = false});
    for (const auto* offer : {&wide, &wide, &narrow, &wide, &narrow, &narrow}) {
        PerMessageDeflate connection(*offer);
        ASSERT_FALSE(Compress(connection, std::string(1000, 'x')).empty());
        const auto result = Compress(connection, text);
        ASSERT_FALSE(result.empty());
        // The peer has no context, so the message must not refer to anything compressed before it.
        std::string decoded;
        ASSERT_EQ(Decompress(peer, result, decoded), CloseStatus::kNone);
        EXPECT_EQ(decoded, text);

        auto& expected = offer == &wide ? wide_result : narrow_result;
        if (expected.empty()) {
            expected = result;
        }
        EXPECT_EQ(result, expected);
    }
    EXPECT_LT(wide_result.size(), narrow_result.size());
}

TEST(WebsocketDeflate, MemoryLevelAppliesToDedicatedAndSharedDeflaters) {
    const auto block = RandomBytes(4096);
    const auto text = block + block;
    std::string previous;
    for (const int mem_level : {kDefaultMemLevel, 1, kDefaultMemLevel}) {
        PerMessageDeflate dedicated(DeflateOffer{.server_context_takeover = true, .mem_level = mem_level});
        PerMessageDeflate shared(DeflateOffer{.mem_level = mem_level});
        const auto result = Compress(dedicated, text);
        ASSERT_FALSE(result.empty());
        EXPECT_EQ(Compress(shared, text), result);
        EXPECT_NE(result, previous);
        previous = result;
    }
}

TEST(WebsocketDeflate, ConfigErrorsTellHowToFix) {
    EXPECT_NO_THROW(CheckDeflateConfig(true, true, kDefaultDeflateLevel, kMinServerWindowBits, 1));
    EXPECT_NO_THROW(CheckDeflateConfig(true, true, kDefaultDeflateLevel, kMaxWindowBits, MAX_MEM_LEVEL));
    EXPECT_THROW(CheckDeflateConfig(true, true, kDefaultDeflateLevel, kMinServerWindowBits - 1, 5), std::runtime_error);
    EXPECT_THROW(CheckDeflateConfig(true, true, kDefaultDeflateLevel, kMaxWindowBits + 1, 5), std::runtime_error);
    EXPECT_THROW(CheckDeflateConfig(true, true, kDefaultDeflateLevel, 12, 0), std::runtime_error);
    EXPECT_THROW(CheckDeflateConfig(true, true, kDefaultDeflateLevel, 12, MAX_MEM_LEVEL + 1), std::runtime_error);
    EXPECT_NO_THROW(CheckDeflateConfig(false, false, kDefaultDeflateLevel, kMaxWindowBits, kDefaultMemLevel));
    EXPECT_NO_THROW(CheckDeflateConfig(true, true, kMaxDeflateLevel, kMaxWindowBits, kDefaultMemLevel));
    EXPECT_THROW(
        CheckDeflateConfig(false, true, kDefaultDeflateLevel, kMaxWindowBits, kDefaultMemLevel),
        std::runtime_error
    );
    EXPECT_THROW(
        CheckDeflateConfig(true, false, kMinDeflateLevel - 1, kMaxWindowBits, kDefaultMemLevel),
        std::runtime_error
    );
    EXPECT_THROW(
        CheckDeflateConfig(true, false, kMaxDeflateLevel + 1, kMaxWindowBits, kDefaultMemLevel),
        std::runtime_error
    );
}

}  // namespace websocket::impl
USERVER_NAMESPACE_END
