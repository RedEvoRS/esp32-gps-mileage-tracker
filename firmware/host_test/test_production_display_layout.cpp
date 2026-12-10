#include "production_display_layout.h"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace display;
static unsigned cases = 0;

static void fits(const Layout& pixels) {
    for (unsigned i = 0; i < pixels.count; ++i) {
        const auto& t = pixels.text[i];
        for (const char* ch = t.value; *ch; ++ch) assert(std::strchr(kGlyphChars, *ch));
        auto b = textBounds(t.font, t.value);
        assert(t.x + b.left >= kMargin && t.x + b.right <= kPanelWidth - kMargin);
        assert(t.baseline + b.top >= kMargin && t.baseline + b.bottom <= kPanelHeight - kMargin);
        for (unsigned j = 0; j < i; ++j) {
            const auto& other = pixels.text[j];
            auto a = textBounds(other.font, other.value);
            // At least one blank pixel between every pair of ink rectangles.
            assert(t.x + b.left > other.x + a.right || other.x + a.left > t.x + b.right ||
                   t.baseline + b.top > other.baseline + a.bottom ||
                   other.baseline + a.top > t.baseline + b.bottom);
        }
    }
    ++cases;
}
int main() {
    assert(layout({}).count == 0);
    const auto off = layout(switchingOffCard()); fits(off);
    assert(off.count == 1 && off.text[0].font == Font::Codes);
    assert(!std::strcmp(off.text[0].value, "Switching off"));
    const auto usb = layout(usbPowerCard()); fits(usb);
    assert(usb.count == 3);
    const char* usbText[] = {"USB power", "Unplug USB", "to switch off"};
    for (unsigned i = 0; i < 3; ++i) {
        assert(!std::strcmp(usb.text[i].value, usbText[i]));
        assert(usb.text[i].font == Font::Codes);
    }
    auto pixels = layout(statusCard(99, nullptr, 0, "car-01"));
    fits(pixels);
    assert(pixels.count == 3 && pixels.text[0].font == Font::Device);
    assert(!std::strcmp(pixels.text[0].value, "car-01") && pixels.text[0].baseline == 10);
    assert(pixels.text[1].font == Font::Codes && !std::strcmp(pixels.text[1].value, "Sats: 99"));
    assert(pixels.text[1].baseline == 28);
    assert(pixels.text[2].font == Font::Sats && !std::strcmp(pixels.text[2].value, "OK"));
    assert(pixels.text[2].x == 47 && pixels.text[2].baseline == 61);
    auto noId = layout(statusCard(99, nullptr, 0)); fits(noId);
    assert(noId.count == 2 && !std::strcmp(noId.text[0].value, "Sats: 99"));
    assert(!std::strcmp(noId.text[1].value, "OK"));
    auto sats = textBounds(Font::Codes, "Sats: 99");
    assert(sats.advance == 72 && sats.right - sats.left == 70 && sats.bottom - sats.top == 14);
    auto code = textBounds(Font::Codes, "E9999");
    assert(code.advance == 53 && code.right - code.left == 50 && code.bottom - code.top == 14);
    auto error = textBounds(Font::Error, "E9999");
    assert(error.advance == 121 && error.right - error.left == 116 && error.bottom - error.top == 38);
    pixels = layout(statusCard(-1, nullptr, 0, "bench-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "bench-01"));
    assert(!std::strcmp(pixels.text[1].value, "Sats: --"));
    // Preserve high heard counts; defensive huge counts fall back to the smaller font.
    pixels = layout(statusCard(255, nullptr, 0, "car-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[1].value, "Sats: 255") && pixels.text[1].font == Font::Codes);
    pixels = layout(statusCard(2147483647, nullptr, 0, "car-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[1].value, "Sats: 2147483647") && pixels.text[1].font == Font::Device);

    Condition faults[64];
    for (unsigned i = 0; i < 64; ++i) faults[i] = {uint16_t(9900+i), i+1, 0};
    for (unsigned count = 1; count <= 64; ++count) {
        pixels = layout(statusCard(99, faults, count, "pgqy_bench-01")); fits(pixels);
        assert(pixels.count == 2 + (count < kCodeSlots ? count : kCodeSlots));
        assert(!std::strcmp(pixels.text[0].value, "pgqy_bench-01"));
        unsigned visible = count <= kCodeSlots ? count : kCodeSlots-1;
        assert(pixels.overflow == count - visible);
        for (unsigned i = 0; i < visible; ++i) {
            char expected[12]; std::snprintf(expected, sizeof expected, "E%04u", unsigned(faults[i].code));
            assert(!std::strcmp(pixels.text[i+2].value, expected));
        }
        if (count > kCodeSlots) {
            char expected[12]; std::snprintf(expected, sizeof expected, "+%u", count-visible);
            assert(!std::strcmp(pixels.text[5].value, expected));
        }
    }
    assert(!std::strcmp(pixels.text[5].value, "+61"));
    assert(pixels.text[2].baseline == 46 && pixels.text[3].baseline == 46);
    assert(pixels.text[4].baseline == 62 && pixels.text[5].baseline == 62);

    // Device ID coverage: short, 32-char, truncation boundaries, narrow, wide,
    // descenders, negative left bearings, and defensive invalid characters.
    const char* validAlphabet = "abcdefghijklmnopqrstuvwxyz0123456789_-";
    for (const char* p = validAlphabet; *p; ++p) {
        char single[2] = {*p, '\0'};
        pixels = layout(statusCard(99, faults, 4, single)); fits(pixels);
        assert(!std::strcmp(pixels.text[0].value, single));
        char repeat32[33];
        std::memset(repeat32, *p, 32); repeat32[32] = '\0';
        pixels = layout(statusCard(99, faults, 4, repeat32)); fits(pixels);
        fits(layout(statusCard(99, nullptr, 0, repeat32)));
    }
    // Exact fit (124 px) vs 1-char overflow truncation with "...".
    const char* exact124 = "aaaaaaaaaaaaaaaaaaaac"; // 20*'a' (120) + 'c' (4) = 124 px
    assert(textBounds(Font::Device, exact124).right - textBounds(Font::Device, exact124).left == 124);
    pixels = layout(statusCard(12, nullptr, 0, exact124)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, exact124));
    const char* over124 = "aaaaaaaaaaaaaaaaaaaaa"; // 21*'a' = 126 px -> 19*'a' + "..." (122 px)
    pixels = layout(statusCard(12, nullptr, 0, over124)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "aaaaaaaaaaaaaaaaaaa..."));
    // Widest glyph ('m') boundary: 13 fit (116 px), 14 truncate to 12 + "..." (116 px).
    pixels = layout(statusCard(12, nullptr, 0, "mmmmmmmmmmmmm")); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "mmmmmmmmmmmmm"));
    pixels = layout(statusCard(12, nullptr, 0, "mmmmmmmmmmmmmm")); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "mmmmmmmmmmmm..."));
    // Realistic 32-char ID, narrow 32-char ID (fits in full), and 32-char ID
    // whose truncated form + "..." reaches 33 chars (tests Text::value capacity).
    const char* long32 = "my-long-bench-tracker-device-001";
    assert(std::strlen(long32) == 32);
    pixels = layout(statusCard(12, nullptr, 0, long32)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "my-long-bench-tracker..."));
    fits(layout(statusCard(99, faults, 64, long32)));
    const char* narrow32 = "iiiiiiiiiiiiiiiiiiiiiiiiiiiiiiii";
    assert(std::strlen(narrow32) == 32);
    pixels = layout(statusCard(12, nullptr, 0, narrow32)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, narrow32));
    const char* edge33 = "rrrrrrrrrrrrrrrrrrrriiiiiiiiiimm"; // 20*'r' + 10*'i' + "mm" = 127 px
    assert(std::strlen(edge33) == 32);
    pixels = layout(statusCard(12, faults, 4, edge33)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "rrrrrrrrrrrrrrrrrrrriiiiiiiiii..."));
    // Negative left bearing ('t', x=-1) at exact 124 px width.
    const char* negBearing124 = "taaaaaaaaaaaaaaaaaaae"; // left=-1, right=123 -> width=124
    assert(textBounds(Font::Device, negBearing124).right - textBounds(Font::Device, negBearing124).left == 124);
    pixels = layout(statusCard(12, faults, 4, negBearing124)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, negBearing124));
    // Defensive invalid characters map to '?' and stay within bounds.
    pixels = layout(statusCard(12, nullptr, 0, "Car 1!")); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "?ar?1?"));

    // Worst-case token extents, including the complete two-digit overflow range.
    for (unsigned n = 1; n <= 99; ++n) {
        char value[12]; std::snprintf(value, sizeof value, "+%u", n);
        auto b = textBounds(Font::Codes, value);
        assert(b.advance <= 31 && b.right - b.left <= 29 && b.bottom - b.top <= 13);
    }
    // Every four-digit value fits, including glyph 3's below-baseline pixel.
    for (unsigned n = 0; n <= 9999; ++n) {
        fits(layout(errorCard(uint16_t(n))));
        Condition one{uint16_t(n), 1, 0};
        fits(layout(statusCard(int(n % 100), &one, 1, "pgqy_bench-01")));
        auto card = statusCard(int(n % 100), faults, 4, long32);
        for (auto& c : card.codes) c = uint16_t(n);
        fits(layout(card));
    }
    pixels = layout(errorCard(9999)); fits(pixels);
    assert(pixels.count == 1 && !std::strcmp(pixels.text[0].value, "E9999"));
    assert(pixels.text[0].x == 3 && pixels.text[0].baseline == 51);
    pixels = layout(errorCard(6999)); fits(pixels); // unknown code, no description
    assert(pixels.count == 1 && !std::strcmp(pixels.text[0].value, "E6999"));
    std::printf("test_production_display_layout: %u layouts passed (real U8g2 metrics)\n", cases);
}
