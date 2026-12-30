/*
 * Copyright (C) 2026 PixelOS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define LOG_TAG "android.hardware.vibrator-service.sunny"

#include "Vibrator.h"

#include <android-base/file.h>
#include <android-base/logging.h>

#include <chrono>
#include <cmath>
#include <map>
#include <string>
#include <thread>
#include <utility>

namespace aidl {
namespace android {
namespace hardware {
namespace vibrator {

namespace {

constexpr char kVibratorPath[] = "/sys/class/leds/vibrator/";

constexpr int32_t kMinLevel = 1;
constexpr int32_t kMaxLevel = 10;

constexpr int32_t kComposeDelayMaxMs = 1000;
constexpr int32_t kComposeSizeMax = 256;

// The framework sets the amplitude right after on(), but the driver plays a short vibration at the
// level it started with.
constexpr std::chrono::milliseconds kAmplitudeTimeout(5);

// The driver ignores a restart with the same settings while the motor is still on, so let it stop
// before the next primitive.
constexpr int32_t kStopGapMs = 5;

struct Primitive {
    int32_t durationMs;
    float startScale;
    float endScale;
};

// The driver plays anything below 70 ms as one pulse: 15 ms long below 40 ms, 25 ms long below
// 55 ms and 30 ms long above that. The intensity shortens the pulse.
const std::map<CompositePrimitive, Primitive> kPrimitives = {
        {CompositePrimitive::NOOP, {0, 0.0f, 0.0f}},
        {CompositePrimitive::CLICK, {50, 1.0f, 1.0f}},
        {CompositePrimitive::THUD, {150, 1.0f, 0.0f}},
        {CompositePrimitive::SPIN, {150, 0.5f, 1.0f}},
        {CompositePrimitive::QUICK_RISE, {150, 0.0f, 1.0f}},
        {CompositePrimitive::SLOW_RISE, {500, 0.0f, 1.0f}},
        {CompositePrimitive::QUICK_FALL, {100, 1.0f, 0.0f}},
        {CompositePrimitive::LIGHT_TICK, {35, 1.0f, 1.0f}},
        {CompositePrimitive::LOW_TICK, {35, 1.0f, 1.0f}},
};

constexpr int32_t kDoubleClickDelayMs = 100;

// The intensity alone changes a short pulse too little to feel, so the strengths also use pulses of
// different lengths.
const std::map<Effect, std::map<EffectStrength, CompositeEffect>> kEffects = {
        {Effect::CLICK,
         {{EffectStrength::LIGHT, {0, CompositePrimitive::LIGHT_TICK, 0.2f}},
          {EffectStrength::MEDIUM, {0, CompositePrimitive::LIGHT_TICK, 1.0f}},
          {EffectStrength::STRONG, {0, CompositePrimitive::CLICK, 1.0f}}}},
        {Effect::DOUBLE_CLICK,
         {{EffectStrength::LIGHT, {0, CompositePrimitive::LIGHT_TICK, 0.2f}},
          {EffectStrength::MEDIUM, {0, CompositePrimitive::LIGHT_TICK, 1.0f}},
          {EffectStrength::STRONG, {0, CompositePrimitive::CLICK, 1.0f}}}},
        {Effect::TICK,
         {{EffectStrength::LIGHT, {0, CompositePrimitive::LIGHT_TICK, 0.0f}},
          {EffectStrength::MEDIUM, {0, CompositePrimitive::LIGHT_TICK, 0.5f}},
          {EffectStrength::STRONG, {0, CompositePrimitive::LIGHT_TICK, 1.0f}}}},
        {Effect::HEAVY_CLICK,
         {{EffectStrength::LIGHT, {0, CompositePrimitive::LIGHT_TICK, 0.2f}},
          {EffectStrength::MEDIUM, {0, CompositePrimitive::LIGHT_TICK, 1.0f}},
          {EffectStrength::STRONG, {0, CompositePrimitive::CLICK, 1.0f}}}},
};

bool writeNode(const std::string& node, int32_t value) {
    if (!::android::base::WriteStringToFile(std::to_string(value), kVibratorPath + node)) {
        PLOG(ERROR) << "Failed to write " << value << " to " << node;
        return false;
    }
    return true;
}

bool setLevel(float amplitude) {
    return writeNode("intensity", kMinLevel + std::lround(amplitude * (kMaxLevel - kMinLevel)));
}

bool start(int32_t durationMs) {
    return writeNode("duration", durationMs) && writeNode("activate", 1);
}

void notifyComplete(const std::shared_ptr<IVibratorCallback>& callback) {
    if (callback && !callback->onComplete().isOk()) {
        LOG(ERROR) << "Failed to call onComplete";
    }
}

}  // namespace

uint64_t Vibrator::startSessionLocked() {
    mCondition.notify_all();
    return ++mSession;
}

// Returns false if another session started during the wait.
bool Vibrator::waitLocked(std::unique_lock<std::mutex>& lock, uint64_t session,
                          int32_t durationMs) {
    return !mCondition.wait_for(lock, std::chrono::milliseconds(durationMs),
                                [&] { return mSession != session; });
}

void Vibrator::playOn(uint64_t session, int32_t timeoutMs) {
    std::unique_lock lock(mMutex);
    mCondition.wait_for(lock, kAmplitudeTimeout,
                        [&] { return mSession != session || mAmplitudeSet; });
    if (mSession != session || !setLevel(mAmplitude) || !start(timeoutMs)) {
        return;
    }
    waitLocked(lock, session, timeoutMs);
}

void Vibrator::playComposition(uint64_t session, const std::vector<CompositeEffect>& composite) {
    std::unique_lock lock(mMutex);
    for (const auto& e : composite) {
        if (!waitLocked(lock, session, e.delayMs)) {
            return;
        }

        const Primitive& primitive = kPrimitives.at(e.primitive);
        if (primitive.durationMs == 0) {
            continue;
        }

        const int32_t steps = primitive.startScale == primitive.endScale ? 1 : kMaxLevel;
        for (int32_t i = 0; i < steps; i++) {
            const float progress = steps == 1 ? 0.0f : static_cast<float>(i) / (steps - 1);
            const float scale = std::lerp(primitive.startScale, primitive.endScale, progress);
            if (!setLevel(e.scale * scale)) {
                return;
            }
            if (i == 0 && !start(primitive.durationMs - kStopGapMs)) {
                return;
            }
            if (!waitLocked(lock, session, primitive.durationMs / steps)) {
                return;
            }
        }
    }
}

void Vibrator::startComposition(std::vector<CompositeEffect> composite,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    std::lock_guard lock(mMutex);
    const uint64_t session = startSessionLocked();
    std::thread([this, session, composite = std::move(composite), callback] {
        playComposition(session, composite);
        notifyComplete(callback);
    }).detach();
}

ndk::ScopedAStatus Vibrator::getCapabilities(int32_t* _aidl_return) {
    *_aidl_return = IVibrator::CAP_ON_CALLBACK | IVibrator::CAP_PERFORM_CALLBACK |
                    IVibrator::CAP_AMPLITUDE_CONTROL | IVibrator::CAP_COMPOSE_EFFECTS;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::off() {
    std::lock_guard lock(mMutex);
    startSessionLocked();
    if (!writeNode("activate", 0)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::on(int32_t timeoutMs,
                                const std::shared_ptr<IVibratorCallback>& callback) {
    std::lock_guard lock(mMutex);
    const uint64_t session = startSessionLocked();
    mAmplitudeSet = false;
    std::thread([this, session, timeoutMs, callback] {
        playOn(session, timeoutMs);
        notifyComplete(callback);
    }).detach();
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setAmplitude(float amplitude) {
    if (amplitude <= 0.0f || amplitude > 1.0f) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }

    std::lock_guard lock(mMutex);
    mAmplitude = amplitude;
    mAmplitudeSet = true;
    mCondition.notify_all();
    if (!setLevel(amplitude)) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_SERVICE_SPECIFIC);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedEffects(std::vector<Effect>* _aidl_return) {
    _aidl_return->clear();
    for (const auto& [effect, _] : kEffects) {
        _aidl_return->push_back(effect);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionDelayMax(int32_t* maxDelayMs) {
    *maxDelayMs = kComposeDelayMaxMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getCompositionSizeMax(int32_t* maxSize) {
    *maxSize = kComposeSizeMax;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getSupportedPrimitives(std::vector<CompositePrimitive>* supported) {
    supported->clear();
    for (const auto& [primitive, _] : kPrimitives) {
        supported->push_back(primitive);
    }
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::getPrimitiveDuration(CompositePrimitive primitive,
                                                  int32_t* durationMs) {
    const auto it = kPrimitives.find(primitive);
    if (it == kPrimitives.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    *durationMs = it->second.durationMs;
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::compose(const std::vector<CompositeEffect>& composite,
                                     const std::shared_ptr<IVibratorCallback>& callback) {
    if (composite.size() > kComposeSizeMax) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
    }
    for (const auto& e : composite) {
        if (e.delayMs < 0 || e.delayMs > kComposeDelayMaxMs || e.scale < 0.0f || e.scale > 1.0f) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (!kPrimitives.contains(e.primitive)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
        }
    }

    startComposition(composite, callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::perform(Effect effect, EffectStrength strength,
                                     const std::shared_ptr<IVibratorCallback>& callback,
                                     int32_t* _aidl_return) {
    const auto strengths = kEffects.find(effect);
    if (strengths == kEffects.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    const auto it = strengths->second.find(strength);
    if (it == strengths->second.end()) {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }

    std::vector<CompositeEffect> composite = {it->second};
    if (effect == Effect::DOUBLE_CLICK) {
        composite.push_back(it->second);
        composite.back().delayMs = kDoubleClickDelayMs;
    }

    *_aidl_return = 0;
    for (const auto& e : composite) {
        *_aidl_return += e.delayMs + kPrimitives.at(e.primitive).durationMs;
    }
    startComposition(std::move(composite), callback);
    return ndk::ScopedAStatus::ok();
}

ndk::ScopedAStatus Vibrator::setExternalControl(bool /*enabled*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedAlwaysOnEffects(std::vector<Effect>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnEnable(int32_t /*id*/, Effect /*effect*/,
                                            EffectStrength /*strength*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::alwaysOnDisable(int32_t /*id*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getResonantFrequency(float* /*resonantFreqHz*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getQFactor(float* /*qFactor*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyResolution(float* /*freqResolutionHz*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getFrequencyMinimum(float* /*freqMinimumHz*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getBandwidthAmplitudeMap(std::vector<float>* /*_aidl_return*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwlePrimitiveDurationMax(int32_t* /*durationMs*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getPwleCompositionSizeMax(int32_t* /*maxSize*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::getSupportedBraking(std::vector<Braking>* /*supported*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

ndk::ScopedAStatus Vibrator::composePwle(const std::vector<PrimitivePwle>& /*composite*/,
                                         const std::shared_ptr<IVibratorCallback>& /*callback*/) {
    return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
}

}  // namespace vibrator
}  // namespace hardware
}  // namespace android
}  // namespace aidl
