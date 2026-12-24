// SPDX-License-Identifier: MIT
// Unit tests for dxvk_wivrn_depth_pose.h and the WVD1 v2 SlotHeader ABI.

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "dxvk_wivrn_depth_shm.h"
#include "dxvk_wivrn_depth_pose.h"

using namespace dxvk::wivrn_depth;

static_assert(ShmVersion == 2u);
static_assert(sizeof(SlotHeader) == 192);
static_assert(offsetof(SlotHeader, viewMatrix) == 64);
static_assert(offsetof(SlotHeader, poseFlags) == 160);
static_assert(offsetof(SlotHeader, ipdWorld) == 164);
static_assert(offsetof(SlotHeader, detectedNearZ) == 168);
static_assert(offsetof(SlotHeader, detectedFarZ) == 176);

static bool near(float a, float b, float tol = 1e-3f) {
  return std::fabs(a - b) <= tol;
}

static Mat4 makeRotY(float rad) {
  float c = std::cos(rad), s = std::sin(rad);
  Mat4 m;
  m.m[0] = c;  m.m[2] = s;
  m.m[5] = 1.0f;
  m.m[8] = -s; m.m[10] = c;
  m.m[15] = 1.0f;
  return m;
}

static Mat4 makeRotX(float rad) {
  float c = std::cos(rad), s = std::sin(rad);
  Mat4 m;
  m.m[0] = 1.0f;
  m.m[5] = c; m.m[6] = -s;
  m.m[9] = s; m.m[10] = c;
  m.m[15] = 1.0f;
  return m;
}

static Mat4 invertRigid(const Mat4& v) {
  Mat4 inv;
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 3; c++)
      inv.m[r * 4 + c] = v.m[c * 4 + r];
  }
  for (int r = 0; r < 3; r++) {
    inv.m[r * 4 + 3] = -(inv.m[r * 4 + 0] * v.m[3]
                       + inv.m[r * 4 + 1] * v.m[7]
                       + inv.m[r * 4 + 2] * v.m[11]);
  }
  inv.m[15] = 1.0f;
  return inv;
}

// Builds Unity-style LH world (+Z fwd) -> RH view (-Z fwd, det=-1), or LH view (+Z fwd, det=+1).
static Mat4 makeEyeView(const float headPos[3], const Mat4& headRot, float eyeOffsetX, float cantYawRad, bool rhView) {
  Mat4 eyeRot = matMul(headRot, makeRotY(cantYawRad));
  float eyePos[3] = {
    headPos[0] + headRot.m[0] * eyeOffsetX,
    headPos[1] + headRot.m[4] * eyeOffsetX,
    headPos[2] + headRot.m[8] * eyeOffsetX,
  };

  Mat4 v;
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 3; c++)
      v.m[r * 4 + c] = eyeRot.m[c * 4 + r];
    v.m[r * 4 + 3] = -(v.m[r * 4 + 0] * eyePos[0]
                     + v.m[r * 4 + 1] * eyePos[1]
                     + v.m[r * 4 + 2] * eyePos[2]);
  }
  v.m[15] = 1.0f;

  if (rhView)
    negateViewZ(v);
  return v;
}

static Mat4 makeD3dProj(float fx, float fy, float shiftX, float shiftY,
                        float n, float f, bool reversed, bool infFar,
                        bool rhView, bool flipY, bool oblique = false) {
  Mat4 p;
  p.m[0] = fx;
  p.m[2] = rhView ? -shiftX : shiftX;
  p.m[5] = flipY ? -fy : fy;
  p.m[6] = rhView ? -shiftY : shiftY;
  p.m[14] = rhView ? -1.0f : 1.0f;

  float c0, c1;
  if (infFar) {
    if (reversed) { c0 = 0.0f; c1 = n; }
    else          { c0 = 1.0f; c1 = -n; }
  } else {
    if (reversed) { c0 = -n / (f - n); c1 = (n * f) / (f - n); }
    else          { c0 = f / (f - n);  c1 = -(n * f) / (f - n); }
  }

  p.m[10] = rhView ? -c0 : c0;
  p.m[11] = c1;

  if (oblique) {
    p.m[8] = 0.15f;
    p.m[9] = -0.25f;
  }
  return p;
}

static Mat4 makeGlDecoyProj(float fx, float fy, float n, float f) {
  Mat4 p;
  p.m[0] = fx;
  p.m[5] = fy;
  p.m[10] = -(f + n) / (f - n);
  p.m[11] = -(2.0f * f * n) / (f - n);
  p.m[14] = -1.0f;
  return p;
}

static void writeMat(std::vector<uint8_t>& buf, size_t off, const Mat4& m, bool cbRowMajor) {
  assert(off + 64u <= buf.size());
  float out[16];
  if (cbRowMajor) {
    std::memcpy(out, m.m, sizeof(out));
  } else {
    for (int r = 0; r < 4; r++)
      for (int c = 0; c < 4; c++)
        out[c * 4 + r] = m.m[r * 4 + c];
  }
  std::memcpy(buf.data() + off, out, sizeof(out));
}

static void checkViewMatches(const float got[12], const Mat4& expected, const char* label) {
  for (int i = 0; i < 12; i++) {
    if (!near(got[i], expected.m[i], 2e-3f)) {
      std::fprintf(stderr, "FAIL %s: view[%d] got=%g expected=%g\n", label, i, got[i], expected.m[i]);
      std::abort();
    }
  }
}

static void testUnityStereoGlobals() {
  const float head[3] = { 12.5f, 1.7f, -43.2f };
  const Mat4 rot = matMul(makeRotY(0.6f), makeRotX(-0.2f));
  const float ipd = 0.064f;
  const float n = 0.05f, f = 250.0f;

  Mat4 v[2] = {
    makeEyeView(head, rot, -ipd * 0.5f, 0.0f, true),
    makeEyeView(head, rot,  ipd * 0.5f, 0.0f, true),
  };
  Mat4 invV[2] = { invertRigid(v[0]), invertRigid(v[1]) };
  Mat4 w2c[2] = {
    makeEyeView(head, rot, -ipd * 0.5f, 0.0f, false),
    makeEyeView(head, rot,  ipd * 0.5f, 0.0f, false),
  };
  Mat4 p[2] = {
    makeD3dProj(1.05f, 1.12f, -0.08f, 0.02f, n, f, true, false, true, true),
    makeD3dProj(1.05f, 1.12f,  0.08f, 0.02f, n, f, true, false, true, true),
  };
  Mat4 vp[2] = { matMul(p[0], v[0]), matMul(p[1], v[1]) };
  Mat4 glP[2] = { makeGlDecoyProj(1.05f, 1.12f, n, f), makeGlDecoyProj(1.05f, 1.12f, n, f) };

  std::vector<uint8_t> cb(1024u, 0u);
  // Put decoys BEFORE the real matrices to make sure offset order does not matter
  writeMat(cb, 0,   glP[0],  true);
  writeMat(cb, 64,  glP[1],  true);
  writeMat(cb, 128, w2c[0],  true);
  writeMat(cb, 192, w2c[1],  true);
  writeMat(cb, 256, invV[0], true);
  writeMat(cb, 320, invV[1], true);
  writeMat(cb, 384, p[0],    true);
  writeMat(cb, 448, p[1],    true);
  writeMat(cb, 512, v[0],    true);
  writeMat(cb, 576, v[1],    true);
  writeMat(cb, 640, vp[0],   true);
  writeMat(cb, 704, vp[1],   true);

  StereoPoseResult res;
  assert(extractStereoPoseFromCb(cb.data(), cb.size(), false, res));
  assert(res.valid);
  assert((res.poseFlags & PoseFlagVerifiedByVP) != 0u);
  assert((res.poseFlags & PoseFlagLeftHandedWorld) != 0u);
  assert((res.poseFlags & PoseFlagObliqueProj) == 0u);
  assert((res.poseFlags & PoseFlagViewportSplit) == 0u);
  assert(res.hasDetectedClip);
  assert(res.detectedReversedZ);
  assert(!res.infiniteFar);
  assert(near(res.ipdWorld, ipd, 1e-4f));
  assert(near(res.detectedNearZ[0], n, 1e-4f));
  assert(near(res.detectedFarZ[0], f, 0.5f));
  checkViewMatches(res.viewMatrix[0], v[0], "unity-eye0");
  checkViewMatches(res.viewMatrix[1], v[1], "unity-eye1");

  // Verify swapEyes swaps both eyes cleanly
  StereoPoseResult swapped;
  assert(extractStereoPoseFromCb(cb.data(), cb.size(), true, swapped) == false
      || (swapped.poseFlags & PoseFlagVerifiedByVP) == 0u); // baseline b.x flips sign if eyes swapped

  // Swap actual matrices inside CB and enable swapEyes
  std::vector<uint8_t> cbSwapped(1024u, 0u);
  writeMat(cbSwapped, 0,   p[1],  true);
  writeMat(cbSwapped, 64,  p[0],  true);
  writeMat(cbSwapped, 128, v[1],  true);
  writeMat(cbSwapped, 192, v[0],  true);
  writeMat(cbSwapped, 256, vp[1], true);
  writeMat(cbSwapped, 320, vp[0], true);
  assert(extractStereoPoseFromCb(cbSwapped.data(), cbSwapped.size(), true, swapped));
  assert((swapped.poseFlags & PoseFlagVerifiedByVP) != 0u);
  checkViewMatches(swapped.viewMatrix[0], v[0], "swap-eye0");
  checkViewMatches(swapped.viewMatrix[1], v[1], "swap-eye1");

  // Verify cache hit and invalidation when layout shifts
  PoseOffsetCache cache;
  cache.update(uint32_t(cb.size()), 1u, res);
  const auto* entry = cache.find(uint32_t(cb.size()), 1u);
  assert(entry != nullptr);
  StereoPoseResult cachedRes;
  assert(tryCachedStereoPose(cb.data(), cb.size(), *entry, false, cachedRes));
  checkViewMatches(cachedRes.viewMatrix[0], v[0], "cache-hit");

  // Corrupt cached region -> cache check must fail
  assert(!tryCachedStereoPose(cbSwapped.data(), cbSwapped.size(), *entry, false, cachedRes));
  cache.invalidate(uint32_t(cb.size()), 1u);
  assert(cache.find(uint32_t(cb.size()), 1u) == nullptr);
}

static void testClipVariants() {
  struct Case { const char* name; bool reversed; bool infFar; bool rhView; bool flipY; bool colMajor; };
  const Case cases[] = {
    { "std-finite-rh",     false, false, true,  true,  true  },
    { "rev-finite-rh",     true,  false, true,  false, true  },
    { "rev-inf-rh",        true,  true,  true,  true,  true  },
    { "std-inf-rh",        false, true,  true,  false, true  },
    { "rev-finite-col",    true,  false, true,  true,  false },
    { "rev-finite-lhview", true,  false, false, true,  true  },
    { "rev-inf-lhview",    true,  true,  false, true,  false },
  };

  const float head[3] = { -3.0f, 1.5f, 8.0f };
  const Mat4 rot = makeRotY(-0.4f);
  const float ipd = 0.062f;
  const float n = 0.02f, f = 150.0f;

  for (const auto& c : cases) {
    Mat4 vRaw[2] = {
      makeEyeView(head, rot, -ipd * 0.5f, 0.0f, c.rhView),
      makeEyeView(head, rot,  ipd * 0.5f, 0.0f, c.rhView),
    };
    Mat4 vExpected[2] = {
      makeEyeView(head, rot, -ipd * 0.5f, 0.0f, true),
      makeEyeView(head, rot,  ipd * 0.5f, 0.0f, true),
    };
    Mat4 p[2] = {
      makeD3dProj(1.0f, 1.0f, -0.05f, 0.0f, n, f, c.reversed, c.infFar, c.rhView, c.flipY),
      makeD3dProj(1.0f, 1.0f,  0.05f, 0.0f, n, f, c.reversed, c.infFar, c.rhView, c.flipY),
    };
    Mat4 vp[2] = { matMul(p[0], vRaw[0]), matMul(p[1], vRaw[1]) };

    std::vector<uint8_t> cb(512u, 0u);
    writeMat(cb, 0,   p[0],    !c.colMajor);
    writeMat(cb, 64,  p[1],    !c.colMajor);
    writeMat(cb, 128, vRaw[0], !c.colMajor);
    writeMat(cb, 192, vRaw[1], !c.colMajor);
    writeMat(cb, 256, vp[0],   !c.colMajor);
    writeMat(cb, 320, vp[1],   !c.colMajor);

    StereoPoseResult res;
    assert(extractStereoPoseFromCb(cb.data(), cb.size(), false, res));
    assert((res.poseFlags & PoseFlagVerifiedByVP) != 0u);
    assert((res.poseFlags & PoseFlagLeftHandedWorld) != 0u);
    assert(res.hasDetectedClip);
    assert(res.detectedReversedZ == c.reversed);
    assert(res.infiniteFar == c.infFar);
    assert(near(res.detectedNearZ[0], n, 1e-4f));
    if (c.infFar)
      assert(res.detectedFarZ[0] == 0.0f);
    else
      assert(near(res.detectedFarZ[0], f, 0.5f));
    checkViewMatches(res.viewMatrix[0], vExpected[0], c.name);
    checkViewMatches(res.viewMatrix[1], vExpected[1], c.name);
  }
}

static void testCantedFarFromOriginAndIdentityAndScaling() {
  // 1) Canted eyes (15 deg total toe-out -> +-7.5 deg) at 1000 m from origin
  const float farHead[3] = { 1000.0f, 50.0f, -800.0f };
  const Mat4 farRot = makeRotY(1.2f);
  const float cant = 0.1309f; // 7.5 deg
  Mat4 vFar[2] = {
    makeEyeView(farHead, farRot, -0.032f, -cant, true),
    makeEyeView(farHead, farRot,  0.032f,  cant, true),
  };
  Mat4 invFar[2] = { invertRigid(vFar[0]), invertRigid(vFar[1]) };
  float det0 = 0.0f, det1 = 0.0f, ipd = 0.0f;
  assert(isRigidMat4(vFar[0], det0) && isRigidMat4(vFar[1], det1));
  assert(checkStereoViewPair(vFar[0], vFar[1], det0, det1, false, ipd));
  assert(near(ipd, 0.064f, 1e-3f));
  assert(isRigidMat4(invFar[0], det0) && isRigidMat4(invFar[1], det1));
  assert(!checkStereoViewPair(invFar[0], invFar[1], det0, det1, false, ipd));

  // 2) Identity rotation at origin: V passes, InvV rejected by b.x > 0
  const float zero[3] = { 0.0f, 0.0f, 0.0f };
  const Mat4 id = makeRotY(0.0f);
  Mat4 vId[2] = {
    makeEyeView(zero, id, -0.0315f, 0.0f, true),
    makeEyeView(zero, id,  0.0315f, 0.0f, true),
  };
  Mat4 invId[2] = { invertRigid(vId[0]), invertRigid(vId[1]) };
  assert(isRigidMat4(vId[0], det0) && isRigidMat4(vId[1], det1));
  assert(checkStereoViewPair(vId[0], vId[1], det0, det1, false, ipd));
  assert(!checkStereoViewPair(invId[0], invId[1], det0, det1, false, ipd));

  // 3) VRChat avatar scaling: 0.1x tiny (6.3 mm) and 10x giant (63 cm)
  for (float scale : { 0.1f, 10.0f }) {
    float sIpd = 0.063f * scale;
    Mat4 vS[2] = {
      makeEyeView(zero, id, -sIpd * 0.5f, 0.0f, true),
      makeEyeView(zero, id,  sIpd * 0.5f, 0.0f, true),
    };
    assert(isRigidMat4(vS[0], det0) && isRigidMat4(vS[1], det1));
    assert(checkStereoViewPair(vS[0], vS[1], det0, det1, false, ipd));
    assert(near(ipd, sIpd, 1e-4f));
  }

  // 4) Skybox (zero translation, IPD == 0) rejected
  Mat4 sky[2] = {
    makeEyeView(zero, farRot, 0.0f, 0.0f, true),
    makeEyeView(zero, farRot, 0.0f, 0.0f, true),
  };
  assert(isRigidMat4(sky[0], det0) && isRigidMat4(sky[1], det1));
  assert(!checkStereoViewPair(sky[0], sky[1], det0, det1, false, ipd));
}

static void testTier2AndObliqueMirror() {
  const float head[3] = { 1.0f, 1.6f, 2.0f };
  const Mat4 rot = makeRotY(0.25f);
  const float ipd = 0.063f;

  Mat4 v[2] = {
    makeEyeView(head, rot, -ipd * 0.5f, 0.0f, true),
    makeEyeView(head, rot,  ipd * 0.5f, 0.0f, true),
  };
  Mat4 invV[2] = { invertRigid(v[0]), invertRigid(v[1]) };
  Mat4 w2c[2] = {
    makeEyeView(head, rot, -ipd * 0.5f, 0.0f, false),
    makeEyeView(head, rot,  ipd * 0.5f, 0.0f, false),
  };

  // Tier 2 (no P/VP): must pick det<0 V over det>0 w2c and over invV
  std::vector<uint8_t> cbT2(512u, 0u);
  writeMat(cbT2, 0,   w2c[0],  true);
  writeMat(cbT2, 64,  w2c[1],  true);
  writeMat(cbT2, 128, invV[0], true);
  writeMat(cbT2, 192, invV[1], true);
  writeMat(cbT2, 256, v[0],    true);
  writeMat(cbT2, 320, v[1],    true);

  StereoPoseResult res;
  assert(extractStereoPoseFromCb(cbT2.data(), cbT2.size(), false, res));
  assert((res.poseFlags & PoseFlagVerifiedByVP) == 0u);
  assert((res.poseFlags & PoseFlagLeftHandedWorld) != 0u);
  assert(!res.hasDetectedClip);
  checkViewMatches(res.viewMatrix[0], v[0], "tier2-eye0");

  // Oblique mirror projection must be flagged and must not emit clip planes
  Mat4 pObl[2] = {
    makeD3dProj(1.0f, 1.0f, 0.0f, 0.0f, 0.01f, 100.0f, true, false, true, true, true),
    makeD3dProj(1.0f, 1.0f, 0.0f, 0.0f, 0.01f, 100.0f, true, false, true, true, true),
  };
  Mat4 vpObl[2] = { matMul(pObl[0], v[0]), matMul(pObl[1], v[1]) };
  std::vector<uint8_t> cbMirror(512u, 0u);
  writeMat(cbMirror, 0,   pObl[0],  true);
  writeMat(cbMirror, 64,  pObl[1],  true);
  writeMat(cbMirror, 128, v[0],     true);
  writeMat(cbMirror, 192, v[1],     true);
  writeMat(cbMirror, 256, vpObl[0], true);
  writeMat(cbMirror, 320, vpObl[1], true);

  assert(extractStereoPoseFromCb(cbMirror.data(), cbMirror.size(), false, res));
  assert((res.poseFlags & PoseFlagObliqueProj) != 0u);
  assert(!res.hasDetectedClip);
}

static void testCrossCbAndViewportSplit() {
  const float head[3] = { -4.0f, 1.8f, 9.0f };
  const Mat4 rot = makeRotY(-0.5f);
  const float ipd = 0.065f;
  const float n = 0.01f, f = 500.0f;

  Mat4 v[2] = {
    makeEyeView(head, rot, -ipd * 0.5f, 0.0f, true),
    makeEyeView(head, rot,  ipd * 0.5f, 0.0f, true),
  };
  Mat4 p[2] = {
    makeD3dProj(1.0f, 1.0f, -0.05f, 0.0f, n, f, true, false, true, true),
    makeD3dProj(1.0f, 1.0f,  0.05f, 0.0f, n, f, true, false, true, true),
  };
  Mat4 vp[2] = { matMul(p[0], v[0]), matMul(p[1], v[1]) };

  // Cross-CB Tier 1
  std::vector<uint8_t> cbP(128u), cbV(128u), cbVP(128u);
  writeMat(cbP,  0, p[0],  true); writeMat(cbP,  64, p[1],  true);
  writeMat(cbV,  0, v[0],  true); writeMat(cbV,  64, v[1],  true);
  writeMat(cbVP, 0, vp[0], true); writeMat(cbVP, 64, vp[1], true);
  std::vector<CbBlobView> blobs = {
    { cbP.data(),  cbP.size(),  128u, 0u },
    { cbV.data(),  cbV.size(),  128u, 1u },
    { cbVP.data(), cbVP.size(), 128u, 2u },
  };
  StereoPoseResult res;
  assert(extractStereoPoseCrossCb(blobs, false, res));
  assert((res.poseFlags & PoseFlagVerifiedByVP) != 0u);
  assert(res.hasDetectedClip);
  assert(near(res.detectedNearZ[0], n, 1e-4f));
  assert(near(res.detectedFarZ[0], f, 1.0f));
  checkViewMatches(res.viewMatrix[0], v[0], "cross-cb-eye0");

  // Viewport-split single-eye fallback
  std::vector<uint8_t> cbL(192u), cbR(192u);
  writeMat(cbL, 0, p[0], true); writeMat(cbL, 64, v[0], true); writeMat(cbL, 128, vp[0], true);
  writeMat(cbR, 0, p[1], true); writeMat(cbR, 64, v[1], true); writeMat(cbR, 128, vp[1], true);
  SingleEyeResult lEye, rEye;
  assert(extractSingleEyeViewFromCb(cbL.data(), cbL.size(), lEye));
  assert(extractSingleEyeViewFromCb(cbR.data(), cbR.size(), rEye));
  assert(pairSingleEyeViews(lEye, rEye, false, res));
  assert((res.poseFlags & PoseFlagVerifiedByVP) != 0u);
  assert((res.poseFlags & PoseFlagViewportSplit) != 0u);
  checkViewMatches(res.viewMatrix[0], v[0], "split-eye0");
  checkViewMatches(res.viewMatrix[1], v[1], "split-eye1");
}

int main() {
  testUnityStereoGlobals();
  testClipVariants();
  testCantedFarFromOriginAndIdentityAndScaling();
  testTier2AndObliqueMirror();
  testCrossCbAndViewportSplit();
  std::printf("wivrn_depth_pose_unit: all tests passed\n");
  return 0;
}
