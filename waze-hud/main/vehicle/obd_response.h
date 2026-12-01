#pragma once

#include <cstdint>
#include <string_view>

namespace waze_hud {

enum class VehicleSignal : uint8_t { Speed, Battery };

struct VehicleQuery {
    VehicleSignal signal;
    uint16_t requestId;
    uint16_t responseId;
    uint16_t did;
    uint8_t byteOffset;
    uint8_t byteCount;
    uint16_t periodMs;
};

bool elmCommandAccepted(std::string_view response);
int decodeVehicleValue(std::string_view response, const VehicleQuery &query);

}  // namespace waze_hud
