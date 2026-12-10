#ifndef DISPLAY_CARD_MS
static constexpr unsigned kExpectedDurationMs = 30000;
#else
static constexpr unsigned kExpectedDurationMs = DISPLAY_CARD_MS;
#endif
#include "display_model.h"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace display;
static_assert(DisplayModel::kDurationMs == kExpectedDurationMs,
              "card duration must use the 30 s default or the build override");
static unsigned cases = 0;
static void usbPowerRegressions() {
    DisplayModel model; DisplayModel::Input in;
    in.motion = Motion::Moving;
    in.now = UINT32_MAX - DisplayModel::kDurationMs / 2;
    in.usbPowerRequest = in.userRequest = true;
    assert(model.update(in).card == Card::UsbPowerCard);
    const uint32_t until = in.now + DisplayModel::kDurationMs;
    in.usbPowerRequest = in.userRequest = false;
    in.now = until - 1;
    assert(model.update(in).card == Card::UsbPowerCard && model.update(in).until == until);
    in.now = until; assert(!model.update(in).powered); ++cases;

    // Short taps still select status, and cannot leave a refusal to replay.
    in.usbPowerRequest = true; model.update(in); in.usbPowerRequest = false;
    ++in.now; in.userRequest = true;
    assert(model.update(in).card == Card::StatusCard);
    in.userRequest = false; in.now += DisplayModel::kDurationMs;
    assert(!model.update(in).powered); ++cases;

    // Refusal feedback retains the interrupted error and the remaining queue.
    model = DisplayModel{}; in = {}; in.motion = Motion::Moving;
    Condition errors[] = {{4003, 1, 0}, {4002, 2, 0}};
    in.conditions = errors; in.count = 2;
    assert(model.update(in).errorCode == 4003);
    ++in.now; in.usbPowerRequest = true;
    assert(model.update(in).card == Card::UsbPowerCard);
    ++in.now; assert(model.update(in).card == Card::UsbPowerCard); // repeated press
    in.usbPowerRequest = false;
    in.now += DisplayModel::kDurationMs;
    assert(model.update(in).errorCode == 4003);
    in.now += DisplayModel::kDurationMs;
    assert(model.update(in).errorCode == 4002);
    in.now += DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;

    // Debug accepts explicit feedback, consumes hidden faults, and expires it.
    model = DisplayModel{}; in = {}; in.suspended = true; in.usbPowerRequest = true;
    assert(model.update(in).card == Card::UsbPowerCard);
    in.usbPowerRequest = false; in.conditions = errors; in.count = 2;
    ++in.now; assert(model.update(in).card == Card::UsbPowerCard);
    in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered);
    in.suspended = false; assert(!model.update(in).powered); ++cases;

    in.usbPowerRequest = true; model.update(in); in.usbPowerRequest = false;
    model.dismiss(); assert(!model.update(in).powered); // no stale mode-switch card
    in.usbPowerRequest = true; model.update(in); in.usbPowerRequest = false;
    in.shutdown = true; assert(!model.update(in).powered); ++cases;
}
int main() {
    {
        DisplayModel model; DisplayModel::Input in;
        in.switchingOff = in.suspended = in.usbPowerRequest = true;
        assert(model.update(in).card == Card::SwitchingOffCard);
        assert(model.update(in).powered);
        in.shutdown = true; assert(!model.update(in).powered);
        ++cases;
    }
    usbPowerRegressions();
    DisplayModel model; DisplayModel::Input in;
    // The runtime's first update implies boot, without a trusted GPS fix.
    in.now = 100;
    assert(model.update(in).card == Card::StatusCard);
    assert(model.update(in).heard == -1);
    const uint32_t bootEnd = in.now + DisplayModel::kDurationMs;
    assert(model.update(in).until == bootEnd); ++cases;
    Condition live[] = {{3002, 1, 0}, {3006, 2, 0}};
    in.now += 100; in.heard = 7; in.conditions = live; in.count = 2;
    assert(model.update(in).heard == 7 && model.update(in).codeCount == 2);
    assert(model.update(in).codes[0] == 3002 && model.update(in).codes[1] == 3006);
    assert(model.update(in).until == bootEnd);
    live[0].episode = 0; in.heard = 12; ++in.now;
    assert(model.update(in).heard == 12 && model.update(in).codeCount == 1);
    assert(model.update(in).codes[0] == 3006 && model.update(in).until == bootEnd);
    in.count = 0; in.heard = -1; ++in.now;
    assert(model.update(in).heard == -1 && model.update(in).codeCount == 0);
    assert(model.update(in).until == bootEnd); ++cases;
    in.now = bootEnd - 1; assert(model.update(in).powered);
    ++in.now; assert(!model.update(in).powered);
    in.motion = Motion::Parked; assert(!model.update(in).powered);
    in.now += DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;

    model = DisplayModel{}; in = {}; in.boot = true;
    assert(model.update(in).card == Card::StatusCard);
    in.boot = false; in.now = 100; in.motion = Motion::Moving;
    assert(!model.update(in).powered);
    in.motion = Motion::Unknown; assert(!model.update(in).powered);
    in.motion = Motion::Parked; assert(!model.update(in).powered); ++cases;

    // Becoming Parked during the boot interval does not restart its timer.
    model = DisplayModel{}; in = {};
    model.update(in); in.now = 100; in.motion = Motion::Parked;
    assert(model.update(in).until == DisplayModel::kDurationMs);
    in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;

    model = DisplayModel{}; in = {}; in.boot = true; in.motion = Motion::Parked;
    const auto& boot = model.update(in); assert(boot.powered && boot.until == DisplayModel::kDurationMs);
    in.boot = false; in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;

    Condition critical[] = {{4003, 1, 0}};
    model = DisplayModel{}; in = {}; in.motion = Motion::Moving;
    in.conditions = critical; in.count = 1;
    assert(model.update(in).card == Card::ErrorCard);
    assert(model.update(in).errorCode == 4003);
    in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered);
    in.now = 900000; assert(!model.update(in).powered); ++cases;
    critical[0].episode = 2; assert(model.update(in).powered); ++cases;

    Condition warning[] = {{3002, 3, 0}};
    model = DisplayModel{}; in = {}; in.motion = Motion::Moving; in.conditions = warning; in.count = 1;
    assert(!model.update(in).powered);
    in.motion = Motion::Parked;
    assert(model.update(in).card == Card::StatusCard);
    assert(model.update(in).codes[0] == 3002); ++cases;
    in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered);
    in.motion = Motion::Unknown; assert(!model.update(in).powered);
    in.motion = Motion::Parked; assert(model.update(in).card == Card::StatusCard);
    in.now += DisplayModel::kDurationMs; assert(!model.update(in).powered);
    // Repeated parked samples do not repeat an unresolved warning.
    ++in.now; assert(!model.update(in).powered); ++cases;

    // Boot does not consume the unresolved-fault reminder at the next Parked.
    model = DisplayModel{}; in = {}; in.conditions = warning; in.count = 1;
    assert(model.update(in).card == Card::StatusCard);
    in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered);
    in.motion = Motion::Parked; assert(model.update(in).codes[0] == 3002); ++cases;

    Condition errors[] = {{4003, 4, 0}, {4002, 5, 0}, {5004, 6, 1}};
    model = DisplayModel{}; in = {}; in.motion = Motion::Moving; in.conditions = errors; in.count = 3;
    for (unsigned i = 0; i < 3; ++i) {
        in.now = i * DisplayModel::kDurationMs;
        assert(model.update(in).errorCode == errors[i].code);
    }
    in.now = 3 * DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;
    // An explicit status request owns its full interval even with errors queued.
    model = DisplayModel{}; in.now = 0; model.update(in);
    in.now = 100; in.userRequest = true;
    assert(model.update(in).card == Card::StatusCard);
    in.userRequest = false; in.now = 100 + DisplayModel::kDurationMs - 1;
    assert(model.update(in).card == Card::StatusCard);
    ++in.now; assert(model.update(in).errorCode == 4002);
    in.now += DisplayModel::kDurationMs; model.update(in);
    in.now += DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;
    in.count = 0; model.update(in); // clear does not discard identity history
    in.count = 3; assert(!model.update(in).powered); ++cases;

    model = DisplayModel{}; in = {}; in.motion = Motion::Parked;
    model.update(in); in.now = DisplayModel::kDurationMs; model.update(in);
    in.tripFinalized = true; assert(model.update(in).card == Card::StatusCard); ++cases;
    const uint32_t tripEnd = in.now + DisplayModel::kDurationMs;
    in.tripFinalized = false; in.motion = Motion::Unknown; ++in.now; in.heard = 4;
    assert(model.update(in).powered && model.update(in).heard == 4);
    assert(model.update(in).until == tripEnd); ++cases;
    in.tripFinalized = false; in.motion = Motion::Moving;
    assert(!model.update(in).powered); ++cases;
    in.userRequest = true; assert(model.update(in).card == Card::StatusCard);
    const uint32_t userEnd = in.now + DisplayModel::kDurationMs;
    in.userRequest = false;
    in.heard = 9; in.conditions = warning; in.count = 1;
    assert(model.update(in).heard == 9 && model.update(in).codes[0] == 3002);
    assert(model.update(in).until == userEnd);
    in.userRequest = false; in.now += DisplayModel::kDurationMs - 1; assert(model.update(in).powered);
    ++in.now; assert(!model.update(in).powered); ++cases;
    in.userRequest = true; model.update(in); in.shutdown = true;
    assert(!model.update(in).powered && model.update(in).card == Card::Blank); ++cases;
    in.shutdown = in.userRequest = false;
    assert(!model.update(in).powered); ++cases;

    // Only boot bypasses Parked: finalization waits through Unknown/Moving.
    model = DisplayModel{}; in = {}; model.update(in);
    in.now = DisplayModel::kDurationMs; model.update(in);
    in.tripFinalized = true; assert(!model.update(in).powered);
    in.tripFinalized = false; in.motion = Motion::Moving; assert(!model.update(in).powered);
    in.motion = Motion::Unknown; assert(!model.update(in).powered);
    in.motion = Motion::Parked; assert(model.update(in).card == Card::StatusCard); ++cases;

    // Debug consumes boot, trip and error triggers; only a user overlay shows.
    model = DisplayModel{}; in = {}; in.suspended = in.boot = in.tripFinalized = true;
    in.conditions = critical; in.count = 1;
    assert(!model.update(in).powered);
    in.boot = in.tripFinalized = in.suspended = false;
    assert(!model.update(in).powered);
    in.motion = Motion::Parked; assert(model.update(in).card == Card::StatusCard);
    in.suspended = true; assert(!model.update(in).powered);
    in.userRequest = true; assert(model.update(in).card == Card::StatusCard);
    in.userRequest = false; in.motion = Motion::Moving; in.now = 100; in.heard = 5;
    assert(model.update(in).heard == 5 && model.update(in).until == DisplayModel::kDurationMs);
    in.now = DisplayModel::kDurationMs; assert(!model.update(in).powered);
    in.suspended = false; assert(!model.update(in).powered); ++cases;

    // Dismiss also consumes an unshown boot and preserves episode history.
    model = DisplayModel{}; in = {}; model.dismiss();
    assert(!model.update(in).powered);
    in.conditions = critical; in.count = 1; assert(model.update(in).card == Card::ErrorCard);
    model.dismiss(); assert(!model.update(in).powered);
    in.tripFinalized = true; in.motion = Motion::Unknown; model.update(in);
    in.tripFinalized = false; model.dismiss();
    in.motion = Motion::Parked; assert(model.update(in).card == Card::StatusCard);
    model.dismiss(); assert(!model.update(in).powered); ++cases;

    model = DisplayModel{}; in = {}; in.now = UINT32_MAX - DisplayModel::kDurationMs / 2;
    in.motion = Motion::Parked;
    const uint32_t wrapEnd = in.now + DisplayModel::kDurationMs;
    assert(model.update(in).until == wrapEnd);
    in.now = wrapEnd - 1; assert(model.update(in).powered);
    in.now = wrapEnd; assert(!model.update(in).powered); ++cases;
    assert(motion(true, false, true, false, 20, .894f) == Motion::Parked);
    assert(motion(false, true, false, false, 0, .894f) == Motion::Unknown);
    assert(motion(false, true, false, true, .894f, .894f) == Motion::Moving);
    assert(motion(false, true, false, true, 0, .894f) == Motion::Parked);
    assert(motion(false, false, true, false, 0, .894f) == Motion::Moving); ++cases;

    // Structured content contains codes only, with no catalog OLED descriptions.
    for (const auto& entry : diagnostics::kCatalog) {
        auto card = errorCard(uint16_t(entry.code));
        assert(card.errorCode == uint16_t(entry.code) && !card.codeCount);
    }
    auto card = errorCard(6999);
    assert(card.errorCode == 6999 && !card.codeCount); ++cases;
    card = statusCard(12, nullptr, 0);
    assert(card.heard == 12 && !card.codeCount && !card.errorCode && !card.deviceId[0]); ++cases;
    card = statusCard(12, nullptr, 0, "car-01");
    assert(!std::strcmp(card.deviceId, "car-01"));
    const char* overlong = "a123456789012345678901234567890123456789";
    card = statusCard(12, nullptr, 0, overlong);
    assert(std::strlen(card.deviceId) == kMaxDeviceId);
    assert(!std::strncmp(card.deviceId, overlong, kMaxDeviceId));
    model = DisplayModel{}; in = {}; in.deviceId = "bench-01";
    assert(!std::strcmp(model.update(in).deviceId, "bench-01"));
    in.now += 100; in.heard = 5;
    assert(!std::strcmp(model.update(in).deviceId, "bench-01") && model.update(in).heard == 5);
    in.usbPowerRequest = true;
    assert(model.update(in).card == Card::UsbPowerCard && !model.update(in).deviceId[0]);
    in.usbPowerRequest = false; in.userRequest = true;
    assert(model.update(in).card == Card::StatusCard && !std::strcmp(model.update(in).deviceId, "bench-01"));
    ++cases;
    Condition many[64];
    for (unsigned i = 0; i < 64; ++i) many[i] = {uint16_t(6100+i), i+1, 0};
    card = statusCard(-1, many, 64);
    assert(card.heard == -1 && card.codeCount == 64 && card.codePage == 0);
    for (unsigned i = 0; i < 64; ++i) assert(card.codes[i] == 6100+i);
    assert(codePages(0) == 1 && codePages(1) == 1 && codePages(2) == 1);
    assert(codePages(3) == 2 && codePages(5) == 3 && codePages(64) == 32);
    for (unsigned p = 0; p < 64; ++p) {
        assert(statusCard(-1, many, 64, "car-01", uint8_t(p)).codePage == p % 32);
    }
    ++cases;
    Condition sorted[] = {{3002, 1, 0}, {4003, 2, 0}, {4003, 3, 1}, {1000, 4, 0}};
    card = statusCard(7, sorted, 4);
    assert(card.heard == 7 && card.codeCount == 2 && card.codePage == 0);
    assert(card.codes[0] == 4003 && card.codes[1] == 3002); ++cases;

    // Paging: <=2 codes stay on page 0; >2 codes advance every 3 s and wrap
    // without extending the card's timer.
    {
        Condition two[] = {{3002, 1, 0}, {3006, 2, 0}};
        model = DisplayModel{}; in = {}; in.now = 500; in.conditions = two; in.count = 2;
        const uint32_t twoEnd = in.now + DisplayModel::kDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == twoEnd);
        in.now += kPageDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == twoEnd);
        in.now = twoEnd; assert(!model.update(in).powered);
        ++cases;

        // 3 codes -> 2 pages ([0,1], [2]); page 0 at 0 s, page 1 at 3 s, wrap at 6 s.
        Condition three[] = {{3006, 1, 0}, {4001, 2, 0}, {3002, 3, 0}};
        model = DisplayModel{}; in = {}; in.now = 1000; in.conditions = three; in.count = 3;
        const uint32_t threeEnd = in.now + DisplayModel::kDurationMs;
        const auto& p0 = model.update(in);
        assert(p0.card == Card::StatusCard && p0.codeCount == 3 && p0.codePage == 0 && p0.until == threeEnd);
        assert(p0.codes[0] == 3002 && p0.codes[1] == 3006 && p0.codes[2] == 4001);
        in.now = 1000 + kPageDurationMs - 1;
        assert(model.update(in).codePage == 0 && model.update(in).until == threeEnd);
        in.now = 1000 + kPageDurationMs;
        assert(model.update(in).codePage == 1 && model.update(in).until == threeEnd);
        in.now = 1000 + 2 * kPageDurationMs - 1;
        assert(model.update(in).codePage == 1 && model.update(in).until == threeEnd);
        in.now = 1000 + 2 * kPageDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == threeEnd);
        in.now = threeEnd - 1;
        assert(model.update(in).powered && model.update(in).until == threeEnd);
        in.now = threeEnd; assert(!model.update(in).powered);
        ++cases;

        // Mixed severities (Critical, Error, Warning) on a user status card page
        // in severity order; a new POWER tap resets to page 0.
        Condition mixed[] = {{3002, 1, 0}, {4002, 2, 0}, {4003, 3, 0}};
        model = DisplayModel{}; in = {}; in.now = 1500; in.userRequest = true;
        in.conditions = mixed; in.count = 3;
        const uint32_t mixedEnd = in.now + DisplayModel::kDurationMs;
        const auto& m0 = model.update(in);
        assert(m0.card == Card::StatusCard && m0.codeCount == 3 && m0.codePage == 0 && m0.until == mixedEnd);
        assert(m0.codes[0] == 4003 && m0.codes[1] == 4002 && m0.codes[2] == 3002);
        in.userRequest = false; in.now = 1500 + kPageDurationMs;
        assert(model.update(in).codePage == 1 && model.update(in).until == mixedEnd);
        in.userRequest = true; in.now += 500;
        const uint32_t resetEnd = in.now + DisplayModel::kDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == resetEnd);
        ++cases;

        // 5 codes -> 3 pages ([0,1], [2,3], [4]); last page holds 1 code, wraps at 9 s.
        Condition five[5];
        for (unsigned i = 0; i < 5; ++i) five[i] = {uint16_t(6100 + i), i + 1, 0};
        model = DisplayModel{}; in = {}; in.now = 2000; in.conditions = five; in.count = 5;
        const uint32_t fiveEnd = in.now + DisplayModel::kDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == fiveEnd);
        in.now = 2000 + kPageDurationMs;
        assert(model.update(in).codePage == 1 && model.update(in).until == fiveEnd);
        in.now = 2000 + 2 * kPageDurationMs;
        assert(model.update(in).codePage == 2 && model.update(in).until == fiveEnd);
        in.now = 2000 + 3 * kPageDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == fiveEnd);
        in.now = fiveEnd; assert(!model.update(in).powered);
        ++cases;

        // Dropping active codes from 5 to 2 while on page 1 returns to page 0 without extending until.
        model = DisplayModel{}; in = {}; in.now = 3000; in.conditions = five; in.count = 5;
        const uint32_t dropEnd = in.now + DisplayModel::kDurationMs;
        model.update(in);
        in.now = 3000 + kPageDurationMs;
        assert(model.update(in).codePage == 1 && model.update(in).until == dropEnd);
        in.count = 2; in.now += 100;
        assert(model.update(in).codeCount == 2 && model.update(in).codePage == 0 && model.update(in).until == dropEnd);
        in.now = dropEnd; assert(!model.update(in).powered);
        ++cases;

        // 64 codes -> 32 pages; advance every 3 s within kDurationMs without extending until.
        model = DisplayModel{}; in = {}; in.now = 4000; in.conditions = many; in.count = 64;
        const uint32_t manyEnd = in.now + DisplayModel::kDurationMs;
        for (uint32_t elapsed = 0; elapsed < DisplayModel::kDurationMs; elapsed += kPageDurationMs) {
            in.now = 4000 + elapsed;
            const auto& o = model.update(in);
            assert(o.powered && o.card == Card::StatusCard && o.codeCount == 64);
            assert(o.codePage == (elapsed / kPageDurationMs) % 32 && o.until == manyEnd);
        }
        in.now = manyEnd; assert(!model.update(in).powered);
        ++cases;

        // Paging across uint32_t millis rollover keeps exact 3 s cadence and deadline.
        model = DisplayModel{}; in = {}; in.now = UINT32_MAX - 1000; in.conditions = three; in.count = 3;
        const uint32_t rollStart = in.now, rollEnd = rollStart + DisplayModel::kDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == rollEnd);
        in.now = rollStart + kPageDurationMs;
        assert(model.update(in).codePage == 1 && model.update(in).until == rollEnd);
        in.now = rollStart + 2 * kPageDurationMs;
        assert(model.update(in).codePage == 0 && model.update(in).until == rollEnd);
        in.now = rollEnd; assert(!model.update(in).powered);
        ++cases;
    }

    // Queue exhaustion drops excess episodes once; unchanged snapshots cannot
    // create a never-ending carousel. Both sources' same-code episodes count.
    model = DisplayModel{}; in = {}; in.motion = Motion::Moving; in.conditions = critical; in.count = 1;
    for (unsigned i = 1; i <= 100; ++i) { critical[0].episode = i; model.update(in); }
    for (unsigned i = 1; i <= 65; ++i) { in.now = i * DisplayModel::kDurationMs; model.update(in); }
    assert(!model.update(in).powered); ++cases;
    Condition duplicate[] = {{5004, 101, 1}, {5004, 102, 2}};
    model = DisplayModel{}; in = {}; in.motion = Motion::Moving; in.conditions = duplicate; in.count = 2;
    assert(model.update(in).powered); in.now = DisplayModel::kDurationMs; assert(model.update(in).powered);
    in.now += DisplayModel::kDurationMs; assert(!model.update(in).powered); ++cases;
    std::printf("test_display_model: %u scenarios passed\n", cases);
}
