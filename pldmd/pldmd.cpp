#include "common/em_direct.hpp"
#include "common/flight_recorder.hpp"
#include "common/instance_id.hpp"
#include "common/mctp_error_handling.hpp"
#include "common/shared_mem_manager.hpp"
#include "common/transport.hpp"
#include "common/utils.hpp"
#include "fw-update/fw_update_utility.hpp"
#include "fw-update/manager.hpp"
#include "invoker.hpp"
#include "platform-mc/manager.hpp"
#include "platform-mc/pldmServiceReadyInterface.hpp"
#include "requester/handler.hpp"
#include "requester/mctp_endpoint_discovery.hpp"
#include "requester/request.hpp"

#include <err.h>
#include <getopt.h>
#include <libpldm/base.h>
#include <libpldm/bios.h>
#include <libpldm/pdr.h>
#include <libpldm/platform.h>
#include <libpldm/transport.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <CLI/CLI.hpp>
#include <phosphor-logging/lg2.hpp>
#include <sdeventplus/event.hpp>
#include <sdeventplus/source/io.hpp>
#include <sdeventplus/source/signal.hpp>
#include <stdplus/signal.hpp>
#include <tal.hpp>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

PHOSPHOR_LOG2_USING;

#ifdef PLDM_TYPE2
#include "common/platform_defs.hpp"
#include "platform-mc/manager.hpp"
#endif

#ifdef LIBPLDMRESPONDER
#include "dbus_impl_pdr.hpp"
#include "host-bmc/dbus_to_event_handler.hpp"
#include "host-bmc/host_condition.hpp"
#include "host-bmc/host_pdr_handler.hpp"
#include "libpldmresponder/base.hpp"
#include "libpldmresponder/bios.hpp"
#include "libpldmresponder/fru.hpp"
#include "libpldmresponder/platform.hpp"
#include "xyz/openbmc_project/PLDM/Event/server.hpp"
#endif

#ifdef OEM_META
#include "oem/meta/oem_meta.hpp"
#endif

#ifdef OEM_IBM
#include "oem_ibm.hpp"
#endif

#ifdef OEM_AMPERE
#include "oem/ampere/oem_ampere.hpp"
#endif

#ifdef OEM_NVIDIA
#include "oem/nvidia/oem_nvidia.hpp"
#endif

constexpr const char* PLDMService = "xyz.openbmc_project.PLDM";

using namespace pldm;
using namespace sdeventplus;
using namespace sdeventplus::source;
using namespace pldm::responder;
using namespace pldm::utils;
using sdeventplus::source::Signal;
using namespace pldm::flightrecorder;

void interruptFlightRecorderCallBack(Signal& /*signal*/,
                                     const struct signalfd_siginfo*)
{
    error("Received SIGUSR1(10) Signal interrupt");
    // obtain the flight recorder instance and dump the recorder
    FlightRecorder::GetInstance().playRecorder();
}

void requestPLDMServiceName()
{
    try
    {
        auto& bus = pldm::utils::DBusHandler::getBus();
        bus.request_name(PLDMService);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error("Failed to request D-Bus name {NAME} with error {ERROR}.", "NAME",
              PLDMService, "ERROR", e);
    }
}

static std::optional<Response> processRxMsg(
    const std::vector<uint8_t>& requestMsg, Invoker& invoker,
    requester::Handler<requester::Request>& handler,
    fw_update::Manager* fwManager, pldm_tid_t tid)
{
    uint8_t eid = tid;

    pldm_header_info hdrFields{};
    if (requestMsg.size() < sizeof(pldm_msg_hdr))
    {
        error("Empty PLDM request header");
        return std::nullopt;
    }

    auto hdr = reinterpret_cast<const pldm_msg_hdr*>(requestMsg.data());
    if (PLDM_SUCCESS != unpack_pldm_header(hdr, &hdrFields))
    {
        error("Empty PLDM request header");
        return std::nullopt;
    }

    if (PLDM_RESPONSE != hdrFields.msg_type)
    {
        Response response;
        auto request = reinterpret_cast<const pldm_msg*>(hdr);
        size_t requestLen = requestMsg.size() - sizeof(struct pldm_msg_hdr);
        try
        {
            if (hdrFields.pldm_type != PLDM_FWUP)
            {
                response =
                    invoker.handle(tid, hdrFields.pldm_type, hdrFields.command,
                                   request, requestLen);
            }
            else
            {
                response = fwManager->handleRequest(eid, hdrFields.command,
                                                    request, requestLen);
            }
        }
        catch (const std::out_of_range& e)
        {
            uint8_t completion_code = PLDM_ERROR_UNSUPPORTED_PLDM_CMD;
            response.resize(sizeof(pldm_msg_hdr));
            auto responseHdr = new (response.data()) pldm_msg_hdr;
            pldm_header_info header{};
            header.msg_type = PLDM_RESPONSE;
            header.instance = hdrFields.instance;
            header.pldm_type = hdrFields.pldm_type;
            header.command = hdrFields.command;
            if (PLDM_SUCCESS != pack_pldm_header(&header, responseHdr))
            {
                error(
                    "Failed to add response header for processing Rx, error - {ERROR}",
                    "ERROR", e);
                return std::nullopt;
            }
            response.insert(response.end(), completion_code);
        }
        return response;
    }
    else if (PLDM_RESPONSE == hdrFields.msg_type)
    {
        auto response = reinterpret_cast<const pldm_msg*>(hdr);
        size_t responseLen = requestMsg.size() - sizeof(struct pldm_msg_hdr);
        handler.handleResponse(eid, hdrFields.instance, hdrFields.pldm_type,
                               hdrFields.command, response, responseLen);
    }
    return std::nullopt;
}

void optionUsage(void)
{
    info("Usage: pldmd [options]");
    info("Options:");
    info("  --verbose=<0/1>  0 - Disable verbosity, 1 - Enable verbosity");
    info("  --fw-debug Optional flag to enable firmware update logs");
#ifdef PLDM_TYPE2
    info(
        "  --num-sens-wo-aux-name Optional flag to enable Numeric Sensors without Auxillary Names");
#endif
    info("Defaulted settings:  --verbose=0");
}

// Calls fwManager->onResponseSendComplete, catching any exception so it cannot
// propagate into the event-loop callback and terminate the daemon.  Templated
// so that unit tests can substitute a lightweight stand-in without linking
// against the full fw_update::Manager.
template <typename FwManagerT>
static void notifyFwUpdateSendComplete(FwManagerT* fwMgr, pldm_tid_t tid,
                                       bool success)
{
    try
    {
        fwMgr->onResponseSendComplete(tid, success);
    }
    catch (const std::exception& e)
    {
        error("Exception in onResponseSendComplete for EID {EID}: {ERROR}",
              "EID", tid, "ERROR", e.what());
    }
}

int main(int argc, char** argv)
{
    // Block SIGUSR1 before any thread exists: the flight recorder reads it
    // through the signalfd source below, and a signal mask is inherited only
    // by threads created after it is set. A thread started earlier would
    // take the default action and end the process.
    stdplus::signal::block(SIGUSR1);

    bool verbose = false;
    bool fwDebug = false;
#ifdef PLDM_TYPE2
    bool numericSensorsWithoutAuxName = false;
#endif
    int argflag;
    static struct option long_options[] = {
        {"verbose", required_argument, 0, 'v'},
        {"fw-debug", no_argument, 0, 'd'},
#ifdef PLDM_TYPE2
        {"num-sens-wo-aux-name", no_argument, 0, 'u'},
#endif
        {0, 0, 0, 0}};

#ifdef PLDM_TYPE2
    while ((argflag = getopt_long(argc, argv, "v:du", long_options, nullptr)) >=
           0)
#else
    while ((argflag = getopt_long(argc, argv, "v:d", long_options, nullptr)) >=
           0)
#endif
    {
        switch (argflag)
        {
            case 'v':
                switch (std::stoi(optarg))
                {
                    case 0:
                        verbose = false;
                        break;
                    case 1:
                        verbose = true;
                        break;
                    default:
                        optionUsage();
                        exit(EXIT_FAILURE);
                }
                break;
            case 'd':
                fwDebug = true;
                break;
            case 'u':
#ifdef PLDM_TYPE2
                numericSensorsWithoutAuxName = true;
#endif
                break;
            default:
                exit(EXIT_FAILURE);
        }
    }

    // Setup PLDM requester transport
    auto hostEID = pldm::utils::readHostEID();
    /* To maintain current behaviour until we have the infrastructure to find
     * and use the correct TIDs */
    pldm_tid_t TID = hostEID;
    PldmTransport pldmTransport{};

    // Enable MCTP error queue for transport error reporting
    int rc = pldmTransport.enableErrorQueue();
    if (rc < 0)
    {
        warning(
            "Failed to enable MCTP error queue: {ERROR}. Transport errors will not be reported.",
            "ERROR", std::strerror(-rc));
        // Non-fatal, continue without error queue support
    }
    else if (verbose)
    {
        info("MCTP error queue enabled for transport error reporting");
    }

    auto event = Event::get_default();
    auto& bus = pldm::utils::DBusHandler::getBus();

    // Configuration is read straight from entity-manager's snapshot; start
    // watching for its changes before the first read so none is missed.
    pldm::utils::em_direct::watchChanges(bus);

    std::array<sdbusplus::server::manager_t, 6> dbusObjectManagers{
        sdbusplus::server::manager_t(bus, "/xyz/openbmc_project/software"),
        sdbusplus::server::manager_t(bus, "/xyz/openbmc_project/sensors"),
        sdbusplus::server::manager_t(bus, "/xyz/openbmc_project/metric"),
        sdbusplus::server::manager_t(bus, "/xyz/openbmc_project/control"),
        sdbusplus::server::manager_t(bus, "/xyz/openbmc_project/state"),
        sdbusplus::server::manager_t(bus, "/xyz/openbmc_project/inventory")};
    PldmServiceReadyIntf::initialize(bus, "/xyz/openbmc_project/pldm");

    InstanceIdDb instanceIdDb;

    DBusHandler dbusHandler;
    Invoker invoker{};
    requester::Handler<requester::Request> reqHandler(&pldmTransport, event,
                                                      instanceIdDb, verbose);

    std::unique_ptr<fw_update::Manager> fwManager =
        std::make_unique<fw_update::Manager>(
            &dbusHandler, event, reqHandler, instanceIdDb,
            FW_UPDATE_CONFIG_JSON, fwDebug);

    event.set_watchdog(true);

#ifdef PLDM_TYPE2
    std::unique_ptr<pldm::platform_mc::Manager> platformManager =
        std::make_unique<pldm::platform_mc::Manager>(
            event, reqHandler, instanceIdDb, *(fwManager.get()), verbose,
            numericSensorsWithoutAuxName);

#ifdef ENABLE_NST
    // Before the TAL namespace init: the NST participant object is on the
    // bus from here (Stopped, Reason LibraryNotReady), never invisible
    // to the object mapper. A failure is logged; startNstReadout() below
    // tries once more.
    try
    {
        platformManager->publishNstParticipant();
    }
    catch (const std::exception& e)
    {
        error("NST: participant object not published: {ERR}", "ERR", e.what());
    }
#endif
    // Initializing telemetry for pldmd
    pldm::shmem_utils::SharedMemoryManager::initTALNamespace();
#ifdef ENABLE_NST
    // After namespaceInit: the NST module keeps only a subscription made
    // once it exists. Devices and the participant read-out are replayed on
    // subscription. A failure here (the D-Bus manager or the poster could
    // not be created) leaves pldmd running without the read-out objects:
    // no streaming, pldmd unaffected.
    try
    {
        platformManager->startNstReadout();
    }
    catch (const std::exception& e)
    {
        error("NST: device read-out not started: {ERR}", "ERR", e.what());
    }
#endif
#endif

#ifdef LIBPLDMRESPONDER
    std::unique_ptr<pldm_pdr, decltype(&pldm_pdr_destroy)> pdrRepo(
        pldm_pdr_init(), pldm_pdr_destroy);
    if (!pdrRepo)
    {
        throw std::runtime_error("Failed to instantiate PDR repository");
    }

    using namespace pldm::state_sensor;
    dbus_api::Host dbusImplHost(bus, "/xyz/openbmc_project/pldm");
    std::unique_ptr<pldm_entity_association_tree,
                    decltype(&pldm_entity_association_tree_destroy)>
        entityTree(pldm_entity_association_tree_init(),
                   pldm_entity_association_tree_destroy);
    if (!entityTree)
    {
        throw std::runtime_error(
            "Failed to instantiate general PDR entity association tree");
    }
    std::unique_ptr<pldm_entity_association_tree,
                    decltype(&pldm_entity_association_tree_destroy)>
        bmcEntityTree(pldm_entity_association_tree_init(),
                      pldm_entity_association_tree_destroy);
    if (!bmcEntityTree)
    {
        throw std::runtime_error(
            "Failed to instantiate BMC PDR entity association tree");
    }
    std::shared_ptr<HostPDRHandler> hostPDRHandler;
    std::unique_ptr<DbusToPLDMEvent> dbusToPLDMEventHandler;

    if (hostEID)
    {
        hostPDRHandler = std::make_shared<HostPDRHandler>(
            pldmTransport.getEventSource(), hostEID, event, pdrRepo.get(),
            EVENTS_JSONS_DIR, entityTree.get(), bmcEntityTree.get(),
            instanceIdDb, &reqHandler);

        // HostFirmware interface needs access to hostPDR to know if host
        // is running
        dbusImplHost.setHostPdrObj(hostPDRHandler);

        dbusToPLDMEventHandler = std::make_unique<DbusToPLDMEvent>(
            pldmTransport.getEventSource(), hostEID, instanceIdDb, &reqHandler);
    }

    auto fruHandler = std::make_unique<fru::Handler>(
        FRU_JSONS_DIR, FRU_MASTER_JSON, pdrRepo.get(), entityTree.get(),
        bmcEntityTree.get());

    // FRU table is built lazily when a FRU command or Get PDR
    // command is handled. To enable building FRU table, the FRU
    // handler is passed to the Platform handler.

    std::unique_ptr<oem_platform::Handler> oemPlatformHandler{};

#ifdef PLDM_TYPE2
    pldm::responder::platform::EventMap addOnEventHandlers{
        {PLDM_CPER_EVENT,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleCperEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus, PLDM_CPER_EVENT);
         }}},
        {PLDM_OEM_EVENT_CLASS_0xFA,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleCperEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus, PLDM_OEM_EVENT_CLASS_0xFA);
         }}},
        {PLDM_OEM_EVENT_CLASS_0xFB,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleActiveFWVersionChangeEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {PLDM_OEM_EVENT_CLASS_0xFC,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleSmbiosEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {pldm::platform::PLDM_OEM_EVENT_CLASS_0xF3,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleInventoryJsonEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {pldm::platform::PLDM_OEM_EVENT_CLASS_0xFD,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleTelemetryManagementEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {pldm::platform::PLDM_OEM_EVENT_CLASS_ERROR_COUNTER,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleErrorCounterEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {pldm::platform::PLDM_OEM_EVENT_CLASS_PCIE_TELEMETRY,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handlePcieTelemetryEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {pldm::platform::PLDM_OEM_EVENT_CLASS_PCIE_PORT_INFO,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handlePciePortInfoEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {pldm::platform::PLDM_OEM_EVENT_CLASS_PCOREDUMP,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handlePCoreDumpEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {PLDM_MESSAGE_POLL_EVENT,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handlePldmMessagePollEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {PLDM_SENSOR_EVENT,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handleSensorEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}},
        {PLDM_PDR_REPOSITORY_CHG_EVENT,
         {[&platformManager](const pldm_msg* request, size_t payloadLength,
                             uint8_t formatVersion, uint8_t tid,
                             size_t eventDataOffset,
                             uint8_t& platformEventStatus) {
             return platformManager->handlePdrRepositoryChgEvent(
                 request, payloadLength, formatVersion, tid, eventDataOffset,
                 platformEventStatus);
         }}}};
#endif

    auto platformHandler = std::make_unique<pldm::responder::platform::Handler>(
        &dbusHandler, PDR_JSONS_DIR, pdrRepo.get(), hostPDRHandler.get(),
        dbusToPLDMEventHandler.get(), fruHandler.get(),
        oemPlatformHandler.get(), event, true, hostEID, &instanceIdDb,
        &reqHandler
#ifdef PLDM_TYPE2
        ,
        addOnEventHandlers
#endif
    );

    fruHandler->setPlatformHandler(platformHandler.get());

    auto biosHandler = std::make_unique<pldm::responder::bios::Handler>(
        pldmTransport.getEventSource(), hostEID, &instanceIdDb, &reqHandler);

    auto baseHandler = std::make_unique<base::Handler>(
        hostEID, instanceIdDb, event, oemPlatformHandler.get(), &reqHandler);

#ifdef OEM_AMPERE
    pldm::oem_ampere::OemAMPERE oemAMPERE(
        instanceIdDb, event, platformHandler.get(), platformManager.get(),
        &reqHandler);
#endif

#ifdef OEM_META
    pldm::oem_meta::OemMETA oemMETA(&dbusHandler, invoker,
                                    platformHandler.get());
#endif

#ifdef OEM_NVIDIA
    pldm::oem_nvidia::OemNVIDIA oemNVIDIA(platformHandler.get(),
                                          platformManager.get());
#endif

#ifdef OEM_IBM
    pldm::oem_ibm::OemIBM oemIBM(
        &dbusHandler, pldmTransport.getEventSource(), hostEID, pdrRepo.get(),
        instanceIdDb, event, invoker, hostPDRHandler.get(),
        platformHandler.get(), fruHandler.get(), baseHandler.get(),
        biosHandler.get(), &reqHandler);
#endif

    invoker.registerHandler(PLDM_BIOS, std::move(biosHandler));
    invoker.registerHandler(PLDM_PLATFORM, std::move(platformHandler));
    invoker.registerHandler(PLDM_FRU, std::move(fruHandler));
    invoker.registerHandler(PLDM_BASE, std::move(baseHandler));

    dbus_api::Pdr dbusImplPdr(bus, "/xyz/openbmc_project/pldm", pdrRepo.get());
    sdbusplus::xyz::openbmc_project::PLDM::server::Event dbusImplEvent(
        bus, "/xyz/openbmc_project/pldm");

#endif

    std::unique_ptr<MctpDiscovery> mctpDiscoveryHandler =
        std::make_unique<MctpDiscovery>(
            bus,
            // For refreshing the firmware version, it's important
            // to invoke PLDM type 5 code prior to type 2. The
            // descriptor Map with firmware version info is
            // maintained in fwManager, so that whenever platform
            // event for version change is received in
            // plaformManager, the same descriptor Map is updated.
            std::initializer_list<MctpDiscoveryHandlerIntf*>{
                fwManager.get(),
#ifdef PLDM_TYPE2
                platformManager.get()
#endif
            });
    auto callback = [verbose, &invoker, &reqHandler, &fwManager, &pldmTransport,
                     TID](IO& io, int fd, uint32_t revents) mutable {
        // Handle MCTP transport error queue first
        if (revents & EPOLLERR)
        {
            pldm::transport::MctpError mctpErr;
            int rc = pldm::transport::readMctpErrorQueue(fd, mctpErr);
            if (rc == 0)
            {
                uint8_t pldmType = pldm::transport::extractPldmType(mctpErr);
                if (pldmType == PLDM_FWUP)
                {
                    reqHandler.storeTransportError(mctpErr);
                }
            }

            // If we only have EPOLLERR and no EPOLLIN, return
            // Otherwise, continue to process incoming messages
            if (!(revents & EPOLLIN))
            {
                return;
            }
        }

        if (revents & EPOLLHUP)
        {
            warning("Transport Socket hang-up. IO Exiting.");
            io.get_event().exit(0);
            return;
        }

        else if (!(revents & EPOLLIN))
        {
            return;
        }
        if (fd < 0)
        {
            return;
        }

        int returnCode = 0;
        void* requestMsg = nullptr;
        size_t recvDataLength = 0;
        returnCode = pldmTransport.recvMsg(TID, requestMsg, recvDataLength);

        std::unique_ptr<void, decltype(&free)> requestMsgPtr(requestMsg, free);

        if (returnCode == PLDM_REQUESTER_SUCCESS)
        {
            std::vector<uint8_t> requestMsgVec(
                static_cast<uint8_t*>(requestMsg),
                static_cast<uint8_t*>(requestMsg) + recvDataLength);
            FlightRecorder::GetInstance().saveRecord(requestMsgVec, false);
            if (verbose)
            {
                printBuffer(Rx, requestMsgVec);
            }

            // process message and send response
            auto response = processRxMsg(requestMsgVec, invoker, reqHandler,
                                         fwManager.get(), TID);
            if (response.has_value())
            {
                FlightRecorder::GetInstance().saveRecord(*response, true);
                if (verbose)
                {
                    printBuffer(Tx, *response);
                }

                pldm_header_info reqHdrFields{};
                auto reqHdr =
                    reinterpret_cast<const pldm_msg_hdr*>(requestMsgVec.data());
                unpack_pldm_header(reqHdr, &reqHdrFields);

                returnCode = pldmTransport.sendMsg(TID, (*response).data(),
                                                   (*response).size());
                int savedErrno = errno;

                if (reqHdrFields.pldm_type == PLDM_FWUP)
                {
                    notifyFwUpdateSendComplete(
                        fwManager.get(), TID,
                        returnCode == PLDM_REQUESTER_SUCCESS);
                }

                if (returnCode != PLDM_REQUESTER_SUCCESS)
                {
                    // libpldm's AF_MCTP / mctp-demux transports return
                    // PLDM_REQUESTER_TRANSPORT_BUSY when the kernel MCTP TX
                    // queue is full (sendto returned EAGAIN/EWOULDBLOCK via
                    // MSG_DONTWAIT). Treat that as a transient drop; any
                    // other non-success is a hard transport failure.
                    if (returnCode == PLDM_REQUESTER_TRANSPORT_BUSY)
                    {
                        // AF_MCTP TX queue is momentarily full (e.g.
                        // wide-fanout FW update saturating the socket).
                        // PLDM requesters retry on response timeout, so the
                        // drop is recoverable.
                        warning(
                            "AF_MCTP TX queue full, dropping PLDM response TID={TID} type={TYPE} cmd={CMD}; requester will retry",
                            "TID", TID, "TYPE",
                            static_cast<unsigned>(reqHdrFields.pldm_type),
                            "CMD", static_cast<unsigned>(reqHdrFields.command));
                    }
                    else
                    {
                        // Hard transport failure (ECONNRESET, EBADF,
                        // EPIPE, EHOSTUNREACH, ...). Surface it with
                        // errno so the loss is diagnosable in the
                        // journal alongside the TID / type / command,
                        // and propagate to the FW transport-error path so
                        // the update state machine can fail cleanly.
                        error(
                            "AF_MCTP send failed, dropping PLDM response TID={TID} type={TYPE} cmd={CMD}: rc={RC} errno={ERRNO} ({ERR})",
                            "TID", TID, "TYPE",
                            static_cast<unsigned>(reqHdrFields.pldm_type),
                            "CMD", static_cast<unsigned>(reqHdrFields.command),
                            "RC", returnCode, "ERRNO", savedErrno, "ERR",
                            std::strerror(savedErrno));
                        if (reqHdrFields.pldm_type == PLDM_FWUP)
                        {
                            auto mctpErr =
                                pldm::transport::createMctpErrorObject(
                                    TID, savedErrno, MCTP_BINDING_UNKNOWN,
                                    requestMsgVec);
                            reqHandler.storeTransportError(mctpErr);
                        }
                    }
                }
            }
        }
        // TODO check that we get here if mctp-demux dies?
        else if (returnCode == PLDM_REQUESTER_RECV_FAIL)
        {
#if defined(PLDM_TRANSPORT_WITH_MCTP_DEMUX)
            // MCTP daemon has closed the socket this daemon is connected to.
            // This may or may not be an error scenario, in either case the
            // recovery mechanism for this daemon is to restart, and hence exit
            // the event loop, that will cause this daemon to exit with a
            // failure code.
            error(
                "MCTP daemon closed the socket, IO exiting with response code '{RC}'",
                "RC", returnCode);
            io.get_event().exit(0);
#elif defined(PLDM_TRANSPORT_WITH_AF_MCTP)
            // With AF_MCTP, a recv failure is not fatal. A common cause is a
            // loopback message (e.g. pldmtool sending to own EID) where the
            // source arrives with ifindex=0, which cannot be mapped to a TID.
            warning(
                "Failed to receive PLDM message, ignoring: response code '{RC}'",
                "RC", returnCode);
#endif
        }
        else
        {
            warning(
                "Failed to receive PLDM request for pldmTransport, response code '{RETURN_CODE}'",
                "RETURN_CODE", returnCode);
        }
    };

    bus.attach_event(event.get(), SD_EVENT_PRIORITY_NORMAL);
#ifndef SYSTEM_SPECIFIC_BIOS_JSON
    try
    {
        bus.request_name(PLDMService);
    }
    catch (const sdbusplus::exception_t& e)
    {
        error("Failed to request D-Bus name {NAME} with error {ERROR}.", "NAME",
              PLDMService, "ERROR", e);
    }
#endif
    // Register for EPOLLIN (incoming messages) and EPOLLERR (error queue
    // events)
    IO io(event, pldmTransport.getEventSource(), EPOLLIN | EPOLLERR,
          std::move(callback));
#ifdef LIBPLDMRESPONDER
    if (hostPDRHandler)
    {
        hostPDRHandler->setHostFirmwareCondition();
    }
#endif
    sdeventplus::source::Signal sigUsr1(
        event, SIGUSR1,
        [](Signal& signal, const struct signalfd_siginfo* info) {
            interruptFlightRecorderCallBack(signal, info);
        });
    int returnCode = event.loop();
    if (returnCode)
    {
        exit(EXIT_FAILURE);
    }
    exit(EXIT_SUCCESS);
}
