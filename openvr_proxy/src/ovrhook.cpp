// virtual-desktop based Oculus hook (see ovrhook.h).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cstddef>
#include <tlhelp32.h>
#include "MinHook.h"
#include "ovrhook.h"
#include "filters.h"

// ---------- Oculus structures ----------
// Layouts verified against the generated Oculus SDK bindings (docs.rs ovr-sys,
// which wraps LibOVR's OVR_CAPI.h) - NOT guessed:
//   ovrPoseStatef  = 88 bytes : ThePose 0, AngularVel 28, LinearVel 40,
//                               AngularAcc 52, LinearAcc 64, [u8;4] pad, TimeInSeconds 80
//   ovrTrackingState = 312 bytes: HeadPose 0, StatusFlags 88, (pad 4),
//                               HandPoses 96, HandStatusFlags 272, CalibratedOrigin 280
// The struct is returned by value, so a wrong size/offset corrupts memory.
struct ovrVector3f { float x, y, z; };
struct ovrQuatf    { float x, y, z, w; };
struct ovrPosef    { ovrQuatf Orientation; ovrVector3f Position; };
struct ovrPoseStatef {
    ovrPosef     ThePose;              // 0
    ovrVector3f  AngularVelocity;      // 28
    ovrVector3f  LinearVelocity;       // 40
    ovrVector3f  AngularAcceleration;  // 52
    ovrVector3f  LinearAcceleration;   // 64
    unsigned int _pad0;                // 76  (aligns the double to 8)
    double       TimeInSeconds;        // 80
};
struct ovrTrackingState {
    ovrPoseStatef HeadPose;            // 0
    unsigned int  StatusFlags;         // 88
    unsigned int  _pad1;               // 92
    ovrPoseStatef HandPoses[2];        // 96
    unsigned int  HandStatusFlags[2];  // 272
    ovrPosef      CalibratedOrigin;    // 280
    unsigned int  _pad2;               // 308
};
static_assert(sizeof(ovrPosef) == 28,          "ovrPosef");
static_assert(sizeof(ovrPoseStatef) == 88,     "ovrPoseStatef");
static_assert(sizeof(ovrTrackingState) == 312, "ovrTrackingState");
static_assert(offsetof(ovrTrackingState, StatusFlags) == 88,     "StatusFlags");
static_assert(offsetof(ovrTrackingState, HandPoses) == 96,       "HandPoses");
static_assert(offsetof(ovrTrackingState, HandStatusFlags) == 272, "HandStatusFlags");

#define HAND_LEFT  0
#define HAND_RIGHT 1
static const unsigned int STATUS_POSITION_TRACKED = 0x0002;

// ---------- config (bl2vr_grip.ini) ----------
struct Cfg {
    int    enabled, log, logFrames, smoothHands, smoothHead;
    double minCutoff, beta, derivCutoff, minCutoffRot, betaRot, predictMs;
    int    triggerGate;          // 0 = ignore trigger, 1 = stronger while held, 2 = only while held
    double triggerThreshold, zoomMult, zoomMultRot;
    int    zoomHand;             // which hand's trigger drives the gate: 0 = gun, 1 = offhand, 2 = either
    // ---- virtual gunstock (two-hand mode) ----
    double stockCutoff, stockBeta, stockZoomMult;
    // ---- two-handed grip ----
    int    twohand, twohandGate, gunHand, axisIndex, twohandButton, twohandHand;
    double twohandMinDist, twohandMaxDist, twohandBlend;
    // separate filter profile used ONLY while two-hand mode is active.
    // 0 == "use the normal zoom profile instead"
    double thMinCutoff, thBeta, thMinCutoffRot, thBetaRot;
    // catch-up: extra stiffness per metre / per radian of lag, used only by the HEAVY profiles
    // (trigger held or two-hand active). 0 = off = old behaviour.
    double catchPos, catchRot;
    // 1 = one filter state per calling thread, so threads that ask for poses at different
    // absTime never mix prediction timelines (see FilterState). 0 = one shared state.
    int    perThread;
};

// The ONE place the defaults live. LoadCfg uses these for every key missing from the ini,
// and they equal the shipped bl2vr_grip.ini (tests/test_ovrhook.cpp checks that, and that
// the panel's "Default" profile matches too). Change a default here AND in the shipped ini.
static Cfg DefaultCfg() {
    Cfg d;
    d.enabled = 1; d.log = 1; d.logFrames = 150; d.smoothHands = 1; d.smoothHead = 0;
    d.minCutoff = 4.5; d.beta = 2.0;
    d.derivCutoff = 6.0;                // deliberately high: movement onset reacts at once
    d.minCutoffRot = 3.0; d.betaRot = 1.5; d.predictMs = 0.0;
    d.triggerGate = 1;
    d.triggerThreshold = 0.25;          // low on purpose: the documented fix for the dead gate
    d.zoomMult = 2.0; d.zoomMultRot = 1.5;
    d.zoomHand = 0;                     // 0 = gun, 1 = offhand, 2 = either
    d.stockCutoff = 2.5; d.stockBeta = 2.0; d.stockZoomMult = 2.5;
    d.twohand = 1; d.twohandGate = 1;
    d.gunHand = 0;                      // 0 = left, 1 = right
    d.axisIndex = 5;                    // -z
    d.twohandButton = 0;                // 0 = grip, 1 = trigger
    d.twohandHand = 0;                  // 0 = offhand, 1 = gun hand
    d.twohandMinDist = 0.12; d.twohandMaxDist = 0.75; d.twohandBlend = 1.0;
    d.thMinCutoff = 3.0; d.thBeta = 2.2; d.thMinCutoffRot = 2.0; d.thBetaRot = 1.5;
    d.catchPos = 0.0; d.catchRot = 0.0;
    // Measured on the tested setup: the game polls from 2 threads whose absTime values are
    // offset ~1 frame, so a shared state sees the pose step BACKWARDS on ~half of all calls -
    // the raw derivative then reports tens of m/s of fake velocity and the adaptive cutoff
    // opens fully (smoothing effectively off, and profile changes stop mattering).
    d.perThread = 1;
    return d;
}
static Cfg g_cfg = DefaultCfg();

// the six candidate barrel axes of the gun hand, in hand-local space
static const float kAxes[6][3] = {
    { 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 }
};
static const char* kAxisNames[6] = { "+x", "-x", "+y", "-y", "+z", "-z" };

// The game calls ovr_GetTrackingState about twice per frame, and not necessarily from one
// thread - so all filter state AND the g_cfg snapshot/clock are guarded by g_fcs
// (the hook takes an atomic snapshot each call; LoadCfg publishes under the same lock).
static CRITICAL_SECTION g_fcs;
static char g_ini[MAX_PATH] = { 0 };

// ---- single-read ini access (replaces ~30 GetPrivateProfile* calls per reload, each of
// which opened and re-read the file from disk; now it is one read + an in-memory scan) ----
static char   g_iniBuf[8192] = { 0 };
static size_t g_iniLen = 0;

static bool IniLoad() {
    g_iniLen = 0;
    FILE* f = nullptr;
    if (fopen_s(&f, g_ini, "rb") != 0 || !f) {
        // Silent failures here were invisible: a failed reload keeps the OLD config, which looks
        // exactly like "changing a setting did nothing". Throttle, but never hide it.
        static int s_fail = 0;
        if (++s_fail <= 3 || (s_fail % 30) == 0)
            Bl2Log("ini reload FAILED (%d): cannot open \"%s\" - still using the previous config", s_fail, g_ini);
        return false;
    }
    g_iniLen = fread(g_iniBuf, 1, sizeof(g_iniBuf) - 1, f);
    fclose(f);
    g_iniBuf[g_iniLen] = 0;
    if (g_iniLen == 0) {
        static int s_empty = 0;
        if (++s_empty <= 3 || (s_empty % 30) == 0)
            Bl2Log("ini reload FAILED (%d): \"%s\" read back empty (mid-write?) - previous config kept",
                   s_empty, g_ini);
        return false;
    }
    return true;
}

// Find "key = value" in the already-loaded buffer. Case-insensitive, tolerates whitespace
// around the key, the '=', and the value; ';' and '#' comment lines are skipped (the
// shipped ini has comments that contain '=' - without this they parse as bogus keys).
static bool IniGet(const char* key, char* out, size_t outsz) {
    if (!out || !outsz) return false;
    out[0] = 0;
    const size_t klen = strlen(key);
    const char* end = g_iniBuf + g_iniLen;
    const char* p = g_iniBuf;
    while (p < end) {
        const char* ln = p;
        while (ln < end && (*ln == ' ' || *ln == '\t')) ln++;
        if (ln >= end) break;
        if (*ln == ';' || *ln == '#') {                 // comment line - skip it whole
            p = ln;
            while (p < end && *p != '\n' && *p != '\r') p++;
            while (p < end && (*p == '\n' || *p == '\r')) p++;
            continue;
        }
        const char* nl = ln;
        while (nl < end && *nl != '\n' && *nl != '\r') nl++;
        const char* eq = ln;
        while (eq < nl && *eq != '=') eq++;
        if (eq < nl) {
            const char* ke = eq;
            while (ke > ln && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
            if ((size_t)(ke - ln) == klen && _strnicmp(ln, key, klen) == 0) {
                const char* v = eq + 1;
                while (v < nl && (*v == ' ' || *v == '\t')) v++;
                const char* ve = nl;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r')) ve--;
                size_t vlen = (size_t)(ve - v);
                if (vlen >= outsz) vlen = outsz - 1;
                if (vlen) memcpy(out, v, vlen);
                out[vlen] = 0;
                return vlen > 0;
            }
        }
        p = nl;
        while (p < end && (*p == '\n' || *p == '\r')) p++;
    }
    return false;
}

static double CfgD(const char* key, double def) {
    char b[128] = { 0 };
    if (IniGet(key, b, sizeof(b)) && b[0]) {
        double d = 0.0;
        if (sscanf_s(b, "%lf", &d) == 1) return d;
    }
    return def;
}
static int CfgI(const char* key, int def) {
    char b[64] = { 0 };
    if (IniGet(key, b, sizeof(b)) && b[0]) {
        int v = 0;
        if (sscanf_s(b, "%d", &v) == 1) return v;
    }
    return def;
}
// Parse into a LOCAL Cfg and swap it in under g_fcs: the hook threads read g_cfg on
// every call, so the reload must never leave it half-written (mixed old/new profile).
// Every missing key falls back to DefaultCfg().
static void LoadCfg() {
    if (!IniLoad()) return;              // one read of the whole file
    const Cfg d = DefaultCfg();
    Cfg c = d;
    c.enabled     = CfgI("enabled", d.enabled);
    c.log         = CfgI("log", d.log);
    c.logFrames   = CfgI("log_frames", d.logFrames);
    c.smoothHands = CfgI("smooth_hands", d.smoothHands);
    c.smoothHead  = CfgI("smooth_head", d.smoothHead);
    c.minCutoff    = CfgD("min_cutoff", d.minCutoff);
    c.beta         = CfgD("beta", d.beta);
    c.derivCutoff  = CfgD("derivative_cutoff", d.derivCutoff);
    c.minCutoffRot = CfgD("min_cutoff_rot", d.minCutoffRot);
    c.betaRot      = CfgD("beta_rot", d.betaRot);
    c.predictMs    = CfgD("predict_ms", d.predictMs);
    c.triggerGate      = CfgI("trigger_gate", d.triggerGate);
    c.triggerThreshold = CfgD("trigger_threshold", d.triggerThreshold);
    c.zoomMult         = CfgD("zoom_mult", d.zoomMult);
    c.zoomMultRot      = CfgD("zoom_mult_rot", d.zoomMultRot);   // 0 = same as zoom_mult
    if (c.zoomMult < 1.0) c.zoomMult = 1.0;
    if (c.zoomMultRot < 0.0) c.zoomMultRot = 0.0;

    // which hand's trigger drives the zoom gate ("gun" / "offhand" / "either")
    {
        char zh[32] = { 0 };
        if (IniGet("zoom_hand", zh, sizeof(zh)))
            c.zoomHand = (zh[0] == 'o' || zh[0] == 'O') ? 1
                       : (zh[0] == 'e' || zh[0] == 'E') ? 2 : 0;
    }
    // virtual gunstock: the aim line's own One Euro filter (see ApplyStock)
    c.stockCutoff   = CfgD("stock_cutoff", d.stockCutoff);
    c.stockBeta     = CfgD("stock_beta", d.stockBeta);
    c.stockZoomMult = CfgD("stock_zoom_mult", d.stockZoomMult);
    if (c.stockZoomMult < 1.0) c.stockZoomMult = 1.0;

    // ---- two-handed grip ----
    c.twohand     = CfgI("twohand", d.twohand);
    c.twohandGate = CfgI("twohand_gate", d.twohandGate);
    {
        char tb[32] = { 0 };
        if (IniGet("twohand_button", tb, sizeof(tb)))
            c.twohandButton = (tb[0] == 't' || tb[0] == 'T') ? 1 : 0;   // 0 = grip, 1 = trigger
    }
    {
        char gh[32] = { 0 };
        if (IniGet("gun_hand", gh, sizeof(gh)))
            c.gunHand = (gh[0] == 'l' || gh[0] == 'L') ? 0 : 1;      // 0 = left, 1 = right
    }
    {
        char ax[16] = { 0 };
        if (IniGet("aim_axis", ax, sizeof(ax)))
            for (int i = 0; i < 6; i++) if (_stricmp(ax, kAxisNames[i]) == 0) { c.axisIndex = i; break; }
    }
    {
        char hh[32] = { 0 };
        if (IniGet("twohand_hand", hh, sizeof(hh)))
            c.twohandHand = (hh[0] == 'g' || hh[0] == 'G') ? 1 : 0;   // 0 = offhand, 1 = gun hand
    }
    c.twohandMinDist = CfgD("twohand_min_dist", d.twohandMinDist);
    c.twohandMaxDist = CfgD("twohand_max_dist", d.twohandMaxDist);
    c.twohandBlend   = CfgD("twohand_blend", d.twohandBlend);
    if (c.twohandBlend < 0.0) c.twohandBlend = 0.0;
    if (c.twohandBlend > 1.0) c.twohandBlend = 1.0;
    if (c.twohandMinDist < 0.0) c.twohandMinDist = 0.0;
    if (c.twohandMaxDist < c.twohandMinDist) c.twohandMaxDist = c.twohandMinDist;
    // two-hand-only filter profile (0 = fall back to the zoom profile)
    c.thMinCutoff    = CfgD("twohand_min_cutoff", d.thMinCutoff);
    c.thBeta         = CfgD("twohand_beta", d.thBeta);
    c.thMinCutoffRot = CfgD("twohand_min_cutoff_rot", d.thMinCutoffRot);
    c.thBetaRot      = CfgD("twohand_beta_rot", d.thBetaRot);
    c.catchPos       = CfgD("catchup_pos", d.catchPos);
    c.catchRot       = CfgD("catchup_rot", d.catchRot);
    if (c.catchPos < 0.0) c.catchPos = 0.0;
    if (c.catchRot < 0.0) c.catchRot = 0.0;
    // one filter state per calling thread (see FilterState and DefaultCfg for why it is on)
    c.perThread = CfgI("per_thread_filters", d.perThread) != 0 ? 1 : 0;

    // publish atomically: the hook threads snapshot g_cfg under the same lock
    EnterCriticalSection(&g_fcs);
    g_cfg = c;
    LeaveCriticalSection(&g_fcs);
}

// ---------- per-caller smoothing state ----------
// Every filter, the filter clock, the session marker and the jitter meter belong to ONE caller.
// When the game polls from several threads that is fine: they take turns on a shared clock and
// the deltas telescope. But if those threads pass DIFFERENT absTime values, they are asking for
// poses predicted to different horizons - and one shared state then mixes timelines: the pose
// jumps forward for one call and back for the next, which reads as velocity the hand never had
// and opens the filter. With per_thread_filters=1 each calling thread keeps its own state, so
// every filter only ever sees one timeline. That is the default (see DefaultCfg).
// Every field is read and written only while g_fcs is held.
struct FilterState {
    OneEuroVec3   fpos[2];
    OneEuroQuat   frot[2];
    OneEuroVec3   fhead;
    OneEuroVec3   stockLine;                 // virtual stock: the aim line's own low-pass
    bool          stockWasActive = false;
    bool          twoHandActive = false;     // this call engaged the stock (set per call)
    int           bestAxis = -1;             // diagnostic: hand axis closest to the stock line
    double        bestAxisDot = -2.0;
    LARGE_INTEGER lastQpc = {};
    bool          clockValid = false;
    void*         lastSession = nullptr;
    // jitter meter: raw vs filtered right-hand rotation, per call
    float         prevRawQ[4]  = { 0, 0, 0, 1 };
    float         prevFiltQ[4] = { 0, 0, 0, 1 };
    bool          prevQValid = false;
    double        accRawDeg = 0.0, accFiltDeg = 0.0;
    int           accN = 0;
    // timeline sanity: the game interleaves calls from two threads whose absTime values are
    // offset by about one frame, so a SHARED state sees the pose step backwards every second
    // call. Counting those backwards steps is how we prove whether the fix is needed/working.
    double        prevT = 0.0;
    bool          tValid = false;
    int           tBack = 0, tN = 0;
};

static FilterState   g_state;                       // the single shared state (per_thread_filters=0)
#define MAX_THREAD_STATES 8
static FilterState   g_threadState[MAX_THREAD_STATES];
static DWORD         g_threadId[MAX_THREAD_STATES] = { 0 };
static int           g_threadN = 0;                 // slots handed out
static volatile LONG g_threadsSeen = 0;
static CRITICAL_SECTION g_tsscs;                    // guards the registry (init in the worker)

static double        g_freq = 0.0;
static volatile LONG g_calls = 0;
static bool          g_dumped = false;

// The state for THIS call: shared unless per_thread_filters is on, in which case each calling
// thread gets its own slot (created on its first call, and logged with its tid).
// The tid registry is maintained in BOTH modes so the diagnostics stay honest, but in shared
// mode every caller still reads/writes g_state.
static FilterState* GetState(bool perThread) {
    const DWORD tid = GetCurrentThreadId();
    int slot = -1;
    bool isNew = false;
    EnterCriticalSection(&g_tsscs);
    for (int i = 0; i < g_threadN; i++) {
        if (g_threadId[i] == tid) { slot = i; break; }
    }
    if (slot < 0 && g_threadN < MAX_THREAD_STATES) {
        slot = g_threadN++;
        g_threadId[slot] = tid;
        isNew = true;
    }
    LeaveCriticalSection(&g_tsscs);

    if (isNew) {
        InterlockedIncrement(&g_threadsSeen);
        Bl2Log("polling thread seen: tid=%lu (distinct so far: %ld)  per_thread=%d",
               (unsigned long)tid, (long)g_threadsSeen, (int)(perThread ? 1 : 0));
    }
    if (!perThread) return &g_state;
    return (slot >= 0) ? &g_threadState[slot] : &g_state;
}

// ---------- trigger gate ----------
// Input state layout verified against the SDK bindings (ovr-sys / OVR_CAPI.h):
//   f64 TimeInSeconds @0, uint Buttons @8, uint Touches @12, float IndexTrigger[2] @16
//   IndexTrigger is indexed by ovrHand_Left(0)/ovrHand_Right(1), so the RIGHT trigger
//   is IndexTrigger[1] at byte 20. (ovrControllerType_RTouch = 0x02 for the query.)
struct ovrInputStateLite {
    double       TimeInSeconds;      // 0
    unsigned int Buttons;            // 8
    unsigned int Touches;            // 12
    float        IndexTrigger[2];    // 16   (index trigger, indexed by hand)
    float        HandTrigger[2];     // 24   (grip button,  indexed by hand)
};
static_assert(offsetof(ovrInputStateLite, IndexTrigger) == 16, "IndexTrigger offset");
static_assert(offsetof(ovrInputStateLite, HandTrigger) == 24,  "HandTrigger offset");

// The runtime writes its FULL ovrInputState (120+ bytes, version dependent) through the
// pointer we hand it - so the buffer must be generously oversized. Passing a 24-byte
// struct made the runtime scribble past our stack (game died with no error).
struct ovrInputStateBuf {
    ovrInputStateLite f;              // the fields we read, at offset 0
    unsigned char     slack[512];     // absorb everything the runtime writes
};
static_assert(offsetof(ovrInputStateBuf, f) == 0, "head must be at offset 0");

typedef int (*PFN_GetInputState)(void* session, unsigned int controllerType, void* inputState);
static PFN_GetInputState g_getInputState = nullptr;
static void*             g_session = nullptr;
static volatile LONG     g_trigger1000 = 0;      // gun-hand INDEX trigger x1000
static volatile LONG     g_trigOff1000 = 0;      // off-hand INDEX trigger x1000 (zoom_hand = offhand/either)
static volatile LONG     g_pollRcGun = -999;     // last return code of ovr_GetInputState for the gun hand (-999 = never ran)
static volatile LONG     g_grip1000 = 0;         // button-hand GRIP button x1000
static volatile LONG     g_btnTrig1000 = 0;      // button-hand INDEX trigger x1000
static bool              g_dumpedInput = false;

// ---- jitter meter ----
// Measures how much the right-hand ORIENTATION moves per call, raw vs after filtering.
// That turns "feels smoother" into a number we can compare between settings. The counters
// live in FilterState (they belong to one caller, like the filters themselves).

static double QuatAngleDeg(const float* a, const float* b) {
    // Stable for tiny angles: build the relative rotation a * conj(b) and use atan2 on its
    // vector vs scalar part. The naive 2*acos(dot) collapses to float noise near 0 degrees,
    // which made the jitter meter report phantom motion while the hand was still.
    const double aw = a[3], ax = a[0], ay = a[1], az = a[2];
    const double bw = b[3], bx = -b[0], by = -b[1], bz = -b[2];
    const double rw = aw * bw - ax * bx - ay * by - az * bz;
    const double rx = aw * bx + ax * bw + ay * bz - az * by;
    const double ry = aw * by - ax * bz + ay * bw + az * bx;
    const double rz = aw * bz + ax * by - ay * bx + az * bw;
    const double v = sqrt(rx * rx + ry * ry + rz * rz);
    return 2.0 * atan2(v, (rw < 0 ? -rw : rw)) * 180.0 / 3.14159265358979323846;
}

// ---------------- two-handed grip maths ----------------
static void QuatMul(const float* a, const float* b, float* out) {
    double ax=a[0],ay=a[1],az=a[2],aw=a[3], bx=b[0],by=b[1],bz=b[2],bw=b[3];
    out[0]=(float)(aw*bx + ax*bw + ay*bz - az*by);
    out[1]=(float)(aw*by - ax*bz + ay*bw + az*bx);
    out[2]=(float)(aw*bz + ax*by - ay*bx + az*bw);
    out[3]=(float)(aw*bw - ax*bx - ay*by - az*bz);
}
static void QuatNormalizeF(float* q) {
    double l = sqrt((double)q[0]*q[0] + (double)q[1]*q[1] + (double)q[2]*q[2] + (double)q[3]*q[3]);
    if (l > 1e-12) { q[0]/=(float)l; q[1]/=(float)l; q[2]/=(float)l; q[3]/=(float)l; }
}
// rotate a local-space vector into world space
static void QuatRotateVec(const float* q, const float* v, float* out) {
    double tx = 2.0*(q[1]*v[2] - q[2]*v[1]);
    double ty = 2.0*(q[2]*v[0] - q[0]*v[2]);
    double tz = 2.0*(q[0]*v[1] - q[1]*v[0]);
    out[0] = (float)(v[0] + q[3]*tx + (q[1]*tz - q[2]*ty));
    out[1] = (float)(v[1] + q[3]*ty + (q[2]*tx - q[0]*tz));
    out[2] = (float)(v[2] + q[3]*tz + (q[0]*ty - q[1]*tx));
}
// minimal rotation taking unit vector a to unit vector b
static void QuatFromTo(const float* a, const float* b, float* out) {
    double d = (double)a[0]*b[0] + (double)a[1]*b[1] + (double)a[2]*b[2];
    if (d > 0.999999) { out[0]=0; out[1]=0; out[2]=0; out[3]=1; return; }
    if (d < -0.999999) {                       // 180 deg - any perpendicular axis
        float ax[3] = { 1, 0, 0 };
        if (fabs(a[0]) > 0.9) { ax[0]=0; ax[1]=1; ax[2]=0; }
        double cx = a[1]*ax[2]-a[2]*ax[1], cy = a[2]*ax[0]-a[0]*ax[2], cz = a[0]*ax[1]-a[1]*ax[0];
        double l = sqrt(cx*cx+cy*cy+cz*cz);
        out[0]=(float)(cx/l); out[1]=(float)(cy/l); out[2]=(float)(cz/l); out[3]=0; return;
    }
    double cx = (double)a[1]*b[2] - (double)a[2]*b[1];
    double cy = (double)a[2]*b[0] - (double)a[0]*b[2];
    double cz = (double)a[0]*b[1] - (double)a[1]*b[0];
    out[0]=(float)cx; out[1]=(float)cy; out[2]=(float)cz; out[3]=(float)(1.0+d);
    QuatNormalizeF(out);
}
static void SlerpQ(const float* a, const float* b, float t, float* out) {
    double d = (double)a[0]*b[0]+(double)a[1]*b[1]+(double)a[2]*b[2]+(double)a[3]*b[3];
    double bx=b[0], by=b[1], bz=b[2], bw=b[3];
    if (d < 0) { d = -d; bx=-bx; by=-by; bz=-bz; bw=-bw; }
    if (d > 0.9995) {
        out[0]=(float)(a[0]+t*(bx-a[0])); out[1]=(float)(a[1]+t*(by-a[1]));
        out[2]=(float)(a[2]+t*(bz-a[2])); out[3]=(float)(a[3]+t*(bw-a[3]));
    } else {
        double th = acos(d), s = sin(th);
        double w1 = sin((1.0-t)*th)/s, w2 = sin(t*th)/s;
        out[0]=(float)(w1*a[0]+w2*bx); out[1]=(float)(w1*a[1]+w2*by);
        out[2]=(float)(w1*a[2]+w2*bz); out[3]=(float)(w1*a[3]+w2*bw);
    }
    QuatNormalizeF(out);
}

// controller axis (0..1) -> 0..1000, clamped
static LONG AxisTo1000(float v) {
    int x = (int)(v * 1000.0f);
    if (x < 0) x = 0;
    if (x > 1000) x = 1000;
    return x;
}

static void PollTrigger() {
    if (!g_getInputState || !g_session) {
        // diagnostic: say so (rarely) instead of silently never smoothing on the trigger
        static int s_idle = 0;
        if ((s_idle++ % 400) == 0)
            Bl2Log("PollTrigger idle: ovr_GetInputState=%p session=%p  (trigger gate cannot work until both are set)",
                   (void*)g_getInputState, g_session);
        return;
    }
    static ovrInputStateBuf buf;
    const int gun = g_cfg.gunHand;
    // which hand owns the two-hand button: 0 = OFFHAND (default), 1 = the gun hand
    const int btn = (g_cfg.twohandHand == 0) ? (1 - gun) : gun;

    // Query BOTH Touch controllers in ONE call: ovrControllerType_Touch = LTouch | RTouch.
    // Per-hand queries (LTouch or RTouch alone) leave the other [left,right] array element
    // unpopulated on some runtimes, so reading IndexTrigger[gun] after an LTouch/RTouch-only
    // query could read a slot that was never filled.
    static const unsigned int kTouch = 0x03u;   // ovrControllerType_Touch
    memset(&buf, 0, sizeof(buf));

    // OVR_SUCCESS(result) is (result >= 0) - a POSITIVE code is still valid input. Testing
    // "== 0" here silently discarded every successful poll, which left the trigger gate dead
    // and is the real "no smoothing while holding the trigger" bug.
    const int rc = g_getInputState(g_session, kTouch, &buf);
    g_pollRcGun = rc;
    if (rc < 0) {
        // don't leave a previous trigger/grip value latched when polling fails
        g_trigger1000 = 0; g_trigOff1000 = 0; g_grip1000 = 0; g_btnTrig1000 = 0;
        static int s_lastErr = 0;
        if (rc != s_lastErr)
            Bl2Log("ovr_GetInputState failed: %d (trigger gate unavailable)", rc);
        s_lastErr = rc;
        return;
    }

    // 1) index triggers of BOTH hands: the zoom gate reads the gun hand (default), the
    //    offhand, or whichever pulls harder (zoom_hand = gun / offhand / either). This keeps
    //    the trigger bind under user control even when the game's own aim bind sits on the
    //    other controller.
    g_trigger1000 = AxisTo1000(buf.f.IndexTrigger[gun]);
    g_trigOff1000 = AxisTo1000(buf.f.IndexTrigger[1 - gun]);

    // 2) grip + index trigger of the BUTTON hand -> the two-hand gate.
    //    Default is the OFFHAND: on the gun hand the grip is the game's reload bind.
    {
        g_grip1000    = AxisTo1000(buf.f.HandTrigger[btn]);
        g_btnTrig1000 = AxisTo1000(buf.f.IndexTrigger[btn]);
        if (!g_dumpedInput) {
            g_dumpedInput = true;
            Bl2Log("--- input dump: rc=%d gunHand=%s buttonHand=%s | idxTrig[gun]=%.3f idxTrig[btn]=%.3f grip[btn]=%.3f Buttons=0x%X Touches=0x%X ---",
                   rc, gun == 0 ? "left" : "right", btn == 0 ? "left" : "right",
                   buf.f.IndexTrigger[gun], buf.f.IndexTrigger[btn], buf.f.HandTrigger[btn],
                   buf.f.Buttons, buf.f.Touches);
        }
    }
}

static double NowDt(FilterState& F) {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!F.clockValid) {                  // first call on this state: seed, don't emit a bogus jump
        F.lastQpc = now; F.clockValid = true;
        return 1.0 / 90.0;                // neutral seed; with no filter history dt barely matters
    }
    double dt = (double)(now.QuadPart - F.lastQpc.QuadPart) / (g_freq > 0 ? g_freq : 1.0);
    F.lastQpc = now;
    if (dt < 1e-4) dt = 1e-4;
    if (dt > 0.10) dt = 0.10;
    return dt;
}
static void ResetFilters(FilterState& F) {
    for (int h = 0; h < 2; h++) { F.fpos[h].reset(); F.frot[h].reset(); }
    F.fhead.reset();
    F.stockLine.reset();
    F.stockWasActive = false;
    F.prevQValid = false;                 // the jitter meter must not bridge a session change
}

// ---------------- virtual gunstock ----------------
// The aim is the line between the hands - but the line is now computed from the FILTERED
// hand positions (after the normal One Euro hand filters) and then passes through its OWN
// One Euro low-pass (stock_cutoff / stock_beta) before it is applied. So the hand-motion
// smoothing is the base of everything, and the stock adds inertia on top of it: a quick
// movement of the main hand only *leans* the aim instead of snapping it, like a real stock
// braced against the shoulder. Pulling the trigger divides the stock cutoff by
// stock_zoom_mult (floored at 1 Hz - never sub-1 Hz, that is the multi-second float),
// which is the zoom/aim-down-sights feel. Positions are NEVER touched, so the hands stay
// free to slide along the grip.
// engagement check only - runs on the raw tracking state, before the filters
static bool StockActive(const ovrTrackingState* st, const Cfg& cfg) {
    const int gun = cfg.gunHand, off = 1 - gun;
    if (!(st->HandStatusFlags[gun] & STATUS_POSITION_TRACKED)) return false;
    if (!(st->HandStatusFlags[off] & STATUS_POSITION_TRACKED)) return false;
    const ovrPoseStatef* pg = &st->HandPoses[gun];
    const ovrPoseStatef* po = &st->HandPoses[off];
    const double dx = (double)po->ThePose.Position.x - pg->ThePose.Position.x;
    const double dy = (double)po->ThePose.Position.y - pg->ThePose.Position.y;
    const double dz = (double)po->ThePose.Position.z - pg->ThePose.Position.z;
    const double len = sqrt(dx*dx + dy*dy + dz*dz);
    return len >= cfg.twohandMinDist && len <= cfg.twohandMaxDist;
}

// the solve - runs AFTER the hand filters, inside g_fcs
static void ApplyStock(ovrTrackingState* st, double dt, bool gateHeld, const Cfg& cfg, FilterState& F) {
    const int gun = cfg.gunHand, off = 1 - gun;
    ovrPoseStatef*       pg = &st->HandPoses[gun];
    const ovrPoseStatef* po = &st->HandPoses[off];

    float d[3] = { po->ThePose.Position.x - pg->ThePose.Position.x,
                   po->ThePose.Position.y - pg->ThePose.Position.y,
                   po->ThePose.Position.z - pg->ThePose.Position.z };
    double len = sqrt((double)d[0]*d[0] + (double)d[1]*d[1] + (double)d[2]*d[2]);
    if (len < 1e-6) return;
    float aim[3] = { (float)(d[0]/len), (float)(d[1]/len), (float)(d[2]/len) };

    // the stock's own smoothing (its "weight"). The trigger makes it heavier; the 1 Hz
    // floor keeps it out of the multi-second-float territory.
    double sc = cfg.stockCutoff, sb = cfg.stockBeta;
    if (gateHeld) { sc /= cfg.stockZoomMult; sb /= cfg.stockZoomMult; }
    if (sc < 1.0) sc = 1.0;
    if (sb < 0.0) sb = 0.0;
    float fDes[3];
    F.stockLine.step(aim, dt, sc, sb, cfg.derivCutoff, 0.0, nullptr, fDes);
    double ol = sqrt((double)fDes[0]*fDes[0] + (double)fDes[1]*fDes[1] + (double)fDes[2]*fDes[2]);
    if (ol < 1e-6) return;
    fDes[0] = (float)(fDes[0]/ol); fDes[1] = (float)(fDes[1]/ol); fDes[2] = (float)(fDes[2]/ol);

    float qg[4] = { pg->ThePose.Orientation.x, pg->ThePose.Orientation.y,
                    pg->ThePose.Orientation.z, pg->ThePose.Orientation.w };
    float fCur[3];
    QuatRotateVec(qg, kAxes[cfg.axisIndex], fCur);
    double fl = sqrt((double)fCur[0]*fCur[0] + (double)fCur[1]*fCur[1] + (double)fCur[2]*fCur[2]);
    if (fl < 1e-6) return;
    fCur[0] /= (float)fl; fCur[1] /= (float)fl; fCur[2] /= (float)fl;

    float qd[4], qNew[4];
    QuatFromTo(fCur, fDes, qd);
    QuatMul(qd, qg, qNew);                       // world-space delta applied on the left
    if (cfg.twohandBlend < 1.0) {
        float qb[4];
        SlerpQ(qg, qNew, (float)cfg.twohandBlend, qb);
        qNew[0]=qb[0]; qNew[1]=qb[1]; qNew[2]=qb[2]; qNew[3]=qb[3];
    }
    QuatNormalizeF(qNew);
    pg->ThePose.Orientation.x = qNew[0];
    pg->ThePose.Orientation.y = qNew[1];
    pg->ThePose.Orientation.z = qNew[2];
    pg->ThePose.Orientation.w = qNew[3];

    // diagnostic: which hand-local axis lines up best with the (smoothed) stock line?
    // (hold the gun on a target, then read the log - the best axis is the barrel)
    F.bestAxisDot = -2.0;
    for (int i = 0; i < 6; i++) {
        float v[3];
        QuatRotateVec(qg, kAxes[i], v);
        double dot = (double)v[0]*fDes[0] + (double)v[1]*fDes[1] + (double)v[2]*fDes[2];
        if (dot > F.bestAxisDot) { F.bestAxisDot = dot; F.bestAxis = i; }
    }
}

// ---------- the hook ----------
// The original is:  ovrTrackingState ovr_GetTrackingState(ovrSession, double, ovrBool)
// A 312-byte struct is returned through a hidden pointer, so the real ABI is:
//   rcx = return buffer, rdx = session, xmm0 = absTime, r8 = latencyMarker
// and MSVC ALSO returns that buffer pointer in RAX. Our detour must do the same,
// otherwise the caller reads a garbage pointer out of RAX and dies with a fatal
// error full of tiny addresses (0x4, 0x20, 0xfffffff8...).
// Using the explicit-retbuf form means the ABI does NOT depend on our struct size;
// we only need the field offsets right (verified against the SDK bindings).
typedef void* (*PFN_GetTrackingState)(void* retbuf, void* session, double absTime, unsigned char latencyMarker);
static PFN_GetTrackingState g_tramp = nullptr;

static const LONG kLogEveryNCalls = 120;   // periodic log lines: one per this many hook calls

// What the controller buttons ask for on this call (read from the values PollTrigger latched).
struct Gates {
    double trig, trigGun, trigOff, grip;
    bool   gateHeld;       // zoom trigger held and the trigger gate is on
    bool   twoHandHeld;    // the two-hand button is held
    bool   doSmooth;       // hand smoothing runs on this call
    double mult, multRot;  // zoom multipliers (1 = not zoomed)
};

static Gates ReadGates(const Cfg& cfg) {
    Gates g;
    g.trigGun = (double)g_trigger1000 / 1000.0;
    g.trigOff = (double)g_trigOff1000 / 1000.0;
    g.trig    = (cfg.zoomHand == 1) ? g.trigOff
              : (cfg.zoomHand == 2) ? (g.trigGun > g.trigOff ? g.trigGun : g.trigOff)
              : g.trigGun;
    g.grip    = (double)g_grip1000 / 1000.0;
    const bool trigHeld = (g.trig >= cfg.triggerThreshold);
    const bool gripHeld = (g.grip >= cfg.triggerThreshold);
    // The trigger is the game's zoom/aim bind. While it is held we divide the filter cutoff
    // by zoom_mult, so smoothing gets that many times stronger - exactly what a sniper wants
    // when scoped in, with normal 1:1 feel the rest of the time.
    g.gateHeld = (cfg.triggerGate != 0) && trigHeld;
    // two-hand mode's button lives on the OFFHAND by default (on the gun hand the grip is the
    // game's reload bind).
    const double btnTrig = (double)g_btnTrig1000 / 1000.0;
    g.twoHandHeld = cfg.twohandButton ? (btnTrig >= cfg.triggerThreshold) : gripHeld;
    g.doSmooth = cfg.enabled && cfg.smoothHands && (cfg.triggerGate != 2 || g.gateHeld);
    g.mult     = g.gateHeld ? cfg.zoomMult : 1.0;
    // rotation gets its own multiplier: for sniping it is the angular jitter that hurts,
    // because a tiny angle becomes a big miss at distance.
    g.multRot  = g.gateHeld ? (cfg.zoomMultRot > 0 ? cfg.zoomMultRot : cfg.zoomMult) : 1.0;
    return g;
}

// one line each time the trigger gate flips, with the poll result code
static void LogGateChange(const Gates& g, const Cfg& cfg) {
    static int s_prevGate = -1;
    const int gnow = g.gateHeld ? 1 : 0;
    if (!cfg.log || gnow == s_prevGate) return;
    s_prevGate = gnow;
    Bl2Log("trigger gate -> %s  trig=%.3f (gun %.3f / off %.3f, hand=%s, threshold %.2f)  poll_rc=%ld  gun_hand=%s  zoom x%.1f/%.1f",
           gnow ? "HELD" : "released", g.trig, g.trigGun, g.trigOff,
           cfg.zoomHand == 0 ? "gun" : cfg.zoomHand == 1 ? "offhand" : "either",
           cfg.triggerThreshold, (long)g_pollRcGun,
           cfg.gunHand == 0 ? "left" : "right", g.mult, g.multRot);
}

// The hand-filter settings for this call.
struct HandProfile { double minCut, beta, minCutRot, betaRot, catchPos, catchRot; };

static HandProfile PickHandProfile(const Cfg& cfg, const Gates& g, bool twoHandActive) {
    HandProfile p;
    // Smoothing is the base of everything: two-hand mode uses the SAME base/zoom profile
    // for the hands (the stock line has its own filter in ApplyStock). The th* keys are an
    // optional hand-filter override while two-handing; 0 = fall back.
    if (twoHandActive && cfg.thMinCutoffRot > 0.0) {
        p.minCut = cfg.thMinCutoff;    p.beta = cfg.thBeta;
        p.minCutRot = cfg.thMinCutoffRot; p.betaRot = cfg.thBetaRot;
    } else {
        p.minCut = cfg.minCutoff / g.mult;       p.beta = cfg.beta / g.mult;
        p.minCutRot = cfg.minCutoffRot / g.multRot; p.betaRot = cfg.betaRot / g.multRot;
    }
    // catch-up reduces lag by OPENING the filter - which is exactly what you do not want while
    // aiming down sights. Measured with tools/catchup_demo.cpp: sweeping at 60 deg/s with the
    // trigger held, catchup 150 pushed the effective cutoff from 0.4 Hz to 5.2 Hz, i.e. tremor
    // pass-through went from ~10% to ~60%. So catch-up applies only when the trigger is NOT held.
    p.catchPos = g.gateHeld ? 0.0 : cfg.catchPos;
    p.catchRot = g.gateHeld ? 0.0 : cfg.catchRot;
    return p;
}

// Filters both hands in place and feeds the right-hand jitter meter.
static void SmoothHands(ovrTrackingState* st, FilterState& F, const HandProfile& p,
                        const Cfg& cfg, double dt) {
    for (int h = 0; h < 2; h++) {
        F.fpos[h].catchup = p.catchPos;
        F.frot[h].catchup = p.catchRot;
        ovrPoseStatef* ps = &st->HandPoses[h];
        if (!(st->HandStatusFlags[h] & STATUS_POSITION_TRACKED)) {
            F.fpos[h].reset(); F.frot[h].reset();
            continue;
        }
        float pos[3] = { ps->ThePose.Position.x,    ps->ThePose.Position.y,    ps->ThePose.Position.z };
        float vel[3] = { ps->LinearVelocity.x,      ps->LinearVelocity.y,      ps->LinearVelocity.z };
        float q[4]   = { ps->ThePose.Orientation.x, ps->ThePose.Orientation.y,
                         ps->ThePose.Orientation.z, ps->ThePose.Orientation.w };
        float op[3], oq[4];
        F.fpos[h].step(pos, dt, p.minCut, p.beta, cfg.derivCutoff, cfg.predictMs / 1000.0, vel, op);
        F.frot[h].step(q, dt, p.minCutRot, p.betaRot, cfg.derivCutoff, oq);

        if (h == HAND_RIGHT) {          // rotation noise: raw vs filtered
            if (F.prevQValid) {
                F.accRawDeg  += QuatAngleDeg(q,  F.prevRawQ);
                F.accFiltDeg += QuatAngleDeg(oq, F.prevFiltQ);
                F.accN++;
            }
            memcpy(F.prevRawQ,  q,  sizeof(F.prevRawQ));
            memcpy(F.prevFiltQ, oq, sizeof(F.prevFiltQ));
            F.prevQValid = true;
        }

        ps->ThePose.Position.x = op[0]; ps->ThePose.Position.y = op[1]; ps->ThePose.Position.z = op[2];
        ps->ThePose.Orientation.x = oq[0]; ps->ThePose.Orientation.y = oq[1];
        ps->ThePose.Orientation.z = oq[2]; ps->ThePose.Orientation.w = oq[3];
    }
}

// virtual gunstock: the aim comes from the FILTERED hands, then the line itself is
// low-passed once more (stock_cutoff) - a quick main-hand movement only leans the aim.
static void UpdateStock(ovrTrackingState* st, FilterState& F, const Gates& g,
                        const Cfg& cfg, double dt) {
    if (F.twoHandActive) {
        ApplyStock(st, dt, g.gateHeld, cfg, F);
        F.stockWasActive = true;
    } else if (F.stockWasActive) {
        F.stockLine.reset();          // re-engaging the stock must not sweep across
        F.stockWasActive = false;
    }
}

static void SmoothHead(ovrTrackingState* st, FilterState& F, const Cfg& cfg, double dt) {
    if (!(st->StatusFlags & STATUS_POSITION_TRACKED)) { F.fhead.reset(); return; }
    float p[3] = { st->HeadPose.ThePose.Position.x, st->HeadPose.ThePose.Position.y, st->HeadPose.ThePose.Position.z };
    float op[3];
    F.fhead.step(p, dt, cfg.minCutoff, cfg.beta, cfg.derivCutoff, 0.0, nullptr, op);
    st->HeadPose.ThePose.Position.x = op[0];
    st->HeadPose.ThePose.Position.y = op[1];
    st->HeadPose.ThePose.Position.z = op[2];
}

static void LogCall(const ovrTrackingState* st, const FilterState& F, const Gates& g,
                    const HandProfile& p, LONG c, double dt, double absTime) {
    Bl2Log("#%ld dt=%.4f t=%.4f tid=%lu flags=%u hf=%u/%u trig=%.2f grip=%.2f x%.0f/%.0f prof=%.2f/%.2f/%.2f/%.2f on=%d 2h=%d head=(%.3f %.3f %.3f) L=(%.3f %.3f %.3f) R=(%.3f %.3f %.3f) Rq=(%.3f %.3f %.3f %.3f)",
        c, dt, absTime, (unsigned long)GetCurrentThreadId(), st->StatusFlags, st->HandStatusFlags[0], st->HandStatusFlags[1],
        g.trig, g.grip, g.mult, g.multRot, p.minCut, p.beta, p.minCutRot, p.betaRot, (int)g.doSmooth, (int)F.twoHandActive,
        st->HeadPose.ThePose.Position.x, st->HeadPose.ThePose.Position.y, st->HeadPose.ThePose.Position.z,
        st->HandPoses[0].ThePose.Position.x, st->HandPoses[0].ThePose.Position.y, st->HandPoses[0].ThePose.Position.z,
        st->HandPoses[1].ThePose.Position.x, st->HandPoses[1].ThePose.Position.y, st->HandPoses[1].ThePose.Position.z,
        st->HandPoses[1].ThePose.Orientation.x, st->HandPoses[1].ThePose.Orientation.y,
        st->HandPoses[1].ThePose.Orientation.z, st->HandPoses[1].ThePose.Orientation.w);
}

// Periodic jitter report: how much the right-hand rotation actually moved per call,
// before vs after our filter. This is the number that says whether it got smoother.
static void LogAndResetJitter(FilterState& F, const Cfg& cfg) {
    if (F.accN <= 0) return;
    Bl2Log("jitter R-rot: raw %.4f deg/call -> filtered %.4f deg/call  (%.1fx smoother, %d samples)  |  threads=%ld  per_thread=%d  t-backwards=%d/%d",
           F.accRawDeg / F.accN, F.accFiltDeg / F.accN,
           (F.accFiltDeg > 1e-9 ? F.accRawDeg / F.accFiltDeg : 0.0), F.accN,
           (long)g_threadsSeen, cfg.perThread, F.tBack, F.tN);
    F.accRawDeg = 0.0; F.accFiltDeg = 0.0; F.accN = 0;
    F.tBack = 0; F.tN = 0;
}

// Two-hand status + the axis calibration hint.
static void LogTwoHand(const FilterState& F, const Gates& g, const Cfg& cfg) {
    Bl2Log("twohand: ACTIVE  gun_hand=%s  using axis %s  stock=%.2f Hz%s  |  best-matching axis=%s (%.3f) <- if this is not the axis above, change aim_axis",
           cfg.gunHand == 0 ? "left" : "right", kAxisNames[cfg.axisIndex],
           (g.gateHeld ? cfg.stockCutoff / cfg.stockZoomMult : cfg.stockCutoff),
           g.gateHeld ? " (trigger: heavier stock)" : "",
           F.bestAxis >= 0 ? kAxisNames[F.bestAxis] : "?", F.bestAxisDot);
}

// Once tracking is actually live, dump the raw buffer as floats exactly once.
// This is how we CONFIRM (or repair) the field offsets from real data instead of
// trusting the header: the head position should read about y ~ 1.6 metres, and
// the hands should sit within an arm's reach of it.
static void DumpRawLayoutOnce(const ovrTrackingState* st) {
    if (g_dumped || st->StatusFlags == 0) return;
    g_dumped = true;
    const float* raw = (const float*)st;
    Bl2Log("--- RAW layout dump (80 floats / 320 bytes of the tracking state) ---");
    for (int i = 0; i < 10; i++) {
        int o = i * 8;
        Bl2Log("raw[%3d] %9.4f %9.4f %9.4f %9.4f %9.4f %9.4f %9.4f %9.4f", o,
               raw[o + 0], raw[o + 1], raw[o + 2], raw[o + 3],
               raw[o + 4], raw[o + 5], raw[o + 6], raw[o + 7]);
    }
    Bl2Log("--- end raw dump (offset 0 should be head orientation.x) ---");
}

static void* Hook_GetTrackingState(void* retbuf, void* session, double absTime, unsigned char latencyMarker) {
    if (!retbuf) return nullptr;
    g_tramp(retbuf, session, absTime, latencyMarker);   // run the real function first

    ovrTrackingState* st = (ovrTrackingState*)retbuf;
    const LONG c = InterlockedIncrement(&g_calls);
    if (!g_session && session) g_session = session;     // the polling thread does the rest

    // The hook is called from more than one game thread, and LoadCfg() on our worker thread
    // rewrites g_cfg every ~2 s. So the whole body runs under g_fcs: every FilterState field,
    // the config, and the once-only diagnostics are only touched with the lock held.
    // F is this caller's filter state (one per thread by default, see DefaultCfg).
    EnterCriticalSection(&g_fcs);
    const Cfg cfg = g_cfg;
    FilterState* F = GetState(cfg.perThread != 0);
    if (session != F->lastSession) { F->lastSession = session; ResetFilters(*F); }
    const double dt = NowDt(*F);
    // count samples whose absTime is EARLIER than the previous one on this state: with a
    // shared state that happens on ~half of all calls (two threads, offset by one frame),
    // and it is what poisons the velocity estimate. Should go to ~0 with per-thread state.
    if (F->tValid) { F->tN++; if (absTime < F->prevT - 1e-6) F->tBack++; }
    F->prevT = absTime; F->tValid = true;

    const Gates g = ReadGates(cfg);
    LogGateChange(g, cfg);
    // The stock engagement check runs on the RAW data so the filter profile can react this
    // call; the solve itself runs on the FILTERED hands (smoothing is the base).
    F->twoHandActive = cfg.twohand && (cfg.twohandGate == 0 || g.twoHandHeld) && StockActive(st, cfg);
    const HandProfile prof = PickHandProfile(cfg, g, F->twoHandActive);

    if (g.doSmooth) {
        SmoothHands(st, *F, prof, cfg, dt);
    } else {
        // not smoothing right now - drop filter history so re-engaging doesn't snap
        for (int h = 0; h < 2; h++) { F->fpos[h].reset(); F->frot[h].reset(); }
    }
    UpdateStock(st, *F, g, cfg, dt);
    if (cfg.enabled && cfg.smoothHead) SmoothHead(st, *F, cfg, dt);

    if (cfg.log && (c <= cfg.logFrames || (c % kLogEveryNCalls) == 0)) LogCall(st, *F, g, prof, c, dt, absTime);
    if ((c % kLogEveryNCalls) == 0) {
        LogAndResetJitter(*F, cfg);
        if (F->twoHandActive) LogTwoHand(*F, g, cfg);
    }
    DumpRawLayoutOnce(st);
    LeaveCriticalSection(&g_fcs);
    return retbuf;
}
static HMODULE FindVdRuntime() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    HMODULE found = nullptr;
    MODULEENTRY32 me; me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            if (strstr(me.szModule, "LibOVRRT64") || strstr(me.szModule, "LibOVRRT")) {
                Bl2Log("found Oculus runtime module: %s (%p)", me.szModule, (void*)me.hModule);
                found = me.hModule;
                break;
            }
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);
    return found;
}
// ---------- install the inline hook (MinHook) ----------
// MinHook (per its documented API: MH_Initialize -> MH_CreateHook -> MH_EnableHook)
// reads the prologue itself, builds the trampoline, and hands the original back
// through ppOriginal - so nothing about the target's prologue is hard-coded here.
static const char* MhName(MH_STATUS s) {
    switch (s) {
        case MH_OK: return "MH_OK";
        case MH_ERROR_ALREADY_INITIALIZED: return "ALREADY_INITIALIZED";
        case MH_ERROR_NOT_INITIALIZED: return "NOT_INITIALIZED";
        case MH_ERROR_ALREADY_CREATED: return "ALREADY_CREATED";
        case MH_ERROR_NOT_CREATED: return "NOT_CREATED";
        case MH_ERROR_ENABLED: return "ENABLED";
        case MH_ERROR_DISABLED: return "DISABLED";
        case MH_ERROR_NOT_EXECUTABLE: return "NOT_EXECUTABLE";
        case MH_ERROR_UNSUPPORTED_FUNCTION: return "UNSUPPORTED_FUNCTION";
        case MH_ERROR_MEMORY_ALLOC: return "MEMORY_ALLOC";
        case MH_ERROR_MEMORY_PROTECT: return "MEMORY_PROTECT";
        case MH_ERROR_MODULE_NOT_FOUND: return "MODULE_NOT_FOUND";
        case MH_ERROR_FUNCTION_NOT_FOUND: return "FUNCTION_NOT_FOUND";
        default: return "UNKNOWN";
    }
}

static bool InstallHook(void* target) {
    MH_STATUS s = MH_Initialize();
    if (s != MH_OK && s != MH_ERROR_ALREADY_INITIALIZED) {
        Bl2Log("MH_Initialize failed: %s", MhName(s));
        return false;
    }

    s = MH_CreateHook(target, (LPVOID)&Hook_GetTrackingState, (LPVOID*)&g_tramp);
    if (s != MH_OK) { Bl2Log("MH_CreateHook failed: %s", MhName(s)); return false; }

    s = MH_EnableHook(target);
    if (s != MH_OK) { Bl2Log("MH_EnableHook failed: %s", MhName(s)); return false; }

    Bl2Log("HOOKED ovr_GetTrackingState  target=%p  trampoline=%p  detour=%p",
           target, (void*)g_tramp, (void*)&Hook_GetTrackingState);
    return true;
}

void InstallOvrHookThread() {
    InitializeCriticalSection(&g_fcs);
    InitializeCriticalSection(&g_tsscs);          // per-thread filter-state registry
    { LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_freq = (double)f.QuadPart; }
    { LARGE_INTEGER t; QueryPerformanceCounter(&t);   // seed the shared state's clock
      g_state.lastQpc = t; g_state.clockValid = true; }

    HMODULE self = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCSTR)&InstallOvrHookThread, &self);
    GetModuleFileNameA(self, g_ini, MAX_PATH);
    { char* s = strrchr(g_ini, '\\'); if (s) s[1] = 0; }
    strncat_s(g_ini, MAX_PATH, "bl2vr_grip.ini", _TRUNCATE);
    LoadCfg();

    Bl2Log("--- waiting for Virtual Desktop's Oculus runtime (ini: %s) ---", g_ini);
    static const int   kRuntimeWaitTries   = 120;   // x kRuntimeWaitSleepMs = up to 60 s
    static const DWORD kRuntimeWaitSleepMs = 500;
    for (int tries = 0; tries < kRuntimeWaitTries && !g_tramp; tries++) {
        HMODULE vd = FindVdRuntime();
        if (vd) {
            void* fn = (void*)GetProcAddress(vd, "ovr_GetTrackingState");
            g_getInputState = (PFN_GetInputState)GetProcAddress(vd, "ovr_GetInputState");
            Bl2Log("resolved ovr_GetInputState = %p", (void*)g_getInputState);
            if (fn) {
                LoadCfg();
                Bl2Log("target: enabled=%d hands=%d head=%d minCutoff=%.2f beta=%.2f rot=%.2f/%.2f",
                       g_cfg.enabled, g_cfg.smoothHands, g_cfg.smoothHead,
                       g_cfg.minCutoff, g_cfg.beta, g_cfg.minCutoffRot, g_cfg.betaRot);
                InstallHook(fn);
                break;
            }
            Bl2Log("runtime module found but ovr_GetTrackingState is missing");
        }
        Sleep(kRuntimeWaitSleepMs);
    }
    if (!g_tramp) Bl2Log("gave up waiting for the Oculus runtime");

    // Keep the ini hot, and poll the trigger from OUR OWN thread - never from inside the game's
    // ovr_GetTrackingState call (calling back into the runtime re-entrantly is asking for trouble).
    static const DWORD kPollSleepMs        = 15;
    static const int   kPollsPerIniReload  = 133;   // x kPollSleepMs = ~2 s
    int tick = 0;
    for (;;) {
        Sleep(kPollSleepMs);
        PollTrigger();
        if (++tick >= kPollsPerIniReload) { tick = 0; LoadCfg(); }
    }
}
