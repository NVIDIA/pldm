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

#include "common/types.hpp"
#include "common/utils.hpp"
#include "platform-mc/oem_base.hpp"

#include <sdbusplus/server/object.hpp>
#include <xyz/openbmc_project/Association/Definitions/server.hpp>
#include <xyz/openbmc_project/Inventory/Decorator/Area/server.hpp>
#include <xyz/openbmc_project/Metric/Value/server.hpp>
#include <xyz/openbmc_project/Sensor/Threshold/Critical/server.hpp>
#include <xyz/openbmc_project/Sensor/Threshold/HardShutdown/server.hpp>
#include <xyz/openbmc_project/Sensor/Threshold/Warning/server.hpp>
#include <xyz/openbmc_project/Sensor/Value/server.hpp>
#include <xyz/openbmc_project/State/Decorator/Availability/server.hpp>
#include <xyz/openbmc_project/State/Decorator/OperationalStatus/server.hpp>

#ifdef ENABLE_NST
namespace tal::nst
{
struct Definition; // nvidia-tal nst/types.hpp: a generated constant
} // namespace tal::nst
#endif

namespace pldm
{
namespace platform_mc
{

using namespace std::chrono;
using namespace pldm::pdr;
using SensorUnit = sdbusplus::xyz::openbmc_project::Sensor::server::Value::Unit;
using Associations =
    std::vector<std::tuple<std::string, std::string, std::string>>;
using ValueIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Sensor::server::Value>;
using MetricUnit = sdbusplus::xyz::openbmc_project::Metric::server::Value::Unit;
using MetricIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Metric::server::Value>;
using ThresholdWarningIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Sensor::Threshold::server::Warning>;
using ThresholdCriticalIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Sensor::Threshold::server::Critical>;
using ThresholdFatalIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Sensor::Threshold::server::HardShutdown>;
using OperationalStatusIntf =
    sdbusplus::server::object_t<sdbusplus::xyz::openbmc_project::State::
                                    Decorator::server::OperationalStatus>;
using AvailabilityIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::State::Decorator::server::Availability>;
using AssociationDefinitionsInft = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Association::server::Definitions>;
using PhysicalContextType = sdbusplus::xyz::openbmc_project::Inventory::
    Decorator::server::Area::PhysicalContextType;
using InventoryDecoratorAreaIntf = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Inventory::Decorator::server::Area>;
using sensorMap = std::map<
    std::string,
    std::tuple<std::variant<std::string, int, int16_t, int64_t, uint16_t,
                            uint32_t, uint64_t, double, bool>,
               uint64_t, sdbusplus::object_path>>;

enum polling_method_indicator
{
    POLLING_METHOD_INDICATOR_PLDM_TYPE_TWO,
    POLLING_METHOD_INDICATOR_PLDM_TYPE_OEM
};

/**
 * @brief NumericSensor
 *
 * This class handles sensor reading updated by sensor manager and export
 * status to D-Bus interface.
 */
// NOLINTBEGIN(clang-analyzer-optin.performance.Padding)
class NumericSensor
{
  public:
    NumericSensor(const tid_t tid, const bool sensorDisabled,
                  std::shared_ptr<pldm_numeric_sensor_value_pdr> pdr,
                  std::string& sensorName, std::string& associationPath,
                  std::shared_ptr<utils::SensorEventInfo> sensorEventInfo);
#ifdef OEM_NVIDIA
    NumericSensor(
        const tid_t tid, const bool sensorDisabled,
        std::shared_ptr<pldm_oem_energycount_numeric_sensor_value_pdr> pdr,
        std::string& sensorName, std::string& associationPath,
        uint8_t oemIndicator);
#endif
    ~NumericSensor();

    /** @brief The function called by Sensor Manager to set sensor to
     * error status.
     */
    void handleErrGetSensorReading();

    /** @brief Set the availability state of the sensor
     *  @param[in] available - the availability state to set
     */
    void setAvailable(bool available)
    {
        if (availabilityIntf)
        {
            availabilityIntf->available(available);
        }
    }

    /** @brief Getting the sensor availability
     */
    bool isAvailable() const
    {
        return availabilityIntf && availabilityIntf->available();
    }

    /** @brief Getting the sensor operational status
     */
    bool isFunctional() const
    {
        return operationalStatusIntf && operationalStatusIntf->functional();
    }

    /** @brief Deassert all threshold alarms. Called when the terminus goes
     * offline (e.g. its run power is off), so a stale alarm cannot hold the
     * system off. Read errors while the terminus is online keep the alarms.
     * The next valid reading re-evaluates the thresholds. The sensor reading
     * is not changed; the Deasserted signals carry the current reading.
     *
     * @return true if at least one alarm was asserted and is now cleared
     */
    bool clearThresholdAlarms();

    /** @brief Updating the sensor status to D-Bus interface
     */
    void updateReading(bool available, bool functional, double value = 0);

    /** @brief ConversionFormula is used to convert raw value to the unit
     * specified in PDR
     *
     *  @param[in] value - raw value
     *  @return double - converted value
     */
    double conversionFormula(double value);

    /** @brief UnitModifier is used to apply the unit modifier specified in PDR
     *
     *  @param[in] value - raw value
     *  @return double - converted value
     */
    double unitModifier(double value);

    /** @brief Check if value is over threshold.
     *
     *  @param[in] alarm - previous alarm state
     *  @param[in] direction - upper or lower threshold checking
     *  @param[in] value - raw value
     *  @param[in] threshold - threshold value
     *  @param[in] hyst - hysteresis value
     *  @return bool - new alarm state
     */
    bool checkThreshold(bool alarm, bool direction, double value,
                        double threshold, double hyst);

    /** @brief Get the ContainerID, EntityType, EntityInstance of the PLDM
     * Entity which the sensor belongs to
     *  @return EntityInfo - Entity ID
     */
    inline auto getEntityInfo()
    {
        return entityInfo;
    }

    /** @brief Updating the association to D-Bus interface
     *  @param[in] inventoryPath - inventory path of the entity
     */
    inline void setInventoryPaths(const std::vector<std::string>& inventoryPath,
                                  const bool flag)
    {
        if (associationDefinitionsIntf)
        {
            Associations assocs{};
            std::string forward = useMetricInterface ? "measuring" : "chassis";
            std::string reverse =
                useMetricInterface ? "measured_by" : "all_sensors";

            for (const std::string& path : inventoryPath)
            {
                assocs.emplace_back(
                    std::make_tuple(forward, reverse, path.c_str()));
            }
            // Only after an inventory parent: updateReading() takes the
            // first association as the parent of the sensor.
            if (!assocs.empty())
            {
                assocs.insert(assocs.end(), extraAssociations.begin(),
                              extraAssociations.end());
            }
            associationDefinitionsIntf->associations(assocs);
            defaultInventoryAssociated = flag;
        }
    }

    /** @brief Set the associations that setInventoryPaths() adds after
     *         the inventory ones; they take effect on its next call.
     *  @param[in] assocs - forward, reverse, endpoint tuples
     */
    inline void setExtraAssociations(Associations assocs)
    {
        extraAssociations = std::move(assocs);
    }

    /** @brief Updating the physicalContext to D-Bus interface
     *  @param[in] type - physical context type
     */
    inline void setPhysicalContext(PhysicalContextType type)
    {
        if (inventoryDecoratorAreaIntf)
        {
            inventoryDecoratorAreaIntf->physicalContext(type);
        }
    }

    /** @brief Get Upper Critical threshold
     *
     *  @return double - Upper Critical threshold
     */
    double getThresholdUpperCritical()
    {
        if (thresholdCriticalIntf)
        {
            return thresholdCriticalIntf->criticalHigh();
        }
        else
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
    };

    /** @brief Get Lower Critical threshold
     *
     *  @return double - Lower Critical threshold
     */
    double getThresholdLowerCritical()
    {
        if (thresholdCriticalIntf)
        {
            return thresholdCriticalIntf->criticalLow();
        }
        else
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
    };

    /** @brief Get Upper Warning threshold
     *
     *  @return double - Upper Warning threshold
     */
    double getThresholdUpperWarning()
    {
        if (thresholdWarningIntf)
        {
            return thresholdWarningIntf->warningHigh();
        }
        else
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
    };

    /** @brief Get Lower Warning threshold
     *
     *  @return double - Lower Warning threshold
     */
    double getThresholdLowerWarning()
    {
        if (thresholdWarningIntf)
        {
            return thresholdWarningIntf->warningLow();
        }
        else
        {
            return std::numeric_limits<double>::quiet_NaN();
        }
    };

    /** @brief Get base unit defined in table74 of DSP0248 v1.2.1
     *
     *  @return uint8_t - base unit
     */
    uint8_t getBaseUnit()
    {
        return baseUnit;
    };

    /** @brief Get Sensor Reading
     *
     *  @return double
     */
    double getReading()
    {
        if (valueIntf)
        {
            return valueIntf->value();
        }
        if (metricIntf)
        {
            return metricIntf->value();
        }
        return unitModifier(conversionFormula(rawValue));
    };

    /** @brief Get polling method indicator
     *
     *  @return uint8_t - polling indicator
     */
    uint8_t getPollingIndicator()
    {
        return pollingIndicator;
    };

    /** @brief Terminus ID which the sensor belongs to */
    tid_t tid;

    /** @brief Sensor ID */
    uint16_t sensorId;

    /** @brief ContainerID, EntityType, EntityInstance of the PLDM Entity which
     * the sensor belongs to */
    EntityInfo entityInfo;

    /** @brief  The DBus path of sensor */
    std::string path;

    /** @brief  The time of sensor update interval in usec */
    uint64_t updateTime;

#ifdef ENABLE_NST
    /** @brief The two static NST facts of this sensor's value (nvidia-tal
     *         producer contract v3, lib/nst/README.md): the generated
     *         catalog constant it is (null: not streamed) and the identity
     *         of the device it belongs to (the terminus position text,
     *         Terminus::nstIdentity(), "CPU_<n>").
     *         Both ride on every record updateReading() hands to nvidia-tal;
     *         the module registers the value at its first sight and owns
     *         the lifecycle. The identity is COPIED here once: termini[tid]
     *         is replaced on a re-add and a polling coroutine may hold this
     *         sensor past its Terminus, so a view into the Terminus could
     *         dangle; the destructor flushes the batch before this buffer
     *         goes. */
    const tal::nst::Definition* nstDefinition = nullptr;
    std::string nstIdentity;

    /** @brief Set once at creation by the Terminus. */
    void setNstFacts(const tal::nst::Definition* definition,
                     std::string_view identity)
    {
        nstDefinition = definition;
        // No row, no NST value: carry no identity either (the module takes
        // its legacy path on a null definition), and skip the copy for the
        // many sensors that are not streamed.
        nstIdentity =
            definition != nullptr ? std::string(identity) : std::string{};
    }
#endif

    /** @brief  getter of sensorName */
    std::string getSensorName()
    {
        return sensorName;
    }

    /** @brief  the D-Bus interface this sensor hands its reading to
     *          nvidia-tal under (Sensor.Value, or the metric interface) */
    std::string telemetryInterface() const
    {
        return useMetricInterface ? metricIntf->interface : valueIntf->interface;
    }

    /** @brief whether the sensor is still associated with the default
     *         (system-chassis fallback) inventory; metric-report (shmem)
     *         pushes stay gated while this is true — the sensor itself
     *         remains visible under the fallback parent */
    bool isDefaultInventoryAssociated() const
    {
        return defaultInventoryAssociated;
    }

    /** @brief  update sensorName to sensor PDIs*/
    void updateSensorName(std::string name);

    /** @brief  getter of sensorNameSpace */
    std::string getSensorNameSpace()
    {
        return sensorNameSpace;
    }

    /** @brief  getter of sensorEventInfo */
    std::shared_ptr<utils::SensorEventInfo> getSensorEventInfo()
    {
        return sensorEventInfo;
    }

    /** @brief  update sensorEventInfo */
    void updateSensorEventInfo(
        std::shared_ptr<utils::SensorEventInfo> sensorEventInfo)
    {
        this->sensorEventInfo = sensorEventInfo;
    }

    /** @brief indicate that the sensor should be included in sensorMetrics */
    bool inSensorMetrics;

    /** @brief indicate if sensor is polled in priority */
    bool isPriority;

    void removeValueIntf();

#ifdef ENABLE_NST
    /** @brief Flush the queued batch and withdraw this sensor's NST
     *         registration from nvidia-tal; no-op for a sensor that is not
     *         streamed or whose value interface is already gone. */
    void withdrawNst();
#endif

    void setRefreshed(bool r)
    {
        refreshed = r;
    }

    inline bool isRefreshed()
    {
        return refreshed;
    }

    /** @brief  The time since last getSensorReading command in usec */
    uint64_t lastUpdatedTimeStampInUsec = 0;

    /** @brief  The refresh limit in usec */
    uint64_t refreshLimitInUsec = DEFAULT_RR_REFRESH_LIMIT_IN_MS * 1000;

    inline void setLastUpdatedTimeStamp(const uint64_t currentTimestampInUsec)
    {
        lastUpdatedTimeStampInUsec = currentTimestampInUsec;
    }

    inline bool needsUpdate(const uint64_t currentTimestampInUsec)
    {
        if (skipPolling)
        {
            return false;
        }
        const uint64_t deltaInUsec =
            currentTimestampInUsec - lastUpdatedTimeStampInUsec;
        if (updateTime > deltaInUsec)
        {
            return false;
        }

        return (
            isPriority // We don't want to throttle if it's a priority sensor
            || (deltaInUsec > refreshLimitInUsec));
    }

    /** @brief  A container to store OemIntf, it allows us to add additional OEM
     * sdbusplus object as extra attribute */
    std::vector<std::shared_ptr<platform_mc::OemIntf>> oemIntfs;

    std::unique_ptr<ValueIntf> valueIntf = nullptr;
    std::unique_ptr<MetricIntf> metricIntf = nullptr;
    std::unique_ptr<ThresholdWarningIntf> thresholdWarningIntf = nullptr;
    std::unique_ptr<ThresholdCriticalIntf> thresholdCriticalIntf = nullptr;
    std::unique_ptr<ThresholdFatalIntf> thresholdFatalIntf = nullptr;
    std::unique_ptr<AvailabilityIntf> availabilityIntf = nullptr;
    std::unique_ptr<OperationalStatusIntf> operationalStatusIntf = nullptr;
    std::unique_ptr<AssociationDefinitionsInft> associationDefinitionsIntf =
        nullptr;
    std::unique_ptr<InventoryDecoratorAreaIntf> inventoryDecoratorAreaIntf =
        nullptr;

  private:
    /**
     * @brief Check sensor reading if any threshold has been crossed and update
     * Threshold interfaces accordingly
     */
    void updateThresholds();

    /** @brief Associations kept across setInventoryPaths() calls */
    Associations extraAssociations;

    /** @brief Amount of hysteresis associated with the sensor thresholds */
    double hysteresis{};

    /** @brief The resolution of sensor in Units */
    double resolution;

    /** @brief A constant value that is added in as part of conversion process
     * of converting a raw sensor reading to Units */
    double offset;

    /** @brief A power-of-10 multiplier for baseUnit */
    int8_t baseUnitModifier;

    /** @brief sensor reading baseUnit */
    uint8_t baseUnit;

    /** @brief raw value of numeric sensor */
    double rawValue = 0.0;

    /** @brief indicates if we are using PLDM Type-2 command or PLDM OEM Type
     * command for polling */
    uint8_t pollingIndicator;

    /** @brief  sensorName */
    std::string sensorName;

    /** @brief  sensorNameSpace */
    std::string sensorNameSpace;

    /** @brief indicate if sensor is refreshed or not*/
    bool refreshed = false;

    /** @brief unit of the sensor reading */
    SensorUnit sensorUnit;

    /** @brief does sensor have valid value interface */
    bool hasValueIntf;

    /** @brief use Metric.Value interface instead of Sensor.Value */
    bool useMetricInterface = false;

    /** @brief metric unit for Metric.Value interface */
    MetricUnit metricUnit;

    /** @brief sensor upper value range */
    double maxValue;

    /** @brief sensor lower value range */
    double minValue;

    /** @brief flag to skip polling */
    bool skipPolling;

    /** @brief flag to indicate if default inventory is associated */
    bool defaultInventoryAssociated;

    /** @brief sensor event info */
    std::shared_ptr<utils::SensorEventInfo> sensorEventInfo;
};
// NOLINTEND(clang-analyzer-optin.performance.Padding)
} // namespace platform_mc
} // namespace pldm
