// Garage eXtender - Android port (ALL STAGES, UNTESTED)
// Original PC plugin by LINK/2012. This is a PSDK rewrite for personal use, not a line-by-line port.
//
//  Stage 1  extra garages (own list, unlimited) from IPL "grge" lines (14 fields) or any .dat file in the GarageExtender folder,
//           door objects moved by our hook on CObject::ProcessGarageDoorBehaviour
//  Stage 2  script opcodes (0219 021B 021C 0299 02B9 02FA 0329 0360 0361 03B0 03B1 03BB 03DA 057A)
//  Stage 3  save/load sidecar file (stored cars, script-created garages)
//  Stage 4  garage types: hideout, parking, impound, respray, bomb shops, tuning (door only),
//           burglary (script door), open/close
//
// Everything here was written without a compiler or a device. Check logcat tag "GarageExtender".

#include <mod/amlmod.h>
#include <mod/logger.h>
#include "isautils.h"

#include <aml-psdk/game_sa/Events.h>
#include <aml-psdk/game_sa/engine/Garages.h>
#include <aml-psdk/game_sa/engine/RunningScript.h>
#include <aml-psdk/game_sa/engine/GenericGameStorage.h>
#include <aml-psdk/game_sa/engine/World.h>
#include <aml-psdk/game_sa/engine/Streaming.h>
#include <aml-psdk/game_sa/entity/PlayerPed.h>
#include <aml-psdk/game_sa/entity/Vehicle.h>
#include <aml-psdk/game_sa/entity/Object.h>
#include <aml-psdk/game_sa/entity/Camera.h>
#include <aml-psdk/renderware/RwObject.h>
#include <aml-psdk/renderware/RwFrame.h>
#include <aml-psdk/game_sa/other/Pools.h>
#include <aml-psdk/game_sa/utils/PoolUtils.h>
#include <aml-psdk/game_sa/base/Timer.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <sys/stat.h>
#include <strings.h>
#include <vector>
#include <map>
#include <string>
#include <algorithm>
#include <dirent.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>

MYMOD(net.personal.garageextender, GarageExtender, 1.0, Link2012 (PSDK port))

// ---------------------------------------------------------------------------------------------
// Own logger: <android data path>/GarageExtender/GarageExtender.log
//  - file is TRUNCATED at every launch, so logs never stack up between sessions
//  - every line is flushed and fsync'd immediately, so nothing is lost if the game crashes
//  - lines are also copied to logcat (tag "GarageExtender")
// ---------------------------------------------------------------------------------------------
static FILE* g_LogFile = NULL;

static void LogInit()
{
    char dir[512], path[640];
    snprintf(dir, sizeof(dir), "%s/GarageExtender", aml->GetAndroidDataPath());
    mkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/GarageExtender.log", dir);
    g_LogFile = fopen(path, "w"); // "w" = start fresh every launch
    if(g_LogFile)
    {
        fprintf(g_LogFile, "GarageExtender log (new file each launch)\n");
        fflush(g_LogFile); fsync(fileno(g_LogFile));
    }
    else logger->Error("Could not open log file %s (logcat only)", path);
}

static void LogWrite(bool isError, const char* fmt, va_list ap)
{
    char msg[1024];
    vsnprintf(msg, sizeof(msg), fmt, ap);

    if(g_LogFile)
    {
        time_t t = time(NULL); struct tm tmv; localtime_r(&t, &tmv);
        fprintf(g_LogFile, "[%02d:%02d:%02d] %s %s\n", tmv.tm_hour, tmv.tm_min, tmv.tm_sec, isError ? "ERROR" : "INFO ", msg);
        fflush(g_LogFile);
        fsync(fileno(g_LogFile));
    }
    if(isError) logger->Error("%s", msg); else logger->Info("%s", msg);
}

static void LogInfo(const char* fmt, ...)  { va_list ap; va_start(ap, fmt); LogWrite(false, fmt, ap); va_end(ap); }
static void LogError(const char* fmt, ...) { va_list ap; va_start(ap, fmt); LogWrite(true,  fmt, ap); va_end(ap); }

// Set true to also take over *vanilla-type* script garages (0219 with positive type), like the PC mod does.
// Default false: vanilla garages keep using the game's own, well-tested code.
static const bool kTakeOverVanillaScriptGarages = false;
static const int  kVanillaGarageSlots = 50;
// Doors also open for the player on foot when this close (metres). Vanilla hideouts only open for cars;
// set kFootOpenRange to 0.0f to get that behaviour back.
static const float kFootOpenRange = 3.5f;
// A stored car that the game refuses to recreate is retried this many times (every ~2 s), then left alone.
static const int kMaxRestoreAttempts = 5;
// Hideout/parking cars are NEVER deleted by this mod. They stay in the world. A backup record of the parked cars is
// kept (and written to the save file). When the player comes within kCarRestoreDist of a garage whose backup lists a car
// that is missing from the world (after loading a save, respawning, or if the game cleaned it up), it is recreated.
static const float kCarRestoreDist = 35.0f;  // "near"
static const float kCarFarDist     = 45.0f;  // back to "far" (hysteresis, so the state does not flicker)

// ---------------------------------------------------------------------------------------------
// Types / constants (numbers follow the PC mod)
// ---------------------------------------------------------------------------------------------
enum eGrgxGarageType
{
    GRGX_NULL = 0, GRGX_SCRIPT = 1, GRGX_HIDEOUT = 3, GRGX_PARKING = 4, GRGX_IMPOUND = 5,
    GRGX_RESPRAY = 6, GRGX_BOMB1 = 7, GRGX_BOMB2 = 8, GRGX_BOMB3 = 9, GRGX_BURGLARY = 10,
    GRGX_WHEELARCH = 11, GRGX_LOCOLOW = 12, GRGX_TRANSFENDER = 13, GRGX_ANYTUNING = 14,
    GRGX_OPENCLOSE = 15,
};
enum eDoorStyle { DS_OPENS_UP = 1, DS_ROTATES = 2, DS_GOES_IN = 4, DS_OPENS_SLOW = 8, DS_TO_SIDE = 16 };
// Door states: numbering copied from PC, NOT verified on ARM
enum eGrgxDoorState { GD_CLOSED = 0, GD_OPEN = 1, GD_CLOSING = 2, GD_OPENING = 3 };

enum eGrgxCommand
{
    CMD_DESTROY = -10001, CMD_IS_BY_SCRIPT = -10002, CMD_CAN_STORE = -10003, CMD_PLAYER_ENTIRELY_INSIDE = -10004,
    CMD_ANY_CAR_BLOCKING = -10005, CMD_REMOVE_BLOCKING_NOT_INSIDE = -10006, CMD_PUSH_OUT = -10007,
    CMD_PUSH_OUT_BUT_TARGET = -10008, CMD_ANYTHING_TOUCHING = -10009, CMD_ANY_CAR_TOUCHING = -10010,
    CMD_ANY_PED_TOUCHING = -10011, CMD_ANY_CAR_TOUCHING_BUT_TARGET = -10012, CMD_ANY_PED_TOUCHING_BUT_PLAYER = -10013,
    CMD_STATIC_PLAYER_CAR_INSIDE = -10014, CMD_IS_HIDEOUT = -10015, CMD_CLEAR_STORED = -10016,
    CMD_TIDY_UP = -10017, CMD_TIDY_UP_CLOSE = -10018, CMD_STYLE_UP = -10019, CMD_STYLE_ROTATE = -10020,
    CMD_STYLE_GOES_IN = -10021, CMD_STYLE_SLOW = -10022, CMD_STYLE_TOSIDE = -10023, CMD_EXISTS = -10024,
    CMD_DEPENDS_ON_THREAD = -10025, CMD_DONT_SAVE = -10026,
};

struct ExtGarage
{
    CGarage* g;
    int      gtype;
    unsigned style;
    int      maxCars;
    bool     byScript;
    bool     dontSave;
    bool     dependsOnThread;      // stored only (not enforced)
    bool     cameraFollows;
    float    geom[8];              // x1 y1 z1 fx fy x2 y2 z2 (for re-creating on load)
    int      iplFlags;
    CVehicle* target;
    bool     dropped;
    bool     resprayHappened;
    bool     armed;                // respray/bomb: ready to take the next car
    unsigned timer;
    bool     hasCarsOut;           // stored cars currently spawned in the world
    bool     pendingRestore;       // restore after load, as soon as the world is ready
    unsigned restoreRetryFrame;    // retry deferred vehicle restoration without losing saved data
    int      restoreAttempts;      // failed restore rounds so far (capped, see kMaxRestoreAttempts)
    bool     warned;
    bool     nearNow;              // player is within kCarRestoreDist (until farther than kCarFarDist)
    bool     restoreDone;          // missing cars were already dealt with during this "near" visit
    bool     refreshAllowed;       // backup may be refreshed from the world (false after a failed restore)
    unsigned nextCarCheck;         // throttle
    std::vector<CStoredCar> stored; // backup record of the cars that belong in this garage
};

static std::vector<ExtGarage*> g_Garages;
static bool g_bFileLoaded = false;
static unsigned g_DoorHookCalls = 0, g_DoorHookClaimed = 0; // diagnostics
static void LoadGarageFiles();
static void EnsureFilesLoaded() { if(!g_bFileLoaded) { g_bFileLoaded = true; LoadGarageFiles(); } }
static unsigned g_lastGameFrame = 0;
static ISAUtils* g_SAUtils = NULL;

typedef void (*VoidThis_t)(void*);
static VoidThis_t g_NativeCtor = NULL;
static VoidThis_t g_NativeVehDelete = NULL;

// ---------------------------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------------------------
static inline float Clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }

static bool CanStore(int t) { return t == GRGX_HIDEOUT || t == GRGX_PARKING || t == GRGX_IMPOUND; }
static bool IsParking(const ExtGarage* e) { return e->gtype == GRGX_PARKING; }
static bool IsStoreAndHide(const ExtGarage* e) { return e->gtype == GRGX_HIDEOUT || e->gtype == GRGX_IMPOUND; }
static bool IsOpenByDefault(int t) { return t == GRGX_RESPRAY || t == GRGX_BOMB1 || t == GRGX_BOMB2 || t == GRGX_BOMB3; }

static ExtGarage* FindExt(const char* name)
{
    for(size_t i = 0; i < g_Garages.size(); ++i)
        if(strncasecmp(g_Garages[i]->g->Name, name, 7) == 0) return g_Garages[i];
    return NULL;
}

static bool VanillaGarageExists(const char* name)
{
    for(int i = 0; i < kVanillaGarageSlots; ++i)
        if(CGarages::aGarages[i].Name[0] && strncasecmp(CGarages::aGarages[i].Name, name, 7) == 0) return true;
    return false;
}

// Garage-local coordinates: u along the door line (BASE->FRONT), v into the garage (depth)
static void ToLocal(const CGarage* g, float x, float y, float& u, float& v)
{
    float dx = x - g->BaseX, dy = y - g->BaseY;
    // The two sides of an IPL garage need not be perpendicular (it is a parallelogram). Solve
    // (dx,dy) = a*side1 + b*side2 so that "inside" is exactly 0<=u<=width, 0<=v<=depth.
    float s1x = g->Delta1X * g->Delta1Length, s1y = g->Delta1Y * g->Delta1Length;
    float s2x = g->Delta2X * g->Delta2Length, s2y = g->Delta2Y * g->Delta2Length;
    float det = s1x * s2y - s1y * s2x;
    if(fabsf(det) > 0.0001f)
    {
        u = ((dx * s2y - dy * s2x) / det) * g->Delta1Length;
        v = ((s1x * dy - s1y * dx) / det) * g->Delta2Length;
    }
    else
    {
        u = dx * g->Delta1X + dy * g->Delta1Y;
        v = dx * g->Delta2X + dy * g->Delta2Y;
    }
}

static bool PointInside(const CGarage* g, const CVector& p, float margin)
{
    float u, v; ToLocal(g, p.x, p.y, u, v);
    return u >= -margin && u <= g->Delta1Length + margin && v >= -margin && v <= g->Delta2Length + margin &&
           p.z >= g->BaseZ - 3.0f - margin && p.z <= g->CeilingZ + margin;
}

static float DistToRect2D(const CGarage* g, float x, float y)
{
    float u, v; ToLocal(g, x, y, u, v);
    float du = u < 0 ? -u : (u > g->Delta1Length ? u - g->Delta1Length : 0.0f);
    float dv = v < 0 ? -v : (v > g->Delta2Length ? v - g->Delta2Length : 0.0f);
    return sqrtf(du * du + dv * dv);
}

// "entrance strip" in front of the door: where a car would block it
static bool InDoorStrip(const CGarage* g, const CVector& p)
{
    float u, v; ToLocal(g, p.x, p.y, u, v);
    return u >= -1.0f && u <= g->Delta1Length + 1.0f && v >= -3.5f && v <= 3.5f && fabsf(p.z - g->BaseZ) < 6.0f;
}

static bool VehInside(const ExtGarage* e, CVehicle* v) { return v && PointInside(e->g, v->GetPosition(), -0.5f); }

static CVehicle* PlayerVeh() { return FindPlayerVehicle(-1, false); }

static void DeleteVehicle(CVehicle* v)
{
    if(!v) return;
    CWorld::Remove(v);
    CWorld::RemoveReferencesToDeletedObject(v);
    if(g_NativeVehDelete) g_NativeVehDelete(v);
    else { void** vt = *(void***)v; ((VoidThis_t)vt[1])(v); } // Itanium ABI: slot 1 = deleting dtor
}

static bool IsStorableVehicle(ExtGarage* e, CVehicle* v)
{
    if(!v || v->m_nModelIndex <= 0) return false;
    if(v == PlayerVeh()) return false;
    if(v == e->target) return false;
    return true;
}

// ---------------------------------------------------------------------------------------------
// Create / destroy
// ---------------------------------------------------------------------------------------------
static ExtGarage* AddExtGarage(float x1, float y1, float z1, float fx, float fy, float x2, float y2, float z2,
                               int iplFlags, const char* name, int cars, int gtype, unsigned style, bool byScript)
{
    if(FindExt(name)) { LogInfo("Garage '%s' already exists, skipping", name); return NULL; }

    float kx = fx + x2 - x1, ky = fy + y2 - y1;
    float left  = x1 < fx ? x1 : fx; if(x2 < left)  left  = x2; if(kx < left)  left  = kx;
    float right = x1 > fx ? x1 : fx; if(x2 > right) right = x2; if(kx > right) right = kx;
    float front = y1 < fy ? y1 : fy; if(y2 < front) front = y2; if(ky < front) front = ky;
    float back  = y1 > fy ? y1 : fy; if(y2 > back)  back  = y2; if(ky > back)  back  = ky;

    float d1x = fx - x1, d1y = fy - y1, d2x = x2 - x1, d2y = y2 - y1;
    float w = sqrtf(d1x * d1x + d1y * d1y), d = sqrtf(d2x * d2x + d2y * d2y);
    if(w < 0.001f || d < 0.001f) { LogError("Garage '%s' has a zero-sized side", name); return NULL; }

    CGarage* g = (CGarage*)calloc(1, sizeof(CGarage));
    if(!g) return NULL;
    if(g_NativeCtor) g_NativeCtor(g);

    strncpy(g->Name, name, 7); g->Name[7] = 0;
    g->BaseX = x1; g->BaseY = y1; g->BaseZ = z1;
    g->Delta1X = d1x / w; g->Delta1Y = d1y / w;
    g->Delta2X = d2x / d; g->Delta2Y = d2y / d;
    g->CeilingZ = z2; g->Delta1Length = w; g->Delta2Length = d;
    g->MinX = left; g->MaxX = right; g->MinY = front; g->MaxY = back;
    g->Openness = 0.0f; g->TimeOfNextEvent = 0; g->pCarToCollect = NULL;
    g->Type = 0; g->OriginalType = 0; g->State = GD_CLOSED;

    ExtGarage* e = new ExtGarage();
    memset(e->geom, 0, sizeof(e->geom));
    e->g = g; e->gtype = gtype; e->style = style; e->byScript = byScript; e->iplFlags = iplFlags;
    e->dontSave = false; e->dependsOnThread = false;
    e->cameraFollows = (iplFlags & 8) != 0;
    e->geom[0] = x1; e->geom[1] = y1; e->geom[2] = z1; e->geom[3] = fx; e->geom[4] = fy;
    e->geom[5] = x2; e->geom[6] = y2; e->geom[7] = z2;
    e->target = NULL; e->dropped = false; e->resprayHappened = false; e->armed = true; e->timer = 0;
    e->hasCarsOut = false; e->pendingRestore = false; e->restoreRetryFrame = 0; e->restoreAttempts = 0; e->warned = false; e->nearNow = false; e->restoreDone = false; e->refreshAllowed = false; e->nextCarCheck = 0;

    if(gtype == GRGX_SCRIPT) cars = -1;
    e->maxCars = CanStore(gtype) ? (cars > 0 ? cars : 4) : 0;
    e->stored.resize(e->maxCars > 0 ? e->maxCars : 0);
    for(size_t i = 0; i < e->stored.size(); ++i) memset(&e->stored[i], 0, sizeof(CStoredCar));

    if(IsOpenByDefault(gtype)) { g->State = GD_OPEN; g->Openness = 1.0f; }
    g_Garages.push_back(e);
    LogInfo("Added GRGX '%s' type %d style %u cars %d (total extra: %d)", name, gtype, style, e->maxCars, (int)g_Garages.size());
    return e;
}

static void ClearCameraRefs(CGarage* g);
static void DestroyExt(ExtGarage* e)
{
    ClearCameraRefs(e->g);
    for(size_t i = 0; i < g_Garages.size(); ++i)
        if(g_Garages[i] == e) { g_Garages.erase(g_Garages.begin() + i); break; }
    free(e->g);
    delete e;
}

static void ClearScriptGarages()
{
    for(size_t i = 0; i < g_Garages.size();)
    {
        if(g_Garages[i]->byScript) DestroyExt(g_Garages[i]);
        else ++i;
    }
}

static void SetType(ExtGarage* e, int gtype)
{
    e->gtype = gtype;
    int cars = CanStore(gtype) ? (e->maxCars > 0 ? e->maxCars : 4) : 0;
    e->maxCars = cars;
    e->stored.resize(cars);
    for(size_t i = 0; i < e->stored.size(); ++i) memset(&e->stored[i], 0, sizeof(CStoredCar));
    if(IsOpenByDefault(gtype)) { e->g->State = GD_OPEN; e->g->Openness = 1.0f; }
    else { e->g->State = GD_CLOSED; e->g->Openness = 0.0f; }
}

// Same translation table as the PC mod (vanilla garage type -> GRGX type)
static void TranslateVanillaType(ExtGarage* e, int type)
{
    e->style = (DS_OPENS_UP | DS_ROTATES);
    e->cameraFollows = false;
    int t = GRGX_NULL;
    switch(type)
    {
        case 2: t = GRGX_BOMB1; break;       case 3: t = GRGX_BOMB2; break;   case 4: t = GRGX_BOMB3; break;
        case 5: t = GRGX_RESPRAY; break;     case 19: t = GRGX_SCRIPT; break;
        case 36: t = GRGX_LOCOLOW; break;    case 37: t = GRGX_WHEELARCH; break; case 38: t = GRGX_TRANSFENDER; break;
        case 43: t = GRGX_BURGLARY; break;
        case 44: t = GRGX_OPENCLOSE; e->cameraFollows = true; e->style = DS_OPENS_SLOW; break;
        case 33: case 34: case 35: t = GRGX_IMPOUND; break;
        case 45: t = GRGX_HIDEOUT; e->cameraFollows = true; e->style = DS_TO_SIDE | DS_OPENS_SLOW; break;
        case 16: case 17: case 18: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31:
        case 32: case 39: case 40: case 41: case 42: t = GRGX_HIDEOUT; break;
        default: t = GRGX_NULL; break;
    }
    SetType(e, t);
}

// ---------------------------------------------------------------------------------------------
// IPL parsing + loose file
// ---------------------------------------------------------------------------------------------
static void SanitizeLine(char* s) { for(; *s; ++s) if(*s == ',' || *s == '\t' || *s == '\r' || *s == '\n') *s = ' '; }

static bool ParseExtendedLine(const char* line)
{
    char buf[256]; strncpy(buf, line, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0; SanitizeLine(buf);
    float x1, y1, z1, fx, fy, x2, y2, z2; int flags, unused, cars, gtype, style; char name[16] = {0};
    int n = sscanf(buf, "%f %f %f %f %f %f %f %f %d %d %15s %d %d %d",
                   &x1, &y1, &z1, &fx, &fy, &x2, &y2, &z2, &flags, &unused, name, &cars, &gtype, &style);
    if(n != 14) return false;
    AddExtGarage(x1, y1, z1, fx, fy, x2, y2, z2, flags, name, cars, gtype, (unsigned)style, false);
    return true;
}

// Standard GTA SA IPL grge format (11 fields): 8 geometry values, IPL flags, vanilla garage type, name.
// Used when scanning IPLs / mod folders. If the game already has a garage of that name (it loaded the IPL
// itself) it is left to the game; converting it too would give two garages fighting over the same cars.
static bool ParseVanillaLine(const char* line)
{
    char buf[256]; strncpy(buf, line, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0; SanitizeLine(buf);
    float x1, y1, z1, fx, fy, x2, y2, z2; int flags, vanillaType; char name[16] = {0};
    int n = sscanf(buf, "%f %f %f %f %f %f %f %f %d %d %15s",
                   &x1, &y1, &z1, &fx, &fy, &x2, &y2, &z2, &flags, &vanillaType, name);
    if(n != 11) return false;

    if(VanillaGarageExists(name))
    {
        LogInfo("Vanilla garage '%s' is already loaded by the game, leaving it to the game", name);
        return true;
    }

    // Vanilla entries have no car capacity or door style: one slot, standard rotating door.
    ExtGarage* e = AddExtGarage(x1, y1, z1, fx, fy, x2, y2, z2, flags, name, 1,
                                GRGX_NULL, (DS_OPENS_UP | DS_ROTATES), false);
    if(!e) return true; // duplicate name counts as handled
    TranslateVanillaType(e, vanillaType);
    LogInfo("Converted vanilla IPL garage '%s' (type %d) to GRGX type %d", name, vanillaType, e->gtype);
    return true;
}

static void (*LoadGarage_orig)(const char*) = NULL;
static void LoadGarage_hook(const char* line)
{
    if(line && ParseExtendedLine(line)) return;
    LoadGarage_orig(line);
}

static bool HasDatExtension(const char* name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".dat") == 0;
}

static int CountFields(const char* line)
{
    char buf[256]; strncpy(buf, line, sizeof(buf) - 1); buf[sizeof(buf) - 1] = 0; SanitizeLine(buf);
    int n = 0; bool in = false;
    for(const char* c = buf; *c; ++c)
    {
        if(*c != ' ') { if(!in) { in = true; ++n; } }
        else in = false;
    }
    return n;
}

// PC-style IPL text: optional "grge" ... "end" block, comma separated, e.g.
//   grge
//   -2281.15, -1582.415, 478.351, -2284.235, -1590.477, -2287.32, -1582.415, 481.915, 8, -1, test, 4, 3, 3
//   end
// Other sections (inst, cull, ...) in the same file are skipped. A file with bare data lines and no
// "grge" header also works.
static bool IsDirectory(const std::string& path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static bool HasExt(const char* name, const char* ext)
{
    size_t n = strlen(name), e = strlen(ext);
    return n > e && strcasecmp(name + n - e, ext) == 0;
}

// Skip binary files (binary IPLs start with "bnry"; anything with NUL bytes near the start is not text)
static bool LooksLikeText(const char* path, long* sizeOut)
{
    FILE* f = fopen(path, "rb");
    if(!f) return false;
    unsigned char head[256];
    size_t n = fread(head, 1, sizeof(head), f);
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fclose(f);
    if(sizeOut) *sizeOut = size;
    if(n >= 4 && memcmp(head, "bnry", 4) == 0) return false;
    for(size_t i = 0; i < n; ++i) if(head[i] == 0) return false;
    return true;
}

// PC-style IPL text: optional "grge" ... "end" block, comma separated, e.g.
//   grge
//   -2281.15, -1582.415, 478.351, -2284.235, -1590.477, -2287.32, -1582.415, 481.915, 0, -1, test, 4, 3, 3
//   end
// requireSection: only read lines inside a "grge" section (used when scanning other mods' files).
//                 false = bare lines with no section header are accepted too (our own .dat files).
// quiet: only log when the file actually contained something for us.
static void LoadGarageFile(const char* path, bool requireSection, bool quiet)
{
    long size = 0;
    if(!LooksLikeText(path, &size)) { if(!quiet) LogInfo("Skipping binary/unreadable file %s", path); return; }
    if(size > 16L * 1024 * 1024) { LogInfo("Skipping %s (larger than 16 MB)", path); return; }

    FILE* f = fopen(path, "r");
    if(!f) { LogError("Cannot open %s", path); return; }
    if(!quiet) LogInfo("Reading %s", path);

    char line[256];
    char section[16] = {0};          // current section name, "" = none
    int added = 0, bad = 0, lineNo = 0, duplicates = 0;
    bool sawGrge = false;

    while(fgets(line, sizeof(line), f))
    {
        ++lineNo;
        char* hash = strchr(line, '#'); if(hash) *hash = 0;   // strip trailing comments
        char* p = line; while(*p == ' ' || *p == '\t') ++p;
        if(*p == 0 || *p == ';' || *p == '\r' || *p == '\n') continue;

        size_t len = strlen(p);
        while(len > 0 && (p[len-1] == ' ' || p[len-1] == '\t' || p[len-1] == '\r' || p[len-1] == '\n')) p[--len] = 0;
        if(len == 0) continue;

        // section header / end: a bare word with no digits, commas or spaces
        bool bareWord = true;
        for(size_t i = 0; i < len; ++i) if(!isalpha((unsigned char)p[i])) { bareWord = false; break; }
        if(bareWord)
        {
            if(!strcasecmp(p, "end")) section[0] = 0;
            else { strncpy(section, p, sizeof(section) - 1); section[sizeof(section) - 1] = 0; if(!strcasecmp(section, "grge")) sawGrge = true; }
            continue;
        }

        if(section[0] && strcasecmp(section, "grge") != 0) continue;   // some other section (inst, cull, ...)
        if(!section[0] && requireSection) continue;                    // bare line outside any section

        int fields = CountFields(p);
        if(fields == 14)
        {
            size_t before = g_Garages.size();
            if(ParseExtendedLine(p)) { if(g_Garages.size() > before) ++added; else ++duplicates; }
            else { ++bad; LogError("%s line %d: could not read numbers: %s", path, lineNo, p); }
        }
        else if(fields == 11)
        {
            size_t before = g_Garages.size();
            if(ParseVanillaLine(p)) { if(g_Garages.size() > before) ++added; else ++duplicates; }
            else { ++bad; LogError("%s line %d: could not read vanilla garage: %s", path, lineNo, p); }
        }
        else { ++bad; LogError("%s line %d: expected 11 or 14 fields, found %d: %s", path, lineNo, fields, p); }
    }
    fclose(f);

    if(!quiet || added || bad || duplicates)
        LogInfo("%s: %d garage(s) added, %d duplicate(s) skipped, %d bad line(s)%s",
                path, added, duplicates, bad, sawGrge ? "" : " (no grge section)");
}

// Recursively read every .ipl / .dat / .txt below 'dir' that has a grge section
static int g_ScannedFiles = 0;
static void ScanFolderRecursive(const std::string& dir, int depth)
{
    if(depth > 12) return;
    DIR* d = opendir(dir.c_str());
    if(!d) return;
    std::vector<std::string> names;
    while(struct dirent* de = readdir(d)) if(de->d_name[0] != '.') names.push_back(de->d_name);
    closedir(d);
    std::sort(names.begin(), names.end());

    for(size_t i = 0; i < names.size(); ++i)
    {
        std::string full = dir + "/" + names[i];
        if(IsDirectory(full)) ScanFolderRecursive(full, depth + 1);
        else if(HasExt(names[i].c_str(), ".ipl") || HasExt(names[i].c_str(), ".dat") || HasExt(names[i].c_str(), ".txt"))
        {
            ++g_ScannedFiles;
            LoadGarageFile(full.c_str(), true, true);
        }
    }
}

static std::string StripTrailingSlashes(std::string s)
{
    while(s.size() > 1 && s[s.size() - 1] == '/') s.erase(s.size() - 1);
    return s;
}

// add every direct child of 'parent' whose name is "modloader" (any letter case)
static void AddModloaderChildren(const std::string& parent, std::vector<std::string>& roots)
{
    DIR* d = opendir(parent.c_str());
    if(!d) return;
    while(struct dirent* de = readdir(d))
        if(strcasecmp(de->d_name, "modloader") == 0) roots.push_back(parent + "/" + de->d_name);
    closedir(d);
}

// Folders to scan: <data>/modloader, <data>/../modloader, plus anything listed in GarageExtender/scan_folders.cfg
static void CollectScanFolders(const std::string& ownDir, std::vector<std::string>& roots)
{
    std::string base = StripTrailingSlashes(aml->GetAndroidDataPath());
    AddModloaderChildren(base, roots);
    size_t slash = base.find_last_of('/');
    if(slash != std::string::npos && slash > 0) AddModloaderChildren(base.substr(0, slash), roots);

    std::string cfg = ownDir + "/scan_folders.cfg";
    FILE* f = fopen(cfg.c_str(), "r");
    if(f)
    {
        LogInfo("Reading extra scan folders from %s", cfg.c_str());
        char line[512];
        while(fgets(line, sizeof(line), f))
        {
            char* hash = strchr(line, '#'); if(hash) *hash = 0;
            std::string p = line;
            while(!p.empty() && (p[p.size()-1] == '\n' || p[p.size()-1] == '\r' || p[p.size()-1] == ' ' || p[p.size()-1] == '\t')) p.erase(p.size() - 1);
            size_t st = 0; while(st < p.size() && (p[st] == ' ' || p[st] == '\t')) ++st;
            p = StripTrailingSlashes(p.substr(st));
            if(!p.empty()) roots.push_back(p);
        }
        fclose(f);
    }

    // remove duplicates, keep order
    std::vector<std::string> unique;
    for(size_t i = 0; i < roots.size(); ++i)
        if(std::find(unique.begin(), unique.end(), roots[i]) == unique.end()) unique.push_back(roots[i]);
    roots.swap(unique);
}

// 1) every *.dat in <android data path>/GarageExtender/   2) every grge section found in modloader folders
static void LoadGarageFiles()
{
    char dirbuf[512];
    snprintf(dirbuf, sizeof(dirbuf), "%s/GarageExtender", aml->GetAndroidDataPath());
    mkdir(dirbuf, 0777);
    std::string ownDir = StripTrailingSlashes(dirbuf);

    // --- our own folder (bare lines allowed) ---
    DIR* d = opendir(ownDir.c_str());
    if(!d) LogError("Cannot open folder %s", ownDir.c_str());
    else
    {
        std::vector<std::string> files;
        while(struct dirent* de = readdir(d))
            if(de->d_name[0] != '.' && HasExt(de->d_name, ".dat")) files.push_back(de->d_name);
        closedir(d);
        std::sort(files.begin(), files.end());
        if(files.empty()) LogInfo("No .dat files in %s (fine)", ownDir.c_str());
        for(size_t i = 0; i < files.size(); ++i) LoadGarageFile((ownDir + "/" + files[i]).c_str(), false, false);
    }

    // --- modloader / extra folders (only explicit grge sections) ---
    std::vector<std::string> roots;
    CollectScanFolders(ownDir, roots);
    if(roots.empty())
        LogInfo("No modloader folder found next to %s. To scan other folders list them (one per line) in %s/scan_folders.cfg",
                aml->GetAndroidDataPath(), ownDir.c_str());
    for(size_t i = 0; i < roots.size(); ++i)
    {
        if(!IsDirectory(roots[i])) { LogInfo("Scan folder does not exist: %s", roots[i].c_str()); continue; }
        LogInfo("Scanning %s for grge sections (.ipl/.dat/.txt, all subfolders)", roots[i].c_str());
        g_ScannedFiles = 0;
        size_t before = g_Garages.size();
        ScanFolderRecursive(roots[i], 0);
        LogInfo("Scan of %s finished: %d file(s) checked, %d garage(s) added", roots[i].c_str(), g_ScannedFiles, (int)(g_Garages.size() - before));
    }
}

// ---------------------------------------------------------------------------------------------
// Door movement: hook CObject::ProcessGarageDoorBehaviour (vanilla only knows its own 50 garages)
// ---------------------------------------------------------------------------------------------
static ExtGarage* FindExtForDoor(CObject* o)
{
    if(!CGarages::IsModelIndexADoor(o->m_nModelIndex)) return NULL;
    CVector p = o->GetPosition();

    // if a vanilla garage owns this door, leave it alone
    for(int i = 0; i < kVanillaGarageSlots; ++i)
    {
        CGarage& vg = CGarages::aGarages[i];
        if(vg.Type != 0 && vg.CalcDistToGarageRectangleSquared(p.x, p.y) <= 49.0f) return NULL;
    }
    ExtGarage* best = NULL; float bestD = 9999.0f;
    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        if(IsParking(e)) continue;
        float d = DistToRect2D(e->g, p.x, p.y);
        if(d <= 7.0f && p.z > e->g->BaseZ - 7.0f && p.z < e->g->CeilingZ + 7.0f && d < bestD) { bestD = d; best = e; }
    }
    return best;
}

static std::map<CObject*, CVector> g_DoorBase; // closed position per door object

// Copy the object's transform into its RenderWare frame so the model really moves on screen.
// (Objects that are not moving may have NO CMatrix, only position+heading; changing those alone
//  does not move the model.)
static void SyncObjectToFrame(CObject* o)
{
    if(!o->m_pRwObject) return;
    RwFrame* frame = o->m_pRwObject->frame;
    if(!frame) return;
    RwMatrix* rm = RwFrameGetMatrix(frame);
    if(o->m_matrix)
    {
        CMatrix* m = o->m_matrix;
        rm->right.x = m->right.x; rm->right.y = m->right.y; rm->right.z = m->right.z;
        rm->up.x    = m->up.x;    rm->up.y    = m->up.y;    rm->up.z    = m->up.z;
        rm->at.x    = m->at.x;    rm->at.y    = m->at.y;    rm->at.z    = m->at.z;
        rm->pos.x   = m->pos.x;   rm->pos.y   = m->pos.y;   rm->pos.z   = m->pos.z;
    }
    else
    {
        float h = o->m_placement.m_fHeading, c = cosf(h), sn = sinf(h);
        rm->right.x = c;   rm->right.y = sn;  rm->right.z = 0.0f;
        rm->up.x    = -sn; rm->up.y    = c;   rm->up.z    = 0.0f;
        rm->at.x    = 0.0f; rm->at.y   = 0.0f; rm->at.z   = 1.0f;
        rm->pos.x = o->m_placement.m_vPosn.x; rm->pos.y = o->m_placement.m_vPosn.y; rm->pos.z = o->m_placement.m_vPosn.z;
    }
    rm->flags = (rm->flags & ~0x00020000u) | 0x3u; // not "identity", orthonormal
    RwFrameUpdateObjects(frame);
}

static void MoveExtDoor(ExtGarage* e, CObject* o)
{
    CGarage* g = e->g;

    // closed (base) position of the door
    CVector base;
    if(o->m_pDummyObject) base = o->m_pDummyObject->GetPosition();
    else
    {
        std::map<CObject*, CVector>::iterator it = g_DoorBase.find(o);
        if(it != g_DoorBase.end()) base = it->second;
        else { if(g->Openness > 0.001f) return; base = o->GetPosition(); g_DoorBase[o] = base; }
    }

    // make sure the object has a real matrix to work with
    bool hadMatrix = o->m_matrix != NULL;
    if(!o->m_matrix)
    {
        CVector pp = o->m_placement.m_vPosn;
        float h = o->m_placement.m_fHeading, c = cosf(h), sn = sinf(h);
        o->AllocateMatrix();
        if(!o->m_matrix) return;
        CMatrix* m = o->m_matrix;
        m->right.x = c;   m->right.y = sn;  m->right.z = 0.0f;
        m->up.x    = -sn; m->up.y    = c;   m->up.z    = 0.0f;
        m->at.x    = 0.0f; m->at.y   = 0.0f; m->at.z   = 1.0f;
        m->pos = pp;
    }

    float mult = CGarages::FindDoorHeightForMI(o->m_nModelIndex);
    float open = Clampf(g->Openness, 0.0f, 1.0f);
    CVector& pos = o->GetPosition();

    if(e->style & DS_ROTATES)
    {
        pos.x = base.x; pos.y = base.y;
        pos.z = (e->style & DS_OPENS_UP) ? base.z + mult * open * 0.48f : base.z - mult * open * 0.48f;
        float ang = -open; // rotate outward (reverse the previous inward swing)
        if(e->style & DS_GOES_IN) ang = -ang;
        CGarage::BuildRotatedDoorMatrix(o, ang);
    }
    else if(e->style & DS_TO_SIDE)
    {
        pos.y = base.y; pos.z = base.z;
        pos.x = base.x - open * o->m_matrix->right.x * 14.0f;
    }
    else if(e->style & DS_OPENS_UP) { pos.x = base.x; pos.y = base.y; pos.z = base.z + mult * open * 0.909090f; }
    else                            { pos.x = base.x; pos.y = base.y; pos.z = base.z - mult * open * 0.909090f; }

    // solid while (nearly) closed, passable once it has moved out of the way
    o->bUsesCollision = (open < 0.3f) ? 1 : 0;

    SyncObjectToFrame(o);
    o->UpdateRwFrame();

    static float lastLogged = -1.0f;
    if(fabsf(open - lastLogged) >= 0.25f || (open == 0.0f && lastLogged != 0.0f) || (open == 1.0f && lastLogged != 1.0f))
    {
        lastLogged = open;
        LogInfo("Door move: garage '%s' model %d openness %.2f | base z %.2f -> z %.2f | height mult %.2f | had matrix %d | rw frame %s | style %u",
                g->Name, (int)o->m_nModelIndex, open, base.z, pos.z, mult, hadMatrix ? 1 : 0,
                (o->m_pRwObject && o->m_pRwObject->frame) ? "ok" : "MISSING", e->style);
    }
}

static void (*ProcessGarageDoor_orig)(CObject*) = NULL;
static void ProcessGarageDoor_hook(CObject* o)
{
    ++g_DoorHookCalls;
    if(!g_Garages.empty() && o)
    {
        ExtGarage* e = FindExtForDoor(o);
        if(e) { ++g_DoorHookClaimed; MoveExtDoor(e, o); return; }
    }
    ProcessGarageDoor_orig(o);
}

// ---------------------------------------------------------------------------------------------
// Stored cars (hideout / parking / impound)
// ---------------------------------------------------------------------------------------------
static int CountStored(const ExtGarage* e)
{
    int n = 0;
    for(size_t i = 0; i < e->stored.size(); ++i) if(e->stored[i].ModelIndex != 0) ++n;
    return n;
}

static void ClearStored(ExtGarage* e)
{
    for(size_t i = 0; i < e->stored.size(); ++i) memset(&e->stored[i], 0, sizeof(CStoredCar));
}

static void CollectCarsInside(ExtGarage* e, std::vector<CVehicle*>& picked)
{
    PoolUtils::ForEachVehicle([&](CVehicle* v) {
        if((int)picked.size() < e->maxCars && IsStorableVehicle(e, v) && VehInside(e, v)) picked.push_back(v);
    });
}

static bool SameCarRecord(const CStoredCar& a, const CStoredCar& b)
{
    if(a.ModelIndex != b.ModelIndex) return false;
    if(a.ModelIndex == 0) return true;
    if(fabsf(a.CoorX - b.CoorX) >= 0.5f || fabsf(a.CoorY - b.CoorY) >= 0.5f || fabsf(a.CoorZ - b.CoorZ) >= 0.5f) return false;
    if(a.Colour1 != b.Colour1 || a.Colour2 != b.Colour2 || a.Colour3 != b.Colour3 || a.Colour4 != b.Colour4 ||
       a.PaintJob != b.PaintJob || a.m_nNitroBoosts != b.m_nNitroBoosts ||
       a.RadioStation != b.RadioStation || a.Comp1 != b.Comp1 || a.Comp2 != b.Comp2 || a.BombOnBoard != b.BombOnBoard ||
       a.iFrontX != b.iFrontX || a.iFrontY != b.iFrontY || a.iFrontZ != b.iFrontZ) return false;
    for(int m = 0; m < 15; ++m) if(a.CarMods[m] != b.CarMods[m]) return false;
    return true;
}

// Rebuild the backup from the cars standing in the garage right now. Nothing is deleted or moved.
static void RefreshBackup(ExtGarage* e)
{
    if(e->maxCars <= 0) return;
    std::vector<CVehicle*> picked;
    CollectCarsInside(e, picked);

    std::vector<CStoredCar> fresh(e->maxCars);
    for(size_t i = 0; i < fresh.size(); ++i) memset(&fresh[i], 0, sizeof(CStoredCar));
    int n = 0;
    for(size_t i = 0; i < picked.size() && n < e->maxCars; ++i)
    {
        CStoredCar c; memset(&c, 0, sizeof(c));
        c.StoreCar(picked[i]);
        if(c.ModelIndex == 0 || (int)c.ModelIndex != (int)picked[i]->m_nModelIndex)
        {
            LogError("Garage '%s': StoreCar did not record vehicle model %d (got %u), car not added to the backup",
                     e->g->Name, (int)picked[i]->m_nModelIndex, (unsigned)c.ModelIndex);
            continue;
        }
        fresh[n++] = c;
    }

    bool changed = fresh.size() != e->stored.size();
    for(size_t i = 0; !changed && i < fresh.size(); ++i) if(!SameCarRecord(fresh[i], e->stored[i])) changed = true;
    if(changed)
    {
        int before = CountStored(e);
        e->stored = fresh;
        LogInfo("Garage '%s': backup updated, %d car(s) parked inside (was %d)", e->g->Name, n, before);
    }
}

// Recreate every occupied backup slot, so garages can restore multiple vehicles. Cars are matched by model and
// saved position using a tight radius to avoid confusing nearby vehicles in multi-car garages. Backup entries are
// kept either way. missingLeft = how many could not be recreated.
static void RestoreMissingCars(ExtGarage* e, int& missingLeft)
{
    std::vector<CVehicle*> world;
    PoolUtils::ForEachVehicle([&](CVehicle* v) { if(v && PointInside(e->g, v->GetPosition(), 8.0f)) world.push_back(v); });
    std::vector<bool> used(world.size(), false);

    int restored = 0; missingLeft = 0;
    for(size_t i = 0; i < e->stored.size(); ++i)
    {
        const CStoredCar& c = e->stored[i];
        if(c.ModelIndex == 0) continue;

        bool present = false;
        for(size_t k = 0; k < world.size() && !present; ++k)
        {
            if(used[k] || (int)world[k]->m_nModelIndex != (int)c.ModelIndex) continue;
            CVector p = world[k]->GetPosition();
            float dx = p.x - c.CoorX, dy = p.y - c.CoorY, dz = p.z - c.CoorZ;
            if(dx * dx + dy * dy + dz * dz < 3.0f * 3.0f) { used[k] = true; present = true; }
        }
        if(present) continue;

        // Spawn through SAUtils. Never touch CModelInfo directly here: corrupted/invalid
        // saved model IDs can crash the game during vanilla CStoredCar::RestoreCar().
        if(!g_SAUtils || !g_SAUtils->IsGameInitialised())
        {
            ++missingLeft;
            continue;
        }
        int model = (int)c.ModelIndex;
        if(model < 400 || model > 611)
        {
            ++missingLeft;
            LogError("Garage '%s': invalid saved vehicle model %d in slot %u", e->g->Name, model, (unsigned)i);
            continue;
        }

        // SAUtils::LoadModelId only requests streaming; it does not wait for the model.
        // Calling CreateVehicle immediately can fail (especially when several cars are
        // restored at once). Wait for the PSDK streaming status before creating each car.
        g_SAUtils->LoadModelId(model);
        if(!CStreaming::IsInitialised() || CStreaming::ms_aInfoForModel[model].m_status != 1)
        {
            ++missingLeft;
            LogInfo("Garage '%s': waiting for model %d to stream (slot %u)", e->g->Name, model, (unsigned)i);
            continue;
        }
        CVehicle* v = g_SAUtils->CreateVehicle(model, c.CoorX, c.CoorY, c.CoorZ, NULL);
        if(v)
        {
            g_SAUtils->SetPosition((CPhysical*)v, c.CoorX, c.CoorY, c.CoorZ, false);
            // Restore orientation from CStoredCar's saved front vector.
            // The vector is stored as signed bytes, so atan2 is safe and avoids ModelInfo access.
            if(c.iFrontX || c.iFrontY)
            {
                float heading = atan2f(-(float)c.iFrontX, (float)c.iFrontY) * (180.0f / 3.14159265358979323846f);
                g_SAUtils->SetAngle((CPhysical*)v, (unsigned char)2, heading);
            }

            // Restore saved paint colours. The live CVehicle fields are used; no model-info lookup.
            v->m_nPrimaryColor = c.Colour1;
            v->m_nSecondaryColor = c.Colour2;
            v->m_nTertiaryColor = c.Colour3;
            v->m_nQuaternaryColor = c.Colour4;

            // Restore upgrades recorded by CStoredCar. Only GTA vehicle upgrade model IDs are accepted.
            // AddVehicleUpgrade handles attachment; invalid/corrupt entries are skipped.
            for(int mod = 0; mod < 15; ++mod)
            {
                int upgradeModel = (int)c.CarMods[mod];
                if(upgradeModel >= 1000 && upgradeModel <= 1193)
                    v->AddVehicleUpgrade(upgradeModel);
            }
            v->m_nNitroBoosts = c.m_nNitroBoosts;
            ++restored;
            LogInfo("Garage '%s': SAUtils spawned model %u at (%.2f %.2f %.2f)", e->g->Name, (unsigned)c.ModelIndex, c.CoorX, c.CoorY, c.CoorZ);
        }
        else
        {
            ++missingLeft;
            LogError("Garage '%s': SAUtils spawn failed for model %u (slot %u); will retry", e->g->Name, (unsigned)c.ModelIndex, (unsigned)i);
        }
        g_SAUtils->MarkModelAsNotNeeded(model);
    }
    if(restored) LogInfo("Garage '%s': %d missing car(s) recreated", e->g->Name, restored);
}

// ---------------------------------------------------------------------------------------------
// Door state machine
// ---------------------------------------------------------------------------------------------
static float PlayerDist(ExtGarage* e);
static void GrgxOpenDoor(ExtGarage* e)
{
    if(e->g->State == GD_CLOSED || e->g->State == GD_CLOSING)
    {
        e->g->State = GD_OPENING;
        LogInfo("Garage '%s': door OPENING (player dist %.1f, in vehicle %d)", e->g->Name, PlayerDist(e), PlayerVeh() ? 1 : 0);
    }
}
static void GrgxCloseDoor(ExtGarage* e)
{
    if(e->g->State == GD_OPEN || e->g->State == GD_OPENING)
    {
        e->g->State = GD_CLOSING;
        LogInfo("Garage '%s': door CLOSING (player dist %.1f)", e->g->Name, PlayerDist(e));
    }
}

static void StepDoor(ExtGarage* e, bool& justClosed, bool& justOpened)
{
    justClosed = justOpened = false;
    CGarage* g = e->g;
    float step = CTimer::ms_fTimeStep;
    bool slow = (e->style & DS_OPENS_SLOW) != 0;
    if(g->State == GD_OPENING)
    {
        g->Openness += step * (slow ? 0.0011f : 0.011f);
        if(g->Openness >= 1.0f) { g->Openness = 1.0f; g->State = GD_OPEN; justOpened = true; LogInfo("Garage '%s': door fully OPEN", g->Name); }
    }
    else if(g->State == GD_CLOSING)
    {
        g->Openness -= step * (slow ? 0.0013f : 0.013f);
        if(g->Openness <= 0.0f) { g->Openness = 0.0f; g->State = GD_CLOSED; justClosed = true; LogInfo("Garage '%s': door fully CLOSED", g->Name); }
    }
}

static float PlayerDist(ExtGarage* e)
{
    if(!FindPlayerPed(-1)) return 9999.0f;
    CVector p = FindPlayerCoors(-1);
    return DistToRect2D(e->g, p.x, p.y);
}

// in a vehicle: vehRange; on foot: footRange
static bool PlayerNear(ExtGarage* e, float vehRange, float footRange)
{
    float d = PlayerDist(e);
    return PlayerVeh() ? d < vehRange : (footRange > 0.0f && d < footRange);
}

static bool AnyVehicleInStrip(ExtGarage* e, bool includeTarget)
{
    bool blocking = false;
    PoolUtils::ForEachVehicle([&](CVehicle* v) {
        if(blocking || !v) return;
        if(!includeTarget && v == e->target) return;
        if(InDoorStrip(e->g, v->GetPosition())) blocking = true;
    });
    return blocking;
}

// ---------------------------------------------------------------------------------------------
// Per-type logic
// ---------------------------------------------------------------------------------------------
static void ProcessOpenClose(ExtGarage* e)
{
    float d = PlayerDist(e);
    if(e->g->State == GD_CLOSED && PlayerNear(e, 6.0f, kFootOpenRange)) GrgxOpenDoor(e);
    else if(e->g->State == GD_OPEN && d > 9.0f && !AnyVehicleInStrip(e, true)) GrgxCloseDoor(e);
}

static void ProcessHideout(ExtGarage* e)
{
    CGarage* g = e->g;
    float d = PlayerDist(e);
    if(g->State == GD_CLOSED && PlayerNear(e, 7.0f, kFootOpenRange) && !g->Flags.bDeActivated) GrgxOpenDoor(e);
    else if(g->State == GD_OPEN && d > 11.0f && !AnyVehicleInStrip(e, true)) GrgxCloseDoor(e);
}

// Cars of hideouts / parking garages (see the comment at the top of the file). Nothing is deleted.
static void ProcessCarKeeping(ExtGarage* e)
{
    if(e->maxCars <= 0) return;
    unsigned frame = CTimer::m_FrameCounter;
    float d = PlayerDist(e);

    // Restoring saved garage vehicles is not proximity-dependent. Start as soon as
    // the game world is ready and keep retrying failed model streams/spawns.
    if(e->pendingRestore)
    {
        if(frame >= e->nextCarCheck && g_SAUtils && g_SAUtils->IsGameInitialised())
        {
            int missing = 0;
            RestoreMissingCars(e, missing);
            if(missing == 0)
            {
                e->pendingRestore = false;
                e->restoreDone = true;
                e->refreshAllowed = false; // preserve the loaded backup until player revisits
                LogInfo("Garage '%s': load restoration completed", e->g->Name);
            }
            else
            {
                ++e->restoreAttempts;
                e->nextCarCheck = frame + 120;
                LogInfo("Garage '%s': %d car(s) still pending restore (attempt %d)", e->g->Name, missing, e->restoreAttempts);
            }
        }
        return;
    }
    if(!FindPlayerPed(-1)) return;

    if(!e->nearNow && d < kCarRestoreDist)
    {
        e->nearNow = true; e->restoreDone = false; e->refreshAllowed = false;
        e->restoreAttempts = 0; e->nextCarCheck = frame + 20;
        LogInfo("Garage '%s': player came near (%.1f m), %d car(s) in the backup", e->g->Name, d, CountStored(e));
    }
    else if(e->nearNow && d > kCarFarDist) e->nearNow = false;
    if(!e->nearNow) return;

    if(!e->restoreDone)
    {
        if(frame < e->nextCarCheck) return;
        if(CountStored(e) == 0) { e->restoreDone = true; e->refreshAllowed = true; return; }

        int missing = 0;
        RestoreMissingCars(e, missing);
        if(missing == 0) { e->restoreDone = true; e->refreshAllowed = true; }
        else if(++e->restoreAttempts >= kMaxRestoreAttempts)
        {
            LogError("Garage '%s': giving up on %d car(s) after %d attempts. The backup is kept and not refreshed until you leave and come back.",
                     e->g->Name, missing, e->restoreAttempts);
            e->restoreDone = true; e->refreshAllowed = false;
        }
        else e->nextCarCheck = frame + 120;
        return;
    }

    if(e->refreshAllowed && frame >= e->nextCarCheck)
    {
        e->nextCarCheck = frame + 60;
        RefreshBackup(e);
    }
}

static void ProcessShop(ExtGarage* e, bool justClosed)
{
    CGarage* g = e->g;
    CVehicle* pv = PlayerVeh();
    float d = PlayerDist(e);

    if(g->State == GD_OPEN)
    {
        if(pv && e->armed && VehInside(e, pv)) { GrgxCloseDoor(e); e->armed = false; e->timer = 0; }
        if(!pv && d > 6.0f) e->armed = true;
        if(pv && !VehInside(e, pv) && d > 3.0f) e->armed = true;
    }
    if(justClosed)
    {
        if(pv && VehInside(e, pv))
        {
            if(e->gtype == GRGX_RESPRAY)
            {
                pv->m_nPrimaryColor = (unsigned char)(rand() % 127);
                pv->m_nSecondaryColor = (unsigned char)(rand() % 127);
                e->resprayHappened = true;
            }
            else
            {
                pv->m_nBombOnBoard = (e->gtype == GRGX_BOMB1) ? 1 : (e->gtype == GRGX_BOMB2 ? 2 : 3);
            }
        }
        e->timer = CTimer::m_snTimeInMilliseconds + 1200;
    }
    if(g->State == GD_CLOSED && e->timer && CTimer::m_snTimeInMilliseconds > e->timer) { e->timer = 0; GrgxOpenDoor(e); }
}

// ---------------------------------------------------------------------------------------------
// Garage camera (same rules as the PC mod / vanilla): while the player is inside a garage that does
// NOT have "camera follows player", ask the game to keep the camera outside.
// ---------------------------------------------------------------------------------------------
static void ClearCameraRefs(CGarage* g)
{
    if(TheCamera.m_pToGarageWeAreIn == g) TheCamera.m_pToGarageWeAreIn = NULL;
    if(TheCamera.m_pToGarageWeAreInForHackAvoidFirstPerson == g) TheCamera.m_pToGarageWeAreInForHackAvoidFirstPerson = NULL;
}

static void ProcessGarageCamera(ExtGarage* e)
{
    if(IsParking(e) || e->cameraFollows) return;
    CPlayerPed* ped = FindPlayerPed(-1);
    if(!ped) return;

    CVehicle* pv = PlayerVeh();
    // vehicles: use the centre with a margin that approximates "entirely inside" (cars are ~4-5 m long)
    CVector pp = pv ? pv->GetPosition() : ped->GetPosition();
    float inMargin = pv ? -2.0f : -0.25f;

    if(PointInside(e->g, pp, inMargin))
    {
        CGarages::bCamShouldBeOutside = true;
        TheCamera.m_pToGarageWeAreIn = e->g;
        static unsigned lastLog = 0;
        if(CTimer::m_snTimeInMilliseconds > lastLog + 3000)
        {
            lastLog = CTimer::m_snTimeInMilliseconds;
            LogInfo("Garage camera: player inside '%s' -> camera kept outside", e->g->Name);
        }
    }
    if(pv)
    {
        CVector vp = pv->GetPosition();
        if(PointInside(e->g, vp, 2.0f)) TheCamera.m_pToGarageWeAreInForHackAvoidFirstPerson = e->g;
        if(pv->m_nModelIndex == 423 && PointInside(e->g, vp, 0.5f)) // Mr. Whoopee
        {
            CGarages::bCamShouldBeOutside = true;
            TheCamera.m_pToGarageWeAreIn = e->g;
        }
    }
}

// vanilla "is this point in a garage camera zone" must know about our garages too
static bool (*CamZone_orig)(CVector) = NULL;
static bool CamZone_hook(CVector p)
{
    if(CamZone_orig(p)) return true;
    for(size_t i = 0; i < g_Garages.size(); ++i)
        if(!IsParking(g_Garages[i]) && PointInside(g_Garages[i]->g, p, 0.5f)) return true;
    return false;
}

static void TickGarage(ExtGarage* e)
{
    bool jc, jo; StepDoor(e, jc, jo);

    if(CanStore(e->gtype)) ProcessCarKeeping(e);

    if(e->g->Flags.bDeActivated && e->g->State == GD_CLOSED) return;

    ProcessGarageCamera(e);

    switch(e->gtype)
    {
        case GRGX_NULL: break;
        case GRGX_SCRIPT:
        case GRGX_BURGLARY: break; // script controlled
        case GRGX_OPENCLOSE: ProcessOpenClose(e); break;
        case GRGX_HIDEOUT:
        case GRGX_IMPOUND: ProcessHideout(e); break; // impound is experimental: behaves like a hideout
        case GRGX_PARKING: break;                         // no door; cars are stored only when the game saves
        case GRGX_RESPRAY: case GRGX_BOMB1: case GRGX_BOMB2: case GRGX_BOMB3: ProcessShop(e, jc); break;
        case GRGX_WHEELARCH: case GRGX_LOCOLOW: case GRGX_TRANSFENDER: case GRGX_ANYTUNING:
            ProcessOpenClose(e); break; // door only; the mod menu itself is scripted by the game
        default:
            if(!e->warned) { e->warned = true; LogError("Garage '%s': unknown type %d", e->g->Name, e->gtype); }
            break;
    }
}


// ---------------------------------------------------------------------------------------------
// Diagnostics (written to the log every few seconds while the player is within 80 m of a garage)
// ---------------------------------------------------------------------------------------------
static void DiagTick()
{
    static unsigned nextStatus = 0, nextObjects = 0;
    unsigned now = CTimer::m_snTimeInMilliseconds;
    if(now < nextStatus || g_Garages.empty() || !FindPlayerPed(-1)) return;
    nextStatus = now + 5000;
    bool listObjects = now >= nextObjects;
    if(listObjects) nextObjects = now + 30000;

    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        float d = PlayerDist(e);
        if(d > 40.0f) continue;

        LogInfo("DIAG '%s': type %d | player dist %.1f, %s | state %d openness %.2f deactivated %d | door hook %u calls (%u claimed)",
                e->g->Name, e->gtype, d, PlayerVeh() ? "in vehicle" : "on foot", (int)e->g->State, e->g->Openness,
                (int)e->g->Flags.bDeActivated, g_DoorHookCalls, g_DoorHookClaimed);

        if(!listObjects) continue;
        int doors = 0, others = 0;
        PoolUtils::ForEachObject([&](CObject* o) {
            if(!o) return;
            CVector p = o->GetPosition();
            float od = DistToRect2D(e->g, p.x, p.y);
            if(od > 25.0f) return;
            if(CGarages::IsModelIndexADoor(o->m_nModelIndex))
            {
                ++doors;
                LogInfo("  DIAG door object model %d at (%.1f %.1f %.1f), %.1f m from garage", (int)o->m_nModelIndex, p.x, p.y, p.z, od);
            }
            else ++others;
        });
        LogInfo("  DIAG within 25 m: %d garage door object(s), %d other object(s)%s", doors, others,
                doors == 0 ? "  <-- no garage door nearby (not mapped, not streamed in, or missing IDE flag 2048)" : "");
    }
}

static void ProcessExtGarages()
{
    EnsureFilesLoaded();
    for(size_t i = 0; i < g_Garages.size(); ++i) TickGarage(g_Garages[i]);
    DiagTick();
}

// Called on game (re)start events. Only transient state is reset: script-created garages and stored cars must
// survive a respawn after dying/being arrested. Loading a save replaces them from the sidecar file.
static void ResetExtGarages()
{
    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        bool open = IsOpenByDefault(e->gtype);
        e->g->State = open ? GD_OPEN : GD_CLOSED; e->g->Openness = open ? 1.0f : 0.0f;
        e->target = NULL; e->dropped = false; e->armed = true; e->timer = 0; e->hasCarsOut = false;
        e->nearNow = false;   // after a respawn the cars are checked again when the player gets near
    }
    g_DoorBase.clear();
    g_lastGameFrame = CTimer::m_FrameCounter;
}

// ---------------------------------------------------------------------------------------------
// Stage 3: save / load sidecar
// ---------------------------------------------------------------------------------------------
#pragma pack(push, 1)
struct SaveHeader { unsigned magic; unsigned version; unsigned count; };
struct SaveRec
{
    char name[8]; unsigned char byScript, gtype, active, dontSave;
    unsigned style; int maxCars; unsigned char dependsOnThread, cameraFollows, pad0, pad1;
    float geom[8]; int iplFlags; unsigned storedCount;
};
#pragma pack(pop)
static const unsigned kMagic = 0x58475247; // 'GRGX'

static void BaseName(const char* in, char* out, size_t n)
{
    const char* s = strrchr(in, '/'); s = s ? s + 1 : in;
    strncpy(out, s, n - 1); out[n - 1] = 0;
    char* dot = strrchr(out, '.'); if(dot) *dot = 0;
    if(!out[0]) strncpy(out, "unknown", n - 1);
}

static void SidecarPath(const char* saveName, char* out, size_t n)
{
    char base[128]; BaseName(saveName, base, sizeof(base));
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/GarageExtender", aml->GetAndroidDataPath()); mkdir(dir, 0777);
    snprintf(dir, sizeof(dir), "%s/GarageExtender/saves", aml->GetAndroidDataPath()); mkdir(dir, 0777);
    snprintf(out, n, "%s/%s.grgx", dir, base);
}

static void WriteSidecar(const char* saveName)
{
    char path[640]; SidecarPath(saveName, path, sizeof(path));
    FILE* f = fopen(path, "wb");
    if(!f) { LogError("Cannot write %s", path); return; }
    unsigned count = 0;
    for(size_t i = 0; i < g_Garages.size(); ++i) if(!(g_Garages[i]->byScript && g_Garages[i]->dontSave)) ++count;
    SaveHeader h = { kMagic, 1, count };
    fwrite(&h, sizeof(h), 1, f);
    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        if(e->byScript && e->dontSave) continue;
        SaveRec r; memset(&r, 0, sizeof(r));
        strncpy(r.name, e->g->Name, 7);
        r.byScript = e->byScript; r.gtype = (unsigned char)e->gtype; r.active = e->g->Flags.bDeActivated ? 0 : 1;
        r.dontSave = e->dontSave; r.style = e->style; r.maxCars = e->maxCars;
        r.dependsOnThread = e->dependsOnThread; r.cameraFollows = e->cameraFollows;
        memcpy(r.geom, e->geom, sizeof(r.geom)); r.iplFlags = e->iplFlags;
        r.storedCount = (unsigned)e->stored.size();
        fwrite(&r, sizeof(r), 1, f);
        if(r.storedCount) fwrite(&e->stored[0], sizeof(CStoredCar), r.storedCount, f);
        if(CanStore(e->gtype)) LogInfo("Garage '%s': %d car(s) written to the save file", e->g->Name, CountStored(e));
    }
    fclose(f);
    LogInfo("Saved %u garage(s) to %s", count, path);
}

static void ReadSidecar(const char* saveName)
{
    EnsureFilesLoaded();

    // A save replaces whatever garage state was in memory.
    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        ClearStored(e);
        e->pendingRestore = false;
        e->restoreAttempts = 0;
        e->hasCarsOut = false;
        e->nearNow = false;
        e->restoreDone = false;
        e->refreshAllowed = false;
    }

    char path[640];
    SidecarPath(saveName, path, sizeof(path));

    FILE* f = fopen(path, "rb");
    if(!f)
    {
        LogInfo("No sidecar for this save (%s): garages start empty", path);
        return;
    }

    SaveHeader h;
    if(fread(&h, sizeof(h), 1, f) != 1 ||
       h.magic != kMagic ||
       h.version != 1 ||
       h.count > 4096)
    {
        LogError("Bad sidecar %s", path);
        fclose(f);
        return;
    }

    ClearScriptGarages();

    for(unsigned i = 0; i < h.count; ++i)
    {
        SaveRec r;

        if(fread(&r, sizeof(r), 1, f) != 1)
            break;

        std::vector<CStoredCar> cars(
            r.storedCount > 4096 ? 0 : r.storedCount
        );

        if(!cars.empty() &&
           fread(&cars[0], sizeof(CStoredCar), cars.size(), f) != cars.size())
        {
            break;
        }

        char name[9];
        memcpy(name, r.name, 8);
        name[8] = 0;

        ExtGarage* e = FindExt(name);

        if(!e && r.byScript)
        {
            e = AddExtGarage(
                r.geom[0],
                r.geom[1],
                r.geom[2],
                r.geom[3],
                r.geom[4],
                r.geom[5],
                r.geom[6],
                r.geom[7],
                r.iplFlags,
                name,
                r.maxCars,
                r.gtype,
                r.style,
                true
            );
        }

        if(!e)
        {
            LogInfo(
                "Sidecar garage '%s' not present (IPL not loaded?), skipped",
                name
            );
            continue;
        }

        e->style = r.style;
        e->dontSave = r.dontSave;
        e->dependsOnThread = r.dependsOnThread;
        e->cameraFollows = r.cameraFollows;
        e->g->Flags.bDeActivated = r.active ? 0 : 1;

        if(e->gtype != r.gtype)
            SetType(e, r.gtype);

        // -------------------------------------------------
        // Garage capacity migration:
        // Upgrade storage garages to at least 4 car slots.
        // Preserve all previously saved vehicle data.
        // -------------------------------------------------

        int capacity = r.maxCars;

        if(CanStore(e->gtype) && capacity < 4)
            capacity = 4;

        e->maxCars = capacity;
        e->stored = cars;

        // Resize without losing existing saved vehicles.
        if(CanStore(e->gtype))
        {
            e->stored.resize(
                e->maxCars > 0 ? e->maxCars : 0
            );
        }

        bool open = IsOpenByDefault(e->gtype);

        e->g->State = open ? GD_OPEN : GD_CLOSED;
        e->g->Openness = open ? 1.0f : 0.0f;

        // Restore saved cars globally after the world finishes loading.
        // No proximity requirement.
        e->nearNow = false;
        e->restoreDone = false;
        e->refreshAllowed = false;
        e->pendingRestore = CanStore(e->gtype) && CountStored(e) > 0;

        e->restoreRetryFrame = 0;
        e->restoreAttempts = 0;
        e->nextCarCheck = CTimer::m_FrameCounter + 30;

        if(CanStore(e->gtype))
        {
            LogInfo(
                "Garage '%s': %d saved car(s) read from the save file (capacity %d)",
                e->g->Name,
                CountStored(e),
                e->maxCars
            );
        }
    }

    fclose(f);

    g_lastGameFrame = CTimer::m_FrameCounter;

    LogInfo("Loaded sidecar %s", path);
}

static bool (*GenericSave_orig)(int) = NULL;
static bool GenericSave_hook(int slot)
{
    // Capture any vehicles currently parked inside a garage before the game save.
    // Do not clear a valid backup just because a garage is temporarily empty after load.
    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        if(!CanStore(e->gtype)) continue;
        std::vector<CVehicle*> parked;
        CollectCarsInside(e, parked);
        if(!parked.empty()) RefreshBackup(e);
        else if(e->nearNow && e->refreshAllowed) RefreshBackup(e);
    }
    bool ok = GenericSave_orig(slot);
    if(ok)
    {
        const char* name = (const char*)CGenericGameStorage::ms_SaveFileNameJustSaved;
        LogInfo("Save finished, file '%s'", name ? name : "(null)");
        WriteSidecar(name && name[0] ? name : "unknown");
    }
    return ok;
}

// Dying / getting arrested clears the world for the respawn. Update the backup first, then forget the "near" state so
// the cars are checked (and recreated if missing) when the player gets back to the garage.
static void (*ArrestedOrDied_orig)() = NULL;
static void ArrestedOrDied_hook()
{
    for(size_t i = 0; i < g_Garages.size(); ++i)
    {
        ExtGarage* e = g_Garages[i];
        if(!CanStore(e->gtype)) continue;
        if(e->nearNow && e->refreshAllowed) RefreshBackup(e);
        e->nearNow = false;
    }
    ArrestedOrDied_orig();
}

static bool (*GenericLoad_orig)(bool&) = NULL;
static bool GenericLoad_hook(bool& wrongVersion)
{
    bool ok = GenericLoad_orig(wrongVersion);
    if(ok)
    {
        const char* name = (const char*)CGenericGameStorage::ms_LoadFileName;
        LogInfo("Load finished, file '%s'", name ? name : "(null)");
        ReadSidecar(name && name[0] ? name : "unknown");
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Stage 2: script opcodes
// ---------------------------------------------------------------------------------------------
static void UpdateCompare(CRunningScript* s, bool b) { s->UpdateCompareFlag(b ? 1 : 0); }

static int CountTouching(ExtGarage* e, bool cars, bool peds, CVehicle* exceptVeh, CPed* exceptPed)
{
    int n = 0;
    if(cars) PoolUtils::ForEachVehicle([&](CVehicle* v) {
        if(v && v != exceptVeh && PointInside(e->g, v->GetPosition(), 1.0f)) ++n; });
    if(peds) PoolUtils::ForEachPed([&](CPed* p) {
        if(p && p != exceptPed && PointInside(e->g, p->GetPosition(), 1.0f)) ++n; });
    return n;
}

static void PushOut(ExtGarage* e, CVehicle* except)
{
    CGarage* g = e->g;
    PoolUtils::ForEachVehicle([&](CVehicle* v) {
        if(!v || v == except) return;
        CVector& p = v->GetPosition();
        if(!InDoorStrip(g, p)) return;
        float u, vv; ToLocal(g, p.x, p.y, u, vv);
        float move = vv + 4.0f; // out of the garage along the depth axis
        p.x -= g->Delta2X * move; p.y -= g->Delta2Y * move;
    });
}

static void RemoveBlockingNotInside(ExtGarage* e)
{
    std::vector<CVehicle*> kill;
    PoolUtils::ForEachVehicle([&](CVehicle* v) {
        if(!v || v == PlayerVeh()) return;
        if(InDoorStrip(e->g, v->GetPosition()) && !PointInside(e->g, v->GetPosition(), -0.5f)) kill.push_back(v);
    });
    for(size_t i = 0; i < kill.size(); ++i) DeleteVehicle(kill[i]);
}

static void SetStyleBit(CRunningScript* s, ExtGarage* e, unsigned bit)
{
    if(s->m_bNotFlag) e->style &= ~bit; else e->style |= bit;
}

static void GrgxCommand(CRunningScript* s, ExtGarage* e, int cmd)
{
    switch(cmd)
    {
        case CMD_DESTROY: if(e->byScript) DestroyExt(e); break;
        case CMD_IS_BY_SCRIPT: UpdateCompare(s, e->byScript); break;
        case CMD_CAN_STORE: UpdateCompare(s, CanStore(e->gtype)); break;
        case CMD_PLAYER_ENTIRELY_INSIDE: { CVehicle* v = PlayerVeh(); CVector p = FindPlayerCoors(-1);
            UpdateCompare(s, v ? VehInside(e, v) : PointInside(e->g, p, -0.3f)); break; }
        case CMD_ANY_CAR_BLOCKING: UpdateCompare(s, AnyVehicleInStrip(e, true)); break;
        case CMD_REMOVE_BLOCKING_NOT_INSIDE: RemoveBlockingNotInside(e); break;
        case CMD_PUSH_OUT: PushOut(e, NULL); break;
        case CMD_PUSH_OUT_BUT_TARGET: PushOut(e, e->target); break;
        case CMD_ANYTHING_TOUCHING: UpdateCompare(s, CountTouching(e, true, true, NULL, NULL) > 0); break;
        case CMD_ANY_CAR_TOUCHING: UpdateCompare(s, CountTouching(e, true, false, NULL, NULL) > 0); break;
        case CMD_ANY_PED_TOUCHING: UpdateCompare(s, CountTouching(e, false, true, NULL, NULL) > 0); break;
        case CMD_ANY_CAR_TOUCHING_BUT_TARGET: UpdateCompare(s, CountTouching(e, true, false, e->target, NULL) > 0); break;
        case CMD_ANY_PED_TOUCHING_BUT_PLAYER: UpdateCompare(s, CountTouching(e, false, true, NULL, FindPlayerPed(-1)) > 0); break;
        case CMD_STATIC_PLAYER_CAR_INSIDE: UpdateCompare(s, e->g->IsStaticPlayerCarEntirelyInside()); break;
        case CMD_IS_HIDEOUT: UpdateCompare(s, e->gtype == GRGX_HIDEOUT); break;
        case CMD_CLEAR_STORED: ClearStored(e); break;
        case CMD_TIDY_UP: case CMD_TIDY_UP_CLOSE: break; // not implemented (cosmetic in the original)
        case CMD_STYLE_UP: SetStyleBit(s, e, DS_OPENS_UP); break;
        case CMD_STYLE_ROTATE: SetStyleBit(s, e, DS_ROTATES); break;
        case CMD_STYLE_GOES_IN: SetStyleBit(s, e, DS_GOES_IN); break;
        case CMD_STYLE_SLOW: SetStyleBit(s, e, DS_OPENS_SLOW); break;
        case CMD_STYLE_TOSIDE: SetStyleBit(s, e, DS_TO_SIDE); break;
        case CMD_DEPENDS_ON_THREAD: if(e->byScript) e->dependsOnThread = true; break;
        case CMD_DONT_SAVE: if(e->byScript) e->dontSave = true; break;
        default: LogError("Unknown GRGX command %d", cmd); break;
    }
}

// opcode ranges (decimal): 500-599 (0219,021B,021C) 600-699 (0299,02B9) 700-799 (02FA)
//                          800-899 (0329,0360,0361) 900-999 (03B0,03B1,03BB,03DA) 1400-1499 (057A)
typedef i8 (*ProcCmd_t)(CRunningScript*, int);
static ProcCmd_t Proc500_orig, Proc600_orig, Proc700_orig, Proc800_orig, Proc900_orig, Proc1400_orig;

static void ReadName(CRunningScript* s, char* out) { s->ReadTextLabelFromScript(out, 8); out[7] = 0; }

// returns true if we handled the opcode. If it is not ours the script IP is rewound so the game can parse it.
static bool HandleCommand(CRunningScript* s, int cmd)
{
    unsigned char* ip = s->m_pCurrentIP;
    char name[12] = {0};

    switch(cmd)
    {
        case 0x0219: // CREATE_GARAGE x1 y1 z1 fx fy x2 y2 z2 type name
        {
            s->CollectParameters(9);
            int type = ScriptParams[8].iParam;
            bool grgx = type < 0;
            if(!grgx && !kTakeOverVanillaScriptGarages) { s->m_pCurrentIP = ip; return false; }
            float v[8]; for(int i = 0; i < 8; ++i) v[i] = ScriptParams[i].fParam;
            ReadName(s, name);
            if(FindExt(name)) { LogInfo("CREATE_GARAGE: '%s' already exists", name); return true; }
            ExtGarage* e = AddExtGarage(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], -1, name, 0,
                                        grgx ? -type : GRGX_NULL, DS_OPENS_UP, true);
            if(e && !grgx) TranslateVanillaType(e, type);
            return true;
        }
        case 0x021B: // SET_TARGET_CAR_FOR_MISSION_GARAGE name car
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            s->CollectParameters(1);
            int handle = ScriptParams[0].iParam;
            e->target = (handle == -1) ? NULL : PoolUtils::GetAtRef(CPools::ms_pVehiclePool, handle);
            e->dropped = false;
            return true;
        }
        case 0x021C: // IS_CAR_IN_MISSION_GARAGE name
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            UpdateCompare(s, e->dropped || (e->target && VehInside(e, e->target)));
            return true;
        }
        case 0x0299: case 0x02B9: // ACTIVATE / DEACTIVATE_GARAGE
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            e->g->Flags.bDeActivated = (cmd == 0x02B9) ? 1 : 0;
            return true;
        }
        case 0x02FA: // CHANGE_GARAGE_TYPE / GRGX_COMMAND name int
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            s->CollectParameters(1);
            int t = ScriptParams[0].iParam;
            if(!e)
            {
                if(t == CMD_EXISTS) { UpdateCompare(s, VanillaGarageExists(name)); return true; }
                s->m_pCurrentIP = ip; return false;
            }
            if(t <= -10000) { if(t == CMD_EXISTS) UpdateCompare(s, true); else GrgxCommand(s, e, t); }
            else if(t < 0)  SetType(e, -t);
            else            TranslateVanillaType(e, t);
            return true;
        }
        case 0x0329: // HAS_RESPRAY_HAPPENED name
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            UpdateCompare(s, e->resprayHappened); e->resprayHappened = false;
            return true;
        }
        case 0x0360: case 0x0361: // OPEN / CLOSE_GARAGE
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            if(cmd == 0x0360) GrgxOpenDoor(e); else GrgxCloseDoor(e);
            return true;
        }
        case 0x03B0: case 0x03B1: // IS_GARAGE_OPEN / CLOSED
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            UpdateCompare(s, e->g->State == (cmd == 0x03B0 ? GD_OPEN : GD_CLOSED));
            return true;
        }
        case 0x03BB: // SET_GARAGE_DOOR_TO_ROTATE
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            e->style = DS_OPENS_UP | DS_ROTATES; return true;
        }
        case 0x03DA: // SET_GARAGE_CAMERA_FOLLOWS_PLAYER
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            e->cameraFollows = true; return true;
        }
        case 0x057A: // SET_GARAGE_MAX_CARS_TO name n
        {
            ReadName(s, name); ExtGarage* e = FindExt(name);
            if(!e) { s->m_pCurrentIP = ip; return false; }
            s->CollectParameters(1);
            int n = ScriptParams[0].iParam;
            if(CanStore(e->gtype) && n > 0 && n < 256) { e->maxCars = n; e->stored.resize(n); }
            return true;
        }
    }
    return false;
}

#define OPCODE_HOOK(NAME, RANGE_LO, RANGE_HI)                                    \
    static i8 NAME##_hook(CRunningScript* s, int cmd)                            \
    {                                                                            \
        if(cmd >= RANGE_LO && cmd <= RANGE_HI && HandleCommand(s, cmd)) return 0;\
        return NAME##_orig(s, cmd);                                              \
    }

OPCODE_HOOK(Proc500,  0x0219, 0x021C)
OPCODE_HOOK(Proc600,  0x0299, 0x02B9)
OPCODE_HOOK(Proc700,  0x02FA, 0x02FA)
OPCODE_HOOK(Proc800,  0x0329, 0x0361)
OPCODE_HOOK(Proc900,  0x03B0, 0x03DA)
OPCODE_HOOK(Proc1400, 0x057A, 0x057A)

// ---------------------------------------------------------------------------------------------
// CGarages::Update hook: our garages are processed at the same point of the frame as the game's own
static bool g_UsingUpdateHook = false;
static void (*GaragesUpdate_orig)() = NULL;
static void GaragesUpdate_hook() { GaragesUpdate_orig(); ProcessExtGarages(); }

// Mod entry
// ---------------------------------------------------------------------------------------------
static bool HookSym(const char* sym, void* detour, void** orig)
{
    void* target = GetMainLibrarySymbol(sym);
    if(!target) { LogError("Symbol not found: %s", sym); return false; }
    aml->Hook(target, detour, orig);
    LogInfo("Hooked %s", sym);
    return true;
}

ON_MOD_LOAD()
{
    logger->SetTag("GarageExtender");
    LogInit();
    g_SAUtils = (ISAUtils*)GetInterface("SAUtils");
    LogInfo("SAUtils interface: %s", g_SAUtils ? "available" : "not available (vehicle restoration disabled until installed)");
    LogInfo("GarageExtender 1.0 (all stages, untested) loading; sizeof(CGarage)=%d sizeof(CStoredCar)=%d",
                 (int)sizeof(CGarage), (int)sizeof(CStoredCar));

    g_NativeCtor = GetMainLibrarySymbol<VoidThis_t>("_ZN7CGarageC2Ev");
    if(!g_NativeCtor) g_NativeCtor = GetMainLibrarySymbol<VoidThis_t>("_ZN7CGarageC1Ev");
    g_NativeVehDelete = GetMainLibrarySymbol<VoidThis_t>("_ZN8CVehicleD0Ev");
    LogInfo("CGarage ctor: %s, CVehicle deleting dtor: %s", g_NativeCtor ? "found" : "NOT found",
                 g_NativeVehDelete ? "found" : "NOT found (using vtable slot 1)");

    HookSym("_ZN11CFileLoader10LoadGarageEPKc", (void*)LoadGarage_hook, (void**)&LoadGarage_orig);
    g_UsingUpdateHook = HookSym("_ZN8CGarages6UpdateEv", (void*)GaragesUpdate_hook, (void**)&GaragesUpdate_orig);
    HookSym("_ZN8CGarages26IsPointInAGarageCameraZoneE7CVector", (void*)CamZone_hook, (void**)&CamZone_orig);
    HookSym("_ZN7CObject26ProcessGarageDoorBehaviourEv", (void*)ProcessGarageDoor_hook, (void**)&ProcessGarageDoor_orig);
    HookSym("_ZN8CGarages20PlayerArrestedOrDiedEv", (void*)ArrestedOrDied_hook, (void**)&ArrestedOrDied_orig);
    HookSym("_ZN19CGenericGameStorage11GenericSaveEi", (void*)GenericSave_hook, (void**)&GenericSave_orig);
    HookSym("_ZN19CGenericGameStorage11GenericLoadERb", (void*)GenericLoad_hook, (void**)&GenericLoad_orig);

    HookSym("_ZN14CRunningScript23ProcessCommands500To599Ei",   (void*)Proc500_hook,  (void**)&Proc500_orig);
    HookSym("_ZN14CRunningScript23ProcessCommands600To699Ei",   (void*)Proc600_hook,  (void**)&Proc600_orig);
    HookSym("_ZN14CRunningScript23ProcessCommands700To799Ei",   (void*)Proc700_hook,  (void**)&Proc700_orig);
    HookSym("_ZN14CRunningScript23ProcessCommands800To899Ei",   (void*)Proc800_hook,  (void**)&Proc800_orig);
    HookSym("_ZN14CRunningScript23ProcessCommands900To999Ei",   (void*)Proc900_hook,  (void**)&Proc900_orig);
    HookSym("_ZN14CRunningScript25ProcessCommands1400To1499Ei", (void*)Proc1400_hook, (void**)&Proc1400_orig);

    Events::gameProcessEvent += []() { if(!g_UsingUpdateHook) ProcessExtGarages(); };
    Events::reInitGameEvent  += []() { ResetExtGarages(); };
    Events::restartGameEvent += []() { ResetExtGarages(); };
    Events::vehicleDtorEvent += [](CVehicle* v) {
        for(size_t i = 0; i < g_Garages.size(); ++i) if(g_Garages[i]->target == v) g_Garages[i]->target = NULL;
    };
}