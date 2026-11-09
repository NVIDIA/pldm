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

#include "common/keep_alive.hpp"
#include "common/types.hpp"
#include "platform-mc/errors.hpp"
#include "platform-mc/numeric_effecter_base_unit.hpp"

#include <exec/start_detached.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/server/object.hpp>
#include <xyz/openbmc_project/Control/Power/Cap/server.hpp>

#include <functional>
#include <limits>

namespace pldm
{
namespace platform_mc
{
using namespace sdbusplus;
using PowerCapInft = sdbusplus::server::object_t<
    sdbusplus::xyz::openbmc_project::Control::Power::server::Cap>;

class NumericEffecterWattInft : public NumericEffecterBaseUnit, PowerCapInft
{
  public:
    /** @brief Constructor to put object onto bus at a dbus path.
     *  @param[in] bus - Bus to attach to.
     *  @param[in] path - Path to attach at.
     */
    NumericEffecterWattInft(NumericEffecter& effecter, sdbusplus::bus_t& bus,
                            const char* path) :
        NumericEffecterBaseUnit(effecter), PowerCapInft(bus, path)
    {}

    void pdrMaxSettable(double maxValue) override
    {
        PowerCapInft::maxPowerCapValue(maxValue);
    }

    void pdrMinSettable(double minValue) override
    {
        PowerCapInft::minPowerCapValue(minValue);
        PowerCapInft::minSoftPowerCapValue(minValue);
    }

    void handleGetNumericEffecterValue(
        pldm_effecter_oper_state effecterOperState, double pendingValue,
        double presentValue) override
    {
        double value;
        bool enabled;
        switch (effecterOperState)
        {
            case EFFECTER_OPER_STATE_ENABLED_UPDATEPENDING:
                value = pendingValue;
                enabled = true;
                break;
            case EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING:
                value = presentValue;
                enabled = true;
                break;
            default:
                enabled = false;
                break;
        }
        PowerCapInft::powerCapEnable(enabled, false);
        if (enabled)
        {
            PowerCapInft::powerCap(value, false);
        }
    }

    /** return cached value
     */
    uint32_t powerCap() const override
    {
        return PowerCapInft::powerCap();
    }

    /** set the new value to terminus, and update dbus in
     * handleGetNumericEffecterValue()
     */
    uint32_t powerCap(uint32_t value) override
    {
        checkSettable(value);

        double newValue = value;
        exec::start_detached(
            stdexec::on(stdexec::inline_scheduler{},
                        utils::keepAlive(effecter.shared_from_this(),
                                         effecter.setNumericEffecterValue(
                                             effecter.baseToRaw(newValue)))));
        return PowerCapInft::powerCap();
    }

    /** The same write as powerCap(uint32_t), with the outcome reported
     *  through done(rc) instead of fire-and-forget; used by the NST knob
     *  (nst_rule.cpp). rc is the setNumericEffecterValue() result:
     *  PLDM_SUCCESS, a completion code from the terminus, or the requester
     *  rc (PLDM_ERROR_NOT_READY on a response timeout); an exception or a
     *  cancellation inside the task reports PLDM_ERROR. done is called
     *  exactly once: an exception thrown by done itself is logged and
     *  swallowed, so the error path does not call it a second time.
     *  Throws errors::InvalidArgument for a value outside the PDR range,
     *  like powerCap(); done is then not called. Call on the event loop.
     */
    void setPowerCapAsync(uint32_t value, std::function<void(int)> done)
    {
        checkSettable(value);

        double newValue = value;
        // The three continuations copy the std::function; the clang static
        // analyser loses the heap-held functor inside the detached operation
        // state and reports clang-analyzer-cplusplus.NewDeleteLeaks (false
        // positive, the state owns and frees the copies).
        // NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
        exec::start_detached(stdexec::on(
            stdexec::inline_scheduler{},
            utils::keepAlive(effecter.shared_from_this(),
                             effecter.setNumericEffecterValue(
                                 effecter.baseToRaw(newValue))) |
                stdexec::then([done](int rc) { callDone(done, rc); }) |
                stdexec::upon_error([done](auto&&) {
                    callDone(done, PLDM_ERROR);
                }) |
                stdexec::upon_stopped([done] { callDone(done, PLDM_ERROR); })));
        // NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
    }

    /** set the new value to terminus, and update dbus in
     * handleGetNumericEffecterValue()
     */
    bool powerCapEnable(bool value) override
    {
        pldm_effecter_oper_state newState;
        if (value)
        {
            newState = EFFECTER_OPER_STATE_ENABLED_UPDATEPENDING;
        }
        else
        {
            newState = EFFECTER_OPER_STATE_DISABLED;
        }
        exec::start_detached(stdexec::on(
            stdexec::inline_scheduler{},
            utils::keepAlive(effecter.shared_from_this(),
                             effecter.setNumericEffecterEnable(newState))));
        return PowerCapInft::powerCapEnable();
    }

  private:
    /** Report the outcome; an exception thrown by done is logged, not
     *  propagated, on every path. */
    static void callDone(const std::function<void(int)>& done, int rc)
    {
        try
        {
            done(rc);
        }
        catch (const std::exception& e)
        {
            lg2::error("PowerCap write completion threw: {ERR}", "ERR",
                       e.what());
        }
    }

    /** The PDR settable range, the one check every write goes through. */
    void checkSettable(uint32_t value) const
    {
        if (value > PowerCapInft::maxPowerCapValue() ||
            value < PowerCapInft::minPowerCapValue())
        {
            throw errors::InvalidArgument("PowerCap", "Out of range");
        }
    }
};

} // namespace platform_mc
} // namespace pldm
