// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-dependency macOS CLI for OPPO Pad Mini (OPD2515) unified hardware telemetry.
// Build: clang -std=c11 -arch arm64 -O2 -Wall -Wextra -Werror \
//          -I board/opd2515/package tools/tablet/opd-hw-check.c -o out/opd-hw-check
// Usage: opd-hw-check [--json] [--watch [sec]] [--doctor] [--no-color]

#include "Opd2515TelemetryProto.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static int gUseColor = 1;

static const char *clr(const char *code) { return gUseColor ? code : ""; }
#define C_RST  clr("\x1b[0m")
#define C_BOLD clr("\x1b[1m")
#define C_DIM  clr("\x1b[2m")
#define C_RED  clr("\x1b[31m")
#define C_GRN  clr("\x1b[32m")
#define C_YEL  clr("\x1b[33m")
#define C_BLU  clr("\x1b[34m")
#define C_MAG  clr("\x1b[35m")
#define C_CYN  clr("\x1b[36m")

static const char *catName(uint8_t c) {
    static const char *const k[] = {
        "Compute", "Display", "Power", "Wireless", "Media", "Sensor", "Storage", "Bus"
    };
    return (c < 8u) ? k[c] : "Other";
}

static const char *healthName(uint8_t h) {
    static const char *const k[] = { "OK", "WARN", "FAULT", "SLEEP", "OFF" };
    return (h < 5u) ? k[h] : "UNK";
}

static const char *healthColor(uint8_t h) {
    switch (h) {
        case OPD_SUBSYS_HEALTH_OK:    return C_GRN;
        case OPD_SUBSYS_HEALTH_WARN:  return C_YEL;
        case OPD_SUBSYS_HEALTH_FAULT: return C_RED;
        case OPD_SUBSYS_HEALTH_SLEEP: return C_CYN;
        default:                      return C_DIM;
    }
}

static void printJsonStr(const char *s) {
    putchar('"');
    if (s) {
        for (; *s; ++s) {
            unsigned char c = (unsigned char)*s;
            if (c == '"') fputs("\\\"", stdout);
            else if (c == '\\') fputs("\\\\", stdout);
            else if (c == '\n') fputs("\\n", stdout);
            else if (c == '\r') fputs("\\r", stdout);
            else if (c == '\t') fputs("\\t", stdout);
            else if (c < 0x20u) printf("\\u%04x", c);
            else putchar((int)c);
        }
    }
    putchar('"');
}

static int readTelemetry(Opd2515CoreTelemetryV1 *core, Opd2515SubsysSnapshotV1 *snap) {
    size_t sz = sizeof(*core);
    if (sysctlbyname("kern.opd2515.telemetry", core, &sz, NULL, 0) != 0) {
        fprintf(stderr, "ERROR: sysctlbyname(kern.opd2515.telemetry) failed: %s\n", strerror(errno));
        return -1;
    }
    if (sz != sizeof(*core) || core->abiVersion != OPD_TELEMETRY_ABI_VERSION) {
        fprintf(stderr, "ERROR: telemetry ABI mismatch (got size=%zu ver=%u, expected %zu ver=%u)\n",
                sz, core->abiVersion, sizeof(*core), OPD_TELEMETRY_ABI_VERSION);
        return -1;
    }
    sz = sizeof(*snap);
    if (sysctlbyname("kern.opd2515.subsystems", snap, &sz, NULL, 0) != 0) {
        memset(snap, 0, sizeof(*snap));
    } else if (sz != sizeof(*snap) || snap->abiVersion != OPD_TELEMETRY_ABI_VERSION) {
        memset(snap, 0, sizeof(*snap));
    }
    return 0;
}

static int countRecentIps(uint64_t uptimeMs, int *outTotal) {
    int total = 0, recent = 0;
    time_t now = time(NULL);
    time_t bootEst = now - (time_t)(uptimeMs / 1000ULL);
    DIR *d = opendir("/Library/Logs/DiagnosticReports");
    if (!d) {
        if (outTotal) *outTotal = 0;
        return 0;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 4 || strcmp(ent->d_name + len - 4, ".ips") != 0) continue;
        total++;
        char path[512];
        snprintf(path, sizeof(path), "/Library/Logs/DiagnosticReports/%s", ent->d_name);
        struct stat st;
        if (stat(path, &st) == 0 && st.st_mtime >= bootEst) {
            recent++;
        }
    }
    closedir(d);
    if (outTotal) *outTotal = total;
    return recent;
}

static pid_t findProcPid(const char *name) {
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "/usr/bin/pgrep -x '%s' 2>/dev/null | head -n 1", name);
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    char buf[32] = {0};
    pid_t pid = 0;
    if (fgets(buf, sizeof(buf), fp)) {
        long v = strtol(buf, NULL, 10);
        if (v > 0) pid = (pid_t)v;
    }
    pclose(fp);
    return pid;
}

static void printJson(const Opd2515CoreTelemetryV1 *c, const Opd2515SubsysSnapshotV1 *s) {
    Opd2515TsensZones z;
    opd_tsens_zone_summary(c->tsensDeciC, &z);
    printf("{\n");
    printf("  \"abiVersion\": %u,\n", c->abiVersion);
    printf("  \"uptimeMs\": %llu,\n", (unsigned long long)c->uptimeMs);
    printf("  \"flags\": %u,\n", c->flags);
    printf("  \"cpu\": {\"perfMhz\": %u, \"primeMhz\": %u, \"freqGovOn\": %u, \"thermalPressure\": %u, "
           "\"idleMode\": %u, \"wfiPct\": %u, \"c4Pct\": %u, \"cl5Pct\": %u, \"ss3Pct\": %u, \"idleFailCnt\": %u},\n",
           c->cpuPerfMhz, c->cpuPrimeMhz, c->freqGovOn, c->thermalPressure,
           c->idleMode, c->wfiPct, c->c4Pct, c->cl5Pct, c->ss3Pct, c->idleFailCnt);
    printf("  \"thermal\": {\"validCount\": %u, \"maxC\": %.1f, \"hotIdx\": %u, "
           "\"zonesC\": {\"perf\": %.1f, \"prime\": %.1f, \"gpu\": %.1f, \"ddr\": %.1f, \"nsp\": %.1f, \"mdm\": %.1f}, \"sensorsDeciC\": [",
           c->tsensValidCount, c->tsensMaxDeciC / 10.0, c->tsensHotIdx,
           z.perfDeciC / 10.0, z.primeDeciC / 10.0, z.gpuDeciC / 10.0,
           z.ddrDeciC / 10.0, z.nspDeciC / 10.0, z.mdmDeciC / 10.0);
    for (uint32_t i = 0; i < OPD_TSENS_SENSOR_COUNT; ++i) {
        printf("%s%d", i ? "," : "", (int)c->tsensDeciC[i]);
    }
    printf("]},\n");
    printf("  \"gpu\": {\"up\": %u, \"gxOn\": %u, \"mhz\": %u, \"oppIdx\": %u, \"busyPct\": %u, "
           "\"dcvsOn\": %u, \"ifpcOn\": %u, \"ifpcPct\": %u, \"cb0Fsr\": %u},\n",
           c->gpuUp, c->gpuGxOn, c->gpuMhz, c->gpuOppIdx, c->gpuBusyPct,
           c->gpuDcvsOn, c->gpuIfpcOn, c->gpuIfpcPct, c->gpuCb0Fsr);
    printf("  \"display\": {\"directLive\": %u, \"refreshHz\": %u, \"blPct\": %u, \"rotDeg\": %u, "
           "\"intfFrame\": %u, \"fps\": %.1f, \"distinctFps\": %.1f, \"frameP50Ms\": %.2f, \"frameP99Ms\": %.2f, "
           "\"in2photonP95Ms\": %.2f, \"scanOvl\": %u, \"cb3Fsr\": %u},\n",
           c->dpuDirectLive, c->dpuRefreshHz, c->blPct, c->displayRotDeg,
           c->intfFrame, c->fpsX10 / 10.0, c->distinctFpsX10 / 10.0,
           c->frameP50Us / 1000.0, c->frameP99Us / 1000.0, c->in2photonP95Us / 1000.0,
           c->scanOvl, c->dpuCb3Fsr);
    printf("  \"battery\": {\"valid\": %u, \"socPct\": %u, \"dischg\": %u, \"usbOnline\": %u, \"chgSusp\": %u, "
           "\"chgLimitOn\": %u, \"chgLimitPct\": %u, \"chgLimitPaused\": %u, "
           "\"vbatMv\": %d, \"ibatMa\": %d, \"powerMw\": %d, \"tempC\": %.2f, \"vbusMv\": %d, \"ibusMa\": %d},\n",
           c->batValid, c->socPct, c->dischg, c->usbOnline, c->chgSusp,
           c->chgLimitOn, c->chgLimitPct, c->chgLimitPaused,
           c->vbatMv, c->ibatMa, c->powerMw, c->batCentiC / 100.0, c->vbusMv, c->ibusMa);
    printf("  \"sensors\": {\"alsAutoOn\": %u, \"alsLux\": %d, \"accelMmS2\": [%d,%d,%d], "
           "\"imuOrient\": %d, \"hallEnable\": %u, \"hallClosed\": %u, \"rtcValid\": %u},\n",
           c->alsAutoOn, c->alsLux, c->accelMmS2[0], c->accelMmS2[1], c->accelMmS2[2],
           (int)c->imuOrient, c->hallEnable, c->hallClosed, c->rtcValid);
    printf("  \"health\": {\"smmuErrCount\": %u, \"subsysCount\": %u, \"faultMask\": %u, \"smmuCbFsr\": [",
           c->smmuErrCount, s->count, s->faultMask);
    for (uint32_t i = 0; i < OPD_SMMU_LED_COUNT; ++i) {
        printf("%s{\"cb\": %d, \"fsr\": %u, \"fault\": %d}",
               i ? "," : "", opd_smmu_led_cb_number(i), c->smmuCbFsr[i],
               opd_smmu_cb_fsr_is_fault(opd_smmu_led_cb_number(i), c->smmuCbFsr[i]));
    }
    printf("]},\n");
    printf("  \"subsystems\": [\n");
    for (uint32_t i = 0; i < s->count && i < OPD_SUBSYS_MAX_SLOTS; ++i) {
        const Opd2515SubsysEntryV1 *e = &s->entries[i];
        printf("    {\"id\": "); printJsonStr(e->id);
        printf(", \"name\": "); printJsonStr(e->name);
        printf(", \"category\": "); printJsonStr(catName(e->category));
        printf(", \"health\": "); printJsonStr(healthName(e->health));
        printf(", \"smmuCb\": %d, \"smmuFsr\": %u, \"faultUptimeMs\": %llu, \"summary\": ",
               (int)e->smmuCb, e->smmuFsr, (unsigned long long)e->faultUptimeMs);
        printJsonStr(e->summary);
        printf(", \"kv\": [");
        for (uint8_t k = 0; k < e->kvCount && k < OPD_SUBSYS_MAX_KV; ++k) {
            printf("%s{\"k\": ", k ? "," : ""); printJsonStr(e->kv[k].key);
            printf(", \"v\": "); printJsonStr(e->kv[k].val);
            printf(", \"u\": "); printJsonStr(e->kv[k].unit);
            putchar('}');
        }
        printf("]}%s\n", (i + 1u < s->count) ? "," : "");
    }
    printf("  ]\n}\n");
}

static void printTable(const Opd2515CoreTelemetryV1 *c, const Opd2515SubsysSnapshotV1 *s) {
    Opd2515TsensZones z;
    opd_tsens_zone_summary(c->tsensDeciC, &z);
    printf("%sOPD2515 Hardware Telemetry%s (uptime %.1fs, ABI v%u)\n",
           C_BOLD, C_RST, c->uptimeMs / 1000.0, c->abiVersion);
    printf("  %sCPU%s     Perf %s%4u MHz%s  Prime %s%4u MHz%s  Gov=%s  Press=%u  PSCI[WFI %u%% C4 %u%% CL5 %u%%]\n",
           C_BLU, C_RST, C_BOLD, c->cpuPerfMhz, C_RST, C_BOLD, c->cpuPrimeMhz, C_RST,
           c->freqGovOn ? "ON" : "OFF", c->thermalPressure, c->wfiPct, c->c4Pct, c->cl5Pct);
    printf("  %sThermal%s Max %s%.1f C%s (idx=%u, %u/49)  CPU=%.1f GPU=%.1f DDR=%.1f NSP=%.1f\n",
           C_YEL, C_RST, (c->tsensMaxDeciC >= 800 ? C_RED : C_GRN), c->tsensMaxDeciC / 10.0, C_RST,
           c->tsensHotIdx, c->tsensValidCount,
           z.cpuDeciC / 10.0, z.gpuDeciC / 10.0, z.ddrDeciC / 10.0, z.nspDeciC / 10.0);
    printf("  %sGPU%s     %s %4u MHz  busy=%u%%  IFPC=%u%%  DCVS=%s\n",
           C_MAG, C_RST, c->gpuUp ? (c->gpuGxOn ? "GX ON" : "IFPC ") : "OFF  ",
           c->gpuMhz, c->gpuBusyPct, c->gpuIfpcPct, c->gpuDcvsOn ? "ON" : "OFF");
    printf("  %sDisplay%s %u Hz  BL=%u%%  rot=%u°  fps=%.1f (dfps=%.1f)  P50=%.2fms P99=%.2fms  in2p=%.2fms  ovl=%u\n",
           C_CYN, C_RST, c->dpuRefreshHz, c->blPct, c->displayRotDeg,
           c->fpsX10 / 10.0, c->distinctFpsX10 / 10.0,
           c->frameP50Us / 1000.0, c->frameP99Us / 1000.0, c->in2photonP95Us / 1000.0, c->scanOvl);
    printf("  %sBattery%s %u%%  %d mW  %d mV  %d mA  %.1f C  USB=%u  limit=%s(%u%%%s)\n",
           C_GRN, C_RST, c->socPct, c->powerMw, c->vbatMv, c->ibatMa, c->batCentiC / 100.0,
           c->usbOnline, c->chgLimitOn ? "ON" : "OFF", c->chgLimitPct,
           c->chgLimitPaused ? ",PAUSED" : "");
    printf("  %sSensors%s ALS=%s(%d lux)  Hall=%s(%s)  IMU=[%d,%d,%d] o=%d  RTC=%s\n",
           C_DIM, C_RST, c->alsAutoOn ? "ON" : "OFF", c->alsLux,
           c->hallEnable ? "ON" : "OFF", c->hallClosed ? "CLOSED" : "OPEN",
           c->accelMmS2[0], c->accelMmS2[1], c->accelMmS2[2], (int)c->imuOrient,
           c->rtcValid ? "VALID" : "UNSET");
    printf("  %sSMMU%s    err=%s%u%s  ", C_BOLD, C_RST, c->smmuErrCount ? C_RED : C_GRN, c->smmuErrCount, C_RST);
    for (uint32_t i = 0; i < OPD_SMMU_LED_COUNT; ++i) {
        int cb = opd_smmu_led_cb_number(i);
        uint32_t fsr = c->smmuCbFsr[i];
        const char *col = !opd_smmu_fsr_is_present(fsr) ? C_DIM :
                          (opd_smmu_cb_fsr_is_fault(cb, fsr) ? C_RED : C_GRN);
        printf("%sCB%d%s ", col, cb, C_RST);
    }
    putchar('\n');
    if (s->count > 0u) {
        printf("\n%s  %-10s %-8s %-6s %-6s %s%s\n", C_BOLD, "ID", "CAT", "STATE", "SMMU", "SUMMARY", C_RST);
        for (uint32_t i = 0; i < s->count && i < OPD_SUBSYS_MAX_SLOTS; ++i) {
            const Opd2515SubsysEntryV1 *e = &s->entries[i];
            char cbBuf[12];
            if (e->smmuCb >= 0) snprintf(cbBuf, sizeof(cbBuf), "CB%d", (int)e->smmuCb);
            else snprintf(cbBuf, sizeof(cbBuf), "-");
            printf("  %-10s %-8s %s%-6s%s %-6s %s\n",
                   e->id, catName(e->category),
                   healthColor(e->health), healthName(e->health), C_RST,
                   cbBuf, e->summary);
        }
    }
}

static int runDoctor(const Opd2515CoreTelemetryV1 *c, const Opd2515SubsysSnapshotV1 *s) {
    int fails = 0;
    printf("%sOPD2515 Doctor%s\n", C_BOLD, C_RST);
    if (c->smmuErrCount == 0u) {
        printf("  [%sPASS%s] SMMU error ledger == 0\n", C_GRN, C_RST);
    } else {
        printf("  [%sFAIL%s] SMMU error ledger == %u\n", C_RED, C_RST, c->smmuErrCount);
        for (uint32_t i = 0; i < OPD_SMMU_LED_COUNT; ++i) {
            int cb = opd_smmu_led_cb_number(i);
            if (opd_smmu_cb_fsr_is_fault(cb, c->smmuCbFsr[i])) {
                printf("         CB%d FSR=0x%08x\n", cb, c->smmuCbFsr[i]);
            }
        }
        fails++;
    }
    if (s->faultMask == 0u) {
        printf("  [%sPASS%s] Registered subsystems (%u) faultMask == 0\n", C_GRN, C_RST, s->count);
    } else {
        printf("  [%sFAIL%s] Registered subsystems faultMask == 0x%x\n", C_RED, C_RST, s->faultMask);
        fails++;
    }
    int totalIps = 0;
    int recentIps = countRecentIps(c->uptimeMs, &totalIps);
    if (recentIps == 0) {
        printf("  [%sPASS%s] New .ips since boot == 0 (total=%d)\n", C_GRN, C_RST, totalIps);
    } else {
        printf("  [%sWARN%s] New .ips since boot == %d (total=%d)\n", C_YEL, C_RST, recentIps, totalIps);
    }
    static const char *const kProcs[] = {
        "WindowServer", "airportd", "bluetoothd", "coreaudiod", "OPDTouchControl"
    };
    for (size_t i = 0; i < sizeof(kProcs) / sizeof(kProcs[0]); ++i) {
        pid_t pid = findProcPid(kProcs[i]);
        if (pid > 0) {
            printf("  [%sPASS%s] %-16s pid=%d\n", C_GRN, C_RST, kProcs[i], (int)pid);
        } else {
            printf("  [%sWARN%s] %-16s not running\n", C_YEL, C_RST, kProcs[i]);
        }
    }
    printf("Result: %s%s%s\n", fails == 0 ? C_GRN : C_RED, fails == 0 ? "HEALTHY" : "UNHEALTHY", C_RST);
    return fails == 0 ? 0 : 1;
}

int main(int argc, char **argv) {
    int optJson = 0, optDoctor = 0, optWatch = 0;
    double watchSec = 1.0;
    gUseColor = isatty(STDOUT_FILENO);

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--json") == 0) optJson = 1;
        else if (strcmp(argv[i], "--doctor") == 0) optDoctor = 1;
        else if (strcmp(argv[i], "--no-color") == 0) gUseColor = 0;
        else if (strcmp(argv[i], "--watch") == 0) {
            optWatch = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                watchSec = strtod(argv[++i], NULL);
                if (watchSec < 0.2) watchSec = 0.2;
            }
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: %s [--json] [--watch [sec]] [--doctor] [--no-color]\n", argv[0]);
            return 0;
        }
    }

    static Opd2515CoreTelemetryV1 core;
    static Opd2515SubsysSnapshotV1 snap;
    if (optWatch) {
        while (1) {
            if (readTelemetry(&core, &snap) != 0) return 2;
            if (optJson) {
                printJson(&core, &snap);
            } else {
                fputs("\x1b[H\x1b[2J", stdout);
                printTable(&core, &snap);
            }
            fflush(stdout);
            usleep((useconds_t)(watchSec * 1000000.0));
        }
    }
    if (readTelemetry(&core, &snap) != 0) return 2;
    if (optDoctor) return runDoctor(&core, &snap);
    if (optJson) printJson(&core, &snap);
    else printTable(&core, &snap);
    return 0;
}
