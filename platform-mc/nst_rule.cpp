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
#include "nst_rule.hpp"

#include "libpldm/base.h"
#include "libpldm/entity.h"

#include "common/types.hpp"
#include "errors.hpp"
#include "numeric_effecter.hpp"
#include "numeric_effecter_power_cap.hpp"

#include <nst/definitions.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdeventplus/event.hpp>
#include <tal_poster.hpp>

#include <cmath>
#include <limits>

namespace pldm::platform_mc::nst
{

namespace
{
/** The auxiliary name of the volatile TDP cap effecter (the CPU power knob). */
constexpr std::string_view kCpuPowerKnobAux = "TDPPowerVolatile";
} // namespace

std::string_view auxNameOf(std::string_view name)
{
    const auto end = name.find_last_not_of("0123456789");
    if (end == std::string_view::npos || end + 1 == name.size() ||
        name[end] != '_')
    {
        return {};
    }
    const std::string_view stem = name.substr(0, end);
    const auto start = stem.rfind('_');
    return start == std::string_view::npos ? stem : stem.substr(start + 1);
}

const tal::nst::Definition* definitionFor(uint16_t entityType,
                                          std::string_view sensorName)
{
    const std::string_view aux = auxNameOf(sensorName);
    if (aux.empty())
    {
        return nullptr;
    }
    // The base type without the logical bit (bit 15), so the physical and
    // logical spellings of a type compare equal; this line's common/types.hpp
    // has no baseEntityType helper.
    constexpr uint16_t typeBits = 0x7FFF;
    switch (entityType & typeBits)
    {
        case PLDM_ENTITY_PROC:
            if (aux == "Power")
            {
                return &tal::nst::cpu::power;
            }
            if (aux == "TempAvg")
            {
                return &tal::nst::cpu::die_temperature_avg;
            }
            if (aux == "TempLimit")
            {
                return &tal::nst::cpu::thermal_limit;
            }
            if (aux == "Energy")
            {
                return &tal::nst::cpu::energy;
            }
            if (aux == "EnforcedEDPc")
            {
                return &tal::nst::cpu::edpc_enforced;
            }
            return nullptr;
        case PLDM_ENTITY_POWER_SUPPLY: // voltage regulator (pldm's Vreg tag)
            if (aux == "CpuPower")
            {
                return &tal::nst::cpu::cpu_rail_power;
            }
            if (aux == "SocPower")
            {
                return &tal::nst::cpu::soc_rail_power;
            }
            return nullptr;
        default:
            return nullptr;
    }
}

bool isCpuPowerKnob(std::string_view effecterName)
{
    return auxNameOf(effecterName) == kCpuPowerKnobAux;
}

tal::nst::KnobStatus knobStatusFromRc(int rc)
{
    switch (rc)
    {
        case PLDM_SUCCESS:
            return tal::nst::KnobStatus::Ok;
        case PLDM_ERROR_INVALID_DATA:
            return tal::nst::KnobStatus::InvalidValue;
        case PLDM_ERROR_NOT_READY: // requester: the response timed out
            return tal::nst::KnobStatus::Timeout;
        case PLDM_ERROR_UNSUPPORTED_PLDM_CMD:
            return tal::nst::KnobStatus::Unsupported;
        default:
            return tal::nst::KnobStatus::Failed;
    }
}

tal::nst::KnobApply makeCpuPowerApply(std::weak_ptr<NumericEffecter> effecter)
{
    // Runs on pldmd's loop (the module posts it through loopPost()). The
    // effecter is held weakly: a request racing the terminus dropping the
    // object fails instead of writing through a dead effecter. Once the
    // write starts, the completion keeps the locked effecter alive until
    // the exchange ends, since the coroutine inside setPowerCapAsync()
    // refers to the effecter and its PowerCap interface; a PDR change in
    // between (event_manager.cpp, the rebuild) can no longer destroy them
    // under it.
    return [weak = std::move(effecter)](double watts, tal::nst::KnobDone done) {
        auto locked = weak.lock();
        if (!locked)
        {
            done(tal::nst::KnobStatus::Failed);
            return;
        }
        auto* watt =
            dynamic_cast<NumericEffecterWattInft*>(locked->unitIntf.get());
        if (watt == nullptr)
        {
            done(tal::nst::KnobStatus::Unsupported);
            return;
        }
        if (!(watts >= 0.0) ||
            watts > static_cast<double>(std::numeric_limits<uint32_t>::max()))
        {
            done(tal::nst::KnobStatus::InvalidValue);
            return;
        }
        try
        {
            watt->setPowerCapAsync(
                static_cast<uint32_t>(std::llround(watts)),
                [done, locked, watts](int rc) {
                    if (rc != PLDM_SUCCESS)
                    {
                        // The controller only sees the mapped status; the
                        // completion code is the field evidence (seen on
                        // the bench 15 Nov 2026: a fast Failed with no
                        // other line in the journal).
                        lg2::warning(
                            "NST: CPU power knob write of {W} W to {PATH} returned rc {RC}",
                            "W", watts, "PATH", locked->path, "RC", rc);
                    }
                    done(knobStatusFromRc(rc));
                });
        }
        catch (const errors::InvalidArgument&)
        {
            done(tal::nst::KnobStatus::InvalidValue); // outside the PDR range
        }
    };
}

tal::nst::LoopPost loopPost()
{
    // Leaked on purpose: the library's thread may still post through it
    // during static destruction at exit, so it is never destroyed.
    static auto* poster =
        new tal::LoopPoster(sdeventplus::Event::get_default());
    return poster->asPost();
}

} // namespace pldm::platform_mc::nst
