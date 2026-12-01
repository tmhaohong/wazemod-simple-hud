#pragma once

#include <cstdint>

namespace waze_hud::vgate {

void init();
void onSync(uint8_t ownAddressType);
void onReset();

}  // namespace waze_hud::vgate
