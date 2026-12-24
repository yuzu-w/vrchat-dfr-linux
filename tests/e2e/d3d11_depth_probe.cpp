// SPDX-License-Identifier: MIT
// Offscreen D3D11 probe for the WiVRn depth & stereo camera pose export patch.
// Draws a known stereo depth scene into a side-by-side RGBA16F eye target with
// a depth buffer, binds a UnityStereoGlobals-style VS constant buffer with
// decoys (InvV, WorldToCamera), draws decoy shadow + mirror passes,
// and calls IDXGIVkInteropDevice::FlushRenderingCommands twice per frame, the
// way Proton's vrclient does on each eye's IVRCompositor::Submit.
//
// Scene, in view-space metres (D3D projection with the given near/far):
//   everything                       : FAR_M
//   left eye, top-left quarter       : NEAR_M
//   right eye, top-right quarter     : NEAR_M
// "Top" is NDC +y, which D3D11 stores in row 0.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Only the vtable prefix that the probe calls; see DXVK's dxgi_interfaces.h.
struct IDXGIVkInteropDevice : IUnknown {
  virtual void STDMETHODCALLTYPE GetVulkanHandles(void*, void*, void*) = 0;
  virtual void STDMETHODCALLTYPE GetSubmissionQueue(void*, uint32_t*) = 0;
  virtual void STDMETHODCALLTYPE TransitionSurfaceLayout(void*, const void*, int, int) = 0;
  virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
};

static const GUID IID_IDXGIVkInteropDevice =
  {0xe2ef5fa5, 0xdc21, 0x4af7, {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23}};

static const char* shader = R"(
cbuffer rect : register(b0) { float4 bounds; float depth; float3 pad; };
cbuffer UnityStereoGlobals : register(b1) {
  float4 unity_StereoWorldToCamera[8];
  float4 unity_StereoMatrixInvV[8];
  float4 unity_StereoMatrixP[8];
  float4 unity_StereoMatrixV[8];
  float4 unity_StereoMatrixVP[8];
};
float4 vs(uint id : SV_VertexID) : SV_Position {
  static const float2 corners[6] = { float2(0,1), float2(1,1), float2(0,0), float2(0,0), float2(1,1), float2(1,0) };
  float2 c = corners[id];
  // Reference b1 so D3DCompile keeps the stereo CB binding intact.
  float w = unity_StereoMatrixV[3].w;
  return float4(lerp(bounds.x, bounds.z, c.x), lerp(bounds.y, bounds.w, c.y), depth, w);
}
float4 ps(float4 pos : SV_Position) : SV_Target { return float4(0.2, 0.4, 0.6, 1.0); }
)";

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
  std::fprintf(stderr, "%s failed: 0x%08lx\n", #call, static_cast<unsigned long>(hr_)); return 1; } } while (0)

struct Mat4 { float m[16] = {}; };

struct RectConstants { float bounds[4]; float depth; float pad[3]; };

struct StereoGlobals {
  Mat4 worldToCamera[2];
  Mat4 matrixInvV[2];
  Mat4 matrixP[2];
  Mat4 matrixV[2];
  Mat4 matrixVP[2];
};

static Mat4 matMul(const Mat4& a, const Mat4& b) {
  Mat4 out;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++)
      for (int k = 0; k < 4; k++)
        out.m[r * 4 + c] += a.m[r * 4 + k] * b.m[k * 4 + c];
  return out;
}

static Mat4 invertRigid(const Mat4& v) {
  Mat4 inv;
  for (int r = 0; r < 3; r++)
    for (int c = 0; c < 3; c++)
      inv.m[r * 4 + c] = v.m[c * 4 + r];
  for (int r = 0; r < 3; r++)
    inv.m[r * 4 + 3] = -(inv.m[r * 4 + 0] * v.m[3]
                       + inv.m[r * 4 + 1] * v.m[7]
                       + inv.m[r * 4 + 2] * v.m[11]);
  inv.m[15] = 1.0f;
  return inv;
}

static Mat4 makeRotY(float rad) {
  float c = std::cos(rad), s = std::sin(rad);
  Mat4 m;
  m.m[0] = c; m.m[2] = s; m.m[5] = 1.0f; m.m[8] = -s; m.m[10] = c; m.m[15] = 1.0f;
  return m;
}

static Mat4 makeEyeView(const float headPos[3], const Mat4& headRot, float eyeOffsetX, bool rhView) {
  float eyePos[3] = {
    headPos[0] + headRot.m[0] * eyeOffsetX,
    headPos[1] + headRot.m[4] * eyeOffsetX,
    headPos[2] + headRot.m[8] * eyeOffsetX,
  };
  Mat4 v;
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 3; c++)
      v.m[r * 4 + c] = headRot.m[c * 4 + r];
    v.m[r * 4 + 3] = -(v.m[r * 4 + 0] * eyePos[0]
                     + v.m[r * 4 + 1] * eyePos[1]
                     + v.m[r * 4 + 2] * eyePos[2]);
  }
  v.m[15] = 1.0f;
  if (rhView) {
    for (int c = 0; c < 4; c++)
      v.m[8 + c] = -v.m[8 + c];
  }
  return v;
}

static Mat4 makeD3dProj(float fx, float fy, float shiftX, float n, float f,
                        bool reversed, bool infFar, bool oblique) {
  Mat4 p;
  p.m[0] = fx;
  p.m[2] = -shiftX;
  p.m[5] = -fy;
  p.m[14] = -1.0f;
  float c0, c1;
  if (infFar) {
    c0 = reversed ? 0.0f : 1.0f;
    c1 = reversed ? n : -n;
  } else {
    c0 = reversed ? (-n / (f - n)) : (f / (f - n));
    c1 = reversed ? ((n * f) / (f - n)) : (-(n * f) / (f - n));
  }
  p.m[10] = -c0;
  p.m[11] = c1;
  if (oblique) {
    p.m[8] = 0.2f;
    p.m[9] = -0.15f;
  }
  return p;
}

static StereoGlobals makeStereoGlobals(const float headPos[3], float yawRad, float ipd,
                                       float n, float f, bool reversed, bool infFar, bool oblique) {
  StereoGlobals g;
  Mat4 rot = makeRotY(yawRad);
  for (int e = 0; e < 2; e++) {
    float off = (e == 0 ? -0.5f : 0.5f) * ipd;
    g.worldToCamera[e] = makeEyeView(headPos, rot, off, false);
    g.matrixV[e] = makeEyeView(headPos, rot, off, true);
    g.matrixInvV[e] = invertRigid(g.matrixV[e]);
    g.matrixP[e] = makeD3dProj(1.05f, 1.12f, e == 0 ? -0.06f : 0.06f, n, f, reversed, infFar, oblique);
    g.matrixVP[e] = matMul(g.matrixP[e], g.matrixV[e]);
  }
  return g;
}

static float projectDepth(float z, float n, float f, bool reversed, bool infFar) {
  if (infFar)
    return reversed ? (n / z) : (1.0f - n / z);
  float d = f * (z - n) / (z * (f - n));
  return reversed ? 1.0f - d : d;
}

int main(int argc, char** argv) {
  if (argc < 8) {
    std::fprintf(stderr, "Usage: probe WIDTH HEIGHT SECONDS SAMPLES REVERSED NEAR_M FAR_M [PROJ_NEAR PROJ_FAR INF_FAR PRE_CLEAR MIRROR_MODE]\n");
    return 2;
  }
  const UINT width = std::atoi(argv[1]), height = std::atoi(argv[2]);
  const double seconds = std::atof(argv[3]);
  const UINT samples = std::atoi(argv[4]);
  const bool reversed = std::atoi(argv[5]) != 0;
  const float nearM = std::atof(argv[6]), farM = std::atof(argv[7]);
  const float projNear = argc > 8 ? std::atof(argv[8]) : 0.001f;
  const float projFar = argc > 9 ? std::atof(argv[9]) : 1000.0f;
  const bool infFar = argc > 10 ? std::atoi(argv[10]) != 0 : false;
  const bool preClear = argc > 11 ? std::atoi(argv[11]) != 0 : false;

  const char* mirrorMode = argc > 12 ? argv[12] : "small";
  const bool small = !std::strcmp(mirrorMode, "small");
  const bool large = !std::strcmp(mirrorMode, "large");
  const bool mirrorAfter = !std::strcmp(mirrorMode, "after");
  const bool heavy = !std::strcmp(mirrorMode, "heavy");
  const bool overlay = !std::strcmp(mirrorMode, "overlay");
  const bool detail = !std::strcmp(mirrorMode, "detail");
  const bool secondary = !std::strcmp(mirrorMode, "secondary");
  const bool secondaryFirst = !std::strcmp(mirrorMode, "secondary_first");
  const bool noPose = !std::strcmp(mirrorMode, "no_pose");
  const bool teleport = !std::strcmp(mirrorMode, "teleport");
  const UINT mirrorWidth = small ? 1024u : (large ? width + 256u : width);
  const UINT mirrorHeight = small ? 512u : height;

  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* context = nullptr;
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
    D3D11_SDK_VERSION, &device, nullptr, &context));

  IDXGIVkInteropDevice* interop = nullptr;
  CHECK(device->QueryInterface(IID_IDXGIVkInteropDevice, reinterpret_cast<void**>(&interop)));

  auto makeTarget = [&](UINT w, UINT h, UINT s, bool withColor,
                        ID3D11RenderTargetView** outRtv, ID3D11DepthStencilView** outDsv) -> int {
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = w; desc.Height = h; desc.MipLevels = 1; desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = s;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (withColor && outRtv) {
      ID3D11Texture2D* tex = nullptr;
      CHECK(device->CreateTexture2D(&desc, nullptr, &tex));
      CHECK(device->CreateRenderTargetView(tex, nullptr, outRtv));
      tex->Release();
    }
    desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ID3D11Texture2D* depthTex = nullptr;
    CHECK(device->CreateTexture2D(&desc, nullptr, &depthTex));
    CHECK(device->CreateDepthStencilView(depthTex, nullptr, outDsv));
    depthTex->Release();
    return 0;
  };

  ID3D11RenderTargetView* rtv = nullptr;
  ID3D11DepthStencilView* dsv = nullptr;
  if (makeTarget(width, height, samples, true, &rtv, &dsv)) return 1;

  // Decoy shadow pass (depth-only) and oblique mirror pass
  ID3D11DepthStencilView* shadowDsv = nullptr;
  if (makeTarget(1024, 1024, 1, false, nullptr, &shadowDsv)) return 1;
  ID3D11RenderTargetView* mirrorRtv = nullptr;
  ID3D11DepthStencilView* mirrorDsv = nullptr;
  if (makeTarget(mirrorWidth, mirrorHeight, 1, true, &mirrorRtv, &mirrorDsv)) return 1;

  D3D11_DEPTH_STENCIL_DESC dssDesc = {};
  dssDesc.DepthEnable = TRUE;
  dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dssDesc.DepthFunc = reversed ? D3D11_COMPARISON_GREATER_EQUAL : D3D11_COMPARISON_LESS_EQUAL;
  ID3D11DepthStencilState* dss = nullptr;
  CHECK(device->CreateDepthStencilState(&dssDesc, &dss));

  dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
  ID3D11DepthStencilState* readOnly = nullptr;
  CHECK(device->CreateDepthStencilState(&dssDesc, &readOnly));

  D3D11_RASTERIZER_DESC rsDesc = {};
  rsDesc.FillMode = D3D11_FILL_SOLID;
  rsDesc.CullMode = D3D11_CULL_NONE;
  rsDesc.DepthClipEnable = TRUE;
  rsDesc.MultisampleEnable = samples > 1;
  ID3D11RasterizerState* rs = nullptr;
  CHECK(device->CreateRasterizerState(&rsDesc, &rs));

  D3D11_BUFFER_DESC cbDesc = {};
  cbDesc.ByteWidth = sizeof(RectConstants);
  cbDesc.Usage = D3D11_USAGE_DEFAULT;
  cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  ID3D11Buffer* cb = nullptr;
  CHECK(device->CreateBuffer(&cbDesc, nullptr, &cb));

  cbDesc.ByteWidth = sizeof(StereoGlobals);
  ID3D11Buffer* stereoCb = nullptr;
  CHECK(device->CreateBuffer(&cbDesc, nullptr, &stereoCb));

  ID3DBlob *vsBlob = nullptr, *psBlob = nullptr, *errors = nullptr;
  if (FAILED(D3DCompile(shader, strlen(shader), "probe", nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsBlob, &errors))
   || FAILED(D3DCompile(shader, strlen(shader), "probe", nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psBlob, &errors))) {
    std::fprintf(stderr, "Shader compile failed: %s\n", errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    return 1;
  }
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  CHECK(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs));
  CHECK(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps));

  const float clear[4] = {0, 0, 0, 1};
  const float dClear = reversed ? 0.0f : 1.0f;
  const float dFar = projectDepth(farM, projNear, projFar, reversed, infFar);
  const float dNear = projectDepth(nearM, projNear, projFar, reversed, infFar);

  auto drawRect = [&](float x0, float y0, float x1, float y1, float depth) {
    RectConstants c = {{x0, y0, x1, y1}, depth, {}};
    context->UpdateSubresource(cb, 0, nullptr, &c, 0, 0);
    context->Draw(6, 0);
  };

  DWORD start = GetTickCount();
  unsigned frame = 0;

  for (; (GetTickCount() - start) / 1000.0 < seconds; ++frame) {
    context->OMSetDepthStencilState(dss, 0);
    context->RSSetState(rs);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs, nullptr, 0);
    context->PSSetShader(ps, nullptr, 0);
    ID3D11Buffer* cbs[2] = { cb, stereoCb };
    context->VSSetConstantBuffers(0, 2, cbs);

    // 1) Decoy depth-only shadow pass with totally different camera pose
    const float shadowPos[3] = { -100.0f, 80.0f, 100.0f };
    StereoGlobals shadowG = makeStereoGlobals(shadowPos, 1.5f, 0.064f, 0.1f, 50.0f, reversed, false, false);
    context->UpdateSubresource(stereoCb, 0, nullptr, &shadowG, 0, 0);
    context->PSSetShader(nullptr, nullptr, 0);
    context->OMSetRenderTargets(0, nullptr, shadowDsv);
    context->ClearDepthStencilView(shadowDsv, D3D11_CLEAR_DEPTH, dClear, 0);
    const D3D11_VIEWPORT shadowVp = {0, 0, 1024, 1024, 0, 1};
    context->RSSetViewports(1, &shadowVp);
    drawRect(-1.0f, -1.0f, 1.0f, 1.0f, dFar);

    // Exercise candidate selection even if the mirror outranks the scene by area or draw count.
    auto drawMirror = [&]() {
      const float mirrorPos[3] = { 50.0f, 2.0f, -50.0f };
      StereoGlobals mirrorG = makeStereoGlobals(mirrorPos, -2.0f, 0.064f, 0.1f, 100.0f, reversed, false, true);
      context->UpdateSubresource(stereoCb, 0, nullptr, &mirrorG, 0, 0);
      context->OMSetRenderTargets(1, &mirrorRtv, mirrorDsv);
      context->ClearRenderTargetView(mirrorRtv, clear);
      context->ClearDepthStencilView(mirrorDsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, dClear, 0);
      const D3D11_VIEWPORT mirrorVp = {0, 0, float(mirrorWidth), float(mirrorHeight), 0, 1};
      context->RSSetViewports(1, &mirrorVp);
      for (int i = 0; i < (heavy ? 24 : 1); ++i)
        drawRect(-1.0f, -1.0f, 1.0f, 1.0f, dFar);
    };
    context->PSSetShader(ps, nullptr, 0);
    if (!mirrorAfter && !overlay && !detail && !secondary && !secondaryFirst && !noPose)
      drawMirror();

    // 3) Main stereo scene pass with moving camera pose (IPD = 0.064 m)
    const float t = float(frame) * 0.02f;
    const bool jumped = teleport && frame >= 12;
    const float mainPos[3] = { std::sin(t) * 0.5f, 1.65f, float(frame) * 0.05f + (jumped ? 4.0f : 0.0f) };
    const float mainYaw = std::sin(t * 0.5f) * 0.3f + (jumped ? 1.5f : 0.0f);
    StereoGlobals mainG = makeStereoGlobals(mainPos, mainYaw, 0.064f, projNear, projFar, reversed, infFar, false);
    // Same ordinary stereo projection, IPD and eye dimensions as the scene.
    // Rebinding only the colour attachment preserves the shared depth image.
    auto drawAuxiliary = [&]() {
      const float auxPos[3] = { mainPos[0] + 3.5f, mainPos[1], mainPos[2] };
      StereoGlobals aux = makeStereoGlobals(auxPos, mainYaw + 1.4f, 0.064f, projNear, projFar, reversed, infFar, false);
      if (noPose)
        aux = StereoGlobals();
      context->UpdateSubresource(stereoCb, 0, nullptr, &aux, 0, 0);
      auto* target = (overlay || detail) ? dsv : mirrorDsv;
      context->OMSetRenderTargets(1, &mirrorRtv, target);
      if (target != dsv)
        context->ClearDepthStencilView(target, D3D11_CLEAR_DEPTH, dClear, 0);
      const D3D11_VIEWPORT vp = {0, 0, float(width), float(height), 0, 1};
      context->RSSetViewports(1, &vp);
      context->OMSetDepthStencilState(overlay ? readOnly : dss, 0);
      for (int i = 0; i < (overlay ? 24 : detail ? 2 : secondaryFirst ? 20 : 4); ++i)
        drawRect(-1.0f, -1.0f, 1.0f, 1.0f, dFar);
      context->OMSetDepthStencilState(dss, 0);
    };
    if (secondaryFirst && frame >= 10)
      drawAuxiliary();
    context->UpdateSubresource(stereoCb, 0, nullptr, &mainG, 0, 0);

    context->OMSetRenderTargets(1, &rtv, dsv);
    context->ClearRenderTargetView(rtv, clear);
    context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, dClear, 0);

    for (int eye = 0; eye < 2; eye++) {
      const D3D11_VIEWPORT vp = {float(width) * 0.5f * eye, 0, float(width) * 0.5f, float(height), 0, 1};
      context->RSSetViewports(1, &vp);
      drawRect(-1.0f, -1.0f, 1.0f, 1.0f, dFar);
      if (eye == 0)
        drawRect(-1.0f, 0.0f, 0.0f, 1.0f, dNear);
      else
        drawRect(0.0f, 0.0f, 1.0f, 1.0f, dNear);
    }

    if (overlay || detail)
      drawAuxiliary();

    if (preClear) {
      // Simulate VRChat clearing the scene depth buffer before IVRCompositor::Submit
      // on a short pass (4 draws < cold scan threshold of 8) to exercise beforeClear fallback.
      context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, dClear, 0);
    }

    if (mirrorAfter)
      drawMirror();
    if ((secondary || noPose) && frame >= 10)
      drawAuxiliary();
    context->OMSetRenderTargets(0, nullptr, nullptr);

    // One flush per eye submit, as Proton does
    interop->FlushRenderingCommands();
    interop->FlushRenderingCommands();
    Sleep(11);
  }

  std::printf("probe finished after %u frames\n", frame);
  return 0;
}
