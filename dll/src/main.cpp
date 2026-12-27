// avr.dll: AVR's helper DLL for the WoW 1.12.1 (build 5875) client (formerly CamInfo.dll).
//
// Loaded through VanillaFixes' dlls.txt, like nampower or UnitXP_SP3. It registers two global tables in the
// interface's Lua state: `CamInfo` (the live camera) and `AVRDecals` (shapes projected onto the ground, see
// decals.cpp).
//
//   CamInfo.Get()  -> x, y, z,  fx, fy, fz,  rx, ry, rz,  ux, uy, uz,  fov, aspect, near
//       The camera as the game renders it this frame: after collision, smoothing and other DLLs' changes
//       (UnitXP_SP3's height, side and pitch). Position in world yards, in the same frame as UnitPosition
//       (x north, y west, z up). f/r/u are unit vectors: forward, the camera's "right" row of its matrix
//       (it points to the screen's LEFT, see the README), and up. fov is in radians, aspect is
//       width / height. nil when there is no camera (character select, loading).
//   CamInfo.Project(x, y, z) -> sx, sy, depth
//       Where a world point lands on the screen: sx, sy from -1 to 1 across the 3D view (left to right,
//       bottom to top), depth in yards along the view. nil when the point is behind the near plane.
//   CamInfo.Field(offset) -> number
//       The float at camera + offset (0..0x1FC, multiple of 4), for research. nil without a camera.
//   CamInfo.Frame() -> number of camera updates so far (one per rendered frame)
//   CamInfo.OnFrame = function() ... end
//       Optional. Called right after the game updates the camera each frame, before the frame is drawn.
//       OnUpdate scripts run BEFORE the camera update, so anything placed from OnUpdate uses the previous
//       frame's camera and trails it by a frame while the view turns. Place screen-space things here instead.
//       Errors show like any script error.
//   CamInfo.Trace(x1, y1, z1, x2, y2, z2) -> hx, hy, hz, fraction
//       The first terrain or building surface on the segment (the client's CWorld::Intersect with the flags
//       UnitXP_SP3 uses for line of sight). nil when nothing is hit, there is no world, or the segment is longer
//       than 150 yards (longer queries have crashed the client).
//   CamInfo.Ground(x, y, zTop, zBottom) -> z
//       Height of the first surface straight down from zTop to zBottom; nil when there is none.
//   CamInfo.Version -> the DLL version
//
//   AVRDecals.Begin(cx, cy, half, zMid, zBand)   start a new set of shapes: a square of the map
//       (cx +- half, cy +- half yards) and the heights that take them (zMid +- zBand)
//   AVRDecals.Tri(x1, y1, x2, y2, x3, y3, r, g, b, a)    a filled triangle (map x/y, colour 0..1)
//   AVRDecals.Line(x1, y1, x2, y2, width, r, g, b, a)    a line, width in yards
//   AVRDecals.Tri3(x1, y1, z1, x2, y2, z2, x3, y3, z3, r, g, b, a) / Line3(x1, y1, z1, x2, y2, z2, width,
//       r, g, b, a)   the same with heights, for the 3D mesh
//   AVRDecals.End()      shows the set from the next frame on (until the next End or Clear)
//   AVRDecals.Clear()    no shapes
//   AVRDecals.Status()   -> hooked, redrawn, tris, active, note, screen, mesh: what the last frame drew
//   AVRDecals.Set(name, value) / Get(name)   "enabled", "ground", "screen", "mesh3d" (0/1), "size" (texture
//       512..4096), "slopeLo", "slopeHi"
//
// Like UnitXP_SP3, SuperWoW and SeasonFX, it turns off the client's "Lua C functions must be inside WoW.exe"
// check (0x42A320) so Lua can call it. Hooks of DLLs that do the same chain.

#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "MinHook.h"
#include "common.h"

#define CAMINFO_VERSION AVR_DLL_VERSION

namespace avr {
FILE* g_log = nullptr;

void logf(const char* fmt, ...) {
  if (!g_log) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  std::fprintf(g_log, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
  va_list ap;
  va_start(ap, fmt);
  std::vfprintf(g_log, fmt, ap);
  va_end(ap);
  std::fputc('\n', g_log);
  std::fflush(g_log);
}
}  // namespace avr

using avr::logf;
using avr::g_log;

namespace {

// ---------------------------------------------------------------- client addresses (1.12.1.5875)
constexpr uintptr_t kGetActiveCamera = 0x4818F0;      // CCamera* __cdecl()
constexpr uintptr_t kCameraOnFrame = 0x511BC0;        // uint32 __fastcall(unused, CCamera*) - once per frame
constexpr uintptr_t kCheckFunctionPointer = 0x42A320; // "Lua C functions must be inside WoW.exe"
constexpr uintptr_t kGetContext = 0x7040D0;           // lua_State* __cdecl() - the interface's Lua state
constexpr uintptr_t kGetTop = 0x6F3070;
constexpr uintptr_t kSetTop = 0x6F3080;
constexpr uintptr_t kType = 0x6F3400;
constexpr uintptr_t kToNumber = 0x6F3620;
constexpr uintptr_t kPushNil = 0x6F37F0;
constexpr uintptr_t kPushNumber = 0x6F3810;
constexpr uintptr_t kPushString = 0x6F3890;
constexpr uintptr_t kGetTable = 0x6F3A40;
constexpr uintptr_t kSetTable = 0x6F3E20;
constexpr uintptr_t kOpenLib = 0x6F4DC0;
constexpr uintptr_t kRawGetI = 0x6F3BC0;
constexpr uintptr_t kPCall = 0x6F41A0;
constexpr uintptr_t kErrorHandlerRef = 0x8722C8;  // registry ref of the client's script error handler
constexpr uintptr_t kScriptState = 0xCEEAC0;      // script execution state (as UnitXP_SP3's timers use it)
constexpr uintptr_t kScriptDepth = 0xCEEAC4;

// CCamera fields
constexpr uintptr_t kCamPos = 0x08;     // C3Vector
constexpr uintptr_t kCamMatrix = 0x14;  // 3x3 floats: forward, right, up
constexpr uintptr_t kCamNear = 0x38;
constexpr uintptr_t kCamFov = 0x40;
constexpr uintptr_t kCamAspect = 0x44;

typedef int(__fastcall* LuaCFunction)(void* L);
struct LuaReg {
  const char* name;
  LuaCFunction func;
};

const auto pGetActiveCamera = reinterpret_cast<uintptr_t(__cdecl*)()>(kGetActiveCamera);
const auto pGetContext = reinterpret_cast<void*(__cdecl*)()>(kGetContext);
const auto pGetTop = reinterpret_cast<int(__fastcall*)(void*)>(kGetTop);
const auto pSetTop = reinterpret_cast<void(__fastcall*)(void*, int)>(kSetTop);
const auto pType = reinterpret_cast<int(__fastcall*)(void*, int)>(kType);
const auto pToNumber = reinterpret_cast<double(__fastcall*)(void*, int)>(kToNumber);
const auto pPushNil = reinterpret_cast<void(__fastcall*)(void*)>(kPushNil);
const auto pPushNumber = reinterpret_cast<void(__fastcall*)(void*, double)>(kPushNumber);
const auto pPushString = reinterpret_cast<void(__fastcall*)(void*, const char*)>(kPushString);
const auto pGetTable = reinterpret_cast<void(__fastcall*)(void*, int)>(kGetTable);
const auto pSetTable = reinterpret_cast<void(__fastcall*)(void*, int)>(kSetTable);
const auto pRawGetI = reinterpret_cast<void(__fastcall*)(void*, int, int)>(kRawGetI);
const auto pPCall = reinterpret_cast<int(__fastcall*)(void*, int, int, int)>(kPCall);
const auto pToString = reinterpret_cast<const char*(__fastcall*)(void*, int)>(0x6F3690);
const auto pPushBoolean = reinterpret_cast<void(__fastcall*)(void*, int)>(0x6F39F0);
const auto pOpenLib = reinterpret_cast<void(__fastcall*)(void*, const char*, const LuaReg*, int)>(kOpenLib);

constexpr int kGlobals = -10001;
constexpr int kRegistry = -10000;
constexpr int kTNil = 0, kTNumber = 3, kTString = 4, kTTable = 5, kTFunction = 6;

// ---------------------------------------------------------------- log (avr.log next to WoW.exe)
void openLog() {
  char path[MAX_PATH];
  DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
  while (n > 0 && path[n - 1] != '\\' && path[n - 1] != '/') --n;
  if (n + 8 >= MAX_PATH) return;
  std::memcpy(path + n, "avr.log", 8);
  g_log = std::fopen(path, "wb");
}

// ---------------------------------------------------------------- camera access
bool validPtr(uintptr_t p) { return p > 0x10000 && p < 0x7FFF0000 && (p & 3) == 0; }

uintptr_t camera() {
  uintptr_t c = pGetActiveCamera();
  return validPtr(c) ? c : 0;
}

float field(uintptr_t cam, uintptr_t off) { return *reinterpret_cast<const float*>(cam + off); }

// ---------------------------------------------------------------- Lua functions
int __fastcall lGet(void* L) {
  uintptr_t c = camera();
  if (!c) {
    pPushNil(L);
    return 1;
  }
  for (uintptr_t off = kCamPos; off < kCamPos + 12; off += 4) pPushNumber(L, field(c, off));
  for (uintptr_t off = kCamMatrix; off < kCamMatrix + 36; off += 4) pPushNumber(L, field(c, off));
  pPushNumber(L, field(c, kCamFov));
  pPushNumber(L, field(c, kCamAspect));
  pPushNumber(L, field(c, kCamNear));
  return 15;
}

int __fastcall lProject(void* L) {
  uintptr_t c = camera();
  if (!c || pGetTop(L) < 3 || pType(L, 1) != kTNumber || pType(L, 2) != kTNumber || pType(L, 3) != kTNumber) {
    pPushNil(L);
    return 1;
  }
  const float* m = reinterpret_cast<const float*>(c + kCamMatrix);
  double dx = pToNumber(L, 1) - field(c, kCamPos);
  double dy = pToNumber(L, 2) - field(c, kCamPos + 4);
  double dz = pToNumber(L, 3) - field(c, kCamPos + 8);
  double depth = dx * m[0] + dy * m[1] + dz * m[2];
  double nearClip = field(c, kCamNear);
  if (!(depth > (nearClip > 0.0 ? nearClip : 0.01))) {
    pPushNil(L);
    return 1;
  }
  double side = dx * m[3] + dy * m[4] + dz * m[5];  // + = screen left
  double up = dx * m[6] + dy * m[7] + dz * m[8];
  double aspect = field(c, kCamAspect);
  if (!(aspect > 0.1)) aspect = 4.0 / 3.0;
  // The client's vertical view angle is fov / sqrt(1 + aspect^2) (checked in game against SuperWoW's
  // CursorPosition).
  double tanHalfV = std::tan(field(c, kCamFov) * 0.5 / std::sqrt(1.0 + aspect * aspect));
  if (!(tanHalfV > 1e-4)) {
    pPushNil(L);
    return 1;
  }
  pPushNumber(L, -side / depth / (tanHalfV * aspect));
  pPushNumber(L, up / depth / tanHalfV);
  pPushNumber(L, depth);
  return 3;
}

int __fastcall lField(void* L) {
  uintptr_t c = camera();
  if (!c || pGetTop(L) < 1 || pType(L, 1) != kTNumber) {
    pPushNil(L);
    return 1;
  }
  double o = pToNumber(L, 1);
  if (!(o >= 0 && o < 0x200)) {
    pPushNil(L);
    return 1;
  }
  uintptr_t off = static_cast<uintptr_t>(o) & ~static_cast<uintptr_t>(3);
  pPushNumber(L, field(c, off));
  return 1;
}

// CWorld::Intersect (TraceWorldSegment); SeasonFX and UnitXP_SP3 call it the same way.
typedef bool(__fastcall* IntersectFn)(const float* p1, const float* p2, int ignored, float* hit, float* distance,
                                      uint32_t flags);
const auto pIntersect = reinterpret_cast<IntersectFn>(0x672170);
constexpr uint32_t kTraceFlags = 0x100111;  // terrain and buildings; 0x100171 crashes in some dungeons
constexpr double kMaxTrace = 150.0;

// The hit point, or false. Only while a world is shown (a camera exists).
bool trace(const float* p1, const float* p2, float* hit, float* frac) {
  if (!camera()) return false;
  double dx = p2[0] - p1[0], dy = p2[1] - p1[1], dz = p2[2] - p1[2];
  double len = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (!(len > 0.001 && len <= kMaxTrace)) return false;
  for (int i = 0; i < 3; ++i) {
    if (!(std::fabs(p1[i]) < 100000.0f && std::fabs(p2[i]) < 100000.0f)) return false;
  }
  float dist = 1.0f;
  hit[0] = hit[1] = hit[2] = 0.0f;
  if (!pIntersect(p1, p2, 0, hit, &dist, kTraceFlags)) return false;
  if (!(dist >= 0.0f && dist <= 1.0f)) return false;
  *frac = dist;
  return true;
}

int __fastcall lTrace(void* L) {
  float p1[3], p2[3], hit[3], frac;
  bool ok = pGetTop(L) >= 6;
  for (int i = 0; ok && i < 6; ++i) {
    if (pType(L, i + 1) != kTNumber) ok = false;
    else (i < 3 ? p1[i] : p2[i - 3]) = (float)pToNumber(L, i + 1);
  }
  if (!ok || !trace(p1, p2, hit, &frac)) {
    pPushNil(L);
    return 1;
  }
  pPushNumber(L, hit[0]);
  pPushNumber(L, hit[1]);
  pPushNumber(L, hit[2]);
  pPushNumber(L, frac);
  return 4;
}

int __fastcall lGround(void* L) {
  bool ok = pGetTop(L) >= 4;
  for (int i = 1; ok && i <= 4; ++i) ok = pType(L, i) == kTNumber;
  float p1[3], p2[3], hit[3], frac;
  if (ok) {
    p1[0] = p2[0] = (float)pToNumber(L, 1);
    p1[1] = p2[1] = (float)pToNumber(L, 2);
    p1[2] = (float)pToNumber(L, 3);
    p2[2] = (float)pToNumber(L, 4);
  }
  if (!ok || !trace(p1, p2, hit, &frac)) {
    pPushNil(L);
    return 1;
  }
  pPushNumber(L, p1[2] + (p2[2] - p1[2]) * frac);
  return 1;
}

uint32_t g_frames = 0;

int __fastcall lFrame(void* L) {
  pPushNumber(L, g_frames);
  return 1;
}

const LuaReg kFunctions[] = {
    {"Frame", &lFrame},
    {"Get", &lGet},
    {"Project", &lProject},
    {"Field", &lField},
    {"Trace", &lTrace},
    {"Ground", &lGround},
    {nullptr, nullptr},
};

// ---------------------------------------------------------------- AVRDecals

double num(void* L, int i) { return pType(L, i) == kTNumber ? pToNumber(L, i) : 0.0; }

uint32_t colourAt(void* L, int i) {
  auto c = [&](int k) {
    double v = pGetTop(L) >= k && pType(L, k) == kTNumber ? pToNumber(L, k) : 1.0;
    if (!(v > 0)) v = 0;
    if (v > 1) v = 1;
    return (uint32_t)(v * 255.0 + 0.5);
  };
  return (c(i + 3) << 24) | (c(i) << 16) | (c(i + 1) << 8) | c(i + 2);
}

int __fastcall dBegin(void* L) {
  avr::decals::begin(num(L, 1), num(L, 2), num(L, 3), num(L, 4), num(L, 5));
  return 0;
}

int __fastcall dTri(void* L) {
  float x[3] = {(float)num(L, 1), (float)num(L, 3), (float)num(L, 5)};
  float y[3] = {(float)num(L, 2), (float)num(L, 4), (float)num(L, 6)};
  avr::decals::tri(x, y, colourAt(L, 7));
  return 0;
}

int __fastcall dLine(void* L) {
  avr::decals::line((float)num(L, 1), (float)num(L, 2), (float)num(L, 3), (float)num(L, 4), (float)num(L, 5),
                    colourAt(L, 6));
  return 0;
}

int __fastcall dTri3(void* L) {
  float x[3] = {(float)num(L, 1), (float)num(L, 4), (float)num(L, 7)};
  float y[3] = {(float)num(L, 2), (float)num(L, 5), (float)num(L, 8)};
  float z[3] = {(float)num(L, 3), (float)num(L, 6), (float)num(L, 9)};
  avr::decals::triZ(x, y, z, colourAt(L, 10));
  return 0;
}

int __fastcall dLine3(void* L) {
  avr::decals::lineZ((float)num(L, 1), (float)num(L, 2), (float)num(L, 3), (float)num(L, 4), (float)num(L, 5),
                     (float)num(L, 6), (float)num(L, 7), colourAt(L, 8));
  return 0;
}

int __fastcall dEnd(void*) {
  avr::decals::end();
  return 0;
}

int __fastcall dClear(void*) {
  avr::decals::clear();
  return 0;
}

int __fastcall dStatus(void* L) {
  avr::decals::Status s = avr::decals::status();
  pPushBoolean(L, s.deviceHooked);
  pPushNumber(L, s.redrawn);
  pPushNumber(L, s.tris);
  pPushBoolean(L, s.active);
  pPushString(L, s.note ? s.note : "");
  pPushBoolean(L, s.screen);
  pPushBoolean(L, s.mesh);
  return 7;
}

int __fastcall dSet(void* L) {
  bool ok = pGetTop(L) >= 2 && pType(L, 1) == kTString && pType(L, 2) == kTNumber &&
            avr::decals::set(pToString(L, 1), pToNumber(L, 2));
  pPushBoolean(L, ok);
  return 1;
}

int __fastcall dGet(void* L) {
  double v;
  if (pGetTop(L) >= 1 && pType(L, 1) == kTString && avr::decals::get(pToString(L, 1), v))
    pPushNumber(L, v);
  else
    pPushNil(L);
  return 1;
}

const LuaReg kDecalFunctions[] = {
    {"Begin", &dBegin}, {"Tri", &dTri},       {"Line", &dLine}, {"Tri3", &dTri3}, {"Line3", &dLine3}, {"End", &dEnd},
    {"Clear", &dClear}, {"Status", &dStatus}, {"Set", &dSet},   {"Get", &dGet},
    {nullptr, nullptr},
};

// ---------------------------------------------------------------- registration
void* g_registeredIn = nullptr;

void ensureRegistered() {
  void* L = pGetContext();
  if (!validPtr(reinterpret_cast<uintptr_t>(L))) return;
  if (L == g_registeredIn) {
    // A /reload makes a new state at the same address sometimes; look the table up to be sure.
    pPushString(L, "CamInfo");
    pGetTable(L, kGlobals);
    bool present = pType(L, -1) != kTNil;
    pSetTop(L, -2);
    if (present) return;
  }
  int top = pGetTop(L);
  pOpenLib(L, "CamInfo", kFunctions, 0);  // leaves the table on the stack
  pPushString(L, "Version");
  pPushString(L, CAMINFO_VERSION);
  pSetTable(L, -3);
  pSetTop(L, top);
  pOpenLib(L, "AVRDecals", kDecalFunctions, 0);
  pPushString(L, "Version");
  pPushString(L, CAMINFO_VERSION);
  pSetTable(L, -3);
  pSetTop(L, top);
  g_registeredIn = L;
  logf("CamInfo and AVRDecals registered in Lua state %p", L);
}

// Calls CamInfo.OnFrame() when it is a function, under the client's error handler.
void callOnFrame() {
  void* L = pGetContext();
  if (!validPtr(reinterpret_cast<uintptr_t>(L)) || L != g_registeredIn) return;
  int top = pGetTop(L);
  pRawGetI(L, kRegistry, *reinterpret_cast<const int*>(kErrorHandlerRef));  // top+1: error handler
  pPushString(L, "CamInfo");
  pGetTable(L, kGlobals);                                                   // top+2: CamInfo
  if (pType(L, -1) == kTTable) {
    pPushString(L, "OnFrame");
    pGetTable(L, top + 2);                                                  // top+3: CamInfo.OnFrame
    if (pType(L, -1) == kTFunction) {
      int* depth = reinterpret_cast<int*>(kScriptDepth);
      uint32_t* state = reinterpret_cast<uint32_t*>(kScriptState);
      uint32_t saved = *state;
      ++*depth;
      pPCall(L, 0, 0, top + 1);  // an error goes through the client's handler, like any script's
      *state = saved;
      if (--*depth < 0) *depth = 0;
    }
  }
  pSetTop(L, top);
}

// ---------------------------------------------------------------- hooks
typedef void(__fastcall* CheckFn)(uint32_t);
CheckFn oCheck = nullptr;
void __fastcall hkCheck(uint32_t) {}

typedef uint32_t(__fastcall* OnFrameFn)(uint32_t, uint32_t);
OnFrameFn oOnFrame = nullptr;
uint32_t __fastcall hkOnFrame(uint32_t unused, uint32_t cam) {
  uint32_t r = oOnFrame(unused, cam);
  ++g_frames;
  ensureRegistered();
  callOnFrame();
  return r;
}

bool g_installed = false;

bool hook(uintptr_t target, void* detour, void** original, const char* what) {
  uint8_t b = *reinterpret_cast<const uint8_t*>(target);
  // A normal prologue, or another DLL's hook jump.
  if (b != 0x55 && b != 0xE9 && b != 0x56 && b != 0x83) {
    logf("0x%08X (%s) starts with 0x%02X: not the 1.12.1 (5875) client", (unsigned)target, what, b);
    return false;
  }
  MH_STATUS s = MH_CreateHook(reinterpret_cast<void*>(target), detour, original);
  if (s != MH_OK) {
    logf("hook %s failed: %s", what, MH_StatusToString(s));
    return false;
  }
  return true;
}

void start() {
  openLog();
  logf("avr.dll %s loaded", CAMINFO_VERSION);
  if (MH_Initialize() != MH_OK) {
    logf("MinHook failed to start");
    return;
  }
  bool ok = hook(kCheckFunctionPointer, reinterpret_cast<void*>(&hkCheck), reinterpret_cast<void**>(&oCheck),
                 "Lua function pointer check") &&
            hook(kCameraOnFrame, reinterpret_cast<void*>(&hkOnFrame), reinterpret_cast<void**>(&oOnFrame),
                 "CCamera::OnFrame");
  if (ok && !avr::decals::installHooks()) logf("ground decals unavailable");
  if (!ok || MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
    logf("hooks not installed; avr.dll stays off");
    MH_RemoveHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    return;
  }
  g_installed = true;
  logf("ready");
}

void stop() {
  if (!g_installed) return;
  MH_DisableHook(MH_ALL_HOOKS);
  MH_Uninitialize();
  g_installed = false;
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
  if (reason == DLL_PROCESS_ATTACH) {
    DisableThreadLibraryCalls(module);
    start();
  } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
    stop();
  }
  return TRUE;
}
