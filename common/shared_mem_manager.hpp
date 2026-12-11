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

#pragma once

#include <tal.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace pldm
{
namespace shmem_utils
{

/** @brief Whether a telemetry update passed to TAL holds a reading */
enum class TalRC : int
{
    TelemetryAvailable = 0,
    TelemetryUnavailable = 1,
};

/** @class SharedMemoryManager
 *
 *  Batches per-poll-cycle TAL telemetry writes so pldmd issues one
 *  tal::TelemetryAggregator::updateAggregateTelemetry call per terminus poll
 *  cycle instead of N individual updateTelemetry calls. Mirrors
 *  nsm_shmem_utils::SharedMemoryManager from nsmd commit 3cb9d9e2.
 *
 *  Threading: pldmd runs single-threaded sd-event coroutines; the batch is
 *  process-global with no locking. Coroutines from different termini may
 *  interleave cacheTALData calls but cannot race because they yield only at
 *  co_await points.
 */
class SharedMemoryManager
{
  public:
    SharedMemoryManager() = delete;
    SharedMemoryManager(const SharedMemoryManager&) = delete;
    SharedMemoryManager& operator=(const SharedMemoryManager&) = delete;
    ~SharedMemoryManager() = delete;

    /** @brief Initialize the TAL namespace for pldmd as a Producer and
     *         reserve batch capacity. Logs success once.
     *
     *  @return true if TAL initialization succeeded.
     */
    static bool initTALNamespace();

    /** @brief Append one telemetry record to the per-cycle batch.
     *
     *  Timestamp is left at 0 here and stamped uniformly at flush time so
     *  all records from a single poll cycle share the same timestamp.
     *
     *  The two trailing parameters are the NST producer contract v3 facts
     *  (nvidia-tal lib/nst/README.md): the generated catalog constant the
     *  value is (null: not a NST value) and the identity of the device it
     *  belongs to (the position text, e.g. CPU_<n>; empty: not configured).
     *  `identity` is a view: the buffer it points into must outlive the
     *  next updateAggregateTelemetryOnTAL() (the caller flushes before it
     *  destroys or reassigns that buffer). Callers that pass neither get
     *  today's record.
     *
     *  `periodMs` is the third fact: how often pldmd updates the value, in
     *  milliseconds (platform_mc::nst::periodMs()); 0: not stated. The NST
     *  module reports it in the device read-out and never sends it.
     */
    static void cacheTALData(
        const std::string& objPath, const std::string& iface,
        const std::string& prop, const std::vector<uint8_t>& smbusData,
        const nv::sensor_aggregation::DbusVariantType& propValue,
        const std::string& associatedEntity = {},
        TalRC rc = TalRC::TelemetryAvailable,
        const tal::nst::Definition* definition = nullptr,
        std::string_view identity = {}, uint32_t periodMs = 0);

    /** @brief Stamp queued records with the current steady-clock ms,
     *         hand them off to TAL as a single batch, and clear the buffer.
     *         No-op when the batch is empty.
     */
    static void updateAggregateTelemetryOnTAL();

    /** @brief Number of records queued since the last flush. */
    static size_t pendingCount()
    {
        return telemetryData.size();
    }

    /** @brief The records queued since the last flush (tests). */
    static const std::vector<tal::TelemetryData>& pending()
    {
        return telemetryData;
    }

  private:
    static constexpr size_t kReserveCapacity = 64;
    static std::vector<tal::TelemetryData> telemetryData;
};

} // namespace shmem_utils
} // namespace pldm
