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
#include "decal_ps.h"
#include "fullscreen_vs.h"

namespace avr::decals {

namespace {

typedef int(__fastcall* RenderWorldFn)(void* self, void* edx);
typedef void(__fastcall* WeatherRenderFn)(void* self, void* edx);
typedef void(__fastcall* ReleaseResFn)(void* self, void* edx, int flag);
typedef HRESULT(STDMETHODCALLTYPE* DIPFn)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* ResetFn)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* SetDSFn)(IDirect3DDevice9*, IDirect3DSurface9*);
typedef HRESULT(STDMETHODCALLTYPE* GetDSFn)(IDirect3DDevice9*, IDirect3DSurface9**);

constexpr int kVtReset = 16, kVtSetDS = 39, kVtGetDS = 40, kVtDIP = 82;
constexpr D3DFORMAT kFmtINTZ = static_cast<D3DFORMAT>(MAKEFOURCC('I', 'N', 'T', 'Z'));

RenderWorldFn oRenderWorld = nullptr;
WeatherRenderFn oWeatherRender = nullptr;
ReleaseResFn oReleaseRes = nullptr;
DIPFn oDIP = nullptr;
ResetFn oReset = nullptr;
SetDSFn oSetDS = nullptr;
GetDSFn oGetDS = nullptr;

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
bool g_ground = true;   // redraw terrain and buildings with the shapes
bool g_screen = false;  // screen-space pass (MSAA off); takes over from the redraw when it runs
bool g_mesh3d = false;  // the shapes as flat 3D geometry at their own height, depth-tested
int g_wantSize = 2048;
double g_slopeLo = 0.55, g_slopeHi = 0.75;  // n.up: below lo no decal, above hi full

// what Lua sent
struct Tri {
  float x[3], y[3], z[3];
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
bool g_frameOn = false;  // the redraw runs this frame
bool g_screenOn = false; // the screen-space pass runs this frame
bool g_screenDrawn = false, g_meshDrawn = false;
int g_redrawn = 0;
Status g_last{false, 0, 0, false, "not started", false, false};

// matrices of this frame's world draws (screen-space pass, 3D mesh)
D3DMATRIX g_view{}, g_proj0{}, g_proj1{};
float g_band0[2] = {0, 1}, g_band1[2] = {0, 1};
bool g_haveView = false, g_haveProj0 = false, g_haveProj1 = false;

// screen-space pass: readable (INTZ) stand-ins for the game's screen-sized depth buffers
struct DepthSub {
  IDirect3DSurface9* game = nullptr;
  IDirect3DTexture9* tex = nullptr;
  IDirect3DSurface9* surf = nullptr;
};
DepthSub g_subs[4];
int g_nSubs = 0;
bool g_swapWanted = false;
UINT g_bbW = 0, g_bbH = 0;
const char* g_screenNote = "";
IDirect3DVertexShader9* g_vs = nullptr;
IDirect3DPixelShader9* g_ps = nullptr;
IDirect3DVertexDeclaration9* g_decl = nullptr;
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

DepthSub* subForSurf(IDirect3DSurface9* s) {
  for (int i = 0; i < g_nSubs; ++i)
    if (g_subs[i].surf == s) return &g_subs[i];
  return nullptr;
}

DepthSub* subForGame(IDirect3DSurface9* g) {
  for (int i = 0; i < g_nSubs; ++i)
    if (g_subs[i].game == g) return &g_subs[i];
  return nullptr;
}

// Gives the game its own depth buffer back if one of ours is bound, then frees ours.
void releaseSubs() {
  if (g_dev && oGetDS && g_nSubs) {
    IDirect3DSurface9* cur = nullptr;
    if (SUCCEEDED(oGetDS(g_dev, &cur)) && cur) {
      if (DepthSub* sub = subForSurf(cur)) oSetDS(g_dev, sub->game);
      cur->Release();
    }
  }
  for (int i = 0; i < g_nSubs; ++i) {
    safeRelease(g_subs[i].surf);
    safeRelease(g_subs[i].tex);
    safeRelease(g_subs[i].game);
  }
  g_nSubs = 0;
  g_bbW = g_bbH = 0;
}

void releaseDefaultPool() {
  releaseSubs();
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
  safeRelease(g_vs);
  safeRelease(g_ps);
  safeRelease(g_decl);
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

bool isPerspective(const D3DMATRIX& m) { return std::fabs(m._34) > 0.5f && std::fabs(m._44) < 0.001f; }

// The view and the two depth bands' projections of this frame's fixed-function world draws: the world band
// (viewport depth 0..~0.945) and the far terrain band (~0.945..0.97). The sky is drawn beyond that.
void noteMatrices(IDirect3DDevice9* d) {
  IDirect3DVertexShader9* vs = nullptr;
  d->GetVertexShader(&vs);
  if (vs) {
    vs->Release();
    return;
  }
  D3DVIEWPORT9 vp;
  if (FAILED(d->GetViewport(&vp))) return;
  D3DMATRIX p;
  if (FAILED(d->GetTransform(D3DTS_PROJECTION, &p)) || !isPerspective(p)) return;
  if (vp.MaxZ <= 0.945f && vp.MinZ < 0.01f) {
    g_proj0 = p, g_band0[0] = vp.MinZ, g_band0[1] = vp.MaxZ, g_haveProj0 = true;
    if (SUCCEEDED(d->GetTransform(D3DTS_VIEW, &g_view))) g_haveView = true;
  } else if (vp.MinZ > 0.945f && vp.MinZ < 0.97f) {
    g_proj1 = p, g_band1[0] = vp.MinZ, g_band1[1] = vp.MaxZ, g_haveProj1 = true;
  }
}

HRESULT STDMETHODCALLTYPE hkDIP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT base, UINT minV, UINT numV, UINT start,
                                UINT prims) {
  HRESULT hr = oDIP(d, t, base, minV, numV, start, prims);
  if (g_inWorld && !g_weatherDone && !g_internal && d == g_dev && SUCCEEDED(hr)) {
    if (g_screenOn || g_mesh3d) noteMatrices(d);
    if (g_frameOn) afterDraw(d, t, base, minV, numV, start, prims);
  }
  return hr;
}

// ---------------------------------------------------------------- screen-space pass

void backBufferSize() {
  if (g_bbW) return;
  IDirect3DSurface9* bb = nullptr;
  if (SUCCEEDED(g_dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
    D3DSURFACE_DESC desc;
    bb->GetDesc(&desc);
    g_bbW = desc.Width, g_bbH = desc.Height;
    bb->Release();
  }
}

// A readable stand-in for one of the game's depth buffers, or nullptr when it cannot have one.
DepthSub* makeSub(IDirect3DSurface9* game) {
  D3DSURFACE_DESC desc;
  if (FAILED(game->GetDesc(&desc))) return nullptr;
  if (desc.Format == kFmtINTZ) return nullptr;  // already readable (another mod's): leave it
  if (desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
    g_screenNote = "screen space needs Multisampling at 1x (Video > Display)";
    return nullptr;
  }
  backBufferSize();
  if (g_bbW && (desc.Width * 2 < g_bbW || desc.Height * 2 < g_bbH)) return nullptr;  // portraits, minimap...
  if (g_nSubs >= 4) return nullptr;
  DepthSub sub{};
  bool was = g_internal;
  g_internal = true;
  bool ok = SUCCEEDED(g_dev->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_DEPTHSTENCIL, kFmtINTZ,
                                           D3DPOOL_DEFAULT, &sub.tex, nullptr)) &&
            SUCCEEDED(sub.tex->GetSurfaceLevel(0, &sub.surf));
  g_internal = was;
  if (!ok) {
    safeRelease(sub.surf);
    safeRelease(sub.tex);
    g_screenNote = "the driver offers no readable (INTZ) depth buffer";
    return nullptr;
  }
  sub.game = game;
  game->AddRef();
  g_subs[g_nSubs++] = sub;
  logf("screen space: readable depth buffer %ux%u stands in for the game's %p", desc.Width, desc.Height, (void*)game);
  return &g_subs[g_nSubs - 1];
}

HRESULT STDMETHODCALLTYPE hkSetDS(IDirect3DDevice9* d, IDirect3DSurface9* s) {
  if (d == g_dev && g_swapWanted && s && !g_internal && !subForSurf(s)) {
    DepthSub* sub = subForGame(s);
    if (!sub) sub = makeSub(s);
    if (sub) s = sub->surf;
  }
  return oSetDS(d, s);
}

HRESULT STDMETHODCALLTYPE hkGetDS(IDirect3DDevice9* d, IDirect3DSurface9** out) {
  HRESULT hr = oGetDS(d, out);
  if (SUCCEEDED(hr) && out && *out && d == g_dev && !g_internal && g_nSubs) {
    if (DepthSub* sub = subForSurf(*out)) {
      (*out)->Release();
      *out = sub->game;
      sub->game->AddRef();
    }
  }
  return hr;
}

// The depth buffer bound now, if it is one of our readable ones.
DepthSub* boundSub() {
  IDirect3DSurface9* cur = nullptr;
  if (!oGetDS || FAILED(oGetDS(g_dev, &cur)) || !cur) return nullptr;
  DepthSub* sub = subForSurf(cur);
  cur->Release();
  return sub;
}

// At the end of a world frame (the next frame's clear covers it): bind a readable depth buffer, or give the
// game its own back.
void updateDepthSwap() {
  IDirect3DSurface9* cur = nullptr;
  if (FAILED(oGetDS(g_dev, &cur)) || !cur) return;
  if (g_swapWanted) {
    if (!subForSurf(cur)) {
      DepthSub* sub = subForGame(cur);
      if (!sub) sub = makeSub(cur);
      if (sub) oSetDS(g_dev, sub->surf);
    }
  } else if (DepthSub* sub = subForSurf(cur)) {
    oSetDS(g_dev, sub->game);
  }
  cur->Release();
}

bool ensureShaders() {
  if (!g_vs && FAILED(g_dev->CreateVertexShader(reinterpret_cast<const DWORD*>(g_fullscreen_vs), &g_vs))) return false;
  if (!g_ps && FAILED(g_dev->CreatePixelShader(reinterpret_cast<const DWORD*>(g_decal_ps), &g_ps))) return false;
  if (!g_decl) {
    D3DVERTEXELEMENT9 el[] = {{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
                              D3DDECL_END()};
    if (FAILED(g_dev->CreateVertexDeclaration(el, &g_decl))) return false;
  }
  return true;
}

void screenPass() {
  IDirect3DDevice9* d = g_dev;
  if (!g_haveView || !g_haveProj0) {
    g_screenNote = "no world draws seen";
    return;
  }
  if (!ensureShaders()) {
    g_screenNote = "could not create the shaders";
    return;
  }
  DepthSub* sub = boundSub();
  if (!sub) {
    g_screenNote = "the depth buffer is not readable this frame";
    return;
  }
  IDirect3DSurface9* rt = nullptr;
  if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
  D3DSURFACE_DESC rd;
  rt->GetDesc(&rd);
  rt->Release();

  double inv0[16], inv1[16], vinv[16];
  if (!invert(g_proj0, inv0) || !invert(g_view, vinv)) return;
  bool hasFar = g_haveProj1 && invert(g_proj1, inv1);
  if (!hasFar) memcpy(inv1, inv0, sizeof(inv1));
  double off[3];
  worldOffset(vinv, off);

  float c[18][4] = {};
  c[0][0] = 1.0f / rd.Width, c[0][1] = 1.0f / rd.Height, c[0][2] = (float)rd.Width, c[0][3] = (float)rd.Height;
  for (int i = 0; i < 16; ++i) c[1 + i / 4][i % 4] = (float)inv0[i];
  for (int i = 0; i < 16; ++i) c[5 + i / 4][i % 4] = (float)inv1[i];
  c[9][0] = g_band0[0], c[9][1] = g_band0[1], c[9][2] = g_band1[0], c[9][3] = g_band1[1];
  c[10][0] = 0.97f, c[10][1] = hasFar ? 1.0f : 0.0f, c[10][2] = (float)g_slopeLo, c[10][3] = (float)g_slopeHi;
  // view -> world, with the translation (and the camera-relative offset) folded into c15 in double first
  for (int i = 0; i < 12; ++i) c[11 + i / 4][i % 4] = (float)vinv[i];
  c[14][3] = 1.0f;
  // the decal origin is subtracted on the CPU too, so the shader works with small numbers
  c[15][0] = (float)(vinv[12] + off[0] - g_x0), c[15][1] = (float)(vinv[13] + off[1] - g_y0);
  c[15][2] = (float)(vinv[14] + off[2] - g_zMid);
  c[16][0] = 0.0f, c[16][1] = 0.0f, c[16][2] = (float)(1.0 / g_size);
  c[17][0] = 0.0f, c[17][1] = (float)g_zBand, c[17][2] = (float)(1.0 / (0.1 * g_zBand + 0.5));

  IDirect3DStateBlock9* sb = nullptr;
  g_internal = true;
  if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &sb))) {
    g_internal = false;
    return;
  }
  D3DVIEWPORT9 vp{0, 0, rd.Width, rd.Height, 0, 1};
  d->SetViewport(&vp);
  d->SetVertexShader(g_vs);
  d->SetPixelShader(g_ps);
  d->SetVertexDeclaration(g_decl);
  d->SetPixelShaderConstantF(0, &c[0][0], 18);
  d->SetRenderState(D3DRS_ZENABLE, FALSE);
  d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
  d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
  d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
  d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ONE);
  d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
  d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
  d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
  d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
  d->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
  d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
  d->SetRenderState(D3DRS_FOGENABLE, FALSE);
  d->SetRenderState(D3DRS_COLORWRITEENABLE, 0x7);
  d->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
  d->SetRenderState(D3DRS_CLIPPING, FALSE);
  IDirect3DBaseTexture9* tex[2] = {sub->tex, g_rt};
  for (DWORD st = 0; st < 2; ++st) {
    bool lin = st == 1;
    d->SetTexture(st, tex[st]);
    d->SetSamplerState(st, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    d->SetSamplerState(st, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    d->SetSamplerState(st, D3DSAMP_MINFILTER, lin ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    d->SetSamplerState(st, D3DSAMP_MAGFILTER, lin ? D3DTEXF_LINEAR : D3DTEXF_POINT);
    d->SetSamplerState(st, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    d->SetSamplerState(st, D3DSAMP_SRGBTEXTURE, FALSE);
  }
  const float tri[3][4] = {{-1, -1, 0, 1}, {-1, 3, 0, 1}, {3, -1, 0, 1}};
  d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, tri, sizeof(tri[0]));
  sb->Apply();
  sb->Release();
  // the depth texture must not stay bound for sampling (DXVK would make the depth buffer read-only)
  IDirect3DBaseTexture9* t0 = nullptr;
  d->GetTexture(0, &t0);
  if (t0 == sub->tex) d->SetTexture(0, nullptr);
  if (t0) t0->Release();
  g_internal = false;
  g_screenDrawn = true;
}

// ---------------------------------------------------------------- 3D mesh

void meshPass() {
  IDirect3DDevice9* d = g_dev;
  if (!g_haveView || !g_haveProj0 || g_ready.empty()) return;
  double vinv[16];
  if (!invert(g_view, vinv)) return;
  double off[3];
  worldOffset(vinv, off);
  // Vertices relative to a point near the shapes keep float precision; the world matrix puts them back.
  double ox = g_x0 + g_size * 0.5, oy = g_y0 + g_size * 0.5, oz = g_zMid;

  struct V {
    float x, y, z;
    DWORD c;
  };
  static std::vector<V> verts;
  verts.clear();
  for (const Tri& t : g_ready)
    for (int i = 0; i < 3; ++i)
      verts.push_back(V{(float)(t.x[i] - ox), (float)(t.y[i] - oy), (float)(t.z[i] + 0.04 - oz), t.argb[i]});

  IDirect3DStateBlock9* sb = nullptr;
  g_internal = true;
  if (FAILED(d->CreateStateBlock(D3DSBT_ALL, &sb))) {
    g_internal = false;
    return;
  }
  D3DMATRIX world{};
  world._11 = world._22 = world._33 = world._44 = 1;
  world._41 = (float)(ox - off[0]), world._42 = (float)(oy - off[1]), world._43 = (float)(oz - off[2]);
  d->SetTransform(D3DTS_WORLD, &world);
  d->SetTransform(D3DTS_VIEW, &g_view);
  d->SetTransform(D3DTS_PROJECTION, &g_proj0);
  D3DVIEWPORT9 vp{};
  d->GetViewport(&vp);
  vp.MinZ = g_band0[0], vp.MaxZ = g_band0[1];
  d->SetViewport(&vp);
  d->SetVertexShader(nullptr);
  d->SetPixelShader(nullptr);
  d->SetFVF(D3DFVF_XYZ | D3DFVF_DIFFUSE);
  d->SetRenderState(D3DRS_ZENABLE, TRUE);
  d->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  d->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
  d->SetRenderState(D3DRS_LIGHTING, FALSE);
  d->SetRenderState(D3DRS_FOGENABLE, FALSE);
  d->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
  d->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
  d->SetRenderState(D3DRS_STENCILENABLE, FALSE);
  d->SetRenderState(D3DRS_COLORWRITEENABLE, 0x7);
  d->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
  d->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
  d->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
  d->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
  d->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
  d->SetTexture(0, nullptr);
  d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
  d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_DIFFUSE);
  d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
  d->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_DIFFUSE);
  d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
  d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
  d->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
  const size_t kBatch = 3 * 20000;
  for (size_t at = 0; at < verts.size(); at += kBatch) {
    size_t n = verts.size() - at;
    if (n > kBatch) n = kBatch;
    d->DrawPrimitiveUP(D3DPT_TRIANGLELIST, (UINT)(n / 3), &verts[at], sizeof(V));
  }
  sb->Apply();
  sb->Release();
  g_internal = false;
  g_meshDrawn = true;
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
    g_vs = nullptr, g_ps = nullptr, g_decl = nullptr;
    for (auto& sub : g_subs) sub = DepthSub{};
    g_nSubs = 0, g_bbW = g_bbH = 0;
    g_declHasNormal.clear();
  }
  g_dev = dev;
  g_dirty = g_haveReady;
  if (!g_codeHooked && !g_hookFailed) {
    void** vtbl = *reinterpret_cast<void***>(dev);
    bool ok = hookCode(vtbl, kVtDIP, (void*)&hkDIP, (void**)&oDIP, "DrawIndexedPrimitive") &&
              hookCode(vtbl, kVtReset, (void*)&hkReset, (void**)&oReset, "Reset") &&
              hookCode(vtbl, kVtSetDS, (void*)&hkSetDS, (void**)&oSetDS, "SetDepthStencilSurface") &&
              hookCode(vtbl, kVtGetDS, (void*)&hkGetDS, (void**)&oGetDS, "GetDepthStencilSurface");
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
  g_screenNote = "";
  g_frameOn = g_screenOn = false;
  g_screenDrawn = g_meshDrawn = false;
  g_haveView = g_haveProj0 = g_haveProj1 = false;
  bool shapes = g_enabled && g_haveReady && !g_ready.empty();
  bool device = ensureDevice();
  g_swapWanted = device && g_enabled && g_screen;
  if (!g_enabled) {
    g_note = "off";
  } else if (!shapes) {
    g_note = "nothing to draw";
  } else if (!device) {
    g_note = "the graphics device is not hooked";
  } else if ((g_ground || g_screen) && ensureRT() && ensureBlocks()) {
    drawTexture();
    bool texReady = !g_dirty;
    // Screen space runs when a readable depth buffer was bound at the end of the last frame; else the redraw
    // stands in for it (when ground projection is on).
    g_screenOn = texReady && g_screen && boundSub() != nullptr;
    g_frameOn = texReady && g_ground && !g_screenOn;
  }
  g_weatherDone = false;
  g_inWorld = true;
  int r = oRenderWorld(self, edx);
  g_inWorld = false;
  if (g_screenOn && !g_screenDrawn && !g_weatherDone) {  // no weather pass this frame: draw now
    screenPass();
  }
  if (device) updateDepthSwap();
  if (g_frameOn && g_redrawn == 0 && !g_note[0]) g_note = "no world draws matched";
  if (g_screen && !g_screenDrawn && !g_note[0] && g_screenNote[0]) g_note = g_screenNote;
  bool active = (g_frameOn && g_redrawn > 0) || g_screenDrawn || g_meshDrawn;
  g_last = Status{g_codeHooked, g_redrawn, (int)g_ready.size(), active, g_note, g_screenDrawn, g_meshDrawn};
  return r;
}

void __fastcall hkWeatherRender(void* self, void* edx) {
  if (g_inWorld && !g_weatherDone) {
    if (g_screenOn) screenPass();
    if (g_mesh3d && g_enabled && g_haveReady) meshPass();
    g_weatherDone = true;
  }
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

float g_curZ[3] = {0, 0, 0};  // heights for the triangles being added

void tri3(const float x[3], const float y[3], uint32_t c0, uint32_t c1, uint32_t c2) {
  if (((c0 | c1 | c2) >> 24) == 0 || g_building.size() >= 200000) return;
  Tri t;
  memcpy(t.x, x, sizeof t.x);
  memcpy(t.y, y, sizeof t.y);
  memcpy(t.z, g_curZ, sizeof t.z);
  t.argb[0] = c0, t.argb[1] = c1, t.argb[2] = c2;
  g_building.push_back(t);
}

// A quad whose corners 0, 3 are at height za and 1, 2 at zb... set per corner through qz.
void quad(const float qx[4], const float qy[4], const float qz[4], const uint32_t c[4]) {
  float ax[3] = {qx[0], qx[1], qx[2]}, ay[3] = {qy[0], qy[1], qy[2]};
  float bx[3] = {qx[0], qx[2], qx[3]}, by[3] = {qy[0], qy[2], qy[3]};
  g_curZ[0] = qz[0], g_curZ[1] = qz[1], g_curZ[2] = qz[2];
  tri3(ax, ay, c[0], c[1], c[2]);
  g_curZ[0] = qz[0], g_curZ[1] = qz[2], g_curZ[2] = qz[3];
  tri3(bx, by, c[0], c[2], c[3]);
}

void tri(const float x[3], const float y[3], uint32_t argb) {
  g_curZ[0] = g_curZ[1] = g_curZ[2] = (float)g_bzMid;
  tri3(x, y, argb, argb, argb);
}

void triZ(const float x[3], const float y[3], const float z[3], uint32_t argb) {
  g_curZ[0] = z[0], g_curZ[1] = z[1], g_curZ[2] = z[2];
  tri3(x, y, argb, argb, argb);
}

void lineZ(float x1, float y1, float z1, float x2, float y2, float z2, float width, uint32_t argb) {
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
    float qz[4] = {z1, z1, z2, z2};
    uint32_t c0 = band == 0 ? clear : argb, c1 = band == 2 ? clear : argb;
    uint32_t c[4] = {c0, c1, c1, c0};
    quad(qx, qy, qz, c);
  }
}

void line(float x1, float y1, float x2, float y2, float width, uint32_t argb) {
  lineZ(x1, y1, (float)g_bzMid, x2, y2, (float)g_bzMid, width, argb);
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
  } else if (!_stricmp(name, "ground")) {
    g_ground = v != 0;
  } else if (!_stricmp(name, "screen")) {
    g_screen = v != 0;
  } else if (!_stricmp(name, "mesh3d")) {
    g_mesh3d = v != 0;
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
  else if (!_stricmp(name, "ground")) v = g_ground ? 1 : 0;
  else if (!_stricmp(name, "screen")) v = g_screen ? 1 : 0;
  else if (!_stricmp(name, "mesh3d")) v = g_mesh3d ? 1 : 0;
  else if (!_stricmp(name, "size")) v = g_wantSize;
  else if (!_stricmp(name, "slopeLo")) v = g_slopeLo;
  else if (!_stricmp(name, "slopeHi")) v = g_slopeHi;
  else return false;
  return true;
}

Status status() { return g_last; }

}  // namespace avr::decals
