// SPDX-License-Identifier: MIT
// libs/transports/http2_raw — HPACK (RFC 7541) encoder/decoder.
//
// Compact header compression for the h2c transport: full static table
// (Appendix A, indices 1..61), dynamic table (insert-front / evict-back),
// integer representation (§5.1) with bounded loops and hard caps, string
// literals with plain and Huffman (§5.2) encodings — decoder-side Huffman uses
// the generated static table in hpack_huffman_table.hpp. No OS headers, no
// external dependencies.

#ifndef TAIPAN_HTTP2_HPACK_HPP
#define TAIPAN_HTTP2_HPACK_HPP

#include "taipan/http2/frame.hpp"
#include "taipan/http2/hpack_huffman_table.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace taipan::http2 {

// --- header field -------------------------------------------------------------
struct HeaderField {
    std::string name;
    std::string value;
    bool never_indexed{false};
};

// --- wire errors --------------------------------------------------------------
enum class HpackError {
    Ok = 0,
    NeedMoreData,            // truncated integer / string literal
    InvalidInteger,          // overlong encoding or value over the cap
    InvalidString,           // string literal longer than the accepted cap
    HuffmanError,            // undecodable Huffman bit sequence
    IndexedInvalid,          // static/dynamic index out of range
    DynamicTableUpdateInvalid,
    EmptyHeaderBlock,
};

// --- static table (RFC 7541 Appendix A; index 0 is unused, 1..61) ------------
namespace detail {

inline constexpr std::array<std::pair<const char*, const char*>, 62> kStaticTableRaw = {{
    {nullptr, nullptr},                                   // 0 (unused)
    {":authority", ""},                                   // 1
    {":method", "GET"},                                   // 2
    {":method", "POST"},                                  // 3
    {":path", "/"},                                       // 4
    {":path", "/index.html"},                             // 5
    {":scheme", "http"},                                  // 6
    {":scheme", "https"},                                 // 7
    {":status", "200"},                                   // 8
    {":status", "204"},                                   // 9
    {":status", "206"},                                   // 10
    {":status", "304"},                                   // 11
    {":status", "400"},                                   // 12
    {":status", "404"},                                   // 13
    {":status", "500"},                                   // 14
    {"accept-charset", ""},                               // 15
    {"accept-encoding", "gzip, deflate"},                 // 16
    {"accept-language", ""},                              // 17
    {"accept-ranges", ""},                                // 18
    {"accept", ""},                                       // 19
    {"access-control-allow-origin", ""},                  // 20
    {"age", ""},                                          // 21
    {"allow", ""},                                        // 22
    {"authorization", ""},                                // 23
    {"cache-control", ""},                                // 24
    {"content-disposition", ""},                          // 25
    {"content-encoding", ""},                             // 26
    {"content-language", ""},                             // 27
    {"content-length", ""},                               // 28
    {"content-location", ""},                             // 29
    {"content-range", ""},                                // 30
    {"content-type", ""},                                 // 31
    {"cookie", ""},                                       // 32
    {"date", ""},                                         // 33
    {"etag", ""},                                         // 34
    {"expect", ""},                                       // 35
    {"expires", ""},                                      // 36
    {"from", ""},                                         // 37
    {"host", ""},                                         // 38
    {"if-match", ""},                                     // 39
    {"if-modified-since", ""},                            // 40
    {"if-none-match", ""},                                // 41
    {"if-range", ""},                                     // 42
    {"if-unmodified-since", ""},                          // 43
    {"last-modified", ""},                                // 44
    {"link", ""},                                         // 45
    {"location", ""},                                     // 46
    {"max-forwards", ""},                                 // 47
    {"proxy-authenticate", ""},                           // 48
    {"proxy-authorization", ""},                          // 49
    {"range", ""},                                        // 50
    {"referer", ""},                                      // 51
    {"refresh", ""},                                      // 52
    {"retry-after", ""},                                  // 53
    {"server", ""},                                       // 54
    {"set-cookie", ""},                                   // 55
    {"strict-transport-security", ""},                    // 56
    {"transfer-encoding", ""},                            // 57
    {"user-agent", ""},                                   // 58
    {"vary", ""},                                         // 59
    {"via", ""},                                          // 60
    {"www-authenticate", ""},                             // 61
}};

[[nodiscard]] inline constexpr auto static_entry(std::size_t index)
    -> std::pair<std::string_view, std::string_view>
{
    if (index == 0 || index >= kStaticTableRaw.size()) return {};
    const auto& [n, v] = kStaticTableRaw[index];
    return {n ? std::string_view{n} : std::string_view{},
            v ? std::string_view{v} : std::string_view{}};
}

inline constexpr std::uint64_t kMaxIntValue     = (std::uint64_t{1} << 32) - 1;   // §7.4 DoS guard
inline constexpr std::uint64_t kMaxStringLength = 65536;
inline constexpr std::uint32_t kMaxDynamicSize  = 65536;
inline constexpr std::size_t   kMaxHeaderCount   = 512;
inline constexpr std::size_t   kMaxDynamicEntries = 1024;

// --- integer representation (RFC 7541 §5.1) -----------------------------------
[[nodiscard]] inline auto hpack_read_int(std::span<const std::byte>::iterator& it,
                                         std::span<const std::byte>::iterator end,
                                         std::uint8_t prefix_bits, std::uint64_t max_value)
    -> std::expected<std::uint64_t, HpackError>
{
    if (it == end) return std::unexpected(HpackError::NeedMoreData);
    const std::uint64_t k_max_prefix = (std::uint64_t{1} << prefix_bits) - 1;
    const std::uint8_t prefix = static_cast<std::uint8_t>(*it) & static_cast<std::uint8_t>(k_max_prefix);
    ++it;
    if (prefix < k_max_prefix) return prefix;

    std::uint64_t value = k_max_prefix;
    std::uint8_t shift = 0;
    for (int octets = 0; octets < 8; ++octets) {      // hard cap: 8 continuation octets
        if (it == end) return std::unexpected(HpackError::NeedMoreData);
        const std::uint8_t b = static_cast<std::uint8_t>(*it);
        ++it;
        if (shift > 56) return std::unexpected(HpackError::InvalidInteger);
        value += (static_cast<std::uint64_t>(b & 0x7F) << shift);
        if (value > max_value) return std::unexpected(HpackError::InvalidInteger);
        if ((b & 0x80u) == 0) return value;
        shift += 7;
    }
    return std::unexpected(HpackError::InvalidInteger);   // overlong encoding
}

inline void hpack_write_int(std::string& out, std::uint64_t value, std::uint8_t prefix_bits,
                            std::uint8_t prefix_byte = 0) noexcept
{
    const std::uint64_t k_max_prefix = (std::uint64_t{1} << prefix_bits) - 1;
    if (value < k_max_prefix) {
        out.push_back(static_cast<char>(prefix_byte | static_cast<std::uint8_t>(value)));
        return;
    }
    out.push_back(static_cast<char>(prefix_byte | static_cast<std::uint8_t>(k_max_prefix)));
    value -= k_max_prefix;
    while (value >= 128) {
        out.push_back(static_cast<char>((static_cast<std::uint8_t>(value & 0x7F) | 0x80u)));
        value >>= 7;
    }
    out.push_back(static_cast<char>(static_cast<std::uint8_t>(value & 0x7F)));
}

// --- string literal (RFC 7541 §5.2) -------------------------------------------
[[nodiscard]] inline auto hpack_read_string(std::span<const std::byte>::iterator& it,
                                            std::span<const std::byte>::iterator end)
    -> std::expected<std::string, HpackError>
{
    if (it == end) return std::unexpected(HpackError::NeedMoreData);
    const bool huffman = (static_cast<std::uint8_t>(*it) & 0x80u) != 0;
    auto len_or = hpack_read_int(it, end, 7, kMaxStringLength);
    if (!len_or) return std::unexpected(len_or.error());
    const auto slen = static_cast<std::size_t>(*len_or);
    if (static_cast<std::size_t>(end - it) < slen) return std::unexpected(HpackError::NeedMoreData);
    const auto data = std::span<const std::byte>{it, it + static_cast<std::ptrdiff_t>(slen)};
    it += static_cast<std::ptrdiff_t>(slen);
    if (!huffman) return std::string{reinterpret_cast<const char*>(data.data()), data.size()};

    // Huffman decode (§5.2 / Appendix B): MSB-first bitstream; kHpackHuffmanTable
    // is indexed by symbol (0..256), i.e. the table index IS the symbol.
    std::string out;
    out.reserve(slen);
    constexpr int k_min_code_len = 5;
    constexpr int k_max_code_len = 30;
    constexpr std::uint32_t k_eos_code = 0x3FFFFFFFu;     // sym 256, len 30
    auto mask_for = [](int l) -> std::uint32_t {
        return l >= 32 ? 0xFFFFFFFFu : ((1u << l) - 1u);
    };
    std::uint64_t bitbuf = 0;
    int bits_in = 0;
    for (std::size_t i = 0; i < slen; ++i) {
        bitbuf = (bitbuf << 8) | static_cast<std::uint8_t>(data[i]);
        bits_in += 8;
        while (bits_in >= k_min_code_len) {
            bool matched = false;
            for (std::size_t sym = 0; sym < kHpackHuffmanTable.size(); ++sym) {
                const auto& ent = kHpackHuffmanTable[sym];
                if (ent.bit_len == 0 || ent.bit_len > static_cast<unsigned>(bits_in)) continue;
                const std::uint32_t mask = mask_for(static_cast<int>(ent.bit_len));
                const std::uint32_t top = static_cast<std::uint32_t>(bitbuf >> (bits_in - static_cast<int>(ent.bit_len))) & mask;
                if (top != (ent.code & mask)) continue;
                if (sym == 256) { matched = true; break; }        // EOS padding symbol — stop this string
                out.push_back(static_cast<char>(static_cast<unsigned char>(sym & 0xFF)));
                bits_in -= static_cast<int>(ent.bit_len);
                matched = true;
                break;
            }
            if (!matched) {
                if (bits_in < k_max_code_len) break;              // need more bits for this code
                return std::unexpected(HpackError::HuffmanError);
            }
        }
        bitbuf &= (bits_in == 0) ? 0 : ((std::uint64_t{1} << bits_in) - 1);
    }
    // Tail bits (RFC padding, 1..7 bits) must be an all-ones EOS prefix.
    if (bits_in > k_max_code_len) return std::unexpected(HpackError::HuffmanError);
    if (bits_in >= k_min_code_len) {
        const std::uint32_t top = static_cast<std::uint32_t>(bitbuf >> (bits_in - k_min_code_len));
        if (top != (k_eos_code >> (k_max_code_len - k_min_code_len)))
            return std::unexpected(HpackError::HuffmanError);
    }
    return out;
}

inline void hpack_write_string(std::string& out, std::string_view s, bool /*huffman*/ = false) noexcept
{
    const std::uint64_t len = s.size();
    const std::uint8_t flag = 0x00u;                             // plain literal; Huffman disabled by default
    if (len < 127) {
        out.push_back(static_cast<char>(flag | static_cast<std::uint8_t>(len)));
    } else {
        out.push_back(static_cast<char>(flag | 0x7Fu));          // max prefix + continuations
        std::uint64_t rem = len - 127;
        while (rem >= 128) {
            out.push_back(static_cast<char>(static_cast<std::uint8_t>(rem & 0x7Fu) | static_cast<std::uint8_t>(0x80u)));
            rem >>= 7;
        }
        out.push_back(static_cast<char>(static_cast<std::uint8_t>(rem & 0x7F)));
    }
    out.append(s.data(), s.size());
}

} // namespace detail

// --- decoder ------------------------------------------------------------------
class HpackDecoder {
  public:
    explicit HpackDecoder(std::uint32_t dynamic_table_size = 4096) noexcept
        : dynamic_max_{std::min(dynamic_table_size, detail::kMaxDynamicSize)} {}

    void set_dynamic_max(std::uint32_t max_size) noexcept
    {
        dynamic_max_ = std::min(max_size, detail::kMaxDynamicSize);
        evict_dynamic();
    }

    [[nodiscard]] auto decode(std::span<const std::byte> wire)
        -> std::expected<std::vector<HeaderField>, HpackError>
    {
        std::vector<HeaderField> out;
        auto it = wire.begin();
        const auto end = wire.end();
        while (it != end) {
            const std::uint8_t b = static_cast<std::uint8_t>(*it);
            if ((b & 0x80u) != 0) {                                   // indexed (§6.1)
                auto idx_or = detail::hpack_read_int(it, end, 7, detail::kMaxDynamicSize + 1024);
                if (!idx_or) return std::unexpected(idx_or.error());
                auto hf = resolve_index(static_cast<std::size_t>(*idx_or));
                if (hf.name.empty()) return std::unexpected(HpackError::IndexedInvalid);
                out.push_back(std::move(hf));
            } else if ((b & 0x40u) != 0) {                            // literal w/ incremental indexing (§6.2.1)
                auto hf = decode_literal(it, end, 6, true);
                if (!hf) return std::unexpected(hf.error());
                insert_dynamic(*hf);
                out.push_back(std::move(*hf));
            } else if ((b & 0x20u) != 0) {                            // dynamic table size update (§6.3)
                auto sz_or = detail::hpack_read_int(it, end, 5, detail::kMaxDynamicSize);
                if (!sz_or) return std::unexpected(sz_or.error());
                if (*sz_or > dynamic_max_) return std::unexpected(HpackError::DynamicTableUpdateInvalid);
                set_dynamic_max(static_cast<std::uint32_t>(*sz_or));
            } else {                                                  // literal w/o / never indexing (§6.2.2/6.2.3)
                auto hf = decode_literal(it, end, 4, false);
                if (!hf) return std::unexpected(hf.error());
                out.push_back(std::move(*hf));
            }
            if (out.size() > detail::kMaxHeaderCount) return std::unexpected(HpackError::InvalidInteger);
        }
        if (out.empty()) return std::unexpected(HpackError::EmptyHeaderBlock);
        return out;
    }

  private:
    [[nodiscard]] auto resolve_index(std::size_t idx) -> HeaderField
    {
        if (idx <= 61) {
            const auto [n, v] = detail::static_entry(idx);
            if (n.empty()) return {};
            return {std::string{n}, std::string{v}, false};
        }
        const std::size_t dyn = idx - 62;
        if (dyn < dynamic_.size())
            return {dynamic_[dyn].name, dynamic_[dyn].value, dynamic_[dyn].never_indexed};
        return {};
    }

    [[nodiscard]] auto decode_literal(std::span<const std::byte>::iterator& it,
                                      std::span<const std::byte>::iterator end,
                                      std::uint8_t prefix_bits, bool indexed) -> std::expected<HeaderField, HpackError>
    {
        const std::uint8_t prefix_mask = static_cast<std::uint8_t>((1u << prefix_bits) - 1);
        const bool never_indexed = !indexed && ((static_cast<std::uint8_t>(*it) & 0x10u) != 0);
        HeaderField hf;
        hf.never_indexed = never_indexed;
        auto name_idx_or = detail::hpack_read_int(it, end, prefix_bits, 61 + dynamic_.size() + 1);
        if (!name_idx_or) return std::unexpected(name_idx_or.error());
        if (*name_idx_or == 0) {
            auto name_or = detail::hpack_read_string(it, end);
            if (!name_or) return std::unexpected(name_or.error());
            hf.name = std::move(*name_or);
        } else {
            hf = resolve_index(static_cast<std::size_t>(*name_idx_or));
            if (hf.name.empty()) return std::unexpected(HpackError::IndexedInvalid);
            hf.value.clear();
        }
        auto val_or = detail::hpack_read_string(it, end);
        if (!val_or) return std::unexpected(val_or.error());
        hf.value = std::move(*val_or);
        return hf;
    }

    void insert_dynamic(HeaderField hf)
    {
        dynamic_.insert(dynamic_.begin(), std::move(hf));
        evict_dynamic();
    }

    void evict_dynamic()
    {
        std::size_t total = 0;
        for (const auto& e : dynamic_) total += e.name.size() + e.value.size() + 32;
        while (!dynamic_.empty() && (total > dynamic_max_ || dynamic_.size() > detail::kMaxDynamicEntries)) {
            const auto& e = dynamic_.back();
            total -= e.name.size() + e.value.size() + 32;
            dynamic_.pop_back();
        }
    }

    std::deque<HeaderField> dynamic_;      // index 62 == front()
    std::uint32_t dynamic_max_{4096};
};

// --- encoder (literals only; dynamic table unused — simple and interoperable) --
class HpackEncoder {
  public:
    [[nodiscard]] auto encode(const std::vector<HeaderField>& fields) -> std::string
    {
        std::string out;
        for (const auto& hf : fields) encode_field(out, hf);
        return out;
    }

    // :status — exact static-table hits for the common statuses (8..14), else literal.
    [[nodiscard]] auto encode_status(int status) -> std::string
    {
        const std::string s = std::to_string(status);
        for (std::size_t i = 8; i <= 14; ++i) {
            auto [n, v] = detail::static_entry(i);
            if (v == s) return {static_cast<char>(0x80u | static_cast<char>(i))};
        }
        std::string out;
        out.push_back(static_cast<char>(0x08u));                 // literal w/o indexing, name index 8
        detail::hpack_write_string(out, s);
        return out;
    }

    // content-type — literal w/o indexing with static name index 31.
    [[nodiscard]] auto encode_content_type(std::string_view ct) -> std::string
    {
        std::string out;
        detail::hpack_write_int(out, 31, 4);                     // 0x0F 0x10 → 31 in a 4-bit prefix
        detail::hpack_write_string(out, ct);
        return out;
    }

    [[nodiscard]] auto encode_request_headers(std::string_view method, std::string_view path,
                                              std::string_view authority,
                                              std::span<const std::pair<std::string, std::string>> headers)
        -> std::string
    {
        std::vector<HeaderField> fields;
        fields.push_back({":method", std::string{method}});
        fields.push_back({":path", std::string{path}});
        fields.push_back({":scheme", "https"});
        if (!authority.empty()) fields.push_back({":authority", std::string{authority}});
        for (const auto& [n, v] : headers) fields.push_back({std::string{n}, std::string{v}});
        return encode(fields);
    }

    [[nodiscard]] auto encode_response_headers(int status, std::string_view content_type = "application/json")
        -> std::string
    {
        std::string out = encode_status(status);
        out += encode_content_type(content_type);
        return out;
    }

  private:
    void encode_field(std::string& out, const HeaderField& hf)
    {
        for (std::size_t i = 1; i <= 61; ++i) {                  // exact static hit → indexed (§6.1)
            auto [n, v] = detail::static_entry(i);
            if (n == hf.name && v == hf.value) {
                out.push_back(static_cast<char>(0x80u | static_cast<char>(i)));
                return;
            }
        }
        std::size_t name_idx = 0;                                 // name-only static hit
        for (std::size_t i = 1; i <= 61; ++i) {
            auto [n, v] = detail::static_entry(i);
            if (n == hf.name) { name_idx = i; break; }
        }
        if (name_idx != 0) {
            detail::hpack_write_int(out, name_idx, 4);           // 0x00 prefix + indexed name
            detail::hpack_write_string(out, hf.value);
        } else {
            out.push_back(static_cast<char>(0x00u));             // literal new name
            detail::hpack_write_string(out, hf.name);
            detail::hpack_write_string(out, hf.value);
        }
    }
};

} // namespace taipan::http2

#endif // TAIPAN_HTTP2_HPACK_HPP