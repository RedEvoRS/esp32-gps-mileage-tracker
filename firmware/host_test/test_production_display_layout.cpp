#include "production_display_layout.h"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace display;
static unsigned cases = 0;

static void fits(const Layout& pixels) {
    if (pixels.divider.height > 0) {
        assert(pixels.divider.x == kDividerX && pixels.divider.y == kDividerY &&
               pixels.divider.height == kDividerHeight);
        assert(pixels.divider.x >= kMargin && pixels.divider.x + 1 <= kPanelWidth - kMargin);
        assert(pixels.divider.y >= kMargin && pixels.divider.y + pixels.divider.height <= kPanelHeight - kMargin);
    }
    for (unsigned i = 0; i < pixels.count; ++i) {
        const auto& t = pixels.text[i];
        for (const char* ch = t.value; *ch; ++ch) assert(std::strchr(kGlyphChars, *ch));
        auto b = textBounds(t.font, t.value);
        assert(t.x >= 0);
        assert(t.x + b.left >= kMargin && t.x + b.right <= kPanelWidth - kMargin);
        assert(t.baseline + b.top >= kMargin && t.baseline + b.bottom <= kPanelHeight - kMargin);
        if (pixels.divider.height > 0) {
            bool inLeft = t.x + b.left >= kLeftColX && t.x + b.right <= kLeftColX + kColWidth;
            bool inRight = t.x + b.left >= kRightColX && t.x + b.right <= kRightColX + kColWidth;
            assert(inLeft || inRight);
            // At least one blank pixel between every ink box and the divider.
            assert(t.x + b.right < pixels.divider.x || t.x + b.left > pixels.divider.x + 1 ||
                   t.baseline + b.bottom < pixels.divider.y ||
                   t.baseline + b.top > pixels.divider.y + pixels.divider.height);
        }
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
    const auto blank = layout({});
    assert(blank.count == 0 && blank.divider.height == 0);
    const auto off = layout(switchingOffCard()); fits(off);
    assert(off.count == 1 && off.divider.height == 0 && off.text[0].font == Font::HelvB14);
    assert(!std::strcmp(off.text[0].value, "Switching off"));
    const auto usb = layout(usbPowerCard()); fits(usb);
    assert(usb.count == 3 && usb.divider.height == 0);
    const char* usbText[] = {"USB power", "Unplug USB", "to switch off"};
    for (unsigned i = 0; i < 3; ++i) {
        assert(!std::strcmp(usb.text[i].value, usbText[i]));
        assert(usb.text[i].font == Font::HelvB14);
    }

    // Two-column status card: car-01, 2-digit sats, 0 codes (OK).
    auto pixels = layout(statusCard(99, nullptr, 0, "car-01")); fits(pixels);
    assert(pixels.divider.x == 64 && pixels.divider.y == 4 && pixels.divider.height == 56);
    assert(pixels.count == 5);
    assert(pixels.text[0].font == Font::HelvB14 && !std::strcmp(pixels.text[0].value, "car") && pixels.text[0].baseline == 29);
    assert(pixels.text[1].font == Font::HelvB14 && !std::strcmp(pixels.text[1].value, "01") && pixels.text[1].baseline == 49);
    assert(pixels.text[2].font == Font::HelvB08 && !std::strcmp(pixels.text[2].value, "Sats") && pixels.text[2].baseline == 24);
    assert(pixels.text[3].font == Font::Logisoso22 && !std::strcmp(pixels.text[3].value, "99") && pixels.text[3].baseline == 24);
    {
        auto lb = textBounds(pixels.text[2].font, pixels.text[2].value);
        auto cb = textBounds(pixels.text[3].font, pixels.text[3].value);
        assert((pixels.text[3].x + cb.left) - (pixels.text[2].x + lb.right) == kSatsGap);
    }
    assert(pixels.text[4].font == Font::Logisoso26 && !std::strcmp(pixels.text[4].value, "OK"));
    assert(pixels.text[4].x == 79 && pixels.text[4].baseline == 61);

    // No device ID: divider still drawn, right column only.
    auto noId = layout(statusCard(99, nullptr, 0)); fits(noId);
    assert(noId.count == 3 && noId.divider.height == 56);
    assert(!std::strcmp(noId.text[0].value, "Sats") && !std::strcmp(noId.text[1].value, "99"));
    assert(!std::strcmp(noId.text[2].value, "OK"));

    // Fundamental glyph metrics sanity checks.
    auto satsLabel = textBounds(Font::HelvB08, "Sats");
    assert(satsLabel.advance == 23 && satsLabel.right - satsLabel.left == 22 && satsLabel.bottom - satsLabel.top == 8);
    auto satsCount = textBounds(Font::Logisoso22, "99");
    assert(satsCount.advance == 28 && satsCount.right - satsCount.left == 25 && satsCount.bottom - satsCount.top == 22);
    auto code = textBounds(Font::HelvB14, "E9999");
    assert(code.advance == 53 && code.right - code.left == 50 && code.bottom - code.top == 14);
    auto error = textBounds(Font::Logisoso38, "E9999");
    assert(error.advance == 121 && error.right - error.left == 116 && error.bottom - error.top == 38);

    // Sats --, 2-digit, 3-digit (logisoso22 fallback to helvB14 when pair > 60 px), and defensive counts.
    pixels = layout(statusCard(-1, nullptr, 0, "bench-01")); fits(pixels);
    assert(pixels.count == 5);
    assert(!std::strcmp(pixels.text[0].value, "bench") && pixels.text[0].baseline == 29);
    assert(!std::strcmp(pixels.text[1].value, "01") && pixels.text[1].baseline == 49);
    assert(!std::strcmp(pixels.text[2].value, "Sats") && pixels.text[2].font == Font::HelvB08);
    assert(!std::strcmp(pixels.text[3].value, "--") && pixels.text[3].font == Font::Logisoso22 && pixels.text[3].baseline == 24);
    for (int n = 0; n <= 999; ++n) {
        pixels = layout(statusCard(n, nullptr, 0, "car-01")); fits(pixels);
        assert(pixels.text[2].baseline == 24 && pixels.text[3].baseline == 24);
        auto lb = textBounds(pixels.text[2].font, pixels.text[2].value);
        auto cb = textBounds(pixels.text[3].font, pixels.text[3].value);
        assert((pixels.text[3].x + cb.left) - (pixels.text[2].x + lb.right) == kSatsGap);
        if (n <= 99) assert(pixels.text[3].font == Font::Logisoso22);
    }
    pixels = layout(statusCard(100, nullptr, 0, "car-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[3].value, "100") && pixels.text[3].font == Font::HelvB14 && pixels.text[3].baseline == 24);
    pixels = layout(statusCard(255, nullptr, 0, "car-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[3].value, "255") && pixels.text[3].font == Font::HelvB14 && pixels.text[3].baseline == 24);
    pixels = layout(statusCard(999, nullptr, 0, "car-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[3].value, "999") && pixels.text[3].font == Font::HelvB14 && pixels.text[3].baseline == 24);
    pixels = layout(statusCard(5120, nullptr, 0, "car-01")); fits(pixels);
    assert(!std::strcmp(pixels.text[3].value, "5120") && pixels.text[3].font == Font::HelvB08);
    pixels = layout(statusCard(2147483647, nullptr, 0, "car-01")); fits(pixels);
    assert(pixels.text[3].font == Font::HelvB08);

    // Code counts: 0, 1, 2, 3, 5, 64 and every count 1..64 across all pages.
    Condition faults[64];
    for (unsigned i = 0; i < 64; ++i) faults[i] = {uint16_t(9900 + i), i + 1, 0};
    // 1 code: baseline 54.
    pixels = layout(statusCard(12, faults, 1, "car-01")); fits(pixels);
    assert(pixels.count == 5);
    assert(pixels.text[4].font == Font::HelvB14 && !std::strcmp(pixels.text[4].value, "E9900") && pixels.text[4].baseline == 54);
    // 2 codes: baselines 44 and 62 in severity order.
    Condition mixed[] = {{3002, 1, 0}, {4003, 2, 0}};
    pixels = layout(statusCard(12, mixed, 2, "car-01")); fits(pixels);
    assert(pixels.count == 6);
    assert(!std::strcmp(pixels.text[4].value, "E4003") && pixels.text[4].baseline == 44);
    assert(!std::strcmp(pixels.text[5].value, "E3002") && pixels.text[5].baseline == 62);
    // 3 codes: page 0 shows 2 codes (44, 62), page 1 shows 1 code (54), page 2 wraps to 0.
    pixels = layout(statusCard(12, faults, 3, "car-01", 0)); fits(pixels);
    assert(pixels.count == 6 && !std::strcmp(pixels.text[4].value, "E9900") && pixels.text[4].baseline == 44);
    assert(!std::strcmp(pixels.text[5].value, "E9901") && pixels.text[5].baseline == 62);
    pixels = layout(statusCard(12, faults, 3, "car-01", 1)); fits(pixels);
    assert(pixels.count == 5 && !std::strcmp(pixels.text[4].value, "E9902") && pixels.text[4].baseline == 54);
    pixels = layout(statusCard(12, faults, 3, "car-01", 2)); fits(pixels);
    assert(pixels.count == 6 && !std::strcmp(pixels.text[4].value, "E9900") && !std::strcmp(pixels.text[5].value, "E9901"));
    // 5 codes: 3 pages ([0,1], [2,3], [4]).
    pixels = layout(statusCard(12, faults, 5, "car-01", 0)); fits(pixels);
    assert(pixels.count == 6 && !std::strcmp(pixels.text[4].value, "E9900") && !std::strcmp(pixels.text[5].value, "E9901"));
    pixels = layout(statusCard(12, faults, 5, "car-01", 1)); fits(pixels);
    assert(pixels.count == 6 && !std::strcmp(pixels.text[4].value, "E9902") && !std::strcmp(pixels.text[5].value, "E9903"));
    pixels = layout(statusCard(12, faults, 5, "car-01", 2)); fits(pixels);
    assert(pixels.count == 5 && !std::strcmp(pixels.text[4].value, "E9904") && pixels.text[4].baseline == 54);
    // All 1..64 counts and every page of 64 codes (32 pages), no "+N".
    for (unsigned count = 1; count <= 64; ++count) {
        size_t pages = codePages(count);
        for (size_t page = 0; page < pages; ++page) {
            pixels = layout(statusCard(99, faults, count, "pgqy_bench-01", uint8_t(page))); fits(pixels);
            assert(!std::strcmp(pixels.text[0].value, "pgqy") && pixels.text[0].baseline == 29);
            assert(!std::strcmp(pixels.text[1].value, "benc...") && pixels.text[1].baseline == 49);
            size_t start = page * kCodesPerPage;
            size_t shown = count - start > kCodesPerPage ? kCodesPerPage : count - start;
            assert(pixels.count == 4 + shown);
            for (size_t i = 0; i < shown; ++i) {
                char expected[12]; std::snprintf(expected, sizeof expected, "E%04u", unsigned(faults[start + i].code));
                assert(!std::strcmp(pixels.text[4 + i].value, expected));
                assert(pixels.text[4 + i].font == Font::HelvB14);
                assert(pixels.text[4 + i].baseline == (shown == 1 ? 54 : 44 + int(i) * 18));
            }
        }
    }

    // Device names: split rules, trailing/leading separators, 32-char with/without separator,
    // truncation boundaries, negative left bearings, all valid alphabet chars, and invalid chars.
    pixels = layout(statusCard(12, nullptr, 0, "abc")); fits(pixels);
    assert(pixels.count == 4 && !std::strcmp(pixels.text[0].value, "abc") && pixels.text[0].baseline == 39);
    pixels = layout(statusCard(12, nullptr, 0, "car-")); fits(pixels);
    assert(pixels.count == 4 && !std::strcmp(pixels.text[0].value, "car") && pixels.text[0].baseline == 39);
    pixels = layout(statusCard(12, nullptr, 0, "car_")); fits(pixels);
    assert(pixels.count == 4 && !std::strcmp(pixels.text[0].value, "car") && pixels.text[0].baseline == 39);
    pixels = layout(statusCard(12, nullptr, 0, "a_b")); fits(pixels);
    assert(pixels.count == 5 && !std::strcmp(pixels.text[0].value, "a") && pixels.text[0].baseline == 29);
    assert(!std::strcmp(pixels.text[1].value, "b") && pixels.text[1].baseline == 49);
    pixels = layout(statusCard(12, nullptr, 0, "-abc")); fits(pixels);
    assert(pixels.count == 4 && !std::strcmp(pixels.text[0].value, "-abc") && pixels.text[0].baseline == 39);
    pixels = layout(statusCard(12, nullptr, 0, "-abc-")); fits(pixels);
    assert(pixels.count == 4 && !std::strcmp(pixels.text[0].value, "-abc") && pixels.text[0].baseline == 39);
    // Exact 60 px width vs 1-px overflow truncation in helvB14_tr.
    const char* exact60 = "aaaaat";
    assert(textBounds(Font::HelvB14, exact60).right - textBounds(Font::HelvB14, exact60).left == 60);
    pixels = layout(statusCard(12, nullptr, 0, exact60)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, exact60));
    const char* over60 = "aaaaaf";
    assert(textBounds(Font::HelvB14, over60).right - textBounds(Font::HelvB14, over60).left == 61);
    pixels = layout(statusCard(12, nullptr, 0, over60)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "aaaa..."));
    // Negative left bearing ('j', x=-1) at exact 60 px width.
    const char* negBearing60 = "jaaaae";
    assert(textBounds(Font::HelvB14, negBearing60).right - textBounds(Font::HelvB14, negBearing60).left == 60);
    pixels = layout(statusCard(12, faults, 2, negBearing60)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, negBearing60));
    // Widest glyph ('m') boundary: 3 fit (49 px), 4 truncate to 2 + "..." (47 px).
    pixels = layout(statusCard(12, nullptr, 0, "mmm")); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "mmm"));
    pixels = layout(statusCard(12, nullptr, 0, "mmmm")); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "mm..."));
    // 32-character names with and without a separator.
    const char* longSep32 = "my-long-bench-tracker-device-001";
    assert(std::strlen(longSep32) == 32);
    pixels = layout(statusCard(12, nullptr, 0, longSep32)); fits(pixels);
    assert(pixels.count == 5);
    assert(!std::strcmp(pixels.text[0].value, "my") && pixels.text[0].baseline == 29);
    assert(!std::strcmp(pixels.text[1].value, "long-...") && pixels.text[1].baseline == 49);
    fits(layout(statusCard(99, faults, 64, longSep32, 31)));
    const char* longNoSep32 = "abcdefghijklmnopqrstuvwxyz012345";
    assert(std::strlen(longNoSep32) == 32);
    pixels = layout(statusCard(12, nullptr, 0, longNoSep32)); fits(pixels);
    assert(pixels.count == 4);
    assert(!std::strcmp(pixels.text[0].value, "abcd...") && pixels.text[0].baseline == 39);
    const char* narrow32 = "iiiiiiiiiiiiiiiiiiiiiiiiiiiiiiii";
    assert(std::strlen(narrow32) == 32);
    pixels = layout(statusCard(12, nullptr, 0, narrow32)); fits(pixels);
    assert(!std::strcmp(pixels.text[0].value, "iiiiiiiii...") && pixels.text[0].baseline == 39);
    // Invalid characters map to '?' before/after splitting and stay within bounds.
    pixels = layout(statusCard(12, nullptr, 0, "Car 1!")); fits(pixels);
    assert(pixels.count == 4 && !std::strcmp(pixels.text[0].value, "?ar?1?") && pixels.text[0].baseline == 39);
    pixels = layout(statusCard(12, nullptr, 0, "Car-01!")); fits(pixels);
    assert(pixels.count == 5 && !std::strcmp(pixels.text[0].value, "?ar") && !std::strcmp(pixels.text[1].value, "01?"));
    const char* validAlphabet = "abcdefghijklmnopqrstuvwxyz0123456789_-";
    for (const char* p = validAlphabet; *p; ++p) {
        char single[2] = {*p, '\0'};
        pixels = layout(statusCard(99, faults, 2, single)); fits(pixels);
        assert(!std::strcmp(pixels.text[0].value, single) && pixels.text[0].baseline == 39);
        char repeat32[33];
        std::memset(repeat32, *p, 32); repeat32[32] = '\0';
        fits(layout(statusCard(99, faults, 2, repeat32)));
        fits(layout(statusCard(99, nullptr, 0, repeat32)));
    }

    // Every four-digit value fits, including glyph 3's below-baseline pixel.
    for (unsigned n = 0; n <= 9999; ++n) {
        fits(layout(errorCard(uint16_t(n))));
        Condition one{uint16_t(n), 1, 0};
        fits(layout(statusCard(int(n % 100), &one, 1, "pgqy_bench-01")));
        auto card = statusCard(int(n % 100), faults, 2, longSep32);
        card.codes[0] = card.codes[1] = uint16_t(n);
        fits(layout(card));
    }
    pixels = layout(errorCard(9999)); fits(pixels);
    assert(pixels.count == 1 && pixels.divider.height == 0 && !std::strcmp(pixels.text[0].value, "E9999"));
    assert(pixels.text[0].x == 3 && pixels.text[0].baseline == 51);
    pixels = layout(errorCard(6999)); fits(pixels); // unknown code, no description
    assert(pixels.count == 1 && !std::strcmp(pixels.text[0].value, "E6999"));
    pixels = layout(errorCard(65535)); fits(pixels); // defensive 5-digit fallback
    assert(pixels.count == 1 && pixels.text[0].font == Font::Logisoso26);
    std::printf("test_production_display_layout: %u layouts passed (real U8g2 metrics)\n", cases);
}
