/*
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace fvm {

// Configuration of the frame budget controller.
//
// Frame times are milliseconds, all quotas are per rendered frame. The controller steers
// a single dimensionless `scale`; every quota below is derived from it, so tweaking a
// bound does not alter the control loop itself.
struct FrameBudgetConfig {
  float targetFps = 60.0f;
  float deadbandMs = 1.5f;           // tolerance above the target frame time before backing off
  float increaseStep = 0.05f;        // additive increase of scale per good update
  float decreaseFactor = 0.85f;      // multiplicative decrease of scale per bad update
  float burstScale = 0.25f;          // scale multiplier applied by onCameraJump()
  float initialScale = 1.0f;         // 1.0 == the configured static limits
  float minScale = 0.05f;
  float maxScale = 4.0f;
  float interactionScaleCap = 0.5f;  // temporary cap on the effective scale while interacting
  uint32_t smoothingFrames = 8;      // median window, 0 is treated as 1
  uint32_t minLoadsPerFrame = 1;
  uint32_t maxLoadsPerFrame = 128;
  uint64_t minTransferBytesPerFrame = 256ull * 1024;
  uint64_t maxTransferBytesPerFrame = 32ull * 1024 * 1024;
  float minLodErrorScale = 0.5f;
  float maxLodErrorScale = 4.0f;
};

// Derived per-frame outputs, refreshed eagerly by `update()`/`reset()`/`setConfig()`,
// so `state()` can hand out a reference that stays valid until the next call.
struct FrameBudgetState {
  float frameMsP50 = 0.0f;          // median of the smoothed frame times, 0 until sampled
  float scale = 1.0f;               // adaptive multiplier, always within [minScale, maxScale]
  uint32_t loadQuota = 0;           // group loads allowed this frame
  uint64_t transferQuotaBytes = 0;  // upload bytes allowed this frame
  float lodErrorScale = 1.0f;       // multiplier for the LOD error threshold
  bool interacting = false;         // last interaction flag passed to update()
};

// Adaptive frame budget for progressive streaming and LOD selection.
//
// Measured frame times are smoothed with a median window (the upper median is used for
// even window sizes) and steer an AIMD loop around the target frame time:
// - median above target + deadband: scale *= decreaseFactor
// - otherwise:                      scale += increaseStep (clamped to maxScale)
// Probing upward whenever the frame is healthy is what lets the controller recover after a
// back-off even on a frame-rate capped display, where the frame time sits at the refresh
// interval instead of dropping below the target.
//
// While the camera interacts the effective scale is capped, without overwriting the learned
// scale: the cap is lifted as soon as interaction ends. A camera jump cuts the learned scale
// immediately, so the frames after a teleport recover gradually instead of stalling on a load
// burst.
//
// `update()` does not allocate (the ring and the median scratch are sized up front).
// The class is not thread-safe; drive it from the render thread.
class FrameBudgetController {
public:
  explicit FrameBudgetController(const FrameBudgetConfig& config = {});

  // Restores `initialScale` (clamped), clears the smoothing window and interaction flag.
  void reset();

  // Applies a new configuration. The current scale is kept (clamped to the new bounds);
  // the smoothing window is cleared only when `smoothingFrames` changes.
  void setConfig(const FrameBudgetConfig& config);
  const FrameBudgetConfig& config() const;

  // Call once per rendered frame with the measured frame time in milliseconds.
  // Samples that are not finite or not positive are ignored, they cannot be real frame
  // times and would otherwise poison the median for the whole window.
  void update(float frameMs, bool interacting);

  // Call when the camera jumps/teleports: immediately cuts scale by burstScale.
  void onCameraJump();

  const FrameBudgetState& state() const;

private:
  uint32_t windowSize() const;
  float clampScale(float scale) const;
  float effectiveScale(bool interacting) const;
  float computeMedian();
  void recomputeState();

  FrameBudgetConfig m_config;
  FrameBudgetState m_state;
  float m_baseScale = 1.0f;      // learned AIMD scale, effective scale derives from it
  std::vector<float> m_samples;  // ring buffer of `windowSize()` frame times
  std::vector<float> m_scratch;  // scratch copy used by the median, same size
  uint32_t m_sampleCount = 0;    // valid samples in the ring, <= windowSize()
  uint32_t m_sampleHead = 0;     // next write position
};

// Deterministic self test, returns false and fills *error on failure.
bool runFrameBudgetSelfTest(std::string* error = nullptr);

}  // namespace fvm
