#include "vehicle/obd_response.h"

#include <algorithm>
#include <array>

namespace waze_hud {
namespace {

std::string_view nextLine(std::string_view &response) {
    const auto end = response.find_first_of("\r\n>");
    auto line = response.substr(0, end);
    response.remove_prefix(end == response.npos ? response.size() : end + 1);
    const auto first = line.find_first_not_of(" \t");
    if (first == line.npos) return {};
    return line.substr(first, line.find_last_not_of(" \t") - first + 1);
}

int hexDigit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// ATH1/ATD0 exposes the 11-bit CAN header followed by the ISO-TP bytes.
std::size_t canFrame(std::string_view line, uint16_t responseId, std::array<uint8_t, 8> &frame) {
    uint32_t header = 0;
    std::size_t digits = 0;
    for (char c : line) {
        if (c == ' ' || c == '\t') continue;
        const int digit = hexDigit(c);
        if (digit < 0 || digits >= 3 + 2 * frame.size()) return 0;
        if (digits < 3) {
            header = (header << 4) | digit;
        } else {
            auto &byte = frame[(digits - 3) / 2];
            byte = digits % 2 ? digit << 4 : byte | digit;
        }
        ++digits;
    }
    if (header != responseId || digits < 5 || digits % 2 == 0) return 0;
    return (digits - 3) / 2;
}

int decodePayload(const uint8_t *bytes, std::size_t length, const VehicleQuery &query) {
    const std::size_t start = 3 + query.byteOffset;
    if (query.byteCount < 1 || query.byteCount > 2 || length < start + query.byteCount ||
        bytes[0] != 0x62 || bytes[1] != query.did >> 8 || bytes[2] != (query.did & 0xff))
        return -1;
    int raw = bytes[start];
    if (query.byteCount == 2) raw = (raw << 8) | bytes[start + 1];
    switch (query.signal) {
        case VehicleSignal::Speed: return raw <= 250 ? raw : -1;
        case VehicleSignal::Battery: return raw <= 1000 ? (raw + 5) / 10 : -1;
    }
    return -1;
}

}  // namespace

bool elmCommandAccepted(std::string_view response) {
    while (!response.empty()) {
        if (nextLine(response) == "OK") return true;
    }
    return false;
}

int decodeVehicleValue(std::string_view response, const VehicleQuery &query) {
    std::array<uint8_t, 128> payload{};
    std::size_t expected = 0;
    std::size_t received = 0;
    unsigned sequence = 1;
    while (!response.empty()) {
        std::array<uint8_t, 8> frame{};
        const auto count = canFrame(nextLine(response), query.responseId, frame);
        if (!count) continue;
        const unsigned kind = frame[0] >> 4;
        const unsigned nibble = frame[0] & 0xf;
        if (kind == 0 && nibble <= count - 1) {
            expected = 0;
            const int value = decodePayload(frame.data() + 1, nibble, query);
            if (value >= 0) return value;
        } else if (kind == 1 && count == frame.size()) {
            expected = (nibble << 8) | frame[1];
            if (expected <= 7 || expected > payload.size()) {
                expected = 0;
                continue;
            }
            received = count - 2;
            std::copy_n(frame.data() + 2, received, payload.data());
            sequence = 1;
        } else if (kind == 2 && expected && nibble == sequence && count > 1) {
            const auto copied = std::min(count - 1, expected - received);
            std::copy_n(frame.data() + 1, copied, payload.data() + received);
            received += copied;
            sequence = (sequence + 1) & 0xf;
            if (received == expected) {
                expected = 0;
                const int value = decodePayload(payload.data(), received, query);
                if (value >= 0) return value;
            }
        } else {
            expected = 0;
        }
    }
    return -1;
}

}  // namespace waze_hud
