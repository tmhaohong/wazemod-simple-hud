#include "bluetooth/vgate_client.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "sdkconfig.h"
#include "state/hud_state_store.h"
#include "vehicle/obd_response.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

namespace waze_hud::vgate {
namespace {
constexpr char kTag[] = "VGATE";
constexpr char kName[] = "IOS-Vlink";
constexpr uint16_t kNotifyUuid = 0x2af0;
constexpr uint16_t kWriteUuid = 0x2af1;
const ble_uuid16_t kService = BLE_UUID16_INIT(0x18f0);

// Drive Assist's EX2 BMS profile specifies DF01 (A km/h) and 4B36
// ((256*A+B)/10 percent). The 11-bit physical response ID is request ID + 8.
constexpr VehicleQuery kQueries[] = {
    {VehicleSignal::Speed,   0x7e2, 0x7ea, 0xdf01, 0, 1, 250},
    {VehicleSignal::Battery, 0x7e2, 0x7ea, 0x4b36, 0, 2, 2000},
};
constexpr const char *kInit[] = {
    "ATD\r", "ATE0\r", "ATL0\r", "ATS0\r", "ATH1\r", "ATD0\r",
    "ATCAF1\r", "ATCFC1\r", "ATSP6\r", "ATST32\r",
};
constexpr int64_t kRetryMs = 2500;
constexpr int64_t kReplyTimeoutMs = 1500;
constexpr int64_t kCommandSpacingMs = 60;

enum class Phase { Idle, Scanning, Connecting, Discovering, Initializing, Polling, Closing };
enum class Command { None, Init, Header, Read };

// GAP, GATT and the callout run on the same NimBLE host event queue.
Phase phase = Phase::Idle;
ble_npl_callout timer{};
bool enabled = false;
uint8_t addressType = 0;
uint16_t connection = BLE_HS_CONN_HANDLE_NONE;
uint16_t serviceStart = 0, serviceEnd = 0;
uint16_t notifyHandle = 0, notifyEnd = 0, writeHandle = 0, cccdHandle = 0;
bool writeWithoutResponse = false;
Command pending = Command::None;
size_t initIndex = 0;
size_t queryIndex = 0;
uint16_t activeRequestId = 0;
int64_t deadline = 0, earliestSend = 0;
char reply[512];
size_t replyLength = 0;
bool overflow = false;
std::array<int64_t, std::size(kQueries)> nextRead{};
std::array<int64_t, std::size(kQueries)> expires{};
VehicleTelemetry telemetry{};

int gapEvent(ble_gap_event *event, void *);

int64_t nowMs() { return esp_timer_get_time() / 1000; }

void schedule(uint32_t delayMs) {
    ble_npl_callout_reset(&timer, ble_npl_time_ms_to_ticks32(delayMs));
}

void clearSession() {
    phase = Phase::Idle;
    connection = BLE_HS_CONN_HANDLE_NONE;
    serviceStart = serviceEnd = notifyHandle = notifyEnd = writeHandle = cccdHandle = 0;
    writeWithoutResponse = false;
    pending = Command::None;
    initIndex = queryIndex = 0;
    activeRequestId = 0;
    deadline = earliestSend = 0;
    replyLength = 0;
    overflow = false;
    nextRead.fill(0);
    expires.fill(0);
    telemetry = {};
    HudStateStore::instance().publishVehicle(telemetry);
}

void closeLink(const char *step, int status) {
    if (phase == Phase::Closing) return;
    ESP_LOGW(kTag, "%s failed (%d)", step, status);
    phase = Phase::Closing;
    pending = Command::None;
    telemetry = {};
    HudStateStore::instance().publishVehicle(telemetry);
    const int result = ble_gap_terminate(connection, BLE_ERR_REM_USER_CONN_TERM);
    if (result == BLE_HS_ENOTCONN || connection == BLE_HS_CONN_HANDLE_NONE) {
        clearSession();
        schedule(kRetryMs);
    } else if (result != 0 && result != BLE_HS_EALREADY) {
        schedule(250);
    }
}

int subscribed(uint16_t handle, const ble_gatt_error *error, ble_gatt_attr *, void *) {
    if (handle != connection || phase != Phase::Discovering) return 0;
    if (error->status != 0) {
        closeLink("Subscribe", error->status);
    } else {
        phase = Phase::Initializing;
        ESP_LOGI(kTag, "Vgate notifications subscribed");
        schedule(kCommandSpacingMs);
    }
    return 0;
}

int descriptorFound(uint16_t handle, const ble_gatt_error *error, uint16_t,
                    const ble_gatt_dsc *descriptor, void *) {
    if (handle != connection || phase != Phase::Discovering) return 0;
    if (error->status == 0) {
        if (descriptor && ble_uuid_u16(&descriptor->uuid.u) == 0x2902)
            cccdHandle = descriptor->handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE || !cccdHandle) {
        closeLink("Discover CCCD", error->status);
        return 0;
    }
    const uint8_t enableNotify[] = {1, 0};
    const int rc = ble_gattc_write_flat(handle, cccdHandle, enableNotify, sizeof(enableNotify), subscribed, nullptr);
    if (rc != 0) closeLink("Write CCCD", rc);
    return 0;
}

int characteristicFound(uint16_t handle, const ble_gatt_error *error,
                        const ble_gatt_chr *characteristic, void *) {
    if (handle != connection || phase != Phase::Discovering) return 0;
    if (error->status == 0 && characteristic) {
        if (notifyHandle && characteristic->def_handle > notifyHandle)
            notifyEnd = std::min<uint16_t>(notifyEnd, characteristic->def_handle - 1);
        const auto uuid = ble_uuid_u16(&characteristic->uuid.u);
        const auto properties = characteristic->properties;
        if (uuid == kNotifyUuid && (properties & BLE_GATT_CHR_PROP_NOTIFY))
            notifyHandle = characteristic->val_handle;
        if (uuid == kWriteUuid && (properties & (BLE_GATT_CHR_PROP_WRITE | BLE_GATT_CHR_PROP_WRITE_NO_RSP))) {
            writeHandle = characteristic->val_handle;
            writeWithoutResponse = properties & BLE_GATT_CHR_PROP_WRITE_NO_RSP;
        }
        return 0;
    }
    if (error->status != BLE_HS_EDONE || !notifyHandle || !writeHandle || notifyEnd <= notifyHandle) {
        closeLink("Discover characteristics", error->status);
        return 0;
    }
    const int rc = ble_gattc_disc_all_dscs(handle, notifyHandle, notifyEnd, descriptorFound, nullptr);
    if (rc != 0) closeLink("Discover CCCD", rc);
    return 0;
}

int serviceFound(uint16_t handle, const ble_gatt_error *error, const ble_gatt_svc *service, void *) {
    if (handle != connection || phase != Phase::Discovering) return 0;
    if (error->status == 0 && service) {
        serviceStart = service->start_handle;
        serviceEnd = service->end_handle;
        return 0;
    }
    if (error->status != BLE_HS_EDONE || !serviceStart) {
        closeLink("Discover service", error->status);
        return 0;
    }
    notifyEnd = serviceEnd;
    const int rc = ble_gattc_disc_all_chrs(handle, serviceStart, serviceEnd, characteristicFound, nullptr);
    if (rc != 0) closeLink("Discover characteristics", rc);
    return 0;
}

int commandWritten(uint16_t handle, const ble_gatt_error *error, ble_gatt_attr *, void *) {
    if (handle == connection && error->status != 0) closeLink("ELM327 write", error->status);
    return 0;
}

void sendCommand(Command command, const char *text) {
    replyLength = 0;
    overflow = false;
    pending = command;
    const auto now = nowMs();
    const auto length = std::strlen(text);
    const int rc = writeWithoutResponse
        ? ble_gattc_write_no_rsp_flat(connection, writeHandle, text, length)
        : ble_gattc_write_flat(connection, writeHandle, text, length, commandWritten, nullptr);
    if (rc != 0) {
        closeLink("ELM327 write", rc);
        return;
    }
    earliestSend = now + kCommandSpacingMs;
    deadline = now + kReplyTimeoutMs;
}

void setSignal(VehicleSignal signal, int value) {
    switch (signal) {
        case VehicleSignal::Speed: telemetry.speedKmh = value; break;
        case VehicleSignal::Battery: telemetry.batteryPercent = value; break;
    }
}

void finishReply() {
    const auto command = pending;
    pending = Command::None;
    const std::string_view response(reply, replyLength);
    const auto &query = kQueries[queryIndex];
    if (command == Command::Read) {
        const int value = overflow ? -1 : decodeVehicleValue(response, query);
        if (value >= 0) {
            setSignal(query.signal, value);
            expires[queryIndex] = nowMs() + std::max<int>(1500, 3 * query.periodMs);
            HudStateStore::instance().publishVehicle(telemetry);
        }
        return;
    }
    if (overflow || !elmCommandAccepted(response)) {
        closeLink("ELM327 setup command", BLE_HS_EBADDATA);
    } else if (command == Command::Header) {
        activeRequestId = query.requestId;
    } else if (++initIndex == std::size(kInit)) {
        phase = Phase::Polling;
        telemetry.connected = true;
        HudStateStore::instance().publishVehicle(telemetry);
        ESP_LOGI(kTag, "ELM327 ready");
    }
}

void receiveReply(const os_mbuf *packet) {
    const auto length = OS_MBUF_PKTLEN(packet);
    for (uint16_t offset = 0; offset < length && pending != Command::None;) {
        char bytes[32];
        const auto count = std::min<int>(sizeof(bytes), length - offset);
        if (os_mbuf_copydata(packet, offset, count, bytes) != 0) {
            overflow = true;
            return;
        }
        for (int i = 0; i < count; ++i) {
            if (bytes[i] == '>') {
                finishReply();
                return;
            }
            if (replyLength < sizeof(reply)) reply[replyLength++] = bytes[i];
            else overflow = true;
        }
        offset += count;
    }
}

void poll(int64_t now) {
    size_t due = std::size(kQueries);
    for (size_t i = 0; i < std::size(kQueries); ++i) {
        if (expires[i] && now >= expires[i]) {
            expires[i] = 0;
            setSignal(kQueries[i].signal, -1);
            HudStateStore::instance().publishVehicle(telemetry);
        }
        if (now >= nextRead[i] &&
            (due == std::size(kQueries) || nextRead[i] < nextRead[due])) due = i;
    }
    if (pending != Command::None || now < earliestSend || due == std::size(kQueries)) return;
    queryIndex = due;
    const auto &query = kQueries[due];
    char command[12];
    if (query.requestId != activeRequestId) {
        std::snprintf(command, sizeof(command), "ATSH%03X\r", static_cast<unsigned>(query.requestId));
        sendCommand(Command::Header, command);
    } else {
        std::snprintf(command, sizeof(command), "22%04X\r", static_cast<unsigned>(query.did));
        nextRead[due] = now + query.periodMs;
        sendCommand(Command::Read, command);
    }
}

void step(ble_npl_event *) {
    const auto now = nowMs();
    switch (phase) {
        case Phase::Idle: {
            ble_gap_disc_params parameters{};
            parameters.itvl = 160;  // 100 ms scan interval
            parameters.window = 40; // 25 ms receive window
            parameters.filter_duplicates = 1;
            phase = Phase::Scanning;
            const int rc = ble_gap_disc(addressType, 4000, &parameters, gapEvent, nullptr);
            if (rc != 0) {
                phase = Phase::Idle;
                schedule(kRetryMs);
            }
            break;
        }
        case Phase::Discovering:
            closeLink("GATT discovery timeout", BLE_HS_ETIMEOUT);
            break;
        case Phase::Initializing:
        case Phase::Polling:
            if (pending != Command::None && now >= deadline) {
                closeLink("ELM327 prompt timeout", BLE_HS_ETIMEOUT);
                break;
            }
            if (phase == Phase::Polling) poll(now);
            else if (pending == Command::None && now >= earliestSend)
                sendCommand(Command::Init, kInit[initIndex]);
            if (phase == Phase::Initializing || phase == Phase::Polling) schedule(30);
            break;
        case Phase::Closing:
            phase = Phase::Discovering;
            closeLink("Retry disconnect", BLE_HS_EBUSY);
            break;
        default: break;
    }
}

int gapEvent(ble_gap_event *event, void *) {
    switch (event->type) {
        case BLE_GAP_EVENT_DISC: {
            if (phase != Phase::Scanning) break;
            ble_hs_adv_fields fields{};
            if (ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) != 0 ||
                !fields.name || fields.name_len != sizeof(kName) - 1 ||
                std::memcmp(fields.name, kName, sizeof(kName) - 1) != 0) break;
            if (ble_gap_disc_cancel() != 0) break;
            phase = Phase::Connecting;
            const int rc = ble_gap_connect(addressType, &event->disc.addr, 8000, nullptr, gapEvent, nullptr);
            if (rc != 0) {
                phase = Phase::Idle;
                schedule(kRetryMs);
            }
            break;
        }
        case BLE_GAP_EVENT_DISC_COMPLETE:
            if (phase == Phase::Scanning) {
                phase = Phase::Idle;
                schedule(kRetryMs);
            }
            break;
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status != 0) {
                clearSession();
                schedule(kRetryMs);
                break;
            }
            if (phase == Phase::Connecting) {
                connection = event->connect.conn_handle;
                phase = Phase::Discovering;
                const int rc = ble_gattc_disc_svc_by_uuid(connection, &kService.u, serviceFound, nullptr);
                if (rc != 0) closeLink("Discover service", rc);
                else schedule(7000);
            }
            break;
        case BLE_GAP_EVENT_NOTIFY_RX:
            if (event->notify_rx.conn_handle == connection && event->notify_rx.attr_handle == notifyHandle)
                receiveReply(event->notify_rx.om);
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            if (event->disconnect.conn.conn_handle == connection) {
                ESP_LOGI(kTag, "Vgate disconnected, reason=%d", event->disconnect.reason);
                clearSession();
                schedule(kRetryMs);
            }
            break;
        default: break;
    }
    return 0;
}

}  // namespace

void init() {
    if (CONFIG_BT_NIMBLE_MAX_CONNECTIONS < 2) {
        ESP_LOGW(kTag, "Vgate requires two NimBLE connections");
        return;
    }
    enabled = ble_npl_callout_init(&timer, nimble_port_get_dflt_eventq(), step, nullptr) == 0;
    if (!enabled) ESP_LOGW(kTag, "Timer allocation failed");
}

void onSync(uint8_t ownAddressType) {
    if (!enabled) return;
    addressType = ownAddressType;
    schedule(250);
}

void onReset() {
    if (!enabled) return;
    ble_npl_callout_stop(&timer);
    clearSession();
}

}  // namespace waze_hud::vgate
