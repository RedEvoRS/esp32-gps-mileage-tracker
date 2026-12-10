// Emulator runtime settings header. Copied to emulator/build/sketch/secrets.h
// by emulator/build.sh so the real gitignored firmware/04_trip_logger/secrets.h
// is never compiled into the emulator.
#ifndef SECRETS_H
#define SECRETS_H

#include <cstdint>

namespace emu {
const char* wifiSsid();
const char* wifiPassword();
const char* serverHost();
int serverPort();
const char* authToken();
const char* deviceId();
} // namespace emu

#define WIFI_SSID     (emu::wifiSsid())
#define WIFI_PASSWORD (emu::wifiPassword())
#define SERVER_HOST   (emu::serverHost())
#define SERVER_PORT   (emu::serverPort())
#define AUTH_TOKEN    (emu::authToken())
#define DEVICE_ID     (emu::deviceId())

// Self-enroll a fresh throwaway emulated board once against its local ingest
// (high-water 0). Persisted NVS "diag"/"enroll" prevents re-enrollment on
// subsequent boots of the same board state folder.
#define DIAGNOSTICS_ENROLLMENT_ID     1ULL
#define DIAGNOSTICS_STATUS_HIGH_WATER 0ULL

#define USE_BSSID_FILTER 0
static const uint8_t WIFI_BSSID[6] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };

#endif // SECRETS_H
