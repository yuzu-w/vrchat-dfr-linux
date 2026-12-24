// SPDX-License-Identifier: MIT
// Offscreen D3D11 probe for WiVRn VRChat Avatar Residual MV (WVD1 v3).
//
// Renders a deterministic stereo scene with dual-magic tagged Avatar vertex
// shaders (0x3F57564D + 0x3F535731), non-tagged background/occluders, and
// exercises:
//   - basic          : sign self-test (+10% right -> dx=+0.20, +10% down -> dy=+0.20),
//                      stationary INT16_MIN sentinel, moving camera cancellation,
//                      optional flipY, 4x MSAA, SPI 2-layer, FP16 positions, row_major
//   - toggle         : outfit off for 2 frames then resume (skip 1st frame back, resume next)
//   - blendshape_jump: local vertex jump > 0.35m discarded, then resumes
//   - occlude_cutout : foreground world occluder + PS clip() alpha-cutout gated by scene depth
//   - ambiguous      : duplicate (IB, firstIndex, indexCount) in same eye skipped
//   - dynamic_vbo    : >131k-vertex shared VB triggering async IB [minV, maxV] scan
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

struct IDXGIVkInteropDevice : IUnknown {
  virtual void STDMETHODCALLTYPE GetVulkanHandles(void*, void*, void*) = 0;
  virtual void STDMETHODCALLTYPE GetSubmissionQueue(void*, uint32_t*) = 0;
  virtual void STDMETHODCALLTYPE TransitionSurfaceLayout(void*, const void*, int, int) = 0;
  virtual void STDMETHODCALLTYPE FlushRenderingCommands() = 0;
};

static const GUID IID_IDXGIVkInteropDevice =
  {0xe2ef5fa5, 0xdc21, 0x4af7, {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23}};

static const char* kShadersColMajor = R"(
cbuffer PerDraw : register(b0) {
  float4x4 unity_ObjectToWorld;
  float _WiVRnMvTag;
  float3 _pad0;
};
cbuffer PerEye : register(b1) {
  float4x4 UNITY_MATRIX_VP;
};
cbuffer PsCtrl : register(b0) {
  float cutoutMode;
  float3 psPad;
};
struct VSIn {
  float3 pos : POSITION;
  float2 uv  : TEXCOORD0;
};
struct VSOut {
  float4 pos : SV_Position;
  float2 uv  : TEXCOORD0;
};
VSOut vs_avatar(VSIn v) {
  VSOut o;
  float4 w = mul(unity_ObjectToWorld, float4(v.pos, 1.0));
  o.pos = mul(UNITY_MATRIX_VP, w);
  o.uv = v.uv;
  o.pos.x += _WiVRnMvTag * (asfloat(0x3F57564Du) + unity_ObjectToWorld[0].x);
  o.pos.y += _WiVRnMvTag * (asfloat(0x3F535731u) + UNITY_MATRIX_VP[0].x);
  return o;
}
VSOut vs_world(VSIn v) {
  VSOut o;
  float4 w = mul(unity_ObjectToWorld, float4(v.pos, 1.0));
  o.pos = mul(UNITY_MATRIX_VP, w);
  o.uv = v.uv;
  return o;
}
float4 ps_main(VSOut i) : SV_Target {
  if (cutoutMode > 0.5 && i.uv.x > 0.5 && i.uv.y > 0.5)
    clip(-1.0);
  return float4(0.3, 0.5, 0.7, 1.0);
}
)";

static const char* kShadersRowMajor = R"(
#pragma pack_matrix(row_major)
cbuffer PerDraw : register(b0) {
  float4x4 unity_ObjectToWorld;
  float _WiVRnMvTag;
  float3 _pad0;
};
cbuffer PerEye : register(b1) {
  float4x4 UNITY_MATRIX_VP;
};
struct VSIn {
  float3 pos : POSITION;
  float2 uv  : TEXCOORD0;
};
struct VSOut {
  float4 pos : SV_Position;
  float2 uv  : TEXCOORD0;
};
VSOut vs_avatar(VSIn v) {
  VSOut o;
  float4 w = mul(unity_ObjectToWorld, float4(v.pos, 1.0));
  o.pos = mul(UNITY_MATRIX_VP, w);
  o.uv = v.uv;
  o.pos.x += _WiVRnMvTag * (asfloat(0x3F57564Du) + unity_ObjectToWorld[0].x);
  o.pos.y += _WiVRnMvTag * (asfloat(0x3F535731u) + UNITY_MATRIX_VP[0].x);
  return o;
}
)";

static const char* kShadersOutlineAndSurface = R"(
cbuffer PerDraw : register(b0) {
  float4x4 unity_ObjectToWorld;
  float _WiVRnMvTag;
  float3 _pad0;
};
cbuffer PerEye : register(b1) {
  float4x4 UNITY_MATRIX_VP;
};
struct VSIn {
  float3 pos : POSITION;
  float2 uv  : TEXCOORD0;
};
struct VSOut {
  float4 pos : SV_Position;
  float2 uv  : TEXCOORD0;
};
VSOut vs_avatar_outline(VSIn v) {
  VSOut o;
  // Slightly behind main mesh so both passes coexist cleanly in depth
  float3 p = v.pos + float3(0.0, 0.0, -0.001);
  float4 w = mul(unity_ObjectToWorld, float4(p, 1.0));
  o.pos = mul(UNITY_MATRIX_VP, w);
  o.uv = v.uv;
  o.pos.x += _WiVRnMvTag * (asfloat(0x3F57564Du) + unity_ObjectToWorld[0].x);
  o.pos.y += _WiVRnMvTag * (asfloat(0x3F535732u) + UNITY_MATRIX_VP[0].x);
  return o;
}
VSOut vs_avatar_surface(VSIn v) {
  // Surface Shader vertex modifier pattern: injects dual magic into v.pos before MVP
  v.pos.x += _WiVRnMvTag * (asfloat(0x3F57564Du) + unity_ObjectToWorld[0].x);
  v.pos.y += _WiVRnMvTag * (asfloat(0x3F535731u) + UNITY_MATRIX_VP[0].x);
  VSOut o;
  float4 w = mul(unity_ObjectToWorld, float4(v.pos, 1.0));
  o.pos = mul(UNITY_MATRIX_VP, w);
  o.uv = v.uv;
  return o;
}
)";

static const char* kShadersSpi = R"(
cbuffer PerDraw : register(b0) {
  float4x4 unity_ObjectToWorld;
  float _WiVRnMvTag;
  float3 _pad0;
};
cbuffer StereoPerEye : register(b1) {
  float4x4 unity_StereoMatrixVP[2];
};
struct VSIn {
  float3 pos : POSITION;
  float2 uv  : TEXCOORD0;
  uint inst  : SV_InstanceID;
};
struct VSOut {
  float4 pos   : SV_Position;
  float2 uv    : TEXCOORD0;
  uint   layer : SV_RenderTargetArrayIndex;
};
VSOut vs_avatar_spi(VSIn v) {
  VSOut o;
  uint eye = v.inst & 1u;
  float4 w = mul(unity_ObjectToWorld, float4(v.pos, 1.0));
  o.pos = mul(unity_StereoMatrixVP[eye], w);
  o.uv = v.uv;
  o.layer = eye;
  o.pos.x += _WiVRnMvTag * (asfloat(0x3F57564Du) + unity_ObjectToWorld[0].x);
  o.pos.y += _WiVRnMvTag * (asfloat(0x3F535731u) + unity_StereoMatrixVP[eye][0].x);
  return o;
}
VSOut vs_world_spi(VSIn v) {
  VSOut o;
  uint eye = v.inst & 1u;
  float4 w = mul(unity_ObjectToWorld, float4(v.pos, 1.0));
  o.pos = mul(unity_StereoMatrixVP[eye], w);
  o.uv = v.uv;
  o.layer = eye;
  return o;
}
)";

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
  std::fprintf(stderr, "%s failed: 0x%08lx\n", #call, static_cast<unsigned long>(hr_)); return 1; } } while (0)

struct Mat4 { float m[16] = {}; }; // math row-major: m[r*4 + c]

static Mat4 identity() {
  Mat4 r;
  r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
  return r;
}

static Mat4 translate(float tx, float ty, float tz) {
  Mat4 r = identity();
  r.m[3] = tx; r.m[7] = ty; r.m[11] = tz;
  return r;
}

static Mat4 transpose(const Mat4& a) {
  Mat4 r;
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
      r.m[i * 4 + j] = a.m[j * 4 + i];
  return r;
}

static Mat4 matMul(const Mat4& a, const Mat4& b) {
  Mat4 out;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++)
      for (int k = 0; k < 4; k++)
        out.m[r * 4 + c] += a.m[r * 4 + k] * b.m[k * 4 + c];
  return out;
}

static Mat4 makeProj(float fx, float fy, float n, float f, bool reversed, bool flipY) {
  Mat4 p;
  p.m[0] = fx;
  p.m[5] = flipY ? -fy : fy;
  p.m[14] = -1.0f;
  if (reversed) {
    p.m[10] = n / (f - n);
    p.m[11] = (n * f) / (f - n);
  } else {
    p.m[10] = -f / (f - n);
    p.m[11] = -(n * f) / (f - n);
  }
  return p;
}

static uint16_t f32ToF16(float f) {
  uint32_t x;
  std::memcpy(&x, &f, sizeof(x));
  uint32_t sign = (x >> 16) & 0x8000u;
  int32_t exp = int32_t((x >> 23) & 0xffu) - 127 + 15;
  uint32_t mant = x & 0x7fffffu;
  if (exp <= 0)
    return uint16_t(sign);
  if (exp >= 31)
    return uint16_t(sign | 0x7c00u);
  return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
}

struct VertexF32 {
  float x, y, z;
  float u, v;
};

struct VertexF16 {
  uint16_t x, y, z, w;
  float u, v;
};

struct PerDrawCb {
  Mat4 model;
  float tag;
  float pad[3];
};

struct PerEyeCb {
  Mat4 vp;
};

struct StereoEyeCb {
  Mat4 vp[2];
};

struct PsCtrlCb {
  float cutoutMode;
  float pad[3];
};

static ID3DBlob* compileShader(const char* src, const char* entry, const char* profile, UINT flags = 0) {
  ID3DBlob* blob = nullptr;
  ID3DBlob* err = nullptr;
  HRESULT hr = D3DCompile(src, std::strlen(src), entry, nullptr, nullptr, entry, profile, flags, 0, &blob, &err);
  if (FAILED(hr)) {
    std::fprintf(stderr, "D3DCompile(%s) failed: %s\n", entry,
      err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    if (err) err->Release();
    return nullptr;
  }
  if (err) err->Release();
  return blob;
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "Usage: probe MODE [SAMPLES REVERSED FLIP_Y SPI FP16 ROW_MAJOR FRAMES SLEEP_MS PACKED_DEPTH REUSE]\n");
    return 2;
  }

  const std::string mode = argv[1];
  const UINT samples   = argc > 2 ? std::atoi(argv[2]) : 1;
  const bool reversed  = argc > 3 ? (std::atoi(argv[3]) != 0) : true;
  const bool flipY     = argc > 4 ? (std::atoi(argv[4]) != 0) : false;
  const bool spi       = argc > 5 ? (std::atoi(argv[5]) != 0) : false;
  const bool useFp16   = argc > 6 ? (std::atoi(argv[6]) != 0) : false;
  const bool rowMajor  = argc > 7 ? (std::atoi(argv[7]) != 0) : false;
  const UINT numFrames = argc > 8 ? std::atoi(argv[8]) : 12;
  const UINT sleepMs   = argc > 9 ? std::atoi(argv[9]) : 35;
  const std::string reuse = argc > 11 ? argv[11] : "none";
  const bool reuseIb = reuse == "ib" || reuse == "ib_after";
  const bool reuseVb = reuse == "vb" || reuse == "vb_after";
  const bool ibTail = reuse == "ib_tail";
  if ((reuse != "none" && !reuseIb && !reuseVb && !ibTail) || ((reuseIb || ibTail) && mode == "dynamic_vbo"))
    return 2;

  const UINT eyeW = 1024;
  const UINT eyeH = 1024;
  const UINT rtW = spi ? eyeW : (eyeW * 2);
  const UINT rtH = eyeH;
  const UINT rtLayers = spi ? 2 : 1;

  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* context = nullptr;
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
    D3D11_SDK_VERSION, &device, nullptr, &context));

  IDXGIVkInteropDevice* interop = nullptr;
  CHECK(device->QueryInterface(IID_IDXGIVkInteropDevice, reinterpret_cast<void**>(&interop)));

  // Render target + depth target
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = rtW; td.Height = rtH; td.MipLevels = 1; td.ArraySize = rtLayers;
  td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  td.SampleDesc.Count = samples;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  ID3D11Texture2D* colorTex = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  CHECK(device->CreateTexture2D(&td, nullptr, &colorTex));
  if (spi) {
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = td.Format;
    rd.ViewDimension = samples > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
    if (samples > 1) {
      rd.Texture2DMSArray.FirstArraySlice = 0;
      rd.Texture2DMSArray.ArraySize = 2;
    } else {
      rd.Texture2DArray.MipSlice = 0;
      rd.Texture2DArray.FirstArraySlice = 0;
      rd.Texture2DArray.ArraySize = 2;
    }
    CHECK(device->CreateRenderTargetView(colorTex, &rd, &rtv));
  } else {
    CHECK(device->CreateRenderTargetView(colorTex, nullptr, &rtv));
  }
  colorTex->Release();

  const bool packedDepth = argc > 10 && std::atoi(argv[10]) != 0;
  td.Format = packedDepth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT;
  td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  ID3D11Texture2D* depthTex = nullptr;
  ID3D11DepthStencilView* dsv = nullptr;
  CHECK(device->CreateTexture2D(&td, nullptr, &depthTex));
  if (spi) {
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = td.Format;
    dd.ViewDimension = samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DARRAY;
    if (samples > 1) {
      dd.Texture2DMSArray.FirstArraySlice = 0;
      dd.Texture2DMSArray.ArraySize = 2;
    } else {
      dd.Texture2DArray.MipSlice = 0;
      dd.Texture2DArray.FirstArraySlice = 0;
      dd.Texture2DArray.ArraySize = 2;
    }
    CHECK(device->CreateDepthStencilView(depthTex, &dd, &dsv));
  } else {
    CHECK(device->CreateDepthStencilView(depthTex, nullptr, &dsv));
  }
  depthTex->Release();

  const bool clearCase = mode.rfind("clear_", 0) == 0;
  const bool shared = clearCase || mode.rfind("shared_", 0) == 0;
  const bool hint = mode == "shared_hint" || mode == "shared_first";
  const bool sameView = mode == "shared_same";
  ID3D11RenderTargetView* auxRtv = nullptr;
  if (shared) {
    auto aux = td;
    aux.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    aux.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* tex = nullptr;
    CHECK(device->CreateTexture2D(&aux, nullptr, &tex));
    CHECK(device->CreateRenderTargetView(tex, nullptr, &auxRtv));
    tex->Release();
  }

  // Optional smaller decoy mirror render target (tests mirror isolation)
  ID3D11RenderTargetView* mirrorRtv = nullptr;
  ID3D11DepthStencilView* mirrorDsv = nullptr;
  if (mode == "mirror_decoy" || mode == "camera_mixed") {
    D3D11_TEXTURE2D_DESC md = {};
    md.Width = 1024; md.Height = 512; md.MipLevels = 1; md.ArraySize = 1;
    md.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    md.SampleDesc.Count = 1;
    md.Usage = D3D11_USAGE_DEFAULT;
    md.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* mColor = nullptr;
    CHECK(device->CreateTexture2D(&md, nullptr, &mColor));
    CHECK(device->CreateRenderTargetView(mColor, nullptr, &mirrorRtv));
    mColor->Release();

    md.Format = DXGI_FORMAT_D32_FLOAT;
    md.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ID3D11Texture2D* mDepth = nullptr;
    CHECK(device->CreateTexture2D(&md, nullptr, &mDepth));
    CHECK(device->CreateDepthStencilView(mDepth, nullptr, &mirrorDsv));
    mDepth->Release();
  }

  // Compile shaders
  const bool globals = hint || mode == "shared_conflict" || mode == "camera_globals" || mode == "camera_partial" || mode == "camera_mixed";
  std::string avatarSrc = kShadersColMajor;
  if (globals) {
    // Pack the three scalars into yzw, and the first float3 into yzw.
    avatarSrc.insert(0, R"(
cbuffer CameraGlobals : register(b3) {
  float pad; float _VRChatMirrorMode; float _VRChatCameraMode; float _VRChatFaceMirrorMode;
  float pad2; float3 _VRChatScreenCameraPos;
  float4 _VRChatScreenCameraRot;
  float3 _VRChatMirrorCameraPos; float pad3;
};
)");
    std::string tag = R"(
  o.pos.z += _WiVRnMvTag * (abs(asfloat(0x3F434101u) + _VRChatMirrorMode) + abs(asfloat(0x3F434102u) + _VRChatCameraMode) + abs(asfloat(0x3F434103u) + _VRChatFaceMirrorMode) + abs(asfloat(0x3F434104u) + _VRChatScreenCameraPos.x) + abs(asfloat(0x3F434105u) + _VRChatScreenCameraRot.x) + abs(asfloat(0x3F434106u) + _VRChatMirrorCameraPos.x));
)";
    if (mode == "camera_partial")
      tag.replace(tag.find("3F434106"), 8, "3F434109");
    avatarSrc.insert(avatarSrc.find("return o;"), tag);
  }
  const bool isSurface = (mode == "surface_o3");
  const bool isOutline = (mode == "outline");
  ID3DBlob* vsAvatarBlob = spi
    ? compileShader(kShadersSpi, "vs_avatar_spi", "vs_5_0")
    : (isSurface
        ? compileShader(kShadersOutlineAndSurface, "vs_avatar_surface", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3)
        : compileShader(rowMajor ? kShadersRowMajor : avatarSrc.c_str(), "vs_avatar", "vs_5_0",
                        globals ? D3DCOMPILE_OPTIMIZATION_LEVEL3 : 0));
  ID3DBlob* vsOutlineBlob = isOutline
    ? compileShader(kShadersOutlineAndSurface, "vs_avatar_outline", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3)
    : nullptr;
  ID3DBlob* vsWorldBlob = spi
    ? compileShader(kShadersSpi, "vs_world_spi", "vs_5_0")
    : compileShader(kShadersColMajor, "vs_world", "vs_5_0");
  ID3DBlob* psBlob = compileShader(kShadersColMajor, "ps_main", "ps_5_0");
  if (!vsAvatarBlob || !vsWorldBlob || !psBlob || (isOutline && !vsOutlineBlob))
    return 1;

  ID3D11VertexShader *vsAvatar = nullptr, *vsOutline = nullptr, *vsWorld = nullptr;
  ID3D11PixelShader *psMain = nullptr;
  CHECK(device->CreateVertexShader(vsAvatarBlob->GetBufferPointer(), vsAvatarBlob->GetBufferSize(), nullptr, &vsAvatar));
  if (vsOutlineBlob)
    CHECK(device->CreateVertexShader(vsOutlineBlob->GetBufferPointer(), vsOutlineBlob->GetBufferSize(), nullptr, &vsOutline));
  CHECK(device->CreateVertexShader(vsWorldBlob->GetBufferPointer(), vsWorldBlob->GetBufferSize(), nullptr, &vsWorld));
  CHECK(device->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &psMain));

  // Input layouts (F32 for world/default avatar, optional F16 for avatar)
  D3D11_INPUT_ELEMENT_DESC ilF32[] = {
    { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,    0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
  };
  D3D11_INPUT_ELEMENT_DESC ilF16[] = {
    { "POSITION", 0, DXGI_FORMAT_R16G16B16A16_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
  };

  ID3D11InputLayout *layoutWorld = nullptr, *layoutAvatar = nullptr;
  CHECK(device->CreateInputLayout(ilF32, 2, vsWorldBlob->GetBufferPointer(), vsWorldBlob->GetBufferSize(), &layoutWorld));
  CHECK(device->CreateInputLayout(useFp16 ? ilF16 : ilF32, 2,
    vsAvatarBlob->GetBufferPointer(), vsAvatarBlob->GetBufferSize(), &layoutAvatar));

  // Pipeline states
  D3D11_DEPTH_STENCIL_DESC dssDesc = {};
  dssDesc.DepthEnable = TRUE;
  dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dssDesc.DepthFunc = reversed ? D3D11_COMPARISON_GREATER_EQUAL : D3D11_COMPARISON_LESS_EQUAL;
  ID3D11DepthStencilState* dss = nullptr;
  CHECK(device->CreateDepthStencilState(&dssDesc, &dss));

  D3D11_RASTERIZER_DESC rsDesc = {};
  rsDesc.FillMode = D3D11_FILL_SOLID;
  rsDesc.CullMode = D3D11_CULL_NONE;
  rsDesc.DepthClipEnable = TRUE;
  rsDesc.MultisampleEnable = samples > 1;
  ID3D11RasterizerState* rs = nullptr;
  CHECK(device->CreateRasterizerState(&rsDesc, &rs));

  ID3D11DepthStencilState* always = nullptr;
  ID3D11RasterizerState* clipped = nullptr;
  if (clearCase) {
    dssDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    CHECK(device->CreateDepthStencilState(&dssDesc, &always));
    rsDesc.ScissorEnable = TRUE;
    CHECK(device->CreateRasterizerState(&rsDesc, &clipped));
  }

  // Constant buffers
  D3D11_BUFFER_DESC cbd = {};
  cbd.Usage = D3D11_USAGE_DEFAULT;
  cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  cbd.ByteWidth = sizeof(PerDrawCb);
  ID3D11Buffer* cbDraw = nullptr;
  CHECK(device->CreateBuffer(&cbd, nullptr, &cbDraw));

  struct StereoProbeCb { Mat4 activeVP, p[2], v[2], vp[2]; };
  cbd.ByteWidth = shared ? sizeof(StereoProbeCb) : spi ? sizeof(StereoEyeCb) : sizeof(PerEyeCb);
  ID3D11Buffer* cbEye = nullptr;
  CHECK(device->CreateBuffer(&cbd, nullptr, &cbEye));

  cbd.ByteWidth = sizeof(PsCtrlCb);
  ID3D11Buffer* cbPs = nullptr;
  CHECK(device->CreateBuffer(&cbd, nullptr, &cbPs));

  ID3D11Buffer* cbGlobals = nullptr;
  if (globals) {
    cbd.ByteWidth = 16 * sizeof(float);
    CHECK(device->CreateBuffer(&cbd, nullptr, &cbGlobals));
    context->VSSetConstantBuffers(3, 1, &cbGlobals);
  }

  // Static quads: background (z = -10), foreground occluder (z = -1)
  auto makeQuadVbF32 = [&](float x0, float y0, float x1, float y1, float z, ID3D11Buffer** out) -> HRESULT {
    VertexF32 verts[4] = {
      { x0, y1, z, 0.0f, 0.0f }, // top-left
      { x1, y1, z, 1.0f, 0.0f }, // top-right
      { x1, y0, z, 1.0f, 1.0f }, // bottom-right
      { x0, y0, z, 0.0f, 1.0f }, // bottom-left
    };
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(verts);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA sd = { verts, 0, 0 };
    return device->CreateBuffer(&bd, &sd, out);
  };

  ID3D11Buffer* prop = nullptr;
  if (clearCase)
    CHECK(makeQuadVbF32(.85f, .85f, .89f, .89f, -1.f, &prop));
  ID3D11Buffer *vbBg = nullptr, *vbOcc = nullptr;
  CHECK(makeQuadVbF32(-20.0f, -20.0f, 20.0f, 20.0f, -10.0f, &vbBg));
  // Foreground occluder covers left half (x in [-0.6, 0.0], y in [-0.6, 0.6] at z = -1.0 -> ndc x in [-0.6, 0.0])
  CHECK(makeQuadVbF32(-0.6f, -0.6f, 0.0f, 0.6f, -1.0f, &vbOcc));

  // Avatar VB & IB
  const bool isDynVboGap = (mode == "dynvbo_gap");
  const bool isDynVboRewrite = (mode == "dynvbo_ib_rewrite");
  const bool isSharedIbTwoVbs = (mode == "two_vbs_same_ib");
  const bool isDynVbo = (mode == "dynamic_vbo") || isDynVboGap || isDynVboRewrite;
  const UINT dynVboCount = 200000u;
  const UINT dynVboBase = 150000u;

  ID3D11Buffer *vbAvatar = nullptr, *vbAvatar2 = nullptr, *ibWorld = nullptr, *ibAvatar = nullptr;
  const UINT avatarStride = useFp16 ? sizeof(VertexF16) : sizeof(VertexF32);
  {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = isDynVbo ? (dynVboCount * avatarStride) : (4u * avatarStride);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    CHECK(device->CreateBuffer(&bd, nullptr, &vbAvatar));
    if (isSharedIbTwoVbs)
      CHECK(device->CreateBuffer(&bd, nullptr, &vbAvatar2));
  }

  {
    uint16_t idx[6] = { 0, 1, 2, 0, 2, 3 };
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(idx);
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA sd = { idx, 0, 0 };
    CHECK(device->CreateBuffer(&bd, &sd, &ibWorld));
  }

  {
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    if (isDynVboGap) {
      const UINT baseA = 140000u, baseB = 160000u, baseC = 140004u;
      uint32_t idx[18] = {
        baseA + 0, baseA + 1, baseA + 2, baseA + 0, baseA + 2, baseA + 3,
        baseB + 0, baseB + 1, baseB + 2, baseB + 0, baseB + 2, baseB + 3,
        baseC + 0, baseC + 1, baseC + 2, baseC + 0, baseC + 2, baseC + 3,
      };
      bd.ByteWidth = sizeof(idx);
      D3D11_SUBRESOURCE_DATA sd = { idx, 0, 0 };
      CHECK(device->CreateBuffer(&bd, &sd, &ibAvatar));
    } else if (isDynVboRewrite) {
      const UINT baseA = 140000u;
      uint32_t idx[6] = { baseA + 0, baseA + 1, baseA + 2,
                          baseA + 0, baseA + 2, baseA + 3 };
      bd.ByteWidth = sizeof(idx);
      D3D11_SUBRESOURCE_DATA sd = { idx, 0, 0 };
      CHECK(device->CreateBuffer(&bd, &sd, &ibAvatar));
    } else if (isDynVbo) {
      uint32_t idx[6] = { dynVboBase + 0, dynVboBase + 1, dynVboBase + 2,
                          dynVboBase + 0, dynVboBase + 2, dynVboBase + 3 };
      bd.ByteWidth = sizeof(idx);
      D3D11_SUBRESOURCE_DATA sd = { idx, 0, 0 };
      CHECK(device->CreateBuffer(&bd, &sd, &ibAvatar));
    } else if (isSharedIbTwoVbs) {
      uint16_t idx[12] = { 0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3 };
      bd.ByteWidth = sizeof(idx);
      D3D11_SUBRESOURCE_DATA sd = { idx, 0, 0 };
      CHECK(device->CreateBuffer(&bd, &sd, &ibAvatar));
    } else {
      // Leave one unused byte after six complete R16 indices in the tail case.
      uint16_t idx[7] = { 0, 1, 2, 0, 2, 3, 0 };
      bd.ByteWidth = 6 * sizeof(uint16_t) + (ibTail ? 1 : 0);
      D3D11_SUBRESOURCE_DATA sd = { idx, 0, 0 };
      CHECK(device->CreateBuffer(&bd, &sd, &ibAvatar));
    }
  }

  auto writeQuadAt = [&](void* ptr, UINT base, float x0, float y0, float x1, float y1) {
    const float xs[4] = { x0, x1, x1, x0 };
    const float ys[4] = { y1, y1, y0, y0 };
    const float us[4] = { 0.0f, 1.0f, 1.0f, 0.0f };
    const float vs[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
    if (useFp16) {
      auto* dst = static_cast<VertexF16*>(ptr) + base;
      for (int i = 0; i < 4; i++)
        dst[i] = { f32ToF16(xs[i]), f32ToF16(ys[i]), f32ToF16(0.0f), f32ToF16(1.0f), us[i], vs[i] };
    } else {
      auto* dst = static_cast<VertexF32*>(ptr) + base;
      for (int i = 0; i < 4; i++)
        dst[i] = { xs[i], ys[i], 0.0f, us[i], vs[i] };
    }
  };

  auto writeAvatarQuad = [&](float hx, float hy, float localOffX, float localOffY) {
    D3D11_MAPPED_SUBRESOURCE mapped = {};
    context->Map(vbAvatar, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (isDynVboGap) {
      writeQuadAt(mapped.pData, 140000u, -0.80f + localOffX, -0.50f + localOffY, -0.35f + localOffX, 0.50f + localOffY);
      writeQuadAt(mapped.pData, 160000u, -0.25f + localOffX, -0.50f + localOffY,  0.25f + localOffX, 0.50f + localOffY);
      writeQuadAt(mapped.pData, 140004u,  0.35f + localOffX, -0.50f + localOffY,  0.80f + localOffX, 0.50f + localOffY);
    } else if (isDynVboRewrite) {
      writeQuadAt(mapped.pData, 140000u, -hx + localOffX, -hy + localOffY, hx + localOffX, hy + localOffY);
      writeQuadAt(mapped.pData, 160000u, -hx + localOffX, -hy + localOffY, hx + localOffX, hy + localOffY);
    } else if (isSharedIbTwoVbs) {
      writeQuadAt(mapped.pData, 0u, -0.70f + localOffX, -0.50f, -0.15f + localOffX, 0.50f);
    } else {
      const UINT base = isDynVbo ? dynVboBase : 0u;
      writeQuadAt(mapped.pData, base, -hx + localOffX, -hy + localOffY, hx + localOffX, hy + localOffY);
    }
    context->Unmap(vbAvatar, 0);
    if (isSharedIbTwoVbs) {
      D3D11_MAPPED_SUBRESOURCE mapped2 = {};
      context->Map(vbAvatar2, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped2);
      writeQuadAt(mapped2.pData, 0u, 0.15f, -0.50f + localOffY, 0.70f, 0.50f + localOffY);
      context->Unmap(vbAvatar2, 0);
    }
  };

  auto packMat = [&](const Mat4& m, bool isRowMajorShader) -> Mat4 {
    return isRowMajorShader ? m : transpose(m);
  };

  const float clearColor[4] = { 0, 0, 0, 1 };
  const float dClear = reversed ? 0.0f : 1.0f;
  const float nearZ = 0.1f, farZ = 100.0f;
  const Mat4 proj = makeProj(1.0f, 1.0f, nearZ, farZ, reversed, flipY);

  for (UINT frame = 0; frame < numFrames; ++frame) {
    // Per-mode animation schedule
    float camX = 0.0f;
    float avX = 0.0f, avY = 0.0f, avZ = -2.0f;
    float localOffX = 0.0f, localOffY = 0.0f;
    float hx = 0.6f, hy = 0.6f;
    bool drawAvatar = true;
    bool drawOccluder = false;
    bool cutoutMode = false;
    bool duplicateAvatar = false;

    if (globals && !shared && mode != "camera_mixed") {
      float data[16] = {99, 0, 0, 0, 98, 11, 12, -13, 0, 0, 0, 1, 21, -22, 23, 97};
      if (frame == 1) data[2] = 3;       // screenshot
      if (frame == 2) data[3] = 1;       // face mirror
      if (frame == 3) data[11] = 0;      // unset quaternion
      if (frame == 4) data[1] = 1.5f;    // invalid mode
      if (frame >= 5) data[1] = 1;       // VR mirror
      context->UpdateSubresource(cbGlobals, 0, nullptr, data, 0, 0);
    }

    if (shared || globals || mode == "basic" || mode == "v2_compat" || mode == "surface_o3" || mode == "outline" || mode == "mirror_decoy") {
      if (frame == 0)      { avX = 0.00f; avY =  0.00f; }
      else if (frame == 1) { avX = 0.40f; avY =  0.00f; } // +10% right -> dx = +0.20
      else if (frame == 2) { avX = 0.40f; avY = -0.40f; } // +10% down  -> dy = +0.20
      else if (frame == 3) { avX = 0.40f; avY = -0.40f; } // stationary -> INT16_MIN
      else if (frame == 4) { camX = 0.20f; avX = 0.40f; avY = -0.40f; localOffX = -0.20f; } // cam moves + local shift -0.20m -> dx = -0.10
      else if (frame == 5) { camX = 0.50f; avX = 0.40f; avY = -0.40f; localOffX = -0.20f; } // pure cam move -> INT16_MIN (0 residual)
      else                 { camX = 0.50f; avX = 0.40f; avY = -0.40f; localOffX = -0.20f; }
    } else if (mode == "walk") {
      // Camera and avatar move together. Residual is +0.9 NDC, total motion is zero.
      camX = avX = frame == 0 ? 0.f : 1.8f;
    } else if (mode == "toggle") {
      if (frame == 0)      { avX = 0.00f; }
      else if (frame == 1) { avX = 0.20f; } // dx = +0.10
      else if (frame == 2) { avX = 0.40f; } // dx = +0.10
      else if (frame == 3) { drawAvatar = false; } // toggled off
      else if (frame == 4) { drawAvatar = false; } // toggled off
      else if (frame == 5) { avX = -0.20f; }       // resumed -> MUST skip replay!
      else if (frame == 6) { avX =  0.20f; }       // next frame -> MUST replay dx = +0.20!
      else                 { avX =  0.20f; }
    } else if (mode == "blendshape_jump") {
      if (frame == 0)      { localOffX = 0.00f; }
      else if (frame == 1) { localOffX = 0.20f; } // < 0.35m -> dx = +0.10
      else if (frame == 2) { localOffX = 0.70f; } // jump = +0.50m > 0.35m -> DISCARDED!
      else if (frame == 3) { localOffX = 0.50f; } // delta = -0.20m < 0.35m -> dx = -0.10
      else                 { localOffX = 0.50f; }
    } else if (mode == "occlude_cutout") {
      hx = 0.8f; hy = 0.8f;
      drawOccluder = true;
      cutoutMode = true;
      avX = (frame == 0) ? 0.0f : 0.10f; // dx = +0.05 on frame 1
    } else if (mode.rfind("clone_", 0) == 0) {
      // Walking with a stationary on-screen sleeve. A second instance shares
      // the tagged mesh in frames 2..4. Only the clone toggles visibility.
      camX = avX = float(frame) * 0.12f;
      duplicateAvatar = frame >= 2 && frame <= 4;
      if (mode == "clone_survives" && frame >= 5)
        avX += 1.3f;
    } else if (mode == "ambiguous") {
      duplicateAvatar = true;
      avX = (frame % 2 == 0) ? 0.0f : 0.40f;
    } else if (mode == "dynamic_vbo") {
      if (frame == 0)      { avX = 0.00f; } // triggers async ib_minmax
      else if (frame == 1) { avX = 0.00f; } // extracts first compact posBuf
      else if (frame == 2) { avX = 0.40f; } // replays dx = +0.20!
      else                 { avX = 0.40f; }
    } else if (isDynVboGap || isDynVboRewrite) {
      if (frame == 0)      { avX = 0.00f; }
      else if (frame == 1) { avX = 0.00f; }
      else if (frame == 2) { avX = 0.40f; } // replays dx = +0.20
      else if (frame == 3) { avX = 0.40f; } // gap submesh toggles on / IB rewritten -> rescan
      else if (frame == 4) { avX = 0.40f; } // extract refreshed pool
      else if (frame == 5) { avX = 0.00f; } // replays dx = -0.20
      else if (frame == 6) { avX = 0.40f; } // replays dx = +0.20
      else                 { avX = 0.40f; }
    } else if (isSharedIbTwoVbs) {
      if (frame == 0)      { localOffX =  0.00f; localOffY =  0.00f; }
      else if (frame == 1) { localOffX = -0.20f; localOffY = -0.20f; } // vb1: dx=-0.10, vb2: dy=+0.10 (< 0.35m jump limit)
      else                 { localOffX = -0.20f; localOffY = -0.20f; }
    }

    writeAvatarQuad(hx, hy, localOffX, localOffY);
    if (isDynVboRewrite && frame == 3) {
      const UINT baseB = 160000u;
      const uint32_t indices[6] = { baseB + 0, baseB + 1, baseB + 2,
                                    baseB + 0, baseB + 2, baseB + 3 };
      context->UpdateSubresource(ibAvatar, 0, nullptr, indices, 0, 0);
    }
    if (reuseIb) {
      const uint16_t indices[6] = {0, 1, 2, 0, 2, 3};
      context->UpdateSubresource(ibAvatar, 0, nullptr, indices, 0, 0);
    }

    // Optional decoy mirror pass before main scene pass using the exact same tagged avatar shader
    if (mirrorRtv && mirrorDsv) {
      if (mode == "camera_mixed") {
        const float data[16] = {99, 1, 0, 0, 98, 11, 12, -13, 0, 0, 0, 1, 21, -22, 23, 97};
        context->UpdateSubresource(cbGlobals, 0, nullptr, data, 0, 0);
      }
      context->OMSetRenderTargets(1, &mirrorRtv, mirrorDsv);
      context->ClearRenderTargetView(mirrorRtv, clearColor);
      context->ClearDepthStencilView(mirrorDsv, D3D11_CLEAR_DEPTH, dClear, 0);
      context->OMSetDepthStencilState(dss, 0);
      context->RSSetState(rs);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      context->PSSetShader(psMain, nullptr, 0);
      ID3D11Buffer* mcbs[2] = { cbDraw, cbEye };
      context->VSSetConstantBuffers(0, 2, mcbs);
      context->PSSetConstantBuffers(0, 1, &cbPs);
      PsCtrlCb pc = { 0.0f, {} };
      context->UpdateSubresource(cbPs, 0, nullptr, &pc, 0, 0);
      UINT zero = 0;
      for (int e = 0; e < 2; e++) {
        D3D11_VIEWPORT mvp = { float(512 * e), 0, 512.0f, 512.0f, 0, 1 };
        context->RSSetViewports(1, &mvp);
        // Wildly different mirror camera pose
        PerEyeCb mecb = { packMat(matMul(proj, translate(10.0f - 0.064f * e, 3.0f, -5.0f)), false) };
        context->UpdateSubresource(cbEye, 0, nullptr, &mecb, 0, 0);
        PerDrawCb mpd = { packMat(translate(avX, avY, avZ), false), 0.0f, {} };
        context->UpdateSubresource(cbDraw, 0, nullptr, &mpd, 0, 0);
        context->IASetInputLayout(layoutAvatar);
        context->IASetVertexBuffers(0, 1, &vbAvatar, &avatarStride, &zero);
        context->IASetIndexBuffer(ibAvatar, DXGI_FORMAT_R16_UINT, 0);
        context->VSSetShader(vsAvatar, nullptr, 0);
        context->DrawIndexedInstanced(6, 1, 0, 0, 0);
      }
    }

    if (mode == "camera_mixed") {
      const float data[16] = {99, 0, 0, 0, 98, 11, 12, -13, 0, 0, 0, 1, 0, 0, 0, 97};
      context->UpdateSubresource(cbGlobals, 0, nullptr, data, 0, 0);
    }
    context->OMSetRenderTargets(1, &rtv, dsv);
    context->ClearRenderTargetView(rtv, clearColor);
    context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, dClear, 0);
    context->OMSetDepthStencilState(dss, 0);
    context->RSSetState(rs);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->PSSetShader(psMain, nullptr, 0);

    ID3D11Buffer* cbs[2] = { cbDraw, cbEye };
    context->VSSetConstantBuffers(0, 2, cbs);
    context->PSSetConstantBuffers(0, 1, &cbPs);

    auto setPsCutout = [&](bool on) {
      PsCtrlCb pc = { on ? 1.0f : 0.0f, {} };
      context->UpdateSubresource(cbPs, 0, nullptr, &pc, 0, 0);
    };

    auto makeEyeVP = [&](int eye) -> Mat4 {
      float ex = camX + (eye == 0 ? -0.032f : 0.032f);
      Mat4 V = translate(-ex, 0.0f, 0.0f);
      return matMul(proj, V);
    };

    // Bind two verified stereo poses to separate colour targets sharing
    // exactly one depth attachment, without clearing it between passes.
    auto bindView = [&](int eye, bool auxiliary) {
      StereoProbeCb cb = {};
      for (int e = 0; e < 2; e++) {
        float x = camX + (e ? 0.032f : -0.032f);
        if (auxiliary && !sameView && mode != "shared_rotation")
          x += 3.5f;
        cb.p[e] = proj;
        cb.v[e] = translate(-x, 0, 0);
        if (auxiliary && mode == "shared_rotation") {
          // Rotate about the interocular axis, keeping both eyes fixed.
          cb.v[e].m[5] = cb.v[e].m[10] = -1;
        }
        cb.vp[e] = matMul(cb.p[e], cb.v[e]);
      }
      cb.activeVP = transpose(cb.vp[eye]);
      context->UpdateSubresource(cbEye, 0, nullptr, &cb, 0, 0);
    };

    auto drawScenePass = [&](int eye, bool isSpiPass) {
      if (isSpiPass) {
        D3D11_VIEWPORT vp = { 0, 0, float(eyeW), float(eyeH), 0, 1 };
        context->RSSetViewports(1, &vp);
        StereoEyeCb scb;
        scb.vp[0] = packMat(makeEyeVP(0), false);
        scb.vp[1] = packMat(makeEyeVP(1), false);
        context->UpdateSubresource(cbEye, 0, nullptr, &scb, 0, 0);
      } else {
        D3D11_VIEWPORT vp = { float(eyeW * eye), 0, float(eyeW), float(eyeH), 0, 1 };
        context->RSSetViewports(1, &vp);
        if (shared) {
          bindView(eye, false);
        } else {
          PerEyeCb ecb = { packMat(makeEyeVP(eye), rowMajor) };
          context->UpdateSubresource(cbEye, 0, nullptr, &ecb, 0, 0);
        }
      }

      const UINT instCount = isSpiPass ? 2u : 1u;

      // 1. Background at z = -10m (non-tagged world shader)
      setPsCutout(false);
      PerDrawCb pd = { packMat(identity(), false), 0.0f, {} };
      context->UpdateSubresource(cbDraw, 0, nullptr, &pd, 0, 0);
      if (rowMajor) {
        // World shader is always col-major, so bind col-major VP for world draws
        PerEyeCb ecbW = { packMat(makeEyeVP(eye), false) };
        context->UpdateSubresource(cbEye, 0, nullptr, &ecbW, 0, 0);
      }
      UINT wStride = sizeof(VertexF32), zero = 0;
      context->IASetInputLayout(layoutWorld);
      context->IASetVertexBuffers(0, 1, &vbBg, &wStride, &zero);
      context->IASetIndexBuffer(ibWorld, DXGI_FORMAT_R16_UINT, 0);
      context->VSSetShader(vsWorld, nullptr, 0);
      context->DrawIndexedInstanced(6, instCount, 0, 0, 0);

      if (clearCase) {
        // Exactly 112 depth writes including one avatar draw per eye.
        for (int k = 0; k < 54; k++) {
          pd.model = transpose(translate(0.f, 0.f, -.001f * k));
          context->UpdateSubresource(cbDraw, 0, nullptr, &pd, 0, 0);
          context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
        }
      } else if (shared && !hint) {
        context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
      }

      // 2. Optional foreground occluder at z = -1m (non-tagged)
      if (drawOccluder) {
        context->IASetVertexBuffers(0, 1, &vbOcc, &wStride, &zero);
        context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
      }

      // 3. Avatar quad (tagged dual-magic shader)
      if (drawAvatar) {
        if (rowMajor) {
          PerEyeCb ecbA = { packMat(makeEyeVP(eye), true) };
          context->UpdateSubresource(cbEye, 0, nullptr, &ecbA, 0, 0);
        }
        setPsCutout(cutoutMode);
        const float separation = mode == "clone_near" || mode == "ambiguous" ? 0.3f : 1.3f;
        const bool cloneFirst = duplicateAvatar && mode == "clone_reverse";
        PerDrawCb pdAv = { packMat(translate(avX + (cloneFirst ? separation : 0.f), avY, avZ), rowMajor), 0.0f, {} };
        context->UpdateSubresource(cbDraw, 0, nullptr, &pdAv, 0, 0);

        context->IASetInputLayout(layoutAvatar);
        context->IASetVertexBuffers(0, 1, &vbAvatar, &avatarStride, &zero);
        context->IASetIndexBuffer(ibAvatar, isDynVbo ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT, 0);
        context->VSSetShader(vsAvatar, nullptr, 0);
        if (isDynVboGap) {
          context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
          if (frame >= 3)
            context->DrawIndexedInstanced(6, instCount, 6, 0, 0);
          context->DrawIndexedInstanced(6, instCount, 12, 0, 0);
        } else if (isSharedIbTwoVbs) {
          context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
          context->IASetVertexBuffers(0, 1, &vbAvatar2, &avatarStride, &zero);
          context->DrawIndexedInstanced(6, instCount, 6, 0, 0);
        } else {
          context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
        }

        if (vsOutline) {
          // Outline pass (0x3F535732 -> passKind = 1) on same (IB, 0, 6): must NOT trigger ambiguity
          context->VSSetShader(vsOutline, nullptr, 0);
          context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
        }

        if (duplicateAvatar && (mode != "clone_one_eye" || eye == 0)) {
          // Second identical (IB, 0, 6) draw in same eye -> triggers ambiguity detection!
          PerDrawCb pdClone = { packMat(translate(avX + (cloneFirst ? 0.f : separation), avY, avZ), rowMajor), 0.0f, {} };
          context->UpdateSubresource(cbDraw, 0, nullptr, &pdClone, 0, 0);
          context->DrawIndexedInstanced(6, instCount, 0, 0, 0);
        }
      }
    };

    if (hint || mode == "shared_conflict") {
      const float data[16] = {99, 0, 0, 0, 98, camX, 0, 0, 0, 0, 0, 1, 0, 0, 0, 97};
      context->UpdateSubresource(cbGlobals, 0, nullptr, data, 0, 0);
    }
    auto drawAuxiliary = [&] {
      if (mode == "shared_conflict") {
        const float data[16] = {99, 0, 0, 0, 98, camX + 3.5f, 0, 0, 0, 0, 0, 1, 0, 0, 0, 97};
        context->UpdateSubresource(cbGlobals, 0, nullptr, data, 0, 0);
      }
      context->OMSetRenderTargets(1, &auxRtv, dsv);
      setPsCutout(false);
      for (int e = 0; e < 2; e++) {
        D3D11_VIEWPORT vp = {float(eyeW * e), 0, float(eyeW), float(eyeH), 0, 1};
        context->RSSetViewports(1, &vp);
        bindView(e, true);
        UINT zero = 0;
        PerDrawCb pd = { transpose(translate(sameView ? 5.f : avX, avY, avZ)), 0.f, {} };
        context->UpdateSubresource(cbDraw, 0, nullptr, &pd, 0, 0);
        context->IASetInputLayout(layoutAvatar);
        context->IASetVertexBuffers(0, 1, &vbAvatar, &avatarStride, &zero);
        context->VSSetShader(vsAvatar, nullptr, 0);
        // A duplicate key and a unique one. The latter must not leak into replay.
        if (!sameView) {
          context->IASetIndexBuffer(ibAvatar, DXGI_FORMAT_R16_UINT, 0);
          context->DrawIndexedInstanced(6, 1, 0, 0, 0);
        }
        context->IASetIndexBuffer(ibWorld, DXGI_FORMAT_R16_UINT, 0);
        context->DrawIndexedInstanced(6, 1, 0, 0, 0);
        if (hint) {
          // More depth writes than the main camera on the very first frame.
          context->VSSetShader(vsWorld, nullptr, 0);
          context->DrawIndexedInstanced(6, 1, 0, 0, 0);
        }
      }
    };
    if (mode == "shared_first") {
      drawAuxiliary();
      context->OMSetRenderTargets(1, &rtv, dsv);
    }

    if (spi) {
      drawScenePass(0, true);
    } else {
      drawScenePass(0, false);
      drawScenePass(1, false);
    }

    // No further scene draws use this geometry. A replay of the original
    // draws must not see the next VB allocation or the new IB contents.
    auto reuseGeometry = [&] {
      if (reuseVb)
        writeAvatarQuad(hx, hy, 10.f, 0.f);
      if (reuseIb) {
        const uint16_t degenerate[6] = {};
        context->UpdateSubresource(ibAvatar, 0, nullptr, degenerate, 0, 0);
      }
    };
    if (reuse == "vb" || reuse == "ib")
      reuseGeometry();

    if (clearCase) {
      context->OMSetRenderTargets(1, &auxRtv, dsv);
      context->VSSetShader(vsWorld, nullptr, 0);
      context->IASetInputLayout(layoutWorld);
      UINT stride = sizeof(VertexF32), off = 0;
      context->IASetIndexBuffer(ibWorld, DXGI_FORMAT_R16_UINT, 0);
      context->IASetVertexBuffers(0, 1, &prop, &stride, &off);

      // An explicit DSV clear must still allow a new scene to replace the old one.
      if (mode == "clear_explicit")
        context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, dClear, 0);
      const int post = mode == "clear_27" ? 27 : mode == "clear_28" ? 28
                     : mode == "clear_full" ? 0 : mode == "clear_dense" ? 112 : 48;
      for (int i = 0; i < post; i++) {
        const bool propAlways = i < 2 && mode != "clear_explicit";
        const int e = i == 1 ? 1 : 0;
        D3D11_VIEWPORT vp = {float(eyeW * e), 0, float(eyeW), float(eyeH), 0, 1};
        if (propAlways && mode == "clear_viewport")
          vp.Height *= .25f;
        context->RSSetViewports(1, &vp);
        if (propAlways && mode == "clear_scissor") {
          D3D11_RECT rect = {LONG(eyeW * e), 0, LONG(eyeW * e + 64), 64};
          context->RSSetScissorRects(1, &rect);
          context->RSSetState(clipped);
        } else {
          context->RSSetState(rs);
        }
        // Reuse the same stereo CB to let the pose scanner verify the tail.
        if (i < 3) bindView(e, false);
        context->OMSetDepthStencilState(propAlways ? always : dss, 0);
        PerDrawCb pd = { transpose(translate(camX, 0, -.0001f * i)), 0.f, {} };
        context->UpdateSubresource(cbDraw, 0, nullptr, &pd, 0, 0);
        context->DrawIndexedInstanced(6, propAlways && mode == "clear_instances" ? 4 : 1, 0, 0, 0);
      }
      if (mode == "clear_full" || mode == "clear_tail") {
        // Real far-depth clear with a fullscreen quad per eye.
        context->OMSetDepthStencilState(always, 0);
        context->IASetVertexBuffers(0, 1, &vbBg, &stride, &off);
        PerDrawCb pd = { identity(), 0.f, {} };
        context->UpdateSubresource(cbDraw, 0, nullptr, &pd, 0, 0);
        StereoProbeCb cb = {};
        Mat4 farVp = proj;
        farVp.m[10] = reversed ? 0.f : -1.f;
        farVp.m[11] = 0.f;
        cb.activeVP = transpose(farVp);
        context->UpdateSubresource(cbEye, 0, nullptr, &cb, 0, 0);
        for (int e = 0; e < 2; e++) {
          D3D11_VIEWPORT vp = {float(eyeW * e), 0, float(eyeW), float(eyeH), 0, 1};
          context->RSSetViewports(1, &vp);
          context->DrawIndexedInstanced(6, 1, 0, 0, 0);
        }
      }
    } else if (shared && mode != "shared_first" && (mode != "shared_toggle" || (frame >= 1 && frame <= 3))) {
      drawAuxiliary();
    }
    if (mode == "shared_preclear")
      context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, dClear, 0);
    if (reuse == "vb_after" || reuse == "ib_after")
      reuseGeometry();
    context->OMSetRenderTargets(0, nullptr, nullptr);

    // Double flush per frame, like Proton vrclient
    interop->FlushRenderingCommands();
    interop->FlushRenderingCommands();
    Sleep(sleepMs);
  }

  // Give DXVK worker thread time to publish the last frame
  Sleep(250);
  std::printf("avatar_probe mode=%s finished after %u frames\n", mode.c_str(), numFrames);
  return 0;
}
