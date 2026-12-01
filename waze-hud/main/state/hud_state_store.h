#pragma once

#include "state/hud_state.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

namespace waze_hud {

class HudStateStore {
public:
    static HudStateStore &instance();

    bool init();
    void publish(HudState state);
    void publishVehicle(const VehicleTelemetry &vehicle);
    HudState snapshot() const;
    bool receive(HudState &state, TickType_t timeout) const;
    void refresh();

private:
    HudStateStore() = default;
    void notify();

    SemaphoreHandle_t mutex_{nullptr};
    QueueHandle_t updates_{nullptr};
    HudState latest_{};
};

}  // namespace waze_hud
