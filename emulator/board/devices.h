#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>

namespace emu {

struct WorldClock {
    uint64_t monoMs;
    int64_t utcMs;
};

// Device hooks wired to external GPS receiver and SH1106 OLED models.
// Defaults when unset: no GPS bytes delivered, firmware GPS TX ignored,
// OLED I2C writes dropped.
extern std::function<size_t(uint8_t* out, size_t max, WorldClock now)> gpsToFirmware;
extern std::function<void(const uint8_t* data, size_t size, WorldClock now)> gpsFromFirmware;
extern std::function<void(const uint8_t* data, size_t size)> oledI2cWrite;

size_t readGpsToFirmware(uint8_t* out, size_t max, WorldClock now);
void writeGpsFromFirmware(const uint8_t* data, size_t size, WorldClock now);
void writeOledI2c(const uint8_t* data, size_t size);

} // namespace emu
