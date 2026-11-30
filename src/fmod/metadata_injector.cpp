#include "fh6/fmod/metadata_injector.hpp"
#include "fh6/log.hpp"
#include "fh6/safe_mem.hpp"

#include <windows.h>
#include <cstring>

namespace fh6::fmod_bridge {

namespace {

constexpr std::ptrdiff_t kTitleOffset  = 0x30;
constexpr std::ptrdiff_t kArtistOffset = 0x50;

// MSVC std::string (x64, 32 bytes):
//   [0..15]  SSO buffer (16 bytes) OR heap pointer at +0
//   [16..23] size
//   [24..31] capacity (15 means SSO, anything > 15 means heap)
struct StringHeader {
    std::byte sso_buf[16];
    std::uint64_t size;
    std::uint64_t cap;
};
static_assert(sizeof(StringHeader) == 32);

constexpr std::uint64_t kSsoCap = 15;

bool write_string_slot(std::byte* target, std::string_view src) noexcept {
    if (!target) return false;

    // Snapshot the existing header. SEH-wrapped: a stale page would
    // otherwise take the game's audio thread down with us.
    StringHeader hdr{};
    if (!safe_read(target, hdr)) return false;
    if (hdr.cap < kSsoCap) return false; // implausible -- not an std::string
    if (hdr.size > hdr.cap) return false;

    const auto new_size = static_cast<std::uint64_t>(src.size());

    auto inplace_overwrite_heap = [&]() -> bool {
        std::byte* heap = nullptr;
        std::memcpy(&heap, hdr.sso_buf, sizeof(heap));
        if (!heap) return false;
        return seh_call([&] {
            std::memcpy(heap, src.data(), src.size());
            heap[src.size()] = std::byte{0};
            std::memcpy(target + 16, &new_size, sizeof(new_size));
        });
    };

    auto inplace_overwrite_sso = [&]() -> bool {
        return seh_call([&] {
            std::memcpy(target, src.data(), src.size());
            target[src.size()] = std::byte{0};
            std::memcpy(target + 16, &new_size, sizeof(new_size));
            // Cap stays at 15 (SSO) -- we don't touch it.
        });
    };

    auto allocate_and_swap = [&]() -> bool {
        // Round up: (size + 32) & ~15. Gives the
        // game a little headroom for in-place follow-up writes.
        const std::uint64_t alloc_cap = (new_size + 32) & ~static_cast<std::uint64_t>(15);
        const auto bytes              = static_cast<SIZE_T>(alloc_cap + 1);
        auto* fresh                   = static_cast<std::byte*>(
            VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        if (!fresh) {
            log::warn("[meta] VirtualAlloc failed for {} bytes", bytes);
            return false;
        }
        std::memcpy(fresh, src.data(), src.size());
        fresh[src.size()] = std::byte{0};

        // Switch the slot atomically-enough: pointer first, then size, then
        // cap. A racing reader picks up either the old (still-valid) buffer
        // or the new one; never a mismatched (ptr, size, cap) trio that
        // points past the end. The old buffer leaks deliberately.
        if (!seh_call([&] {
                std::memcpy(target, &fresh, sizeof(fresh));
                std::memset(target + sizeof(fresh), 0, 16 - sizeof(fresh));
                std::memcpy(target + 16, &new_size, sizeof(new_size));
                std::memcpy(target + 24, &alloc_cap, sizeof(alloc_cap));
            })) {
            VirtualFree(fresh, 0, MEM_RELEASE);
            return false;
        }
        return true;
    };

    const bool is_heap = hdr.cap > kSsoCap;
    if (is_heap) {
        if (new_size <= hdr.cap) return inplace_overwrite_heap();
        return allocate_and_swap();
    }
    if (new_size < 16) return inplace_overwrite_sso();
    return allocate_and_swap();
}

} // namespace

void MetadataInjector::set_target(std::byte* sample_props_body) noexcept {
    if (body_ == sample_props_body) return;
    body_ = sample_props_body;
    reset_cache();
    log::info("[meta] target set to SampleProperties body @0x{:X}",
              reinterpret_cast<uintptr_t>(body_));
}

void MetadataInjector::reset_cache() noexcept {
    last_title_.clear();
    last_artist_.clear();
}

namespace {

// Make a YouTube title displayable by FH6's radio HUD. Observed in game:
// - The HUD font has no glyphs for the CJK lenticular / tortoise-shell
//   brackets ("【Ado】BRAIN") nor for fullwidth forms such as "／"; both
//   render as tofu.
// - ASCII square brackets are eaten by the HUD's text markup: the title
//   "フォニイ／P丸様。[歌ってみた]" showed only "フォニイ□P丸様。".
// So: fullwidth ASCII variants (U+FF01..U+FF5E) become plain ASCII, every
// bracket kind becomes a parenthesis ("(loading)" displays fine), and the
// HTTP API keeps the original title.
std::string hud_safe(std::string_view in) {
    static constexpr struct {
        std::string_view from;
        char to;
    } kMap[] = {
        {"\xE3\x80\x90", '('}, {"\xE3\x80\x91", ')'}, // 【 】
        {"\xE3\x80\x96", '('}, {"\xE3\x80\x97", ')'}, // 〖 〗
        {"\xE3\x80\x94", '('}, {"\xE3\x80\x95", ')'}, // 〔 〕
        {"\xE3\x80\x98", '('}, {"\xE3\x80\x99", ')'}, // 〘 〙
        {"\xE3\x80\x9A", '('}, {"\xE3\x80\x9B", ')'}, // 〚 〛
        {"\xE3\x80\x80", ' '},                        // ideographic space
    };
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size();) {
        const auto b0 = static_cast<unsigned char>(in[i]);
        // Fullwidth ASCII variants: U+FF01..FF3F = EF BC 81..BF,
        // U+FF40..FF5E = EF BD 80..9E. Codepoint - 0xFEE0 is the ASCII char.
        if (b0 == 0xEF && i + 2 < in.size()) {
            const auto b1 = static_cast<unsigned char>(in[i + 1]);
            const auto b2 = static_cast<unsigned char>(in[i + 2]);
            if (b1 == 0xBC && b2 >= 0x81 && b2 <= 0xBF) {
                out.push_back(static_cast<char>(0x20 + (b2 - 0x80)));
                i += 3;
                continue;
            }
            if (b1 == 0xBD && b2 >= 0x80 && b2 <= 0x9E) {
                out.push_back(static_cast<char>(0x60 + (b2 - 0x80)));
                i += 3;
                continue;
            }
        }
        bool replaced = false;
        for (const auto& m : kMap) {
            if (in.substr(i, m.from.size()) == m.from) {
                out.push_back(m.to);
                i += m.from.size();
                replaced = true;
                break;
            }
        }
        if (!replaced) out.push_back(in[i++]);
    }
    // The HUD treats [..] and {..} as markup; show them as parentheses.
    for (auto& c : out) {
        if (c == '[' || c == '{') c = '(';
        else if (c == ']' || c == '}') c = ')';
    }
    return out;
}

} // namespace

bool MetadataInjector::update(std::string_view raw_title, std::string_view raw_artist) noexcept {
    if (!body_) return false;
    const std::string title_s  = hud_safe(raw_title);
    const std::string artist_s = hud_safe(raw_artist);
    const std::string_view title{title_s};
    const std::string_view artist{artist_s};
    if (title == last_title_ && artist == last_artist_) return true;

    bool ok = true;
    
    if (artist != last_artist_) {
        if (write_string_slot(body_ + kArtistOffset, artist)) {
            last_artist_.assign(artist);
        } else {
            log::warn("[meta] artist write failed (len={})", artist.size());
            ok = false;
        }
    }
    if (title != last_title_) {
        if (write_string_slot(body_ + kTitleOffset, title)) {
            last_title_.assign(title);
        } else {
            log::warn("[meta] title write failed (len={})", title.size());
            ok = false;
        }
    }
    if (ok) {
        log::info(R"([meta] wrote "{}" / "{}")", title, artist);
    }
    return ok;
}

} // namespace fh6::fmod_bridge
