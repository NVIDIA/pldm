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

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

/**
 * NST streaming and actuation in pldmd (NST design, chapters 4 and 6;
 * nvidia-tal producer contract v3, lib/nst/README.md).
 *
 * pldmd adds two static facts to every value it already hands to nvidia-tal
 * on each poll: what the value is (its generated catalogue constant) and
 * which device it belongs to (the terminus identity: the MCTP endpoint UUID
 * mctpd reported, the same key nsmd uses). The
 * facts are set once on the NumericSensor at creation and ride on the
 * record (tal::TelemetryData::definition / ::identity); the nvidia-tal NST
 * module registers the value at its first sight, binds it to the device,
 * and owns the whole lifecycle (first sight, device swap, catalogue,
 * libnst, transport, settings, counters). pldmd never includes libnst,
 * registers nothing by hand for telemetry, and has no online/offline hook;
 * a sensor the terminus destroys (PDR rebuild) flushes the pending batch and
 * withdraws its registration in its destructor.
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

} // namespace pldm::platform_mc::nst
