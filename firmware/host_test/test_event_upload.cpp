// Exercise the production worker and netCycle with fake WiFi/HTTP/disks only.
#define DIAGNOSTICS_ENROLLMENT_ID 1ULL
#define DIAGNOSTICS_STATUS_HIGH_WATER 0ULL
#define main journalRegressionMain
#include "test_journal.cpp"
#undef main
#include <string>
#include <vector>
static std::vector<std::string> requests;
static std::vector<std::string> cardLifecycle;
static std::vector<std::string> failedCardLifecycle;
static std::vector<std::string> transportRecovery;
static void collect() {
    for (size_t i = 0; i < g_httpBodies.size(); ++i)
        if (g_httpUrls[i].find("/v1/device-events") != std::string::npos &&
            !g_httpBodies[i].empty() && g_httpBodies[i].back() == '}') requests.push_back(g_httpBodies[i]);
    g_httpBodies.clear(); g_httpUrls.clear(); g_httpHeaders.clear();
}
static void resetFaults() {
    for (auto& s : gLoopConditions) { auto code = s.code; s = {}; s.code = code; }
    for (auto& s : gNetConditions) { auto code = s.code; s = {}; s.code = code; }
    for (auto& s : gEventConditions) { auto code = s.code; s = {}; s.code = code; }
    gLoopFaults.~RuntimeFaults(); new (&gLoopFaults) RuntimeFaults(gJournal, gLoopConditions, sizeof(gLoopConditions)/sizeof(gLoopConditions[0]));
    gNetFaults.~RuntimeFaults(); new (&gNetFaults) RuntimeFaults(gJournal, gNetConditions, sizeof(gNetConditions)/sizeof(gNetConditions[0]));
    gEventFaults.~RuntimeFaults(); new (&gEventFaults) RuntimeFaults(gJournal, gEventConditions, sizeof(gEventConditions)/sizeof(gEventConditions[0]));
}
static bool enrollAt(uint64_t revision) {
    assert(eventLock()); bool ok = gJournal.restoreStatusSequence(revision); eventUnlock(); return ok;
}
static EventLog::Backlog backlog() {
    assert(eventLock()); auto result = gJournal.backlog(); eventUnlock(); return result;
}
static bool readBatch() {
    assert(eventLock()); bool ok = gJournal.nextBatch(batch); eventUnlock(); return ok;
}
static void uploadWorld(bool enroll = true) {
    Preferences::durable64.clear();
    collect(); world(true, true, uploadJournalConfig()); g_millis = 1000;
    LittleFS.mkdir(TRIP_DIR); SD.mkdir(TRIP_DIR);
    resetFaults(); gEventRetry = {}; gEnrollmentChecked = false;
    gContactTick = 0; gContactUptime = gLastContact = 0; gContactKnown = false;
    gNetRetryMs = gNetLastAttemptMs = 0; gNetRetryNow = false; gClockSet = true;
    g_httpCode = 200; g_httpHook = nullptr; g_httpResponseHook = nullptr;
    g_httpResponse.clear(); g_httpAutoAck = true; g_httpDeclaredSize = -2;
    g_httpConnectMs = g_httpWriteMs = g_httpHeaderMs = g_httpByteMs = 0;
    g_httpConnectTimeouts.clear(); g_httpReadTimeouts.clear(); g_httpRequests = 0;
    gEventTransportFailures = 0; gEventRevisionBlocked = false; gHaveEventSnapshot = false;
    for (unsigned i = 0; i < 3; ++i) gEventCapturedVersions[i] = gEventSentVersions[i] = 0;
    WiFi = WiFiStub(); WiFi.scanSsids = {WIFI_SSID}; WiFi.connectionStatus = WL_CONNECTED;
    serviceJournal(); // geometry and mounted metadata
    if (enroll) assert(enrollAt(100));
    Preferences::durable64["enroll"] = enroll ? 1 : 0;
}
static void records(unsigned count) {
    for (unsigned i = 0; i < count; ++i) { submit(); assert(eventLock()); gJournal.service(1); eventUnlock(); }
}
static void trip(bool complete = true, const char* name = "/trips/pending.gpx") {
    g_sdDisk.files[name] = complete ? "<gpx></gpx>" : "<gpx>";
}
static RuntimeFaults::Condition& eventCondition(unsigned code) {
    for (auto& slot : gEventConditions) if (slot.code == code) return slot;
    std::abort();
}
static size_t eventCount(const std::string& body) {
    size_t count = 0, pos = body.find("\"events\":[") + 10;
    while ((pos = body.find("\"schema_version\":1", pos)) != std::string::npos) { ++count; ++pos; }
    return count;
}
static size_t logLines(const char* text) {
    return std::count_if(Serial.log.begin(), Serial.log.end(), [text](const std::string& line) {
        return line.find(text) != std::string::npos;
    });
}
static uint64_t snapshotRevision(const std::string& body) {
    return std::stoull(body.substr(body.find("\"status_sequence\":") + 18));
}
static void recoveryCheckins() {
    for (int status : {-1, 401, 413, 400, 409, 503, 302, 200}) {
        uploadWorld();
        unsigned code = status < 0 ? 5003 : status == 401 ? 5004 : status == 413 ? 5005 :
                        status == 400 ? 5006 : status == 409 ? 5007 : status == 503 ? 5008 : status == 200 ? 5010 : 5009;
        eventHttpFault(status, status == 200 ? "parse" : nullptr);
        serviceJournal();
        drainEvents();
        assert(!eventCondition(code).episode && !eventSnapshotChanged() && !gEventRetry.delay);
        assert(g_httpBodies.size() == 3); // initial batch, empty recovery, clear record
        assert(eventCount(g_httpBodies[1]) == 0 && backlog().records == 0);
        assert(g_httpBodies[0].find("\"active\":[{\"code\":" + std::to_string(code)) != std::string::npos);
        assert(g_httpBodies.back().find("\"active\":[]") != std::string::npos);
        assert(snapshotRevision(g_httpBodies[1]) == snapshotRevision(g_httpBodies[0]) + 1);
        assert(snapshotRevision(g_httpBodies[2]) == snapshotRevision(g_httpBodies[1]));
        if (status == -1) transportRecovery = g_httpBodies;
    }
    // Empty recovery requests also get a fresh clear snapshot.
    uploadWorld(); eventHttpFault(503); serviceJournal();
    assert(readBatch()); assert(eventLock());
    assert(gJournal.acknowledge(batch, batch.ids, batch.count)); eventUnlock();
    drainEvents();
    assert(g_httpBodies.size() == 2 && eventCount(g_httpBodies[0]) == 0);
    assert(g_httpBodies.back().find("\"active\":[]") != std::string::npos);

    for (int blocked = 0; blocked < 4; ++blocked) {
        uploadWorld(); eventHttpFault(503); serviceJournal();
        g_httpResponseHook = [blocked] {
            if (blocked == 0) trip();
            if (blocked == 1) gNetHold = true;
            if (blocked == 2) gNetAbort = true;
            if (blocked == 3) g_millis += kDrainMs;
        };
        drainEvents(); assert(g_httpRequests == 1);
        assert(eventSnapshotChanged()); // deferred clear remains due next tick
    }
    // A failed follow-up stops immediately and keeps independent backoff.
    uploadWorld(); eventHttpFault(503); serviceJournal();
    gNetRetryMs = 240000;
    g_httpResponseHook = [] { if (g_httpRequests == 2) g_httpCode = 503; };
    drainEvents(); assert(g_httpRequests == 2 && gEventRetry.delay == 60000);
    assert(eventCondition(5008).episode && gNetRetryMs == 240000);
    drainEvents(); assert(g_httpRequests == 2);

    // Clearing the events target cannot clear the same trip-target fault.
    uploadWorld(); eventHttpFault(503);
    gNetFaults.event(Code::UPLOAD_SERVER_FAILED, millis()).enumeration("target", "trip").integer("http_status", 503).condition(true);
    serviceJournal(); drainEvents();
    assert(!eventCondition(5008).episode);
    assert(g_httpBodies.back().find("\"active\":[{\"code\":5008,") != std::string::npos);
    std::puts("Event upload: all transport/ack recovery check-ins, two revisions, empty posts, bounds, backoff and trip-target isolation passed");
}
static bool activeHas(const std::string& body, unsigned code) {
    size_t start = body.find("\"active\":["), end = body.find("],\"observed\":", start);
    assert(start != std::string::npos && end != std::string::npos);
    return body.substr(start, end - start).find("{\"code\":" + std::to_string(code) + ",") != std::string::npos;
}
// #896: a successful empty probe proves the connection and check-in, not the
// records, so the rejection it confirmed stays active and keeps its backoff.
static void rejectionProbes() {
    for (int rejected : {400, 409}) {
        unsigned kept = rejected == 400 ? 5006 : 5007;
        uploadWorld(); records(3); gEventRetry.maxEvents = 1;
        g_httpResponseHook = [rejected] { g_httpCode = eventCount(g_httpLastBody) ? rejected : 200; };
        uint32_t delay = 60000;
        for (unsigned round = 0; round < 3; ++round) {
            auto before = g_httpRequests;
            drainEvents();
            assert(g_httpRequests == before + 2); // record, then empty probe; no follow-up
            assert(eventCondition(kept).episode && gEventRetry.delay == delay);
            // From the second round on, the accepted probe reports the rejection.
            assert(activeHas(g_httpBodies.back(), kept) == (round > 0));
            g_millis += gEventRetry.delay; delay *= 2;
        }
        assert(gJournal.stats().dropped == 3);
        // A post with records clears it and refreshes the check-in in the same drain.
        g_httpResponseHook = nullptr; g_httpCode = 200;
        drainEvents();
        assert(!eventCondition(kept).episode && !gEventRetry.delay && !eventSnapshotChanged());
        assert(!activeHas(g_httpBodies.back(), kept) && backlog().records == 0);
    }
    // A probe after a connection fault clears that fault and sends one newer
    // check-in that still lists the confirmed rejection.
    uploadWorld(); records(2); g_httpCode = -1; drainEvents();
    assert(eventCondition(5003).episode);
    gEventRetry.maxEvents = 1; g_millis += gEventRetry.delay; g_httpCode = 200;
    g_httpResponseHook = [] { g_httpCode = eventCount(g_httpLastBody) ? 400 : 200; };
    auto before = g_httpRequests; drainEvents();
    assert(g_httpRequests == before + 3); // record, probe, newer check-in
    assert(!eventCondition(5003).episode && eventCondition(5006).episode);
    const auto& probe = g_httpBodies[g_httpBodies.size() - 2];
    const auto& checkin = g_httpBodies.back();
    assert(eventCount(checkin) == 0 && snapshotRevision(checkin) == snapshotRevision(probe) + 1);
    assert(activeHas(probe, 5003) && !activeHas(checkin, 5003) && activeHas(checkin, 5006));
    assert(gEventRetry.delay == 60000);
    std::puts("Event upload #896: rejection probes keep E5006/E5007 active with growing backoff; other events faults still clear passed");
}
static void rebootStores(bool sd) {
    gSdMounted = g_sdDisk.mounted = SD.cardPresent = sd;
    gTripFS = sd ? static_cast<fs::FS*>(&SD) : static_cast<fs::FS*>(&LittleFS);
    gJournal.~EventLog();
    new (&gJournal) EventLog(sd ? &gSdJournalFs : nullptr, &gFlashJournalFs, uploadJournalConfig(&gRevisionState));
    gJournalBoot = newJournalBoot();
    assert(gJournal.begin(gJournalBoot.id, gJournalBoot.counter, "test-card-cycle"));
    gJournalStarted = false; resetFaults(); gEventRetry = {};
    gEnrollmentChecked = false; gHaveEventSnapshot = false; gEventRevisionBlocked = false;
    submitJournalBoot(gJournal, ESP_RST_POWERON, PmuStartupResult(), millis());
    serviceJournal();
}
static void cardRemovalAndReturn() {
    uploadWorld(); records(1); drainEvents();
    cardLifecycle.push_back(g_httpBodies.front()); collect();
    rebootStores(false);
    gLoopFaults.event(diagnostics::Code::SD_UNAVAILABLE, millis()).condition(true); // real missing-SD hook
    serviceJournal(); records(2); drainEvents();
    assert(!g_httpBodies.empty() && backlog().records == 0);
    const auto missing = g_httpBodies.front();
    assert(missing.find("\"storage_backend\":\"littlefs\"") != std::string::npos);
    assert(missing.find("\"active\":[{\"code\":4001,") != std::string::npos);
    assert(eventCount(missing) == 4); // BOOT, E4001 and both flash notices
    cardLifecycle.push_back(missing); collect();
    records(2); // left on flash until the card returns; no SD writes exist
    rebootStores(true);
    gLoopFaults.event(diagnostics::Code::SD_UNAVAILABLE, millis()).condition(false);
    drainEvents();
    assert(!g_httpBodies.empty() && backlog().records == 0);
    assert(g_httpBodies.front().find("\"storage_backend\":\"sd\"") != std::string::npos);
    assert(g_httpBodies.size() == 2 && eventCount(g_httpBodies[0]) == 1 && eventCount(g_httpBodies[1]) == 2);
    for (const auto& body : g_httpBodies) cardLifecycle.push_back(body);
    std::puts("Event upload: SD -> no SD/LittleFS with active E4001 -> SD, flash history drained across boots passed");
}
static void mountedStoreFailures() {
    uploadWorld(); records(1); drainEvents();
    failedCardLifecycle.push_back(g_httpBodies.front()); collect();
    records(1); // retained on SD; it must not starve newer LittleFS events
    g_sdDisk.writesFail = true; // still mounted, reads initially work
    g_sdDisk.failNextOpens = 1;
    assert(!beginTrip(Fix{})); // production trip-create hook raises E4006
    serviceJournal(); records(2); serviceJournal(); // also persist the journal's E4008
    assert(eventSnapshot()); // LittleFS authority already works before reads fail
    assert(Preferences::durable64["revstate"] & 2);
    g_sdDisk.readsFail = true;
    drainEvents();
    assert(gSdMounted && g_httpBodies.size() == 1);
    const auto& failed = g_httpBodies.front();
    assert(eventCount(failed) == 4 && failed.find("\"code\":4006,") != std::string::npos);
    assert(eventCondition(4008).episode && failed.find("\"code\":4008,") != std::string::npos);
    assert(failed.find("\"storage_backend\":\"littlefs\"") != std::string::npos);
    assert(failed.find("\"active\":[{\"code\":4006,") != std::string::npos);
    assert(gJournal.stats().storageFailures > 0 && gJournal.stats().queued == 0);
    failedCardLifecycle.push_back(failed); collect();
    // A persistently unreadable SD cannot hide another flash batch next tick.
    records(1); drainEvents();
    assert(g_httpBodies.size() == 1 && eventCount(g_httpBodies.front()) == 1);
    failedCardLifecycle.push_back(g_httpBodies.front()); collect();
    g_sdDisk.writesFail = g_sdDisk.readsFail = false;
    tripWriteResult(SD, true, "write"); // measured-recovery hook, no pending trip
    serviceJournal(); assert(eventSnapshot()); // verify recovery of the failed SD revision metadata
    serviceJournal(); drainEvents(); // measured E4008 clear also reaches storage
    assert(g_httpBodies.size() == 1 && eventCount(g_httpBodies.front()) == 3);
    assert(!eventCondition(4008).episode);
    assert(!(Preferences::durable64["revstate"] & 6) && backlog().records == 0);
    failedCardLifecycle.push_back(g_httpBodies.front()); collect();

    // The symmetric failure must retain v1.00's healthy-SD behavior.
    uploadWorld(); g_disk.writesFail = true; records(2);
    g_disk.readsFail = true;
    assert(eventSnapshot()); serviceJournal(); drainEvents(); // persist metadata-failure E4008 on SD
    assert(g_httpBodies.size() == 1 && eventCount(g_httpBodies.front()) == 3);
    assert(g_httpBodies.front().find("\"storage_backend\":\"sd\"") != std::string::npos);
    assert(Preferences::durable64["revstate"] & 4);
    g_disk.writesFail = g_disk.readsFail = false;
    assert(eventSnapshot() && !(Preferences::durable64["revstate"] & 6));
    assert(!eventCondition(4008).episode); // verified flash metadata recovers its ack failure
    std::puts("Event upload: mounted SD write then read failure, real E4006 delivery, persistent-read progress, recovery/resync and healthy-SD/failed-LittleFS passed");
}
static void readOnlyAckFallback() {
    uploadWorld(); records(3);
    g_sdDisk.writesFail = true; records(2); // card remains mounted and readable
    serviceJournal(); // E4008 occupied a queue slot; persist the last flash notice too
    const auto episode = eventCondition(4008).episode;
    assert(episode && gJournal.stats().queued == 0);
    const auto retainedSd = g_sdDisk.files;
    auto unchangedSd = [&]() {
        assert(g_sdDisk.files == retainedSd && gJournal.stats().dropped == 0 && gJournal.stats().pendingLoss == 0);
        assert(gJournal.storageFault().active && eventCondition(4008).episode == episode);
        assert(gJournal.stats().queued == 0); // no raise/clear churn from failed acks
    };
    auto events = [](const std::string& body) { return body.substr(body.find("\"events\":")); };
    gNetRetryMs = 240000; gNetLastAttemptMs = 123;
    drainEvents();
    assert(g_httpBodies.size() == 1 && eventCount(g_httpBodies[0]) == 3);
    assert(backlog().records == 6 && gEventRetry.delay == 60000); // five notices plus E4008
    unchangedSd();
    const auto sdEvents = events(g_httpBodies[0]);
    drainEvents(); assert(g_httpBodies.size() == 1); // retain independent backoff
    g_millis += gEventRetry.delay - 1; drainEvents(); assert(g_httpBodies.size() == 1);
    ++g_millis; drainEvents();
    assert(g_httpBodies.size() == 3 && eventCount(g_httpBodies[1]) == 3);
    assert(events(g_httpBodies[2]) == sdEvents);
    const auto raised = events(g_httpBodies[1]);
    assert(raised.find("\"code\":4008,\"transition\":\"raise\"") != std::string::npos);
    assert(raised.find("\"operation\":\"write\",\"backend\":\"sd\"") != std::string::npos);
    assert(backlog().records == 3); // both flash notices and E4008 durably acknowledged
    unchangedSd();
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        records(2); g_millis += gEventRetry.delay;
        const auto before = g_httpBodies.size(); drainEvents();
        assert(g_httpBodies.size() == before + 2 && eventCount(g_httpBodies[before]) == 2);
        assert(events(g_httpBodies[before]).find("\"code\":4008,") == std::string::npos);
        assert(events(g_httpBodies[before + 1]) == sdEvents);
        assert(backlog().records == 3 && gEventRetry.delay == 60000);
        unchangedSd();
    }
    // Without a successful flash batch the same independent retry doubles.
    g_millis += gEventRetry.delay;
    auto before = g_httpBodies.size(); drainEvents();
    assert(g_httpBodies.size() == before + 1 && events(g_httpBodies.back()) == sdEvents);
    assert(gEventRetry.delay == 120000); unchangedSd();
    assert(gNetRetryMs == 240000 && gNetLastAttemptMs == 123);
    records(1); // still drains ahead of SD, even after snapshot metadata recovers
    before = g_httpBodies.size();
    g_sdDisk.writesFail = false; g_millis += gEventRetry.delay; drainEvents();
    assert(g_httpBodies.size() == before + 3 && !gEventRetry.delay && backlog().records == 0);
    assert(eventCount(g_httpBodies[before]) == 1 && events(g_httpBodies[before + 1]) == sdEvents);
    const auto cleared = events(g_httpBodies.back());
    assert(eventCount(g_httpBodies.back()) == 1 && !eventCondition(4008).episode && !gJournal.storageFault().active);
    assert(cleared.find("\"code\":4008,\"transition\":\"clear\"") != std::string::npos);
    assert(cleared.find("\"operation\":\"ack\",\"backend\":\"sd\"") != std::string::npos);
    const auto episodeId = std::string("\"episode_id\":\"") + gJournalBoot.id + ":" + std::to_string(episode) + "\"";
    assert(raised.find(episodeId) != std::string::npos && cleared.find(episodeId) != std::string::npos);
    assert(gNetRetryMs == 240000 && gNetLastAttemptMs == 123);
    // This drain captured its snapshot before metadata recovered. The next
    // opportunity publishes the clear without inventing another transition.
    before = g_httpBodies.size(); drainEvents();
    assert(g_httpBodies.size() == before + 1 && eventCount(g_httpBodies.back()) == 0);
    assert(g_httpBodies.back().find("\"active\":[]") != std::string::npos);
    // Reopening both journals proves that no flash batch can replay, and
    // the recovered card's original cursor has now persisted too.
    gJournal.~EventLog(); new (&gJournal) EventLog(&gSdJournalFs, &gFlashJournalFs, uploadJournalConfig(&gRevisionState));
    assert(gJournal.begin(gJournalBoot.id, 1, "test-ack-recovery"));
    assert(backlog().records == 0 && gJournal.stats().dropped == 0 && gJournal.stats().pendingLoss == 0);
    std::puts("Event upload: readable SD ack-save failure, repeated flash progress, unchanged SD cursor/loss, independent backoff and one E4008 raise/clear passed");
}
static void allocationFailure(bool missing) {
    uploadWorld();
    g_psramAvailable = !missing; g_psramAllocationFails = !missing;
    initEventUpload();
    assert(!gEventBuffers && gEventAllocationAttempted && g_psramAllocations == 1);
    assert(logLines("WARNING: diagnostics upload disabled:") == 1);
    // A later heap recovery must not retry or produce a warning storm.
    g_psramAvailable = true; g_psramAllocationFails = false;
    initEventUpload(); initEventUpload();
    assert(g_psramAllocations == 1 && !gEventBuffers);
    records(3);
    assert(backlog().records == 3 && !eventsDue() && !eventSnapshot());
    auto scans = WiFi.scans;
    for (unsigned i = 0; i < 10; ++i) { drainEvents(); netCycle(); }
    assert(g_httpRequests == 0 && WiFi.scans == scans && backlog().records == 3);
    assert(logLines("WARNING: diagnostics upload disabled:") == 1);
    trip(); netCycle();
    assert(!hasPending() && g_httpRequests == 1);
    assert(g_httpUrls[0].find("/v1/device-events") == std::string::npos);
    assert(backlog().records >= 3 && g_psramAllocations == 1);
    // Journal service still accepts and persists new events after GPX upload.
    records(1); assert(readBatch() && batch.ids[0].sequence == 1);
    assert(logLines("WARNING: diagnostics upload disabled:") == 1);
    std::puts("PSRAM failure: one allocation/warning, local journal retained, diagnostics/radio disabled, GPX uploads passed");
}
int main(int argc, char** argv) {
    if (argc > 1 && (!std::strcmp(argv[1], "--no-psram") || !std::strcmp(argv[1], "--alloc-failure"))) {
        allocationFailure(!std::strcmp(argv[1], "--no-psram")); return 0;
    }
    initEventUpload();
    assert(gEventBuffers && g_psramAllocations == 1);
    assert(g_psramAllocationBytes == sizeof(EventUploadBuffers));
    assert(g_psramAllocationCaps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    initEventUpload(); assert(g_psramAllocations == 1);
    if (debugMode()) {
        reportEventHeap();
        assert(logLines("Heap: internal 123456 free (largest 65536), PSRAM 8123456 free") == 1);
    }

    uploadWorld(); records(130); drainEvents();
    if (debugMode()) {
        assert(gEventHeapReported && logLines("Heap:") == 1);
    }

    assert(g_httpBodies.size() == 3 && eventCount(g_httpBodies[0]) == 64 &&
           eventCount(g_httpBodies[1]) == 64 && eventCount(g_httpBodies[2]) == 2);
    assert(backlog().records == 0);
    assert(g_httpHeaders[0].at("X-Device-Id") == DEVICE_ID);
    assert(g_httpHeaders[0].at("Content-Type") == "application/json");
    assert(g_httpHeaders[0].at("Authorization") == std::string("Bearer ") + AUTH_TOKEN);
    for (const auto& body : g_httpBodies) assert(body.size() <= kRequestBytes);
    std::puts("Event upload: 64-record batches, complete byte cap, headers, exact acks passed");

    // Worst-case full-size events plus every possible active/observed field.
    uploadWorld(); records(80);
    for (size_t i = 0; i < 14; ++i) gLoopFaults.event(static_cast<diagnostics::Code>(gLoopConditions[i].code), millis()).condition(true);
    for (unsigned i = 0; i < 5; ++i) gNetFaults.homeApAbsent();
    gNetFaults.event(diagnostics::Code::UPLOAD_SERVER_FAILED, millis()).enumeration("target", "trip").integer("http_status", 503).condition(true);
    gEventFaults.event(diagnostics::Code::UPLOAD_SERVER_FAILED, millis()).enumeration("target", "events").integer("http_status", 503).condition(true);
    assert(eventSnapshot());
    assert(std::strstr(gEventBuffers->snapshot,
        (std::string("\"firmware_version\":\"") + firmware::kVersion + "\"").c_str()));
    assert(std::strstr(gEventBuffers->snapshot, "\"5001\":5"));
    assert(std::strstr(gEventBuffers->snapshot, "\"active\":[{"));
    assert(std::strstr(gEventBuffers->snapshot, "\"observed\":["));
    assert(eventLock()); gJournal.service(16); eventUnlock(); drainEvents();
    assert(g_httpBodies[0].find("\"code\":5008") != std::string::npos);
    std::puts("Event upload: atomic task snapshots, active/observed merge and E5001 counter passed");

    // Bound the snapshot for all 64 slots, maximum numeric widths, and the
    // longest allowed version. Synthetic future codes need not be catalogued:
    // already accepted episodes are published without submitting new events.
    uploadWorld();
    RuntimeFaults::Condition maximum[64] = {};
    gLoopFaults.~RuntimeFaults(); new (&gLoopFaults) RuntimeFaults(gJournal, maximum, 64);
    for (unsigned i = 0; i < 64; ++i) {
        auto& slot = maximum[i];
        slot.code = 60000 + i; slot.observed = slot.desired = true;
        slot.episode = kMaxEventInteger; slot.acceptedMs = millis();
        gLoopFaults.event(static_cast<diagnostics::Code>(slot.code), millis()).condition(true);
    }
    gJournalBoot.counter = gContactUptime = kMaxEventInteger;
    assert(enrollAt(kMaxEventInteger - 1));
    assert(eventSnapshot() && gEventObservationCount == 64);
    // dropped_events and E5001 are currently zero (one digit); budget 19
    // digits for each, and the longer "littlefs" backend instead of "sd".
    size_t worstSnapshot = std::strlen(gEventBuffers->snapshot) +
        32 - std::strlen(firmware::kVersion) + 2 * 18 + 6;
    assert(worstSnapshot < sizeof(gEventBuffers->snapshot));
    assert(eventBody(0) && eventBody(0) <= kRequestBytes);
    std::printf("Event upload: 64-slot snapshot with maximum version <= %zu/6144 bytes passed\n", worstSnapshot);

    // Exercise the complete-envelope boundary independently of today's short
    // catalog records. Whitespace padding is valid JSON and canonicalizes back
    // to the actual journal record; all successful bodies go through Python.
    uploadWorld(); records(64);
    for (auto& slot : gLoopConditions) gLoopFaults.event(static_cast<diagnostics::Code>(slot.code), millis()).condition(true);
    assert(eventSnapshot()); assert(eventLock());
    assert(gJournal.nextBatch(gEventBuffers->batch)); eventUnlock();
    for (size_t i = 0; i < gEventBuffers->batch.count; ++i) {
        size_t size = std::strlen(gEventBuffers->batch.events[i]);
        std::memset(gEventBuffers->batch.events[i] + size, ' ', kEventBytes - size);
        gEventBuffers->batch.events[i][kEventBytes] = 0;
    }
    assert(eventBody(64) == 0); // <=64 events alone does not guarantee 32 KiB
    size_t fit = 64; while (!eventBody(fit)) --fit;
    assert(fit < 64 && eventBody(fit) <= kRequestBytes);
    requests.emplace_back(gEventBuffers->request);
    uploadWorld(); records(20); gEventRetry.eventBytes = 1024; drainEvents();
    assert(eventCount(g_httpBodies[0]) < 20 && backlog().records == 0);
    std::puts("Event upload: full 502-byte records, envelope overflow refusal and byte-limited batching passed");

    // Old persisted boot plus today's snapshot; retries preserve old IDs/JSON.
    uploadWorld(); records(3); std::string oldBoot = gJournalBoot.id;
    gJournal.~EventLog(); new (&gJournal) EventLog(&gSdJournalFs, &gFlashJournalFs, uploadJournalConfig(&gRevisionState));
    gJournalBoot = newJournalBoot();
    assert(gJournal.begin(gJournalBoot.id, gJournalBoot.counter, "test-new"));
    resetFaults(); drainEvents();
    assert(g_httpBodies[0].find(oldBoot) != std::string::npos && oldBoot != gJournalBoot.id);
    assert(g_httpBodies[0].find(gJournalBoot.id) != std::string::npos);
    std::puts("Event upload: old journal boot with new boot snapshot passed");

    // A newly finalized trip must win before the next diagnostics batch.
    uploadWorld(); records(130);
    g_httpResponseHook = [] { trip(); };
    drainEvents(); assert(g_httpRequests == 1 && hasPending());
    assert(backlog().records == 66);
    for (bool hold : {true, false}) {
        uploadWorld(); records(130);
        g_httpResponseHook = [hold] { if (hold) gNetHold = true; else gNetAbort = true; };
        drainEvents(); assert(g_httpRequests == 1);
        gNetHold = gNetAbort = false;
        assert(readBatch() && batch.ids[0].sequence == 1); // unvalidated reply retained
    }
    uploadWorld(); records(2); trip(false); drainEvents(); assert(g_httpRequests == 1); // #56
    uploadWorld(); records(2); trip(); drainEvents(); assert(g_httpRequests == 0);
    std::strcpy(gTripPath, "/trips/pending.gpx"); drainEvents(); assert(g_httpRequests == 1);
    std::puts("Event upload: mid-drain trip, hold/abort and eligible-before-counting stops passed");

    for (unsigned slow = 0; slow < 4; ++slow) {
        uploadWorld(); records(130);
        if (slow == 0) g_httpConnectMs = 20000;
        if (slow == 1) g_httpWriteMs = 20000;
        if (slow == 2) g_httpHeaderMs = 9000;
        if (slow == 3) g_httpByteMs = 100;
        uint32_t start = millis(); drainEvents();
        // The envelope exists even when connect times out before the stub can
        // record a wire request. Validate that complete generated body too.
        if (slow == 0) requests.emplace_back(gEventBuffers->request);
        assert(millis() - start <= kDrainMs);
        assert(backlog().records >= 66);
        assert(g_httpConnectTimeouts[0] <= kDrainMs);
        if (slow == 2) assert(g_httpConnectTimeouts.size() == 2 && g_httpConnectTimeouts[1] <= 1000);
        assert(gEventRetry.delay && gNetRetryMs == 0);
    }
    // Deadline wrap, a slow trickle, and reads that terminate exactly at budget.
    uploadWorld(); records(2); g_millis = UINT32_MAX - 4999; g_httpByteMs = 1000;
    uint32_t start = millis(); drainEvents(); assert(uint32_t(millis() - start) <= kDrainMs);
    assert(backlog().records >= 2 && readBatch() && batch.ids[0].sequence == 1);
    std::puts("Event upload: connect/write/header/trickle deadlines, remaining budget and rollover passed");

    for (int status : {-1, 401, 413, 400, 409, 503, 302}) {
        uploadWorld(); records(10); g_httpCode = status;
        gNetRetryMs = 240000; gNetLastAttemptMs = 123;
        drainEvents();
        unsigned code = status < 0 ? 5003 : status == 401 ? 5004 : status == 413 ? 5005 :
                        status == 400 ? 5006 : status == 409 ? 5007 : status == 503 ? 5008 : 5009;
        assert(eventCondition(code).episode);
        assert(gEventRetry.delay >= (status == 401 ? 3600000u : 60000u));
        assert(gNetRetryMs == 240000 && gNetLastAttemptMs == 123);
        assert(readBatch() && batch.ids[0].sequence == 1);
        assert(std::strstr(batch.events[0], "\"code\":1000"));
        auto requestsBefore = g_httpRequests;
        drainEvents(); assert(g_httpRequests == requestsBefore); // no recursive storm
        // GPX is allowed immediately despite diagnostic failure/backoff.
        trip(); g_httpCode = 200; gNetRetryMs = 0;
        netCycle(); assert(!hasPending() && gNetRetryMs == NET_TICK_MS);
        assert(gEventRetry.delay); // GPX did not reset diagnostic backoff
        g_millis += gEventRetry.delay;
        drainEvents(); assert(!gEventRetry.delay && !eventCondition(code).episode);
        if (status == 413) assert(gEventRetry.maxEvents == 32 && gEventRetry.eventBytes == 15 * 1024);
    }
    std::puts("Event upload: every HTTP failure class, bounded storms and independent trip/event retries passed");

    const char* invalid[] = {"broken", "{\"accepted\":[]}",
        "{\"accepted\":[{\"boot_id\":\"00000000000000000000000000000000\",\"sequence\":1}]}",
        "{\"accepted\":[],\"accepted\":[]}", "{\"accepted\":[]}junk"};
    for (auto reply : invalid) {
        uploadWorld(); records(2); g_httpAutoAck = false; g_httpResponse = reply;
        drainEvents(); assert(eventCondition(5010).episode);
        assert(readBatch() && batch.ids[0].sequence == 1 && batch.count >= 2);
        g_millis += gEventRetry.delay; g_httpAutoAck = true; drainEvents();
        assert(!eventCondition(5010).episode && backlog().records == 0);
    }
    uploadWorld(); records(2); g_httpResponseHook = [] {
        g_httpAutoAck = false;
        g_httpResponse = "{\"accepted\":[{\"boot_id\":\"" + std::string(gEventBuffers->batch.ids[0].bootId) +
            "\",\"sequence\":1},{\"boot_id\":\"" + std::string(gEventBuffers->batch.ids[0].bootId) + "\",\"sequence\":1}]}";
    };
    drainEvents(); assert(eventCondition(5010).episode);
    for (int size : {-1, 8193}) {
        uploadWorld(); records(1); g_httpDeclaredSize = size; drainEvents();
        assert(eventCondition(5010).episode && backlog().records >= 1);
    }
    // A valid 2xx may be 201; order of fields and IDs is not semantically significant.
    uploadWorld(); records(2); g_httpCode = 201;
    g_httpResponseHook = [] {
        g_httpAutoAck = false;
        std::string boot = gEventBuffers->batch.ids[0].bootId;
        g_httpResponse = "{ \"accepted\" : [{\"sequence\":2,\"boot_id\":\"" + boot +
            "\"},{\"sequence\":1,\"boot_id\":\"" + boot + "\"}] }";
    };
    drainEvents(); assert(backlog().records == 0);
    std::puts("Event upload: malformed/missing/extra/duplicate acks, full retry and 2xx/order semantics passed");

    for (int rejected : {400, 409}) {
        uploadWorld(); records(3); gEventRetry.maxEvents = 1;
        g_httpResponseHook = [rejected] { g_httpCode = eventCount(g_httpLastBody) ? rejected : 200; };
        drainEvents(); assert(g_httpRequests == 2);
        assert(eventCondition(rejected == 400 ? 5006 : 5007).episode); // #896
        assert(g_sdDisk.files.count("/diag/rejected"));
        gJournal.~EventLog(); new (&gJournal) EventLog(&gSdJournalFs, &gFlashJournalFs, uploadJournalConfig(&gRevisionState));
        assert(gJournal.begin(gJournalBoot.id, 1, "test-reopen"));
        assert(readBatch() && batch.ids[0].sequence == 2);
        assert(gJournal.stats().dropped == 1 && gJournal.stats().pendingLoss == 1);
        // A snapshot conflict is not evidence against an event; no isolation.
        uploadWorld(); records(3); gEventRetry.maxEvents = 1; g_httpCode = rejected;
        drainEvents(); assert(!g_sdDisk.files.count("/diag/rejected"));
        assert(readBatch() && batch.ids[0].sequence == 1);
        if (rejected == 409) {
            uint64_t revision = 0;
            assert(eventLock()); assert(!gJournal.allocateStatusSequence(revision)); eventUnlock();
        }
    }
    std::puts("Event upload: durable singleton isolation only after empty snapshot probe; loss survives reopen passed");

    uploadWorld();
    // Prime the same observations a successful connection publishes.
    observeNetworkStack(4096); eventHttpFault(200); assert(eventSnapshot());
    eventSnapshotAccepted(); serverContact(); netCycle(); assert(g_httpRequests == 0);
    g_millis += kHeartbeatMs - 1; netCycle(); assert(g_httpRequests == 0);
    ++g_millis; netCycle(); assert(g_httpRequests == 1 && eventCount(g_httpBodies[0]) == 0);
    netCycle(); assert(g_httpRequests == 1);
    // Recovery publishes a newer clear snapshot in this same drain.
    uploadWorld(); records(1); g_httpCode = 503; drainEvents();
    g_millis += gEventRetry.delay; g_httpCode = 200; drainEvents();
    assert(backlog().records == 0 && !eventSnapshotChanged());
    auto recoveryRequests = g_httpRequests; netCycle();
    assert(g_httpRequests == recoveryRequests && !eventSnapshotChanged());
    uploadWorld(); g_httpCode = 503; netCycle(); assert(gEventRetry.delay);
    auto scans = WiFi.scans; netCycle(); assert(WiFi.scans == scans);
    uploadWorld(); records(2); WiFi.scanSsids.clear(); netCycle();
    assert(gEventRetry.delay && gNetRetryMs == 0);
    scans = WiFi.scans; for (int i = 0; i < 10; ++i) netCycle(); assert(WiFi.scans == scans);
    assert(readBatch() && batch.ids[0].sequence == 1);
    std::puts("Event upload: 24 h heartbeat, success contact refresh and absent-server radio backoff passed");

    // Explicit one-use enrollment; flash remains authority after losing the card.
    uploadWorld(false); records(1); drainEvents(); assert(g_httpRequests == 1);
    assert(Preferences::durable64["enroll"] == 1);
    g_sdDisk.files.erase("/diag/ack-0"); g_sdDisk.files.erase("/diag/ack-1");
    gJournal.~EventLog(); new (&gJournal) EventLog(&gSdJournalFs, &gFlashJournalFs, uploadJournalConfig(&gRevisionState));
    assert(gJournal.begin(gJournalBoot.id, 1, "test-recovery"));
    gEnrollmentChecked = false; gEventRetry = {}; auto before = g_httpRequests;
    drainEvents(); assert(g_httpRequests > before); // blank card adopts the flash revision
    g_sdDisk.files.erase("/diag/ack-0"); g_sdDisk.files.erase("/diag/ack-1");
    g_disk.files.erase("/diag/ack-0"); g_disk.files.erase("/diag/ack-1");
    gJournal.~EventLog(); new (&gJournal) EventLog(&gSdJournalFs, &gFlashJournalFs, uploadJournalConfig(&gRevisionState));
    assert(gJournal.begin(gJournalBoot.id, 1, "test-no-authority"));
    gEnrollmentChecked = false; gEventRetry = {}; before = g_httpRequests;
    drainEvents(); assert(g_httpRequests == before && gEventRetry.delay);
    trip(); gNetRetryMs = 0; netCycle(); assert(!hasPending());
    std::puts("Event upload: one-use enrollment, card adoption, total authority loss and GPX independence passed");
    collect(); cardRemovalAndReturn(); collect();
    mountedStoreFailures(); collect();
    readOnlyAckFallback(); collect();
    // Refusal is actionable even when the flash copy cannot be read on a PC,
    // and does not consume the one-use ID when no store save succeeds (#805).
    uploadWorld(); Preferences::durable64["enroll"] = 0;
    assert(enrollAt(321)); drainEvents();
    assert(logLines("local minimum high-water 321") == 1);
    assert(Preferences::durable64["enroll"] == 0);

    // Issue #805: preloading stores during enrollment still yields to core-1
    // FS_LOCK demand without consuming the ID or setting gEnrollmentChecked,
    // so the next snapshot retries and succeeds once demand clears.
    uploadWorld(false); records(2);
    gJournal.invalidateStorage();
    gSdJournalIo.onListEntry = [] { gFsDemand.store(1); };
    drainEvents();
    gSdJournalIo.onListEntry = nullptr; gFsDemand.store(0);
    assert(!gEnrollmentChecked && Preferences::durable64["enroll"] == 0);
    assert(!Preferences::durable64.count("revstate") && g_httpRequests == 0);
    gEventRetry = {}; drainEvents();
    assert(gEnrollmentChecked && Preferences::durable64["enroll"] == 1);
    assert(!(Preferences::durable64["revstate"] & 7) && g_httpRequests >= 1 && backlog().records == 0);

    // Issue #805: shutdown abort skips enrollment without setting
    // gEnrollmentChecked or touching NVS; enrollment runs once abort clears.
    uploadWorld(false); records(1);
    gNetAbort.store(true);
    assert(xSemaphoreTake(gFsMutex, 0) == pdPASS);
    enrollEventRevision();
    xSemaphoreGive(gFsMutex);
    assert(!gEnrollmentChecked && Preferences::durable64["enroll"] == 0);
    assert(!Preferences::durable64.count("revstate"));
    gNetAbort.store(false);
    drainEvents();
    assert(gEnrollmentChecked && Preferences::durable64["enroll"] == 1);
    assert(!(Preferences::durable64["revstate"] & 7) && g_httpRequests >= 1 && backlog().records == 0);

    // Issue #805: once stores are loaded, core-1 FS_LOCK demand arriving
    // during the bounded metadata commit cannot cancel either store save or
    // leave diagnostics suspended; total store write failure leaves the ID
    // unconsumed for retry after storage recovers.
    uploadWorld(false); records(1);
    g_sdDisk.onRead = [] { gFsDemand.store(1); };
    g_disk.onRead = [] { gFsDemand.store(1); };
    drainEvents();
    g_sdDisk.onRead = nullptr; g_disk.onRead = nullptr; gFsDemand.store(0);
    assert(Preferences::durable64["enroll"] == 1);
    assert(!(Preferences::durable64["revstate"] & 7));
    gEventRetry = {}; drainEvents();
    assert(g_httpRequests >= 1 && backlog().records == 0);

    uploadWorld(false); records(1);
    g_sdDisk.writesFail = g_disk.writesFail = true;
    drainEvents();
    assert(Preferences::durable64["enroll"] == 0 && g_httpRequests == 0);
    g_sdDisk.writesFail = g_disk.writesFail = false;
    gEnrollmentChecked = false; gEventRetry = {};
    drainEvents();
    assert(Preferences::durable64["enroll"] == 1 && g_httpRequests >= 1 && backlog().records == 0);

    // When journal enrollment succeeds but recording diag/enroll in NVS fails,
    // warn the operator to remove the enrollment defines and reflash so later
    // boots do not retry enrollment against advanced revisions.
    uploadWorld(false); records(1);
    Preferences::failWrite64Key = "enroll";
    drainEvents();
    Preferences::failWrite64Key.clear();
    assert(Preferences::durable64["enroll"] == 0 && !(Preferences::durable64["revstate"] & 7));
    assert(g_httpRequests >= 1 && backlog().records == 0);
    assert(logLines("Remove DIAGNOSTICS_ENROLLMENT_ID and DIAGNOSTICS_STATUS_HIGH_WATER from secrets.h and reflash") == 1);
    std::puts("Event upload #805: enrollment defers preload, skips gNetAbort, protects bounded commit, consumes ID on save and warns on NVS failure passed");
    recoveryCheckins();
    rejectionProbes();
    collect();
    if (debugMode()) {
        assert(gEventHeapReported && logLines("Heap:") == 0); // no repeated post-attempt reports
    }

    assert(g_psramAllocations == 1); // all drains/retries reused the boot allocation
    if (argc > 1) for (const auto& body : requests) std::printf("REQUEST %s\n", body.c_str());
    if (argc > 1) for (const auto& body : cardLifecycle) std::printf("CARD_CYCLE %s\n", body.c_str());
    if (argc > 1) for (const auto& body : failedCardLifecycle) std::printf("FAILED_CARD %s\n", body.c_str());
    if (argc > 1) for (const auto& body : transportRecovery) std::printf("TRANSPORT_RECOVERY %s\n", body.c_str());
    std::printf("Event upload: %zu complete firmware requests; PSRAM Batch=%zu request=%zu snapshot=%zu ack=%zu bytes\n",
        requests.size(), sizeof(gEventBuffers->batch), sizeof(gEventBuffers->request), sizeof(gEventBuffers->snapshot), sizeof(gEventBuffers->ack));
    std::printf("PSRAM observations=%zu copy=%zu workspace=%zu bytes (host ABI)\n",
        sizeof(gEventBuffers->observations), sizeof(gEventBuffers->copy), sizeof(EventUploadBuffers));
}
