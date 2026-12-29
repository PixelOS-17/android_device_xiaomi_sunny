/*
 * Copyright (C) 2026 PixelOS
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <android/hardware/sensors/2.1/types.h>

#include <chrono>
#include <cstdint>
#include <mutex>
#include <vector>

namespace android {
namespace hardware {
namespace sensors {
namespace V2_1 {
namespace implementation {

/**
 * Makes the front light sensor report the brighter of the front and rear readings, since auto
 * brightness only takes one light sensor.
 */
class RearLight {
  public:
    void addSensor(const SensorInfo& sensor);

    bool isFront(int32_t sensorHandle) const;
    bool isRear(int32_t sensorHandle) const;
    int32_t getRearHandle() const { return mRearHandle; }

    /**
     * Record that the framework turned the front or rear sensor on or off.
     *
     * @return Whether the rear sensor has to be on.
     */
    bool setEnabled(int32_t sensorHandle, bool enabled);

    bool isRearRequested();

    std::vector<Event> processEvents(const std::vector<Event>& events);

  private:
    float getLuxLocked();

    int32_t mFrontHandle = -1;
    int32_t mRearHandle = -1;
    SensorType mRearType{};

    std::mutex mMutex;
    bool mFrontEnabled = false;
    bool mRearRequested = false;
    bool mHasFrontEvent = false;
    Event mFrontEvent;
    float mRearLux = 0;
    float mReportedLux = 0;
    std::chrono::steady_clock::time_point mTorchTime;
};

}  // namespace implementation
}  // namespace V2_1
}  // namespace sensors
}  // namespace hardware
}  // namespace android
