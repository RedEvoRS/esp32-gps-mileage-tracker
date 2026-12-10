#include "devices.h"

namespace emu {

std::function<size_t(uint8_t* out, size_t max, WorldClock now)> gpsToFirmware;
std::function<void(const uint8_t* data, size_t size, WorldClock now)> gpsFromFirmware;
std::function<void(const uint8_t* data, size_t size)> oledI2cWrite;

size_t readGpsToFirmware(uint8_t* out, size_t max, WorldClock now) {
    return gpsToFirmware ? gpsToFirmware(out, max, now) : 0;
}

void writeGpsFromFirmware(const uint8_t* data, size_t size, WorldClock now) {
    if (gpsFromFirmware) gpsFromFirmware(data, size, now);
}

void writeOledI2c(const uint8_t* data, size_t size) {
    if (oledI2cWrite) oledI2cWrite(data, size);
}

} // namespace emu
