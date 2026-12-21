/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include "frame_budget.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace fvm {

namespace {

// clamps `value` into [lo, hi], tolerating reversed bounds so a malformed config can
// never trigger the undefined behavior of std::clamp with lo > hi
double clampDouble(double value, double lo, double hi) {
  const double low = std::min(lo, hi);
  const double high = std::max(lo, hi);
  return std::min(std::max(value, low), high);
}

// std::llround is undefined for values outside the range of long long, saturate instead
// so an absurd quota bound degrades gracefully instead of invoking undefined behavior
uint64_t roundToU64(double value) {
  const double maxRoundable = double(std::numeric_limits<int64_t>::max());
  if(value >= maxRoundable) {
    return uint64_t(std::numeric_limits<int64_t>::max());
  }
  return uint64_t(std::llround(std::max(value, 0.0)));
}

}  // namespace

FrameBudgetController::FrameBudgetController(const FrameBudgetConfig& config) : m_config(config) {
  reset();
}

void FrameBudgetController::reset() {
  const uint32_t window = windowSize();
  m_samples.assign(window, 0.0f);
  m_scratch.assign(window, 0.0f);
  m_sampleCount = 0;
  m_sampleHead = 0;

  m_state = {};
  m_baseScale = clampScale(m_config.initialScale);
  m_state.scale = m_baseScale;

  recomputeState();
}

void FrameBudgetController::setConfig(const FrameBudgetConfig& config) {
  m_config = config;

  const uint32_t window = windowSize();
  if(m_samples.size() != window) {
    m_samples.assign(window, 0.0f);
    m_scratch.assign(window, 0.0f);
    m_sampleCount = 0;
    m_sampleHead = 0;
    m_state.frameMsP50 = 0.0f;
  }

  m_baseScale = clampScale(m_baseScale);
  m_state.scale = effectiveScale(m_state.interacting);
  recomputeState();
}

const FrameBudgetConfig& FrameBudgetController::config() const {
  return m_config;
}

void FrameBudgetController::update(float frameMs, bool interacting) {
  if(std::isfinite(frameMs) && frameMs > 0.0f) {
    const uint32_t window = windowSize();
    m_samples[m_sampleHead] = frameMs;
    m_sampleHead = (m_sampleHead + 1) % window;
    m_sampleCount = std::min(m_sampleCount + 1, window);
  }

  m_state.frameMsP50 = computeMedian();

  if(m_sampleCount > 0) {
    const float targetMs = 1000.0f / std::max(m_config.targetFps, 1.0f);

    if(m_state.frameMsP50 > targetMs + m_config.deadbandMs) {
      m_baseScale *= m_config.decreaseFactor;
    } else {
      // probing upward whenever the frame is healthy also recovers from a back-off on a
      // frame-rate capped display, where the frame time never drops below the target
      m_baseScale += m_config.increaseStep;
    }
  }

  m_baseScale = clampScale(m_baseScale);
  m_state.interacting = interacting;
  // the interaction cap only limits the effective scale, the learned scale is kept
  m_state.scale = effectiveScale(interacting);

  recomputeState();
}

void FrameBudgetController::onCameraJump() {
  // `clampScale` also enforces `max(minScale, ...)`, without relying on minScale <= maxScale
  m_baseScale = clampScale(m_baseScale * m_config.burstScale);
  m_state.scale = effectiveScale(m_state.interacting);

  recomputeState();
}

const FrameBudgetState& FrameBudgetController::state() const {
  return m_state;
}

uint32_t FrameBudgetController::windowSize() const {
  return std::max<uint32_t>(m_config.smoothingFrames, 1u);
}

float FrameBudgetController::clampScale(float scale) const {
  const float low = std::min(m_config.minScale, m_config.maxScale);
  const float high = std::max(m_config.minScale, m_config.maxScale);
  return std::min(std::max(scale, low), high);
}

float FrameBudgetController::effectiveScale(bool interacting) const {
  float scale = m_baseScale;
  if(interacting) {
    scale = std::min(scale, m_config.interactionScaleCap);
  }
  return clampScale(scale);
}

float FrameBudgetController::computeMedian() {
  if(m_sampleCount == 0) {
    return 0.0f;
  }

  // while the ring is not full the valid samples are the first `m_sampleCount` entries;
  // once it is full all `windowSize()` entries are valid, so a straight copy works in
  // both cases regardless of where `m_sampleHead` currently points
  std::copy_n(m_samples.begin(), m_sampleCount, m_scratch.begin());

  const auto mid = m_scratch.begin() + m_sampleCount / 2;
  std::nth_element(m_scratch.begin(), mid, m_scratch.begin() + m_sampleCount);

  // for an even count this is the upper median, which biases the loop towards the slower
  // frames of the window and makes decreases trigger a little earlier
  return *mid;
}

void FrameBudgetController::recomputeState() {
  const float scale = m_state.scale;

  // clamp in double space before rounding, this keeps the quotas inside their configured
  // bounds (rounding first would give the same result for integer bounds)
  const double loads = clampDouble(double(m_config.maxLoadsPerFrame) * double(scale),
                                   double(m_config.minLoadsPerFrame), double(m_config.maxLoadsPerFrame));
  const double bytes = clampDouble(double(m_config.maxTransferBytesPerFrame) * double(scale),
                                   double(m_config.minTransferBytesPerFrame),
                                   double(m_config.maxTransferBytesPerFrame));

  const float lodLow = std::min(m_config.minLodErrorScale, m_config.maxLodErrorScale);
  const float lodHigh = std::max(m_config.minLodErrorScale, m_config.maxLodErrorScale);
  const float lod = 1.0f / std::max(scale, 1e-6f);

  m_state.loadQuota = uint32_t(roundToU64(loads));
  m_state.transferQuotaBytes = roundToU64(bytes);
  m_state.lodErrorScale = std::min(std::max(lod, lodLow), lodHigh);
}

//////////////////////////////////////////////////////////////////////////
//
// Self test

namespace {

bool expectTrue(bool condition, const std::string& what, std::string* error) {
  if(condition) {
    return true;
  }
  if(error) {
    *error = what;
  }
  return false;
}

bool expectNear(float actual, float expected, float epsilon, const std::string& what, std::string* error) {
  return expectTrue(std::fabs(actual - expected) <= epsilon,
                    what + " (expected " + std::to_string(expected) + ", got " + std::to_string(actual) + ")", error);
}

bool expectU64(uint64_t actual, uint64_t expected, const std::string& what, std::string* error) {
  return expectTrue(actual == expected,
                    what + " (expected " + std::to_string(expected) + ", got " + std::to_string(actual) + ")", error);
}

}  // namespace

bool runFrameBudgetSelfTest(std::string* error) {
  if(error) {
    error->clear();
  }

  const float kEps = 1e-5f;

  // Note on the "20 ms" case: 20 ms is 50 fps, which is *slower* than the default 60 fps
  // target, so the AIMD has to reduce the scale. The increase path is exercised with the
  // same 20 ms frames against a 30 fps target (33.3 ms), where 20 ms is a good frame.

  // 1) good frames drive scale and every quota to its maximum
  {
    FrameBudgetConfig cfg;
    cfg.targetFps = 30.0f;
    FrameBudgetController controller(cfg);

    for(uint32_t i = 0; i < 256; i++) {
      controller.update(20.0f, false);
    }

    const FrameBudgetState& state = controller.state();
    if(!expectNear(state.scale, cfg.maxScale, kEps, "good frames must raise scale to maxScale", error)) {
      return false;
    }
    if(!expectU64(state.loadQuota, cfg.maxLoadsPerFrame,
                  "good frames must raise loadQuota to maxLoadsPerFrame", error)) {
      return false;
    }
    if(!expectU64(state.transferQuotaBytes, cfg.maxTransferBytesPerFrame,
                  "good frames must raise transferQuotaBytes to maxTransferBytesPerFrame", error)) {
      return false;
    }
    if(!expectNear(state.lodErrorScale, cfg.minLodErrorScale, kEps,
                   "scale above 1 must clamp lodErrorScale to minLodErrorScale", error)) {
      return false;
    }
    if(!expectNear(state.frameMsP50, 20.0f, kEps, "frameMsP50 must track the constant frame time", error)) {
      return false;
    }
    if(!expectTrue(!state.interacting, "interacting must be false after non-interacting updates", error)) {
      return false;
    }
  }

  // direction check: at the default 60 fps target a 20 ms frame is slower than target
  {
    FrameBudgetController controller;
    const float before = controller.state().scale;
    controller.update(20.0f, false);
    if(!expectTrue(controller.state().scale < before, "20 ms against a 60 fps target must reduce scale", error)) {
      return false;
    }
  }

  // 2) bad frames drive scale and quotas down to their minimum
  {
    FrameBudgetConfig cfg;
    FrameBudgetController controller(cfg);

    for(uint32_t i = 0; i < 256; i++) {
      controller.update(40.0f, false);
    }

    const FrameBudgetState& state = controller.state();
    if(!expectNear(state.scale, cfg.minScale, kEps, "bad frames must lower scale to minScale", error)) {
      return false;
    }
    // 128 * 0.05 = 6.4 -> 6, above minLoadsPerFrame, so the quota floor is not hit here
    if(!expectU64(state.loadQuota, 6, "loadQuota must follow minScale with the default bounds", error)) {
      return false;
    }
    if(!expectU64(state.transferQuotaBytes, 1677722,
                  "transferQuotaBytes must follow minScale with the default bounds", error)) {
      return false;
    }
    if(!expectNear(state.lodErrorScale, cfg.maxLodErrorScale, kEps,
                   "scale below 1 must clamp lodErrorScale to maxLodErrorScale", error)) {
      return false;
    }
  }

  // 2b) with a smaller floor the load and transfer quotas reach their configured minimum
  {
    FrameBudgetConfig cfg;
    cfg.minScale = 0.005f;
    FrameBudgetController controller(cfg);

    for(uint32_t i = 0; i < 256; i++) {
      controller.update(40.0f, false);
    }

    const FrameBudgetState& state = controller.state();
    if(!expectNear(state.scale, cfg.minScale, kEps, "scale must reach the custom minScale", error)) {
      return false;
    }
    if(!expectU64(state.loadQuota, cfg.minLoadsPerFrame, "loadQuota must reach minLoadsPerFrame", error)) {
      return false;
    }
    if(!expectU64(state.transferQuotaBytes, cfg.minTransferBytesPerFrame,
                  "transferQuotaBytes must reach minTransferBytesPerFrame", error)) {
      return false;
    }
    if(!expectNear(state.lodErrorScale, cfg.maxLodErrorScale, kEps,
                   "lodErrorScale must stay clamped at the top", error)) {
      return false;
    }
  }

  // 3) camera jumps cut the scale by burstScale and never go below minScale
  {
    FrameBudgetConfig cfg;
    FrameBudgetController controller(cfg);

    controller.reset();
    const float before = controller.state().scale;
    controller.onCameraJump();

    if(!expectNear(controller.state().scale, before * cfg.burstScale, kEps,
                   "onCameraJump must multiply scale by burstScale", error)) {
      return false;
    }
    // 128 * (1.0 * 0.25) = 32
    if(!expectU64(controller.state().loadQuota, 32, "loadQuota must follow the post-jump scale", error)) {
      return false;
    }
  }
  {
    FrameBudgetConfig cfg;
    cfg.initialScale = 0.1f;
    FrameBudgetController controller(cfg);

    controller.onCameraJump();

    if(!expectNear(controller.state().scale, cfg.minScale, kEps, "onCameraJump must clamp to minScale", error)) {
      return false;
    }
  }

  // 4) interaction caps the scale, without ever raising a scale that is already below it
  {
    FrameBudgetConfig cfg;
    cfg.targetFps = 30.0f;
    cfg.initialScale = cfg.maxScale;
    FrameBudgetController controller(cfg);

    controller.update(20.0f, true);

    if(!expectNear(controller.state().scale, cfg.interactionScaleCap, kEps,
                   "interacting must cap scale at interactionScaleCap", error)) {
      return false;
    }
    if(!expectTrue(controller.state().interacting, "interacting must be stored in the state", error)) {
      return false;
    }

    controller.update(20.0f, false);

    // the cap is temporary: the learned scale (maxScale here) comes back once interaction ends
    if(!expectNear(controller.state().scale, cfg.maxScale, kEps,
                   "the cap must be lifted once interaction ends, restoring the learned scale", error)) {
      return false;
    }
    if(!expectTrue(!controller.state().interacting, "interacting must be cleared once interaction ends", error)) {
      return false;
    }
  }
  {
    FrameBudgetConfig cfg;
    cfg.initialScale = 0.5f;
    FrameBudgetController controller(cfg);

    // 40 ms is bad at 60 fps: 0.5 * 0.85 = 0.425, below the 0.5 cap
    controller.update(40.0f, true);

    if(!expectNear(controller.state().scale, cfg.initialScale * cfg.decreaseFactor, kEps,
                   "the interaction cap must not raise a scale below it", error)) {
      return false;
    }
  }

  // 5) quotas and the smoothed frame time stay consistent over a long deterministic mix
  {
    FrameBudgetConfig cfg;
    FrameBudgetController controller(cfg);
    std::vector<float> history;
    history.reserve(cfg.smoothingFrames);

    uint32_t seed = 0x9e3779b9u;
    for(uint32_t frame = 0; frame < 5000; frame++) {
      seed = seed * 1664525u + 1013904223u;
      const float frameMs = 1.0f + 119.0f * float((seed >> 8) & 0xffffu) / 65535.0f;
      const bool interacting = (seed & 0x1fu) == 0u;

      controller.update(frameMs, interacting);
      const FrameBudgetState& state = controller.state();

      history.push_back(frameMs);
      if(history.size() > cfg.smoothingFrames) {
        history.erase(history.begin());
      }
      std::vector<float> sorted = history;
      const auto mid = sorted.begin() + sorted.size() / 2;
      std::nth_element(sorted.begin(), mid, sorted.end());
      const float expectedP50 = *mid;

      const uint64_t expectedLoads = uint64_t(std::llround(std::min(
          std::max(double(cfg.maxLoadsPerFrame) * double(state.scale), double(cfg.minLoadsPerFrame)),
          double(cfg.maxLoadsPerFrame))));
      const uint64_t expectedBytes = uint64_t(std::llround(std::min(
          std::max(double(cfg.maxTransferBytesPerFrame) * double(state.scale), double(cfg.minTransferBytesPerFrame)),
          double(cfg.maxTransferBytesPerFrame))));
      const float expectedLod = std::min(std::max(1.0f / std::max(state.scale, 1e-6f), cfg.minLodErrorScale),
                                         cfg.maxLodErrorScale);

      if(state.scale < cfg.minScale || state.scale > cfg.maxScale) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": scale " + std::to_string(state.scale) + " outside ["
                   + std::to_string(cfg.minScale) + ", " + std::to_string(cfg.maxScale) + "]";
        }
        return false;
      }
      if(state.loadQuota < cfg.minLoadsPerFrame || state.loadQuota > cfg.maxLoadsPerFrame) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": loadQuota " + std::to_string(state.loadQuota) + " outside ["
                   + std::to_string(cfg.minLoadsPerFrame) + ", " + std::to_string(cfg.maxLoadsPerFrame) + "]";
        }
        return false;
      }
      if(state.transferQuotaBytes < cfg.minTransferBytesPerFrame
         || state.transferQuotaBytes > cfg.maxTransferBytesPerFrame) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": transferQuotaBytes " + std::to_string(state.transferQuotaBytes)
                   + " outside [" + std::to_string(cfg.minTransferBytesPerFrame) + ", "
                   + std::to_string(cfg.maxTransferBytesPerFrame) + "]";
        }
        return false;
      }
      if(state.lodErrorScale < cfg.minLodErrorScale || state.lodErrorScale > cfg.maxLodErrorScale) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": lodErrorScale " + std::to_string(state.lodErrorScale)
                   + " outside [" + std::to_string(cfg.minLodErrorScale) + ", " + std::to_string(cfg.maxLodErrorScale)
                   + "]";
        }
        return false;
      }
      if(state.loadQuota != expectedLoads) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": loadQuota expected " + std::to_string(expectedLoads) + ", got "
                   + std::to_string(state.loadQuota);
        }
        return false;
      }
      if(state.transferQuotaBytes != expectedBytes) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": transferQuotaBytes expected " + std::to_string(expectedBytes)
                   + ", got " + std::to_string(state.transferQuotaBytes);
        }
        return false;
      }
      if(std::fabs(state.lodErrorScale - expectedLod) > 1e-4f) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": lodErrorScale expected " + std::to_string(expectedLod)
                   + ", got " + std::to_string(state.lodErrorScale);
        }
        return false;
      }
      if(std::fabs(state.frameMsP50 - expectedP50) > kEps) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": frameMsP50 expected " + std::to_string(expectedP50) + ", got "
                   + std::to_string(state.frameMsP50);
        }
        return false;
      }
      if(state.interacting != interacting) {
        if(error) {
          *error = "frame " + std::to_string(frame) + ": interacting flag not stored";
        }
        return false;
      }
    }
  }

  // 6) lodErrorScale is the inverse of scale, clamped on both ends
  {
    FrameBudgetConfig cfg;
    FrameBudgetController controller(cfg);

    controller.reset();
    if(!expectNear(controller.state().lodErrorScale, 1.0f, kEps, "lodErrorScale must be 1 / scale", error)) {
      return false;
    }
    if(!expectNear(controller.state().lodErrorScale * controller.state().scale, 1.0f, kEps,
                   "lodErrorScale * scale must be 1 inside the clamp range", error)) {
      return false;
    }

    cfg.initialScale = 0.1f;
    FrameBudgetController low(cfg);
    cfg.initialScale = 3.0f;
    FrameBudgetController high(cfg);

    if(!expectNear(low.state().lodErrorScale, cfg.maxLodErrorScale, kEps,
                   "lodErrorScale must clamp to maxLodErrorScale", error)) {
      return false;
    }
    if(!expectNear(high.state().lodErrorScale, cfg.minLodErrorScale, kEps,
                   "lodErrorScale must clamp to minLodErrorScale", error)) {
      return false;
    }
    if(!expectTrue(low.state().lodErrorScale > high.state().lodErrorScale,
                   "lodErrorScale must decrease as scale increases", error)) {
      return false;
    }
  }

  // 7) smoothingFrames == 0 behaves like a single sample window
  {
    FrameBudgetConfig cfg;
    cfg.targetFps = 30.0f;
    cfg.smoothingFrames = 0;
    FrameBudgetController controller(cfg);

    controller.update(10.0f, false);
    if(!expectNear(controller.state().frameMsP50, 10.0f, kEps, "a zero window must keep the last sample", error)) {
      return false;
    }
    controller.update(30.0f, false);
    if(!expectNear(controller.state().frameMsP50, 30.0f, kEps, "a zero window must keep the last sample", error)) {
      return false;
    }
    controller.update(20.0f, false);
    if(!expectNear(controller.state().frameMsP50, 20.0f, kEps, "a zero window must keep the last sample", error)) {
      return false;
    }
  }

  // 8) reset restores the initial scale, clears the window and the interaction flag
  {
    FrameBudgetConfig cfg;
    FrameBudgetController controller(cfg);

    for(uint32_t i = 0; i < 16; i++) {
      controller.update(40.0f, true);
    }
    controller.reset();

    const FrameBudgetState& state = controller.state();
    if(!expectNear(state.scale, cfg.initialScale, kEps, "reset must restore initialScale", error)) {
      return false;
    }
    if(!expectNear(state.frameMsP50, 0.0f, kEps, "reset must clear frameMsP50", error)) {
      return false;
    }
    if(!expectTrue(!state.interacting, "reset must clear the interaction flag", error)) {
      return false;
    }
    if(!expectU64(state.loadQuota, 128, "reset must recompute loadQuota from initialScale", error)) {
      return false;
    }
    if(!expectU64(state.transferQuotaBytes, 33554432,
                  "reset must recompute transferQuotaBytes from initialScale", error)) {
      return false;
    }
    if(!expectNear(state.lodErrorScale, 1.0f, kEps, "reset must recompute lodErrorScale from initialScale", error)) {
      return false;
    }
  }

  // 9) setConfig keeps the current scale, clamped to the new bounds
  {
    FrameBudgetConfig cfg;
    FrameBudgetController controller(cfg);

    cfg.maxScale = 0.3f;
    cfg.maxLoadsPerFrame = 64;
    controller.setConfig(cfg);

    if(!expectNear(controller.state().scale, 0.3f, kEps, "setConfig must clamp scale to the new maxScale", error)) {
      return false;
    }
    if(!expectNear(controller.config().maxScale, 0.3f, kEps, "setConfig must store the configuration", error)) {
      return false;
    }
    if(!expectU64(controller.state().loadQuota, 19, "setConfig must recompute loadQuota", error)) {
      return false;
    }
  }

  return true;
}

}  // namespace fvm
