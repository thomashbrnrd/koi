// time:u / time:a / time:s (ported from runtime/services/time.c).
#include <time.h>

#include "../ipc64.h"

static const uint8_t clock_uuid[16] = {0x54, 0x6f, 0x61, 0x64, 0x52, 0x65, 0x63, 0x6f, 1, 2, 3, 4, 5, 6, 7, 8};

static int64_t steady_seconds(void) { return (int64_t)(rt_ticks() / 19200000ull); }
static int64_t unix_now(void) { return (int64_t)time(NULL); }

static void write_system_context(uint8_t *p) {  // SystemClockContext (0x20)
    int64_t steady = steady_seconds();
    *(int64_t *)p = unix_now() - steady;
    *(int64_t *)(p + 8) = steady;
    memcpy(p + 0x10, clock_uuid, 16);
}

static void time_shmem_map(KSharedMem *s) {
    uint8_t *m = G2H(s->guest_addr);
    LOG("[time] shared memory mapped at %llx\n", (unsigned long long)s->guest_addr);
    // 0x00: LockFreeAtomicType<SteadyClockContext{u64 internal_offset, uuid}>
    *(uint32_t *)m = 0;
    *(uint64_t *)(m + 0x08) = 0;
    memcpy(m + 0x10, clock_uuid, 16);
    // 0x38 local system clock, 0x80 network system clock
    *(uint32_t *)(m + 0x38) = 0;
    write_system_context(m + 0x40);
    *(uint32_t *)(m + 0x80) = 0;
    write_system_context(m + 0x88);
    *(uint32_t *)(m + 0xC8) = 0;  // automatic correction enabled
    m[0xCC] = 0;
    // 0xD0: LockFreeAtomicType<ContinuousAdjustmentTimePoint> (newer firmware; 0x38 each: base tick ns, multiplier,
    // shift, offset ns, clamp bound, clock source id). Newer SDKs take the steady clock from it, not from 0x00
    // (sdk nn::time::detail::SharedMemoryClient::GetStandardSteadyClockCurrentTimePoint: now_ns + clamp(((now_ns -
    // base) * mul >> shift) + offset, bound)), and the user clock's time only when its context's source id is this one.
    // Zeros there: the ids never matched, the clock failed, and totk dated every save 1970/01/01. All 0 but the id:
    // the steady time is the tick time, as the context at 0x40 assumes.
    *(uint32_t *)(m + 0xD0) = 0;
    memset(m + 0xD8, 0, 0x28);
    memcpy(m + 0xD8 + 0x28, clock_uuid, 16);
}

static void system_clock(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: OUT(int64_t, 0) = unix_now(); resp_size(resp, 8); break;  // GetCurrentTime
    case 2: write_system_context(resp->data); resp_size(resp, 0x20); break;  // GetSystemClockContext
    default: ipc_report_unhandled(s, req);
    }
}

static void steady_clock(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0:  // GetCurrentTimePoint
        OUT(int64_t, 0) = steady_seconds();
        memcpy(resp->data + 8, clock_uuid, 16);
        resp_size(resp, 0x18);
        break;
    default: OUT(int64_t, 0) = 0; resp_size(resp, 8); ipc_report_unhandled(s, req);
    }
}

static void to_calendar(int64_t t, IpcResp *resp, int utc) {
    time_t tt = (time_t)t;
    struct tm tm, g;
    if (utc) gmtime_r(&tt, &tm); else localtime_r(&tt, &tm);
    uint8_t *o = resp->data;
    *(uint16_t *)o = (uint16_t)(tm.tm_year + 1900);
    o[2] = (uint8_t)(tm.tm_mon + 1); o[3] = (uint8_t)tm.tm_mday;
    o[4] = (uint8_t)tm.tm_hour; o[5] = (uint8_t)tm.tm_min; o[6] = (uint8_t)tm.tm_sec;
    *(uint32_t *)(o + 8) = (uint32_t)tm.tm_wday;
    *(uint32_t *)(o + 12) = (uint32_t)tm.tm_yday;
    gmtime_r(&tt, &g);  // offset: the local broken-down time read back as UTC, minus now
    long gmtoff = (long)difftime(timegm(&tm), timegm(&g));
    memcpy(o + 16, utc ? "UTC" : "LCL", 4);
    *(uint32_t *)(o + 24) = (uint32_t)tm.tm_isdst;
    *(int32_t *)(o + 28) = utc ? 0 : (int32_t)gmtoff;
    resp_size(resp, 0x20);
}

static void timezone_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: memcpy(resp->data, "UTC", 4); resp_size(resp, 0x24); break;  // GetDeviceLocationName
    case 100: to_calendar(IN(int64_t, 0), resp, 1); break;  // ToCalendarTime(rule buffer)
    case 101:  // ToCalendarTimeWithMyRule
        if (getenv("NX_LOG_TIME")) LOG("[time] ToCalendarTimeWithMyRule(%lld) (now %lld)\n", (long long)IN(int64_t, 0), (long long)unix_now());
        to_calendar(IN(int64_t, 0), resp, 0);
        break;
    case 201: {  // ToPosixTimeWithMyRule -> count + buffer of posix times
        const uint8_t *in = req->data;
        struct tm tm = {0};
        tm.tm_year = *(const uint16_t *)in - 1900; tm.tm_mon = in[2] - 1; tm.tm_mday = in[3];
        tm.tm_hour = in[4]; tm.tm_min = in[5]; tm.tm_sec = in[6]; tm.tm_isdst = -1;
        int64_t t = mktime(&tm);
        IpcBuf *b = out_buf(req, 0);
        if (b && b->size >= 8) memcpy(G2H(b->addr), &t, 8);
        OUT(uint32_t, 0) = 1;
        resp_size(resp, 4);
        break;
    }
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

// CalendarTime (8: u16 year, month, day, hour, minute, second, pad) and CalendarAdditionalInfo (0x18: day of week,
// day of year, time zone name[8], is DST, UTC offset in seconds) of posix time t, in local time
static void calendar_of(int64_t t, uint8_t *cal, uint8_t *info) {
    time_t tt = (time_t)t;
    struct tm tm, g;
    localtime_r(&tt, &tm);
    gmtime_r(&tt, &g);
    memset(cal, 0, 8);
    memset(info, 0, 0x18);
    *(uint16_t *)cal = (uint16_t)(tm.tm_year + 1900);
    cal[2] = (uint8_t)(tm.tm_mon + 1), cal[3] = (uint8_t)tm.tm_mday;
    cal[4] = (uint8_t)tm.tm_hour, cal[5] = (uint8_t)tm.tm_min, cal[6] = (uint8_t)tm.tm_sec;
    *(uint32_t *)info = (uint32_t)tm.tm_wday;
    *(uint32_t *)(info + 4) = (uint32_t)tm.tm_yday;
    memcpy(info + 8, "LCL", 4);
    *(uint32_t *)(info + 0x10) = (uint32_t)(tm.tm_isdst > 0);
    *(int32_t *)(info + 0x14) = (int32_t)difftime(timegm(&tm), timegm(&g));
}

// ClockSnapshot (0xD0) into the request's C buffer: the system clock contexts (user, network), the times, their calendar
// times and additional info, the steady clock time point, the location name, automatic correction, the type. totk dates
// its saves from it (nn::time::StandardUserSystemClock / ClockSnapshot): unanswered, every save said 1970/01/01.
static void write_clock_snapshot(IpcReq *req, uint8_t type) {
    if (getenv("NX_LOG_TIME"))
        LOG("[time] GetClockSnapshot(type %u): %u C buffers, the first %llx + %llu bytes\n", type, (unsigned)req->nc,
            req->nc ? (unsigned long long)req->c[0].addr : 0ull, req->nc ? (unsigned long long)req->c[0].size : 0ull);
    if (!req->nc || req->c[0].size < 0xD0) return;
    uint8_t *p = G2H(req->c[0].addr);
    memset(p, 0, 0xD0);
    write_system_context(p);         // user context
    write_system_context(p + 0x20);  // network context
    int64_t now = unix_now();
    *(int64_t *)(p + 0x40) = now;
    *(int64_t *)(p + 0x48) = now;
    calendar_of(now, p + 0x50, p + 0x60);
    calendar_of(now, p + 0x58, p + 0x78);
    *(int64_t *)(p + 0x90) = steady_seconds();
    memcpy(p + 0x98, clock_uuid, 16);
    memcpy(p + 0xA8, "UTC", 4);  // (the location name: as GetDeviceLocationName says)
    p[0xCC] = 0;
    p[0xCD] = type;
}

static uint32_t g_shmem_handle;

static void static_service(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: case 1: case 4: case 5: ipc_return_object(resp, service_new("ISystemClock", system_clock, NULL)); break;
    case 2: ipc_return_object(resp, service_new("ISteadyClock", steady_clock, NULL)); break;
    case 3: ipc_return_object(resp, service_new("ITimeZoneService", timezone_service, NULL)); break;
    case 20:  // GetSharedMemoryNativeHandle
        if (!g_shmem_handle) kernel_create_shared_memory(0x1000, time_shmem_map, &g_shmem_handle);
        resp->copy_handles[resp->ncopy++] = g_shmem_handle;
        break;
    case 100: case 101: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    case 400: write_clock_snapshot(req, IN(uint8_t, 0)); break;  // GetClockSnapshot(type) -> C buffer
    case 401: write_clock_snapshot(req, IN(uint8_t, 0)); break;  // GetClockSnapshotFromSystemClockContext: now as well
    default: ipc_report_unhandled(s, req); resp_size(resp, 0x10);
    }
}

SERVICE("time:u", time_u) { static_service(s, req, resp); }
SERVICE("time:a", time_a) { static_service(s, req, resp); }
SERVICE("time:s", time_s) { static_service(s, req, resp); }
