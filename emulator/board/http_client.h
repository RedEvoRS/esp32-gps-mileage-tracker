#pragma once
#include "arduino_stub.h"
#include <cstdint>
#include <string>

namespace emu {

class SocketHttpTransport : public HttpTransport {
public:
    SocketHttpTransport(std::string allowedRemoteHost = "", uint32_t uploadBytesPerSec = 50000);
    ~SocketHttpTransport() override;

    int sendRequest(HTTPClient& http, const char* method, Stream* body, size_t size) override;
    int getSize(HTTPClient& http) override;
    void end(HTTPClient& http) override;

private:
    bool isHostAllowed(const std::string& host) const;

    std::string allowedRemoteHost_;
    uint32_t uploadBytesPerSec_;
    bool wsaInitialized_ = false;
};

} // namespace emu
