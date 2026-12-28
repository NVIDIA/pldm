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
#include "update_manager.hpp"

#include "activation.hpp"
#include "common/mmap_stream.hpp"
#include "common/utils.hpp"
#include "config.hpp"
#include "dbusutil.hpp"
#include "em_config.hpp"
#include "error_handling.hpp"
#include "package_parser.hpp"
#include "package_signature.hpp"

#include <fcntl.h>

#include <exec/async_scope.hpp>
#include <exec/start_detached.hpp>
#include <exec/task.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdbusplus/exception.hpp>
#include <xyz/openbmc_project/Common/error.hpp>

#include <algorithm>
#include <bitset>
#include <cassert>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>

#ifdef OEM_NVIDIA
#include "oem/nvidia/common/em_device.hpp"
#endif

PHOSPHOR_LOG2_USING;

namespace pldm
{

namespace fw_update
{

using InternalFailure =
    sdbusplus::xyz::openbmc_project::Common::Error::InternalFailure;

/** @brief Extract a target name from a software D-Bus object path
 *
 *  Returns the final path segment for paths under
 *  /xyz/openbmc_project/software/, or nullopt for any other path.
 */
static std::optional<std::string> extractTargetName(
    const sdbusplus::object_path& path)
{
    std::string pathStr = path;
    if (!pathStr.starts_with("/xyz/openbmc_project/software/"))
    {
        return std::nullopt;
    }
    return pathStr.substr(pathStr.find_last_of('/') + 1);
}

static void logLegacyFirmwareUpdateServiceError(std::string_view message,
                                                std::string_view resolution)
{
    createLogEntry(resourceErrorDetected, "Firmware Update Service",
                   std::string(message), std::string(resolution));
}

/** @brief Check whether an MCTP transport config entry declares that its
 *         endpoint does not accept PLDM (MCTP message type 1, DSP0239).
 *
 *  IgnoreMessageTypes is a comma-separated list of MCTP message type numbers
 *  the endpoint does not serve. An entry listing type 1 (e.g. an MCTP bridge
 *  such as HMC_MCTP_BRIDGE) can never answer QueryDeviceIdentifiers, so
 *  seeding its EID into the pre-update refresh set only produces a spurious
 *  Critical ResourceErrorsDetected message on the update task.
 *
 *  @param[in] props - the config entry's D-Bus properties
 *
 *  @return true when IgnoreMessageTypes is present and lists type 1
 */
static bool configIgnoresPldm(const pldm::utils::PropertyMap& props)
{
    auto it = props.find("IgnoreMessageTypes");
    if (it == props.end())
    {
        return false;
    }
    const auto* types = std::get_if<std::string>(&it->second);
    if (types == nullptr)
    {
        return false;
    }
    for (const auto& part : std::views::split(std::string_view(*types), ','))
    {
        std::string_view token(part.begin(), part.end());
        while (!token.empty() && token.front() == ' ')
        {
            token.remove_prefix(1);
        }
        while (!token.empty() && token.back() == ' ')
        {
            token.remove_suffix(1);
        }
        if (token == "1")
        {
            return true;
        }
    }
    return false;
}

/** @brief The EIDs of the comma separated list @p list, such as the
 *         IgnoreEIDs "62,64". A token that is not an EID is dropped. */
static std::set<mctp_eid_t> parseEidList(std::string_view list)
{
    std::set<mctp_eid_t> eids;
    for (const auto& part : std::views::split(list, ','))
    {
        std::string_view token(part.begin(), part.end());
        while (!token.empty() && token.front() == ' ')
        {
            token.remove_prefix(1);
        }
        while (!token.empty() && token.back() == ' ')
        {
            token.remove_suffix(1);
        }
        mctp_eid_t eid = 0;
        const auto* last = token.data() + token.size();
        auto [end, ec] = std::from_chars(token.data(), last, eid);
        if (ec == std::errc{} && end == last)
        {
            eids.insert(eid);
        }
    }
    return eids;
}

/** @brief The EIDs mctpd has enumerated that speak PLDM (MCTP message type
 *         1), or std::nullopt when that cannot be told: mctpd is not
 *         reachable or has enumerated no endpoint at all. An endpoint whose
 *         SupportedMessageTypes cannot be read is taken as PLDM capable. */
static std::optional<std::set<mctp_eid_t>> pldmCapableMctpEids()
{
    constexpr auto endpointIntf = "xyz.openbmc_project.MCTP.Endpoint";
    pldm::utils::GetSubTreeResponse subtree;
    try
    {
        subtree = pldm::utils::DBusHandler().getSubtree(
            "/au/com/codeconstruct/mctp1", 0, {endpointIntf});
    }
    catch (const std::exception& e)
    {
        warning(
            "seedRefreshEidsFromStaticConfig: listing the mctpd endpoints failed, error - {ERROR}; not filtering by mctpd",
            "ERROR", e);
        return std::nullopt;
    }
    if (subtree.empty())
    {
        return std::nullopt;
    }

    std::set<mctp_eid_t> eids;
    for (const auto& [objPath, serviceMap] : subtree)
    {
        // .../networks/<n>/endpoints/<eid>
        const auto slash = objPath.rfind('/');
        mctp_eid_t eid = 0;
        const auto* first = objPath.data() + slash + 1;
        const auto* last = objPath.data() + objPath.size();
        auto [end, ec] = std::from_chars(first, last, eid);
        if (slash == std::string::npos || ec != std::errc{} || end != last)
        {
            continue;
        }
        bool speaksPldm = true;
        if (!serviceMap.empty())
        {
            try
            {
                auto props =
                    pldm::utils::DBusHandler().getDbusPropertiesVariant(
                        serviceMap.begin()->first.c_str(), objPath.c_str(),
                        endpointIntf);
                if (auto it = props.find("SupportedMessageTypes");
                    it != props.end())
                {
                    if (const auto* types =
                            std::get_if<std::vector<uint8_t>>(&it->second))
                    {
                        speaksPldm = std::ranges::find(*types, 1) !=
                                     types->end();
                    }
                }
            }
            catch (const std::exception&)
            {
                // taken as PLDM capable
            }
        }
        if (speaksPldm)
        {
            eids.insert(eid);
        }
    }
    return eids;
}

/** @brief Seed the pre-FW-update descriptor-refresh EID set with the complete
 *         set of statically-configured device EIDs.
 *
 *  The refresh-EID set otherwise derives from the live descriptorMap keys
 *  (configured_by-resolved discovery), which can omit a device not yet
 *  discovered at update time. To guarantee the COMPLETE device set is refreshed
 *  before an update, union every statically-assigned EID from the MCTP
 * transport config: each entry's StaticEndpointID, plus the full
 *  [BridgePoolStartEID, BridgePoolEndEID] range on bridge entries (covering the
 *  bridged downstream devices). An entry whose IgnoreMessageTypes lists PLDM
 *  (type 1) is skipped — its endpoint by declaration never answers PLDM, so
 *  querying it can only fail. The pool range is still seeded for such an
 *  entry: the pool EIDs are the bridged downstream devices, whose PLDM
 *  capability is independent of the bridge's own. An EID the entry lists in
 *  IgnoreEIDs is left out of the pool, as mctpreactor never creates it. A
 *  platform topology device (NvDevice) whose EID such an entry declares is
 *  skipped too: it is the same endpoint. std::set dedups against the
 *  live keys. This influences ONLY the refresh set — never device identity,
 *  inventory, or the MCTPTargetName join (those stay configured_by-resolved).
 *  D-Bus read failures are logged and skipped; never thrown.
 *
 *  The refresh seeds a pool EID, or the EID of a topology device, only when
 *  mctpd has enumerated it with PLDM among its supported message types: a
 *  pool is an address range, so an EID mctpd has not enumerated is an
 *  unpopulated slot, and one that does not speak PLDM (an NVMe-MI drive) can
 *  only fail the query. When mctpd cannot be read nothing is filtered.
 *
 *  @param[in,out] refreshEidSet - the dedup-ed refresh-EID set to seed
 *  @param[in] includeBridgePools - also seed each bridge's downstream EID
 *             pool, filtered by mctpd. The pre-update validation scope
 *             passes false: a pool is an address range, not a device list, so
 *             an unpopulated slot would otherwise read as an unreachable
 *             device, and a configured device that is gone from MCTP still
 *             has to answer there.
 *  @param[in] excludedInventory - inventory excluded from firmware update.
 *             An entry it matches is skipped like one that ignores PLDM.
 */
static void seedRefreshEidsFromStaticConfig(
    std::set<mctp_eid_t>& refreshEidSet, bool includeBridgePools = true,
    const ExcludedInventoryPaths& excludedInventory = {})
{
    // EIDs whose MCTP target record ignores PLDM or is excluded from firmware
    // update; a topology device with one of these EIDs is the same endpoint
    // and is skipped as well
    [[maybe_unused]] std::set<mctp_eid_t> pldmIgnored;
    const auto pldmCapable = includeBridgePools
                                 ? pldmCapableMctpEids()
                                 : std::optional<std::set<mctp_eid_t>>{};
    for (const char* intf : {"xyz.openbmc_project.Configuration.MCTPUSBDevice",
                             "xyz.openbmc_project.Configuration.MCTPI2CTarget",
                             "xyz.openbmc_project.Configuration.MCTPSPIDevice"})
    {
        pldm::utils::GetSubTreeResponse subtree;
        try
        {
            subtree = pldm::utils::DBusHandler().getEmSubtree(
                "/xyz/openbmc_project/inventory", 0, {intf});
        }
        catch (const std::exception& e)
        {
            warning(
                "seedRefreshEidsFromStaticConfig: GetSubTree for {INTF} failed, error - {ERROR}; skipping",
                "INTF", intf, "ERROR", e);
            continue;
        }

        for (const auto& [objPath, serviceMap] : subtree)
        {
            if (serviceMap.empty())
            {
                continue;
            }

            pldm::utils::PropertyMap props;
            try
            {
                props = pldm::utils::DBusHandler().getEmProperties(
                    objPath.c_str(), intf);
            }
            catch (const std::exception& e)
            {
                warning(
                    "seedRefreshEidsFromStaticConfig: reading props at {PATH} failed, error - {ERROR}; skipping",
                    "PATH", objPath, "ERROR", e);
                continue;
            }

            if (auto eid = pldm::utils::readOptionalEidProperty(
                    props, "StaticEndpointID"))
            {
                if (configIgnoresPldm(props) ||
                    em_config::isExcludedPath(excludedInventory, objPath))
                {
                    pldmIgnored.insert(*eid);
                    info(
                        "seedRefreshEidsFromStaticConfig: skipping EID {EID} at {PATH}: config ignores PLDM (MCTP message type 1) or excludes it from firmware update",
                        "EID", *eid, "PATH", objPath);
                }
                else
                {
                    refreshEidSet.insert(*eid);
                }
            }
            // Bridge entries declare a downstream EID pool; refresh the whole
            // range so bridged devices are covered even before discovery.
            if (!includeBridgePools)
            {
                continue;
            }
            auto poolStart = pldm::utils::readOptionalEidProperty(
                props, "BridgePoolStartEID");
            auto poolEnd =
                pldm::utils::readOptionalEidProperty(props, "BridgePoolEndEID");
            if (poolStart && poolEnd && *poolStart <= *poolEnd)
            {
                std::set<mctp_eid_t> ignored;
                if (auto it = props.find("IgnoreEIDs"); it != props.end())
                {
                    if (const auto* list =
                            std::get_if<std::string>(&it->second))
                    {
                        ignored = parseEidList(*list);
                    }
                }
                for (uint16_t e = *poolStart;
                     e <= static_cast<uint16_t>(*poolEnd); ++e)
                {
                    const auto eid = static_cast<mctp_eid_t>(e);
                    if (!ignored.contains(eid) &&
                        (!pldmCapable || pldmCapable->contains(eid)))
                    {
                        refreshEidSet.insert(eid);
                    }
                }
            }
        }
    }

#ifdef OEM_NVIDIA
    // Devices described by the platform topology (NvDevice + Transport). The
    // MCTP target records above carry IgnoreMessageTypes; a device whose EID
    // one of them declares as not speaking PLDM is skipped.
    for (const auto& dev : pldm::em_device::devices())
    {
        if (dev.medium != "usb" && dev.medium != "i2c" && dev.medium != "spi")
        {
            continue;
        }
        if (dev.eid)
        {
            if (pldmIgnored.contains(static_cast<mctp_eid_t>(*dev.eid)))
            {
                info(
                    "seedRefreshEidsFromStaticConfig: skipping EID {EID} of {NAME}: config ignores PLDM (MCTP message type 1) or excludes it from firmware update",
                    "EID", *dev.eid, "NAME", dev.name);
            }
            else if (pldmCapable &&
                     !pldmCapable->contains(static_cast<mctp_eid_t>(*dev.eid)))
            {
                info(
                    "seedRefreshEidsFromStaticConfig: skipping EID {EID} of {NAME}: mctpd has no PLDM capable endpoint with it",
                    "EID", *dev.eid, "NAME", dev.name);
            }
            else
            {
                refreshEidSet.insert(static_cast<mctp_eid_t>(*dev.eid));
            }
        }
    }
#endif
}

/** @brief Report a firmware update failure once.
 *
 *  An NVIDIA build reports the NvidiaUpdate message alone. Any other build
 *  keeps the ResourceErrorsDetected entry that predates the NVIDIA registry,
 *  because logFirmwareUpdateMessage logs nothing there.
 */
static void logFailureOnce(
    [[maybe_unused]] std::string_view legacyArg0,
    [[maybe_unused]] std::string_view legacyMessage,
    [[maybe_unused]] std::string_view legacyResolution,
    [[maybe_unused]] NvidiaUpdateMessage message,
    [[maybe_unused]] const NvidiaUpdateMessageFacts& facts = {})
{
#ifdef OEM_NVIDIA
    logFirmwareUpdateMessage(message, facts);
#else
    createLogEntry(resourceErrorDetected, std::string(legacyArg0),
                   std::string(legacyMessage), std::string(legacyResolution));
#endif
}

static void logFirmwareUpdateServiceFailure(
    std::string_view legacyMessage, std::string_view legacyResolution,
    NvidiaUpdateMessage message, const NvidiaUpdateMessageFacts& facts = {})
{
    logFailureOnce("Firmware Update Service", legacyMessage, legacyResolution,
                   message, facts);
}

/** @brief Check if package descriptors are a subset of device descriptor
 *
 *  Determines whether a firmware package is applicable to a device by
 *  verifying that every descriptor required by the package exists in the
 *  device's descriptor set. The package descriptors represent the minimum
 *  requirements; the device may have additional descriptors that are not
 *  specified in the package.
 *
 *  Relationship:
 *  @code
 *  +---------------------------------------------+
 *  |           Device Descriptors                |
 *  |  +-------------------------------+          |
 *  |  |    Package Descriptors        |          |
 *  |  |    (must all be present)      |          |
 *  |  +-------------------------------+          |
 *  |         (extra descriptors OK)              |
 *  +---------------------------------------------+
 *
 *  Package ⊆ Device  →  MATCH (returns true)
 *  @endcode
 *
 *  @param[in] deviceDescriptors - Descriptors reported by the device
 *  @param[in] pkgDescriptors - Descriptors from the firmware package
 *  @return true if all package descriptors exist in device descriptors
 */
static bool descriptorsMatch(const Descriptors& deviceDescriptors,
                             const Descriptors& pkgDescriptors)
{
    for (const auto& pkgDesc : pkgDescriptors)
    {
        const auto& pkgDescriptorType = pkgDesc.first;
        const auto& pkgDescriptorValue = pkgDesc.second;
        auto range = deviceDescriptors.equal_range(pkgDescriptorType);
        bool found =
            std::any_of(range.first, range.second,
                        [&pkgDescriptorValue](const auto& deviceDesc) {
                            return deviceDesc.second == pkgDescriptorValue;
                        });
        if (!found)
        {
            return false;
        }
    }
    return true;
}

std::string UpdateManager::getSwId()
{
    return std::to_string(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

int UpdateManager::processPackage(const std::filesystem::path& packageFilePath)
{
    if (activation && activation->activation() ==
                          software::Activation::Activations::Activating)
    {
        error("Activation of a PLDM firmware package is already in progress.");
        return -1;
    }

    clearExistingActivation();

    int fd = open(packageFilePath.c_str(), O_RDONLY);
    if (fd < 0)
    {
        error("Failed to open the PLDM fw update package file '{FILE}', "
              "error - {ERROR}.",
              "ERROR", errno, "FILE", packageFilePath);
        return -1;
    }

    // Mapped into the packageMmapFile member (not a local) because
    // DeviceUpdater retains the package pointer for asynchronous
    // RequestFirmwareData handling that outlives this function call.
    // map() owns fd from here on and closes it on every failure path.
    if (!packageMmapFile.map(fd, true /* take ownership of fd */))
    {
        error("Failed to memory map the PLDM fw update package file '{FILE}' "
              "(empty file or mmap failure).",
              "FILE", packageFilePath);
        return -1;
    }

    const auto* packageData =
        static_cast<const uint8_t*>(packageMmapFile.data());
    auto packageSize = packageMmapFile.size();

    objPath = swRootPath + getSwId();
    forceUpdate = false;

    otherDeviceUpdateManager = std::make_unique<OtherDeviceUpdateManager>(
        pldm::utils::DBusHandler::getBus(), this,
        std::vector<sdbusplus::object_path>{});

    updateInProgress = true;
    activation = std::make_unique<Activation>(
        pldm::utils::DBusHandler::getBus(), objPath,
        software::Activation::Activations::Ready, this);
    activationProgress = std::make_unique<ActivationProgress>(
        pldm::utils::DBusHandler::getBus(), objPath);

    try
    {
        stdexec::sync_wait(processPackageData(packageData, packageSize, {}));
        return 0;
    }
    catch (const std::exception& e)
    {
        error("Exception occurred while processing the package: {ERROR}",
              "ERROR", e);
        clearActivationInfo();
        return -1;
    }
}

UpdateManager::UpdateManager(
    Event& event, pldm::requester::Handler<pldm::requester::Request>& handler,
    InstanceIdDb& instanceIdDb, const DescriptorMap& descriptorMap,
    const ComponentInfoMap& componentInfoMap,
    ComponentNameMap& componentNameMap, bool fwDebug,
    RefreshSingleEndpointCallback refreshSingleEndpointCallback,
    const ExpectedComponentIdsByEid& expectedComponentIdsByEid,
    IsEidExcludedCallback isEidExcludedCallback,
    TargetNameCallback targetNameCallback,
    ConfiguredTargetsCallback configuredTargetsCallback,
    StaticEidTargetsCallback staticEidTargetsCallback,
    const DownstreamDescriptorMap& downstreamDescriptorMap,
    const DownstreamComponentInfoMap& downstreamComponentInfoMap,
    const DownstreamDeviceFwInvNameMap& downstreamDeviceNameMap) :
    UpdateManagerBase(event, handler, instanceIdDb, fwDebug), event(event),
    handler(handler), instanceIdDb(instanceIdDb), descriptorMap(descriptorMap),
    componentInfoMap(componentInfoMap), componentNameMap(componentNameMap),
    downstreamDescriptorMap(downstreamDescriptorMap),
    downstreamComponentInfoMap(downstreamComponentInfoMap),
    downstreamDeviceNameMap(downstreamDeviceNameMap),
    expectedComponentIdsByEid(expectedComponentIdsByEid),
    isEidExcludedCallback(std::move(isEidExcludedCallback)),
    targetNameCallback(std::move(targetNameCallback)),
    configuredTargetsCallback(std::move(configuredTargetsCallback)),
    staticEidTargetsCallback(std::move(staticEidTargetsCallback))
#ifdef FW_UPDATE_INOTIFY_ENABLED
    ,
    watch(event.get(), [this](std::string& packageFilePath) {
        return this->processPackage(std::filesystem::path(packageFilePath));
    })
#else
    ,
    updater(
        std::make_unique<Update>(pldm::utils::DBusHandler::getBus(),
                                 "/xyz/openbmc_project/software/pldm", this))
#endif
{
    // Assigned to the inherited member: DeviceUpdater reads it through an
    // UpdateManagerBase*, so a same-named member declared in this class
    // would stay empty there.
    this->refreshSingleEndpointCallback =
        std::move(refreshSingleEndpointCallback);
}

UpdateManager::~UpdateManager() = default;

void UpdateManager::refreshAllowedPreUpdateValidation()
{
#ifndef FW_UPDATE_INOTIFY_ENABLED
    if (!updater)
    {
        return;
    }
    // A known updatable device scope exists when an endpoint has been
    // discovered (descriptorMap) or the MCTP transport config statically
    // declares a (non-excluded) device EID — the same scope
    // processPackageData() gates. Bridge pools are address ranges, not devices,
    // so they count only once discovered.
    std::set<mctp_eid_t> scopeEids;
    {
        auto keys = descriptorMap | std::views::keys;
        scopeEids.insert(keys.begin(), keys.end());
    }
    // One discovered endpoint is enough, so skip the static configuration
    // then: this runs for every configuration and endpoint published at boot.
    if (scopeEids.empty())
    {
        seedRefreshEidsFromStaticConfig(
            scopeEids, false,
            em_config::fetchExcludedInventory().value_or(
                ExcludedInventoryPaths{}));
        eraseExcludedEids(scopeEids);
    }
    bool allowed = !scopeEids.empty() || (configuredTargetsCallback &&
                                          !configuredTargetsCallback().empty());
    updater->allowedPreUpdateValidation(allowed);
#endif
}

std::set<std::string> UpdateManager::namesForEid(
    mctp_eid_t eid,
    const std::map<mctp_eid_t, std::set<std::string>>& staticTargets) const
{
    std::set<std::string> names;
    if (targetNameCallback)
    {
        if (auto name = targetNameCallback(eid); !name.empty())
        {
            names.insert(std::move(name));
        }
    }
    if (auto it = staticTargets.find(eid); it != staticTargets.end())
    {
        names.insert(it->second.begin(), it->second.end());
    }
    return names;
}

std::set<std::string> UpdateManager::findUnansweredTargets(
    const std::set<std::string>& configuredTargets,
    const std::set<mctp_eid_t>& liveEids,
    const std::map<mctp_eid_t, std::set<std::string>>& staticTargets) const
{
    std::set<std::string> unanswered = configuredTargets;
    for (const auto eid : liveEids)
    {
        for (const auto& name : namesForEid(eid, staticTargets))
        {
            unanswered.erase(name);
        }
    }
    return unanswered;
}

void UpdateManager::eraseExcludedEids(std::set<mctp_eid_t>& scopeEids) const
{
    if (!isEidExcludedCallback)
    {
        return;
    }
    std::erase_if(scopeEids, [this](mctp_eid_t scopeEid) {
        return !descriptorMap.contains(scopeEid) &&
               isEidExcludedCallback(scopeEid);
    });
}

std::string UpdateManager::getActivationMethod(
    bitfield16_t compActivationModification)
{
    static std::unordered_map<size_t, std::string> compActivationMethod = {
        {PLDM_ACTIVATION_AUTOMATIC, "Automatic"},
        {PLDM_ACTIVATION_SELF_CONTAINED, "Self-Contained"},
        {PLDM_ACTIVATION_MEDIUM_SPECIFIC_RESET, "Medium-specific reset"},
        {PLDM_ACTIVATION_SYSTEM_REBOOT, "System reboot"},
        {PLDM_ACTIVATION_DC_POWER_CYCLE, "DC power cycle"},
        {PLDM_ACTIVATION_AC_POWER_CYCLE, "AC power cycle"}};

    std::string compActivationMethods{};
    std::bitset<16> activationMethods(compActivationModification.value);

    for (std::size_t idx = 0; idx < activationMethods.size(); idx++)
    {
        if (activationMethods.test(idx) && compActivationMethods.empty() &&
            compActivationMethod.contains(idx))
        {
            compActivationMethods += compActivationMethod[idx];
        }
        else if (activationMethods.test(idx) &&
                 !compActivationMethods.empty() &&
                 compActivationMethod.contains(idx))
        {
            compActivationMethods += " or " + compActivationMethod[idx];
        }
    }

    return compActivationMethods;
}

std::string UpdateManagerBase::getDeviceName(mctp_eid_t eid) const
{
    return std::format("eid:{}", static_cast<unsigned>(eid));
}

std::string UpdateManager::getDeviceName(mctp_eid_t eid) const
{
    if (targetNameCallback)
    {
        if (auto name = targetNameCallback(eid); !name.empty())
        {
            return name;
        }
    }
    return std::format("eid:{}", static_cast<unsigned>(eid));
}

void UpdateManagerBase::reportCommandFailure(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& /*record*/,
    size_t /*compIndex*/, pldm_firmware_update_commands command,
    diagnostics::FailureStage failure, int code, std::string_view bytes)
{
    logCommandDiagnostic(diagnostics::commandFailure(
        command, failure, getDeviceName(eid), code, bytes));
}

void UpdateManager::createMessageRegistry(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex, const std::string& messageID,
    const std::string& resolution,
    const pldm_firmware_update_commands commandType, const uint8_t errorCode)
{
    if (!parser)
    {
        error("Parser is not initialized. Cannot create message registry.");
        return;
    }

    // A dedicated NvidiaUpdate message replaces the legacy entries.
    if (commandType != 0 &&
        getNvidiaCommandMessageDefinition(commandType, errorCode))
    {
        createNvidiaCommandResponseMessage(eid, fwDeviceIDRecord, compIndex,
                                           commandType, errorCode);
        return;
    }

    const auto& compImageInfos = parser->getComponentImageInfos();
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    const auto& comp = compImageInfos[applicableComponents[compIndex]];
    CompIdentifier compIdentifier =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
            comp);
    const auto& compVersion =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompVersionPos)>(
            comp);

    std::string compName;
    if (const auto downstreamName = downstreamUpdateName(eid))
    {
        compName = *downstreamName;
    }
    else if (componentNameMap.contains(eid))
    {
        auto eidSearch = componentNameMap.find(eid);
        const auto& compIdNameInfo = eidSearch->second;
        if (compIdNameInfo.contains(compIdentifier))
        {
            auto compIdSearch = compIdNameInfo.find(compIdentifier);
            compName = compIdSearch->second;
        }
        else
        {
            compName = std::to_string(compIdentifier);
        }
    }
    else
    {
        compName = std::to_string(compIdentifier);
    }

    createLogEntry(messageID, compName, compVersion, resolution);
    if (commandType != 0)
    {
        auto [messageStatus, oemMessageId, oemMessageError,
              oemResolution] = getOemMessage(commandType, errorCode);
        if (messageStatus)
        {
            createMessageRegistryResourceErrors(
                eid, fwDeviceIDRecord, compIndex, oemMessageId, oemMessageError,
                oemResolution);
        }
    }
}

void UpdateManager::createMessageRegistryResourceErrors(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex, const std::string& messageID,
    const std::string& messageError, const std::string& resolution,
    bool overrideSeverity)
{
    if (!parser)
    {
        error(
            "Parser is not initialized. Cannot create message registry for resource errors.");
        return;
    }
    const auto& compImageInfos = parser->getComponentImageInfos();
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    const auto& comp = compImageInfos[applicableComponents[compIndex]];
    CompIdentifier compIdentifier =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
            comp);

    std::string compName;
    if (const auto downstreamName = downstreamUpdateName(eid))
    {
        compName = *downstreamName;
    }
    else if (componentNameMap.contains(eid))
    {
        auto eidSearch = componentNameMap.find(eid);
        const auto& compIdNameInfo = eidSearch->second;
        if (compIdNameInfo.contains(compIdentifier))
        {
            auto compIdSearch = compIdNameInfo.find(compIdentifier);
            compName = compIdSearch->second;
        }
        else
        {
            compName = std::to_string(compIdentifier);
        }
    }
    else
    {
        compName = std::to_string(compIdentifier);
    }

    createLogEntry(messageID, compName, messageError, resolution, "FWUpdate",
                   overrideSeverity);
}

void UpdateManager::publishPackageFailure()
{
    clearFirmwareUpdatePackage();
    publishFinalActivationStatus(software::Activation::Activations::Failed);
}

bool UpdateManager::hasReportableComponent(
    const FirmwareDeviceIDRecord& fwDeviceIDRecord, size_t compIndex,
    const char* context) const
{
    if (!parser)
    {
        error("Parser is not initialized. Cannot report {CONTEXT}.", "CONTEXT",
              context);
        return false;
    }
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    if (compIndex >= applicableComponents.size())
    {
        error("Invalid component index while reporting {CONTEXT}: {INDEX}",
              "CONTEXT", context, "INDEX", compIndex);
        return false;
    }
    return true;
}

std::string UpdateManager::reportedComponentName(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex)
{
    const auto imageIndex =
        std::get<ApplicableComponents>(fwDeviceIDRecord)[compIndex];
    const auto identifier =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
            parser->getComponentImageInfos()[imageIndex]);
    auto name = getComponentName(eid, fwDeviceIDRecord, compIndex);
    if (name.empty())
    {
        name = std::to_string(identifier);
    }
    return name;
}

void UpdateManager::createPassComponentTableResponseMessage(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& record, size_t compIndex,
    uint8_t responseCode)
{
    if (!hasReportableComponent(record, compIndex, "component table response"))
    {
        return;
    }
    const auto component = reportedComponentName(eid, record, compIndex);
    const auto device = getDeviceName(eid);
    auto diagnostic = diagnostics::componentResponse(
        PLDM_PASS_COMPONENT_TABLE, device, component, parser->pkgVersion,
        responseCode);
    logCommandDiagnostic(diagnostic);
}

void UpdateManager::createUpdateComponentResponseMessage(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex, uint8_t compatibilityResponseCode)
{
    const auto definition =
        getUpdateComponentMessageDefinition(compatibilityResponseCode);
    if (!hasReportableComponent(fwDeviceIDRecord, compIndex,
                                "UpdateComponent response"))
    {
        return;
    }

    if (!definition || definition->argumentType ==
                           NvidiaUpdateMessageArgumentType::deviceComponentCode)
    {
        logCommandDiagnostic(diagnostics::componentResponse(
            PLDM_UPDATE_COMPONENT, getDeviceName(eid),
            reportedComponentName(eid, fwDeviceIDRecord, compIndex),
            parser->pkgVersion, compatibilityResponseCode));
        return;
    }
    const auto imageIndex =
        std::get<ApplicableComponents>(fwDeviceIDRecord)[compIndex];
    const auto& component = parser->getComponentImageInfos()[imageIndex];
    const auto& componentVersion =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompVersionPos)>(
            component);
    const auto comparisonStamp = std::get<static_cast<size_t>(
        ComponentImageInfoPos::CompComparisonStampPos)>(component);
    logFirmwareUpdateMessage(
        *definition,
        {.packageVersion = parser->pkgVersion,
         .component = reportedComponentName(eid, fwDeviceIDRecord, compIndex),
         .componentVersion = componentVersion,
         .comparisonStamp = comparisonStamp});
}

void UpdateManager::createNvidiaCommandResponseMessage(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex, pldm_firmware_update_commands commandType,
    uint8_t errorCode)
{
    const auto definition =
        getNvidiaCommandMessageDefinition(commandType, errorCode);
    if (!definition || !hasReportableComponent(fwDeviceIDRecord, compIndex,
                                               "PLDM command response"))
    {
        return;
    }
    const auto imageIndex =
        std::get<ApplicableComponents>(fwDeviceIDRecord)[compIndex];
    const auto& component = parser->getComponentImageInfos()[imageIndex];
    const auto& componentVersion =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompVersionPos)>(
            component);
    logFirmwareUpdateMessage(
        *definition,
        {.packageVersion = parser->pkgVersion,
         .component = reportedComponentName(eid, fwDeviceIDRecord, compIndex),
         .componentVersion = componentVersion,
         .command = firmwareUpdateCommandName(commandType)});
}

void UpdateManager::createFirmwareDownloadTimeoutMessage(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex, uint32_t bytesTransferred, uint32_t componentSize)
{
    const auto definition = getNvidiaUpdateMessageDefinition(
        NvidiaUpdateMessage::firmwareDownloadTimedOut);
    if (!definition)
    {
        createMessageRegistry(eid, fwDeviceIDRecord, compIndex, transferFailed,
                              "", PLDM_REQUEST_FIRMWARE_DATA,
                              PLDM_FWUP_TIME_OUT);
        return;
    }
    if (!hasReportableComponent(fwDeviceIDRecord, compIndex,
                                "firmware download timeout"))
    {
        return;
    }
    logFirmwareUpdateMessage(
        *definition,
        {.component = reportedComponentName(eid, fwDeviceIDRecord, compIndex),
         .bytesTransferred = bytesTransferred,
         .componentSize = componentSize});
}

void UpdateManager::handleDuplicateDescriptorMatch(mctp_eid_t eid)
{
    // Association can be exercised without package metadata. Supplemental
    // reporting must not turn that into a null-parser failure.
    if (!parser)
    {
        return;
    }
    logFirmwareUpdateMessage(
        NvidiaUpdateMessage::firmwarePackageDuplicateDeviceMatch,
        {.packageVersion = parser->pkgVersion, .device = getDeviceName(eid)});
}

std::string UpdateManager::processPackageDataDefer(
    const uint8_t* packageData, size_t packageSize, bool forceUpdateFlag,
    std::vector<sdbusplus::object_path> targets, bool preUpdateValidation)
{
    auto swId = getSwId();
    objPath = swRootPath + swId;
    forceUpdate = forceUpdateFlag;

    // Update pre-update validation applies to whole-system requests only. A
    // targeted request (non-empty Targets) ignores the option and runs the
    // existing best-effort flow unchanged. Note the aggregating BMC strips the
    // routing chassis target before forwarding, so a whole-system request
    // arrives here with an empty Targets list.
    if (preUpdateValidation && !targets.empty())
    {
        info(
            "PreUpdateValidation ignored: pre-update validation is not supported for targeted requests ({COUNT} target(s) specified); running the default best-effort update",
            "COUNT", targets.size());
        preUpdateValidation = false;
    }

    // The device-scope emptiness check (nothing to gate → ignore the
    // option) runs in processPackageData(), where the refresh scope — the live
    // descriptorMap union the static-config seed — is derived.

    this->preUpdateValidation = preUpdateValidation;

    info(
        "Update Parameters: ForceUpdate: {FORCEUPDATE}, PreUpdateValidation: {PRE_UPDATE_VALIDATION}, ApplyTime: {APPLYTIME}",
        "FORCEUPDATE", forceUpdate, "PRE_UPDATE_VALIDATION",
        preUpdateValidation, "APPLYTIME",
        sdbusplus::xyz::openbmc_project::Software::server::convertForMessage(
            requestedApplyTime));

    otherDeviceUpdateManager = std::make_unique<OtherDeviceUpdateManager>(
        pldm::utils::DBusHandler::getBus(), this, targets);

    if (!activation)
    {
        activation = std::make_unique<Activation>(
            pldm::utils::DBusHandler::getBus(), objPath,
            software::Activation::Activations::Ready, this);
        activationProgress = std::make_unique<ActivationProgress>(
            pldm::utils::DBusHandler::getBus(), objPath);
    }

    // If no devices discovered, take no action on the package.
    if (!descriptorMap.size() && !otherDeviceUpdateManager->getValidTargets())
    {
        error("No devices found for firmware update");

        logLegacyFirmwareUpdateServiceError(
            "No Matching Devices",
            "Verify the FW package has devices that are listed in the Redfish FW Inventory");

        publishFinalActivationStatus(software::Activation::Activations::Failed);

        return objPath;
    }

    updateDeferHandler = std::make_unique<sdeventplus::source::Defer>(
        event, [this, packageData, packageSize, targets,
                preUpdateValidation = this->preUpdateValidation](
                   sdeventplus::source::EventBase&) {
            // Start processPackageData coroutine in detached mode
            exec::start_detached(stdexec::on(
                stdexec::inline_scheduler{},
                this->processPackageData(packageData, packageSize, targets,
                                         preUpdateValidation)));
        });

    return objPath;
}

exec::task<void> UpdateManager::processPackageData(
    const uint8_t* packageData, size_t packageSize,
    std::vector<sdbusplus::object_path> targets, bool preUpdateValidation)
{
    startTime = std::chrono::steady_clock::now();
    unavailableTargetEids.clear();
    activePackageData = packageData;
    activePackageSize = packageSize;
    downstreamJobByRecordOffset.clear();
    queuedDeviceUpdaters.clear();
    jobSequenceFailed.clear();
    retiredDeviceUpdaters.clear();

    if (packageData == nullptr)
    {
        error("Package data pointer is null");
        handleInvalidPackageError();
        co_return;
    }

    if (packageSize < sizeof(pldm_package_header_information))
    {
        error(
            "PLDM fw update package length {SIZE} less than the length of the package header information '{PACKAGE_HEADER_INFO_SIZE}'.",
            "SIZE", packageSize, "PACKAGE_HEADER_INFO_SIZE",
            sizeof(pldm_package_header_information));
        handleInvalidPackageError();
        co_return;
    }

    PackageHeaderDiagnostic headerDiagnostic;
    parser = parsePkgHeader(packageData, packageSize, &headerDiagnostic);

    if (parser == nullptr)
    {
        error("Invalid PLDM package header information");
        if (headerDiagnostic.error == PackageHeaderError::checksumMismatch)
        {
            handleHeaderChecksumError(headerDiagnostic.expectedChecksum,
                                      headerDiagnostic.calculatedChecksum);
        }
        else if (headerDiagnostic.error == PackageHeaderError::unavailable)
        {
            handleInvalidPackageError();
        }
        else
        {
            handleInvalidPackageHeaderError();
        }
        parser.reset();
        co_return;
    }
    try
    {
        parser->parse({packageData, packageSize}, packageSize);
    }
    catch (const PackagePayloadChecksumMismatch& e)
    {
        error("Firmware package checksum validation failed");
        handlePayloadChecksumError(e.expectedChecksum, e.calculatedChecksum);
        parser.reset();
        co_return;
    }
    catch (const InternalFailure& e)
    {
        error("Invalid PLDM package header, error - {ERROR}", "ERROR", e);
        handleInvalidPackageMetadataError();
        parser.reset();
        co_return;
    }

    ComponentTargetList compTargetList =
        getComponentTargetList(componentNameMap, targets);

    // Snapshot the user-requested target names along with each one's PLDM EID
    // so logUnupdatedTargets can emit a per-target Critical
    // ResourceErrorsDetected entry at terminal state for any requested target
    // whose image wasn't in the package. Resolution is solely against the
    // live componentNameMap (populated from the configured_by-resolved
    // discovery flow). Names that don't resolve to any PLDM EID (e.g.
    // non-PLDM targets) are intentionally skipped.
    requestedTargets.clear();
    for (const auto& path : targets)
    {
        auto name = extractTargetName(path);
        if (!name.has_value())
        {
            continue;
        }

        std::optional<mctp_eid_t> resolvedEid;
        for (const auto& [eid, compIdNameMap] : componentNameMap)
        {
            bool found = false;
            for (const auto& [compId, compName] : compIdNameMap)
            {
                if (compName == *name)
                {
                    resolvedEid = eid;
                    found = true;
                    break;
                }
            }
            if (found)
            {
                break;
            }
        }

        if (resolvedEid.has_value())
        {
            requestedTargets[*name] = *resolvedEid;
        }
    }

    // Same snapshot for downstream device targets, keyed by (eid,
    // deviceIndex) since a request for one downstream device behind an FDP
    // must not be considered "scheduled" just because a different device
    // behind the same FDP got an update job.
    requestedDownstreamTargets.clear();
    for (const auto& path : targets)
    {
        auto name = extractTargetName(path);
        if (!name.has_value())
        {
            continue;
        }

        for (const auto& [eid, deviceIndexNameMap] : downstreamDeviceNameMap)
        {
            bool found = false;
            for (const auto& [deviceIndex, devName] : deviceIndexNameMap)
            {
                if (devName == *name)
                {
                    requestedDownstreamTargets[*name] = {eid, deviceIndex};
                    found = true;
                    break;
                }
            }
            if (found)
            {
                break;
            }
        }
    }

    // Refresh the COMPLETE set of update-capable endpoints: the union of the
    // live descriptorMap keys (configured_by-resolved discovery) and every
    // statically-configured device EID from the MCTP transport config
    // (StaticEndpointID + bridge pool ranges). Seeding from static config
    // guarantees a device not yet discovered at update time is still refreshed.
    std::set<mctp_eid_t> refreshEidSet;
    {
        auto keys = descriptorMap | std::views::keys;
        refreshEidSet.insert(keys.begin(), keys.end());
    }
    // Matched on the static config itself: isEidExcludedCallback cannot tell
    // for an endpoint that is not discovered. While entity-manager cannot be
    // read the list is unknown, but then no static EID is seeded either.
    const auto excludedInventory =
        em_config::fetchExcludedInventory().value_or(ExcludedInventoryPaths{});
    seedRefreshEidsFromStaticConfig(refreshEidSet, true, excludedInventory);
    std::vector<mctp_eid_t> refreshEids(refreshEidSet.begin(),
                                        refreshEidSet.end());

    // The gate validates the devices known before the refresh: every
    // discovered endpoint plus every StaticEndpointID, minus EIDs excluded
    // from firmware update (an excluded EID is never contacted by the
    // refresh, so it would otherwise always read as unreachable). Bridge pool
    // EIDs are refreshed but not gated until discovered: a pool is an address
    // range, and an unpopulated slot is not an unreachable device.
    std::set<mctp_eid_t> gateEidSet;
    if (preUpdateValidation)
    {
        auto keys = descriptorMap | std::views::keys;
        gateEidSet.insert(keys.begin(), keys.end());
        seedRefreshEidsFromStaticConfig(gateEidSet, false, excludedInventory);
        eraseExcludedEids(gateEidSet);
    }
    std::vector<mctp_eid_t> gateEids(gateEidSet.begin(), gateEidSet.end());

    // Every entity-manager-configured firmware device must also answer,
    // including one no longer on MCTP (recovery mode, powered off, hung
    // management path): its EID is gone from descriptorMap and the static
    // seed, so only the configuration still names it. The names the refresh
    // set already covers are recorded so the gate does not log a second
    // per-device message for them.
    // A statically addressed endpoint also answers through its transport
    // configuration's Name, in case its configured_by association was not
    // republished when it was re-added.
    std::set<std::string> configuredTargets;
    std::set<std::string> refreshedTargets;
    std::map<mctp_eid_t, std::set<std::string>> staticTargets;
    if (preUpdateValidation && configuredTargetsCallback)
    {
        configuredTargets = configuredTargetsCallback();
        if (staticEidTargetsCallback)
        {
            staticTargets = staticEidTargetsCallback();
        }
        for (const auto eid : refreshEids)
        {
            refreshedTargets.merge(namesForEid(eid, staticTargets));
        }
    }
    gateStaticTargets = staticTargets;

    // An empty gate scope (no non-excluded endpoint discovered or statically
    // configured) means there is no known updatable device scope to gate, so
    // ignore the option and run the default best-effort update. This is the
    // develop-branch equivalent of the release check on an empty
    // fw_update_config.json device scope.
    if (preUpdateValidation && gateEids.empty() && configuredTargets.empty())
    {
        info(
            "PreUpdateValidation ignored: no known updatable device scope (no discovered or statically-configured endpoints); running the default best-effort update");
        preUpdateValidation = false;
        this->preUpdateValidation = false;
    }

    if (refreshSingleEndpointCallback && !refreshEids.empty())
    {
        info("Refreshing firmware inventory for {COUNT} endpoints", "COUNT",
             refreshEids.size());

        // A refresh that succeeds but leaves the EID out of descriptorMap is
        // a non-selected duplicate path to a device already reached over its
        // fastest EID (refreshSingleEndpoint's dedup), not a missing device.
        std::set<mctp_eid_t> duplicatePathEids;
        exec::async_scope refreshScope;
        for (const auto& eid : refreshEids)
        {
            // isTarget sets the severity of refresh failures: Critical only
            // for an endpoint named in Targets. A request without Targets is
            // best-effort, so its failures are Informational.
            bool isTarget = compTargetList.contains(eid);
            // State is passed as coroutine parameters (copied into the frame)
            // rather than lambda captures, which would dangle once the
            // temporary lambda is destroyed at the first suspension.
            refreshScope.spawn(
                [](UpdateManager* self, mctp_eid_t eid, bool isTarget,
                   bool preUpdateValidation,
                   std::set<mctp_eid_t>* duplicatePathEids)
                    -> exec::task<void> {
                    auto rc = co_await self->refreshSingleEndpointCallback(
                        eid, isTarget, preUpdateValidation);
                    if (rc == PLDM_SUCCESS &&
                        !self->descriptorMap.contains(eid))
                    {
                        duplicatePathEids->insert(eid);
                    }
                }(this, eid, isTarget, preUpdateValidation, &duplicatePathEids),
                exec::default_task_context<void>(stdexec::inline_scheduler{}));
        }
        co_await refreshScope.on_empty();

        if (!duplicatePathEids.empty())
        {
            std::erase_if(gateEids, [&duplicatePathEids](mctp_eid_t eid) {
                return duplicatePathEids.contains(eid);
            });
        }

        info("Firmware inventory refresh completed");
    }

    recordUnavailableTargetEids(compTargetList);

    const auto& compImageInfos = parser->getComponentImageInfos();
    auto deviceUpdaterInfos = associatePkgToDevices(
        parser->getFwDeviceIDRecords(), descriptorMap, compImageInfos,
        compTargetList, targets, fwDeviceIDRecords, totalNumComponentUpdates);

    // Run the gate before any DeviceUpdater is constructed so a rejected
    // package cannot leave a partially-started transfer.
    std::set<std::string> unansweredTargets;
    if (preUpdateValidation && !configuredTargets.empty())
    {
        auto liveKeys = descriptorMap | std::views::keys;
        unansweredTargets = findUnansweredTargets(
            configuredTargets,
            std::set<mctp_eid_t>(liveKeys.begin(), liveKeys.end()),
            staticTargets);
        // A configured device the refresh never contacted has no
        // per-device message yet; report it the way the refresh path
        // reports an unreachable endpoint.
        for (const auto& name : unansweredTargets)
        {
            if (refreshedTargets.contains(name))
            {
                continue;
            }
            error(
                "PreUpdateValidation: configured firmware device {NAME} has no reachable MCTP endpoint",
                "NAME", name);
            createLogEntry(
                resourceErrorDetected, name,
                "The device is not reachable over MCTP",
                "Retry firmware update operation, if problem persists, follow FW upgrade recovery flow.");
        }
    }

    if (preUpdateValidation &&
        !runPreUpdateValidationGate(gateEids, deviceUpdaterInfos,
                                    unansweredTargets))
    {
        parser.reset();
        co_return;
    }
    DownstreamTargetList downstreamTargetList =
        getDownstreamTargetList(downstreamDeviceNameMap, targets);
    auto downstreamDeviceUpdaterInfos = associatePkgToDownstreamDevices(
        parser->getDownstreamDeviceIDRecords(), downstreamDescriptorMap,
        compImageInfos, downstreamTargetList, targets, fwDeviceIDRecords,
        downstreamJobByRecordOffset, totalNumComponentUpdates);
    deviceUpdaterInfos.insert(deviceUpdaterInfos.end(),
                              downstreamDeviceUpdaterInfos.begin(),
                              downstreamDeviceUpdaterInfos.end());
    deviceUpdaterInfos = sequenceDeviceUpdaterInfos(
        deviceUpdaterInfos, fwDeviceIDRecords, downstreamJobByRecordOffset);

    // Emit per-target ResourceErrorsDetected entries for requested targets
    // whose image isn't in the package BEFORE any update transfer starts.
    // Running this here (rather than at terminal-state) ensures the Critical
    // entries reach bmcweb's loggingMatch ahead of the Activation
    // PropertiesChanged signal that triggers setTaskStatus(), so TaskStatus
    // reflects the Critical severity.
    logUnupdatedTargets(deviceUpdaterInfos);

    info("Total Components: {TOTAL_NUM_COMPONENT_UPDATES}",
         "TOTAL_NUM_COMPONENT_UPDATES", totalNumComponentUpdates);

    for (const auto& deviceUpdaterInfo : deviceUpdaterInfos)
    {
        auto& applicableComponents = std::get<ApplicableComponents>(
            fwDeviceIDRecords[deviceUpdaterInfo.second]);
        std::string compIdentifiers;
        for (const auto& index : applicableComponents)
        {
            const auto& compImageInfo = compImageInfos[index];
            CompIdentifier compIdentifier = std::get<static_cast<size_t>(
                ComponentImageInfoPos::CompIdentifierPos)>(compImageInfo);
            if (compIdentifiers.empty())
            {
                compIdentifiers = std::to_string(compIdentifier);
            }
            else
            {
                compIdentifiers += " " + std::to_string(compIdentifier);
            }
        }
        info("eid={EID}, RecordOffset={RECORDOFFSET}, ComponentIdentifiers"
             "={COMPIDENTIFIERS}",
             "EID", deviceUpdaterInfo.first, "RECORDOFFSET",
             deviceUpdaterInfo.second, "COMPIDENTIFIERS", compIdentifiers);
    }

    // get non-pldm components, add to total component count
    size_t otherDevicesImageCount =
        co_await otherDeviceUpdateManager->extractOtherDevicePkgs(
            parser->getFwDeviceIDRecords(), parser->getComponentImageInfos());
    totalNumComponentUpdates += otherDevicesImageCount;

    // Log if no matching devices found (but don't set activation state -
    // startNonPLDMUpdate() will handle that and create message registry)
    if (!deviceUpdaterInfos.size() && !otherDevicesImageCount)
    {
        error(
            "No matching devices found with the PLDM firmware update package");
    }

    // sequenceDeviceUpdaterInfos() already put each eid's jobs in component
    // image area order. An FD in update mode rejects another update request
    // (DSP0267 §12.1), so only the first startable job's DeviceUpdater is
    // constructed now; the rest are queued
    // and started one at a time as each prior job completes (see
    // createNextDeviceUpdater(), driven from updateDeviceCompletion()).
    std::vector<mctp_eid_t> eids;
    for (const auto& [eid, offset] : deviceUpdaterInfos)
    {
        auto& queue = queuedDeviceUpdaters[eid];
        if (queue.empty())
        {
            eids.push_back(eid);
        }
        queue.push_back(offset);
    }
    for (const auto& eid : eids)
    {
        createNextDeviceUpdater(eid, false);
    }

    if (activation)
    {
        activation->activation(software::Activation::Activations::Activating);
    }
}

void UpdateManager::performSecurityChecksAsync(
    std::function<void(bool)> onComplete,
    [[maybe_unused]] std::function<void(const std::string& errorMsg)> onError)
{
    SecurityCheckType securityCheckType = SecurityCheckType::Disabled;

#ifdef PLDM_PACKAGE_INTEGRITY_CHECK

    securityCheckType = SecurityCheckType::Integrity;
    // Perform integrity check on the firmware package
    packageIntegrityCheckAsync(
        [onComplete](bool integrityCheck) {
            if (integrityCheck)
            {
                info("Firmware package integrity check completed successfully");
                onComplete(true);
            }
            else
            {
                error("Firmware package integrity check failed");
                onComplete(false);
            }
        },
        onError);

#endif

#ifdef PLDM_PACKAGE_VERIFICATION
    securityCheckType = SecurityCheckType::Authentication;
    // Verify the signature of the firmware package
    verifyPackageAsync(
        [onComplete](bool verificationCheck) {
            if (verificationCheck)
            {
                lg2::info(
                    "Firmware package verification completed successfully");
                onComplete(true);
            }
            else
            {
                lg2::error("Firmware package verification failed");
                onComplete(false);
            }
        },
        onError);

#endif

    // Return the overall result of security checks
    if (securityCheckType == SecurityCheckType::Disabled)
    {
        onComplete(true);
    }
}

void UpdateManager::packageIntegrityCheckAsync(
    std::function<void(bool)> onComplete,
    std::function<void(const std::string& errorMsg)> onError)
{
    const auto calcPkgSize = parser->calculatePackageSize();
    std::vector<uint8_t> pkgSignHdrData;

    try
    {
        pkgSignHdrData = PackageSignature::getSignatureHeader(
            updater->getImageData(), updater->getImageSize(), calcPkgSize);
    }
    catch (const InternalFailure& e)
    {
        error("Failed to get signature header.");
        logFirmwareUpdateServiceFailure(
            "Integrity check failed for FW Package",
            "Retry firmware update using a valid package.",
            NvidiaUpdateMessage::signatureHeaderMalformed,
            {.packageVersion = parser->pkgVersion,
             .reason = "signature header size is invalid"});
        onComplete(false);
        return;
    }

    if (pkgSignHdrData.size())
    {
        const auto signatureVersion =
            PackageSignature::getSignatureVersion(pkgSignHdrData);
        try
        {
            packageSignatureParser =
                PackageSignature::createPackageSignatureParser(pkgSignHdrData);
        }
        catch (const InternalFailure& e)
        {
            info("Failed to create signature header parser.");
            logFirmwareUpdateServiceFailure(
                "Unsupported version of package signature",
                "Retry firmware update using a valid package.",
                NvidiaUpdateMessage::signatureHeaderVersionUnsupported,
                {.packageVersion = parser->pkgVersion,
                 .signatureVersion =
                     std::to_string(static_cast<unsigned>(signatureVersion))});
            onComplete(false);
            return;
        }

        try
        {
            packageSignatureParser->parseHeader();
        }
        catch (const InternalFailure& e)
        {
            error("Failed to parse signature header.", "ERROR", e);
            auto reason = packageSignatureParser->getValidationErrorReason();
            if (reason.empty())
            {
                reason = "signature header content is invalid";
            }
            logFirmwareUpdateServiceFailure(
                "Failed to parse FW Package signature header",
                "Retry firmware update using a valid package.",
                NvidiaUpdateMessage::signatureHeaderMalformed,
                {.packageVersion = parser->pkgVersion, .reason = reason});

            onComplete(false);
            return;
        }

        auto sizeOfSignedData =
            packageSignatureParser->calculateSizeOfSignedData(calcPkgSize);
        packageSignatureParser->integrityCheckAsync(
            updater->getImageData(), sizeOfSignedData,
            std::bind_front(&UpdateManager::onPackageIntegrityCheckResult, this,
                            onComplete),
            [this, onError](const std::string& errorMessage) {
                logFirmwareUpdateServiceFailure(
                    "Integrity check failed for FW Package",
                    "Retry firmware update using a valid package.",
                    NvidiaUpdateMessage::packageSignatureIntegrityFailed,
                    {.packageVersion = parser->pkgVersion});
                onError(errorMessage);
            });

        return;
    }
    else
    {
        info("FW package does not contain signature header");
        onComplete(true);
        return;
    }
}

void UpdateManager::onPackageIntegrityCheckResult(
    const std::function<void(bool)>& onComplete, bool integrityCheckResult)
{
    if (integrityCheckResult)
    {
        info("Integrity check successful for FW Package");
        onComplete(true);
        return;
    }
    logFirmwareUpdateServiceFailure(
        "Integrity check failed for FW Package",
        "Retry firmware update using a valid package.",
        NvidiaUpdateMessage::packageSignatureIntegrityFailed,
        {.packageVersion = parser->pkgVersion});
    onComplete(false);
}

void UpdateManager::verifyPackageAsync(
    std::function<void(bool)> onComplete,
    std::function<void(const std::string& errorMsg)> onError)
{
    uintmax_t calcPkgSize = parser->calculatePackageSize();
    std::vector<uint8_t> pkgSignHdrData;

    try
    {
        pkgSignHdrData = PackageSignature::getSignatureHeader(
            updater->getImageData(), updater->getImageSize(), calcPkgSize);
    }
    catch (const InternalFailure& e)
    {
        lg2::error("Failed to get signature header.");
        logFirmwareUpdateServiceFailure(
            "Validating FW Package signature failed",
            "Retry firmware update operation with correctly signed FW package.",
            NvidiaUpdateMessage::signatureHeaderMalformed,
            {.packageVersion = parser->pkgVersion,
             .reason = "signature header size is invalid"});
        onComplete(false);
        return;
    }
    if (pkgSignHdrData.size())
    {
        const auto signatureVersion =
            PackageSignature::getSignatureVersion(pkgSignHdrData);
        try
        {
            packageSignatureParser =
                PackageSignature::createPackageSignatureParser(pkgSignHdrData);
        }
        catch (const InternalFailure& e)
        {
            lg2::error("Failed to create signature header parser.");

            logFirmwareUpdateServiceFailure(
                "Unsupported version of package signature",
                "Retry firmware update operation with correctly signed FW package.",
                NvidiaUpdateMessage::signatureHeaderVersionUnsupported,
                {.packageVersion = parser->pkgVersion,
                 .signatureVersion =
                     std::to_string(static_cast<unsigned>(signatureVersion))});
            onComplete(false);

            return;
        }

        try
        {
            packageSignatureParser->parseHeader();
        }
        catch (const InternalFailure& e)
        {
            lg2::error("Failed to parse signature header.", "ERROR", e);
            auto reason = packageSignatureParser->getValidationErrorReason();
            if (reason.empty())
            {
                reason = "signature header content is invalid";
            }
            logFirmwareUpdateServiceFailure(
                "Failed to parse FW Package signature header",
                "Retry firmware update operation with correctly signed FW package.",
                NvidiaUpdateMessage::signatureHeaderMalformed,
                {.packageVersion = parser->pkgVersion, .reason = reason});

            onComplete(false);
            return;
        }

        uintmax_t sizeOfSignedData =
            packageSignatureParser->calculateSizeOfSignedData(calcPkgSize);

        packageSignatureParser->verifyAsync(
            updater->getImageData(), PLDM_PACKAGE_VERIFICATION_KEY,
            sizeOfSignedData,
            std::bind_front(&UpdateManager::onPackageVerificationResult, this,
                            onComplete),
            [this, onError](const std::string& errorMessage) {
                logFirmwareUpdateServiceFailure(
                    "Validating FW Package signature failed",
                    "Retry firmware update operation with correctly signed FW package.",
                    NvidiaUpdateMessage::packageSignatureVerificationFailed,
                    {.packageVersion = parser->pkgVersion});
                onError(errorMessage);
            });

        return;
    }
    else
    {
#ifdef PLDM_PACKAGE_VERIFICATION_MUST_BE_SIGNED
        logFirmwareUpdateServiceFailure(
            "Package does not contain signature header",
            "Retry firmware update operation with correctly signed FW package.",
            NvidiaUpdateMessage::packageSignatureRequired,
            {.packageVersion = parser->pkgVersion});

        onComplete(false);
#else
        lg2::info("FW package does not contain signature header");
        onComplete(true);
#endif
        return;
    }
}

void UpdateManager::onPackageVerificationResult(
    const std::function<void(bool)>& onComplete, bool verificationCheckResult)
{
    if (verificationCheckResult)
    {
        lg2::info("FW package signature was successfully verified");
        onComplete(true);
        return;
    }
    logFirmwareUpdateServiceFailure(
        "Validating FW Package signature failed",
        "Retry firmware update operation with correctly signed FW package.",
        NvidiaUpdateMessage::packageSignatureVerificationFailed,
        {.packageVersion = parser->pkgVersion});
    onComplete(false);
}

ComponentTargetList UpdateManager::getComponentTargetList(
    const ComponentNameMap& componentNameMap,
    const std::vector<sdbusplus::object_path>& objectPaths)
{
    ComponentTargetList compTargetList{};

    if (!objectPaths.empty())
    {
        auto targets =
            objectPaths | std::views::filter([](std::string path) {
                return path.starts_with("/xyz/openbmc_project/software/");
            }) |
            std::views::transform([](std::string path) {
                return path.substr(path.find_last_of('/') + 1);
            });

        for (const auto& target : targets)
        {
            info("Target={TARGET}", "TARGET", target);
        }

        for (const auto& [eid, componentIdNameMap] : componentNameMap)
        {
            for (const auto& [compIdentifier, compName] : componentIdNameMap)
            {
                if (std::find(targets.begin(), targets.end(), compName) !=
                    targets.end())
                {
                    if (compTargetList.contains(eid))
                    {
                        auto compIdentifiers = compTargetList[eid];
                        compIdentifiers.emplace_back(compIdentifier);
                        compTargetList[eid] = compIdentifiers;
                    }
                    else
                    {
                        compTargetList[eid] = {compIdentifier};
                    }
                }
            }
        }
    }

    return compTargetList;
}

DeviceUpdaterInfos UpdateManager::associatePkgToDevices(
    const FirmwareDeviceIDRecords& inFwDeviceIDRecords,
    const DescriptorMap& descriptorMap,
    const ComponentImageInfos& compImageInfos,
    const ComponentTargetList& compTargetList,
    const std::vector<sdbusplus::object_path>& objectPaths,
    FirmwareDeviceIDRecords& outFwDeviceIDRecords,
    TotalComponentUpdates& totalNumComponentUpdates)
{
    DeviceUpdaterInfos deviceUpdaterInfos;
    // Per DSP0267 the first package record whose descriptors match an FD is
    // selected for that FD; later matches are ignored. Track EIDs that have
    // already been associated so progress accounting (totalNumComponentUpdates)
    // stays consistent with the single DeviceUpdater created per EID.
    std::set<mctp_eid_t> matchedEids;
    std::set<mctp_eid_t> reportedDuplicateEids;
    for (size_t index = 0; index < inFwDeviceIDRecords.size(); ++index)
    {
        const auto& deviceIDDescriptors =
            std::get<Descriptors>(inFwDeviceIDRecords[index]);
        for (const auto& [eid, descriptors] : descriptorMap)
        {
            if (descriptorsMatch(descriptors, deviceIDDescriptors))
            {
                if (!matchedEids.insert(eid).second)
                {
                    bool isTarget =
                        (compTargetList.empty() && objectPaths.empty()) ||
                        compTargetList.contains(eid);
                    if (isTarget)
                    {
                        warning(
                            "Multiple package records match EID={EID}; using first match per spec and ignoring record at index {INDEX}",
                            "EID", eid, "INDEX", index);
                        // Report once per device selected for update,
                        // including any explicit Targets filtering.
                        const auto selected =
                            std::find_if(deviceUpdaterInfos.begin(),
                                         deviceUpdaterInfos.end(),
                                         [eid](const auto& updater) {
                                             return updater.first == eid;
                                         });
                        if (selected != deviceUpdaterInfos.end() &&
                            reportedDuplicateEids.insert(eid).second)
                        {
                            handleDuplicateDescriptorMatch(eid);
                        }
                    }
                    continue;
                }
                if (compTargetList.empty() && objectPaths.empty())
                {
                    outFwDeviceIDRecords.emplace_back(
                        inFwDeviceIDRecords[index]);
                    auto& applicableComponents = std::get<ApplicableComponents>(
                        outFwDeviceIDRecords.back());
                    deviceUpdaterInfos.emplace_back(
                        std::make_pair(eid, outFwDeviceIDRecords.size() - 1));
                    totalNumComponentUpdates += applicableComponents.size();
                }
                else
                {
                    if (compTargetList.contains(eid))
                    {
                        auto compList = compTargetList.at(eid);
                        auto applicableComponents =
                            std::get<ApplicableComponents>(
                                inFwDeviceIDRecords[index]);

                        std::erase_if(applicableComponents, [&](const auto&
                                                                    idx) {
                            const auto& compImageInfo = compImageInfos[idx];
                            CompIdentifier compIdentifier =
                                std::get<static_cast<size_t>(
                                    ComponentImageInfoPos::CompIdentifierPos)>(
                                    compImageInfo);

                            if (std::find(compList.begin(), compList.end(),
                                          compIdentifier) == compList.end())
                            {
                                lg2::info(
                                    "Component {ID} not found in list - skipping",
                                    "ID", compIdentifier);
                                return true; // Remove this component
                            }
                            return false;    // Keep this component
                        });
                        if (applicableComponents.size())
                        {
                            outFwDeviceIDRecords.emplace_back(
                                inFwDeviceIDRecords[index]);
                            std::get<ApplicableComponents>(
                                outFwDeviceIDRecords.back()) =
                                applicableComponents;
                            deviceUpdaterInfos.emplace_back(std::make_pair(
                                eid, outFwDeviceIDRecords.size() - 1));
                            totalNumComponentUpdates +=
                                applicableComponents.size();
                        }
                    }
                }
            }
        }
    }
    return deviceUpdaterInfos;
}

DownstreamTargetList UpdateManager::getDownstreamTargetList(
    const DownstreamDeviceFwInvNameMap& downstreamDeviceNameMap,
    const std::vector<sdbusplus::object_path>& objectPaths)
{
    DownstreamTargetList downstreamTargetList{};

    if (objectPaths.empty())
    {
        return downstreamTargetList;
    }

    auto targets =
        objectPaths | std::views::filter([](std::string path) {
            return path.starts_with("/xyz/openbmc_project/software/");
        }) |
        std::views::transform([](std::string path) {
            return path.substr(path.find_last_of('/') + 1);
        });

    for (const auto& [eid, deviceIndexNameMap] : downstreamDeviceNameMap)
    {
        for (const auto& [deviceIndex, name] : deviceIndexNameMap)
        {
            if (std::find(targets.begin(), targets.end(), name) !=
                targets.end())
            {
                downstreamTargetList[eid].emplace_back(deviceIndex);
            }
        }
    }

    return downstreamTargetList;
}

DeviceUpdaterInfos UpdateManager::associatePkgToDownstreamDevices(
    const DownstreamDeviceIDRecords& downstreamDeviceIDRecords,
    const DownstreamDescriptorMap& downstreamDescriptorMap,
    [[maybe_unused]] const ComponentImageInfos& compImageInfos,
    const DownstreamTargetList& downstreamTargetList,
    const std::vector<sdbusplus::object_path>& objectPaths,
    FirmwareDeviceIDRecords& outFwDeviceIDRecords,
    std::unordered_map<DeviceIDRecordOffset, DownstreamUpdateJob>&
        outDownstreamJobByRecordOffset,
    TotalComponentUpdates& totalNumComponentUpdates)
{
    DeviceUpdaterInfos deviceUpdaterInfos;
    const bool hasTargeting = !objectPaths.empty();

    // First package record whose descriptors match a given downstream
    // device wins, mirroring associatePkgToDevices' "first match per spec"
    // rule but tracked at (eid, deviceIndex) granularity since multiple
    // downstream devices behind the same FDP can be matched independently.
    std::set<std::pair<mctp_eid_t, DownstreamDeviceIndex>> claimedDevices;

    for (size_t index = 0; index < downstreamDeviceIDRecords.size(); ++index)
    {
        const auto& pkgDescriptors =
            std::get<Descriptors>(downstreamDeviceIDRecords[index]);

        for (const auto& [eid, deviceInfo] : downstreamDescriptorMap)
        {
            std::vector<DownstreamDeviceIndex> matchedIndices;
            for (const auto& [deviceIndex, deviceDescriptors] : deviceInfo)
            {
                if (claimedDevices.contains({eid, deviceIndex}))
                {
                    continue;
                }
                if (descriptorsMatch(deviceDescriptors, pkgDescriptors))
                {
                    matchedIndices.push_back(deviceIndex);
                }
            }
            if (matchedIndices.empty())
            {
                continue;
            }

            // A device with no parameter-table entry can't be updated: there
            // is no version/activation-method info to drive the flow.
            auto compInfoSearch = downstreamComponentInfoMap.find(eid);
            std::erase_if(matchedIndices, [&](DownstreamDeviceIndex idx) {
                return compInfoSearch == downstreamComponentInfoMap.end() ||
                       !compInfoSearch->second.contains(idx);
            });
            if (matchedIndices.empty())
            {
                continue;
            }

            if (hasTargeting)
            {
                auto targetSearch = downstreamTargetList.find(eid);
                if (targetSearch == downstreamTargetList.end())
                {
                    continue;
                }
                const auto& targeted = targetSearch->second;
                std::erase_if(matchedIndices, [&](DownstreamDeviceIndex idx) {
                    return std::find(targeted.begin(), targeted.end(), idx) ==
                           targeted.end();
                });
                if (matchedIndices.empty())
                {
                    continue;
                }
            }

            for (const auto& idx : matchedIndices)
            {
                claimedDevices.insert({eid, idx});
            }

            // Group matched devices by identical descriptor sets: a group
            // can share one 0xFF broadcast job only when there is no
            // explicit Redfish targeting. Explicit targeting of more than
            // one device under the same FDP always gets one 0x00 job per
            // device -- a 0xFF broadcast would also hit non-targeted
            // devices that happen to share the same descriptors.
            std::vector<std::vector<DownstreamDeviceIndex>> groups;
            if (hasTargeting)
            {
                for (const auto& idx : matchedIndices)
                {
                    groups.push_back({idx});
                }
            }
            else
            {
                for (const auto& idx : matchedIndices)
                {
                    bool placed = false;
                    for (auto& group : groups)
                    {
                        // Descriptor equality alone isn't enough: job.
                        // deviceIndex (the group's representative) is what
                        // downstreamComponentInfoMap gets looked up with
                        // later (isLiveActivationSupported()), so a group
                        // mixing devices with different parameter-table
                        // entries could apply the wrong device's
                        // version/activation-method capability to the rest
                        // of the group.
                        if (deviceInfo.at(group.front()) ==
                                deviceInfo.at(idx) &&
                            compInfoSearch->second.at(group.front()) ==
                                compInfoSearch->second.at(idx))
                        {
                            group.push_back(idx);
                            placed = true;
                            break;
                        }
                    }
                    if (!placed)
                    {
                        groups.push_back({idx});
                    }
                }
            }

            for (const auto& group : groups)
            {
                DownstreamUpdateJob job;
                job.deviceIndex = group.front();
                job.mode = group.size() > 1
                               ? DownstreamUpdateAddressMode::AllMatchingDevices
                               : DownstreamUpdateAddressMode::SingleDevice;
                job.affectedDeviceIndices = group;
                job.sourceRecordIndex = index;

                // Synthesize a FirmwareDeviceIDRecord for this job: same
                // shape associatePkgToDevices() uses for real FD records, so
                // the rest of the update flow (DeviceUpdater, message
                // registry lookups, ...) doesn't need to know the record
                // came from a DownstreamDeviceIDRecord instead. Downstream
                // records carry no ComponentImageSetVersionString and no
                // FD-style DeviceUpdateOptionFlags (see DSP0267 Table 5 vs
                // Table 4), so those fields are left default.
                outFwDeviceIDRecords.emplace_back(std::make_tuple(
                    DeviceUpdateOptionFlags{},
                    std::get<DownstreamApplicableComponents>(
                        downstreamDeviceIDRecords[index]),
                    ComponentImageSetVersion{}, pkgDescriptors,
                    FirmwareDevicePackageData{
                        std::get<DownstreamPackageData>(
                            downstreamDeviceIDRecords[index])
                            .begin(),
                        std::get<DownstreamPackageData>(
                            downstreamDeviceIDRecords[index])
                            .end()},
                    // The manifest of a downstream record is not kept
                    FirmwareDeviceReferenceManifest{}));
                auto recordOffset = outFwDeviceIDRecords.size() - 1;
                outDownstreamJobByRecordOffset.emplace(recordOffset, job);
                deviceUpdaterInfos.emplace_back(eid, recordOffset);
                totalNumComponentUpdates +=
                    std::get<DownstreamApplicableComponents>(
                        downstreamDeviceIDRecords[index])
                        .size();
            }
        }
    }
    return deviceUpdaterInfos;
}

DeviceUpdaterInfos UpdateManager::sequenceDeviceUpdaterInfos(
    const DeviceUpdaterInfos& deviceUpdaterInfos,
    FirmwareDeviceIDRecords& records,
    std::unordered_map<DeviceIDRecordOffset, DownstreamUpdateJob>&
        jobByRecordOffset)
{
    // An FD record sorts ahead of every downstream record; downstream
    // records sort by their index in the package.
    constexpr size_t fdRecordKey = 0;

    std::vector<mctp_eid_t> eidOrder;
    std::unordered_map<mctp_eid_t,
                       std::map<size_t, std::vector<DeviceIDRecordOffset>>>
        jobsByEidAndRecord;
    for (const auto& [eid, offset] : deviceUpdaterInfos)
    {
        auto jobIt = jobByRecordOffset.find(offset);
        size_t recordKey = jobIt == jobByRecordOffset.end()
                               ? fdRecordKey
                               : jobIt->second.sourceRecordIndex + 1;
        if (!jobsByEidAndRecord.contains(eid))
        {
            eidOrder.push_back(eid);
        }
        jobsByEidAndRecord[eid][recordKey].push_back(offset);
    }

    DeviceUpdaterInfos sequenced;
    for (const auto& eid : eidOrder)
    {
        const auto& jobsByRecord = jobsByEidAndRecord.at(eid);

        // Every (component image index, record) pair, in component image
        // area order; each maximal run of one record's components is one
        // update session, so another record's components in between split
        // it.
        std::vector<std::pair<size_t, size_t>> entries;
        for (const auto& [recordKey, offsets] : jobsByRecord)
        {
            for (const auto& compImageIndex :
                 std::get<ApplicableComponents>(records[offsets.front()]))
            {
                entries.emplace_back(compImageIndex, recordKey);
            }
        }
        std::sort(entries.begin(), entries.end());

        std::vector<std::pair<size_t, ApplicableComponents>> runs;
        for (const auto& [compImageIndex, recordKey] : entries)
        {
            if (runs.empty() || runs.back().first != recordKey)
            {
                runs.emplace_back(recordKey, ApplicableComponents{});
            }
            runs.back().second.push_back(compImageIndex);
        }

        for (const auto& [recordKey, runComponents] : runs)
        {
            for (const auto& offset : jobsByRecord.at(recordKey))
            {
                if (runComponents ==
                    std::get<ApplicableComponents>(records[offset]))
                {
                    sequenced.emplace_back(eid, offset);
                    continue;
                }

                auto segment = records[offset];
                std::get<ApplicableComponents>(segment) = runComponents;
                records.emplace_back(std::move(segment));
                auto segmentOffset = records.size() - 1;
                if (auto jobIt = jobByRecordOffset.find(offset);
                    jobIt != jobByRecordOffset.end())
                {
                    auto job = jobIt->second;
                    jobByRecordOffset.emplace(segmentOffset, std::move(job));
                }
                sequenced.emplace_back(eid, segmentOffset);
            }
        }
    }
    return sequenced;
}

void UpdateManager::recordUnavailableTargetEids(
    const ComponentTargetList& compTargetList)
{
    for (const auto& [eid, _] : compTargetList)
    {
        if (!descriptorMap.contains(eid))
        {
            unavailableTargetEids.emplace(eid);
        }
    }
}

void UpdateManager::logUnupdatedTargets(
    const DeviceUpdaterInfos& deviceUpdaterInfos)
{
    if (requestedTargets.empty() && requestedDownstreamTargets.empty())
    {
        return;
    }

    std::unordered_set<mctp_eid_t> scheduledDirectEids;
    std::set<std::pair<mctp_eid_t, DownstreamDeviceIndex>>
        scheduledDownstreamDevices;
    scheduledDirectEids.reserve(deviceUpdaterInfos.size());
    for (const auto& [eid, offset] : deviceUpdaterInfos)
    {
        auto jobIt = downstreamJobByRecordOffset.find(offset);
        if (jobIt != downstreamJobByRecordOffset.end())
        {
            for (const auto& idx : jobIt->second.affectedDeviceIndices)
            {
                scheduledDownstreamDevices.insert({eid, idx});
            }
        }
        else
        {
            scheduledDirectEids.insert(eid);
        }
    }

    for (const auto& [name, eid] : requestedTargets)
    {
        if (scheduledDirectEids.contains(eid))
        {
            continue;
        }
        if (!descriptorMap.contains(eid))
        {
            logFailureOnce(
                name, "Target endpoint is unreachable",
                "Verify the target endpoint is powered on and responsive, then retry the update.",
                NvidiaUpdateMessage::requestedTargetUnavailableForUpdate,
                {.target = name});
            continue;
        }
        logFailureOnce(
            name,
            "No matching firmware image in package for the requested target",
            "Verify the firmware package contains a matching image for the specified target and retry the update.",
            NvidiaUpdateMessage::requestedTargetNotSupportedByPackage,
            {.packageVersion = parser ? parser->pkgVersion : "unknown",
             .target = name});
    }
    requestedTargets.clear();

    for (const auto& [name, eidIndex] : requestedDownstreamTargets)
    {
        const auto& [eid, deviceIndex] = eidIndex;
        if (scheduledDownstreamDevices.contains({eid, deviceIndex}))
        {
            continue;
        }
        if (!descriptorMap.contains(eid))
        {
            logFailureOnce(
                name, "Target endpoint is unreachable",
                "Verify the target endpoint is powered on and responsive, then retry the update.",
                NvidiaUpdateMessage::requestedTargetUnavailableForUpdate,
                {.target = name});
            continue;
        }
        logFailureOnce(
            name,
            "No matching firmware image in package for the requested target",
            "Verify the firmware package contains a matching image for the specified target and retry the update.",
            NvidiaUpdateMessage::requestedTargetNotSupportedByPackage,
            {.packageVersion = parser ? parser->pkgVersion : "unknown",
             .target = name});
    }
    requestedDownstreamTargets.clear();
}

bool UpdateManager::createNextDeviceUpdater(mctp_eid_t eid,
                                            bool failSkippedJobs)
{
    const auto& compImageInfos = parser->getComponentImageInfos();
    static const ComponentInfo emptyComponentInfo{};

    auto queuedSearch = queuedDeviceUpdaters.find(eid);
    while (queuedSearch != queuedDeviceUpdaters.end())
    {
        auto recordOffset = queuedSearch->second.front();
        queuedSearch->second.pop_front();
        if (queuedSearch->second.empty())
        {
            queuedDeviceUpdaters.erase(queuedSearch);
        }

        const auto& fwDeviceIDRecord = fwDeviceIDRecords[recordOffset];
        auto jobIt = downstreamJobByRecordOffset.find(recordOffset);
        const bool isDownstream = jobIt != downstreamJobByRecordOffset.end();

        const ComponentInfo* compInfo = &emptyComponentInfo;
        auto compInfoSearch = componentInfoMap.find(eid);
        if (compInfoSearch != componentInfoMap.end())
        {
            compInfo = &compInfoSearch->second;
        }
        else if (!isDownstream)
        {
            // The direct-FD path requires real component info for this eid;
            // nothing to update without it. A downstream update's FDP may
            // legitimately have zero components of its own and still proxy
            // downstream device updates.
            if (failSkippedJobs)
            {
                jobSequenceFailed[eid] = true;
                const auto numComponents =
                    std::get<ApplicableComponents>(fwDeviceIDRecord).size();
                for (size_t i = 0; i < numComponents; ++i)
                {
                    markComponentUpdateCompleted();
                }
            }
            queuedSearch = queuedDeviceUpdaters.find(eid);
            continue;
        }

        ComponentIdNameMap compIdNameInfo{};
        auto compIdNameInfoSearch = componentNameMap.find(eid);
        if (compIdNameInfoSearch != componentNameMap.end())
        {
            compIdNameInfo = compIdNameInfoSearch->second;
        }

        std::optional<DownstreamUpdateJob> downstreamJob;
        const DownstreamComponentInfo* downstreamCompInfo = nullptr;
        if (isDownstream)
        {
            downstreamJob = jobIt->second;
            auto downstreamSearch = downstreamComponentInfoMap.find(eid);
            if (downstreamSearch != downstreamComponentInfoMap.end())
            {
                downstreamCompInfo = &downstreamSearch->second;
            }
        }

        // The previous job's DeviceUpdater is still on the call stack when it
        // reports completion and keeps running afterwards, so it must outlive
        // the replacement below.
        auto previous = deviceUpdaterMap.find(eid);
        if (previous != deviceUpdaterMap.end())
        {
            retiredDeviceUpdaters.push_back(std::move(previous->second));
        }

        deviceUpdaterMap[eid] = std::make_unique<DeviceUpdater>(
            eid, activePackageData, activePackageSize, fwDeviceIDRecord,
            compImageInfos, *compInfo, compIdNameInfo, maxTransferSize, this,
            downstreamJob, downstreamCompInfo);
        return true;
    }
    return false;
}

bool UpdateManager::advanceJobSequence(
    mctp_eid_t eid, bool status, std::vector<std::string>& successCompNames)
{
    if (!queuedDeviceUpdaters.contains(eid) ||
        !createNextDeviceUpdater(eid, true))
    {
        return false;
    }

    // This job's own progress tick: updateDeviceCompletion() would normally
    // account for it, but the early return for a still-queued sequence skips
    // that call entirely.
    markComponentUpdateCompleted();

    if (!status)
    {
        jobSequenceFailed[eid] = true;
    }
    appendListCompNames(successCompNames);

    const auto& deviceUpdater = deviceUpdaterMap.at(eid);
    const auto& fwDeviceIDRecord = deviceUpdater->fwDeviceIDRecord;
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    for (size_t compIndex = 0; compIndex < applicableComponents.size();
         compIndex++)
    {
        createMessageRegistry(eid, fwDeviceIDRecord, compIndex,
                              targetDetermined);
    }
    deviceUpdater->startFwUpdateFlow();
    return true;
}

bool UpdateManager::runPreUpdateValidationGate(
    const std::vector<mctp_eid_t>& configEids,
    const DeviceUpdaterInfos& deviceUpdaterInfos,
    const std::set<std::string>& unansweredTargets)
{
    const std::set<mctp_eid_t> uniqueConfigEids(configEids.begin(),
                                                configEids.end());
    std::set<std::string> noMatchingImageNames{};

    // Readiness == descriptorMap membership after the pre-update refresh.
    // Unreachable devices are keyed by device name where one resolves, so a
    // device counted both through its static EID and as an unanswered
    // configured target is counted once.
    std::set<std::string> unreachableDevices = unansweredTargets;
    for (const auto eid : uniqueConfigEids)
    {
        if (descriptorMap.contains(eid))
        {
            continue;
        }
        auto names = namesForEid(eid, gateStaticTargets);
        if (names.empty())
        {
            names.insert("EID " + std::to_string(static_cast<unsigned>(eid)));
        }
        unreachableDevices.merge(names);
    }
    const size_t unreachableDeviceCount = unreachableDevices.size();

    // Index package coverage by EID. Non-PLDM (item-updater) components are
    // outside the gate.
    std::set<mctp_eid_t> packageCoveredEids{};
    std::unordered_map<mctp_eid_t, std::set<CompIdentifier>>
        packageComponentIds{};
    // processPackageData() returns early when the package fails to parse, so
    // the parser is always valid here.
    const ComponentImageInfos& componentImageInfos =
        parser->getComponentImageInfos();
    for (const auto& [eid, recordOffset] : deviceUpdaterInfos)
    {
        if (recordOffset >= fwDeviceIDRecords.size())
        {
            continue;
        }
        const auto& components =
            std::get<ApplicableComponents>(fwDeviceIDRecords[recordOffset]);
        if (components.empty())
        {
            continue;
        }
        packageCoveredEids.insert(eid);
        for (const auto componentIndex : components)
        {
            if (componentIndex >= componentImageInfos.size())
            {
                continue;
            }
            packageComponentIds[eid].insert(
                std::get<static_cast<size_t>(
                    ComponentImageInfoPos::CompIdentifierPos)>(
                    componentImageInfos[componentIndex]));
        }
    }

    // Every reachable configured EID must be covered by the package.
    for (const auto eid : uniqueConfigEids)
    {
        if (!descriptorMap.contains(eid))
        {
            continue;
        }
        const auto expected = expectedComponentIdsByEid.find(eid);
        if (expected != expectedComponentIdsByEid.end() &&
            !expected->second.empty())
        {
            const auto& packagedIds = packageComponentIds[eid];
            for (const auto& [name, expectedIds] : expected->second)
            {
                bool covered = false;
                for (const auto componentId : expectedIds)
                {
                    if (packagedIds.contains(componentId))
                    {
                        covered = true;
                        break;
                    }
                }
                if (!covered)
                {
                    noMatchingImageNames.insert(name);
                }
            }
            continue;
        }
        // Without component metadata, any record with a real image covers
        // the EID.
        if (packageCoveredEids.contains(eid))
        {
            continue;
        }
        // Name the coverage gap the way the rest of UpdateManager names
        // devices: by the (EM-derived) componentNameMap entry, falling back
        // to the EID when discovery/EM provided no name.
        if (auto it = componentNameMap.find(eid);
            it != componentNameMap.end() && !it->second.empty())
        {
            noMatchingImageNames.insert(it->second.begin()->second);
        }
        else
        {
            noMatchingImageNames.insert(
                "EID " + std::to_string(static_cast<unsigned>(eid)));
        }
    }

    if (unreachableDeviceCount == 0 && noMatchingImageNames.empty())
    {
        return true;
    }

    error(
        "PreUpdateValidation update rejected: {UNREACHABLE} device(s) unreachable, {UNCOVERED} component(s) with no image in the package; no firmware transferred",
        "UNREACHABLE", unreachableDeviceCount, "UNCOVERED",
        noMatchingImageNames.size());

    // Only coverage gaps get the gate-specific message; unavailable devices
    // were already logged at Critical by the refresh path.
    for (const auto& name : noMatchingImageNames)
    {
        createLogEntry(firmwarePackageComponentImageMissing, name, "", "");
    }

    clearFirmwareUpdatePackage();

    createLogEntry(preUpdateValidationFailed, "", "", "");
    publishFinalActivationStatus(software::Activation::Activations::Failed);
    return false;
}

void UpdateManager::appendListCompNames(
    const std::vector<std::string>& compNames)
{
    for (const auto& compName : compNames)
    {
        if (!listCompNames.empty())
        {
            listCompNames += " ";
        }
        listCompNames += compName;
    }
}

void UpdateManager::updateDeviceCompletion(
    mctp_eid_t eid, bool status, std::vector<std::string> successCompNames)
{
    if (advanceJobSequence(eid, status, successCompNames))
    {
        return;
    }

    // Fold in the outcome of any earlier jobs already run for this eid's
    // update sequence, so a single failure anywhere in the sequence still
    // marks the eid failed even though its last job succeeded.
    auto failedSearch = jobSequenceFailed.find(eid);
    if (failedSearch != jobSequenceFailed.end())
    {
        status = status && !failedSearch->second;
        jobSequenceFailed.erase(failedSearch);
    }

    const auto [it, inserted] = deviceUpdateCompletionMap.emplace(eid, status);
    if (!inserted)
    {
        warning(
            "Ignoring duplicate device completion update for EID={EID}, existing status={STATUS}",
            "EID", eid, "STATUS", it->second);
        return;
    }

    appendListCompNames(successCompNames);

    markComponentUpdateCompleted();
    /* Update package completion */
    updatePackageCompletion();
    return;
}

Response UpdateManager::handleRequest(mctp_eid_t eid, uint8_t command,
                                      const pldm_msg* request, size_t reqMsgLen)
{
    Response response(sizeof(pldm_msg), 0);
    if (deviceUpdaterMap.contains(eid))
    {
        auto search = deviceUpdaterMap.find(eid);
        if (command == PLDM_REQUEST_FIRMWARE_DATA)
        {
            return search->second->requestFwData(request, reqMsgLen);
        }
        else if (command == PLDM_TRANSFER_COMPLETE)
        {
            return search->second->transferComplete(request, reqMsgLen);
        }
        else if (command == PLDM_VERIFY_COMPLETE)
        {
            return search->second->verifyComplete(request, reqMsgLen);
        }
        else if (command == PLDM_APPLY_COMPLETE)
        {
            return search->second->applyComplete(request, reqMsgLen);
        }
        else
        {
            auto ptr = new (response.data()) pldm_msg;
            auto rc = encode_cc_only_resp(
                request->hdr.instance_id, request->hdr.type,
                request->hdr.command, PLDM_ERROR_INVALID_DATA, ptr);
            assert(rc == PLDM_SUCCESS);
        }
    }
    else
    {
        error(
            "RequestFirmwareData reported PLDM_FWUP_COMMAND_NOT_EXPECTED, eid={EID}",
            "EID", eid);
        auto ptr = new (response.data()) pldm_msg;
        auto rc = encode_cc_only_resp(request->hdr.instance_id,
                                      request->hdr.type, +request->hdr.command,
                                      PLDM_FWUP_COMMAND_NOT_EXPECTED, ptr);
        assert(rc == PLDM_SUCCESS);
    }

    return response;
}

void UpdateManager::onResponseSendComplete(mctp_eid_t eid, bool success)
{
    if (deviceUpdaterMap.contains(eid))
    {
        deviceUpdaterMap[eid]->onResponseSendComplete(success);
    }
}

software::Activation::Activations UpdateManager::activatePackage()
{
    namespace software = sdbusplus::xyz::openbmc_project::Software::server;

    const uint64_t effectiveSec = computeEffectiveTimeoutSec();
    constexpr uint64_t intervalSec =
        static_cast<uint64_t>(PROGRESS_UPDATE_INTERVAL) * 60;
    const uint64_t rawTicks = std::max<uint64_t>(1, effectiveSec / intervalSec);
    constexpr uint64_t maxTicks = std::numeric_limits<uint8_t>::max();
    const uint64_t clampedTicks = std::min(rawTicks, maxTicks);
    totalInterval = static_cast<uint8_t>(clampedTicks);
    info(
        "Firmware Update timeout set to {SEC}s ({TICKS} ticks of {INT}s){CLAMPED}",
        "SEC", effectiveSec, "TICKS", static_cast<unsigned>(totalInterval),
        "INT", intervalSec, "CLAMPED", rawTicks > maxTicks ? " [clamped]" : "");

    createProgressUpdateTimer();
    progressTimer->start(std::chrono::minutes(PROGRESS_UPDATE_INTERVAL), true);
    activationBlocksTransition = std::make_unique<ActivationBlocksTransition>(
        pldm::utils::DBusHandler::getBus(), objPath);
#ifdef DEBUG_TOKEN
    debugToken =
        std::make_unique<DebugToken>(pldm::utils::DBusHandler::getBus(), this);
    debugToken->startTokenUpdate(
        parser->getFwDeviceIDRecords(), parser->getComponentImageInfos(),
        updater->getImageFd(), *otherDeviceUpdateManager);
    return software::Activation::Activations::Activating;
#endif
    startPLDMUpdate();
    auto nonPLDMState = startNonPLDMUpdate();
    if (nonPLDMState == software::Activation::Activations::Failed ||
        nonPLDMState == software::Activation::Activations::Active)
    {
        return nonPLDMState;
    }
    return software::Activation::Activations::Activating;
}

void UpdateManager::startPLDMUpdate()
{
    for (const auto& [eid, deviceUpdaterPtr] : deviceUpdaterMap)
    {
        const auto& applicableComponents =
            std::get<ApplicableComponents>(deviceUpdaterPtr->fwDeviceIDRecord);
        for (size_t compIndex = 0; compIndex < applicableComponents.size();
             compIndex++)
        {
            createMessageRegistry(eid, deviceUpdaterPtr->fwDeviceIDRecord,
                                  compIndex, targetDetermined);
        }
        deviceUpdaterPtr->startFwUpdateFlow();
    }
}

software::Activation::Activations UpdateManager::startNonPLDMUpdate()
{
    // In case no device found set activation stage to active to complete
    // task.
    if ((deviceUpdaterMap.size() == 0) &&
        (otherDeviceUpdateManager->getNumberOfProcessedImages() == 0))
    {
        info("Nothing to activate, Setting Activations state to Active!");
        if (activationProgress == nullptr)
        {
            activationProgress = std::make_unique<ActivationProgress>(
                pldm::utils::DBusHandler::getBus(), objPath);
        }
        progressTimer->stop();
        progressTimer.reset();
#ifdef OEM_NVIDIA
        if (debugToken && debugToken->isDebugTokenComponentPresent() &&
            parser->getComponentImageInfos().size() == 1)
        {
            activationBlocksTransition.reset();
            clearFirmwareUpdatePackage();
            return software::Activation::Activations::Active;
        }
#endif
        if (parser)
        {
            logFirmwareUpdateServiceFailure(
                "No Matching Devices",
                "Verify the FW package has devices that are listed in the Redfish FW Inventory",
                NvidiaUpdateMessage::firmwarePackageNoMatchingDevices,
                {.packageVersion = parser->pkgVersion});
        }
        else
        {
            logLegacyFirmwareUpdateServiceError(
                "No Matching Devices",
                "Verify the FW package has devices that are listed in the Redfish FW Inventory");
        }
        activationBlocksTransition.reset();
        clearFirmwareUpdatePackage();
        return software::Activation::Activations::Failed;
    }
    otherDeviceUpdateManager->activate(updater->getImageFd());
    return software::Activation::Activations::Activating;
}

void UpdateManager::clearActivationInfo()
{
    updateInProgress = false;
    activation.reset();
    activationProgress.reset();
    activationBlocksTransition.reset();
    objPath.clear();
    fwDeviceIDRecords.clear();
    deviceUpdaterMap.clear();
    retiredDeviceUpdaters.clear();
    queuedDeviceUpdaters.clear();
    deviceUpdateCompletionMap.clear();
    unavailableTargetEids.clear();
    parser.reset();
    clearFirmwareUpdatePackage();
    totalNumComponentUpdates = 0;
    compUpdateCompletedCount = 0;
    otherDeviceUpdateManager.reset();
    otherDeviceCompleted.clear();
    listCompNames.clear();
    preUpdateValidation = false;
    if (progressTimer)
    {
        progressTimer->stop();
    }
    progressTimer.reset();
}

void UpdateManager::updatePackageCompletion()
{
    namespace software = sdbusplus::xyz::openbmc_project::Software::server;
    auto pldmState = checkUpdateCompletionMap(deviceUpdaterMap.size(),
                                              deviceUpdateCompletionMap);
    auto otherState = checkUpdateCompletionMap(
        otherDeviceUpdateManager
            ? otherDeviceUpdateManager->getNumberOfProcessedImages()
            : 0,
        otherDeviceCompleted);

    if ((pldmState != software::Activation::Activations::Activating) &&
        (otherState != software::Activation::Activations::Activating))
    {
        // If atleast one component(PLDM or non-PLDM) succeeded, log
        // Update.1.0.AwaitToActivate to the Default namespace as summary with
        // the list of components updated.
        if (!listCompNames.empty())
        {
            createLogEntry(
                awaitToActivate, listCompNames, parser->pkgVersion,
                "Perform the requested action to advance the update operation.",
                "");
        }

        // No pldm device updater ran and no Item Updater accepted a requested
        // target, so the request selected nothing in the package.
        const bool noMatchingDevices =
            deviceUpdaterMap.empty() && otherDeviceUpdateManager &&
            (otherState != software::Activation::Activations::Failed) &&
            otherDeviceUpdateManager->noTargetedUpdateStarted();
        if (noMatchingDevices)
        {
            logFirmwareUpdateServiceFailure(
                "No Matching Devices",
                "Verify the FW package has devices that are listed in the Redfish FW Inventory",
                NvidiaUpdateMessage::firmwarePackageNoMatchingDevices,
                {.packageVersion = parser->pkgVersion});
        }

        const auto finalState =
            ((pldmState == software::Activation::Activations::Failed) ||
             !unavailableTargetEids.empty() || noMatchingDevices ||
             (otherState == software::Activation::Activations::Failed))
                ? software::Activation::Activations::Failed
                : software::Activation::Activations::Active;

        publishFinalActivationStatus(finalState, [this]() {
            auto endTime = std::chrono::steady_clock::now();
            info("Firmware update time: {UPDATE_TIME} ms", "UPDATE_TIME",
                 std::chrono::duration<double, std::milli>(endTime - startTime)
                     .count());
            activationBlocksTransition.reset();
            clearFirmwareUpdatePackage();
        });
    }
}

void UpdateManager::markComponentUpdateCompleted()
{
    compUpdateCompletedCount++;
    if (compUpdateCompletedCount == totalNumComponentUpdates)
    {
        if (progressTimer)
        {
            progressTimer->stop();
            progressTimer.reset();
        }
    }
}

void UpdateManager::updateOtherDeviceCompletion(
    std::string uuid, bool status, const ComponentName& successCompName)
{
    /* update completion status map */
    if (otherDeviceCompleted.find(uuid) == otherDeviceCompleted.end())
    {
        otherDeviceCompleted.emplace(uuid, status);

        if (status && !successCompName.empty())
        {
            if (listCompNames.empty())
            {
                listCompNames += successCompName;
            }
            else
            {
                listCompNames += " " + successCompName;
            }
        }
        markComponentUpdateCompleted();
        updatePackageCompletion();
    }
}

void UpdateManager::resetActivationBlocksTransition()
{
    activationBlocksTransition.reset();
}

void UpdateManager::clearFirmwareUpdatePackage()
{
    if (updater)
    {
        updater->clearImageData();
    }
    packageMmapFile.unmap();
}

void UpdateManager::publishFinalActivationStatus(
    software::Activation::Activations state, std::function<void()> onPublished)
{
    // phosphor-log-manager emits InterfacesAdded for an entry from inside its
    // Create handler, so a reply from that service proves every Create already
    // queued on this connection has reached a subscriber. Ping it on the
    // connection createLogEntry() uses and publish from the reply. The wait is
    // capped so that an unresponsive logging service cannot withhold the result
    // of the update.
    constexpr uint64_t logFlushTimeoutUsec =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::seconds(5))
            .count();

    auto& asioConnection = pldm::fw_update::detail::getAsioConnection();
    asioConnection->async_method_call_timed(
        [this, state,
         onPublished = std::move(onPublished)](boost::system::error_code ec) {
            if (ec)
            {
                const auto stateName = sdbusplus::xyz::openbmc_project::
                    Software::server::convertForMessage(state);
                error(
                    "Failed to flush firmware update log entries, publishing {ACTIVATION_STATE} anyway: {ERROR_MESSAGE}",
                    "ACTIVATION_STATE",
                    stateName.substr(stateName.rfind('.') + 1), "ERROR_MESSAGE",
                    ec.message());
            }
            if (activationProgress)
            {
                activationProgress->progress(100);
            }
            if (activation)
            {
                activation->activation(state);
            }
            else
            {
                activation = std::make_unique<Activation>(
                    pldm::utils::DBusHandler::getBus(), objPath, state, this);
            }
            if (onPublished)
            {
                onPublished();
            }
        },
        "xyz.openbmc_project.Logging", "/xyz/openbmc_project/logging",
        "org.freedesktop.DBus.Peer", "Ping", logFlushTimeoutUsec);
}

void UpdateManager::resetActivationState()
{
    clearExistingActivation();
}

void UpdateManager::clearExistingActivation()
{
    if (activation)
    {
        if (activation->activation() ==
            software::Activation::Activations::Activating)
        {
            error(
                "Activation of package already in progress, clearing the current activation");
        }
        clearActivationInfo();
    }
}

std::optional<SoftwareName> UpdateManager::downstreamJobName(
    mctp_eid_t eid, const std::vector<DownstreamDeviceIndex>& indices) const
{
    const auto devices = downstreamDeviceNameMap.find(eid);
    if (indices.empty() || devices == downstreamDeviceNameMap.end())
    {
        return std::nullopt;
    }
    SoftwareName names;
    for (const auto index : indices)
    {
        const auto device = devices->second.find(index);
        if (device == devices->second.end())
        {
            return std::nullopt;
        }
        names += names.empty() ? "" : " ";
        names += device->second;
    }
    return names;
}

std::optional<SoftwareName> UpdateManager::downstreamUpdateName(
    mctp_eid_t eid) const
{
    const auto updater = deviceUpdaterMap.find(eid);
    if (updater == deviceUpdaterMap.end() || !updater->second ||
        !updater->second->isDownstreamUpdate())
    {
        return std::nullopt;
    }
    return downstreamJobName(
        eid, updater->second->getDownstreamJob().affectedDeviceIndices);
}

ComponentName UpdateManager::getComponentName(
    mctp_eid_t eid, const FirmwareDeviceIDRecord& fwDeviceIDRecord,
    size_t compIndex)
{
    if (const auto downstreamName = downstreamUpdateName(eid))
    {
        return *downstreamName;
    }
    if (!parser)
    {
        return {};
    }
    const auto& compImageInfos = parser->getComponentImageInfos();
    const auto& applicableComponents =
        std::get<ApplicableComponents>(fwDeviceIDRecord);
    if (compIndex >= applicableComponents.size() ||
        applicableComponents[compIndex] >= compImageInfos.size())
    {
        return {};
    }
    const auto& comp = compImageInfos[applicableComponents[compIndex]];
    CompIdentifier compIdentifier =
        std::get<static_cast<size_t>(ComponentImageInfoPos::CompIdentifierPos)>(
            comp);
    std::string compName{};
    if (componentNameMap.contains(eid))
    {
        auto eidSearch = componentNameMap.find(eid);
        const auto& compIdNameInfo = eidSearch->second;
        if (compIdNameInfo.contains(compIdentifier))
        {
            auto compIdSearch = compIdNameInfo.find(compIdentifier);
            compName = compIdSearch->second;
        }
    }
    return compName;
}

uint64_t UpdateManager::computeEffectiveTimeoutSec() const
{
    const uint64_t defaultSec =
        static_cast<uint64_t>(FIRMWARE_UPDATE_TIME) * 60;
    if (otherDeviceUpdateManager)
    {
        return std::max(
            defaultSec,
            otherDeviceUpdateManager->getMaxItemUpdaterTimeoutSec());
    }
    return defaultSec;
}

void UpdateManager::createProgressUpdateTimer()
{
    updateInterval = 0;
    progressTimer = std::make_unique<sdbusplus::Timer>([this]() {
        updateInterval += 1;
        // Cancel in-progress updates when firmware update time is reached
        // percent update should always be less than 100 when task is
        // aborted/cancelled. Setting to 100 percent will cause redfish task
        // service to show running and 100 percent
        if (updateInterval == totalInterval)
        {
            error("Firmware update timeout - cancelling in-progress updates");
            progressTimer->stop();
            cancelAllUpdates();
            return;
        }
        auto progressPercent = static_cast<uint8_t>(
            std::floor((100 * updateInterval) / totalInterval));
        info("Progress Percent: {PROGRESSPERCENT}", "PROGRESSPERCENT",
             progressPercent);
        activationProgress->progress(progressPercent);
        return;
    });
}

void UpdateManager::cancelAllUpdates()
{
    // Jobs still queued behind a running one must not start once it is
    // cancelled; report them as timed out and fail the eid's sequence.
    static const std::string errorMessage =
        "Firmware update timed out and was cancelled";
    static const std::string resolution =
        "Perform force recovery and retry firmware update operation.";
    for (const auto& [eid, offsets] : queuedDeviceUpdaters)
    {
        for (const auto& offset : offsets)
        {
            const auto& fwDeviceIDRecord = fwDeviceIDRecords[offset];
            const auto numComponents =
                std::get<ApplicableComponents>(fwDeviceIDRecord).size();
            const auto job = downstreamJobByRecordOffset.find(offset);
            for (size_t compIndex = 0; compIndex < numComponents; compIndex++)
            {
                std::optional<SoftwareName> queuedName;
                if (job != downstreamJobByRecordOffset.end())
                {
                    queuedName = downstreamJobName(
                        eid, job->second.affectedDeviceIndices);
                }
                createLogEntry(
                    resourceErrorDetected,
                    queuedName
                        ? *queuedName
                        : getComponentName(eid, fwDeviceIDRecord, compIndex),
                    errorMessage, resolution);
            }
        }
        jobSequenceFailed[eid] = true;
    }
    queuedDeviceUpdaters.clear();

    for (const auto& [eid, deviceUpdaterPtr] : deviceUpdaterMap)
    {
        if (!deviceUpdaterPtr || deviceUpdateCompletionMap.contains(eid))
        {
            continue;
        }

        deviceUpdaterPtr->handleUpdateTimeout();
    }
}

void UpdateManager::handleInvalidPackageError()
{
    logFirmwareUpdateServiceFailure(
        "Invalid FW Package",
        "Retry firmware update operation with valid FW package.",
        NvidiaUpdateMessage::firmwarePackageHeaderUnavailable);
    publishPackageFailure();
}

void UpdateManager::handlePayloadChecksumError(uint32_t expectedChecksum,
                                               uint32_t calculatedChecksum)
{
    logFirmwareUpdateServiceFailure(
        "FW package payload checksum validation failed",
        "Retry firmware update operation with valid FW package.",
        NvidiaUpdateMessage::packagePayloadChecksumMismatch,
        {.packageVersion = parser ? parser->pkgVersion : "unknown",
         .expectedChecksum = expectedChecksum,
         .calculatedChecksum = calculatedChecksum});
    publishPackageFailure();
}

void UpdateManager::handleHeaderChecksumError(uint32_t expectedChecksum,
                                              uint32_t calculatedChecksum)
{
    logFirmwareUpdateServiceFailure(
        "Invalid FW Package header",
        "Retry firmware update operation with valid FW package.",
        NvidiaUpdateMessage::packageHeaderChecksumMismatch,
        {.expectedChecksum = expectedChecksum,
         .calculatedChecksum = calculatedChecksum});
    publishPackageFailure();
}

void UpdateManager::handleInvalidPackageHeaderError()
{
    logFirmwareUpdateServiceFailure(
        "Invalid FW Package header",
        "Retry firmware update operation with valid FW package.",
        NvidiaUpdateMessage::firmwarePackageHeaderInvalid);
    publishPackageFailure();
}

void UpdateManager::handleInvalidPackageMetadataError()
{
    logFirmwareUpdateServiceFailure(
        "Invalid FW Package",
        "Retry firmware update operation with valid FW package.",
        NvidiaUpdateMessage::firmwarePackageMetadataInvalid);
    publishPackageFailure();
}

} // namespace fw_update

} // namespace pldm
