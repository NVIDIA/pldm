/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION &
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

#include <tal.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace pldm::platform_mc
{
class NumericEffecter;
} // namespace pldm::platform_mc

/**
 * NST streaming and actuation in pldmd (NST design, chapters 4 and 6;
 * nvidia-tal producer contract v3, lib/nst/README.md).
 *
 * pldmd adds two static facts to every value it already hands to nvidia-tal
 * on each poll: what the value is (its generated catalog constant) and
 * which device it belongs to (the terminus identity: its position in the
 * tray, "CPU_<instance>" from the terminus configuration, the same position
 * rule nsmd uses for GPUs). The
 * facts are set once on the NumericSensor at creation and ride on the
 * record (tal::TelemetryData::definition / ::identity); the nvidia-tal NST
 * module registers the value at its first sight, binds it to the device,
 * and owns the whole lifecycle (first sight, device swap, catalog,
 * libnst, transport, settings, counters). pldmd never includes libnst,
 * registers nothing by hand for telemetry, and has no online/offline hook;
 * a sensor the terminus destroys (PDR rebuild) flushes the pending batch and
 * withdraws its registration in its destructor.
 *
 * Actuation: the CPU power knob is the volatile TDP cap
 * effecter, declared once at creation through registerKnob with the
 * identity (known: the terminus manager applies the terminus configuration,
 * and with it the position, before any PDR object exists). The module announces
 * it and, on a request, runs the effecter write on pldmd's event loop through
 * loopPost(); the library's thread never touches pldmd state. The write is the
 * one Redfish uses. ~NumericEffecter() withdraws the knob.
 *
 * Device detail: the CPU's Model and
 * SerialNumber exist on this platform only inside the OEM inventory event
 * 0xF3 the CPU sends after every pldmd start (the JSON pldmd forwards to
 * nvidiainfo, which publishes them for Redfish). pldmd hands the two fields
 * to the module from that event handler through describeDevice, with the
 * serial written exactly as Redfish shows it, so a listener matches the NST
 * device to its Redfish Processor by DeviceDetail.id alone. No D-Bus read.
 *
 * This file holds the rules (which sensor is which catalog row, which
 * effecter is the knob, how a completion code is reported), the knob
 * bridge and the detail hand-over; nothing here keeps state.
 */
namespace pldm::platform_mc::nst
{

/** The auxiliary name of a sensor or effecter: pldmd names the object
 *  "<terminus>_<entity tag>_<aux name>_<n>" from the PDR auxiliary names, so
 *  the token before the trailing "_<digits>" is the stable input. Empty when
 *  the name has no such shape. */
std::string_view auxNameOf(std::string_view name);

/** The rule that names the catalog row of a numeric sensor: the PDR entity
 *  type says whether the quantity is the CPU's own (PLDM_ENTITY_PROC) or a
 *  voltage regulator's (PLDM_ENTITY_POWER_SUPPLY, 120, pldm's Vreg tag), and
 *  the auxiliary name says which quantity. The names are the literal PDR
 *  auxiliary names of the VR-NVL CPU terminus; a miss is silent per sensor.
 *  The constants are nvidia-tal's generated nst/definitions.hpp (inline
 *  constexpr: one address per program, the module's key), so a name the
 *  catalog does not carry does not build. nullptr: not streamed. */
const tal::nst::Definition* definitionFor(uint16_t entityType,
                                          std::string_view sensorName);

/** How often pldmd looks at a numeric sensor, in milliseconds: the third
 *  fact on a record (tal::TelemetryData::periodMs). It is the period of
 *  the polling loop the sensor is in (SensorManager::doSensorPollingTask),
 *  not the update interval of the sensor's PDR.
 *
 *  A priority sensor (temperature, power, energy:
 *  SensorManager::isPriority) is looked at once per polling cycle: the
 *  cycle (sensor-polling-time). Every other sensor is read in turn, no
 *  sooner than the round-robin refresh limit: that limit
 *  (rr-refresh-limit). Both are pldmd build options, so the period
 *  follows the image.
 *
 *  The period is a lower bound. A sensor is read in its loop only when
 *  its PDR interval has passed (NumericSensor::needsUpdate), so a sensor
 *  with a longer interval is updated less often than the period, never
 *  more often. `updateTimeUsec` is that interval (NumericSensor::updateTime)
 *  and is used for one thing: a sensor whose PDR states none (the uint64
 *  maximum) is not polled, and its period is 0, not stated. */
constexpr uint32_t periodMs(bool priority, uint64_t updateTimeUsec)
{
    if (updateTimeUsec == std::numeric_limits<uint64_t>::max())
    {
        return 0;
    }
    return priority ? static_cast<uint32_t>(SENSOR_POLLING_TIME)
                    : static_cast<uint32_t>(DEFAULT_RR_REFRESH_LIMIT_IN_MS);
}

/** The CPU power knob (decided 10 Nov 2026): one CpuPower
 *  knob per CPU, applied through the volatile TDP cap effecter; the
 *  non-volatile cap stays on Redfish. True for that effecter's name. */
bool isCpuPowerKnob(std::string_view effecterName);

/** How the outcome of the effecter write is reported to the module:
 *  PLDM_SUCCESS -> Ok; PLDM_ERROR_INVALID_DATA -> InvalidValue;
 *  PLDM_ERROR_NOT_READY (the requester's response timeout) -> Timeout;
 *  PLDM_ERROR_UNSUPPORTED_PLDM_CMD -> Unsupported; anything else -> Failed. */
tal::nst::KnobStatus knobStatusFromRc(int rc);

/** The knob's Apply for the module: writes the volatile TDP cap through
 *  NumericEffecterWattInft::setPowerCapAsync (the Redfish path) and reports
 *  the outcome through knobStatusFromRc. The effecter is held weakly: a
 *  request racing the terminus dropping the object reports Failed instead
 *  of writing through a dead effecter; once the write starts, the
 *  completion keeps the locked effecter alive until the exchange ends. A
 *  value outside the PDR settable range, negative, NaN or beyond uint32 is
 *  InvalidValue without a write; an effecter without the PowerCap
 *  interface is Unsupported. Runs on pldmd's loop (the module posts it
 *  through loopPost()); done() is called exactly once. */
tal::nst::KnobApply makeCpuPowerApply(std::weak_ptr<NumericEffecter> effecter);

/** One poster for the process, on pldmd's default sd_event loop: the module
 *  runs every knob Apply through it, so the effecter write happens on the
 *  event loop and never on the library's actuation thread. Leaked on
 *  purpose: the library's thread may still post through it during static
 *  destruction at exit. */
tal::nst::LoopPost loopPost();

/** The Redfish form of the CPU serial from the inventory event JSON: four
 *  8-digit hex words joined by hyphens become one 32-digit upper-case hex
 *  string with the word order reversed and every word byte-swapped (SMBIOS
 *  Type 4 order), the same rule nvidiainfo applies before it publishes the
 *  Asset SerialNumber Redfish serves. Any other shape is returned as is. */
std::string redfishCpuSerial(std::string_view serial);

/** The device detail of a CPU as the inventory event carries it. */
struct CpuDetail
{
    std::string model;  /**< Processor[0].Model, e.g. "Vera" */
    std::string serial; /**< Processor[0].SerialNumber in Redfish form */
};

/** Model and serial from the 0xF3 inventory JSON (Processor[0]); nullopt
 *  when the text is not JSON or has no processor entry; a missing field is
 *  left empty (the module keeps its current value for an empty field). */
std::optional<CpuDetail> cpuDetailFromInventoryJson(std::string_view json);

/** Hand the CPU's detail to the module: DeviceDetail.id and serial_number
 *  are the Redfish SerialNumber, model_name the Model. identity is the
 *  terminus position text the records carry; nothing happens when it is empty
 *  or the JSON yields no detail. Never throws. */
void describeCpu(std::string_view identity, std::string_view json) noexcept;

} // namespace pldm::platform_mc::nst
