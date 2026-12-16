// SPDX-License-Identifier: MIT
// libs/transports/http2_raw — 9-byte binary HTTP/2 frame header (RFC 7540 §4.1).
//
// Zero-dependency framing vocabulary for the h2c transport: FrameType, flags,
// FrameHeader (parse + serialize over std::span<const std::byte> / mutable
// spans) with strict bounds checks and a hard frame-size limit. No OS headers
// (INTENTS.md §2) — only <cstdint>/<span>/<expected>/<system_error>.

#ifndef TAIPAN_HTTP2_FRAME_HPP
#define TAIPAN_HTTP2_FRAME_HPP

#include <array>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace taipan::http2 {

// --- frame types --------------------------------------------------------------
enum class FrameType : std::uint8_t {
    Data = 0,
    Headers = 1,
    Priority = 2,
    RstStream = 3,
    Settings = 4,
    PushPromise = 5,
    Ping = 6,
    GoAway = 7,
    WindowUpdate = 8,
    Continuation = 9,
};

// --- frame flags --------------------------------------------------------------
inline constexpr std::uint8_t kFlagEndStream  = 0x01;
inline constexpr std::uint8_t kFlagEndHeaders = 0x04;
inline constexpr std::uint8_t kFlagPadded     = 0x08;
inline constexpr std::uint8_t kFlagPriority   = 0x20;
inline constexpr std::uint8_t kFlagAck        = 0x01;   // SETTINGS / PING

// --- protocol constants -------------------------------------------------------
inline constexpr std::size_t   kFrameHeaderSize    = 9;
inline constexpr std::size_t   kMaxFrameSize       = 16384;   // our advertised/accepted max
inline constexpr std::uint32_t kInitialWindowSize  = 65535;
inline constexpr std::uint32_t kCancelErrorCode    = 0x8;     // CANCEL (RFC 7540 §7)
inline constexpr std::uint32_t kProtocolErrorCode  = 0x1;     // PROTOCOL_ERROR
inline constexpr std::uint32_t kNoErrorCode        = 0x0;
inline constexpr std::uint32_t kMaxStreamId        = 0x7fffffff;

// 24-octet connection preface the client MUST send first (RFC 7540 §3.5).
inline constexpr std::string_view kConnectionPreface =
    "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

// --- wire errors --------------------------------------------------------------
enum class FramerError {
    Ok = 0,
    NeedMoreData,        // fewer than 9 octets available for the header
    FrameTooLarge,       // length exceeds kMaxFrameSize
    InvalidStreamId,     // 9th octet MSB must be 0 on the wire we accept
    PayloadTooShort,     // declared payload not fully buffered yet
    InvalidPayload,      // e.g. WINDOW_UPDATE payload != 4 octets
};
struct FramerErrc {
    static constexpr std::errc make(FramerError) noexcept { return std::errc::protocol_error; }
};

// --- FrameHeader (RFC 7540 §4.1: length(24) | type(8) | flags(8) | R|stream_id(31))
struct FrameHeader {
    std::uint32_t length{0};
    FrameType     type{FrameType::Data};
    std::uint8_t  flags{0};
    std::uint32_t stream_id{0};

    [[nodiscard]] static auto parse(std::span<const std::byte> wire) -> std::expected<FrameHeader, FramerError>
    {
        if (wire.size() < kFrameHeaderSize) return std::unexpected(FramerError::NeedMoreData);
        const std::uint8_t b0 = static_cast<std::uint8_t>(wire[0]);
        const std::uint8_t b1 = static_cast<std::uint8_t>(wire[1]);
        const std::uint8_t b2 = static_cast<std::uint8_t>(wire[2]);
        const std::uint32_t length = (static_cast<std::uint32_t>(b0) << 16) |
                                    (static_cast<std::uint32_t>(b1) << 8) |
                                    static_cast<std::uint32_t>(b2);
        if (length > kMaxFrameSize) return std::unexpected(FramerError::FrameTooLarge);
        const auto type = static_cast<FrameType>(static_cast<std::uint8_t>(wire[3]));
        const std::uint8_t flags = static_cast<std::uint8_t>(wire[4]);
        const std::uint32_t sid = (static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[5])) << 24) |
                                  (static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[6])) << 16) |
                                  (static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[7])) << 8) |
                                  static_cast<std::uint32_t>(static_cast<std::uint8_t>(wire[8]));
        if (sid & 0x80000000u) return std::unexpected(FramerError::InvalidStreamId);
        return FrameHeader{length, type, flags, sid};
    }

    // Serializes into buf (exactly 9 octets). Caller guarantees size >= 9.
    void serialize(std::span<std::byte, kFrameHeaderSize> buf) const noexcept
    {
        buf[0] = static_cast<std::byte>((length >> 16) & 0xFF);
        buf[1] = static_cast<std::byte>((length >> 8) & 0xFF);
        buf[2] = static_cast<std::byte>(length & 0xFF);
        buf[3] = static_cast<std::byte>(type);
        buf[4] = static_cast<std::byte>(flags);
        buf[5] = static_cast<std::byte>((stream_id >> 24) & 0x7F);
        buf[6] = static_cast<std::byte>((stream_id >> 16) & 0xFF);
        buf[7] = static_cast<std::byte>((stream_id >> 8) & 0xFF);
        buf[8] = static_cast<std::byte>(stream_id & 0xFF);
    }

    [[nodiscard]] static auto header_bytes(std::uint32_t length, FrameType type, std::uint8_t flags,
                                           std::uint32_t stream_id) -> std::array<std::byte, kFrameHeaderSize>
    {
        std::array<std::byte, kFrameHeaderSize> out{};
        FrameHeader{length, type, flags, stream_id}.serialize(out);
        return out;
    }

    [[nodiscard]] bool end_stream() const noexcept { return (flags & kFlagEndStream) != 0; }
    [[nodiscard]] bool end_headers() const noexcept { return (flags & kFlagEndHeaders) != 0; }
    [[nodiscard]] bool ack() const noexcept { return (flags & kFlagAck) != 0; }
};

// --- payload helpers (bounds-checked integer reads on spans) -------------------
[[nodiscard]] inline auto read_u32(std::span<const std::byte> p) -> std::expected<std::uint32_t, FramerError>
{
    if (p.size() < 4) return std::unexpected(FramerError::PayloadTooShort);
    std::uint32_t v{};
    for (std::size_t i = 0; i < 4; ++i)
        v = (v << 8) | static_cast<std::uint8_t>(p[i]);
    return v;
}

[[nodiscard]] inline auto write_u32(std::uint32_t v) -> std::array<std::byte, 4>
{
    std::array<std::byte, 4> out{};
    for (std::size_t i = 0; i < 4; ++i) {
        out[3 - i] = static_cast<std::byte>(v & 0xFF);
        v >>= 8;
    }
    return out;
}

inline auto frame_bytes(FrameType type, std::uint8_t flags, std::uint32_t stream_id,
                        std::span<const std::byte> payload) -> std::string
{
    std::string out;
    out.reserve(kFrameHeaderSize + payload.size());
    const auto hdr = FrameHeader::header_bytes(static_cast<std::uint32_t>(payload.size()), type, flags, stream_id);
    out.append(reinterpret_cast<const char*>(hdr.data()), hdr.size());
    out.append(reinterpret_cast<const char*>(payload.data()), payload.size());
    return out;
}

inline auto rst_stream_frame(std::uint32_t stream_id, std::uint32_t error_code) -> std::string
{
    return frame_bytes(FrameType::RstStream, 0, stream_id, std::span<const std::byte>{write_u32(error_code)});
}

inline auto settings_ack_frame() -> std::string
{
    return frame_bytes(FrameType::Settings, kFlagAck, 0, {});
}

inline auto settings_frame(std::span<const std::byte> payload = {}) -> std::string
{
    return frame_bytes(FrameType::Settings, 0, 0, payload);
}

inline auto ping_frame(std::span<const std::byte> payload = std::span<const std::byte>{},
                       bool ack = false) -> std::string
{
    std::array<std::byte, 8> pad{};
    auto data = payload.size() >= 8 ? payload.first<8>() : std::span<const std::byte>{pad};
    return frame_bytes(FrameType::Ping, ack ? kFlagAck : std::uint8_t{0}, 0, data);
}

inline auto window_update_frame(std::uint32_t stream_id, std::uint32_t increment) -> std::string
{
    return frame_bytes(FrameType::WindowUpdate, 0, stream_id, std::span<const std::byte>{write_u32(increment)});
}

inline auto goaway_frame(std::uint32_t last_stream_id, std::uint32_t error_code,
                         std::string_view debug = {}) -> std::string
{
    std::array<std::byte, 8> head{};
    const auto sid = write_u32(last_stream_id);
    const auto err = write_u32(error_code);
    for (std::size_t i = 0; i < 4; ++i) head[i] = sid[i];
    for (std::size_t i = 0; i < 4; ++i) head[4 + i] = err[i];
    std::string out = frame_bytes(FrameType::GoAway, 0, 0, std::span<const std::byte>{head});
    if (!debug.empty()) out.append(debug.data(), debug.size());
    return out;
}

} // namespace taipan::http2

#endif // TAIPAN_HTTP2_FRAME_HPP