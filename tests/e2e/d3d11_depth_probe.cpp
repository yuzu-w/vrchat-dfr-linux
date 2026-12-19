// SPDX-License-Identifier: MIT
// Offscreen D3D11 probe for the WiVRn depth export patch. Draws a known
// stereo depth scene into a side-by-side RGBA16F eye target with a depth
// buffer, then calls IDXGIVkInteropDevice::FlushRenderingCommands twice per
// frame, the way Proton's vrclient does on each eye's IVRCompositor::Submit.
//
// Scene, in view-space metres (D3D projection with the given near/far):
//   everything                       : FAR_M
//   left eye, top-left quarter       : NEAR_M
//   right eye, top-right quarter     : NEAR_M
// "Top" is NDC +y, which D3D11 stores in row 0.
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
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
float4 vs(uint id : SV_VertexID) : SV_Position {
  // Two clockwise triangles covering bounds (x0, y0, x1, y1) in NDC
  static const float2 corners[6] = { float2(0,1), float2(1,1), float2(0,0), float2(0,0), float2(1,1), float2(1,0) };
  float2 c = corners[id];
  return float4(lerp(bounds.x, bounds.z, c.x), lerp(bounds.y, bounds.w, c.y), depth, 1.0);
}
float4 ps(float4 pos : SV_Position) : SV_Target { return float4(0.2, 0.4, 0.6, 1.0); }
)";

#define CHECK(call) do { HRESULT hr_ = (call); if (FAILED(hr_)) { \
  std::fprintf(stderr, "%s failed: 0x%08lx\n", #call, static_cast<unsigned long>(hr_)); return 1; } } while (0)

struct RectConstants { float bounds[4]; float depth; float pad[3]; };

static float projectDepth(float z, float n, float f, bool reversed) {
  float d = f * (z - n) / (z * (f - n));
  return reversed ? 1.0f - d : d;
}

int main(int argc, char** argv) {
  if (argc < 8) {
    std::fprintf(stderr, "Usage: probe WIDTH HEIGHT SECONDS SAMPLES REVERSED NEAR_M FAR_M [PROJ_NEAR PROJ_FAR]\n");
    return 2;
  }
  const UINT width = std::atoi(argv[1]), height = std::atoi(argv[2]);
  const double seconds = std::atof(argv[3]);
  const UINT samples = std::atoi(argv[4]);
  const bool reversed = std::atoi(argv[5]) != 0;
  const float nearM = std::atof(argv[6]), farM = std::atof(argv[7]);
  const float projNear = argc > 8 ? std::atof(argv[8]) : 0.001f;  // the patch default
  const float projFar = argc > 9 ? std::atof(argv[9]) : 1000.0f;

  ID3D11Device* device = nullptr;
  ID3D11DeviceContext* context = nullptr;
  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
    D3D11_SDK_VERSION, &device, nullptr, &context));

  IDXGIVkInteropDevice* interop = nullptr;
  CHECK(device->QueryInterface(IID_IDXGIVkInteropDevice, reinterpret_cast<void**>(&interop)));

  D3D11_TEXTURE2D_DESC desc = {};
  desc.Width = width; desc.Height = height; desc.MipLevels = 1; desc.ArraySize = 1;
  desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
  desc.SampleDesc.Count = samples;
  desc.Usage = D3D11_USAGE_DEFAULT;
  desc.BindFlags = D3D11_BIND_RENDER_TARGET;
  ID3D11Texture2D* target = nullptr;
  ID3D11RenderTargetView* rtv = nullptr;
  CHECK(device->CreateTexture2D(&desc, nullptr, &target));
  CHECK(device->CreateRenderTargetView(target, nullptr, &rtv));

  // Depth-stencil only, no shader resource binding: the patch must make it sampleable
  D3D11_TEXTURE2D_DESC depthDesc = desc;
  depthDesc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
  depthDesc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  ID3D11Texture2D* depthTex = nullptr;
  ID3D11DepthStencilView* dsv = nullptr;
  CHECK(device->CreateTexture2D(&depthDesc, nullptr, &depthTex));
  CHECK(device->CreateDepthStencilView(depthTex, nullptr, &dsv));

  D3D11_DEPTH_STENCIL_DESC dssDesc = {};
  dssDesc.DepthEnable = TRUE;
  dssDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dssDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;
  ID3D11DepthStencilState* dss = nullptr;
  CHECK(device->CreateDepthStencilState(&dssDesc, &dss));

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
  const float dFar = projectDepth(farM, projNear, projFar, reversed);
  const float dNear = projectDepth(nearM, projNear, projFar, reversed);

  auto drawRect = [&](float x0, float y0, float x1, float y1, float depth) {
    RectConstants c = {{x0, y0, x1, y1}, depth, {}};
    context->UpdateSubresource(cb, 0, nullptr, &c, 0, 0);
    context->Draw(6, 0);
  };

  DWORD start = GetTickCount();
  unsigned frame = 0;

  for (; (GetTickCount() - start) / 1000.0 < seconds; ++frame) {
    context->OMSetRenderTargets(1, &rtv, dsv);
    context->OMSetDepthStencilState(dss, 0);
    context->RSSetState(rs);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(vs, nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &cb);
    context->PSSetShader(ps, nullptr, 0);
    context->ClearRenderTargetView(rtv, clear);
    context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, reversed ? 0.0f : 1.0f, 0);

    for (int eye = 0; eye < 2; eye++) {
      const D3D11_VIEWPORT vp = {float(width) * 0.5f * eye, 0, float(width) * 0.5f, float(height), 0, 1};
      context->RSSetViewports(1, &vp);
      drawRect(-1.0f, -1.0f, 1.0f, 1.0f, dFar);
      if (eye == 0)
        drawRect(-1.0f, 0.0f, 0.0f, 1.0f, dNear);
      else
        drawRect(0.0f, 0.0f, 1.0f, 1.0f, dNear);
    }

    context->OMSetRenderTargets(0, nullptr, nullptr);

    // One flush per eye submit, as Proton does
    interop->FlushRenderingCommands();
    interop->FlushRenderingCommands();
    Sleep(11);
  }

  std::printf("probe finished after %u frames\n", frame);
  return 0;
}
