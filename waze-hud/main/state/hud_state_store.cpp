#include "state/hud_state_store.h"

#include "esp_log.h"

namespace waze_hud {
namespace {
constexpr char kTag[] = "STATE";
}

HudStateStore &HudStateStore::instance() {
    static HudStateStore store;
    return store;
}

bool HudStateStore::init() {
    if (updates_ != nullptr) return true;
    mutex_ = xSemaphoreCreateMutex();
    if (mutex_ == nullptr) {
        ESP_LOGE(kTag, "Unable to allocate HUD state mutex");
        return false;
    }
    updates_ = xQueueCreate(1, sizeof(HudState));
    if (updates_ == nullptr) {
        ESP_LOGE(kTag, "Unable to allocate state snapshot queue");
        vSemaphoreDelete(mutex_);
        mutex_ = nullptr;
        return false;
    }
    return true;
}

void HudStateStore::publish(HudState state) {
    if (!mutex_) return;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    state.vehicle = latest_.vehicle;
    state.localGeneration = latest_.localGeneration;
    latest_ = state;
    notify();
    xSemaphoreGive(mutex_);
}

void HudStateStore::publishVehicle(const VehicleTelemetry &vehicle) {
    if (!mutex_) return;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    if (!(latest_.vehicle == vehicle)) {
        latest_.vehicle = vehicle;
        notify();
    }
    xSemaphoreGive(mutex_);
}

HudState HudStateStore::snapshot() const {
    if (!mutex_) return {};
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const HudState copy = latest_;
    xSemaphoreGive(mutex_);
    return copy;
}

bool HudStateStore::receive(HudState &state, TickType_t timeout) const {
    return updates_ != nullptr && xQueueReceive(updates_, &state, timeout) == pdTRUE;
}

void HudStateStore::refresh() {
    if (!mutex_) return;
    xSemaphoreTake(mutex_, portMAX_DELAY);
    notify();
    xSemaphoreGive(mutex_);
}

void HudStateStore::notify() {
    ++latest_.localGeneration;
    xQueueOverwrite(updates_, &latest_);
}

}  // namespace waze_hud
