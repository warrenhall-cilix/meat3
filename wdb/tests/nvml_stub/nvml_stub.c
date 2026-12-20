/* A fake libnvidia-ml.so.1 for the HUD bench (scripts/test-hud-lavapipe.sh step 4.5-4.8; docs/HUD.md "NVIDIA: NVML"): the
 * entry points the HUD's NVML source resolves, with fixed figures, so its path runs in Docker without NVIDIA hardware.
 * Put its directory on LD_LIBRARY_PATH. Tests only: not shipped.
 *   WDB_NVML_STUB_BDF      the one bus id that resolves (default 0000:0b:00.0, compared case-insensitively)
 *   WDB_NVML_STUB_INIT_RC  what nvmlInit_v2 returns (default 0)
 *   WDB_NVML_STUB_HANG_MS  nvmlDeviceGetUtilizationRates sleeps this long first (a slow driver)
 * Figures: utilisation 97 % / 41 %, 62 C, 301.5 W, 2737 / 15001 MHz, 3072 / 16303 MiB, fan 45 %, this process 512 MiB in
 * the graphics list. nvmlDeviceGetComputeRunningProcesses_v3 is not exported (the HUD copes with a missing symbol). */
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

typedef struct { unsigned int gpu, memory; } Utilization;
typedef struct { unsigned long long total, free, used; } Memory;
typedef struct { unsigned int pid; unsigned long long usedGpuMemory; unsigned int gi, ci; } ProcessInfo;

static int g_dev = 1; /* the one device handle: its address */

static int env_int(const char* n, int d) {
    const char* v = getenv(n);
    return v && *v ? atoi(v) : d;
}

EXPORT int nvmlInit_v2(void) { return env_int("WDB_NVML_STUB_INIT_RC", 0); }
EXPORT int nvmlShutdown(void) { return 0; }

EXPORT int nvmlDeviceGetHandleByPciBusId_v2(const char* bus, void** dev) {
    const char* want = getenv("WDB_NVML_STUB_BDF");
    if (!want || !*want) want = "0000:0b:00.0";
    if (!bus || !dev) return 2;
    if (strcasecmp(bus, want) != 0) return 6; /* NOT_FOUND */
    *dev = &g_dev;
    return 0;
}

EXPORT int nvmlDeviceGetUtilizationRates(void* d, Utilization* u) {
    int ms = env_int("WDB_NVML_STUB_HANG_MS", 0);
    if (ms > 0) {
        struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) != 0) {
        }
    }
    if (d != &g_dev || !u) return 2;
    u->gpu = 97;
    u->memory = 41;
    return 0;
}
EXPORT int nvmlDeviceGetTemperature(void* d, unsigned sensor, unsigned* t) {
    if (d != &g_dev || !t || sensor != 0) return 2;
    *t = 62;
    return 0;
}
EXPORT int nvmlDeviceGetPowerUsage(void* d, unsigned* mw) {
    if (d != &g_dev || !mw) return 2;
    *mw = 301500;
    return 0;
}
EXPORT int nvmlDeviceGetClockInfo(void* d, unsigned type, unsigned* mhz) {
    if (d != &g_dev || !mhz) return 2;
    if (type == 0) *mhz = 2737;
    else if (type == 2) *mhz = 15001;
    else return 3;
    return 0;
}
EXPORT int nvmlDeviceGetMemoryInfo(void* d, Memory* m) {
    if (d != &g_dev || !m) return 2;
    m->total = 16303ull << 20;
    m->used = 3072ull << 20;
    m->free = m->total - m->used;
    return 0;
}
EXPORT int nvmlDeviceGetFanSpeed(void* d, unsigned* pct) {
    if (d != &g_dev || !pct) return 2;
    *pct = 45;
    return 0;
}
EXPORT int nvmlDeviceGetGraphicsRunningProcesses_v3(void* d, unsigned* count, ProcessInfo* p) {
    if (d != &g_dev || !count) return 2;
    if (*count < 2 || !p) {
        *count = 2;
        return 7; /* INSUFFICIENT_SIZE */
    }
    *count = 2;
    memset(p, 0, 2 * sizeof *p);
    p[0].pid = 1;
    p[0].usedGpuMemory = 100ull << 20;
    p[1].pid = (unsigned)getpid();
    p[1].usedGpuMemory = 512ull << 20;
    return 0;
}
