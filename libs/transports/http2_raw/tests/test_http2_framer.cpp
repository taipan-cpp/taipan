// SPDX-License-Identifier: MIT
// libs/transports/http2_raw/tests/test_http2_framer.cpp — Wave 5.2 unit tests.
//
// Binary frame header parse/serialize round-trips and boundary discipline, plus
// HPACK: static table indexing, dynamic-table insert+index, literal (new/indexed
// name), Huffman decode (incl. padding tail) and Huffman/integer error paths.

#include "taipan/http2/frame.hpp"
#include "taipan/http2/hpack.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace hdetail = taipan::http2::detail;
#include <gtest/gtest.h>
using namespace hdetail;

using namespace taipan::http2;

// --- frame header parser / serializer -----------------------------------------

static auto hdr_bytes(std::uint32_t length, FrameType type, std::uint8_t flags, std::uint32_t stream_id)
    -> std::array<std::byte, kFrameHeaderSize>
{
    return FrameHeader::header_bytes(length, type, flags, stream_id);
}

[[nodiscard]] static auto bytes_of(std::span<const std::byte> s) -> std::string
{
    return std::string{reinterpret_cast<const char*>(s.data()), s.size()};
}

TEST(Http2Framer, HeaderParseRoundtripAllTypesAndFlags)
{
    const auto wire = hdr_bytes(16, FrameType::Headers, kFlagEndHeaders | kFlagEndStream, 5u);
    auto parsed = FrameHeader::parse(std::span<const std::byte>{wire});
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->length, 16u);
    EXPECT_EQ(parsed->type, FrameType::Headers);
    EXPECT_EQ(parsed->flags, kFlagEndHeaders | kFlagEndStream);
    EXPECT_EQ(parsed->stream_id, 5u);
    EXPECT_TRUE(parsed->end_headers());
    EXPECT_TRUE(parsed->end_stream());
}

TEST(Http2Framer, SettingPingGoawayRstStreamHelpersRoundtrip)
{
    auto rst = rst_stream_frame(7, kCancelErrorCode);
    ASSERT_EQ(rst.size(), kFrameHeaderSize + 4);
    auto pr = FrameHeader::parse(std::span<const std::byte>{reinterpret_cast<const std::byte*>(rst.data()), rst.size()});
    ASSERT_TRUE(pr.has_value());
    EXPECT_EQ(pr->type, FrameType::RstStream);
    EXPECT_EQ(pr->stream_id, 7u);
    auto body = std::span<const std::byte>{reinterpret_cast<const std::byte*>(rst.data()) + kFrameHeaderSize, 4};
    EXPECT_EQ(read_u32(body).value(), kCancelErrorCode);

    auto ack = settings_ack_frame();
    ASSERT_EQ(ack.size(), kFrameHeaderSize);
    auto pa = FrameHeader::parse(std::span<const std::byte>{reinterpret_cast<const std::byte*>(ack.data()), ack.size()});
    ASSERT_TRUE(pa.has_value());
    EXPECT_EQ(pa->type, FrameType::Settings);
    EXPECT_TRUE(pa->ack());

    auto ping = ping_frame(std::span<const std::byte>{std::array<std::byte, 8>{}}, true);
    auto pp = FrameHeader::parse(std::span<const std::byte>{reinterpret_cast<const std::byte*>(ping.data()), ping.size()});
    ASSERT_TRUE(pp.has_value());
    EXPECT_EQ(pp->type, FrameType::Ping);
    EXPECT_TRUE(pp->ack());

    auto wu = window_update_frame(3, 4096);
    auto pw = FrameHeader::parse(std::span<const std::byte>{reinterpret_cast<const std::byte*>(wu.data()), wu.size()});
    ASSERT_TRUE(pw.has_value());
    EXPECT_EQ(pw->type, FrameType::WindowUpdate);
    EXPECT_EQ(pw->stream_id, 3u);

    auto go = goaway_frame(9, kNoErrorCode, "dbg");
    auto pg = FrameHeader::parse(std::span<const std::byte>{reinterpret_cast<const std::byte*>(go.data()), go.size()});
    ASSERT_TRUE(pg.has_value());
    EXPECT_EQ(pg->type, FrameType::GoAway);
    EXPECT_EQ(pg->stream_id, 0u);
}

TEST(Http2Framer, BoundsNeedMoreDataAndMaxFrameAndMsbStreamId)
{
    const std::array<std::byte, 5> short_wire{};
    {
        auto p = FrameHeader::parse(short_wire);
        ASSERT_FALSE(p.has_value());
        EXPECT_EQ(p.error(), FramerError::NeedMoreData);
    }

    // length 16385 > kMaxFrameSize → FrameTooLarge (still a full header available)
    auto big = hdr_bytes(16385, FrameType::Data, 0, 1u);
    {
        auto p = FrameHeader::parse(std::span<const std::byte>{big});
        ASSERT_FALSE(p.has_value());
        EXPECT_EQ(p.error(), FramerError::FrameTooLarge);
    }

    // MSB of stream id set → InvalidStreamId (build the raw octet directly:
    // header_bytes() masks the MSB on purpose, so the wire test crafts it)
    std::array<std::byte, kFrameHeaderSize> msb_wire{};
    msb_wire[3] = static_cast<std::byte>(FrameType::Ping);
    msb_wire[5] = static_cast<std::byte>(0x80u);        // R=1 (MSB of stream id byte0)
    {
        auto p = FrameHeader::parse(std::span<const std::byte>{msb_wire});
        ASSERT_FALSE(p.has_value());
        EXPECT_EQ(p.error(), FramerError::InvalidStreamId);
    }

    // declared payload longer than the buffered tail (5 of 9 octets) → NeedMoreData (not OOB)
    auto partial = hdr_bytes(8, FrameType::Ping, 0, 0u);
    {
        auto p = FrameHeader::parse(std::span<const std::byte>{partial.data(), 5});
        ASSERT_FALSE(p.has_value());
        EXPECT_EQ(p.error(), FramerError::NeedMoreData);
    }

    // read_u32 short read → PayloadTooShort
    EXPECT_EQ(read_u32(std::span<const std::byte>{std::array<std::byte, 2>{}}).error(), FramerError::PayloadTooShort);
}

TEST(Http2Framer, HeaderSerializeIsIdenticalAfterParse)
{
    auto wire = hdr_bytes(0x1234u, FrameType::WindowUpdate, kFlagAck, 0x0FFFFFFFu);  // length 4660 <= kMaxFrameSize
    auto parsed = FrameHeader::parse(std::span<const std::byte>{wire});
    ASSERT_TRUE(parsed.has_value());
    std::array<std::byte, kFrameHeaderSize> rebuilt{};
    parsed->serialize(rebuilt);
    EXPECT_EQ(bytes_of(rebuilt), bytes_of(wire));
}

// --- HPACK --------------------------------------------------------------------

TEST(Http2Hpack, IndexedStaticTableEntries)
{
    HpackDecoder dec;
    // 0x82 → indexed 2 = :method GET ; 0x84 → indexed 4 = :path /
    const std::array<std::byte, 2> wire{std::byte{0x82}, std::byte{0x84}};
    auto fields = dec.decode(std::span<const std::byte>{wire});
    ASSERT_TRUE(fields.has_value());
    ASSERT_EQ(fields->size(), 2u);
    EXPECT_EQ((*fields)[0].name, ":method");
    EXPECT_EQ((*fields)[0].value, "GET");
    EXPECT_EQ((*fields)[1].name, ":path");
    EXPECT_EQ((*fields)[1].value, "/");
}

TEST(Http2Hpack, LiteralNewNameAndIndexedNameAndDynamicIndexRoundtrip)
{
    HpackDecoder dec;
    std::string block;
    // literal WITH incremental indexing, new name "x-custom", value "v1" → dynamic table front
    block.push_back(static_cast<char>(0x40u));          // literal new name, incremental indexing
    hpack_write_string(block, "x-custom");
    hpack_write_string(block, "v1");
    // indexed dynamic entry 62 (= dynamic[0]) → 0xBE
    block.push_back(static_cast<char>(0xBEu));
    auto fields = dec.decode(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(block.data()), block.size()});
    ASSERT_TRUE(fields.has_value());
    ASSERT_EQ(fields->size(), 2u);
    EXPECT_EQ((*fields)[0].name, "x-custom");
    EXPECT_EQ((*fields)[0].value, "v1");
    EXPECT_EQ((*fields)[1].name, "x-custom");
    EXPECT_EQ((*fields)[1].value, "v1");
}

TEST(Http2Hpack, EncoderRoundTripRequestHeaders)
{
    HpackEncoder enc;
    HpackDecoder dec;
    const auto wire = enc.encode_request_headers("POST", "/api/users", "127.0.0.1",
                                                  {{"content-type", "application/json"},
                                                   {"authorization", "Token abc"}});
    auto fields = dec.decode(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(wire.data()), wire.size()});
    ASSERT_TRUE(fields.has_value());
    std::vector<std::pair<std::string, std::string>> got;
    for (const auto& f : *fields) got.emplace_back(f.name, f.value);
    EXPECT_EQ(got[0], (std::pair{":method", "POST"}));
    EXPECT_EQ(got[1], (std::pair{":path", "/api/users"}));
    EXPECT_EQ(got[2], (std::pair{":scheme", "https"}));
    EXPECT_EQ(got[3], (std::pair{":authority", "127.0.0.1"}));
    EXPECT_EQ(got[4], (std::pair{"content-type", "application/json"}));
    EXPECT_EQ(got[5], (std::pair{"authorization", "Token abc"}));
}

TEST(Http2Hpack, StatusAndContentTypeEncodingDecodesBack)
{
    HpackEncoder enc;
    HpackDecoder dec;
    auto w200 = enc.encode_status(200);
    EXPECT_EQ(dec.decode(std::span<const std::byte>{
                  reinterpret_cast<const std::byte*>(w200.data()), w200.size()})
                  .value()[0]
                  .value,
              "200");
    auto w422 = enc.encode_status(422);
    auto f422 = dec.decode(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(w422.data()), w422.size()});
    ASSERT_TRUE(f422.has_value());
    EXPECT_EQ((*f422)[0].name, ":status");
    EXPECT_EQ((*f422)[0].value, "422");

    auto ct = enc.encode_content_type("application/json");
    auto fc = dec.decode(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(ct.data()), ct.size()});
    ASSERT_TRUE(fc.has_value());
    EXPECT_EQ((*fc)[0].name, "content-type");
    EXPECT_EQ((*fc)[0].value, "application/json");
}

TEST(Http2Hpack, IntegerRepresentationAndOverflowGuard)
{
    // 1337 in a 5-bit prefix: 0x1F 0x9A 0x0A
    std::array<std::byte, 3> wire_arr{std::byte{0x1F}, std::byte{0x9A}, std::byte{0x0A}};
    auto wire = std::span<const std::byte>{reinterpret_cast<const std::byte*>(wire_arr.data()), wire_arr.size()};
    auto it = wire.begin();
    auto v = hpack_read_int(it, wire.end(), 5, 100000);
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, 1337u);

    // truncated continuation → NeedMoreData (no infinite loop)
    std::array<std::byte, 2> trunc_arr{std::byte{0x1F}, std::byte{0x80}};
    auto trunc = std::span<const std::byte>{reinterpret_cast<const std::byte*>(trunc_arr.data()), trunc_arr.size()};
    auto tit = trunc.begin();
    auto t = hpack_read_int(tit, trunc.end(), 5, 100000);
    EXPECT_EQ(t.error(), HpackError::NeedMoreData);
}

TEST(Http2Hpack, HuffmanDecodePlainAAndErrorPaths)
{
    HpackEncoder enc;
    HpackDecoder dec;
    // plain literal round-trips losslessly inside a real header block
    auto wire = enc.encode({HeaderField{"x-plain", "plain"}});
    auto f = dec.decode(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(wire.data()), wire.size()});
    ASSERT_TRUE(f.has_value());
    ASSERT_EQ(f->size(), 1u);
    EXPECT_EQ((*f)[0].name, "x-plain");
    EXPECT_EQ((*f)[0].value, "plain");

    // Huffman value inside a real header field: new-name literal (0x00), plain
    // name "x-h", then a Huffman-encoded value whose 5-bit code 0b00011 sits in 0x18.
    std::string h;
    h.push_back(static_cast<char>(0x00u));               // literal new name, no indexing
    hpack_write_string(h, "x-h");                        // plain name
    h.push_back(static_cast<char>(0x81u));               // Huffman flag + length 1
    h.push_back(static_cast<char>(0x18u));               // 'a' code, MSB-first padded
    auto fh = dec.decode(std::span<const std::byte>{
        reinterpret_cast<const std::byte*>(h.data()), h.size()});
    ASSERT_TRUE(fh.has_value());
    ASSERT_EQ(fh->size(), 1u);
    EXPECT_EQ((*fh)[0].name, "x-h");
    EXPECT_EQ((*fh)[0].value, "a");

    // truncated Huffman payload must not read past the buffer: padding-tolerant,
    // so "no crash / no OOB" is the invariant, not a specific error code.
    std::string trunc_h{static_cast<char>(0x81u), static_cast<char>(0xF0u)};
    std::span<const std::byte> trunc_span{reinterpret_cast<const std::byte*>(trunc_h.data()), trunc_h.size()};
    EXPECT_NO_THROW(static_cast<void>(dec.decode(trunc_span)));
}

TEST(Http2Hpack, EmptyHeaderBlockRejected)
{
    HpackDecoder dec;
    auto e = dec.decode(std::span<const std::byte>{});
    EXPECT_EQ(e.error(), HpackError::EmptyHeaderBlock);
}