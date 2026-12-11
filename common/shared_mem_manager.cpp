/*
 * SPDX-FileCopyrightText: Copyright (c) 2024 NVIDIA CORPORATION & AFFILIATES.
 * All rights reserved. SPDX-License-Identifier: Apache-2.0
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

#include "common/shared_mem_manager.hpp"

#include <phosphor-logging/lg2.hpp>

#include <chrono>

PHOSPHOR_LOG2_USING;

namespace pldm
{
namespace shmem_utils
{

std::vector<tal::TelemetryData> SharedMemoryManager::telemetryData;

bool SharedMemoryManager::initTALNamespace()
{
    telemetryData.reserve(kReserveCapacity);
#ifdef ENABLE_NST
    bool ok = tal::TelemetryAggregator::namespaceInit(
        tal::ProcessType::Producer, "pldmd", tal::Streaming::On);
#else
    bool ok = tal::TelemetryAggregator::namespaceInit(
        tal::ProcessType::Producer, "pldmd");
#endif
    if (ok)
    {
        info("Initialized tal from pldmd");
    }
    return ok;
}

void SharedMemoryManager::cacheTALData(
    const std::string& objPath, const std::string& iface,
    const std::string& prop, const std::vector<uint8_t>& smbusData,
    const nv::sensor_aggregation::DbusVariantType& propValue,
    const std::string& associatedEntity, TalRC rc,
    const tal::nst::Definition* definition, std::string_view identity,
    uint32_t periodMs)
{
    telemetryData.push_back(tal::TelemetryData{
        objPath, iface, prop, smbusData, static_cast<int>(rc), propValue,
        associatedEntity, 0u, definition, identity, periodMs});
}

void SharedMemoryManager::updateAggregateTelemetryOnTAL()
{
    if (telemetryData.empty())
    {
        return;
    }
    uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    for (auto& td : telemetryData)
    {
        td.timestamp = now;
    }
    // The records view strings owned by their sensors; a failed update must
    // not leave them queued past those sensors' lifetime, so the batch is
    // dropped on both paths.
    try
    {
        tal::TelemetryAggregator::updateAggregateTelemetry(telemetryData);
    }
    catch (...)
    {
        telemetryData.clear();
        throw;
    }
    telemetryData.clear();
}

} // namespace shmem_utils
} // namespace pldm
