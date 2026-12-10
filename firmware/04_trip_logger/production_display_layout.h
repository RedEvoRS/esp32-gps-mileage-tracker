// Pure pixel layout, using glyph metrics extracted from the pinned U8g2 fonts.
#pragma once
#include <cstdio>
#include <cstring>
#include "display_model.h"
#include "display_font_metrics.h"

namespace display {
constexpr int kPanelWidth = 128, kPanelHeight = 64, kMargin = 2;
constexpr int kDividerX = 64, kDividerY = 4, kDividerHeight = 56; // y=4..59 inclusive
constexpr int kLeftColX = 2, kRightColX = 66, kColWidth = 60;
constexpr int kSatsGap = 3;
constexpr unsigned kMaxLayoutTexts = 6;
struct Bounds { int left = 0, top = 0, right = 0, bottom = 0, advance = 0; };
inline Bounds textBounds(Font font, const char* text) {
    Bounds out; bool ink = false;
    for (; *text; ++text) {
        size_t i = 0;
        while (kGlyphChars[i] && kGlyphChars[i] != *text) ++i;
        if (!kGlyphChars[i]) continue; // only the bounded card alphabet is used
        const auto& g = kGlyphMetrics[unsigned(font)][i];
        if (g.width && g.height) {
            int left = out.advance + g.x, right = left + g.width;
            int top = -g.height - g.y, bottom = -g.y;
            if (!ink || left < out.left) out.left = left;
            if (!ink || right > out.right) out.right = right;
            if (!ink || top < out.top) out.top = top;
            if (!ink || bottom > out.bottom) out.bottom = bottom;
            ink = true;
        }
        out.advance += g.advance;
    }
    return out; // right/bottom are exclusive
}
struct Text {
    Font font = Font::HelvB14;
    int x = 0, baseline = 0;
    char value[kMaxDeviceId + 4] = {};
};
struct VLine {
    int x = 0, y = 0, height = 0;
};
struct Layout {
    Text text[kMaxLayoutTexts] = {};
    unsigned count = 0;
    VLine divider = {}; // height == 0 means no divider
};
inline void truncateToWidth(Text& text, int maxWidth) {
    size_t len = std::strlen(text.value);
    if (len > kMaxDeviceId) len = kMaxDeviceId;
    auto bounds = textBounds(text.font, text.value);
    if (bounds.right - bounds.left <= maxWidth) return;
    for (size_t prefix = len; prefix > 1; --prefix) {
        size_t keep = prefix - 1;
        std::memcpy(text.value + keep, "...", 4);
        bounds = textBounds(text.font, text.value);
        if (bounds.right - bounds.left <= maxWidth) return;
    }
    std::memcpy(text.value, "...", 4);
}
inline void fitToWidth(Text& text, const char* src, size_t len, int maxWidth) {
    if (len > kMaxDeviceId) len = kMaxDeviceId;
    std::memcpy(text.value, src, len);
    text.value[len] = '\0';
    truncateToWidth(text, maxWidth);
}
inline void centre(Text& text, int left, int width) {
    auto bounds = textBounds(text.font, text.value);
    text.x = left + (width - (bounds.right - bounds.left)) / 2 - bounds.left;
}
inline void addDeviceName(Layout& result, const char* deviceId) {
    if (!deviceId || !deviceId[0]) return;
    char clean[kMaxDeviceId + 1] = {};
    size_t len = 0;
    for (; len < kMaxDeviceId && deviceId[len]; ++len) {
        char ch = deviceId[len];
        bool valid = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                     ch == '-' || ch == '_';
        clean[len] = valid ? ch : '?';
    }
    clean[len] = '\0';
    size_t sep = 0;
    while (sep < len && clean[sep] != '-' && clean[sep] != '_') ++sep;
    if (sep > 0 && sep + 1 < len) {
        auto& top = result.text[result.count++];
        top.font = Font::HelvB14;
        fitToWidth(top, clean, sep, kColWidth);
        top.baseline = 29;
        centre(top, kLeftColX, kColWidth);

        auto& bottom = result.text[result.count++];
        bottom.font = Font::HelvB14;
        fitToWidth(bottom, clean + sep + 1, len - sep - 1, kColWidth);
        bottom.baseline = 49;
        centre(bottom, kLeftColX, kColWidth);
    } else {
        size_t singleLen = len;
        if (singleLen > 1 && (clean[singleLen - 1] == '-' || clean[singleLen - 1] == '_')) {
            --singleLen;
        }
        auto& line = result.text[result.count++];
        line.font = Font::HelvB14;
        fitToWidth(line, clean, singleLen, kColWidth);
        line.baseline = 39;
        centre(line, kLeftColX, kColWidth);
    }
}
inline Layout layout(const Output& out) {
    Layout result;
    if (!out.powered || out.card == Card::Blank) return result;
    if (out.card == Card::SwitchingOffCard) {
        auto& text = result.text[result.count++];
        std::snprintf(text.value, sizeof text.value, "Switching off");
        auto bounds = textBounds(text.font, text.value);
        text.baseline = (kPanelHeight - (bounds.bottom - bounds.top)) / 2 - bounds.top;
        centre(text, 0, kPanelWidth);
        return result;
    }
    if (out.card == Card::UsbPowerCard) {
        const char* lines[] = {"USB power", "Unplug USB", "to switch off"};
        for (unsigned i = 0; i < 3; ++i) {
            auto& text = result.text[result.count++];
            std::snprintf(text.value, sizeof text.value, "%s", lines[i]);
            text.baseline = 18 + int(i) * 21;
            centre(text, 0, kPanelWidth);
        }
        return result;
    }
    if (out.card == Card::ErrorCard) {
        auto& heading = result.text[result.count++];
        heading.font = Font::Logisoso38;
        std::snprintf(heading.value, sizeof heading.value, "E%04u", unsigned(out.errorCode));
        // Protocol codes have four digits; preserve larger defensive inputs too.
        auto bounds = textBounds(heading.font, heading.value);
        if (bounds.right - bounds.left > kPanelWidth - 2*kMargin) heading.font = Font::Logisoso26;
        bounds = textBounds(heading.font, heading.value);
        heading.baseline = (kPanelHeight - (bounds.bottom - bounds.top)) / 2 - bounds.top;
        centre(heading, 0, kPanelWidth);
        return result;
    }
    result.divider = {kDividerX, kDividerY, kDividerHeight};
    addDeviceName(result, out.deviceId);

    auto& label = result.text[result.count++];
    label.font = Font::HelvB08;
    std::snprintf(label.value, sizeof label.value, "Sats");
    label.baseline = 24;

    auto& count = result.text[result.count++];
    count.font = Font::Logisoso22;
    if (out.heard < 0) std::snprintf(count.value, sizeof count.value, "--");
    else std::snprintf(count.value, sizeof count.value, "%d", out.heard);
    count.baseline = 24;

    auto labelBounds = textBounds(label.font, label.value);
    auto countBounds = textBounds(count.font, count.value);
    int labelWidth = labelBounds.right - labelBounds.left;
    int countWidth = countBounds.right - countBounds.left;
    if (labelWidth + kSatsGap + countWidth > kColWidth) {
        count.font = Font::HelvB14;
        countBounds = textBounds(count.font, count.value);
        countWidth = countBounds.right - countBounds.left;
    }
    if (labelWidth + kSatsGap + countWidth > kColWidth) {
        count.font = Font::HelvB08;
        truncateToWidth(count, kColWidth - labelWidth - kSatsGap);
        countBounds = textBounds(count.font, count.value);
        countWidth = countBounds.right - countBounds.left;
    }
    int pairWidth = labelWidth + kSatsGap + countWidth;
    int pairLeft = kRightColX + (kColWidth - pairWidth) / 2;
    label.x = pairLeft - labelBounds.left;
    count.x = pairLeft + labelWidth + kSatsGap - countBounds.left;

    size_t total = out.codeCount <= 64 ? out.codeCount : 64;
    if (!total) {
        auto& ok = result.text[result.count++];
        ok.font = Font::Logisoso26;
        std::snprintf(ok.value, sizeof ok.value, "OK");
        ok.baseline = 61; // ink y=35..60
        centre(ok, kRightColX, kColWidth);
        return result;
    }
    size_t pages = codePages(total);
    size_t page = out.codePage % pages;
    size_t start = page * kCodesPerPage;
    size_t shown = total - start;
    if (shown > kCodesPerPage) shown = kCodesPerPage;
    for (size_t i = 0; i < shown; ++i) {
        auto& token = result.text[result.count++];
        token.font = Font::HelvB14;
        std::snprintf(token.value, sizeof token.value, "E%04u", unsigned(out.codes[start + i]));
        token.baseline = shown == 1 ? 54 : 44 + int(i) * 18;
        centre(token, kRightColX, kColWidth);
    }
    return result;
}
} // namespace display
