/*
 * opd-colorspace — Enforce named Display P3 ColorSpace on OPD2515 synthetic EDID panel.
 *
 * Background (E3 RCA verified, out/daily-workload/rca-120hz-graphics-thermal.md RC-1):
 *   The synthetic EDID (BOE/0x2515, DCI-P3 D65 primaries + gamma 2.2) generates an unnamed
 *   ICC profile (CGColorSpaceGetName == NULL), forcing WindowServer's CoreAnimation render-server
 *   to re-parse ICC curves via ColorSync/pow() on every Electron/Chromium IOSurface commit
 *   (54/76 render-server samples). Assigning macOS's built-in Display P3.icc keeps identical
 *   DCI-P3 D65 gamut while exposing kCGColorSpaceDisplayP3, eliminating 100% of pow()/ColorSync
 *   samples (22->0, 5->0).
 *
 * Usage:
 *   opd-colorspace status   # print current CGMainDisplayID & CGColorSpaceGetName
 *   opd-colorspace p3       # assign /System/Library/ColorSync/Profiles/Display P3.icc
 *   opd-colorspace ensure   # assign Display P3.icc only if current colorspace is unnamed (NULL)
 *   opd-colorspace reset    # restore default synthetic EDID ICC profile (for E3 A/B)
 */
#include <ApplicationServices/ApplicationServices.h>
#include <ColorSync/ColorSync.h>
#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static const char *kDisplayP3Path = "/System/Library/ColorSync/Profiles/Display P3.icc";

static bool read_cs_name(CGDirectDisplayID did, char *buf, size_t len) {
    snprintf(buf, len, "(null)");
    CGColorSpaceRef cs = CGDisplayCopyColorSpace(did);
    if (!cs) return false;
    CFStringRef name = CGColorSpaceGetName(cs);
    bool named = false;
    if (name && CFStringGetCString(name, buf, (CFIndex)len, kCFStringEncodingUTF8)) {
        named = true;
    }
    CFRelease(cs);
    return named;
}

static int apply_profile(CGDirectDisplayID did, const char *path_or_null) {
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(did);
    if (!uuid) {
        fprintf(stderr, "opd-colorspace: CGDisplayCreateUUIDFromDisplayID(%u) failed\n", did);
        return 1;
    }
    CFMutableDictionaryRef dict = CFDictionaryCreateMutable(
        NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!dict) {
        CFRelease(uuid);
        return 1;
    }
    if (path_or_null == NULL) {
        CFDictionarySetValue(dict, kColorSyncDeviceDefaultProfileID, kCFNull);
    } else {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(
            NULL, (const UInt8 *)path_or_null, (CFIndex)strlen(path_or_null), false);
        if (!url) {
            CFRelease(dict);
            CFRelease(uuid);
            return 1;
        }
        CFDictionarySetValue(dict, kColorSyncDeviceDefaultProfileID, url);
        CFRelease(url);
    }
    bool ok = ColorSyncDeviceSetCustomProfiles(kColorSyncDisplayDeviceClass, uuid, dict);
    CFRelease(dict);
    CFRelease(uuid);
    char after[256];
    read_cs_name(did, after, sizeof(after));
    printf("did=%u ok=%d cs_name=%s\n", did, ok ? 1 : 0, after);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *cmd = (argc >= 2) ? argv[1] : "status";
    CGDirectDisplayID did = CGMainDisplayID();
    char cur[256];
    bool named = read_cs_name(did, cur, sizeof(cur));

    if (strcmp(cmd, "status") == 0) {
        printf("did=%u cs_name=%s\n", did, cur);
        return 0;
    }
    if (strcmp(cmd, "p3") == 0) {
        return apply_profile(did, kDisplayP3Path);
    }
    if (strcmp(cmd, "ensure") == 0) {
        if (named) {
            printf("did=%u unchanged cs_name=%s\n", did, cur);
            return 0;
        }
        return apply_profile(did, kDisplayP3Path);
    }
    if (strcmp(cmd, "reset") == 0) {
        return apply_profile(did, NULL);
    }
    fprintf(stderr, "usage: %s [status|p3|ensure|reset]\n", argv[0]);
    return 2;
}
