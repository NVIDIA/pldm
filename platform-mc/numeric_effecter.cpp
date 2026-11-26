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
#include "platform-mc/numeric_effecter.hpp"

#include "libpldm/platform.h"

#include "common/utils.hpp"
#include "platform-mc/numeric_effecter_pcie_link_mask.hpp"
#include "platform-mc/numeric_effecter_power_cap.hpp"
#include "platform-mc/terminus_manager.hpp"

#ifdef ENABLE_NST
#include <tal.hpp>
#endif

#include <cmath>
#include <limits>
#include <regex>

namespace pldm
{
namespace platform_mc
{

/** @brief Whether value can be cast to the integer type T without undefined
 *  behavior. NaN and infinity never fit.
 */
template <typename T>
inline bool fitsIn(const double& value)
{
    // 2^digits is one past max() and exact as a double for every width,
    // which max() itself is not for the 64-bit types.
    const double limit = std::ldexp(1.0, std::numeric_limits<T>::digits);
    const double lowest = std::numeric_limits<T>::is_signed ? -limit : 0.0;
    return value >= lowest && value < limit;
}

/** @brief Whether an integral value fits the effecter's data size. */
static bool fitsDataSize(uint8_t dataSize, double value)
{
    switch (dataSize)
    {
        case PLDM_EFFECTER_DATA_SIZE_UINT8:
            return fitsIn<uint8_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_SINT8:
            return fitsIn<int8_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_UINT16:
            return fitsIn<uint16_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_SINT16:
            return fitsIn<int16_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_UINT32:
            return fitsIn<uint32_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_SINT32:
            return fitsIn<int32_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_UINT64:
            return fitsIn<uint64_t>(value);
        case PLDM_EFFECTER_DATA_SIZE_SINT64:
        default:
            return fitsIn<int64_t>(value);
    }
}

NumericEffecter::NumericEffecter(
    const tid_t tid, const bool effecterDisabled,
    std::shared_ptr<pldm_numeric_effecter_value_pdr> pdr,
    const std::string& effecterName, const std::string& associationPath,
    TerminusManager& terminusManager) :
    tid(tid), effecterId(pdr->effecter_id),
    entityInfo(ContainerID(pdr->container_id), EntityType(pdr->entity_type),
               EntityInstance(pdr->entity_instance)),
    effecterName(effecterName), needsUpdate(true),
    terminusManager(terminusManager), baseUnit(pdr->base_unit)
{
    auto& bus = pldm::utils::DBusHandler::getBus();

    path = "/xyz/openbmc_project/control/";
    path += effecterName;
    path = std::regex_replace(path, std::regex("[^a-zA-Z0-9_/]+"), "_");

    switch (baseUnit)
    {
        case PLDM_SENSOR_UNIT_WATTS:
            if (pdr->entity_type == PLDM_ENTITY_PROC ||
                pdr->entity_type == PLDM_ENTITY_PROC_IO_MODULE)
            {
                reverseAssociation = "power_controls";
                unitIntf = std::make_unique<NumericEffecterWattInft>(
                    *this, bus, path.c_str());
            }
            else
            {
                unitIntf = std::make_unique<NumericEffecterBaseUnit>(*this);
            }
            break;
        case PLDM_SENSOR_UNIT_BITS:
            if (pldm::pdr::baseEntityType(pdr->entity_type) ==
                    PLDM_ENTITY_PCI_EXPRESS_BUS &&
                effecterName.find("PCIeRPLinkCtrl") != std::string::npos)
            {
                reverseAssociation = "pcie_link_controls";
                unitIntf = std::make_unique<NumericEffecterPcieLinkMask>(
                    *this, bus, path.c_str());
                // Track the effecter's operational state (initializing ->
                // enabled -> unavailable)
                trackOperationalState = true;
            }
            else
            {
                unitIntf = std::make_unique<NumericEffecterBaseUnit>(*this);
            }
            break;
        case PLDM_SENSOR_UNIT_NONE:
        case PLDM_SENSOR_UNIT_DEGRESS_C:
        case PLDM_SENSOR_UNIT_HERTZ:
        case PLDM_SENSOR_UNIT_MINUTES:
        case PLDM_SENSOR_UNIT_COUNTS:
            unitIntf = std::make_unique<NumericEffecterBaseUnit>(*this);
            break;
        default:
            throw std::runtime_error(
                "baseUnit(" + std::to_string(pdr->base_unit) +
                ") of Numeric Effecter is not of supported type");
            break;
    }

    associationDefinitionsIntf =
        std::make_unique<AssociationDefinitionsInft>(bus, path.c_str());
    // An empty path (no system inventory yet) is not a valid endpoint:
    // leave the effecter unassociated until setInventoryPaths().
    if (!associationPath.empty())
    {
        associationDefinitionsIntf->associations(
            {{"chassis", reverseAssociation.c_str(), associationPath.c_str()}});
    }

    double maxValue = std::numeric_limits<double>::quiet_NaN();
    double minValue = std::numeric_limits<double>::quiet_NaN();

    switch (pdr->effecter_data_size)
    {
        case PLDM_EFFECTER_DATA_SIZE_UINT8:
            maxValue = pdr->max_settable.value_u8;
            minValue = pdr->min_settable.value_u8;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT8:
            maxValue = pdr->max_settable.value_s8;
            minValue = pdr->min_settable.value_s8;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT16:
            maxValue = pdr->max_settable.value_u16;
            minValue = pdr->min_settable.value_u16;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT16:
            maxValue = pdr->max_settable.value_s16;
            minValue = pdr->min_settable.value_s16;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT32:
            maxValue = pdr->max_settable.value_u32;
            minValue = pdr->min_settable.value_u32;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT32:
            maxValue = pdr->max_settable.value_s32;
            minValue = pdr->min_settable.value_s32;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT64:
            maxValue = pdr->max_settable.value_u64;
            minValue = pdr->min_settable.value_u64;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT64:
            maxValue = pdr->max_settable.value_s64;
            minValue = pdr->min_settable.value_s64;
            break;
    }

    dataSize = pdr->effecter_data_size;
    resolution = pdr->resolution;
    offset = pdr->offset;
    unitModifier = pdr->unit_modifier;

    availabilityIntf = std::make_unique<AvailabilityIntf>(bus, path.c_str());
    if (availabilityIntf)
    {
        availabilityIntf->available(true);
    }

    operationalStatusIntf =
        std::make_unique<OperationalStatusIntf>(bus, path.c_str());
    if (operationalStatusIntf)
    {
        operationalStatusIntf->functional(!effecterDisabled);
    }

    if (unitIntf)
    {
        unitIntf->pdrMaxSettable(unitToBase(maxValue));
        unitIntf->pdrMinSettable(unitToBase(minValue));
    }

    inventoryDecoratorAreaIntf =
        std::make_unique<InventoryDecoratorAreaIntf>(bus, path.c_str());
    inventoryDecoratorAreaIntf->physicalContext(
        PhysicalContextType::SystemBoard);
}

double NumericEffecter::rawToUnit(double value)
{
    double convertedValue = value;
    convertedValue *= std::isnan(resolution) ? 1 : resolution;
    convertedValue += std::isnan(offset) ? 0 : offset;

    return convertedValue;
}

double NumericEffecter::unitToRaw(double value)
{
    if (resolution == 0)
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    double convertedValue = value;
    convertedValue -= std::isnan(offset) ? 0 : offset;
    convertedValue /= std::isnan(resolution) ? 1 : resolution;

    return convertedValue;
}

double NumericEffecter::unitToBase(double value)
{
    return utils::applyUnitModifier(value, unitModifier);
}

double NumericEffecter::baseToUnit(double value)
{
    double convertedValue = value;
    convertedValue *= std::pow(10, -unitModifier);

    return convertedValue;
}

void NumericEffecter::disarmOperationalStateTracking()
{
    if (!trackOperationalState || !needsUpdate)
    {
        return;
    }
    needsUpdate = false;
    lg2::info("{EFFECTERNAME}: OperationalState is no longer tracked.",
              "EFFECTERNAME", effecterName);
}

void NumericEffecter::updateValue(pldm_effecter_oper_state effecterOperState,
                                  double pendingValue, double presentValue)
{
    bool available = true;
    bool functional = true;
    StateType state = StateType::Absent;

    switch (effecterOperState)
    {
        case EFFECTER_OPER_STATE_ENABLED_UPDATEPENDING:
            available = true;
            functional = true;
            state = StateType::Deferring;
            value = pendingValue;
            break;
        case EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING:
            available = true;
            functional = true;
            state = StateType::Enabled;
            value = presentValue;
            break;
        case EFFECTER_OPER_STATE_DISABLED:
            available = true;
            functional = false;
            state = StateType::Disabled;
            disarmOperationalStateTracking();
            break;
        case EFFECTER_OPER_STATE_INITIALIZING:
            available = false;
            functional = false;
            state = StateType::Starting;
            break;
        case EFFECTER_OPER_STATE_UNAVAILABLE:
            disarmOperationalStateTracking();
            [[fallthrough]];
        case EFFECTER_OPER_STATE_STATUSUNKNOWN:
        case EFFECTER_OPER_STATE_FAILED:
        case EFFECTER_OPER_STATE_SHUTTINGDOWN:
        case EFFECTER_OPER_STATE_INTEST:
        default:
            available = false;
            functional = false;
            state = StateType::UnavailableOffline;
            break;
    }
    if (availabilityIntf)
    {
        availabilityIntf->available(available);
    }

    if (operationalStatusIntf)
    {
        operationalStatusIntf->functional(functional);
        operationalStatusIntf->state(state);
    }

    if (unitIntf)
    {
        unitIntf->handleGetNumericEffecterValue(
            effecterOperState, rawToBase(pendingValue),
            rawToBase(presentValue));
    }
}

NumericEffecter::~NumericEffecter()
{
#ifdef ENABLE_NST
    // NST producer contract v3: withdraw the CPU power knob this
    // effecter may have been registered as (terminus.cpp addNumericEffecter);
    // for every other effecter the key is unknown to the module: a no-op.
    tal::TelemetryAggregator::unregisterKnob(path, PowerCapInft::interface,
                                             "PowerCap");
#endif
}

void NumericEffecter::handleErrGetNumericEffecterValue()
{
    if (availabilityIntf)
    {
        availabilityIntf->available(false);
    }

    if (operationalStatusIntf)
    {
        operationalStatusIntf->functional(false);
        operationalStatusIntf->state(StateType::UnavailableOffline);
    }

    if (unitIntf)
    {
        unitIntf->handleErrGetNumericEffecterValue();
    }
}

void NumericEffecter::setAvailable(bool available)
{
    if (availabilityIntf)
    {
        availabilityIntf->available(available);
    }
}

exec::task<int> NumericEffecter::setNumericEffecterEnable(
    pldm_effecter_oper_state state)
{
    Request request(
        sizeof(pldm_msg_hdr) + PLDM_SET_NUMERIC_EFFECTER_ENABLE_REQ_BYTES);
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());
    auto rc = encode_set_numeric_effecter_enable_req(0, effecterId, state,
                                                     requestMsg);
    if (rc)
    {
        lg2::error(
            "encode_set_numeric_effecter_enable_req failed, tid={TID}, rc={RC}.",
            "TID", tid, "RC", rc);
        co_return rc;
    }

    const pldm_msg* responseMsg = NULL;
    size_t payloadLen = 0;
    rc = co_await terminusManager.SendRecvPldmMsg(tid, request, &responseMsg,
                                                  &payloadLen);
    if (rc)
    {
        co_return rc;
    }

    uint8_t completionCode = PLDM_SUCCESS;
    rc = decode_cc_only_resp(responseMsg, payloadLen, &completionCode);
    if (rc)
    {
        lg2::error(
            "Failed to decode response of SetEffecterEnable, tid={TID}, rc={RC}.",
            "TID", tid, "RC", rc);
        co_return rc;
    }

    if (completionCode != PLDM_SUCCESS)
    {
        lg2::error(
            "Failed to decode response of SetEffecterEnable, tid={TID}, rc={RC}, cc={CC}.",
            "TID", tid, "RC", rc, "CC", completionCode);
        co_await getNumericEffecterValue();
        co_return completionCode;
    }

    co_await getNumericEffecterValue();

    co_return completionCode;
}

exec::task<int> NumericEffecter::setNumericEffecterValue(double effecterValue)
{
    // DSP0248 27.8 defines the setting conversion as X = Round[(Y - B) / m],
    // so the raw value is rounded to the nearest integer. A bare cast
    // truncates toward zero instead, setting the effecter up to one count
    // away from what was requested.
    effecterValue = std::round(effecterValue);

    // Casting a value that does not fit the data size is undefined behavior,
    // e.g. NaN from a resolution of 0, or 255.6 rounded to 256 for uint8.
    // Reject it before re-arming the state tracking.
    if (!fitsDataSize(dataSize, effecterValue))
    {
        lg2::error(
            "Raw value {VALUE} does not fit data size {SIZE} for {EFFECTERNAME}, tid={TID}.",
            "VALUE", effecterValue, "SIZE", dataSize, "EFFECTERNAME",
            effecterName, "TID", tid);
        co_return PLDM_ERROR_INVALID_DATA;
    }

    if (trackOperationalState)
    {
        // Re-arm the state tracking so the write is followed until it
        // settles; the reads clear this again on a terminal state.
        needsUpdate = true;
    }

    union_effecter_data_size effecterValueRaw;
    size_t payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES;
    switch (dataSize)
    {
        case PLDM_EFFECTER_DATA_SIZE_UINT8:
            effecterValueRaw.value_u8 = static_cast<uint8_t>(effecterValue);
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT8:
            effecterValueRaw.value_s8 = static_cast<int8_t>(effecterValue);
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT16:
            effecterValueRaw.value_u16 = static_cast<uint16_t>(effecterValue);
            payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES + 1;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT16:
            effecterValueRaw.value_s16 = static_cast<int16_t>(effecterValue);
            payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES + 1;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT32:
            effecterValueRaw.value_u32 = static_cast<uint32_t>(effecterValue);
            payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES + 3;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT32:
            effecterValueRaw.value_s32 = static_cast<int32_t>(effecterValue);
            payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES + 3;
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT64:
            effecterValueRaw.value_u64 = static_cast<uint64_t>(effecterValue);
            payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES + 7;
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT64:
        default:
            effecterValueRaw.value_s64 = static_cast<int64_t>(effecterValue);
            payloadLength = PLDM_SET_NUMERIC_EFFECTER_VALUE_MIN_REQ_BYTES + 7;
            break;
    }
    // The encoded payload width depends on the effecter data size. Allocate the
    // request after payloadLength is known so wider effecters do not write past
    // the end of a fixed-size buffer.
    Request request(sizeof(pldm_msg_hdr) + payloadLength);
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());
    auto rc = encode_set_numeric_effecter_value_req(
        0, effecterId, dataSize, &effecterValueRaw.value_u8, requestMsg,
        payloadLength);
    if (rc)
    {
        lg2::error(
            "encode_set_numeric_effecter_value_req failed, tid={TID}, rc={RC}.",
            "TID", tid, "RC", rc);
        co_return rc;
    }

    const pldm_msg* responseMsg = NULL;
    size_t payloadLen = 0;
    rc = co_await terminusManager.SendRecvPldmMsg(tid, request, &responseMsg,
                                                  &payloadLen);
    if (rc)
    {
        co_return rc;
    }

    uint8_t completionCode = PLDM_SUCCESS;
    rc = decode_set_numeric_effecter_value_resp(responseMsg, payloadLen,
                                                &completionCode);
    if (rc)
    {
        lg2::error(
            "Failed to decode response of SetEffecterValue, tid={TID}, rc={RC}.",
            "TID", tid, "RC", rc);
        co_return rc;
    }

    if (completionCode != PLDM_SUCCESS)
    {
        lg2::error(
            "Failed to decode response of SetEffecterValue, tid={TID}, cc={CC}.",
            "TID", tid, "CC", completionCode);
        co_await getNumericEffecterValue();
        co_return completionCode;
    }

    co_await getNumericEffecterValue();

    co_return completionCode;
}

exec::task<int> NumericEffecter::getNumericEffecterValue()
{
    Request request(
        sizeof(pldm_msg_hdr) + PLDM_GET_NUMERIC_EFFECTER_VALUE_REQ_BYTES);
    auto requestMsg = reinterpret_cast<pldm_msg*>(request.data());
    auto rc = encode_get_numeric_effecter_value_req(0, effecterId, requestMsg);
    if (rc)
    {
        lg2::error(
            "encode_get_numeric_effecter_value_req failed, tid={TID}, rc={RC}.",
            "TID", tid, "RC", rc);
        co_return rc;
    }

    const pldm_msg* responseMsg = NULL;
    size_t payloadLen = 0;
    rc = co_await terminusManager.SendRecvPldmMsg(tid, request, &responseMsg,
                                                  &payloadLen);
    if (rc)
    {
        co_return rc;
    }

    uint8_t completionCode = PLDM_SUCCESS;
    uint8_t effecterDataSize = PLDM_EFFECTER_DATA_SIZE_SINT32;
    uint8_t effecterOperationalState = 0;
    union_effecter_data_size pendingValueRaw;
    union_effecter_data_size presentValueRaw;
    rc = decode_get_numeric_effecter_value_resp(
        responseMsg, payloadLen, &completionCode, &effecterDataSize,
        &effecterOperationalState, reinterpret_cast<uint8_t*>(&pendingValueRaw),
        reinterpret_cast<uint8_t*>(&presentValueRaw));
    if (rc)
    {
        lg2::error(
            "Failed to decode response of getNumericEffecterValue, tid={TID}, effecterId={EFFECTERID}, rc={RC}.",
            "TID", tid, "EFFECTERID", effecterId, "RC", rc);
        handleErrGetNumericEffecterValue();
        co_return rc;
    }

    if (completionCode != PLDM_SUCCESS)
    {
        lg2::error(
            "Failed to decode response of getNumericEffecterValue, tid={TID}, effecterId={EFFECTERID}, cc={CC}.",
            "TID", tid, "EFFECTERID", effecterId, "CC", completionCode);
        handleErrGetNumericEffecterValue();
        co_return completionCode;
    }

    double pendingValue;
    double presentValue;
    switch (effecterDataSize)
    {
        case PLDM_EFFECTER_DATA_SIZE_UINT8:
            pendingValue = static_cast<double>(pendingValueRaw.value_u8);
            presentValue = static_cast<double>(presentValueRaw.value_u8);
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT8:
            pendingValue = static_cast<double>(pendingValueRaw.value_s8);
            presentValue = static_cast<double>(presentValueRaw.value_s8);
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT16:
            pendingValue = static_cast<double>(pendingValueRaw.value_u16);
            presentValue = static_cast<double>(presentValueRaw.value_u16);
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT16:
            pendingValue = static_cast<double>(pendingValueRaw.value_s16);
            presentValue = static_cast<double>(presentValueRaw.value_s16);
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT32:
            pendingValue = static_cast<double>(pendingValueRaw.value_u32);
            presentValue = static_cast<double>(presentValueRaw.value_u32);
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT32:
            pendingValue = static_cast<double>(pendingValueRaw.value_s32);
            presentValue = static_cast<double>(presentValueRaw.value_s32);
            break;
        case PLDM_EFFECTER_DATA_SIZE_UINT64:
            pendingValue = static_cast<double>(pendingValueRaw.value_u64);
            presentValue = static_cast<double>(presentValueRaw.value_u64);
            break;
        case PLDM_EFFECTER_DATA_SIZE_SINT64:
            pendingValue = static_cast<double>(pendingValueRaw.value_s64);
            presentValue = static_cast<double>(presentValueRaw.value_s64);
            break;
        default:
            pendingValue = std::numeric_limits<double>::quiet_NaN();
            presentValue = std::numeric_limits<double>::quiet_NaN();
            break;
    }

    updateValue(static_cast<pldm_effecter_oper_state>(effecterOperationalState),
                pendingValue, presentValue);
    co_return completionCode;
}

} // namespace platform_mc
} // namespace pldm
