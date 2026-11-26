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

#include "libpldm/entity.h"

#include "common/types.hpp"

#include <nst/definitions.hpp>

namespace pldm::platform_mc::nst
{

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

} // namespace pldm::platform_mc::nst
