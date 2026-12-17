// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal non-root, zero-TCC CLI tester for OPD2515 Virtual Keyboard Feature Report ID 7
// (0x27c6:0x9969 Vendor 0xFF00 -> kDevKeyboard 0x0627:0x0001 6KRO + Watchdog + DirectRect).
// Shares Opd2515KbdProto.h directly with the kernel driver.
//
// Compile on macOS host (arm64):
//   clang++ -arch arm64 -mmacosx-version-min=26.0 -std=c++17 -O2 -Wall -Wextra \
//     -Iboard/opd2515/package tools/tablet/opd-kbd-inject.mm \
//     -framework Foundation -framework IOKit -framework CoreFoundation \
//     -o out/opd-kbd-inject

#import <Foundation/Foundation.h>
#import <IOKit/hid/IOHIDManager.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "Opd2515KbdProto.h"

using namespace opd2515_kbd;

static IOHIDDeviceRef openCtrlDevice(IOHIDManagerRef *outMgr) {
    IOHIDManagerRef mgr = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!mgr) return NULL;
    NSDictionary *match = @{
        @(kIOHIDVendorIDKey):  @(0x27c6),
        @(kIOHIDProductIDKey): @(0x9969),
    };
    IOHIDManagerSetDeviceMatching(mgr, (__bridge CFDictionaryRef)match);
    IOReturn rc = IOHIDManagerOpen(mgr, kIOHIDOptionsTypeNone);
    if (rc != kIOReturnSuccess) {
        fprintf(stderr, "IOHIDManagerOpen failed: 0x%x\n", rc);
        CFRelease(mgr);
        return NULL;
    }
    CFSetRef devs = IOHIDManagerCopyDevices(mgr);
    IOHIDDeviceRef found = NULL;
    if (devs && CFSetGetCount(devs) > 0) {
        IOHIDDeviceRef arr[4] = {};
        CFSetGetValues(devs, (const void **)arr);
        found = arr[0];
        CFRetain(found);
        IOReturn orc = IOHIDDeviceOpen(found, kIOHIDOptionsTypeNone);
        if (orc != kIOReturnSuccess && orc != kIOReturnExclusiveAccess) {
            fprintf(stderr, "IOHIDDeviceOpen failed: 0x%x\n", orc);
            CFRelease(found);
            found = NULL;
        }
    }
    if (devs) CFRelease(devs);
    if (!found) {
        IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
        CFRelease(mgr);
        return NULL;
    }
    *outMgr = mgr;
    return found;
}

static IOReturn sendPacket7(IOHIDDeviceRef dev, const uint8_t pkt[kKbdInjectReportLen]) {
    IOReturn rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature, kKbdInjectReportId, pkt, kKbdInjectReportLen);
    if (rc != kIOReturnSuccess) {
        rc = IOHIDDeviceSetReport(dev, kIOHIDReportTypeFeature, kKbdInjectReportId, pkt + 1, kKbdInjectReportLen - 1);
    }
    return rc;
}

static bool asciiToUsage(char ch, uint8_t &mods, uint8_t &usage) {
    mods = 0; usage = 0;
    if (ch >= 'a' && ch <= 'z') { usage = (uint8_t)(0x04 + (ch - 'a')); return true; }
    if (ch >= 'A' && ch <= 'Z') { mods = kModLShift; usage = (uint8_t)(0x04 + (ch - 'A')); return true; }
    if (ch >= '1' && ch <= '9') { usage = (uint8_t)(0x1e + (ch - '1')); return true; }
    if (ch == '0') { usage = 0x27; return true; }
    switch (ch) {
        case ' ': usage = 0x2c; return true;
        case '\n': case '\r': usage = 0x28; return true;
        case '-': usage = 0x2d; return true;
        case '_': mods = kModLShift; usage = 0x2d; return true;
        case '=': usage = 0x2e; return true;
        case '+': mods = kModLShift; usage = 0x2e; return true;
        case '.': usage = 0x37; return true;
        case '!': mods = kModLShift; usage = 0x1e; return true;
        case '/': usage = 0x38; return true;
        default: return false;
    }
}

int main(int argc, const char **argv) {
    if (argc < 2) {
        fprintf(stderr,
                "Usage:\n"
                "  opd-kbd-inject state <mods_hex> [u0_hex ... u5_hex]\n"
                "  opd-kbd-inject tap <mods_hex> <u0_hex> [hold_ms]\n"
                "  opd-kbd-inject type <ascii_string>\n"
                "  opd-kbd-inject consumer <usage_hex>\n"
                "  opd-kbd-inject rect <x0> <y0> <x1> <y1>\n"
                "  opd-kbd-inject clear\n"
                "  opd-kbd-inject get\n"
                "  opd-kbd-inject badcsum\n");
        return 2;
    }

    IOHIDManagerRef mgr = NULL;
    IOHIDDeviceRef dev = openCtrlDevice(&mgr);
    if (!dev) {
        fprintf(stderr, "ERROR: 0x27c6:0x9969 control HID device not found\n");
        return 1;
    }

    const char *cmd = argv[1];
    uint8_t pkt[kKbdInjectReportLen] = {};
    int exitCode = 0;

    if (strcmp(cmd, "state") == 0 && argc >= 3) {
        uint8_t mods = (uint8_t)strtoul(argv[2], NULL, 16);
        uint8_t keys[kKbdMaxKeys] = {};
        uint32_t n = 0;
        for (int i = 3; i < argc && n < kKbdMaxKeys; ++i) {
            keys[n++] = (uint8_t)strtoul(argv[i], NULL, 16);
        }
        encodeKbdSetKeyState(mods, keys, n, pkt);
        IOReturn rc = sendPacket7(dev, pkt);
        printf("state rc=0x%x mods=0x%02x keys=%02x,%02x,%02x,%02x,%02x,%02x\n",
               rc, mods, keys[0], keys[1], keys[2], keys[3], keys[4], keys[5]);
        exitCode = (rc == kIOReturnSuccess) ? 0 : 1;
    } else if (strcmp(cmd, "tap") == 0 && argc >= 4) {
        uint8_t mods = (uint8_t)strtoul(argv[2], NULL, 16);
        uint8_t u = (uint8_t)strtoul(argv[3], NULL, 16);
        int holdMs = (argc >= 5) ? atoi(argv[4]) : 25;
        uint8_t keys[kKbdMaxKeys] = { u, 0, 0, 0, 0, 0 };
        encodeKbdSetKeyState(mods, keys, 1, pkt);
        IOReturn rc1 = sendPacket7(dev, pkt);
        usleep((useconds_t)holdMs * 1000u);
        encodeKbdClearAll(pkt);
        IOReturn rc2 = sendPacket7(dev, pkt);
        printf("tap rc1=0x%x rc2=0x%x mods=0x%02x usage=0x%02x holdMs=%d\n", rc1, rc2, mods, u, holdMs);
        exitCode = (rc1 == kIOReturnSuccess && rc2 == kIOReturnSuccess) ? 0 : 1;
    } else if (strcmp(cmd, "type") == 0 && argc >= 3) {
        const char *s = argv[2];
        int sent = 0;
        for (; *s; ++s) {
            uint8_t m = 0, u = 0;
            if (!asciiToUsage(*s, m, u)) continue;
            uint8_t keys[kKbdMaxKeys] = { u, 0, 0, 0, 0, 0 };
            encodeKbdSetKeyState(m, keys, 1, pkt);
            if (sendPacket7(dev, pkt) != kIOReturnSuccess) { exitCode = 1; break; }
            usleep(18000);
            encodeKbdClearAll(pkt);
            if (sendPacket7(dev, pkt) != kIOReturnSuccess) { exitCode = 1; break; }
            usleep(18000);
            ++sent;
        }
        printf("type sent=%d rc=%d\n", sent, exitCode);
    } else if (strcmp(cmd, "consumer") == 0 && argc >= 3) {
        uint16_t u = (uint16_t)strtoul(argv[2], NULL, 16);
        encodeKbdConsumerTap(u, pkt);
        IOReturn rc = sendPacket7(dev, pkt);
        printf("consumer rc=0x%x usage=0x%04x\n", rc, u);
        exitCode = (rc == kIOReturnSuccess) ? 0 : 1;
    } else if (strcmp(cmd, "rect") == 0 && argc >= 6) {
        KbdDirectRect r = {
            (uint16_t)atoi(argv[2]), (uint16_t)atoi(argv[3]),
            (uint16_t)atoi(argv[4]), (uint16_t)atoi(argv[5])
        };
        encodeKbdSetDirectRect(r, 0, pkt);
        IOReturn rc = sendPacket7(dev, pkt);
        printf("rect rc=0x%x [%u,%u,%u,%u]\n", rc, r.x0, r.y0, r.x1, r.y1);
        exitCode = (rc == kIOReturnSuccess) ? 0 : 1;
    } else if (strcmp(cmd, "clear") == 0) {
        encodeKbdClearAll(pkt);
        IOReturn rc = sendPacket7(dev, pkt);
        printf("clear rc=0x%x\n", rc);
        exitCode = (rc == kIOReturnSuccess) ? 0 : 1;
    } else if (strcmp(cmd, "get") == 0) {
        uint8_t buf[kKbdInjectReportLen] = {};
        CFIndex len = sizeof(buf);
        IOReturn rc = IOHIDDeviceGetReport(dev, kIOHIDReportTypeFeature, kKbdInjectReportId, buf, &len);
        if (rc == kIOReturnSuccess) {
            uint8_t full[kKbdInjectReportLen] = {};
            if (len >= (CFIndex)sizeof(full)) memcpy(full, buf, sizeof(full));
            else if (len == (CFIndex)(sizeof(full) - 1)) { full[0] = kKbdInjectReportId; memcpy(full + 1, buf, sizeof(full) - 1); }
            KbdInjectDecoded dec = {};
            bool ok = decodeKbdInjectReport(full, dec);
            printf("get rc=0x%x len=%ld decode=%d mods=0x%02x keys=%02x,%02x,%02x,%02x,%02x,%02x\n",
                   rc, (long)len, ok ? 1 : 0, dec.mods,
                   dec.keys[0], dec.keys[1], dec.keys[2], dec.keys[3], dec.keys[4], dec.keys[5]);
        } else {
            printf("get rc=0x%x\n", rc);
            exitCode = 1;
        }
    } else if (strcmp(cmd, "badcsum") == 0) {
        encodeKbdClearAll(pkt);
        pkt[11] ^= 0xffu;
        IOReturn rc = sendPacket7(dev, pkt);
        printf("badcsum rc=0x%x (expect non-zero)\n", rc);
        exitCode = (rc != kIOReturnSuccess) ? 0 : 1;
    } else {
        fprintf(stderr, "Unknown command: %s\n", cmd);
        exitCode = 2;
    }

    IOHIDDeviceClose(dev, kIOHIDOptionsTypeNone);
    CFRelease(dev);
    IOHIDManagerClose(mgr, kIOHIDOptionsTypeNone);
    CFRelease(mgr);
    return exitCode;
}
