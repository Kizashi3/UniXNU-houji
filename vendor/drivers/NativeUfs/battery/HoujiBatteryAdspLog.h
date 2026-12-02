/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HOUJI_BATTERY_ADSP_LOG_H
#define HOUJI_BATTERY_ADSP_LOG_H

#include "HoujiBattmgr.h"

class HoujiBatteryAdspLog {
public:
    static constexpr unsigned kTextBytes = 200;

    static bool matches(const uint8_t *packet, uint32_t length) {
        // MiCode BC_XM_STATUS_GET dispatches the 220-byte chg_debug_msg
        // by owner and opcode. Subtype 1 is CHG_ADSP_LOG; type is unused.
        return packet && length == 220 && readLe32(packet) == HOUJI_BM_OWNER &&
               readLe32(packet + 8) == 0x50 && packet[16] == 1;
    }

    // The caller holds the inbox lock and has already matched the packet.
    void offer(const uint8_t *packet) {
        if (pending) return;
        // The struct ends with three padding bytes after the text field.
        const uint8_t *payload = packet + 17;
        unsigned length = 0;
        while (length < kTextBytes && payload[length]) {
            const uint8_t byte = payload[length];
            text[length++] = byte >= 0x20 && byte <= 0x7e ? static_cast<char>(byte) : ' ';
        }
        while (length && text[length - 1] == ' ') --length;
        text[length] = '\0';
        pending = length != 0;
    }

    void clear() { pending = false; }

    bool take(uint64_t now, char (&out)[kTextBytes + 1]) {
        if (!pending || now < nextMs) return false;
        unsigned i = 0;
        while ((out[i] = text[i]) != '\0') ++i;
        pending = false;
        nextMs = now + 1000;
        return true;
    }

private:
    static uint32_t readLe32(const uint8_t *p) {
        return uint32_t{p[0]} | (uint32_t{p[1]} << 8) |
               (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24);
    }

    char text[kTextBytes + 1];
    uint64_t nextMs = 0;
    bool pending = false;
};

#endif
