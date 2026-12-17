// avr.dll - shared helpers.
#pragma once

#include <windows.h>

#include <cstdint>

#define AVR_DLL_VERSION "2.1.0"

namespace avr {

void logf(const char* fmt, ...);

inline bool validPtr(uintptr_t p) { return p > 0x10000 && p < 0x7FFF0000 && (p & 3) == 0; }

template <typename T>
inline T rd(uintptr_t a) { return *reinterpret_cast<const T*>(a); }

namespace addr {
constexpr uintptr_t GetActiveCamera = 0x4818F0;  // CCamera* __cdecl()
constexpr uintptr_t CameraOnFrame = 0x511BC0;    // uint32 __fastcall(unused, CCamera*) - once per frame
constexpr uintptr_t RenderWorld = 0x482D70;      // CGWorldFrame::RenderWorld: the whole 3D frame
constexpr uintptr_t WeatherRender = 0x67C720;    // after the opaque world, before liquids and transparent passes
constexpr uintptr_t ReleaseResources = 0x599900; // CGxDeviceD3d::ReleaseResources(flag): 1 = device destroyed
constexpr uintptr_t GxDevicePtr = 0xC0ED38;      // CGxDevice*; IDirect3DDevice9* at +0x38A8
constexpr uintptr_t GxD3dDeviceOff = 0x38A8;
}  // namespace addr

// Ground decals (decals.cpp)
namespace decals {
bool installHooks();
void begin(double cx, double cy, double half, double zMid, double zBand);
void tri(const float x[3], const float y[3], uint32_t argb);
void line(float x1, float y1, float x2, float y2, float width, uint32_t argb);
void triZ(const float x[3], const float y[3], const float z[3], uint32_t argb);
void lineZ(float x1, float y1, float z1, float x2, float y2, float z2, float width, uint32_t argb);
void end();
void clear();
bool set(const char* name, double value);
bool get(const char* name, double& value);
struct Status {
  bool deviceHooked;
  int redrawn;      // world draws that got the decal layer last frame
  int tris;         // triangles in the decal texture
  bool active;      // decals were drawn last frame
  const char* note; // why not, when not
  bool screen;      // the screen-space pass ran
  bool mesh;        // the 3D mesh was drawn
};
Status status();
}  // namespace decals

}  // namespace avr
