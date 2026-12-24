// SPDX-License-Identifier: MIT
// Unit tests for WVD1 v3 SHM ABI, v2 prefix compatibility, and Avatar MV magic constants.

#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>

#include "dxvk_wivrn_depth_shm.h"
#include "dxvk_wivrn_avatar_mv_info.h"

using namespace dxvk::wivrn_depth;

// Locked Contract 1: Dual-magic constants
static_assert(dxvk::kAvatarMagicModel     == 0x3F57564Du);
static_assert(dxvk::kAvatarMagicVp        == 0x3F535731u);
static_assert(dxvk::kAvatarMagicVpOutline == 0x3F535732u);

// Locked Contract 2: WVD1 v3 ABI + v2 backwards compatibility
static_assert(ShmMagic     == 0x31445657u);
static_assert(ShmVersionV2 == 2u);
static_assert(ShmVersion   == 3u);
static_assert(NumSlots     == 4u);
static_assert(MaxDim       == 512u);
static_assert(MaxPixels    == 524288u);
static_assert(MaxMvSamples == 524288u);
static_assert(SlotFlagHasResidualMv == (1u << 8));

static_assert(sizeof(ServerControl) == 64);
static_assert(sizeof(ProducerHeader) == 64);

static_assert(sizeof(SlotHeaderV2) == 192);
static_assert(sizeof(SlotHeader) == 256);

// Bytes 0..183 of SlotHeader must be identical between v2 and v3
#define ASSERT_SAME_OFFSET(field) \
  static_assert(offsetof(SlotHeaderV2, field) == offsetof(SlotHeader, field))

ASSERT_SAME_OFFSET(stateSeq);
ASSERT_SAME_OFFSET(flags);
ASSERT_SAME_OFFSET(frameSeq);
ASSERT_SAME_OFFSET(producerTimestampNs);
ASSERT_SAME_OFFSET(echoedServerFrame);
ASSERT_SAME_OFFSET(width);
ASSERT_SAME_OFFSET(height);
ASSERT_SAME_OFFSET(depthFormat);
ASSERT_SAME_OFFSET(precisionBits);
ASSERT_SAME_OFFSET(reserved0);
ASSERT_SAME_OFFSET(nearZ);
ASSERT_SAME_OFFSET(farZ);
ASSERT_SAME_OFFSET(payloadBytes);
ASSERT_SAME_OFFSET(reserved1);
ASSERT_SAME_OFFSET(viewMatrix);
ASSERT_SAME_OFFSET(poseFlags);
ASSERT_SAME_OFFSET(ipdWorld);
ASSERT_SAME_OFFSET(detectedNearZ);
ASSERT_SAME_OFFSET(detectedFarZ);

// Bytes 184..255 of v3 SlotHeader
static_assert(offsetof(SlotHeader, mvFlags)        == 184);
static_assert(offsetof(SlotHeader, mvPayloadBytes) == 188);
static_assert(offsetof(SlotHeader, mvBbox)         == 192);
static_assert(offsetof(SlotHeader, mvWidth)        == 208);
static_assert(offsetof(SlotHeader, mvHeight)       == 210);
static_assert(offsetof(SlotHeader, mvMaxAbsNdc)    == 212);
static_assert(offsetof(SlotHeader, mvAvatarDraws)  == 216);
static_assert(offsetof(SlotHeader, mvSkippedDraws) == 220);
static_assert(offsetof(SlotHeader, reserved3)      == 224);

static_assert(offsetof(Slot, hdr)      == 0);
static_assert(offsetof(Slot, pixels)   == 256);
static_assert(offsetof(Slot, mvPixels) == 1048832);
static_assert(sizeof(Slot)             == 3145984);
static_assert(offsetof(Shm, producer)  == 64);
static_assert(offsetof(Shm, slots)     == 128);
static_assert(sizeof(Shm)              == 12584064);

static void quantizeSentinel(bool valid, float dx, float dy, float maxAbsNdc, int16_t& qx, int16_t& qy) {
  if (!valid) {
    qx = 0;
    qy = 0;
    return;
  }
  auto q = [maxAbsNdc](float v) -> int16_t {
    float s = v / maxAbsNdc;
    if (s > 1.0f) s = 1.0f;
    if (s < -1.0f) s = -1.0f;
    int32_t iv = int32_t(std::lround(s * 32767.0f));
    if (iv > 32767) iv = 32767;
    if (iv < -32767) iv = -32767;
    return int16_t(iv);
  };
  qx = q(dx);
  qy = q(dy);
  if (qx == 0 && qy == 0) {
    qx = std::numeric_limits<int16_t>::min();
    qy = std::numeric_limits<int16_t>::min();
  }
}

int main() {
  // Check bit pattern of magic floats matches specification documentation
  float fModel = 0.0f, fVp = 0.0f;
  uint32_t uModel = dxvk::kAvatarMagicModel;
  uint32_t uVp = dxvk::kAvatarMagicVp;
  static_assert(sizeof(float) == sizeof(uint32_t));
  __builtin_memcpy(&fModel, &uModel, 4);
  __builtin_memcpy(&fVp, &uVp, 4);
  assert(std::fabs(fModel - 0.8411606f) < 1e-6f);
  assert(std::fabs(fVp - 0.8255492f) < 1e-6f);

  // Check sentinel encoding contract
  int16_t qx = 0, qy = 0;
  quantizeSentinel(false, 0.2f, 0.2f, 2.0f, qx, qy);
  assert(qx == 0 && qy == 0);

  quantizeSentinel(true, 0.0f, 0.0f, 2.0f, qx, qy);
  assert(qx == -32768 && qy == -32768);

  quantizeSentinel(true, 0.20f, -0.20f, 2.0f, qx, qy);
  assert(qx == 3277 && qy == -3277);
  assert(std::fabs((float(qx) / 32767.0f) * 2.0f - 0.20f) < 1e-4f);

  quantizeSentinel(true, 5.0f, -5.0f, 2.0f, qx, qy);
  assert(qx == 32767 && qy == -32767);

  // Check default DxvkAvatarMvInfo state
  dxvk::DxvkAvatarMvInfo info;
  assert(!info.isMyAvatar);
  assert(info.passKind == 0u);
  assert(!info.vpIsStereoArray);

  std::printf("wivrn_avatar_mv_unit: all tests passed\n");
  return 0;
}
