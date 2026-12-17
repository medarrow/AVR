// Ground decals: AVR's shapes projected straight down onto the terrain and buildings.
//
// Lua hands over world-space triangles (map x/y and a colour) once per frame. They are drawn into a
// top-down texture that covers a square of the map around the player (the "decal texture"). Then,
// during the opaque world pass, every fixed-function draw with normals (terrain, WMO buildings; units
// and doodads use vertex shaders) is drawn a second time over itself with ZFUNC EQUAL, the decal
// texture looked up at each pixel's own map position:
//   stage 0  texcoord = camera-space position -> map x/y in the decal square: the decal colour.
//   stage 1  texcoord = camera-space normal -> how much the surface faces up: walls and cliffs fade out,
//            so a circle doesn't run down them in streaks.
//   stage 2  texcoord = camera-space position -> map z around the player's height: floors far above or
//            below (a roof over the player, a cave under the ground) don't get the shapes.
// The texture holds colour premultiplied by alpha, blended with ONE / INVSRCALPHA. Where the game's
// surface is hidden (a unit, a wall in front), the depth doesn't match and nothing is drawn. This works
// with multisampling (the method SeasonFX calls "redraw").
//
// The device's DrawIndexedPrimitive is hooked in the driver's code (MinHook), not in the vtable, as
// SeasonFX does; the hooks of both chain. State is saved and restored with state blocks.

#include <d3d9.h>

#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "MinHook.h"
#include "common.h"

namespace avr::decals {

namespace {

typedef int(__fastcall* RenderWorldFn)(void* self, void* edx);
typedef void(__fastcall* WeatherRenderFn)(void* self, void* edx);
typedef void(__fastcall* ReleaseResFn)(void* self, void* edx, int flag);
typedef HRESULT(STDMETHODCALLTYPE* DIPFn)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* ResetFn)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);

constexpr int kVtReset = 16, kVtDIP = 82;

RenderWorldFn oRenderWorld = nullptr;
WeatherRenderFn oWeatherRender = nullptr;
ReleaseResFn oReleaseRes = nullptr;
DIPFn oDIP = nullptr;
ResetFn oReset = nullptr;

IDirect3DDevice9* g_dev = nullptr;
bool g_codeHooked = false;
bool g_hookFailed = false;

// device objects
IDirect3DTexture9* g_rt = nullptr;  // the decal texture (default pool: released before a Reset)
IDirect3DSurface9* g_rtSurf = nullptr;
int g_rtSize = 0;
IDirect3DTexture9* g_slopeTex = nullptr;  // managed: 256x1 alpha ramp 0 -> 1
IDirect3DTexture9* g_bandTex = nullptr;   // managed: 256x1 alpha, 1 in the middle, 0 at both ends
IDirect3DStateBlock9* g_sbTex = nullptr;      // states for drawing into the decal texture
IDirect3DStateBlock9* g_sbTexSave = nullptr;  // the same states, captured to restore them
IDirect3DStateBlock9* g_sbDecal = nullptr;    // states for the decal redraw
IDirect3DStateBlock9* g_sbDecalSave = nullptr;
std::unordered_map<IDirect3DVertexDeclaration9*, bool> g_declHasNormal;

// settings
bool g_enabled = true;
int g_wantSize = 2048;
double g_slopeLo = 0.55, g_slopeHi = 0.75;  // n.up: below lo no decal, above hi full

// what Lua sent
struct Tri {
  float x[3], y[3];
  uint32_t argb[3];  // per corner: soft line edges fade to alpha 0
};
std::vector<Tri> g_building, g_ready;
double g_bx0 = 0, g_by0 = 0, g_bSize = 1, g_bzMid = 0, g_bzBand = 30;  // being built
double g_x0 = 0, g_y0 = 0, g_size = 1, g_zMid = 0, g_zBand = 30;       // ready
bool g_haveReady = false;
bool g_dirty = false;

// frame state
bool g_inWorld = false;
bool g_weatherDone = false;
bool g_internal = false;
bool g_frameOn = false;  // decals are drawn this frame
int g_redrawn = 0;
Status g_last{false, 0, 0, false, "not started"};
const char* g_note = "";

template <typename T>
void safeRelease(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

// ---------------------------------------------------------------- device objects

IDirect3DTexture9* makeRamp(bool band) {
  IDirect3DTexture9* t = nullptr;
  if (FAILED(g_dev->CreateTexture(256, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, nullptr))) return nullptr;
  D3DLOCKED_RECT lr;
  if (FAILED(t->LockRect(0, &lr, nullptr, 0))) {
    t->Release();
    return nullptr;
  }
  auto* p = static_cast<uint32_t*>(lr.pBits);
  for (int i = 0; i < 256; ++i) {
    double a;
    if (band) {
      double e = (i < 128 ? i : 255 - i) / 25.0;  // fades over the outer tenth of each side
      a = e > 1 ? 1 : e;
      if (i == 0 || i == 255) a = 0;  // clamp addressing repeats the edge texels: keep them empty
    } else {
      a = i / 255.0;
    }
    uint32_t A = (uint32_t)(a * 255.0 + 0.5);
    p[i] = (A << 24) | 0xFFFFFF;
  }
  t->UnlockRect(0);
  return t;
}

void releaseDefaultPool() {
  safeRelease(g_rtSurf);
  safeRelease(g_rt);
  g_rtSize = 0;
  safeRelease(g_sbTex);
  safeRelease(g_sbTexSave);
  safeRelease(g_sbDecal);
  safeRelease(g_sbDecalSave);
  g_dirty = g_haveReady;  // the texture must be drawn again
}

void releaseAll() {
  if (!g_dev) return;
  releaseDefaultPool();
  safeRelease(g_slopeTex);
  safeRelease(g_bandTex);
  g_declHasNormal.clear();
  g_dev = nullptr;
  logf("decals: the game is destroying its device; released ours");
}

bool ensureRT() {
  if (g_rt && g_rtSize == g_wantSize) return true;
  safeRelease(g_rtSurf);
  safeRelease(g_rt);
  // the decal state blocks hold the old texture
  safeRelease(g_sbDecal);
  safeRelease(g_sbDecalSave);
  if (FAILED(g_dev->CreateTexture(g_wantSize, g_wantSize, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT,
                                  &g_rt, nullptr)) ||
      FAILED(g_rt->GetSurfaceLevel(0, &g_rtSurf))) {
    safeRelease(g_rt);
    g_note = "could not create the decal texture";
    return false;
  }
  g_rtSize = g_wantSize;
  g_dirty = true;
  return true;
}

void recordTexStates(IDirect3DDevice9* d) {
  d->SetVertexShader(nullptr);
  d->SetPixelShader(nullptr);
  d->SetFVF(D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
  d->SetRenderState(D3DRS_ZENABLE, FALSE);
  d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
  d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
  d->SetRenderState(D3DRS_LIGHTING, FALSE);
  d->SetRenderState(D3DRS_FOGENABLE, FALSE);
  d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
  d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
  d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
  d->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
  d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
  d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
  d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
  d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
  d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
  d->SetRenderState(D3DRS_BLENDOPALPHA, D3DBLENDOP_ADD);
  d->SetRenderState(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
  d->SetRenderState(D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
  d->SetRenderState(D3DRS_MULTISAMPLEANTIALIAS, FALSE);
  d->SetTexture(0, nullptr);
  d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
  d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
  d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
  d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
  d->SetTextureStageState(0, D3DTSS_RESULTARG, D3DTA_CURRENT);
  d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
  d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
}

void stage(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* tex, DWORD tci, bool first, bool border) {
  d->SetTexture(s, tex);
  if (first) {
    d->SetTextureStageState(s, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(s, D3DTSS_COLORARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(s, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
    d->SetTextureStageState(s, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
  } else {
    // scale colour and alpha alike (the colour is premultiplied)
    d->SetTextureStageState(s, D3DTSS_COLOROP, D3DTOP_MODULATE);
    d->SetTextureStageState(s, D3DTSS_COLORARG1, D3DTA_TEXTURE | D3DTA_ALPHAREPLICATE);
    d->SetTextureStageState(s, D3DTSS_COLORARG2, D3DTA_CURRENT);
    d->SetTextureStageState(s, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
    d->SetTextureStageState(s, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
    d->SetTextureStageState(s, D3DTSS_ALPHAARG2, D3DTA_CURRENT);
  }
  d->SetTextureStageState(s, D3DTSS_TEXCOORDINDEX, s | tci);
  d->SetTextureStageState(s, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT2);
  d->SetTextureStageState(s, D3DTSS_RESULTARG, D3DTA_CURRENT);
  DWORD addr = border ? D3DTADDRESS_BORDER : D3DTADDRESS_CLAMP;
  d->SetSamplerState(s, D3DSAMP_ADDRESSU, addr);
  d->SetSamplerState(s, D3DSAMP_ADDRESSV, addr);
  d->SetSamplerState(s, D3DSAMP_BORDERCOLOR, 0);
  d->SetSamplerState(s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
  d->SetSamplerState(s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
  d->SetSamplerState(s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
  d->SetSamplerState(s, D3DSAMP_SRGBTEXTURE, FALSE);
}

void recordDecalStates(IDirect3DDevice9* d, bool forSave) {
  d->SetPixelShader(nullptr);
  d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
  d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
  d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
  d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
  d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
  d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
  d->SetRenderState(D3DRS_ZFUNC, D3DCMP_EQUAL);
  d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
  d->SetRenderState(D3DRS_COLORWRITEENABLE, 0x7);
  d->SetRenderState(D3DRS_FOGENABLE, FALSE);
  d->SetRenderState(D3DRS_LIGHTING, FALSE);
  d->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
  stage(d, 0, g_rt, D3DTSS_TCI_CAMERASPACEPOSITION, true, true);
  stage(d, 1, g_slopeTex, D3DTSS_TCI_CAMERASPACENORMAL, false, false);
  stage(d, 2, g_bandTex, D3DTSS_TCI_CAMERASPACEPOSITION, false, false);
  d->SetTextureStageState(3, D3DTSS_COLOROP, D3DTOP_DISABLE);
  d->SetTextureStageState(3, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
  if (forSave) {
    D3DMATRIX id{};
    id._11 = id._22 = id._33 = id._44 = 1;
    d->SetTransform(D3DTS_TEXTURE0, &id);
    d->SetTransform(D3DTS_TEXTURE1, &id);
    d->SetTransform(D3DTS_TEXTURE2, &id);
  }
}

template <typename F>
bool recordBlock(IDirect3DStateBlock9** out, F record) {
  if (FAILED(g_dev->BeginStateBlock())) return false;
  record();
  return SUCCEEDED(g_dev->EndStateBlock(out)) && *out;
}

bool ensureBlocks() {
  if (!g_slopeTex) g_slopeTex = makeRamp(false);
  if (!g_bandTex) g_bandTex = makeRamp(true);
  if (!g_slopeTex || !g_bandTex) {
    g_note = "could not create the ramp textures";
    return false;
  }
  if (g_sbTex && g_sbTexSave && g_sbDecal && g_sbDecalSave) return true;
  safeRelease(g_sbTex);
  safeRelease(g_sbTexSave);
  safeRelease(g_sbDecal);
  safeRelease(g_sbDecalSave);
  IDirect3DDevice9* d = g_dev;
  g_internal = true;
  bool ok = recordBlock(&g_sbTex, [&] { recordTexStates(d); }) &&
            recordBlock(&g_sbTexSave, [&] { recordTexStates(d); }) &&
            recordBlock(&g_sbDecal, [&] { recordDecalStates(d, false); }) &&
            recordBlock(&g_sbDecalSave, [&] { recordDecalStates(d, true); });
  g_internal = false;
  if (!ok) g_note = "could not record the state blocks";
  return ok;
}

// ---------------------------------------------------------------- the decal texture

void drawTexture() {
  if (!g_dirty || !g_haveReady) return;
  if (!ensureRT()) return;
  IDirect3DDevice9* d = g_dev;
  g_internal = true;
  IDirect3DSurface9* oldRT = nullptr;
  IDirect3DSurface9* oldDS = nullptr;
  D3DVIEWPORT9 oldVp{};
  d->GetRenderTarget(0, &oldRT);
  d->GetDepthStencilSurface(&oldDS);
  d->GetViewport(&oldVp);
  g_sbTexSave->Capture();

  d->SetRenderTarget(0, g_rtSurf);
  d->SetDepthStencilSurface(nullptr);
  D3DVIEWPORT9 vp{0, 0, (DWORD)g_rtSize, (DWORD)g_rtSize, 0.0f, 1.0f};
  d->SetViewport(&vp);
  d->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
  g_sbTex->Apply();

  struct V {
    float x, y, z, rhw;
    DWORD c;
  };
  static std::vector<V> verts;
  verts.clear();
  double k = g_rtSize / g_size;
  for (const Tri& t : g_ready) {
    for (int i = 0; i < 3; ++i) {
      // texel centres: pixel (i, j) covers map x0 + (i .. i+1) / k
      float px = (float)((t.x[i] - g_x0) * k - 0.5);
      float py = (float)((t.y[i] - g_y0) * k - 0.5);
      verts.push_back(V{px, py, 0.0f, 1.0f, t.argb[i]});
    }
  }
  const size_t kBatch = 3 * 20000;
  for (size_t at = 0; at < verts.size(); at += kBatch) {
    size_t n = verts.size() - at;
    if (n > kBatch) n = kBatch;
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)(n / 3), &verts[at], sizeof(V));
  }

  g_sbTexSave->Apply();
  d->SetRenderTarget(0, oldRT);
  d->SetDepthStencilSurface(oldDS);
  d->SetViewport(&oldVp);
  safeRelease(oldRT);
  safeRelease(oldDS);
  g_internal = false;
  g_dirty = false;
}

// ---------------------------------------------------------------- matrices

bool invert(const D3DMATRIX& src, double out[16]) {
  const float* m = &src._11;
  double inv[16];
  inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
  inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
  inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
  inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
  inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
  inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
  inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
  inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
  inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
  inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
  inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
  inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
  inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
  inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
  inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
  inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
  double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
  if (std::fabs(det) < 1e-12) return false;
  for (int i = 0; i < 16; ++i) out[i] = inv[i] / det;
  return true;
}

// The game renders camera-relative (the view has no translation) in places; then the camera's map position
// is the offset.
void worldOffset(const double vinv[16], double off[3]) {
  off[0] = off[1] = off[2] = 0;
  if (std::sqrt(vinv[12] * vinv[12] + vinv[13] * vinv[13] + vinv[14] * vinv[14]) >= 1.0) return;
  uintptr_t cam = reinterpret_cast<uintptr_t(__cdecl*)()>(addr::GetActiveCamera)();
  if (!validPtr(cam)) return;
  const float* p = reinterpret_cast<const float*>(cam + 0x8);
  off[0] = p[0], off[1] = p[1], off[2] = p[2];
}

// A texture matrix that maps camera-space position (row vector, w = 1) to world axis `axis` (0 x, 1 y,
// 2 z): out = (world - origin) * scale + bias, in column `col` (0 = u, 1 = v).
void worldAxis(D3DMATRIX& m, int col, const double vinv[16], const double off[3], int axis, double origin,
               double scale, double bias) {
  float* c = &m._11 + col;
  c[0] = (float)(vinv[0 + axis] * scale);
  c[4] = (float)(vinv[4 + axis] * scale);
  c[8] = (float)(vinv[8 + axis] * scale);
  c[12] = (float)((vinv[12 + axis] + off[axis] - origin) * scale + bias);
}

bool hasNormal(IDirect3DDevice9* d) {
  DWORD fvf = 0;
  if (SUCCEEDED(d->GetFVF(&fvf)) && fvf != 0) return (fvf & D3DFVF_NORMAL) != 0;
  IDirect3DVertexDeclaration9* decl = nullptr;
  if (FAILED(d->GetVertexDeclaration(&decl)) || !decl) return false;
  bool result = false;
  auto it = g_declHasNormal.find(decl);
  if (it != g_declHasNormal.end()) {
    result = it->second;
  } else {
    D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH + 1];
    UINT n = MAXD3DDECLLENGTH + 1;
    if (SUCCEEDED(decl->GetDeclaration(el, &n)))
      for (UINT i = 0; i < n && el[i].Stream != 0xFF; ++i)
        if (el[i].Usage == D3DDECLUSAGE_NORMAL) result = true;
    if (g_declHasNormal.size() > 4096) g_declHasNormal.clear();
    g_declHasNormal[decl] = result;
  }
  decl->Release();
  return result;
}

// ---------------------------------------------------------------- the redraw

void afterDraw(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT start, UINT prims) {
  if (t != D3DPT_TRIANGLELIST && t != D3DPT_TRIANGLESTRIP && t != D3DPT_TRIANGLEFAN) return;
  IDirect3DVertexShader9* vs = nullptr;
  d->GetVertexShader(&vs);
  if (vs) {  // units, doodads
    vs->Release();
    return;
  }
  DWORD ab = 0, zw = 0, ze = 0, cw = 0;
  d->GetRenderState(D3DRS_ALPHABLENDENABLE, &ab);
  d->GetRenderState(D3DRS_ZWRITEENABLE, &zw);
  d->GetRenderState(D3DRS_ZENABLE, &ze);
  d->GetRenderState(D3DRS_COLORWRITEENABLE, &cw);
  D3DVIEWPORT9 vp{};
  d->GetViewport(&vp);
  if (ab || !zw || !ze || !(cw & 7) || vp.MinZ >= 0.97f) return;  // transparent, our own or another mod's pass, sky
  if (!hasNormal(d)) return;

  D3DMATRIX view;
  if (FAILED(d->GetTransform(D3DTS_VIEW, &view))) return;
  double vinv[16];
  if (!invert(view, vinv)) return;
  double off[3];
  worldOffset(vinv, off);

  // stage 0: map x/y -> the decal square
  D3DMATRIX m0{};
  worldAxis(m0, 0, vinv, off, 0, g_x0, 1.0 / g_size, 0.0);
  worldAxis(m0, 1, vinv, off, 1, g_y0, 1.0 / g_size, 0.0);
  m0._44 = 1;
  // stage 1: camera-space normal . world up -> (n.up - lo) / (hi - lo)
  double ux = view._31, uy = view._32, uz = view._33;  // world up in camera space (row vectors)
  double ul = std::sqrt(ux * ux + uy * uy + uz * uz);
  if (ul < 1e-6) return;
  double k = 1.0 / ((g_slopeHi - g_slopeLo) * ul);
  D3DMATRIX m1{};
  m1._11 = (float)(ux * k);
  m1._21 = (float)(uy * k);
  m1._31 = (float)(uz * k);
  m1._41 = (float)(-g_slopeLo / (g_slopeHi - g_slopeLo));
  m1._42 = 0.5f;
  m1._44 = 1;
  // stage 2: map z -> the band around the player's height
  D3DMATRIX m2{};
  worldAxis(m2, 0, vinv, off, 2, g_zMid, 0.5 / g_zBand, 0.5);
  m2._42 = 0.5f;
  m2._44 = 1;

  g_internal = true;
  g_sbDecalSave->Capture();
  g_sbDecal->Apply();
  d->SetTransform(D3DTS_TEXTURE0, &m0);
  d->SetTransform(D3DTS_TEXTURE1, &m1);
  d->SetTransform(D3DTS_TEXTURE2, &m2);
  oDIP(d, t, base, minV, numV, start, prims);
  g_sbDecalSave->Apply();
  g_internal = false;
  ++g_redrawn;
}

HRESULT STDMETHODCALLTYPE hkDIP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT start,
                                UINT prims) {
  HRESULT hr = oDIP(d, t, base, minV, numV, start, prims);
  if (g_frameOn && g_inWorld && !g_weatherDone && !g_internal && d == g_dev && SUCCEEDED(hr))
    afterDraw(d, t, base, minV, numV, start, prims);
  return hr;
}

HRESULT STDMETHODCALLTYPE hkReset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* pp) {
  if (d == g_dev) releaseDefaultPool();
  return oReset(d, pp);
}

bool hookCode(void** vtbl, int slot, void* hook, void** orig, const char* name) {
  MH_STATUS st = MH_CreateHook(vtbl[slot], hook, orig);
  if (st == MH_OK) st = MH_EnableHook(vtbl[slot]);
  if (st != MH_OK) logf("decals: hooking %s (%p) failed: %s", name, vtbl[slot], MH_StatusToString(st));
  return st == MH_OK;
}

bool ensureDevice() {
  uintptr_t gx = rd<uintptr_t>(addr::GxDevicePtr);
  if (!validPtr(gx)) return false;
  auto* dev = rd<IDirect3DDevice9*>(gx + addr::GxD3dDeviceOff);
  if (!validPtr(reinterpret_cast<uintptr_t>(dev))) return false;
  if (dev == g_dev) return g_codeHooked;
  if (g_dev) {
    logf("decals: the game's device changed (%p -> %p)", (void*)g_dev, (void*)dev);
    // objects of the old device are dropped, not released: that device may be gone
    g_rt = nullptr, g_rtSurf = nullptr, g_rtSize = 0;
    g_slopeTex = g_bandTex = nullptr;
    g_sbTex = g_sbTexSave = g_sbDecal = g_sbDecalSave = nullptr;
    g_declHasNormal.clear();
  }
  g_dev = dev;
  g_dirty = g_haveReady;
  if (!g_codeHooked && !g_hookFailed) {
    void** vtbl = *reinterpret_cast<void***>(dev);
    bool ok = hookCode(vtbl, kVtDIP, (void*)&hkDIP, (void**)&oDIP, "DrawIndexedPrimitive") &&
              hookCode(vtbl, kVtReset, (void*)&hkReset, (void**)&oReset, "Reset");
    g_codeHooked = ok;
    g_hookFailed = !ok;
    logf("decals: device %p, draw function hooked: %s", (void*)dev, ok ? "yes" : "NO");
  }
  return g_codeHooked;
}

int __fastcall hkRenderWorld(void* self, void* edx) {
  if (g_inWorld) return oRenderWorld(self, edx);
  g_redrawn = 0;
  g_note = "";
  g_frameOn = false;
  if (!g_enabled) {
    g_note = "off";
  } else if (!g_haveReady || g_ready.empty()) {
    g_note = "nothing to draw";
  } else if (!ensureDevice()) {
    g_note = "the graphics device is not hooked";
  } else if (ensureRT() && ensureBlocks()) {
    drawTexture();
    g_frameOn = !g_dirty;
  }
  g_weatherDone = false;
  g_inWorld = true;
  int r = oRenderWorld(self, edx);
  g_inWorld = false;
  if (g_frameOn && g_redrawn == 0 && !g_note[0]) g_note = "no world draws matched";
  g_last = Status{g_codeHooked, g_redrawn, (int)g_ready.size(), g_frameOn && g_redrawn > 0, g_note};
  return r;
}

void __fastcall hkWeatherRender(void* self, void* edx) {
  if (g_inWorld) g_weatherDone = true;
  oWeatherRender(self, edx);
}

void __fastcall hkReleaseRes(void* self, void* edx, int flag) {
  if (flag == 1) releaseAll();
  oReleaseRes(self, edx, flag);
}

}  // namespace

// ---------------------------------------------------------------- API

bool installHooks() {
  const uintptr_t targets[] = {addr::RenderWorld, addr::WeatherRender, addr::ReleaseResources};
  for (uintptr_t t : targets) {
    uint8_t b = *reinterpret_cast<const uint8_t*>(t);
    if (b != 0x55 && b != 0xE9 && b != 0x56 && b != 0x83 && b != 0x6A) {
      logf("decals: 0x%08X starts with 0x%02X - unknown client; decals stay off", (unsigned)t, b);
      return false;
    }
  }
  bool ok = MH_CreateHook(reinterpret_cast<void*>(addr::RenderWorld), reinterpret_cast<void*>(&hkRenderWorld),
                          reinterpret_cast<void**>(&oRenderWorld)) == MH_OK &&
            MH_CreateHook(reinterpret_cast<void*>(addr::WeatherRender), reinterpret_cast<void*>(&hkWeatherRender),
                          reinterpret_cast<void**>(&oWeatherRender)) == MH_OK &&
            MH_CreateHook(reinterpret_cast<void*>(addr::ReleaseResources), reinterpret_cast<void*>(&hkReleaseRes),
                          reinterpret_cast<void**>(&oReleaseRes)) == MH_OK;
  logf("decals: world render hooks %s", ok ? "created" : "FAILED");
  return ok;
}

void begin(double cx, double cy, double half, double zMid, double zBand) {
  if (!(half > 1)) half = 1;
  if (!(zBand > 1)) zBand = 1;
  g_building.clear();
  g_bx0 = cx - half, g_by0 = cy - half, g_bSize = half * 2, g_bzMid = zMid, g_bzBand = zBand;
}

void tri3(const float x[3], const float y[3], uint32_t c0, uint32_t c1, uint32_t c2) {
  if (((c0 | c1 | c2) >> 24) == 0 || g_building.size() >= 200000) return;
  Tri t;
  memcpy(t.x, x, sizeof t.x);
  memcpy(t.y, y, sizeof t.y);
  t.argb[0] = c0, t.argb[1] = c1, t.argb[2] = c2;
  g_building.push_back(t);
}

void quad(const float qx[4], const float qy[4], const uint32_t c[4]) {
  float ax[3] = {qx[0], qx[1], qx[2]}, ay[3] = {qy[0], qy[1], qy[2]};
  float bx[3] = {qx[0], qx[2], qx[3]}, by[3] = {qy[0], qy[2], qy[3]};
  tri3(ax, ay, c[0], c[1], c[2]);
  tri3(bx, by, c[0], c[2], c[3]);
}

void tri(const float x[3], const float y[3], uint32_t argb) { tri3(x, y, argb, argb, argb); }

void line(float x1, float y1, float x2, float y2, float width, uint32_t argb) {
  float dx = x2 - x1, dy = y2 - y1;
  float len = std::sqrt(dx * dx + dy * dy);
  if (len < 1e-4f || !(width > 0)) return;
  float h = width * 0.5f;
  float ex = dx / len * h, ey = dy / len * h;  // along, half a width: square caps close the joints
  float ax = x1 - ex, ay = y1 - ey, bx = x2 + ex, by = y2 + ey;
  // Across: the solid core, then a feather on each side that fades to nothing over about a texel and a
  // half of the decal texture, which smooths the edge (the texture itself has no antialiasing).
  float feather = (float)(1.5 * g_bSize / (g_wantSize > 0 ? g_wantSize : 2048));
  float ux = -ey / h, uy = ex / h;  // unit vector across
  float k[4] = {-h - feather, -h, h, h + feather};
  uint32_t clear = argb & 0x00FFFFFF;
  for (int band = 0; band < 3; ++band) {
    float o0 = k[band], o1 = k[band + 1];
    float qx[4] = {ax + ux * o0, ax + ux * o1, bx + ux * o1, bx + ux * o0};
    float qy[4] = {ay + uy * o0, ay + uy * o1, by + uy * o1, by + uy * o0};
    uint32_t c0 = band == 0 ? clear : argb, c1 = band == 2 ? clear : argb;
    uint32_t c[4] = {c0, c1, c1, c0};
    quad(qx, qy, c);
  }
}

void end() {
  g_ready.swap(g_building);
  g_building.clear();
  g_x0 = g_bx0, g_y0 = g_by0, g_size = g_bSize, g_zMid = g_bzMid, g_zBand = g_bzBand;
  g_haveReady = true;
  g_dirty = true;
}

void clear() {
  g_ready.clear();
  g_building.clear();
  g_haveReady = false;
}

bool set(const char* name, double v) {
  if (!_stricmp(name, "enabled")) {
    g_enabled = v != 0;
  } else if (!_stricmp(name, "size")) {
    int s = v >= 3072 ? 4096 : v >= 1536 ? 2048 : v >= 768 ? 1024 : 512;
    g_wantSize = s;
  } else if (!_stricmp(name, "slopeLo")) {
    if (!(v >= -1 && v < g_slopeHi)) return false;
    g_slopeLo = v;
  } else if (!_stricmp(name, "slopeHi")) {
    if (!(v > g_slopeLo && v <= 1.5)) return false;
    g_slopeHi = v;
  } else {
    return false;
  }
  g_dirty = g_haveReady;
  return true;
}

bool get(const char* name, double& v) {
  if (!_stricmp(name, "enabled")) v = g_enabled ? 1 : 0;
  else if (!_stricmp(name, "size")) v = g_wantSize;
  else if (!_stricmp(name, "slopeLo")) v = g_slopeLo;
  else if (!_stricmp(name, "slopeHi")) v = g_slopeHi;
  else return false;
  return true;
}

Status status() { return g_last; }

}  // namespace avr::decals
