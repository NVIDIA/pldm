// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright OpenBMC Authors

/*
 * Effecter lifetime across PDR-refresh teardown (NVBug 7019483).
 *
 * An effecter D-Bus setter starts a detached coroutine that suspends on a
 * PLDM request. While it is suspended, a device-triggered PDR refresh drops
 * the terminus' reference to the effecter:
 *   - telemetry rediscovery clears the effecter vectors
 *     (EventManager::processTelemetryRediscoveryEvent);
 *   - a MODIFIED change record erases the effecter by id
 *     (Terminus::removeModifiedPdrObjects).
 * Both first wait (up to 15 s) for in-flight work to release the objects.
 * The detached operation must own its effecter until it completes, and
 * release it after.
 *
 * The mock TerminusManager holds a scripted request until the test releases
 * it, so the order of events is set by the test, not by timing. The
 * production waits use hardcoded timers (500 ms reference-wait retries, a
 * 10 s D-Bus settle delay, the 30 s refresh timer); sd_event_add_time() is
 * interposed to divide relative deadlines by kTimeScale so they run fast.
 * The tests only depend on that for speed, never for ordering.
 */

#include "libpldm/base.h"
#include "libpldm/entity.h"
#include "libpldm/oem/nvidia/state_set_oem_nvidia.h"
#include "libpldm/platform.h"

#include "common/instance_id.hpp"
#include "common/types.hpp"
#include "fw-update/manager.hpp"
#include "mock_terminus_manager.hpp"
#include "oem/nvidia/platform-mc/oem_nvidia.hpp"
#include "oem/nvidia/platform-mc/state_set/cpuDiagnosticsRefresh.hpp"
#include "oem/nvidia/platform-mc/staticPowerHint.hpp"
#include "platform-mc/event_manager.hpp"
#include "platform-mc/numeric_effecter_power_cap.hpp"
#include "platform-mc/platform_manager.hpp"
#include "platform-mc/pldmServiceReadyInterface.hpp"
#include "platform-mc/sensor_manager.hpp"
#include "platform-mc/state_effecter.hpp"
#include "platform-mc/state_set/clearNonVolatileVariables.hpp"
#include "platform-mc/terminus.hpp"
#include "test/test_instance_id.hpp"

#include <dlfcn.h>
#include <endian.h>
#include <systemd/sd-event.h>

#include <sdeventplus/event.hpp>

#include <algorithm>
#include <coroutine>
#include <deque>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace std::chrono;
using namespace pldm::platform_mc;

/* ------------------------------------------------------------------ */
/* sd_event_add_time interposer: compress relative deadlines so the    */
/* hardcoded production timers run fast with their ordering preserved.  */
/* ------------------------------------------------------------------ */

static constexpr uint64_t kTimeScale = 50;

extern "C" int sd_event_add_time(
    sd_event* e, sd_event_source** s, clockid_t clock, uint64_t usec,
    uint64_t accuracy, sd_event_time_handler_t callback, void* userdata)
{
    using RealFn = int (*)(sd_event*, sd_event_source**, clockid_t, uint64_t,
                           uint64_t, sd_event_time_handler_t, void*);
    static RealFn real =
        reinterpret_cast<RealFn>(dlsym(RTLD_NEXT, "sd_event_add_time"));
    if (real == nullptr)
    {
        abort(); // no real symbol: the interposition scheme is broken
    }
    uint64_t now = 0;
    if (usec != UINT64_MAX && sd_event_now(e, clock, &now) >= 0 && usec > now)
    {
        usec = now + (usec - now) / kTimeScale;
    }
    return real(e, s, clock, usec, accuracy, callback, userdata);
}

/* ------------------------------------------------------------------ */
/* PDR / response builders                                             */
/* ------------------------------------------------------------------ */

/** @brief A one-composite state effecter PDR on the system board. The
 *  record handle is the effecter id, so a change record can name it. */
static std::vector<uint8_t> makeStatePdr(
    uint16_t effecterId, uint16_t stateSetId, uint16_t recordChangeNum = 0,
    uint8_t possibleStates = 0x7)
{
    std::vector<uint8_t> pdr{
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        0x0,
        0x0,                     // record handle
        0x1,                     // PDRHeaderVersion
        PLDM_STATE_EFFECTER_PDR, // PDRType
        static_cast<uint8_t>(recordChangeNum & 0xFF),
        static_cast<uint8_t>((recordChangeNum >> 8) & 0xFF),
        0x0,
        0x0, // dataLength (set below)
        0x0,
        0x0, // PLDMTerminusHandle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        static_cast<uint8_t>(PLDM_ENTITY_SYS_BOARD & 0xFF),
        static_cast<uint8_t>((PLDM_ENTITY_SYS_BOARD >> 8) & 0xFF),
        0x0,
        0x0,   // entityInstance
        0x1,
        0x0,   // containerID
        0x0,
        0x0,   // effecterSemanticID
        PLDM_NO_INIT,
        false, // effecterDescriptionPDR
        1,     // compositeEffecterCount
        static_cast<uint8_t>(stateSetId & 0xFF),
        static_cast<uint8_t>((stateSetId >> 8) & 0xFF),
        0x1, // possibleStatesSize
        possibleStates};
    auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
    hdr->length = htole16(pdr.size() - sizeof(pldm_pdr_hdr));
    return pdr;
}

static void appendCString(std::vector<uint8_t>& buffer, const char* value)
{
    while (*value != '\0')
    {
        buffer.push_back(static_cast<uint8_t>(*value++));
    }
    buffer.push_back(0);
}

static void appendUtf16BeCString(std::vector<uint8_t>& buffer,
                                 const char* value)
{
    while (*value != '\0')
    {
        buffer.push_back(0);
        buffer.push_back(static_cast<uint8_t>(*value++));
    }
    buffer.push_back(0);
    buffer.push_back(0);
}

// Effecter Auxiliary Names PDR: one effecter, one composite, one "en" name.
static std::vector<uint8_t> makeEffecterAuxNamePdr(uint16_t effecterId,
                                                   const char* name)
{
    std::vector<uint8_t> pdr{
        0x0,
        0x0,
        0x0,
        0x2,                               // record handle
        0x1,                               // PDRHeaderVersion
        PLDM_EFFECTER_AUXILIARY_NAMES_PDR, // PDRType
        0x0,
        0x0,                               // recordChangeNumber
        0x0,
        0x0,                               // dataLength (set below)
        0x0,
        0x0,                               // terminus handle
        static_cast<uint8_t>(effecterId & 0xFF),
        static_cast<uint8_t>((effecterId >> 8) & 0xFF),
        0x1, // effecter count
        0x1, // nameStringCount
    };
    appendCString(pdr, "en");
    appendUtf16BeCString(pdr, name);
    auto* hdr = reinterpret_cast<pldm_pdr_hdr*>(pdr.data());
    hdr->length = htole16(pdr.size() - sizeof(pldm_pdr_hdr));
    return pdr;
}

/** @brief A single-part GetPDR response carrying @p record. */
static std::vector<uint8_t> makeGetPdrResp(const std::vector<uint8_t>& record)
{
    std::vector<uint8_t> response(
        sizeof(pldm_msg_hdr) + PLDM_GET_PDR_MIN_RESP_BYTES + record.size(), 0);
    auto* msg = reinterpret_cast<pldm_msg*>(response.data());
    EXPECT_EQ(PLDM_SUCCESS,
              encode_get_pdr_resp(
                  0, PLDM_SUCCESS, /*nextRecordHandle=*/0,
                  /*nextDataTransferHandle=*/0, PLDM_START_AND_END,
                  static_cast<uint16_t>(record.size()), record.data(), 0, msg));
    return response;
}

static std::vector<uint8_t> makeSetStateEffecterStatesResp()
{
    std::vector<uint8_t> response(
        sizeof(pldm_msg_hdr) + PLDM_SET_STATE_EFFECTER_STATES_RESP_BYTES, 0);
    auto* msg = reinterpret_cast<pldm_msg*>(response.data());
    EXPECT_EQ(PLDM_SUCCESS,
              encode_set_state_effecter_states_resp(0, PLDM_SUCCESS, msg));
    return response;
}

/** @brief A GetStateEffecterStates response for one composite effecter. */
static std::vector<uint8_t> makeGetStateEffecterStatesResp(uint8_t presentState)
{
    pldm_get_state_effecter_states_resp respData{};
    respData.completion_code = PLDM_SUCCESS;
    respData.comp_effecter_count = 1;
    respData.field[0].effecter_op_state =
        EFFECTER_OPER_STATE_ENABLED_NOUPDATEPENDING;
    respData.field[0].present_state = presentState;
    constexpr size_t payloadLen = 1 + 1 + sizeof(get_effecter_state_field);
    std::vector<uint8_t> response(sizeof(pldm_msg_hdr) + payloadLen, 0);
    auto* msg = reinterpret_cast<pldm_msg*>(response.data());
    EXPECT_EQ(PLDM_SUCCESS, encode_get_state_effecter_states_resp(
                                0, &respData, msg, payloadLen));
    return response;
}

/** @brief A UINT8 numeric effecter PDR, settable 0..100. */
static std::shared_ptr<pldm_numeric_effecter_value_pdr> makeNumericPdr(
    uint16_t effecterId, uint16_t entityType, uint8_t baseUnit)
{
    auto pdr = std::make_shared<pldm_numeric_effecter_value_pdr>();
    pdr->effecter_id = effecterId;
    pdr->entity_type = entityType;
    pdr->entity_instance = 1;
    pdr->container_id = 1;
    pdr->base_unit = baseUnit;
    pdr->effecter_data_size = PLDM_EFFECTER_DATA_SIZE_UINT8;
    pdr->max_settable.value_u8 = 100;
    pdr->min_settable.value_u8 = 0;
    pdr->resolution = 1.0f;
    return pdr;
}

/* ------------------------------------------------------------------ */
/* Scripted mock TerminusManager                                       */
/* ------------------------------------------------------------------ */

class ScriptedTerminusManager : public MockTerminusManager
{
  public:
    enum class Action
    {
        Hold,    // suspend until releaseHeld(), then complete as released
        Respond, // pop and return the next canned response
        Fail,    // complete immediately with rc != 0 (the default)
    };

    ScriptedTerminusManager(
        sdeventplus::Event& event,
        pldm::requester::Handler<pldm::requester::Request>& handler,
        TestInstanceIdDb& instanceIdDb,
        std::map<pldm::tid_t, std::shared_ptr<Terminus>>& termini,
        mctp_eid_t localEid) :
        MockTerminusManager(event, handler, instanceIdDb, termini, localEid,
                            nullptr)
    {}

    exec::task<int> SendRecvPldmMsgOverMctp(
        mctp_eid_t /*eid*/, pldm::Request& request,
        const pldm_msg** responseMsg, size_t* responseLen) override
    {
        uint8_t cmd =
            reinterpret_cast<const pldm_msg*>(request.data())->hdr.command;
        ++requestCount[cmd];

        Action action = Action::Fail;
        auto it = script.find(cmd);
        if (it != script.end() && !it->second.empty())
        {
            action = it->second.front();
            it->second.pop_front();
        }

        if (action == Action::Hold)
        {
            ++heldCount;
            HeldRequest held;
            co_await HoldAwaiter{this, &held};
            ++releasedCount;
            if (!held.respond)
            {
                // Like an expired request: the caller sees rc != 0.
                co_return PLDM_ERROR;
            }
        }
        else if (action == Action::Fail)
        {
            co_return PLDM_ERROR;
        }

        auto respIt = cannedResponses.find(cmd);
        if (respIt == cannedResponses.end() || respIt->second.empty())
        {
            ++scriptErrors; // scripted a response but queued none
            co_return PLDM_ERROR;
        }
        keepAlive.emplace_back(std::move(respIt->second.front()));
        respIt->second.pop_front();
        *responseMsg =
            reinterpret_cast<const pldm_msg*>(keepAlive.back().data());
        *responseLen = keepAlive.back().size() - sizeof(pldm_msg_hdr);
        co_return PLDM_SUCCESS;
    }

    /** @brief Resume the oldest held request: with the next canned response
     *  for its command when @p respond, else with rc != 0. Resumes it from
     *  a zero-delay event source, so the caller never runs it inline. */
    void releaseHeld(bool respond)
    {
        ASSERT_FALSE(held.empty()) << "no request is held";
        HeldRequest* request = held.front();
        held.pop_front();
        request->respond = respond;
        sd_event_source* source = nullptr;
        ASSERT_GE(
            sd_event_add_defer(getEvent().get(), &source, resumeHeld, request),
            0);
        sd_event_source_set_floating(source, 1);
        sd_event_source_unref(source);
    }

    /** @brief Fail every request still held, so none outlives the test. */
    void releaseAll()
    {
        while (!held.empty())
        {
            releaseHeld(false);
        }
    }

    std::map<uint8_t, std::deque<Action>> script;
    std::map<uint8_t, std::deque<std::vector<uint8_t>>> cannedResponses;
    size_t heldCount = 0;
    size_t releasedCount = 0;
    size_t scriptErrors = 0;
    std::map<uint8_t, size_t> requestCount;

  private:
    struct HeldRequest
    {
        std::coroutine_handle<> handle;
        bool respond = false;
    };

    struct HoldAwaiter
    {
        ScriptedTerminusManager* self;
        HeldRequest* request;
        bool await_ready() const noexcept
        {
            return false;
        }
        void await_suspend(std::coroutine_handle<> handle) noexcept
        {
            request->handle = handle;
            self->held.push_back(request);
        }
        void await_resume() const noexcept {}
    };

    static int resumeHeld(sd_event_source* source, void* userdata)
    {
        sd_event_source_set_enabled(source, SD_EVENT_OFF);
        static_cast<HeldRequest*>(userdata)->handle.resume();
        return 0;
    }

    std::deque<HeldRequest*> held;
    std::deque<std::vector<uint8_t>> keepAlive;
};

using Action = ScriptedTerminusManager::Action;

/* ------------------------------------------------------------------ */
/* Fixture                                                             */
/* ------------------------------------------------------------------ */

/* Exposes whether a detached PDR rebuild is still running, for TearDown. */
class TestEventManager : public EventManager
{
  public:
    using EventManager::EventManager;

    bool hasRebuildInProgress() const
    {
        return !rebuildInProgress.empty();
    }
};

class EffecterTeardownTest : public testing::Test
{
  protected:
    /* PldmServiceReadyIntf is a process-wide singleton (the sensor manager
     * reports readiness through it); gtest runs SetUpTestSuite again for
     * each --gtest_repeat iteration, so initialize it only once. */
    static void SetUpTestSuite()
    {
        static std::once_flag once;
        std::call_once(once, [] {
            PldmServiceReadyIntf::initialize(
                pldm::utils::DBusHandler::getBus(),
                "/xyz/openbmc_project/state/service_ready/effecter_teardown_test");
        });
    }

    EffecterTeardownTest() :
        bus(pldm::utils::DBusHandler::getBus()),
        event(sdeventplus::Event::get_default()),
        reqHandler(nullptr, event, instanceIdDb, false, seconds(1), 2,
                   milliseconds(100)),
        terminusManager(event, reqHandler, instanceIdDb, termini, 0x8),
        fwUpdateManager(event, reqHandler, instanceIdDb, "", false),
        platformManager(terminusManager, termini),
        sensorManager(event, terminusManager, termini, nullptr),
        eventManager(terminusManager, termini, fwUpdateManager, platformManager,
                     sensorManager, false)
    {}

    /* Detached coroutines (a held request, the PDR rebuild, sensor polling)
     * hold pointers into this fixture and run on the process-wide event
     * loop. A test that fails early leaves them suspended; drain them here
     * so none resumes in a later test on a destroyed fixture. */
    void TearDown() override
    {
        std::vector<std::shared_ptr<Terminus>> drain = createdTermini;
        for (const auto& terminus : drain)
        {
            terminus->stopPolling = true;
        }
        // A resumed task whose tid is gone exits at the termini lookup.
        termini.clear();
        bool drained = runLoopUntil(
            [&] {
                terminusManager.releaseAll();
                return pendingWork(drain).empty();
            },
            milliseconds(10000));
        EXPECT_TRUE(drained)
            << "detached work still pending at teardown:" << pendingWork(drain);
    }

    std::string pendingWork(
        const std::vector<std::shared_ptr<Terminus>>& drain) const
    {
        std::string pending;
        if (terminusManager.releasedCount != terminusManager.heldCount)
        {
            pending += std::format(" held request (held={}, released={});",
                                   terminusManager.heldCount,
                                   terminusManager.releasedCount);
        }
        if (eventManager.hasRebuildInProgress())
        {
            pending += " PDR rebuild in progress;";
        }
        if (!std::ranges::all_of(drain, [](const auto& terminus) {
                return terminus->sensorPollingTaskRc.has_value();
            }))
        {
            pending += " sensor polling task running;";
        }
        return pending;
    }

    std::shared_ptr<Terminus> makeMappedTerminus(pldm::tid_t tid)
    {
        std::string uuid =
            std::format("00000000-0000-0000-0000-0000000000{:02x}", tid);
        auto terminus = std::make_shared<Terminus>(
            tid, 1 << PLDM_BASE | 1 << PLDM_PLATFORM, uuid, terminusManager);
        termini[tid] = terminus;
        pldm::MctpInfo mctpInfo(
            tid, std::format("f72d6f90-5675-11ed-9b6a-0242ac1201{:02x}", tid),
            "xyz.openbmc_project.MCTP.Endpoint.MediaTypes.PCIe", 1,
            std::nullopt, "xyz.openbmc_project.MCTP.Binding.BindingTypes.PCIe",
            std::nullopt);
        EXPECT_TRUE(terminusManager.mapTid(mctpInfo, tid).has_value());
        terminus->pollEvent = false;
        terminus->ready = true;
        createdTermini.push_back(terminus);
        return terminus;
    }

    /** @brief A terminus with the given state effecters, parsed and
     *  initialized as after discovery. */
    std::shared_ptr<Terminus> makeTerminusWithPdrs(
        pldm::tid_t tid, std::vector<std::vector<uint8_t>> pdrs)
    {
        auto terminus = makeMappedTerminus(tid);
        terminus->pdrs = std::move(pdrs);
        EXPECT_TRUE(terminus->parsePDRs());
        terminus->initalized = true;
        return terminus;
    }

    /** @brief Run the event loop until pred() holds. The bound only stops a
     *  broken test; no assertion depends on it. */
    template <typename Pred>
    bool runLoopUntil(Pred&& pred, milliseconds timeout = milliseconds(20000))
    {
        // Longest single sd_event_run() wait, so pred() is re-checked often.
        constexpr uint64_t eventLoopSliceUsec = 2000;
        const uint64_t timeoutUsec =
            duration_cast<microseconds>(timeout).count();
        uint64_t t0 = 0;
        uint64_t t1 = 0;
        sd_event_now(event.get(), CLOCK_MONOTONIC, &t0);
        while (!pred())
        {
            sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
            if (t1 - t0 > timeoutUsec)
            {
                return false;
            }
            sd_event_run(event.get(), eventLoopSliceUsec);
        }
        return true;
    }

    int sendPlatformEvent(pldm::tid_t tid, uint8_t eventClass,
                          const std::vector<uint8_t>& data)
    {
        uint8_t status = 0;
        return eventManager.handlePlatformEvent(tid, eventClass, data.data(),
                                                data.size(), status);
    }

    int sendRefreshAll(pldm::tid_t tid)
    {
        // DSP0248 pldmPDRRepositoryChgEvent: refreshEntireRepository, 0 recs
        return sendPlatformEvent(tid, PLDM_PDR_REPOSITORY_CHG_EVENT,
                                 {REFRESH_ENTIRE_REPOSITORY, 0});
    }

    int sendModified(pldm::tid_t tid, uint32_t handle)
    {
        // pdrHandles format, 1 change record with 1 entry
        return sendPlatformEvent(
            tid, PLDM_PDR_REPOSITORY_CHG_EVENT,
            {FORMAT_IS_PDR_HANDLES, 1, PLDM_RECORDS_MODIFIED, 1,
             static_cast<uint8_t>(handle & 0xFF),
             static_cast<uint8_t>((handle >> 8) & 0xFF),
             static_cast<uint8_t>((handle >> 16) & 0xFF),
             static_cast<uint8_t>((handle >> 24) & 0xFF)});
    }

    template <typename Effecters, typename T>
    static bool contains(const Effecters& effecters, const T* object)
    {
        return std::ranges::any_of(effecters, [object](const auto& e) {
            return e.get() == object;
        });
    }

    template <typename Effecters>
    static auto findById(const Effecters& effecters, uint16_t id)
    {
        auto it = std::ranges::find_if(effecters, [id](const auto& e) {
            return e->effecterId == id;
        });
        return it == effecters.end() ? nullptr : *it;
    }

    sdbusplus::bus_t& bus;
    sdeventplus::Event event;
    TestInstanceIdDb instanceIdDb;
    pldm::requester::Handler<pldm::requester::Request> reqHandler;
    ScriptedTerminusManager terminusManager;
    pldm::fw_update::Manager fwUpdateManager;
    PlatformManager platformManager;
    SensorManager sensorManager;
    TestEventManager eventManager;
    std::map<pldm::tid_t, std::shared_ptr<Terminus>> termini;
    std::vector<std::shared_ptr<Terminus>> createdTermini;
};

/* ------------------------------------------------------------------ */
/* Rediscovery                                                         */
/* ------------------------------------------------------------------ */

/* The rediscovery reference wait gives up while the setter is still held
 * (15 s scaled), clears the effecter, and the setter later fails on it. */
TEST_F(EffecterTeardownTest, RediscoveryTimeoutLeavesSetterOwningEffecter)
{
    constexpr pldm::tid_t tid = 1;
    constexpr uint16_t effecterId = 0x0901;
    auto terminus = makeTerminusWithPdrs(
        tid, {makeStatePdr(effecterId, PLDM_STATESET_ID_BOOT_REQUEST)});
    ASSERT_EQ(1u, terminus->stateEffecters.size());

    // The test keeps only raw and weak handles: after the clear, only the
    // detached setter may own the effecter.
    StateEffecter* effPtr = terminus->stateEffecters[0].get();
    std::weak_ptr<StateEffecter> effWeak = terminus->stateEffecters[0];
    ClearNonVolatileVariablesEffecterIntf setter(
        bus, "/xyz/openbmc_project/control/effecter_teardown_rediscovery",
        /*compId=*/0, *effPtr);

    terminusManager.script[PLDM_SET_STATE_EFFECTER_STATES] = {Action::Hold};
    setter.clear(true);
    ASSERT_EQ(1u, terminusManager.heldCount);

    // The wait times out on the held setter and clears the effecter.
    ASSERT_EQ(PLDM_SUCCESS, sendRefreshAll(tid));
    ASSERT_TRUE(runLoopUntil([&] {
        return !contains(terminus->stateEffecters, effPtr);
    })) << "rediscovery never cleared the effecter";
    ASSERT_FALSE(effWeak.expired())
        << "effecter was freed while its setter was still in flight";

    // The setter resumes with a failed SET on the effecter it still owns,
    // skips the read-back, and releases the effecter.
    terminusManager.releaseHeld(/*respond=*/false);
    EXPECT_TRUE(runLoopUntil([&] { return effWeak.expired(); }))
        << "effecter outlived its completed setter";
    EXPECT_EQ(0u, terminusManager.requestCount[PLDM_GET_STATE_EFFECTER_STATES])
        << "a failed SET must not be followed by a read-back";

    // The timeout does not stall the rebuild: it still runs to the end.
    EXPECT_TRUE(
        runLoopUntil([&] { return !eventManager.hasRebuildInProgress(); }));
}

/* A setter that completes during the rediscovery reference wait releases
 * the effecter before the clear, so the clear itself destroys it.
 *
 * The rebuild runs inline up to its first suspension: the reference wait,
 * after its first check (the mock answers without suspending). So once
 * sendRefreshAll() returns, the wait has seen the held setter. */
TEST_F(EffecterTeardownTest, RediscoveryWaitsForSetterThatCompletesInTime)
{
    constexpr pldm::tid_t tid = 2;
    constexpr uint16_t effecterId = 0x0902;
    auto terminus = makeTerminusWithPdrs(
        tid, {makeStatePdr(effecterId, PLDM_STATESET_ID_BOOT_REQUEST)});
    StateEffecter* effPtr = terminus->stateEffecters[0].get();
    std::weak_ptr<StateEffecter> effWeak = terminus->stateEffecters[0];
    ClearNonVolatileVariablesEffecterIntf setter(
        bus, "/xyz/openbmc_project/control/effecter_teardown_wait",
        /*compId=*/0, *effPtr);

    terminusManager.script[PLDM_SET_STATE_EFFECTER_STATES] = {Action::Hold};
    setter.clear(true);
    // No polling task is running, so no polling read holds the effecter:
    // only the setter can hold the wait.
    ASSERT_TRUE(terminus->sensorPollingTaskRc.has_value());
    ASSERT_EQ(PLDM_SUCCESS, sendRefreshAll(tid));
    ASSERT_TRUE(terminus->stopPolling)
        << "the rebuild did not reach the reference wait";
    ASSERT_TRUE(contains(terminus->stateEffecters, effPtr))
        << "the clear did not wait for the setter holding the effecter";

    // Complete the setter while the wait retries. A later retry sees the
    // effecter released, and the clear destroys it.
    terminusManager.releaseHeld(/*respond=*/false);
    ASSERT_TRUE(runLoopUntil([&] {
        return !contains(terminus->stateEffecters, effPtr);
    }));
    EXPECT_TRUE(effWeak.expired())
        << "the clear ran while the setter still held the effecter";
}

/* A numeric setter (PowerCap value) held across rediscovery keeps its
 * effecter alive, and releases it when it completes. */
TEST_F(EffecterTeardownTest, RediscoveryLeavesPowerCapSetterOwningEffecter)
{
    constexpr pldm::tid_t tid = 3;
    auto terminus = makeMappedTerminus(tid);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis3"};
    terminus->numericEffecters.emplace_back(std::make_shared<NumericEffecter>(
        tid, false,
        makeNumericPdr(0x0931, PLDM_ENTITY_PROC, PLDM_SENSOR_UNIT_WATTS),
        "effecter_teardown_powercap", associationPath, terminusManager));
    terminus->initalized = true;
    std::weak_ptr<NumericEffecter> effWeak = terminus->numericEffecters[0];
    auto* powerCap = dynamic_cast<NumericEffecterWattInft*>(
        terminus->numericEffecters[0]->unitIntf.get());
    ASSERT_NE(nullptr, powerCap);

    terminusManager.script[PLDM_SET_NUMERIC_EFFECTER_VALUE] = {Action::Hold};
    powerCap->powerCap(50);
    ASSERT_EQ(1u, terminusManager.heldCount);

    ASSERT_EQ(PLDM_SUCCESS, sendRefreshAll(tid));
    ASSERT_TRUE(
        runLoopUntil([&] { return terminus->numericEffecters.empty(); }));
    ASSERT_FALSE(effWeak.expired())
        << "effecter was freed while its setter was still in flight";

    terminusManager.releaseHeld(/*respond=*/false);
    EXPECT_TRUE(runLoopUntil([&] { return effWeak.expired(); }))
        << "effecter outlived its completed setter";
}

/* ------------------------------------------------------------------ */
/* MODIFIED replace                                                    */
/* ------------------------------------------------------------------ */

/* A setter that completes during the MODIFIED reference wait releases the
 * effecter before the erase, so the erase destroys it and the replacement
 * can register at the same D-Bus path. As in the rediscovery case, the
 * rebuild runs inline up to the wait's first check. */
TEST_F(EffecterTeardownTest, ModifiedWaitsForSetterThatCompletesInTime)
{
    constexpr pldm::tid_t tid = 10;
    constexpr uint16_t effecterId = 0x09A1;
    auto terminus = makeTerminusWithPdrs(
        tid, {makeStatePdr(effecterId, PLDM_STATESET_ID_BOOT_REQUEST)});
    StateEffecter* effPtr = terminus->stateEffecters[0].get();
    std::weak_ptr<StateEffecter> effWeak = terminus->stateEffecters[0];
    ClearNonVolatileVariablesEffecterIntf setter(
        bus, "/xyz/openbmc_project/control/effecter_teardown_modified_wait",
        /*compId=*/0, *effPtr);

    // The first SET (on the old effecter) is held; the second (on the
    // replacement) is answered.
    terminusManager.script[PLDM_SET_STATE_EFFECTER_STATES] = {
        Action::Hold, Action::Respond};
    terminusManager.cannedResponses[PLDM_SET_STATE_EFFECTER_STATES].push_back(
        makeSetStateEffecterStatesResp());
    terminusManager.script[PLDM_GET_PDR] = {Action::Respond};
    terminusManager.cannedResponses[PLDM_GET_PDR].push_back(
        makeGetPdrResp(makeStatePdr(effecterId, PLDM_STATESET_ID_BOOT_REQUEST,
                                    /*recordChangeNum=*/1)));

    setter.clear(true);
    ASSERT_EQ(1u, terminusManager.heldCount);
    // No polling task is running, so no polling read holds the effecter:
    // only the setter can hold the wait.
    ASSERT_TRUE(terminus->sensorPollingTaskRc.has_value());
    ASSERT_EQ(PLDM_SUCCESS, sendModified(tid, effecterId));
    ASSERT_EQ(1u, terminusManager.requestCount[PLDM_GET_PDR]);
    ASSERT_TRUE(terminus->stopPolling)
        << "the rebuild did not reach the reference wait";
    ASSERT_TRUE(contains(terminus->stateEffecters, effPtr))
        << "the erase did not wait for the setter holding the effecter";

    // Complete the setter while the wait retries. A later retry sees the
    // effecter released, and the erase destroys it.
    terminusManager.releaseHeld(/*respond=*/false);
    ASSERT_TRUE(runLoopUntil([&] {
        return !contains(terminus->stateEffecters, effPtr);
    }));
    EXPECT_TRUE(effWeak.expired())
        << "the erase ran while the setter still held the effecter";

    // The replacement is created and works: a SET through it succeeds.
    ASSERT_TRUE(
        runLoopUntil([&] { return !eventManager.hasRebuildInProgress(); }));
    auto replacement = findById(terminus->stateEffecters, effecterId);
    ASSERT_NE(nullptr, replacement) << "the replacement was not created";
    auto result = stdexec::sync_wait(replacement->setStateEffecterStates(
        0, PLDM_STATESET_BOOT_REQUEST_REQUESTED));
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(PLDM_SUCCESS, std::get<0>(*result));
    EXPECT_EQ(2u, terminusManager.requestCount[PLDM_SET_STATE_EFFECTER_STATES]);
    EXPECT_EQ(0u, terminusManager.scriptErrors);
}

/* A MODIFIED record erases an effecter whose setter is held past the 15 s
 * reference wait. The setter then succeeds and runs its read-back on the old
 * effecter it owns, then releases it.
 *
 * Known limitation (not asserted here): while the old effecter is alive its
 * D-Bus path stays registered, so the replacement fails with FileExists and
 * the effecter is missing until the next rebuild. */
TEST_F(EffecterTeardownTest, ModifiedEraseLeavesSetterOwningOldEffecter)
{
    constexpr pldm::tid_t tid = 4;
    constexpr uint16_t effecterId = 0x0904;
    constexpr auto stateSet =
        oem_nvidia::PLDM_NVIDIA_OEM_STATE_SET_CPU_DIAG_REFRESH;
    auto terminus = makeTerminusWithPdrs(
        tid, {makeStatePdr(effecterId, stateSet, 0, /*possibleStates=*/0x3)});
    StateEffecter* effPtr = terminus->stateEffecters[0].get();
    std::weak_ptr<StateEffecter> effWeak = terminus->stateEffecters[0];
    oem_nvidia::CpuDiagnosticsRefreshEffecterIntf setter(
        bus, "/xyz/openbmc_project/control/effecter_teardown_modified",
        /*compId=*/0, *effPtr);

    terminusManager.script[PLDM_SET_STATE_EFFECTER_STATES] = {Action::Hold};
    terminusManager.cannedResponses[PLDM_SET_STATE_EFFECTER_STATES].push_back(
        makeSetStateEffecterStatesResp());
    terminusManager.script[PLDM_GET_STATE_EFFECTER_STATES] = {Action::Respond};
    terminusManager.cannedResponses[PLDM_GET_STATE_EFFECTER_STATES].push_back(
        makeGetStateEffecterStatesResp(
            oem_nvidia::PLDM_STATE_SET_CPU_DIAG_REFRESH_REQUESTED));
    // The fetch of the MODIFIED record: same effecter id, bumped
    // recordChangeNumber.
    terminusManager.script[PLDM_GET_PDR] = {Action::Respond};
    terminusManager.cannedResponses[PLDM_GET_PDR].push_back(makeGetPdrResp(
        makeStatePdr(effecterId, stateSet, /*recordChangeNum=*/1, 0x3)));

    setter.refresh(true);
    ASSERT_EQ(1u, terminusManager.heldCount);

    // The wait times out on the held setter and the rebuild runs to the end
    // while the setter is still held.
    ASSERT_EQ(PLDM_SUCCESS, sendModified(tid, effecterId));
    ASSERT_TRUE(
        runLoopUntil([&] { return !eventManager.hasRebuildInProgress(); }));
    EXPECT_EQ(1u, terminusManager.requestCount[PLDM_GET_PDR]);
    EXPECT_FALSE(contains(terminus->stateEffecters, effPtr))
        << "the old effecter was not erased";
    ASSERT_FALSE(effWeak.expired())
        << "effecter was freed while its setter was still in flight";

    // The SET succeeds; the setter reads back on the old effecter it owns,
    // then releases it.
    terminusManager.releaseHeld(/*respond=*/true);
    EXPECT_TRUE(runLoopUntil([&] {
        return terminusManager.requestCount[PLDM_GET_STATE_EFFECTER_STATES] > 0;
    })) << "the setter did not run its read-back";
    EXPECT_TRUE(runLoopUntil([&] { return effWeak.expired(); }))
        << "old effecter outlived its completed setter";
    EXPECT_EQ(0u, terminusManager.scriptErrors);
}

/* ------------------------------------------------------------------ */
/* StaticPowerHint                                                     */
/* ------------------------------------------------------------------ */

/* The OEM wiring does not own the input effecters (the waits above would
 * see that reference and always run to their timeout), but an estimation in
 * flight owns the PowerEstimation effecter, and with it the interface, and
 * every input until it completes. */
TEST_F(EffecterTeardownTest, StaticPowerHintEstimationOwnsItsEffecters)
{
    constexpr pldm::tid_t tid = 8;
    auto terminus = makeMappedTerminus(tid);
    std::string associationPath{
        "/xyz/openbmc_project/inventory/system/chassis/chassis8"};

    // The effecters nvidiaInitTerminus wires into StaticPowerHint, with the
    // optional NumberOfCores input. The test keeps weak handles.
    auto addEffecter = [&](uint16_t id, uint8_t baseUnit,
                           const std::string& name) {
        terminus->numericEffecters.emplace_back(
            std::make_shared<NumericEffecter>(
                tid, false, makeNumericPdr(id, PLDM_ENTITY_SYS_BOARD, baseUnit),
                name, associationPath, terminusManager));
        return std::weak_ptr<NumericEffecter>(
            terminus->numericEffecters.back());
    };
    std::vector<std::weak_ptr<NumericEffecter>> effecters{
        addEffecter(0x0981, PLDM_SENSOR_UNIT_HERTZ, "sph_teardown_clock"),
        addEffecter(0x0982, PLDM_SENSOR_UNIT_NONE, "sph_teardown_workload"),
        addEffecter(0x0983, PLDM_SENSOR_UNIT_DEGRESS_C, "sph_teardown_temp"),
        addEffecter(0x0984, PLDM_SENSOR_UNIT_COUNTS,
                    "sph_teardown_PowerHint_cores"),
        addEffecter(0x0985, PLDM_SENSOR_UNIT_WATTS, "sph_teardown_power")};
    nvidia::nvidiaInitTerminus(*terminus);
    OemStaticPowerHintInft* hint = nullptr;
    {
        auto power = effecters.back().lock();
        ASSERT_EQ(1u, power->oemIntfs.size());
        hint = dynamic_cast<OemStaticPowerHintInft*>(power->oemIntfs[0].get());
    }
    ASSERT_NE(nullptr, hint);
    ASSERT_EQ(100u, hint->maxNumberOfCores()) << "NumberOfCores is not wired";
    for (const auto& effecter : effecters)
    {
        EXPECT_EQ(1, effecter.use_count())
            << "something besides the terminus owns an effecter";
    }

    // The estimation is held on its first SetNumericEffecterValue.
    terminusManager.script[PLDM_SET_NUMERIC_EFFECTER_VALUE] = {Action::Hold};
    ASSERT_NO_THROW(hint->estimatePower(50, 50, 50, 50));
    ASSERT_EQ(1u, terminusManager.heldCount);

    // The terminus drops every effecter while the estimation is in flight.
    terminus->numericEffecters.clear();
    for (const auto& effecter : effecters)
    {
        EXPECT_FALSE(effecter.expired())
            << "effecter was freed while the estimation was in flight";
    }

    // The estimation fails on the SET, records its result, and releases the
    // effecters; the PowerEstimation effecter takes the interface with it.
    terminusManager.releaseHeld(/*respond=*/false);
    EXPECT_TRUE(runLoopUntil([&] {
        return std::ranges::all_of(effecters, [](const auto& effecter) {
            return effecter.expired();
        });
    })) << "effecters outlived the completed estimation";
}

/* ------------------------------------------------------------------ */
/* Constructor-time safety                                             */
/* ------------------------------------------------------------------ */

/* A LinkBWTelemetry (autoRefresh) effecter is created from PDRs; its state
 * set sends nothing during construction (where shared_from_this() is not
 * usable) and its first Refresh comes from the 30 s timer. */
TEST_F(EffecterTeardownTest, LinkBWTelemetryFirstRefreshComesFromTimer)
{
    constexpr pldm::tid_t tid = 9;
    constexpr uint16_t effecterId = 0x0991;
    auto terminus = makeMappedTerminus(tid);
    terminus->pdrs.emplace_back(makeStatePdr(
        effecterId, oem_nvidia::PLDM_NVIDIA_OEM_STATE_SET_CPU_DIAG_REFRESH, 0,
        /*possibleStates=*/0x3));
    terminus->pdrs.emplace_back(
        makeEffecterAuxNamePdr(effecterId, "LinkBWTelemetry"));

    terminusManager.script[PLDM_SET_STATE_EFFECTER_STATES] = {Action::Hold};
    uint64_t t0 = 0;
    sd_event_now(event.get(), CLOCK_MONOTONIC, &t0);
    ASSERT_NO_THROW(terminus->parsePDRs());

    // The aux name reached the effecter, so autoRefresh is on.
    ASSERT_EQ(1u, terminus->stateEffecters.size())
        << "effecter construction threw (Terminus::addStateEffecter "
           "swallows it)";
    auto effecter = terminus->stateEffecters[0];
    ASSERT_NE(
        nullptr,
        std::dynamic_pointer_cast<oem_nvidia::StateSetCpuDiagnosticsRefresh>(
            effecter->stateSets[0]));
    EXPECT_EQ(0u, terminusManager.requestCount[PLDM_SET_STATE_EFFECTER_STATES])
        << "a Refresh was sent during construction";

    // The first Refresh comes from the timer: 30 s, scaled.
    ASSERT_TRUE(runLoopUntil([&] {
        return terminusManager.requestCount[PLDM_SET_STATE_EFFECTER_STATES] > 0;
    })) << "the refresh timer never sent a Refresh";
    uint64_t t1 = 0;
    sd_event_now(event.get(), CLOCK_MONOTONIC, &t1);
    EXPECT_GE(t1 - t0, 30000000 / kTimeScale)
        << "the first Refresh came before the timer";
    terminusManager.releaseHeld(/*respond=*/false);
}
