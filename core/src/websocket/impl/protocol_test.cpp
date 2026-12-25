#include <userver/websocket/impl/protocol.hpp>

#include "permessage_deflate.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/endian/conversion.hpp>

#include <userver/utest/utest.hpp>

USERVER_NAMESPACE_BEGIN

namespace {

using websocket::impl::DeflateOffer;
using websocket::impl::FrameParserState;
using websocket::impl::PerMessageDeflate;
using websocket::impl::ReadWSFrame;
using websocket::impl::WSHeader;
using websocket::impl::WSOpcodes;
using websocket::impl::frames::Continuation;
using websocket::impl::frames::DataFrameHeader;
using websocket::impl::frames::Final;
using websocket::impl::frames::MakeControlFrame;
using websocket::impl::frames::Mask32;
using websocket::impl::frames::Masked;

constexpr char kPayloadFill = 'A';
constexpr char kDataFill = 'D';
constexpr std::size_t kMaxControlPayload = 125;
constexpr std::size_t kOversizedControlPayload = 200;
constexpr std::size_t kInterleavedFragmentSize = 100;
constexpr unsigned kMaxPayloadSize = 65536;
constexpr std::size_t kMaskingKeySize = sizeof(Mask32);
constexpr unsigned char kFin = 0x80;
constexpr unsigned char kRsv1 = 0x40;
constexpr unsigned char kMasked = 0x80;
// RFC 7692 "Hello": a DEFLATE block and the header of the empty block whose 00 00 ff ff tail is stripped.
constexpr std::string_view kDeflatedHello{"\xf2\x48\xcd\xc9\xc9\x07\x00", 7};
// Inflates to nothing; a peer emits one on every flush of its compressor.
constexpr std::string_view kEmptyDeflateBlock{"\x00\x00\x00\xff\xff", 5};
// RFC 6455: payload_len == 126 means a 16-bit extended length follows.
constexpr unsigned char kExtendedPayloadLen16 = 126;

// Serves a prepared byte sequence to the frame parser.
class BufferReader final : public engine::io::ReadableBase {
public:
    explicit BufferReader(std::string data)
        : data_(std::move(data))
    {}

    bool IsValid() const override { return true; }

    bool WaitReadable(engine::Deadline) override { return true; }

    size_t ReadSome(void* buf, size_t len, engine::Deadline deadline) override { return ReadAll(buf, len, deadline); }

    size_t ReadAll(void* buf, size_t len, engine::Deadline) override {
        const size_t left = data_.size() - pos_;
        const size_t count = std::min(len, left);
        std::memcpy(buf, data_.data() + pos_, count);
        pos_ += count;
        return count;
    }

    std::optional<size_t> ReadNoblock(void* buf, size_t len) override {
        return ReadAll(buf, std::min<std::size_t>(len, 1), {});
    }

private:
    std::string data_;
    size_t pos_{0};
};

std::string AppendMaskedPayload(std::string frame, std::size_t payload_size, char fill) {
    frame.append(kMaskingKeySize, '\0');
    frame.append(payload_size, fill);
    return frame;
}

// MakeControlFrame refuses payload_len > 125, so an invalid extended control
// frame is built via WSHeader + 16-bit length.
std::string MakeExtendedControlFrame(WSOpcodes opcode, size_t payload_size) {
    WSHeader hdr{};
    hdr.bits.fin = 1;
    hdr.bits.opcode = opcode;
    hdr.bits.mask = 1;
    hdr.bits.payload_len = kExtendedPayloadLen16;

    const auto len_be = boost::endian::native_to_big(static_cast<std::uint16_t>(payload_size));

    std::string frame;
    frame.append(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    frame.append(reinterpret_cast<const char*>(&len_be), sizeof(len_be));
    return AppendMaskedPayload(std::move(frame), payload_size, kPayloadFill);
}

std::string MakeShortPingFrame(size_t payload_size) {
    const auto header = MakeControlFrame(WSOpcodes::kPing, payload_size, Masked::kYes);
    std::string frame;
    frame.append(header.data(), header.size());
    return AppendMaskedPayload(std::move(frame), payload_size, kPayloadFill);
}

std::string MakeMaskedTextFragment(std::size_t payload_size, Final is_final) {
    const auto header = DataFrameHeader(
        payload_size,
        /*is_text=*/true,
        Continuation::kNo,
        is_final,
        Masked::kYes
    );
    std::string frame;
    frame.append(header.data(), header.size());
    return AppendMaskedPayload(std::move(frame), payload_size, kDataFill);
}

// A zero masking key keeps the payload readable on the wire.
std::string MakeMaskedFrame(unsigned char first_byte, std::string_view payload) {
    EXPECT_LE(payload.size(), kMaxControlPayload);
    std::string frame{static_cast<char>(first_byte), static_cast<char>(kMasked | payload.size())};
    frame.append(kMaskingKeySize, '\0');
    frame.append(payload);
    return frame;
}

std::string Repeat(std::string_view part, std::size_t count) {
    std::string result;
    for (std::size_t i = 0; i < count; ++i) {
        result += part;
    }
    return result;
}

struct ParsedMessage {
    websocket::CloseStatus status{};
    std::string payload;
};

// Reads frames until a message is complete or the parser rejects one.
ParsedMessage ReadMessage(std::string frames, unsigned max_payload_size, PerMessageDeflate* deflate = nullptr) {
    BufferReader reader{std::move(frames)};
    ParsedMessage result;
    FrameParserState frame;
    frame.payload = &result.payload;
    do {
        std::size_t payload_len = 0;
        result.status = ReadWSFrame(frame, reader, max_payload_size, payload_len, deflate);
    } while (result.status == websocket::CloseStatus::kNone && frame.waiting_continuation);
    return result;
}

}  // namespace

UTEST(WebsocketProtocol, PingWithExtendedLengthIsRejected) {
    BufferReader reader{MakeExtendedControlFrame(WSOpcodes::kPing, kOversizedControlPayload)};

    std::string payload;
    FrameParserState frame;
    frame.payload = &payload;
    std::size_t payload_len = 0;

    EXPECT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, payload_len), websocket::CloseStatus::kProtocolError);
}

UTEST(WebsocketProtocol, PongWithExtendedLengthIsRejected) {
    BufferReader reader{MakeExtendedControlFrame(WSOpcodes::kPong, kOversizedControlPayload)};

    std::string payload;
    FrameParserState frame;
    frame.payload = &payload;
    std::size_t payload_len = 0;

    EXPECT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, payload_len), websocket::CloseStatus::kProtocolError);
}

UTEST(WebsocketProtocol, PingWithinControlFrameLimitIsAccepted) {
    BufferReader reader{MakeShortPingFrame(kMaxControlPayload)};

    std::string payload;
    FrameParserState frame;
    frame.payload = &payload;
    std::size_t payload_len = 0;

    EXPECT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, payload_len), websocket::CloseStatus::kNone);
    EXPECT_TRUE(frame.ping_received);
    EXPECT_EQ(payload_len, kMaxControlPayload);
    EXPECT_TRUE(payload.empty());
    EXPECT_EQ(
        std::string_view(frame.control_payload.data(), payload_len),
        std::string(kMaxControlPayload, kPayloadFill)
    );
}

// A ping is allowed to arrive in the middle of a fragmented data message, so
// the buffer holds the unfinished data too. Only the ping's own bytes may be
// echoed back in the pong.
UTEST(WebsocketProtocol, PingDuringFragmentedMessageKeepsDataSeparate) {
    BufferReader reader{
        MakeMaskedTextFragment(kInterleavedFragmentSize, Final::kNo) + MakeShortPingFrame(kInterleavedFragmentSize)
    };

    std::string payload;
    FrameParserState frame;
    frame.payload = &payload;
    std::size_t payload_len = 0;

    ASSERT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, payload_len), websocket::CloseStatus::kNone);
    ASSERT_TRUE(frame.waiting_continuation);

    ASSERT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, payload_len), websocket::CloseStatus::kNone);
    EXPECT_TRUE(frame.ping_received);
    EXPECT_EQ(payload_len, kInterleavedFragmentSize);
    EXPECT_EQ(payload, std::string(kInterleavedFragmentSize, kDataFill));
    EXPECT_EQ(
        std::string_view(frame.control_payload.data(), payload_len),
        std::string(kInterleavedFragmentSize, kPayloadFill)
    );
}

UTEST(WebsocketProtocol, PartialHeaderCanResumeWithEitherReadMode) {
    for (bool blocking : {false, true}) {
        BufferReader reader{MakeMaskedTextFragment(3, Final::kYes)};
        std::string payload;
        FrameParserState frame;
        frame.payload = &payload;
        std::size_t len = 0;
        EXPECT_FALSE(websocket::impl::ReadWSFrameDontWaitForHeader(frame, reader, kMaxPayloadSize, len));
        if (blocking) {
            EXPECT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, len), websocket::CloseStatus::kNone);
        } else {
            EXPECT_EQ(
                websocket::impl::ReadWSFrameDontWaitForHeader(frame, reader, kMaxPayloadSize, len),
                websocket::CloseStatus::kNone
            );
        }
        EXPECT_EQ(payload, "DDD");
    }
}

UTEST(WebsocketProtocol, ReservedBitsRequireNegotiatedDataFrame) {
    for (unsigned char first_byte : {0xc1, 0xc0, 0xc9, 0xa2, 0x92}) {
        BufferReader reader{std::string{static_cast<char>(first_byte), '\0'}};
        std::string payload;
        FrameParserState frame;
        frame.payload = &payload;
        std::size_t len = 0;
        EXPECT_EQ(ReadWSFrame(frame, reader, kMaxPayloadSize, len), websocket::CloseStatus::kProtocolError);
    }
}

UTEST(WebsocketProtocol, FrameSequenceIsValidated) {
    PerMessageDeflate deflate(DeflateOffer{});
    const std::string invalid_sequences[] = {
        // continuation of a message that was not started
        MakeMaskedFrame(kFin | WSOpcodes::kContinuation, "x"),
        // new message while a continuation is expected
        MakeMaskedFrame(WSOpcodes::kText, "x") + MakeMaskedFrame(kFin | WSOpcodes::kText, "y"),
        // fragmented control frame
        MakeMaskedFrame(WSOpcodes::kPing, ""),
        // RSV1 belongs to the first frame of a message only
        MakeMaskedFrame(kRsv1 | WSOpcodes::kText, kDeflatedHello.substr(0, 3)) +
            MakeMaskedFrame(kFin | kRsv1 | WSOpcodes::kContinuation, kDeflatedHello.substr(3)),
    };
    for (const auto& frames : invalid_sequences) {
        EXPECT_EQ(ReadMessage(frames, kMaxPayloadSize, &deflate).status, websocket::CloseStatus::kProtocolError);
    }
}

UTEST(WebsocketProtocol, CompressedMessageIsInflatedAcrossFragments) {
    PerMessageDeflate deflate(DeflateOffer{});
    const auto message = ReadMessage(
        MakeMaskedFrame(kRsv1 | WSOpcodes::kText, kDeflatedHello.substr(0, 3)) + MakeShortPingFrame(1) +
            MakeMaskedFrame(kFin | WSOpcodes::kContinuation, kDeflatedHello.substr(3)),
        kMaxPayloadSize,
        &deflate
    );
    EXPECT_EQ(message.status, websocket::CloseStatus::kNone);
    EXPECT_EQ(message.payload, "Hello");

    const auto empty = ReadMessage(MakeMaskedFrame(kFin | kRsv1 | WSOpcodes::kText, ""), kMaxPayloadSize, &deflate);
    EXPECT_EQ(empty.status, websocket::CloseStatus::kNone);
    EXPECT_TRUE(empty.payload.empty());
}

UTEST(WebsocketProtocol, CompressedMessageSizeIsLimited) {
    constexpr unsigned kSmallLimit = 16;
    constexpr std::size_t kBlocksPerFrame = kMaxControlPayload / kEmptyDeflateBlock.size();
    const auto flushes = MakeMaskedFrame(WSOpcodes::kContinuation, Repeat(kEmptyDeflateBlock, kBlocksPerFrame));
    const auto start = MakeMaskedFrame(kRsv1 | WSOpcodes::kText, "");
    const auto finish = MakeMaskedFrame(kFin | WSOpcodes::kContinuation, kDeflatedHello);
    PerMessageDeflate deflate(DeflateOffer{});

    // Frequent flushes make the wire size exceed zlib's one-shot bound for a message that fits the limit.
    const auto flushed = ReadMessage(start + flushes + finish, kSmallLimit, &deflate);
    EXPECT_EQ(flushed.status, websocket::CloseStatus::kNone);
    EXPECT_EQ(flushed.payload, "Hello");

    const auto endless = ReadMessage(start + Repeat(flushes, 10) + finish, kSmallLimit, &deflate);
    EXPECT_EQ(endless.status, websocket::CloseStatus::kTooBigData);

    PerMessageDeflate fresh(DeflateOffer{});
    const auto decoded = ReadMessage(MakeMaskedFrame(kFin | kRsv1 | WSOpcodes::kText, kDeflatedHello), 4, &fresh);
    EXPECT_EQ(decoded.status, websocket::CloseStatus::kTooBigData);
}

TEST(WebsocketProtocol, ControlFrameHeaderKeepsPayloadLength) {
    const std::string payload(kMaxControlPayload, kPayloadFill);
    const auto header = MakeControlFrame(WSOpcodes::kPong, payload.size(), Masked::kNo);

    WSHeader hdr{};
    std::memcpy(&hdr, header.data(), sizeof(hdr));
    EXPECT_EQ(hdr.bits.payload_len, kMaxControlPayload);
    EXPECT_EQ(hdr.bits.opcode, WSOpcodes::kPong);
    EXPECT_EQ(hdr.bits.fin, 1);
    EXPECT_EQ(hdr.bits.mask, 0);
}

TEST(WebsocketProtocol, DataFrameHeaderUsesMinimalPayloadLengthEncoding) {
    struct TestCase {
        std::size_t payload_size;
        std::vector<unsigned char> expected_header;
    };
    const std::array<TestCase, 8> cases = {{
        {.payload_size = 0, .expected_header = {0x81, 0x00}},
        {.payload_size = 125, .expected_header = {0x81, 0x7d}},
        {.payload_size = 126, .expected_header = {0x81, 0x7e, 0x00, 0x7e}},
        {.payload_size = 32767, .expected_header = {0x81, 0x7e, 0x7f, 0xff}},
        {.payload_size = 32768, .expected_header = {0x81, 0x7e, 0x80, 0x00}},
        {.payload_size = 38874, .expected_header = {0x81, 0x7e, 0x97, 0xda}},
        {.payload_size = 65535, .expected_header = {0x81, 0x7e, 0xff, 0xff}},
        {.payload_size = 65536, .expected_header = {0x81, 0x7f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00}},
    }};

    for (const auto& test_case : cases) {
        SCOPED_TRACE(test_case.payload_size);
        for (const auto masked : {Masked::kNo, Masked::kYes}) {
            SCOPED_TRACE(masked == Masked::kYes);
            const auto header = DataFrameHeader(test_case.payload_size, true, Continuation::kNo, Final::kYes, masked);
            auto expected_header = test_case.expected_header;
            if (masked == Masked::kYes) {
                expected_header[1] |= 0x80;
            }
            EXPECT_EQ(std::vector<unsigned char>(header.begin(), header.end()), expected_header);
        }
    }
}

USERVER_NAMESPACE_END
