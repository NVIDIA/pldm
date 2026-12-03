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

#include "sensor_manager.hpp"

#include "common/shared_mem_manager.hpp"
#include "common/sleep.hpp"
#include "manager.hpp"
#include "terminus_manager.hpp"

#include <exec/start_detached.hpp>

#include <algorithm>
#include <array>
#include <string_view>

namespace pldm
{
namespace platform_mc
{

using namespace std::chrono;

/** @brief Name spaces of the sensors that are polled first */
static constexpr std::array<std::string_view, 3> prioritySensorNameSpaces{
    "/xyz/openbmc_project/sensors/temperature/",
    "/xyz/openbmc_project/sensors/power/",
    "/xyz/openbmc_project/sensors/energy/",
};

using SensorVariant =
    std::variant<std::shared_ptr<NumericSensor>, std::shared_ptr<StateSensor>>;

SensorPollingEnableIntf::SensorPollingEnableIntf(SensorManager& parent) :
    EnableIntf(pldm::utils::DBusHandler::getBus(), sensorPollingControlPath),
    parent(parent) {};

bool SensorPollingEnableIntf::enabled(bool value)
{
    if (value)
    {
        parent.startPolling();
    }
    else
    {
        parent.stopPolling();
    }
    // We have set the Enabled property in start/stop Polling functions
    return EnableIntf::enabled();
}

SensorManager::SensorManager(
    sdeventplus::Event& event, TerminusManager& terminusManager,
    std::map<tid_t, std::shared_ptr<Terminus>>& termini, Manager* manager,
    bool verbose) :
    event(event), terminusManager(terminusManager), termini(termini),
    pollingTime(kSensorPollingTimeMs), verbose(verbose), manager(manager)
{
    enableIntf = std::make_unique<SensorPollingEnableIntf>(*this);
}

bool SensorManager::isPriority(std::shared_ptr<NumericSensor> sensor) const
{
    return std::ranges::contains(prioritySensorNameSpaces,
                                 sensor->getSensorNameSpace());
}

void SensorManager::startPolling(tid_t tid)
{
    if (termini.find(tid) == termini.end())
    {
        return;
    }

    auto terminus = termini[tid];
    if (!terminus->doesSupport(PLDM_PLATFORM))
    {
        lg2::warning("TID: {TID} doesn't support PLDM T2. "
                     "Polling skipped for this terminus.",
                     "TID", tid);
        return;
    }
    terminus->stopPolling = false;
    doSensorPolling(tid);
}

void SensorManager::stopPolling(tid_t tid)
{
    if (termini.find(tid) == termini.end())
    {
        return;
    }

    auto terminus = termini[tid];
    terminus->stopPolling = true;
}

void SensorManager::startPolling()
{
    for (const auto& [tid, terminus] : termini)
    {
        startPolling(tid);
    }

    enableIntf->EnableIntf::enabled(true, false);
}

void SensorManager::stopPolling()
{
    for (const auto& [tid, terminus] : termini)
    {
        stopPolling(tid);
    }

    enableIntf->EnableIntf::enabled(false, false);
}

void SensorManager::doSensorPolling(tid_t tid)
{
    if (termini.find(tid) == termini.end())
    {
        return;
    }

    auto terminus = termini[tid];
    if (!terminus->sensorPollingTaskRc.has_value())
    {
        lg2::error("Sensor polling already in progress for TID {TID}.", "TID",
                   tid);
        return;
    }

    terminus->sensorPollingTaskRc.reset();
    exec::start_detached(stdexec::on(
        stdexec::inline_scheduler{},
        doSensorPollingTask(tid) | stdexec::then([terminus](int rc) {
            // Readings queued after the task's last per-cycle flush, such as
            // round-robin readings, would otherwise wait until a terminus
            // polls again.
            pldm::shmem_utils::SharedMemoryManager::
                updateAggregateTelemetryOnTAL();
            if (terminus)
            {
                lg2::info(
                    "Sensor Polling Task exited for TID {TID} with RC: {RC}",
                    "TID", terminus->getTid(), "RC", rc);
                terminus->sensorPollingTaskRc.emplace(rc);
            }
        })));
}

exec::task<int> SensorManager::doSensorPollingTask(tid_t tid)
{
    uint64_t t0 = 0;
    uint64_t t1 = 0;
    uint64_t allowedBufferInUsec = 50 * 1000;
    uint64_t pollingTimeInUsec = pollingTime * 1000;

    do
    {
        sd_event_now(event.get(), CLOCK_MONOTONIC, &t0);

        if (verbose)
        {
            lg2::info("TID:{TID} start sensor polling at {NOW}.", "TID", tid,
                      "NOW", t0);
        }

        if (termini.find(tid) == termini.end())
        {
            co_return PLDM_SUCCESS;
        }

        auto& terminus = termini[tid];

        if (terminus->stopPolling)
        {
            co_return PLDM_SUCCESS;
        }

        if (manager && !terminus->resumed)
        {
            co_await manager->resumeTerminus(tid);
            // Check if terminus still exists after co_await
            if (termini.find(tid) == termini.end())
            {
                lg2::info(
                    "Terminus {TID} removed during resumeTerminus, stopping sensor polling.",
                    "TID", tid);
                co_return PLDM_SUCCESS;
            }
        }

        if (manager && terminus->pollEvent)
        {
            co_await manager->pollForPlatformEvent(tid);
            // Check if terminus still exists after co_await
            if (termini.find(tid) == termini.end())
            {
                lg2::info(
                    "Terminus {TID} removed during pollForPlatformEvent, stopping sensor polling.",
                    "TID", tid);
                co_return PLDM_SUCCESS;
            }
        }

        // A PDR refresh can change these lists across co_await: walk by
        // index and hold a copy of the current element.
        for (std::size_t i = 0; i < terminus->numericEffecters.size(); ++i)
        {
            if (manager && terminus->pollEvent)
            {
                break;
            }

            std::shared_ptr<NumericEffecter> effecter =
                terminus->numericEffecters[i];

            // Get numeric effecter if we haven't synced.
            if (effecter->needsUpdate)
            {
                co_await effecter->getNumericEffecterValue();
                // Check if terminus still exists after co_await
                if (termini.find(tid) == termini.end())
                {
                    lg2::info(
                        "Terminus {TID} removed during getNumericEffecterValue, stopping sensor polling.",
                        "TID", tid);
                    co_return PLDM_SUCCESS;
                }
                if (terminus->stopPolling)
                {
                    co_return PLDM_ERROR;
                }
                // State-tracked effecters stay armed and are re-read every
                // round; getNumericEffecterValue clears needsUpdate for them
                // once a terminal operational state is observed.
                if (!effecter->trackOperationalState)
                {
                    effecter->needsUpdate = false;
                }
            }
        }

        // Walk by index (see numericEffecters above).
        for (std::size_t i = 0; i < terminus->stateEffecters.size(); ++i)
        {
            if (manager && terminus->pollEvent)
            {
                break;
            }

            std::shared_ptr<StateEffecter> effecter =
                terminus->stateEffecters[i];

            // Get state effecter if it hasn't been synced or it is
            // updatePending
            if (effecter->needsUpdate || effecter->isUpdatePending())
            {
                co_await effecter->getStateEffecterStates();
                // Check if terminus still exists after co_await
                if (termini.find(tid) == termini.end())
                {
                    lg2::info(
                        "Terminus {TID} removed during getStateEffecterStates, stopping sensor polling.",
                        "TID", tid);
                    co_return PLDM_SUCCESS;
                }
                if (terminus->stopPolling)
                {
                    co_return PLDM_ERROR;
                }
                effecter->needsUpdate = false;
            }
        }

        // Walk by index (see numericEffecters above).
        for (std::size_t i = 0; i < terminus->stateSensors.size(); ++i)
        {
            if (manager && terminus->pollEvent)
            {
                break;
            }

            std::shared_ptr<StateSensor> sensor = terminus->stateSensors[i];

            // Get State sensor if we haven't synced.
            if (sensor->needsInitialUpdate)
            {
                co_await getStateSensorReadings(sensor);
                // Check if terminus still exists after co_await
                if (termini.find(tid) == termini.end())
                {
                    lg2::info(
                        "Terminus {TID} removed during getStateSensorReadings, stopping sensor polling.",
                        "TID", tid);
                    co_return PLDM_SUCCESS;
                }
                if (terminus->stopPolling)
                {
                    co_return PLDM_ERROR;
                }
                sensor->needsInitialUpdate = false;
            }
        }

        if (terminus->initSensorList)
        {
            initSensorList(tid);
        }

        // poll priority Sensors
        // Walk by index (see numericEffecters above).
        for (std::size_t i = 0; i < terminus->prioritySensors.size(); ++i)
        {
            if (manager && terminus->pollEvent)
            {
                break;
            }

            std::shared_ptr<NumericSensor> sensor =
                terminus->prioritySensors[i];

            if (sensor->updateTime == std::numeric_limits<uint64_t>::max())
            {
                continue;
            }

            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
            if (sensor->needsUpdate(t1))
            {
                co_await getSensorReading(sensor);
                // Check if terminus still exists after co_await
                if (termini.find(tid) == termini.end())
                {
                    lg2::info(
                        "Terminus {TID} removed during priority getSensorReading, stopping sensor polling.",
                        "TID", tid);
                    co_return PLDM_SUCCESS;
                }
                if (terminus->stopPolling)
                {
                    co_return PLDM_ERROR;
                }
                sensor->setLastUpdatedTimeStamp(t1);
            }
        }

        // Flush all batched TAL writes from this cycle's priority-sensor pass.
        // Mirrors nsmd 3cb9d9e2: one aggregated write per cycle, immediately
        // after priority sensors. Round-robin updates queued below flush at
        // the start of the next cycle's priority-sensor flush, or when this
        // task exits (see doSensorPolling()).
        pldm::shmem_utils::SharedMemoryManager::updateAggregateTelemetryOnTAL();

        if (verbose)
        {
            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
            lg2::info(
                "TID:{TID} end prioritySensors polling at {END}. duration(us):{DELTA}",
                "TID", tid, "END", t1, "DELTA", t1 - t0);
        }

        // poll roundRobin Sensors
        sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
        auto toBeUpdated = terminus->roundRobinSensors.size();

        do
        {
            if (!toBeUpdated)
            {
                if (!terminus->ready)
                {
                    // Either we were able to successfully update all sensors in
                    // one iteration or there are no sensors in the queue. Mark
                    // ready in both cases.
                    terminus->ready = true;
                    checkAllTerminiReady();
                }
                break;
            }

            if (manager && terminus->pollEvent)
            {
                break;
            }

            // A PDR refresh can empty the queue across co_await.
            if (terminus->roundRobinSensors.empty())
            {
                break;
            }
            auto sensor = terminus->roundRobinSensors.front();
            terminus->roundRobinSensors.pop();
            terminus->roundRobinSensors.push(sensor);
            toBeUpdated--;

            // ServiceReady Logic:
            // The round-robin queue is circular hence encountering the first
            // refreshed sensor marks a "complete iteration" of the queue.
            std::visit(
                [&terminus, this](auto&& sensor) {
                    using T = std::decay_t<decltype(sensor)>;
                    if constexpr (std::is_same_v<
                                      T, std::shared_ptr<NumericSensor>> ||
                                  std::is_same_v<T,
                                                 std::shared_ptr<StateSensor>>)
                    {
                        if (!terminus->ready && sensor->isRefreshed())
                        {
                            // The terminus isn't ready but we have found our
                            // first refreshed sensor. Mark the device ready.
                            terminus->ready = true;
                            checkAllTerminiReady();
                        }
                    }
                    else
                    {
                        assert(false && "Unhandled sensor type encountered");
                    }
                },
                sensor);

            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
            if (std::holds_alternative<std::shared_ptr<NumericSensor>>(sensor))
            {
                auto numericSensor =
                    std::get<std::shared_ptr<NumericSensor>>(sensor);
                if (numericSensor->needsUpdate(t1))
                {
                    co_await getSensorReading(numericSensor);
                    // Check if terminus still exists after co_await
                    if (termini.find(tid) == termini.end())
                    {
                        lg2::info(
                            "Terminus {TID} removed during roundRobin getSensorReading, stopping sensor polling.",
                            "TID", tid);
                        co_return PLDM_SUCCESS;
                    }
                    if (terminus->stopPolling)
                    {
                        co_return PLDM_ERROR;
                    }
                    numericSensor->setLastUpdatedTimeStamp(t1);
                }
            }
            else if (std::holds_alternative<std::shared_ptr<StateSensor>>(
                         sensor))
            {
                auto stateSensor =
                    std::get<std::shared_ptr<StateSensor>>(sensor);
                if (stateSensor->needsUpdate(t1))
                {
                    co_await getStateSensorReadings(stateSensor);
                    // Check if terminus still exists after co_await
                    if (termini.find(tid) == termini.end())
                    {
                        lg2::info(
                            "Terminus {TID} removed during roundRobin getStateSensorReadings, stopping sensor polling.",
                            "TID", tid);
                        co_return PLDM_SUCCESS;
                    }
                    if (terminus->stopPolling)
                    {
                        co_return PLDM_ERROR;
                    }
                    stateSensor->setLastUpdatedTimeStamp(t1);
                }
            }

            std::visit(
                [](auto&& sensor) {
                    using T = std::decay_t<decltype(sensor)>;
                    if constexpr (std::is_same_v<
                                      T, std::shared_ptr<NumericSensor>> ||
                                  std::is_same_v<T,
                                                 std::shared_ptr<StateSensor>>)
                    {
                        sensor->setRefreshed(true);
                    }
                    else
                    {
                        assert(false && "Unhandled sensor type encountered");
                    }
                },
                sensor);

            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
        } while ((t1 - t0) < pollingTimeInUsec);

        if (verbose)
        {
            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
            lg2::info(
                "TID:{TID} end roundRobinSensors polling at {END}. duration(us):{DELTA}",
                "TID", tid, "END", t1, "DELTA", t1 - t0);
        }

        sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);

        uint64_t diff = t1 - t0;
        if (diff > pollingTimeInUsec)
        {
            // We have already crossed the polling interval. Don't sleep
            continue;
        }

        uint64_t sleepDeltaInUsec = pollingTimeInUsec - diff;
        if (sleepDeltaInUsec < allowedBufferInUsec)
        {
            // If the delta is within the allowed buffer, we can skip sleeping
            // and continue polling.
            continue;
        }

        co_await timer::Sleep(event, sleepDeltaInUsec, timer::Priority);
        // Check if terminus still exists after sleep
        if (termini.find(tid) == termini.end())
        {
            lg2::info(
                "Terminus {TID} removed during sleep, stopping sensor polling.",
                "TID", tid);
            co_return PLDM_SUCCESS;
        }

    } while (true);

    co_return PLDM_SUCCESS;
}

bool SensorManager::isPollingActive(tid_t tid) const
{
    const auto it = termini.find(tid);
    return it != termini.end() && it->second && !it->second->stopPolling &&
           !it->second->offline;
}

exec::task<int> SensorManager::getSensorReading(
    std::shared_ptr<NumericSensor> sensor)
{
    const int rc = co_await readNumericSensor(sensor);
    // Mark the sensor degraded only while its terminus is still polled. Once
    // the terminus is removed or offline, setOffline() has set the sensor
    // state, and a read that fails after that must not change it.
    if (rc != PLDM_SUCCESS && isPollingActive(sensor->tid))
    {
        sensor->handleErrGetSensorReading();
    }
    co_return rc;
}

exec::task<int> SensorManager::readNumericSensor(
    std::shared_ptr<NumericSensor> sensor)
{
    auto tid = sensor->tid;
    auto sensorId = sensor->sensorId;
    uint64_t sensorKey = (static_cast<uint64_t>(tid) << 16) |
                         static_cast<uint32_t>(sensorId);
    auto pollingIndicator = sensor->getPollingIndicator();
    const pldm_msg* responseMsg = NULL;
    size_t responseLen = 0;
    int rc;

    if (pollingIndicator == POLLING_METHOD_INDICATOR_PLDM_TYPE_TWO)
    {
        Request request(
            sizeof(pldm_msg_hdr) + PLDM_GET_SENSOR_READING_REQ_BYTES);
        auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());

        rc = encode_get_sensor_reading_req(0, sensorId, false, requestMsg);
        if (rc)
        {
            lg2::error(
                "encode_get_sensor_reading_req failed, tid={TID}, rc={RC}.",
                "TID", tid, "RC", rc);
            co_return rc;
        }
        rc = co_await terminusManager.SendRecvPldmMsg(
            tid, request, &responseMsg, &responseLen);
    }
#ifdef OEM_NVIDIA
    else if (pollingIndicator == POLLING_METHOD_INDICATOR_PLDM_TYPE_OEM)
    {
        Request request(sizeof(pldm_msg_hdr) +
                        PLDM_GET_OEM_ENERGYCOUNT_SENSOR_READING_REQ_BYTES);
        auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());

        rc = encode_get_oem_energy_count_sensor_reading_req(0, sensorId,
                                                            requestMsg);
        if (rc)
        {
            lg2::error(
                "encode_get_oem_energy_count_sensor_reading_req failed, tid={TID}, rc={RC}.",
                "TID", tid, "RC", rc);
            co_return rc;
        }
        rc = co_await terminusManager.SendRecvPldmMsg(
            tid, request, &responseMsg, &responseLen);
    }
#endif
    else
    {
        lg2::error(
            "Incorrect PLDM polling type [Type2 or OEM type are valid], PldmType={INDICATOR}.",
            "INDICATOR", pollingIndicator);
        co_return PLDM_ERROR;
    }

    if (rc)
    {
        if (sensorErrorLogLimiter.shouldLog(sensorKey))
        {
            sensorErrorLogLimiter.recordLog(sensorKey);
            lg2::error(
                "getSensorReading failed, tid={TID}, sensorId={SID}, rc={RC} (further failures for this sensor suppressed for 2 min).",
                "TID", tid, "SID", sensorId, "RC", rc);
        }
        co_return rc;
    }

    // The terminus may have been removed or taken offline while the request
    // was in flight
    if (!isPollingActive(tid))
    {
        co_return PLDM_ERROR;
    }

    uint8_t completionCode = PLDM_SUCCESS;
    uint8_t sensorDataSize = PLDM_SENSOR_DATA_SIZE_SINT32;
    uint8_t sensorOperationalState = 0;
    uint8_t sensorEventMessageEnable = 0;
    uint8_t presentState = 0;
    uint8_t previousState = 0;
    uint8_t eventState = 0;
    union_sensor_data_size presentReading;

    if (pollingIndicator == POLLING_METHOD_INDICATOR_PLDM_TYPE_TWO)
    {
        rc = decode_get_sensor_reading_resp(
            responseMsg, responseLen, &completionCode, &sensorDataSize,
            &sensorOperationalState, &sensorEventMessageEnable, &presentState,
            &previousState, &eventState,
            reinterpret_cast<uint8_t*>(&presentReading));

        if (rc)
        {
            if (sensorErrorLogLimiter.shouldLog(sensorKey))
            {
                sensorErrorLogLimiter.recordLog(sensorKey);
                lg2::error(
                    "Failed to decode response of GetSensorReading, tid={TID}, sensorId={SID}, rc={RC}.",
                    "TID", tid, "SID", sensorId, "RC", rc);
            }
            co_return rc;
        }
    }
#ifdef OEM_NVIDIA
    else if (pollingIndicator == POLLING_METHOD_INDICATOR_PLDM_TYPE_OEM)
    {
        sensorDataSize = PLDM_SENSOR_DATA_SIZE_SINT64;
        rc = decode_get_oem_energy_count_sensor_reading_resp(
            responseMsg, responseLen, &completionCode, &sensorDataSize,
            &sensorOperationalState,
            reinterpret_cast<uint8_t*>(&presentReading));

        if (rc)
        {
            if (sensorErrorLogLimiter.shouldLog(sensorKey))
            {
                sensorErrorLogLimiter.recordLog(sensorKey);
                lg2::error(
                    "Failed to decode response of GetOemEnergyCountSensorReading, tid={TID}, sensorId={SID}, rc={RC}.",
                    "TID", tid, "SID", sensorId, "RC", rc);
            }
            co_return rc;
        }
    }
#endif
    else
    {
        lg2::error(
            "Incorrect PLDM polling type [Type2 or OEM type are valid], PldmType={INDICATOR}.",
            "INDICATOR", pollingIndicator);
        co_return PLDM_ERROR;
    }

    if (completionCode != PLDM_SUCCESS)
    {
        if (sensorErrorLogLimiter.shouldLog(sensorKey))
        {
            sensorErrorLogLimiter.recordLog(sensorKey);
            lg2::error(
                "Failed to decode response of GetSensorReading, tid={TID}, sensorId={SID}, rc={RC}, cc={CC}.",
                "TID", tid, "SID", sensorId, "RC", rc, "CC", completionCode);
        }
        co_return completionCode;
    }

    switch (sensorOperationalState)
    {
        case PLDM_SENSOR_ENABLED:
            break;
        case PLDM_SENSOR_DISABLED:
            sensor->updateReading(true, false, 0);
            co_return completionCode;
        case PLDM_SENSOR_UNAVAILABLE:
        default:
            sensor->updateReading(false, false, 0);
            co_return completionCode;
    }

    double value;
    switch (sensorDataSize)
    {
        case PLDM_SENSOR_DATA_SIZE_UINT8:
            value = static_cast<double>(presentReading.value_u8);
            break;
        case PLDM_SENSOR_DATA_SIZE_SINT8:
            value = static_cast<double>(presentReading.value_s8);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT16:
            value = static_cast<double>(presentReading.value_u16);
            break;
        case PLDM_SENSOR_DATA_SIZE_SINT16:
            value = static_cast<double>(presentReading.value_s16);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT32:
            value = static_cast<double>(presentReading.value_u32);
            break;
        case PLDM_SENSOR_DATA_SIZE_SINT32:
            value = static_cast<double>(presentReading.value_s32);
            break;
        case PLDM_SENSOR_DATA_SIZE_UINT64:
            value = static_cast<double>(presentReading.value_u64);
            break;
        case PLDM_SENSOR_DATA_SIZE_SINT64:
            value = static_cast<double>(presentReading.value_s64);
            break;
        default:
            value = std::numeric_limits<double>::quiet_NaN();
            break;
    }

    sensor->updateReading(true, true, value);
    sensorErrorLogLimiter.clear(sensorKey);
    co_return completionCode;
}

exec::task<int> SensorManager::getStateSensorReadings(
    std::shared_ptr<StateSensor> sensor)
{
    const int rc = co_await readStateSensor(sensor);
    // See getSensorReading()
    if (rc != PLDM_SUCCESS && isPollingActive(sensor->tid))
    {
        sensor->handleErrGetSensorReading();
    }
    co_return rc;
}

exec::task<int> SensorManager::readStateSensor(
    std::shared_ptr<StateSensor> sensor)
{
    auto tid = sensor->tid;
    auto sensorId = sensor->sensorId;

    Request request(
        sizeof(pldm_msg_hdr) + PLDM_GET_STATE_SENSOR_READINGS_REQ_BYTES);
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());

    auto rc = encode_get_state_sensor_readings_req(0, sensorId, (bitfield8_t)0,
                                                   0x0, requestMsg);
    if (rc)
    {
        lg2::error(
            "encode_get_state_sensor_readings_req failed, sid={SID}, tid={TID}, rc={RC}.",
            "SID", sensorId, "TID", tid, "RC", rc);
        co_return rc;
    }

    const pldm_msg* responseMsg = NULL;
    size_t responseLen = 0;
    rc = co_await terminusManager.SendRecvPldmMsg(tid, request, &responseMsg,
                                                  &responseLen);

    if (rc)
    {
        lg2::error(
            "getStateSensorReadings failed, tid={TID}, sensorId={SID}, rc={RC}.",
            "TID", tid, "SID", sensorId, "RC", rc);
        co_return rc;
    }

    // The terminus may have been removed or taken offline while the request
    // was in flight
    if (!isPollingActive(tid))
    {
        co_return PLDM_ERROR;
    }

    uint8_t completionCode = PLDM_SUCCESS;
    uint8_t comp_sensor_count = 0;
    std::array<get_sensor_state_field, 8> stateField{};
    rc = decode_get_state_sensor_readings_resp(
        responseMsg, responseLen, &completionCode, &comp_sensor_count,
        stateField.data());
    if (rc)
    {
        lg2::error(
            "Failed to decode response of GetStateSensorReadings, sid={SID}, tid={TID}, rc={RC}.",
            "SID", sensorId, "TID", tid, "RC", rc);
        co_return rc;
    }
    if (completionCode != PLDM_SUCCESS)
    {
        lg2::error(
            "Failed to decode response of GetStateSensorReadings, sid={SID}, tid={TID}, cc={CC}.",
            "SID", sensorId, "TID", tid, "CC", completionCode);
        co_return completionCode;
    }

    for (size_t i = 0; i < comp_sensor_count; i++)
    {
        // The operational state first: a state set can then ignore the
        // present state of a member that is not enabled.
        if (i < sensor->stateSets.size() && sensor->stateSets[i])
        {
            sensor->stateSets[i]->setOpState(stateField[i].sensor_op_state);
        }
        sensor->updateReading(true, true, i, stateField[i].present_state);
    }

    co_return completionCode;
}

void SensorManager::initSensorList(tid_t tid)
{
    if (termini.find(tid) == termini.end())
    {
        return;
    }

    auto terminus = termini[tid];
    // Initialize the sensors only after the terminus is set to initialized.
    if (!terminus->initialized)
    {
        return;
    }
    // clear and initialize prioritySensors and roundRobinSensors list
    terminus->prioritySensors.clear();
    std::queue<std::variant<std::shared_ptr<NumericSensor>,
                            std::shared_ptr<StateSensor>>>
        empty;
    std::swap(terminus->roundRobinSensors, empty);

    // numeric sensor
    for (auto& sensor : terminus->numericSensors)
    {
        if (isPriority(sensor))
        {
            sensor->isPriority = true;
            terminus->prioritySensors.emplace_back(sensor);
        }
        else
        {
            sensor->isPriority = false;
            terminus->roundRobinSensors.push(sensor);
        }
    }

    // state sensor
    for (auto& sensor : terminus->stateSensors)
    {
        if (!sensor->async)
        {
            terminus->roundRobinSensors.push(sensor);
        }
    }
    terminus->initSensorList = false;
}

} // namespace platform_mc
} // namespace pldm
