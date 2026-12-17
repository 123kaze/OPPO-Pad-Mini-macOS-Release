// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tiny helper to invoke macOS login.framework SACLockScreenImmediate / SACSwitchToLoginWindow.
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

typedef void (*VoidFn)(void);
typedef int (*IntFn)(void);

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <lock|switch|state>\n", argv[0]);
        return 2;
    }
    void *h = dlopen("/System/Library/PrivateFrameworks/login.framework/Versions/A/login", RTLD_LAZY);
    if (!h) {
        fprintf(stderr, "dlopen login.framework failed: %s\n", dlerror());
        return 1;
    }
    if (strcmp(argv[1], "lock") == 0) {
        VoidFn fn = (VoidFn)dlsym(h, "SACLockScreenImmediate");
        if (!fn) { fprintf(stderr, "missing SACLockScreenImmediate\n"); return 1; }
        fn();
        printf("OK: SACLockScreenImmediate invoked\n");
        return 0;
    }
    if (strcmp(argv[1], "switch") == 0) {
        VoidFn fn = (VoidFn)dlsym(h, "SACSwitchToLoginWindow");
        if (!fn) { fprintf(stderr, "missing SACSwitchToLoginWindow\n"); return 1; }
        fn();
        printf("OK: SACSwitchToLoginWindow invoked\n");
        return 0;
    }
    if (strcmp(argv[1], "state") == 0) {
        IntFn en = (IntFn)dlsym(h, "SACScreenLockEnabled");
        IntFn st = (IntFn)dlsym(h, "SACScreenLockState");
        printf("SACScreenLockEnabled=%d SACScreenLockState=%d\n",
               en ? en() : -1, st ? st() : -1);
        return 0;
    }
    fprintf(stderr, "unknown cmd: %s\n", argv[1]);
    return 2;
}
