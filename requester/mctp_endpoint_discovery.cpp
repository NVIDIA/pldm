#include "config.h"

#include "mctp_endpoint_discovery.hpp"

#include "common/em_direct.hpp"
#include "common/types.hpp"
#include "common/utils.hpp"
#include "mctp_endpoint_discovery_typed_accessors.hpp"

#include <linux/mctp.h>

#include <nlohmann/json.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdeventplus/event.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace sdbusplus::match_rules;

PHOSPHOR_LOG2_USING;

namespace pldm
{

pldm::utils::DBusHandlerInterface& MctpDiscovery::defaultDbusHandler()
{
    static pldm::utils::DBusHandler handler;
    return handler;
}

MctpDiscovery::MctpDiscovery(
    sdbusplus::bus_t& bus,
    std::initializer_list<MctpDiscoveryHandlerIntf*> list,
    const std::filesystem::path& staticEidTablePath,
    pldm::utils::DBusHandlerInterface& dbusHandler) :
    bus(bus), mctpService(pldm::MCTPService),
    mctpEndpointRemovedSignal(
        bus, interfacesRemovedAtPath(MCTPNetworksPath) + sender(mctpService),
        [this](sdbusplus::message_t& msg) { this->removeEndpoints(msg); }),
    mctpReactorService(pldm::MCTPReactorService),
    mctpReactorConfiguredSignal(
        bus,
        interfacesAddedAtPath(MCTPNetworksPath) + sender(mctpReactorService),
        [this](sdbusplus::message_t& msg) {
            this->onMctpReactorConfigured(msg);
        }),
    handlers(list), staticEidTablePath(staticEidTablePath),
    dbusHandler(dbusHandler)
{
    std::map<MctpInfo, Availability> currentMctpInfoMap;
    getMctpInfos(currentMctpInfoMap);
    for (const auto& mapIt : currentMctpInfoMap)
    {
        if (mapIt.second)
        {
            // Only add the available endpoints to the terminus
            // Let the propertiesChanged signal tells us when it comes back
            // to Available again
            addToExistingMctpInfos(MctpInfos(1, mapIt.first));
        }
    }
    loadStaticEndpoints(existingMctpInfos);

    handleMctpEndpoints(existingMctpInfos);
}

void MctpDiscovery::getMctpInfos(std::map<MctpInfo, Availability>& mctpInfoMap)
{
    // Enumerate the endpoints mctpreactor has configured (those exposing its
    // configured_by association) from mctpreactor itself, not the
    // ObjectMapper; endpoint properties are read from mctpd.
    pldm::utils::GetSubTreeResponse reactorEndpoints;
    try
    {
        reactorEndpoints = dbusHandler.getDirectSubtree(
            MCTPReactorService, MCTPPath, {MCTPReactorConfiguredInterface});
    }
    catch (const std::exception& e)
    {
        warning(
            "getMctpInfos: listing the configured endpoints failed, error - {ERROR}; trying again at the next entity-manager change",
            "ERROR", e);
        retryOnEmChange("enumerate", [this]() { rediscoverConfigured(); });
    }

    for (const auto& reactorEntry : reactorEndpoints)
    {
        // The subtree is filtered on mctpreactor's configured_by interface, so
        // every path here is an endpoint mctpreactor has configured. Every
        // endpoint property is still read from the mctpd object at this path.
        const std::string& path = reactorEntry.first;
        const std::string& service = mctpService;

        const MctpEndpointProps& epProps = getMctpEndpointProps(service, path);
        const UUID& uuid = getEndpointUUIDProp(service, path);
        if (isEmptyUUID(uuid))
        {
            error("Empty UUID for endpoint {PATH}, skipping", "PATH", path);
            continue;
        }
        const Availability& availability = getEndpointConnectivityProp(path);
        auto types = std::get<MCTPMsgTypes>(epProps);
        if (std::find(types.begin(), types.end(), mctpTypePLDM) == types.end())
        {
            continue;
        }
        const auto& mctpBinding = std::get<4>(epProps);
        const auto& mctpMedium = std::get<3>(epProps);
        const auto& mctpLocalEid = std::get<5>(epProps);
        auto mctpInfo = MctpInfo(std::get<eid>(epProps), uuid, mctpMedium,
                                 std::get<NetworkId>(epProps), std::nullopt,
                                 mctpBinding, mctpLocalEid);
        // Every path in this enumeration carries the configured_by
        // association (the subtree query above is filtered on it), and it is
        // read from its publisher, mctpreactor, so a failed lookup is a
        // real failure: skip the endpoint rather than create unnamed
        // inventory; it is tried again at the next entity-manager change.
        if (!searchConfigurationFor(mctpInfo))
        {
            warning(
                "getMctpInfos: configuration unresolved for EID {EID}; skipping endpoint for now",
                "EID", static_cast<unsigned>(std::get<eid>(epProps)));
            retryOnEmChange(path, [this, path]() {
                discoverConfiguredEndpoint(path);
            });
            continue;
        }
        mctpInfoMap[std::move(mctpInfo)] = availability;

        // Watch for PropertiesChanged signal from
        // xyz.openbmc_project.Object.Enable PDI
        auto [_, inserted] = enableMatches.try_emplace(
            path, bus,
            sdbusplus::bus::match::rules::propertiesChanged(
                path.c_str(), "au.com.codeconstruct.MCTP.Endpoint1"),
            std::bind_front(&MctpDiscovery::refreshEndpoints, this));
        if (inserted)
        {
            info("register match_t path:{OBJPATH}", "OBJPATH", path);
        }
    }

    // configured_by is primary; bind any remaining StaticEID-declared devices
    // (statically-assigned, bridge-routed endpoints with no configured_by).
    bindStaticEidConfigurations(mctpInfoMap);
}

void MctpDiscovery::bindStaticEidConfigurations(
    std::map<MctpInfo, Availability>& mctpInfoMap)
{
    constexpr auto pldmFwDeviceIntf =
        "xyz.openbmc_project.Configuration.PLDMFirmwareDevice";

    // 1. Collect StaticEID -> (MCTPTargetName, config object path) from EM.
    std::map<eid, std::pair<std::string, std::string>> staticEidToName;
    // Empty while no PLDMFirmwareDevice config is published (or entity-manager
    // is not up yet): nothing to bind.
    const auto fwSubtree = dbusHandler.getEmSubtree(
        "/xyz/openbmc_project/inventory", 0, {pldmFwDeviceIntf});
    if (fwSubtree.empty() && !dbusHandler.emReachable())
    {
        warning(
            "bindStaticEidConfigurations: entity-manager cannot be read; trying again at its next change");
        retryOnEmChange("bind", [this]() {
            std::map<MctpInfo, Availability> known;
            for (const auto& info : existingMctpInfos)
            {
                known.emplace(info, true);
            }
            bindStaticEidConfigurations(known);
            MctpInfos added;
            for (const auto& [info, available] : known)
            {
                if (available &&
                    !std::ranges::contains(existingMctpInfos, info))
                {
                    added.push_back(info);
                }
            }
            addToExistingMctpInfos(added);
            handleMctpEndpoints(added);
        });
        return;
    }
    for (const auto& [objPath, serviceMap] : fwSubtree)
    {
        if (serviceMap.empty())
        {
            continue;
        }
        pldm::utils::PropertyMap props;
        try
        {
            props =
                dbusHandler.getEmProperties(objPath.c_str(), pldmFwDeviceIntf);
        }
        catch (const std::exception& e)
        {
            warning(
                "bindStaticEidConfigurations: reading props at {PATH} failed, error - {ERROR}; skipping",
                "PATH", objPath, "ERROR", e);
            continue;
        }
        auto staticEid =
            pldm::utils::readOptionalEidProperty(props, "StaticEID");
        if (!staticEid)
        {
            continue; // device relies on configured_by
        }
        auto nameIt = props.find("MCTPTargetName");
        if (nameIt == props.end())
        {
            continue;
        }
        const auto* namePtr = std::get_if<std::string>(&nameIt->second);
        if (namePtr == nullptr)
        {
            warning(
                "bindStaticEidConfigurations: MCTPTargetName at {PATH} is not a string; skipping",
                "PATH", objPath);
            continue;
        }
        staticEidToName.emplace(*staticEid, std::make_pair(*namePtr, objPath));
    }
    if (staticEidToName.empty())
    {
        return;
    }

    // 2. Enumerate live mctpd endpoints; bind any whose EID matches a StaticEID
    //    and is not already resolved via configured_by. Queried fresh every
    //    call rather than reusing any earlier capture: on the startup path
    //    this runs after the per-endpoint configuration lookups
    //    in getMctpInfos(), which can sleep across a retry backoff, so an
    //    endpoint mctpd publishes in that window must still be seen here.
    pldm::utils::GetSubTreeResponse epSubtree;
    try
    {
        epSubtree =
            dbusHandler.getSubtree(MCTPPath, 0, {std::string(MCTPInterface)});
    }
    catch (const std::exception& e)
    {
        warning(
            "bindStaticEidConfigurations: enumerating MCTP endpoints failed, error - {ERROR}",
            "ERROR", e);
        return;
    }
    for (const auto& [path, serviceMap] : epSubtree)
    {
        if (serviceMap.empty())
        {
            continue;
        }
        const std::string service = serviceMap.begin()->first;
        MctpEndpointProps epProps;
        try
        {
            epProps = getMctpEndpointProps(service, path);
        }
        catch (const std::exception&)
        {
            continue;
        }
        const auto types = std::get<MCTPMsgTypes>(epProps);
        if (std::find(types.begin(), types.end(), mctpTypePLDM) == types.end())
        {
            continue;
        }
        const auto epEid = std::get<eid>(epProps);
        auto bind = staticEidToName.find(epEid);
        if (bind == staticEidToName.end())
        {
            continue;
        }
        // configured_by is authoritative: skip if already resolved.
        const bool alreadyResolved =
            std::ranges::any_of(mctpInfoMap, [epEid](const auto& kv) {
                return std::get<pldm::eid>(kv.first) == epEid;
            });
        if (alreadyResolved)
        {
            continue;
        }
        const UUID& uuid = getEndpointUUIDProp(service, path);
        const Availability& availability = getEndpointConnectivityProp(path);
        const auto& mctpBinding = std::get<4>(epProps);
        const auto& mctpMedium = std::get<3>(epProps);
        const auto& mctpLocalEid = std::get<5>(epProps);
        MctpInfo mctpInfo(epEid, uuid, mctpMedium, std::get<NetworkId>(epProps),
                          bind->second.first, mctpBinding, mctpLocalEid);
        // Key the configurations map on the EM config path (as the
        // configured_by path does) so em_config::targetNameForEid resolves
        // the name.
        configurations.emplace(bind->second.second, mctpInfo);
        mctpInfoMap[std::move(mctpInfo)] = availability;
        info(
            "bindStaticEidConfigurations: bound EID {EID} to '{NAME}' via StaticEID",
            "EID", static_cast<unsigned>(epEid), "NAME", bind->second.first);
    }
}

MctpEndpointProps MctpDiscovery::getMctpEndpointProps(
    const std::string& service, const std::string& path)
{
    try
    {
        auto properties = dbusHandler.getDbusPropertiesVariant(
            service.c_str(), path.c_str(), MCTPInterface);

        if (!properties.contains("NetworkId") or !properties.contains("EID") or
            !properties.contains("SupportedMessageTypes") or
            !properties.contains("MediumType"))
        {
            return MctpEndpointProps(0, MCTP_ADDR_ANY, {}, {}, {},
                                     std::nullopt);
        }

        auto networkId = std::get<NetworkId>(properties.at("NetworkId"));
        auto eid = std::get<mctp_eid_t>(properties.at("EID"));
        auto types = std::get<std::vector<uint8_t>>(
            properties.at("SupportedMessageTypes"));
        auto mediumType = std::get<MctpMedium>(properties.at("MediumType"));
        // from mctpd itself: no ObjectMapper lookup of the owner
        auto binding = std::get<MctpBinding>(dbusHandler.getDbusPropertyVariant(
            service.c_str(), path.c_str(), "BindingType",
            MCTPBindingInterface));

        LocalEid localEid = std::nullopt;
        if (properties.contains("LocalEID"))
        {
            localEid = std::get<mctp_eid_t>(properties.at("LocalEID"));
        }

        return MctpEndpointProps(networkId, eid, types, mediumType, binding,
                                 localEid);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error(
            "Error reading MCTP Endpoint property at path '{PATH}' and service '{SERVICE}', error - {ERROR}",
            "SERVICE", service, "PATH", path, "ERROR", e);
        return MctpEndpointProps(0, MCTP_ADDR_ANY, {}, {}, {}, std::nullopt);
    }
    catch (const std::exception& e)
    {
        error(
            "Unexpected error reading MCTP Endpoint property at path '{PATH}' and service '{SERVICE}', error - {ERROR}",
            "SERVICE", service, "PATH", path, "ERROR", e.what());
        return MctpEndpointProps(0, MCTP_ADDR_ANY, {}, {}, {}, std::nullopt);
    }
}

UUID MctpDiscovery::getEndpointUUIDProp(const std::string& service,
                                        const std::string& path)
{
    try
    {
        auto properties = dbusHandler.getDbusPropertiesVariant(
            service.c_str(), path.c_str(), EndpointUUID);

        // Typed accessor: returns nullopt if "UUID" is absent OR the
        // variant holds a non-string alternative. Preserves the prior
        // "log error, return emptyUUID" behaviour for both failure modes
        // while eliminating the raw std::get<>.
        //
        // Note: previously a wrong-type UUID variant threw
        // std::bad_variant_access which escaped past the catch and could
        // reach event-loop dispatch. The accessor-version is contractually
        // immune to that.
        if (const auto uuid =
                pldm::dbus_accessors::tryGetProp<UUID>(properties, "UUID"))
        {
            return *uuid;
        }
        error(
            "UUID property absent or wrong type for endpoint at path '{PATH}' and service '{SERVICE}'",
            "PATH", path, "SERVICE", service);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error(
            "Error reading Endpoint UUID property at path '{PATH}' and service '{SERVICE}', error - {ERROR}",
            "SERVICE", service, "PATH", path, "ERROR", e);
        return static_cast<UUID>(emptyUUID);
    }

    return static_cast<UUID>(emptyUUID);
}

Availability MctpDiscovery::getEndpointConnectivityProp(const std::string& path)
{
    Availability available = false;
    try
    {
        pldm::utils::PropertyValue propertyValue =
            dbusHandler.getDbusPropertyVariant(
                mctpService.c_str(), path.c_str(), MCTPConnectivityProp,
                MCTPInterfaceCC);
        // Typed accessor: returns nullopt instead of throwing if the
        // variant holds a non-string alternative. Same observable
        // behaviour as the old throw-and-catch path (return false).
        const auto conn =
            pldm::dbus_accessors::tryGet<std::string>(propertyValue);
        if (conn && *conn == "Available")
        {
            available = true;
        }
    }
    catch (const sdbusplus::exception_t& e)
    {
        error(
            "Error reading Endpoint Connectivity property at path '{PATH}', error - {ERROR}",
            "PATH", path, "ERROR", e);
    }

    return available;
}

void MctpDiscovery::getAddedMctpInfos(sdbusplus::message_t& msg,
                                      MctpInfos& mctpInfos)
{
    using ObjectPath = sdbusplus::object_path;
    ObjectPath objPath;
    using Property = std::string;
    using PropertyMap = std::map<Property, dbus::Value>;
    std::map<std::string, PropertyMap> interfaces;
    std::string uuid = emptyUUID;

    try
    {
        msg.read(objPath, interfaces);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error(
            "Error reading MCTP Endpoint added interface message, error - {ERROR}",
            "ERROR", e);
        return;
    }

    // If the MCTP Endpoint interface is absent, this signal is not an endpoint
    // addition (e.g. a Bridge interface being added to an existing endpoint).
    // Ignore it to avoid spurious D-Bus calls.
    if (!interfaces.contains(MCTPInterface))
    {
        info(
            "getAddedMctpInfos: {PATH} MCTPInterface absent from signal, ignoring (not an endpoint signal)",
            "PATH", objPath.str);
        return;
    }

    // Read Connectivity from signal; default to true if absent.
    Availability availability = true;
    if (interfaces.contains(MCTPInterfaceCC))
    {
        const auto& ccProps = interfaces.at(MCTPInterfaceCC);
        if (ccProps.contains(MCTPConnectivityProp))
        {
            // Wrap std::get<std::string> against bad_variant_access — if the
            // variant arrives with a non-string alternative, default to
            // Unavailable rather than terminate. Typed-accessor migration in
            // a follow-up commit removes the raw std::get from this site.
            try
            {
                availability =
                    (std::get<std::string>(ccProps.at(MCTPConnectivityProp)) ==
                     "Available");
            }
            catch (const std::bad_variant_access& e)
            {
                warning(
                    "getAddedMctpInfos: {PATH} Connectivity variant wrong type, defaulting to Unavailable",
                    "PATH", objPath.str);
                availability = false;
            }
        }
        else
        {
            info(
                "getAddedMctpInfos: {PATH} Connectivity property missing in signal, defaulting to Unavailable",
                "PATH", objPath.str);
        }
    }
    else
    {
        // Connectivity absent from signal — do not call ObjectMapper/D-Bus here
        // (ObjectMapper is also reacting to this InterfacesAdded and may not
        // have processed it yet). Default to unavailable; endpoint will still
        // be registered and can be updated later via PropertiesChanged.
        info(
            "getAddedMctpInfos: {PATH} Connectivity interface absent from signal, defaulting to unavailable",
            "PATH", objPath.str);
    }

    // Read UUID from signal only — do not fall back to ObjectMapper/D-Bus call.
    if (interfaces.contains(EndpointUUID))
    {
        const auto& uuidProps = interfaces.at(EndpointUUID);
        if (uuidProps.contains("UUID"))
        {
            // Wrap std::get<UUID> against bad_variant_access — if the
            // variant arrives with a non-string alternative, drop the
            // endpoint rather than terminate the daemon.
            try
            {
                uuid = std::get<UUID>(uuidProps.at("UUID"));
            }
            catch (const std::bad_variant_access& e)
            {
                error(
                    "getAddedMctpInfos: {PATH} UUID variant wrong type, dropping endpoint",
                    "PATH", objPath.str);
                return;
            }
        }
        else
        {
            info("getAddedMctpInfos: {PATH} UUID property missing in signal",
                 "PATH", objPath.str);
        }
    }
    else
    {
        // UUID absent from signal — drop silently; mctpd emits all interfaces
        // atomically so this is an unexpected condition, not a retry scenario.
        info(
            "getAddedMctpInfos: {PATH} UUID interface absent from signal, dropping",
            "PATH", objPath.str);
        return;
    }

    if (isEmptyUUID(uuid))
    {
        error("Empty UUID for endpoint {PATH}, skipping", "PATH", objPath.str);
        return;
    }

    // Cache the full interface map keyed by UUID so handleMctpEndpoints()
    // can use it directly, avoiding ObjectMapper calls during boot.
    signalMctpInterfaces[uuid] = interfaces;

    for (const auto& [intfName, properties] : interfaces)
    {
        if (intfName == MCTPEndpoint::interface)
        {
            if (properties.contains("NetworkId") &&
                properties.contains("EID") &&
                properties.contains("SupportedMessageTypes") &&
                properties.contains("MediumType"))
            {
                NetworkId networkId{};
                mctp_eid_t eid{};
                std::vector<uint8_t> types{};
                MctpMedium mediumType{};
                try
                {
                    networkId = std::get<NetworkId>(properties.at("NetworkId"));
                    eid = std::get<mctp_eid_t>(properties.at("EID"));
                    types = std::get<std::vector<uint8_t>>(
                        properties.at("SupportedMessageTypes"));
                    mediumType =
                        std::get<MctpMedium>(properties.at("MediumType"));
                }
                catch (const std::exception& e)
                {
                    error(
                        "Error parsing MCTP interface properties for endpoint {PATH}, error - {ERROR}",
                        "PATH", objPath.str, "ERROR", e.what());
                    continue;
                }

                MctpBinding binding{};
                try
                {
                    if (interfaces.contains(MCTPBindingInterface))
                    {
                        const auto& bindingProps =
                            interfaces.at(MCTPBindingInterface);
                        if (bindingProps.contains("BindingType"))
                        {
                            binding = std::get<MctpBinding>(
                                bindingProps.at("BindingType"));
                        }
                        else
                        {
                            warning(
                                "getAddedMctpInfos: {PATH} BindingType property missing in signal, skipping endpoint",
                                "PATH", objPath.str);
                            continue;
                        }
                    }
                    else
                    {
                        // BindingType absent from signal — skip this endpoint
                        warning(
                            "getAddedMctpInfos: {PATH} BindingType interface absent from signal, skipping endpoint",
                            "PATH", objPath.str);
                        continue;
                    }
                }
                catch (const std::exception& e)
                {
                    error(
                        "Unexpected error getting BindingType for endpoint {PATH}, error - {ERROR}",
                        "PATH", objPath.str, "ERROR", e.what());
                    continue;
                }

                if (!availability)
                {
                    // Log an error message here, but still add it to the
                    // terminus
                    error(
                        "mctpd added a DEGRADED endpoint {EID} networkId {NET} to D-Bus",
                        "NET", networkId, "EID", static_cast<unsigned>(eid));
                }
                LocalEid localEid = std::nullopt;
                if (properties.contains("LocalEID"))
                {
                    try
                    {
                        localEid =
                            std::get<mctp_eid_t>(properties.at("LocalEID"));
                    }
                    catch (const std::exception& e)
                    {
                        error(
                            "Error parsing LocalEID property for endpoint {PATH}, error - {ERROR}",
                            "PATH", objPath.str, "ERROR", e.what());
                    }
                }

                if (std::find(types.begin(), types.end(), mctpTypePLDM) !=
                    types.end())
                {
                    info(
                        "Adding Endpoint networkId '{NETWORK}' and EID '{EID}' UUID '{UUID}'",
                        "NETWORK", networkId, "EID", eid, "UUID", uuid);
                    auto mctpInfo = MctpInfo(eid, uuid, mediumType, networkId,
                                             std::nullopt, binding, localEid);
                    searchConfigurationFor(mctpInfo);
                    mctpInfos.emplace_back(std::move(mctpInfo));

                    // watch PropertiesChanged signal from
                    // au.com.codeconstruct.MCTP.Endpoint1 PDI
                    auto [_2, ins2] = enableMatches.try_emplace(
                        objPath.str, bus,
                        sdbusplus::bus::match::rules::propertiesChanged(
                            objPath.str, "au.com.codeconstruct.MCTP.Endpoint1"),
                        std::bind_front(&MctpDiscovery::refreshEndpoints,
                                        this));
                    if (ins2)
                    {
                        info("register match_t objectPath:{OBJPATH}", "OBJPATH",
                             objPath.str);
                    }
                }
            }
        }
    }
}

void MctpDiscovery::addToExistingMctpInfos(const MctpInfos& addedInfos)
{
    for (const auto& mctpInfo : addedInfos)
    {
        if (std::find(existingMctpInfos.begin(), existingMctpInfos.end(),
                      mctpInfo) == existingMctpInfos.end())
        {
            existingMctpInfos.emplace_back(mctpInfo);
        }
    }
}

void MctpDiscovery::discoverEndpoints(sdbusplus::message_t& msg)
{
    MctpInfos addedInfos;
    getAddedMctpInfos(msg, addedInfos);
    for (const auto& mctpInfo : addedInfos)
    {
        lg2::info(
            "discoverEndpoints: EID {EID} added (networkId {NETWORK}) via InterfacesAdded signal",
            "EID", unsigned(std::get<pldm::eid>(mctpInfo)), "NETWORK",
            std::get<NetworkId>(mctpInfo));
    }
    addToExistingMctpInfos(addedInfos);
    loadStaticEndpoints(addedInfos);
    handleMctpEndpoints(addedInfos);
}

void MctpDiscovery::onMctpReactorConfigured(sdbusplus::message_t& msg)
{
    // The runtime discovery trigger: the identity publisher (mctpreactor) has
    // added the configured_by association on an mctpd endpoint. The
    // association is published only after mctpd's endpoint object exists, so
    // the endpoint properties can be read back from mctpd and the EM
    // configuration resolved here — an endpoint is never processed before its
    // identity exists. No-op if the endpoint was already
    // created with a resolved name.
    sdbusplus::object_path objPath;
    try
    {
        // InterfacesAdded payload is (object_path, a{sa{sv}}); we only need the
        // path, then read the endpoint's properties from mctpd directly.
        msg.read(objPath);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error(
            "Error reading mctpreactor InterfacesAdded message, error - {ERROR}",
            "ERROR", e);
        return;
    }

    // mctpreactor publishes the association on the endpoint object path itself
    // (.../endpoints/<eid>). Ignore anything that is not a bare endpoint path
    // (e.g. an ObjectMapper-synthesised .../configured_by child object).
    const std::string& path = objPath.str;
    const std::string endpointsTag = "/endpoints/";
    const auto endpointsPos = path.find(endpointsTag);
    if (path.compare(0, std::string(MCTPPath).size(), MCTPPath) != 0 ||
        endpointsPos == std::string::npos)
    {
        return;
    }
    const auto eidStr = path.substr(endpointsPos + endpointsTag.size());
    if (eidStr.empty() ||
        eidStr.find_first_not_of("0123456789") != std::string::npos)
    {
        return;
    }

    discoverConfiguredEndpoint(path);
}

void MctpDiscovery::retryOnEmChange(const std::string& key,
                                    std::function<void()> retry)
{
    const auto generation = ++retryGeneration;
    if (!pendingRetries.try_emplace(key, generation).second)
    {
        return;
    }
    // Both triggers share one run; whichever comes first does the work. A
    // trigger left over from an earlier registration of the key finds
    // another generation pending, or none, and does nothing.
    auto run = std::make_shared<std::function<void()>>(
        [this, key, generation, retry = std::move(retry)]() {
            const auto pending = pendingRetries.find(key);
            if (pending == pendingRetries.end() ||
                pending->second != generation)
            {
                return;
            }
            pendingRetries.erase(pending);
            // Dropped when this run ends, which may be inside its own timer
            auto expired = retryTimers.extract(key);
            retry();
            if (!pendingRetries.contains(key))
            {
                retryAttempts.erase(key);
            }
        });
    pldm::utils::em_direct::retryOnChange([run]() { (*run)(); });

    // Only runs of the timer use up the delays: a burst of entity-manager
    // changes must not spend them all, with nothing left to retry a failure
    // that has nothing to do with entity-manager.
    const auto attempts = retryAttempts[key];
    if (attempts < maxTimedRetries)
    {
        const auto delay = std::chrono::seconds(
            std::min(1u << attempts, maxRetryDelaySeconds));
        retryTimers[key] = std::make_unique<RetryTimer>(
            sdeventplus::Event::get_default(),
            [this, key, run](RetryTimer&) {
                ++retryAttempts[key];
                (*run)();
            },
            delay);
    }
}

void MctpDiscovery::rediscoverConfigured()
{
    try
    {
        for (const auto& entry :
             dbusHandler.getDirectSubtree(MCTPReactorService, MCTPPath,
                                          {MCTPReactorConfiguredInterface}))
        {
            discoverConfiguredEndpoint(entry.first);
        }
    }
    catch (const std::exception& e)
    {
        warning(
            "Listing the configured endpoints failed again, error - {ERROR}",
            "ERROR", e);
        retryOnEmChange("enumerate", [this]() { rediscoverConfigured(); });
    }
}

void MctpDiscovery::discoverConfiguredEndpoint(const std::string& path)
{
    try
    {
        // mctpd owns every endpoint: no ObjectMapper lookup of the owner
        const std::string& service = mctpService;
        const MctpEndpointProps& epProps = getMctpEndpointProps(service, path);

        auto types = std::get<MCTPMsgTypes>(epProps);
        if (!std::ranges::contains(types, mctpTypePLDM))
        {
            return;
        }

        const UUID& uuid = getEndpointUUIDProp(service, path);
        if (isEmptyUUID(uuid))
        {
            error("Empty UUID for endpoint {PATH}, trying again later", "PATH",
                  path);
            retryOnEmChange(path, [this, path]() {
                discoverConfiguredEndpoint(path);
            });
            return;
        }
        const auto& mctpBinding = std::get<4>(epProps);
        const auto& mctpMedium = std::get<3>(epProps);
        const auto& mctpLocalEid = std::get<5>(epProps);

        MctpInfo mctpInfo(std::get<eid>(epProps), uuid, mctpMedium,
                          std::get<NetworkId>(epProps), std::nullopt,
                          mctpBinding, mctpLocalEid);

        // The startup enumeration and this signal can overlap for an endpoint
        // configured around daemon start, so dedup by endpoint identity
        // (network + EID, the D-Bus path key). The configured-name field is
        // deliberately excluded from the comparison: it is filled on the
        // stored entry but still empty on this probe.
        const auto probeEid = std::get<pldm::eid>(mctpInfo);
        const auto probeNet = std::get<NetworkId>(mctpInfo);
        if (std::ranges::any_of(
                existingMctpInfos, [probeEid, probeNet](const MctpInfo& info) {
                    return std::get<pldm::eid>(info) == probeEid &&
                           std::get<NetworkId>(info) == probeNet;
                }))
        {
            return;
        }

        if (!searchConfigurationFor(mctpInfo))
        {
            // entity-manager or mctpreactor did not answer, or the
            // configuration is not there yet: look again at its next change
            retryOnEmChange(path, [this, path]() {
                discoverConfiguredEndpoint(path);
            });
            return;
        }

        // Track this endpoint's Connectivity (availability) changes, matching
        // the per-endpoint watch the old mctpd-driven path used to register.
        enableMatches.try_emplace(
            path, bus,
            sdbusplus::bus::match::rules::propertiesChanged(path,
                                                            MCTPInterfaceCC),
            std::bind_front(&MctpDiscovery::refreshEndpoints, this));

        info(
            "configured_by published by mctpreactor for EID {EID}; creating named firmware inventory",
            "EID", static_cast<unsigned>(std::get<pldm::eid>(mctpInfo)));
        addToExistingMctpInfos(MctpInfos(1, mctpInfo));
        handleMctpEndpoints(MctpInfos(1, mctpInfo));
    }
    catch (const std::exception& e)
    {
        error(
            "onMctpReactorConfigured error for path '{PATH}', error - {ERROR}",
            "PATH", path, "ERROR", e.what());
        retryOnEmChange(path,
                        [this, path]() { discoverConfiguredEndpoint(path); });
    }
}

void MctpDiscovery::removeEndpoints(sdbusplus::message_t& msg)
{
    using ObjectPath = sdbusplus::object_path;
    ObjectPath objPath;
    std::vector<std::string> interfaces;

    try
    {
        msg.read(objPath, interfaces);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error(
            "Error reading MCTP Endpoint removed interface message, error - {ERROR}",
            "ERROR", e);
        return;
    }

    // Only act when the MCTP Endpoint interface itself is removed.  Signals
    // for other interfaces on the same object (e.g. a Bridge interface being
    // torn down) do not mean the endpoint is gone.
    if (!std::ranges::contains(interfaces, std::string(MCTPInterface)))
    {
        return;
    }

    // Match the signal's object path against existingMctpInfos to find the
    // endpoint that was actually removed.  This avoids the racy full D-Bus
    // ObjectMapper scan that could falsely classify unrelated endpoints as
    // removed when the bus is under heavy load during host power cycles.
    auto it = std::ranges::find_if(
        existingMctpInfos, [&objPath](const auto& mctpInfo) {
            auto eidVal = std::get<pldm::eid>(mctpInfo);
            auto networkId = std::get<NetworkId>(mctpInfo);
            std::string expectedPath = std::string{MCTPPath} + "/networks/" +
                                       std::to_string(networkId) +
                                       "/endpoints/" + std::to_string(eidVal);
            return objPath.str == expectedPath;
        });

    if (it == existingMctpInfos.end())
    {
        lg2::debug(
            "removeEndpoints: MCTP endpoint removed signal for {PATH} did not match any tracked endpoint; ignoring",
            "PATH", objPath.str);
        return;
    }

    MctpInfos removedInfos{*it};
    info("Removing Endpoint EID '{EID}'", "EID", std::get<pldm::eid>(*it));
    existingMctpInfos.erase(it);

    handleRemovedMctpEndpoints(removedInfos);
    removeConfigs(removedInfos);
}

void MctpDiscovery::handleMctpEndpoints(const MctpInfos& mctpInfos)
{
    if (mctpInfos.empty())
    {
        return;
    }

    for (const auto& handler : handlers)
    {
        if (handler)
        {
            handler->handleConfigurations(configurations);
            handler->handleMctpEndpoints(mctpInfos, signalMctpInterfaces);
        }
    }
}

void MctpDiscovery::handleRemovedMctpEndpoints(const MctpInfos& mctpInfos)
{
    for (const auto& handler : handlers)
    {
        if (handler)
        {
            handler->handleRemovedMctpEndpoints(mctpInfos);
        }
    }
}

void MctpDiscovery::updateMctpEndpointAvailability(const MctpInfo& mctpInfo,
                                                   Availability availability)
{
    for (const auto& handler : handlers)
    {
        if (handler)
        {
            handler->updateMctpEndpointAvailability(mctpInfo, availability);
        }
    }
}

std::string MctpDiscovery::getNameFromProperties(
    const utils::PropertyMap& properties)
{
    if (!properties.contains("Name"))
    {
        error("Missing name property");
        return "";
    }
    return std::get<std::string>(properties.at("Name"));
}

std::string MctpDiscovery::constructMctpReactorObjectPath(
    const MctpInfo& mctpInfo)
{
    const auto networkId = std::get<NetworkId>(mctpInfo);
    const auto eid = std::get<pldm::eid>(mctpInfo);
    return std::string{MCTPPath} + "/networks/" + std::to_string(networkId) +
           "/endpoints/" + std::to_string(eid);
}

bool MctpDiscovery::searchConfigurationFor(MctpInfo& mctpInfo)
{
    const auto mctpReactorObjectPath = constructMctpReactorObjectPath(mctpInfo);
    try
    {
        std::string associatedObjPath;
        std::string associatedInterface;
        //"/{board or chassis type}/{board or chassis}/{device}"
        auto constexpr subTreeDepth = 3;
        auto response = dbusHandler.getEmConfiguredBy(
            mctpReactorObjectPath, inventorySubtreePathStr, subTreeDepth,
            interfaceFilter);
        if (response.empty())
        {
            warning("No associated subtree found for path {PATH}", "PATH",
                    mctpReactorObjectPath);
            return false;
        }
        // Assume the first entry is the one we want
        auto subTree = response.begin();
        associatedObjPath = subTree->first;
        auto associatedServiceProp = subTree->second;
        if (associatedServiceProp.empty())
        {
            warning("No associated service found for path {PATH}", "PATH",
                    mctpReactorObjectPath);
            return false;
        }
        // Assume the first entry is the one we want
        auto entry = associatedServiceProp.begin();
        auto dBusIntfList = entry->second;
        auto associatedInterfaceItr = std::find_if(
            dBusIntfList.begin(), dBusIntfList.end(), [](const auto& intf) {
                return std::find(interfaceFilter.begin(), interfaceFilter.end(),
                                 intf) != interfaceFilter.end();
            });
        if (associatedInterfaceItr == dBusIntfList.end())
        {
            error("No associated interface found for path {PATH}", "PATH",
                  mctpReactorObjectPath);
            return false;
        }
        associatedInterface = *associatedInterfaceItr;
        auto mctpTargetProperties = dbusHandler.getEmProperties(
            associatedObjPath.c_str(), associatedInterface.c_str());
        auto name = getNameFromProperties(mctpTargetProperties);
        if (name.empty())
        {
            // Leave the map untouched so a later retry can record the
            // resolved entry; emplace would pin the nameless one forever.
            return false;
        }
        std::get<std::optional<std::string>>(mctpInfo) = name;
        configurations.insert_or_assign(associatedObjPath, mctpInfo);
        return true;
    }
    catch (const std::exception& e)
    {
        error(
            "Error getting associated subtree for path {PATH}, error - {ERROR}",
            "PATH", mctpReactorObjectPath, "ERROR", e);
        return false;
    }
}

void MctpDiscovery::removeConfigs(const MctpInfos& removedInfos)
{
    for (const auto& mctpInfo : removedInfos)
    {
        const auto eidToRemove = std::get<eid>(mctpInfo);
        const auto netToRemove = std::get<NetworkId>(mctpInfo);

        std::erase_if(configurations, [eidToRemove,
                                       netToRemove](const auto& config) {
            const auto& [__, mctpInfo] = config;
            const auto eidValue = std::get<eid>(mctpInfo);
            const auto netValue = std::get<NetworkId>(mctpInfo);

            return eidValue == eidToRemove && netValue == netToRemove;
        });
    }
}

void MctpDiscovery::refreshEndpoints(sdbusplus::message::message& msg)
{
    // Outer try-catch belt: msg.read() can throw sdbusplus::exception_t on
    // malformed payloads; std::get<std::string>(prop->second) can throw
    // std::bad_variant_access if the Connectivity variant arrives with a
    // non-string alternative. No exception may escape this callback --
    // it's invoked from sd-event's dispatch loop, and an uncaught
    // exception there calls std::terminate.
    try
    {
        std::string interface;
        pldm::dbus::PropertyMap properties;
        std::string objPath = msg.get_path();
        std::string service = msg.get_sender();

        msg.read(interface, properties);
        auto prop = properties.find("Connectivity");
        if (prop == properties.end())
        {
            return;
        }

        const auto* connPtr = std::get_if<std::string>(&prop->second);
        if (connPtr == nullptr)
        {
            error("refreshEndpoints: Connectivity property is not a string");
            return;
        }
        const auto& connectivity = *connPtr;
        info(
            "Received au.com.codeconstruct.MCTP.Endpoint1 PropertiesChanged signal for "
            "Connectivity={CONN} at PATH={OBJ_PATH} from SERVICE={SERVICE}",
            "CONN", connectivity, "OBJ_PATH", objPath, "SERVICE", service);

        for (MctpDiscoveryHandlerIntf* handler : handlers)
        {
            try
            {
                const auto uuid =
                    std::get<std::string>(dbusHandler.getDbusPropertyVariant(
                        service.c_str(), objPath.c_str(), "UUID",
                        "xyz.openbmc_project.Common.UUID"));

                const auto eid =
                    std::get<uint8_t>(dbusHandler.getDbusPropertyVariant(
                        service.c_str(), objPath.c_str(), "EID",
                        "xyz.openbmc_project.MCTP.Endpoint"));

                if (connectivity == "Available")
                {
                    handler->onlineMctpEndpoint(uuid, eid);
                }
                else
                {
                    handler->offlineMctpEndpoint(uuid, eid);
                }
            }
            catch (const std::exception& e)
            {
                error(
                    "refreshEndpoints: failed to get UUID/EID for {PATH}, error - {ERROR}",
                    "PATH", objPath, "ERROR", e);
            }
        }
    }
    catch (const sdbusplus::exception_t& e)
    {
        error("refreshEndpoints: bad signal payload, error - {ERROR}", "ERROR",
              e);
    }
    catch (const std::exception& e)
    {
        error("refreshEndpoints: unexpected error, error - {ERROR}", "ERROR",
              e.what());
    }
}

void MctpDiscovery::loadStaticEndpoints(MctpInfos& mctpInfos)
{
    if (!std::filesystem::exists(staticEidTablePath))
    {
        return;
    }

    std::ifstream jsonFile(staticEidTablePath);
    auto data = nlohmann::json::parse(jsonFile, nullptr, false);
    if (data.is_discarded())
    {
        error("Parsing json file failed. FilePath={FILE_PATH}", "FILE_PATH",
              std::string(staticEidTablePath));
        return;
    }

    const std::vector<nlohmann::json> emptyJsonArray{};
    auto endpoints = data.value("Endpoints", emptyJsonArray);
    for (const auto& endpoint : endpoints)
    {
        const std::vector<uint8_t> emptyUnit8Array;
        const std::string emptyString;
        auto eid = endpoint.value("EID", 0xFF);
        auto types = endpoint.value("SupportedMessageTypes", emptyUnit8Array);
        if (std::find(types.begin(), types.end(), mctpTypePLDM) != types.end())
        {
            error("Added Static MCTP Info for EID: {EID}", "EID", eid);
            mctpInfos.emplace_back(MctpInfo(eid, emptyUUID, {}, {},
                                            std::nullopt, {}, std::nullopt));
        }
    }
}

} // namespace pldm
