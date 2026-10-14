/*
 * SPDX-FileCopyrightText: Copyright (c) 2021-2024 NVIDIA CORPORATION &
 * AFFILIATES. All rights reserved. SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include "libpldm/platform.h"
#include "libpldm/pldm.h"

#ifdef OEM_NVIDIA
#include "libpldm/oem/nvidia/energy_count_numeric_sensor_oem.h"
#endif

#include "common/instance_id.hpp"
#include "common/log_rate_limit.hpp"
#include "common/types.hpp"
#include "pldmServiceReadyInterface.hpp"
#include "terminus_manager.hpp"

#include <xyz/openbmc_project/Object/Enable/server.hpp>

#include <map>
#include <memory>
#include <optional>
#include <utility>

namespace pldm
{
namespace platform_mc
{

using EnableIntf = sdbusplus::xyz::openbmc_project::Object::server::Enable;

constexpr auto sensorPollingControlPath =
    "/xyz/openbmc_project/pldm/sensor_polling";

class SensorManager;
class SensorPollingEnableIntf : public EnableIntf
{
  public:
    SensorPollingEnableIntf(SensorManager& parent);
    bool enabled(bool value) override;

  private:
    SensorManager& parent;
};

inline constexpr uint64_t kSensorPollingTimeMs = SENSOR_POLLING_TIME;

/**
 * @brief SensorManager
 *
 * This class manages the sensors found in terminus and provides
 * function calls for other classes to start/stop sensor monitoring.
 *
 */
class SensorManager
{
  public:
    SensorManager() = delete;
    SensorManager(const SensorManager&) = delete;
    SensorManager(SensorManager&&) = delete;
    SensorManager& operator=(const SensorManager&) = delete;
    SensorManager& operator=(SensorManager&&) = delete;
    virtual ~SensorManager() = default;

    explicit SensorManager(sdeventplus::Event& event,
                           TerminusManager& terminusManager,
                           std::map<tid_t, std::shared_ptr<Terminus>>& termini,
                           Manager* manager, bool verbose = false);

    /** @brief starting all termini sensor polling task
     */
    void startPolling();

    /** @brief stopping all termini sensor polling task
     */
    void stopPolling();

    /** @brief starting terminus sensor polling task
     */
    void startPolling(tid_t tid);

    /** @brief stopping terminus sensor polling task
     */
    void stopPolling(tid_t tid);

    /** @brief set terminus sensor online and resume polling timer
     */
    void setOnline(tid_t tid)
    {
        if (termini.find(tid) != termini.end())
        {
            termini[tid]->setOnline();
            startPolling(tid);
        }
    }

    /** @brief set terminus sensor offline and stop polling timer
     */
    void setOffline(tid_t tid)
    {
        if (termini.find(tid) != termini.end())
        {
            termini[tid]->setOffline();
            stopPolling(tid);
        }
    }

    void checkAllTerminiReady()
    {
        for (auto entry : termini)
        {
            auto terminus = entry.second;
            if (terminus->initialized && !terminus->ready)
            {
                return;
            }
        }
        lg2::info(
            "Every Terminus Checked and Ready. Setting ServiceReady.State to enabled.");
        PldmServiceReadyIntf::getInstance().setStateEnabled();
    }

    // protected:
    /** @brief start a coroutine for polling all sensors.
     */
    virtual void doSensorPolling(tid_t tid);

    /** @brief polling all sensors in each terminus
     */
    exec::task<int> doSensorPollingTask(tid_t tid);

    /** @brief Sending getSensorReading command for the sensor
     *
     *  @param[in] sensor - the sensor to be updated
     */
    exec::task<int> getSensorReading(std::shared_ptr<NumericSensor> sensor);

    /** @brief Sending getStateSensorReadings command for the sensor
     *
     *  @param[in] sensor - the sensor to be updated
     */
    exec::task<int> getStateSensorReadings(std::shared_ptr<StateSensor> sensor);

    /** @brief Send getSensorReading for the sensor and update it on success
     *
     *  @param[in] sensor - the sensor to be updated
     *
     *  @return PLDM_SUCCESS, or the error; the sensor is left as it was
     */
    exec::task<int> readNumericSensor(std::shared_ptr<NumericSensor> sensor);

    /** @brief Send getStateSensorReadings for the sensor and update it on
     *  success
     *
     *  @param[in] sensor - the sensor to be updated
     *
     *  @return PLDM_SUCCESS, or the error; the sensor is left as it was
     */
    exec::task<int> readStateSensor(std::shared_ptr<StateSensor> sensor);

    /** @brief Whether the terminus is still known and polled
     *
     *  @param[in] tid - terminus ID
     *
     *  @return false after the terminus is removed, goes offline, or
     *          polling of it stops
     */
    bool isPollingActive(tid_t tid) const;

    /** @brief check if numeric sensor is in priority name spaces
     *
     *  @param[in] sensor - the sensor to be checked
     *
     *  @return bool - true:is in priority
     */
    bool isPriority(std::shared_ptr<NumericSensor> sensor) const;

    /** @brief initialize priority and round robin sensor list
     *
     *  @param[in] tid - terminus ID needs to initialize the list
     */
    void initSensorList(tid_t tid);

    sdeventplus::Event& event;

    /** @brief reference of terminusManager */
    TerminusManager& terminusManager;

    /** @brief List of discovered termini */
    std::map<tid_t, std::shared_ptr<Terminus>>& termini;

    /** @brief sensor polling interval in ms. */
    uint32_t pollingTime;

    std::unique_ptr<SensorPollingEnableIntf> enableIntf = nullptr;

    /** @brief verbose tracing flag */
    bool verbose;

    /** @brief pointer to Manager */
    Manager* manager;

    /** @brief Rate-limit getSensorReading error logs per (tid, sensorId) to
     *  avoid flooding when a terminus repeatedly fails. Key:
     *  (tid<<16)|sensorId. Cleared on successful read for that sensor.
     */
    pldm::utils::LogRateLimiter<uint64_t> sensorErrorLogLimiter;
};
} // namespace platform_mc
} // namespace pldm
