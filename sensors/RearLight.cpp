/*
 * Copyright (C) 2026 PixelOS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "RearLight.h"

#include <android-base/file.h>
#include <android-base/strings.h>
#include <log/log.h>

#include <string>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace implementation {

using ::android::hardware::sensors::V1_0::SensorFlagBits;

// xiaomi.sensor.back_lux
static constexpr int32_t kRearLightType = 33171055;

// The rear sensor sees the torch. MIUI also ignores it for this long after the torch turns off.
static constexpr std::chrono::milliseconds kTorchOffDelay(1800);

static const std::string kTorchSwitches[] = {
        "/sys/devices/platform/soc/c440000.qcom,spmi/spmi-0/spmi0-05/c440000.qcom,spmi:qcom,pm6150l@5:qcom,leds@d300/leds/led:switch_0/brightness",
        "/sys/devices/platform/soc/c440000.qcom,spmi/spmi-0/spmi0-05/c440000.qcom,spmi:qcom,pm6150l@5:qcom,leds@d300/leds/led:switch_1/brightness",
        "/sys/devices/platform/soc/c440000.qcom,spmi/spmi-0/spmi0-05/c440000.qcom,spmi:qcom,pm6150l@5:qcom,leds@d300/leds/led:switch_2/brightness",
};

static bool isTorchOn() {
    for (const std::string& path : kTorchSwitches) {
        std::string brightness;
        if (!base::ReadFileToString(path, &brightness)) {
            ALOGE("Failed to read %s, ignoring the rear light sensor", path.c_str());
            return true;
        }
        if (base::Trim(brightness) != "0") {
            return true;
        }
    }
    return false;
}

void RearLight::addSensor(const SensorInfo& sensor) {
    if (sensor.flags & SensorFlagBits::WAKE_UP) {
        return;
    }
    if (sensor.type == SensorType::LIGHT) {
        mFrontHandle = sensor.sensorHandle;
    } else if (static_cast<int32_t>(sensor.type) == kRearLightType) {
        mRearHandle = sensor.sensorHandle;
        mRearType = sensor.type;
    }
}

bool RearLight::isFront(int32_t sensorHandle) const {
    return mRearHandle != -1 && sensorHandle == mFrontHandle;
}

bool RearLight::isRear(int32_t sensorHandle) const {
    return mRearHandle != -1 && sensorHandle == mRearHandle;
}

bool RearLight::setEnabled(int32_t sensorHandle, bool enabled) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (isRear(sensorHandle)) {
        mRearRequested = enabled;
    } else {
        mFrontEnabled = enabled;
        mHasFrontEvent = false;
    }

    const bool rearEnabled = mFrontEnabled || mRearRequested;
    if (!rearEnabled) {
        mRearLux = 0;
    }
    return rearEnabled;
}

bool RearLight::isRearRequested() {
    std::lock_guard<std::mutex> lock(mMutex);
    return mRearRequested;
}

float RearLight::getLuxLocked() {
    const float frontLux = mFrontEvent.u.scalar;
    if (mRearLux <= frontLux) {
        return frontLux;
    }

    const auto now = std::chrono::steady_clock::now();
    if (isTorchOn()) {
        mTorchTime = now;
        return frontLux;
    }
    return now - mTorchTime < kTorchOffDelay ? frontLux : mRearLux;
}

std::vector<Event> RearLight::processEvents(const std::vector<Event>& events) {
    std::lock_guard<std::mutex> lock(mMutex);
    std::vector<Event> eventsOut;
    for (const Event& event : events) {
        if (isFront(event.sensorHandle) && event.sensorType == SensorType::LIGHT) {
            mFrontEvent = event;
            mHasFrontEvent = true;
            mReportedLux = getLuxLocked();
            eventsOut.push_back(event);
            eventsOut.back().u.scalar = mReportedLux;
        } else if (isRear(event.sensorHandle) && event.sensorType == mRearType) {
            mRearLux = event.u.scalar;
            if (mRearRequested) {
                eventsOut.push_back(event);
            }
            if (!mFrontEnabled || !mHasFrontEvent) {
                continue;
            }
            const float lux = getLuxLocked();
            if (lux != mReportedLux) {
                mReportedLux = lux;
                eventsOut.push_back(mFrontEvent);
                eventsOut.back().timestamp = event.timestamp;
                eventsOut.back().u.scalar = lux;
            }
        } else {
            eventsOut.push_back(event);
        }
    }
    return eventsOut;
}

}  // namespace implementation
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
