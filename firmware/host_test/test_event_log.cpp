// Fault-injected journal tests use only standard C++: no Arduino or real media.
#include "event_log.h"
#include <cassert>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
using namespace diagnostics;
static const char* boot1 = "00000000000000000000000000000001";
static const char* boot2 = "00000000000000000000000000000002";
struct MemoryRevisionState : StatusRevisionState {
    uint64_t state = 0;
    size_t writes = 0;
    bool failRead = false, failWrite = false, missing = true;
    Read read(uint64_t& value) override {
        value = state; return failRead ? Read::Error : missing ? Read::Missing : Read::Ready;
    }
    bool write(uint64_t value) override {
        ++writes; if (failWrite) return false; state = value; missing = false; return true;
    }
};
static MemoryRevisionState revisionState;

struct MemoryFs : EventLogFs {
    std::map<std::string, std::string> files;
    bool mounted = true, readOnly = false, failOpen = false, failRename = false;
    bool failRemove = false, failRead = false, failList = false, failNotice = false, failClose = false;
    bool failMetaReadBack = false, deferredFlag = false;
    size_t capacity = SIZE_MAX, tear = SIZE_MAX, deferListAfter = SIZE_MAX;
    std::string tearPath, failReadPath;
    uint32_t failReadAfter = 0;
    size_t writes = 0, calls = 0, lists = 0, listEntriesVisited = 0, reads = 0;
    size_t allocationUnit = 1, peakAllocated = 0;
    bool begin() override { ++calls; deferredFlag = false; return mounted; }
    bool available() const override { return mounted; }
    bool deferred() const override { return deferredFlag; }
    Result list(size_t skip, ListVisitor visitor, void* context) override {
        ++calls; ++lists; deferredFlag = false;
        if (!visitor || !mounted || failList) return Result::Error;
        size_t index = 0, visited = 0;
        for (const auto& file : files) {
            if (index++ < skip) continue;
            if (visited >= deferListAfter) { deferredFlag = true; return Result::Deferred; }
            Entry entry{};
            std::snprintf(entry.name, sizeof(entry.name), "%s", file.first.c_str() + 6);
            entry.size = static_cast<uint32_t>(file.second.size());
            ++visited; ++listEntriesVisited;
            if (!visitor(context, entry)) return Result::Error;
        }
        return index < skip ? Result::Error : Result::Ok;
    }
    bool read(const char* path, uint32_t offset, void* data, size_t size) override {
        ++calls; ++reads; deferredFlag = false;
        if (failMetaReadBack && std::strstr(path, "/diag/ack-")) {
            failMetaReadBack = false; deferredFlag = true; return false;
        }
        auto it = files.find(path);
        if (!mounted || failRead || (path == failReadPath && offset >= failReadAfter) ||
            it == files.end() || offset + size > it->second.size()) return false;
        std::memcpy(data, it->second.data() + offset, size); return true;
    }
    size_t used() const { size_t bytes = 0; for (const auto& file : files) bytes += file.second.size(); return bytes; }
    size_t allocated() const {
        size_t bytes = 0;
        for (const auto& file : files) bytes += (file.second.size() + allocationUnit - 1) / allocationUnit * allocationUnit;
        return bytes;
    }
    bool write(const char* path, const void* data, size_t size, bool append) override {
        ++calls; ++writes;
        if (!mounted || readOnly || failOpen) return false;
        std::string value(static_cast<const char*>(data), size);
        if (failNotice && value.find("\"code\":4009,") != std::string::npos) return false;
        size_t n = size;
        bool torn = tear != SIZE_MAX && (tearPath.empty() || std::string(path).find(tearPath) != std::string::npos);
        if (torn) n = std::min(n, tear);
        size_t old = files.count(path) ? files[path].size() : 0;
        size_t base = used() - (append ? 0 : old);
        n = std::min(n, capacity > base ? capacity - base : 0);
        if (!append) files[path].clear();
        files[path].append(value.data(), n);
        peakAllocated = std::max(peakAllocated, allocated());
        if (torn) { tear = SIZE_MAX; tearPath.clear(); }
        if (failClose && std::string(path).find("seg-") != std::string::npos) { failClose = false; return false; }
        return n == size;
    }
    bool rename(const char* from, const char* to) override {
        ++calls;
        if (!mounted || readOnly || failRename || !files.count(from) || files.count(to)) return false;
        files[to] = files[from]; files.erase(from); return true;
    }
    bool remove(const char* path) override {
        ++calls;
        if (!mounted || readOnly || failRemove) return false;
        return files.erase(path) == 1;
    }
    std::vector<std::string> segments() const {
        std::vector<std::string> result;
        for (const auto& pair : files) if (pair.first.find("/diag/seg-") == 0) result.push_back(pair.first);
        return result;
    }
};
static std::unique_ptr<EventLog> logger(MemoryFs* sd, MemoryFs* flash = nullptr,
                                      const char* boot = boot1, uint32_t quota = kSdJournalQuota,
                                      uint32_t segment = kJournalSegmentBytes) {
    EventLog::Config config; config.sdQuota = quota; config.segmentBytes = segment;
    config.sdCluster = 1; // byte-granular synthetic quotas; physical-media tests use defaults
    config.revisionState = &revisionState;
    auto result = std::unique_ptr<EventLog>(new EventLog(sd, flash, config));
    assert(result->begin(boot, 1, "test-1")); return result;
}
static EventInput notice() { EventInput input; input.code = 1000; return input; }
static void add(EventLog& log, size_t n = 1) {
    for (size_t i = 0; i < n; ++i) { assert(log.submit(notice()) == EventLog::Submit::Accepted); log.service(1); }
}
static EventLog::Batch batch;
static size_t read(EventLog& log, size_t limit = 64) { assert(log.nextBatch(batch, limit)); return batch.count; }
static void ack(EventLog& log) { assert(log.acknowledge(batch, batch.ids, batch.count)); }
static void metadataNumber(std::string& data, size_t offset, uint64_t value, size_t bytes = 8) {
    for (size_t i = 0; i < bytes; ++i) data[offset + i] = static_cast<char>(value >> (8 * i));
    uint32_t crc = EventLog::crc32(data.data(), 76);
    for (size_t i = 0; i < 4; ++i) data[76 + i] = static_cast<char>(crc >> (8 * i));
}

static void protocolInputs() {
    // Python sends authoritative catalog cases; export REAL nextBatch JSON.
    MemoryFs sd; auto log = logger(&sd);
    std::string line;
    while (std::getline(std::cin, line)) {
        std::istringstream in(line);
        int code, mode, type, valid; std::string key, value;
        in >> code >> mode >> key >> type >> value >> valid;
        EventInput input; input.code = static_cast<uint16_t>(code);
        input.transition = mode ? EventTransition::Raise : EventTransition::Notice;
        if (key != "-") {
            input.contextCount = 1;
            input.context[0] = type == 0 ? EventContext::integer(key.c_str(), std::stoll(value)) :
                               type == 1 ? EventContext::boolean(key.c_str(), value == "true") :
                                           EventContext::enumeration(key.c_str(), value.c_str());
        }
        auto result = log->submit(input);
        if (!valid) {
            assert(result == EventLog::Submit::Invalid);
            assert(read(*log) == 0);
            std::cout << "invalid\n";
            continue;
        }
        assert(result == EventLog::Submit::Accepted); log->service(1);
        assert(read(*log) == 1); std::cout << batch.events[0] << '\n'; ack(*log);
    }
}
static void invalidAccounting() {
    EventLog unstarted(nullptr, nullptr);
    assert(unstarted.submit(notice()) == EventLog::Submit::Invalid);
    assert(unstarted.stats().invalidSubmits == 1);
    MemoryFs sd; auto log = logger(&sd);
    auto bad = notice(); bad.code = 7001; // server-only code
    assert(log->submit(bad) == EventLog::Submit::Invalid);
    bad = notice(); bad.contextCount = 1;
    bad.context[0] = EventContext::integer("battery_mv", 6001);
    assert(log->submit(bad) == EventLog::Submit::Invalid);
    bad.context[0] = EventContext::enumeration("reset_reason", "invalid");
    assert(log->submit(bad) == EventLog::Submit::Invalid);
    assert(log->stats().invalidSubmits == 3);
    assert(log->stats().dropped == 0 && log->stats().pendingLoss == 0 && log->stats().queued == 0);
    assert(sd.calls == 0); // local accounting does not touch disk or create events
    std::thread producers[2];
    for (auto& producer : producers) producer = std::thread([&] {
        for (unsigned i = 0; i < 100; ++i) {
            EventLog::Submit result;
            do { result = log->submit(bad); } while (result == EventLog::Submit::Busy);
            assert(result == EventLog::Submit::Invalid);
        }
    });
    for (auto& producer : producers) producer.join();
    assert(log->stats().invalidSubmits == 203);
    // Invalid attempts leave the next accepted event's wire identity alone.
    EventIdentity id; assert(log->submit(notice(), &id) == EventLog::Submit::Accepted);
    assert(id.sequence == 1);
    log->service(); assert(read(*log) >= 1);
    assert(log->stats().invalidSubmits == 203);
    auto reboot = logger(&sd, nullptr, boot2);
    assert(reboot->stats().invalidSubmits == 0); // never persisted
}
static void basicAndIdentity() {
    MemoryFs sd; auto log = logger(&sd, nullptr, boot1, kSdJournalQuota, 700);
    assert(EventLog::crc32("123456789", 9) == 0xcbf43926);
    size_t calls = sd.calls;
    EventIdentity id;
    assert(log->submit(notice(), &id) == EventLog::Submit::Accepted);
    assert(sd.calls == calls && id.sequence == 1 && !std::strcmp(id.bootId, boot1));
    log->service(); assert(read(*log) == 1);
    std::string first = batch.events[0];
    assert(read(*log) == 1 && first == batch.events[0]);
    add(*log, 3); assert(sd.segments().size() >= 2);
    auto reboot = logger(&sd, nullptr, boot2);
    assert(read(*reboot) == 4 && first == batch.events[0]);
    assert(!std::strcmp(batch.ids[0].bootId, boot1) && batch.ids[0].sequence == 1);
    ack(*reboot);
    auto again = logger(&sd, nullptr, boot2); assert(read(*again) == 0);
    add(*again); assert(read(*again) == 1 && !std::strcmp(batch.ids[0].bootId, boot2));
    // A clean .open is reused across boot boundaries, no per-boot directory.
    const auto& shared = sd.files[sd.segments().back()];
    assert(shared.find(boot1) != std::string::npos && shared.find(boot2) != std::string::npos);
    assert(std::strstr(batch.events[0], "\"utc_ms\":null,\"time_source\":\"unknown\",\"sync_age_ms\":null"));
}
static void cachedAppendCost() {
    MemoryFs sd; auto log = logger(&sd); add(*log);
    for (size_t i = 0; i < 200; ++i) {
        size_t calls = sd.calls, lists = sd.lists, reads = sd.reads;
        add(*log);
        assert(sd.calls - calls == 1 && sd.lists == lists && sd.reads == reads);
    }
    assert(sd.segments().size() == 1 && sd.files[sd.segments()[0]].size() > 50 * 1024);
    // A failed close can leave a complete frame. Invalidate both inventory and
    // tail validation; retry scans it and retains the same event identity.
    sd.failClose = true; sd.failList = true;
    add(*log); assert(log->stats().queued == 1);
    size_t calls = sd.calls, lists = sd.lists, reads = sd.reads;
    sd.failList = false; log->service(1);
    assert(log->stats().queued == 0 && sd.calls - calls > 200);
    assert(sd.lists > lists && sd.reads - reads >= 202);
    calls = sd.calls; add(*log); assert(sd.calls - calls == 1);

    // A torn prefix must be sealed after recovery, never reused for appending.
    std::string old = sd.segments().back();
    sd.tear = 20; sd.tearPath = "seg-"; sd.failList = true;
    add(*log); std::string damaged = sd.files[old];
    sd.failList = false; log->service(1);
    std::string sealed = old.substr(0, old.size() - 4) + "ready";
    assert(!sd.files.count(old) && sd.files[sealed] == damaged);
    assert(sd.segments().size() == 2);
    calls = sd.calls; add(*log); assert(sd.calls - calls == 1);
    std::cout << "EventLog steady append: 1 fs call (write), early and >50 KiB tail; recovery rescans\n";
}
static void tornAndDamagedFrames() {
    MemoryFs sd; auto log = logger(&sd, nullptr, boot1, kSdJournalQuota, 700);
    add(*log); sd.tear = 80; sd.tearPath = "seg-";
    assert(log->submit(notice()) == EventLog::Submit::Accepted); log->service(1);
    assert(log->stats().queued == 1);
    log->service(1); add(*log, 3);
    assert(read(*log) == 5); // damaged tail did not hide subsequent .ready files
    assert(batch.ids[0].sequence == 1 && batch.ids[1].sequence == 2);
    ack(*log); assert(log->stats().dropped == 1); // explicit corruption loss

    MemoryFs middle; auto other = logger(&middle, nullptr, boot1, kSdJournalQuota, 1100);
    add(*other, 8);
    auto paths = middle.segments(); auto& first = middle.files[paths[0]];
    size_t second = first.find('\n') + 1; assert(second < first.size()); first[second + 10] ^= 1;
    auto reboot = logger(&middle, nullptr, boot2);
    assert(read(*reboot) == 7 && batch.ids[1].sequence == 3 && batch.ids[6].sequence == 8);
    ack(*reboot); assert(reboot->stats().dropped == 1);
    // Oversize garbage, including plausible suffixes, cannot turn into a frame.
    MemoryFs garbage; garbage.files["/diag/seg-00000001.ready"] = std::string(4096, 'x') + "\n";
    auto later = logger(&garbage); add(*later); assert(read(*later) == 1);
}
static void ackRecovery() {
    MemoryFs sd; auto log = logger(&sd); add(*log, 3);
    assert(read(*log, 1) == 1); ack(*log);
    assert(read(*log, 1) == 1 && batch.ids[0].sequence == 2);
    sd.tear = 31; sd.tearPath = "ack-";
    assert(!log->acknowledge(batch, batch.ids, batch.count));
    size_t lists = sd.lists;
    assert(read(*log) == 2 && sd.lists > lists); // failed metadata write reloads inventory/slots
    auto reboot = logger(&sd, nullptr, boot2);
    assert(read(*reboot) == 2 && batch.ids[0].sequence == 2); ack(*reboot);
    auto saved = sd;
    for (auto& item : sd.files) if (item.first.find("ack-") != std::string::npos) item.second[40] ^= 1;
    auto corrupt = logger(&sd, nullptr, boot2); assert(read(*corrupt) == 3);
    // Response verification: missing/extra/unexpected/duplicate IDs retain all.
    assert(!corrupt->acknowledge(batch, batch.ids, 2));
    EventIdentity accepted[3]; std::copy(batch.ids, batch.ids + 3, accepted);
    accepted[1] = accepted[0]; assert(!corrupt->acknowledge(batch, accepted, 3));
    accepted[1] = batch.ids[1]; accepted[2].sequence = 999;
    assert(!corrupt->acknowledge(batch, accepted, 3));
    std::copy(batch.ids, batch.ids + 3, accepted); std::swap(accepted[0], accepted[2]);
    assert(corrupt->acknowledge(batch, accepted, 3));
    auto restored = logger(&saved, nullptr, boot2); assert(read(*restored) == 0);
    // Every torn prefix of the next slot recovers the older committed cursor.
    for (size_t prefix = 0; prefix < 80; ++prefix) {
        MemoryFs torn; auto writer = logger(&torn); add(*writer, 3);
        assert(read(*writer, 1) == 1); ack(*writer);
        assert(read(*writer, 1) == 1);
        torn.tear = prefix; torn.tearPath = "ack-";
        assert(!writer->acknowledge(batch, batch.ids, batch.count));
        auto recovered = logger(&torn, nullptr, boot2);
        assert(read(*recovered) == 2 && batch.ids[0].sequence == 2);
    }
}
static void overflowAndFailure() {
    MemoryFs sd; sd.readOnly = true; auto log = logger(&sd);
    for (size_t i = 0; i < kEventQueueSize; ++i) assert(log->submit(notice()) == EventLog::Submit::Accepted);
    for (size_t i = 0; i < 7; ++i) assert(log->submit(notice()) == EventLog::Submit::Full);
    assert(log->stats().dropped == 7); log->service();
    assert(log->stats().queued == kEventQueueSize && sd.segments().empty());
    assert(read(*log) == kEventQueueSize); // RAM can still upload
    sd.readOnly = false; sd.failNotice = true; log->service(16);
    assert(log->stats().queued == 0 && log->stats().dropped == 7 && log->stats().pendingLoss == 7);
    size_t files = sd.files.size();
    for (size_t i = 0; i < 10; ++i) log->service();
    assert(log->stats().dropped == 7 && log->stats().pendingLoss == 7 && sd.files.size() == files);
    sd.failNotice = false; log->service();
    assert(log->stats().pendingLoss == 0 && read(*log) == kEventQueueSize + 1);
    size_t notices = 0;
    for (size_t i = 0; i < batch.count; ++i) if (std::strstr(batch.events[i], "\"code\":4009,")) {
        ++notices; assert(std::strstr(batch.events[i], "\"count\":7"));
    }
    assert(notices == 1 && batch.ids[batch.count - 1].sequence == kEventQueueSize + 1);
    ack(*log); log->service(); assert(read(*log) == 0);
    auto reboot = logger(&sd, nullptr, boot2); read(*reboot); assert(reboot->stats().dropped == 7);

    MemoryFs full; full.capacity = 160; auto bounded = logger(&full);
    add(*bounded, 1); assert(bounded->stats().queued == 1);
    full.capacity = SIZE_MAX; bounded->service(); assert(read(*bounded) == 1);
    // An ambiguous durable close is retried under the original event ID.
    MemoryFs close; close.failClose = true; auto uncertain = logger(&close);
    add(*uncertain); assert(uncertain->stats().queued == 1);
    uncertain->service(); assert(read(*uncertain) == 1 && batch.ids[0].sequence == 1); ack(*uncertain);
    assert(read(*uncertain) == 0);
}
static void fallbackAndFsFailures() {
    MemoryFs sd, flash; sd.mounted = false;
    auto log = logger(&sd, &flash); add(*log); assert(log->stats().backend == EventLog::Backend::LittleFs);
    flash.readOnly = true; add(*log); assert(log->stats().backend == EventLog::Backend::Ram);
    assert(log->stats().queued == 1);
    sd.mounted = true; log->service(); assert(log->stats().backend == EventLog::Backend::Sd);
    assert(read(*log) == 1 && batch.ids[0].sequence == 2); ack(*log);
    assert(read(*log) == 1 && batch.ids[0].sequence == 1);
    assert(!log->acknowledge(batch, batch.ids, batch.count));
    flash.readOnly = false; ack(*log);
    assert(log->acknowledge(batch, batch.ids, batch.count) == false); // consumed ticket

    MemoryFs broken, reserve; broken.failOpen = true;
    auto fails = logger(&broken, &reserve); add(*fails); assert(reserve.segments().size() == 1);
    MemoryFs rename; auto rolls = logger(&rename, nullptr, boot1, kSdJournalQuota, 512);
    add(*rolls); rename.failRename = true;
    size_t lists = rename.lists; add(*rolls);
    assert(rolls->stats().queued == 1 && rename.lists > lists);
    rename.failRename = false; rolls->service(); assert(read(*rolls) == 2);
    rename.failRead = true; assert(read(*rolls) == 0 && !batch.ticket); rename.failRead = false;
    rename.failList = true; rolls->service(); rename.failList = false;
    assert(rolls->stats().storageFailures > 0);
}
static void quotaAndRetention() {
    MemoryFs sd; auto log = logger(&sd, nullptr, boot1, 1600, 700);
    add(*log, 20);
    assert(sd.used() <= 1600 && log->stats().dropped > 0);
    assert(read(*log) > 0);
    uint64_t prior = 0;
    for (size_t i = 0; i < batch.count; ++i) {
        assert(batch.ids[i].sequence > prior); prior = batch.ids[i].sequence;
    }
    assert(batch.ids[0].sequence > 1); // oldest unacknowledged segments evicted first
    ack(*log);
    auto reboot = logger(&sd, nullptr, boot2, 1600, 700); read(*reboot);
    assert(reboot->stats().dropped > 0);
    // An acked segment is normally reclaimed, with no loss notice.
    MemoryFs retained; auto normal = logger(&retained, nullptr, boot1, 1800, 700);
    add(*normal, 2); assert(read(*normal) == 2); ack(*normal); add(*normal, 3);
    assert(normal->stats().dropped == 0 && retained.used() <= 1800);
    assert(!retained.files.count("/diag/seg-00000001.ready"));
    // Failed removal after loss metadata commit survives reboot; no double count.
    MemoryFs removal; auto failed = logger(&removal, nullptr, boot1, 1000, 512);
    add(*failed, 2); removal.failRemove = true;
    size_t lists = removal.lists; add(*failed); assert(removal.lists > lists);
    uint64_t lost = failed->stats().dropped; assert(lost > 0);
    removal.failRemove = false;
    auto recovered = logger(&removal, nullptr, boot2, 1000, 512); recovered->service(0);
    read(*recovered); assert(recovered->stats().dropped == lost);
    // The fallback includes both ack slots and 4 KiB rounding, even during writes.
    MemoryFs unavailable, small; unavailable.mounted = false;
    small.allocationUnit = 4096;
    auto flash = logger(&unavailable, &small);
    for (size_t i = 0; i < 400; ++i) {
        add(*flash);
        assert(small.allocated() <= kLittleFsJournalReserve && small.peakAllocated <= kLittleFsJournalReserve);
    }
    assert(small.files.count("/diag/ack-0") && small.files.count("/diag/ack-1"));
    assert(flash->stats().dropped > 0);
    // Existing unknown and oversized metadata files also consume whole blocks.
    MemoryFs rounded; rounded.allocationUnit = 4096;
    rounded.files["/diag/unknown"] = "x";
    rounded.files["/diag/ack-0"] = std::string(4097, 'x');
    auto recover = logger(nullptr, &rounded);
    for (size_t i = 0; i < 400; ++i) add(*recover);
    assert(rounded.files["/diag/unknown"] == "x" && rounded.peakAllocated <= kLittleFsJournalReserve);
    // Exercise the default SD cluster accounting under a deliberately small cap.
    MemoryFs clusters; clusters.allocationUnit = 32768;
    EventLog::Config config; config.sdQuota = 4 * 32768;
    EventLog physical(&clusters, nullptr, config); assert(physical.begin(boot1, 1, "test-1"));
    for (size_t i = 0; i < 400; ++i) add(physical);
    assert(clusters.peakAllocated <= config.sdQuota && physical.stats().dropped > 0);
    config.littleFsBlock = 0; EventLog invalid(nullptr, nullptr, config);
    assert(!invalid.begin(boot1, 1, "test-1"));
}
static void rejectedIsolation() {
    MemoryFs sd; sd.allocationUnit = 32768;
    EventLog::Config config; config.reserveRejected = true; config.sdQuota = 4 * 32768;
    EventLog log(&sd, nullptr, config); assert(log.begin(boot1, 1, "test-1"));
    add(log, 3);
    assert(log.nextBatch(batch, 1) && batch.count == 1);
    auto id = batch.ids[0];
    sd.readOnly = true;
    assert(!log.isolateRejected(batch)); sd.readOnly = false;
    assert(log.nextBatch(batch, 1) && batch.ids[0].sequence == id.sequence);
    sd.tearPath = "rejected"; sd.tear = 20;
    assert(!log.isolateRejected(batch));
    assert(log.nextBatch(batch, 1) && batch.ids[0].sequence == id.sequence);
    sd.tearPath = "ack-"; sd.tear = 20;
    assert(!log.isolateRejected(batch));
    assert(log.nextBatch(batch, 1) && batch.ids[0].sequence == id.sequence);
    assert(log.isolateRejected(batch));
    assert(log.stats().dropped == 1 && log.stats().pendingLoss == 1);
    assert(sd.peakAllocated <= config.sdQuota && sd.files["/diag/rejected"].size() <= kFrameBytes);
    EventLog reopened(&sd, nullptr, config); assert(reopened.begin(boot2, 2, "test-2"));
    assert(reopened.nextBatch(batch, 1) && batch.ids[0].sequence == id.sequence + 1);
    assert(reopened.stats().dropped == 1);
    assert(reopened.isolateRejected(batch)); // bounded replacement, no second file
    assert(reopened.stats().dropped == 2 && sd.peakAllocated <= config.sdQuota);
    std::cout << "EventLog: bounded reserved isolation, torn archive/cursor, exact loss and reboot passed\n";
}
static void countersAndRevisions() {
    MemoryFs sd; auto log = logger(&sd);
    uint64_t revision = 123;
    assert(!log->allocateStatusSequence(revision) && revision == 123);
    assert(log->restoreStatusSequence(100));
    size_t writes = sd.writes;
    assert(log->allocateStatusSequence(revision) && revision == 101);
    assert(sd.writes == writes + 1); // one 80-byte slot write per new revision
    auto reboot = logger(&sd, nullptr, boot2);
    assert(reboot->allocateStatusSequence(revision) && revision == 102);
    sd.tear = 20; sd.tearPath = "ack-";
    assert(!reboot->allocateStatusSequence(revision) && revision == 102);
    auto retry = logger(&sd, nullptr, boot2);
    assert(retry->allocateStatusSequence(revision) && revision == 103);
    assert(!retry->restoreStatusSequence(1));
    assert(retry->restoreStatusSequence(INT64_MAX)); assert(!retry->allocateStatusSequence(revision));
    // Last numeric filename is usable once; the following reservation fails.
    MemoryFs last; auto seed = logger(&last); add(*seed);
    for (auto& item : last.files) if (item.first.find("ack-") != std::string::npos)
        metadataNumber(item.second, 24, 99999999, 4);
    last.files["/diag/seg-00000001.ready"] = last.files["/diag/seg-00000001.open"];
    last.files.erase("/diag/seg-00000001.open");
    auto exhausted = logger(&last, nullptr, boot2, kSdJournalQuota, 512);
    add(*exhausted, 2); assert(exhausted->stats().queued == 1);
    assert(last.files.count("/diag/seg-99999999.ready"));
    assert(!last.files.count("/diag/seg-00000000.open"));
    char path[40]; EventLog::segmentPath(path, 1, true); assert(!std::strcmp(path, "/diag/seg-00000001.ready"));
}
static void mirroredRevisions() {
    revisionState = {};
    MemoryFs sd, flash;
    auto log = logger(&sd, &flash);
    uint64_t revision = 999;
    assert(!log->allocateStatusSequence(revision)); // fresh stores have no authority
    assert(log->restoreStatusSequence(100));
    auto sdWrites = sd.writes, flashWrites = flash.writes, stateWrites = revisionState.writes;
    assert(log->allocateStatusSequence(revision) && revision == 101);
    assert(sd.writes == sdWrites + 1 && flash.writes == flashWrites + 1);
    assert(revisionState.writes == stateWrites); // no normal per-snapshot NVS wear
    add(*log, 3); read(*log); log->backlog();
    assert(log->minimumStatusSequence() == 101 && revisionState.writes == stateWrites);

    auto noCard = logger(nullptr, &flash, boot2);
    assert(noCard->allocateStatusSequence(revision) && revision == 102);
    stateWrites = revisionState.writes;
    assert(noCard->allocateStatusSequence(revision) && revision == 103);
    assert(revisionState.writes == stateWrites); // absent bit was already durable
    auto staleCard = logger(&sd, nullptr, boot2);
    assert(!staleCard->allocateStatusSequence(revision)); // stale SD cannot restart alone
    auto returned = logger(&sd, &flash, boot2);
    assert(!returned->restoreStatusSequence(102)); // below flash, above SD
    assert(returned->minimumStatusSequence() == 103);
    assert(returned->allocateStatusSequence(revision) && revision == 104);
    MemoryFs fresh;
    auto replacement = logger(&fresh, &flash, boot2);
    assert(replacement->allocateStatusSequence(revision) && revision == 105);
    auto replacementAlone = logger(&fresh, nullptr, boot2);
    assert(replacementAlone->allocateStatusSequence(revision) && revision == 106);
    auto staleFlash = logger(nullptr, &flash, boot2);
    assert(!staleFlash->allocateStatusSequence(revision));
    auto together = logger(&fresh, &flash, boot2);
    assert(!together->restoreStatusSequence(105)); // below SD, equal to flash
    assert(together->allocateStatusSequence(revision) && revision == 107);
    std::cout << "Revisions: no card, return, fresh-card adoption, both stale-only directions and enrollment bounds passed\n";

    // Suspension is sticky across every store and survives either store's
    // absence. Recovery changes epoch, so an absent old copy is not authority.
    auto flashOnly = logger(nullptr, &flash, boot2);
    assert(flashOnly->suspendStatusSequence());
    assert(!flashOnly->allocateStatusSequence(revision));
    auto missedSuspension = logger(&fresh, nullptr, boot2);
    assert(!missedSuspension->allocateStatusSequence(revision));
    auto recovery = logger(nullptr, &flash, boot2);
    assert(recovery->restoreStatusSequence(200));
    auto oldEpoch = logger(&fresh, nullptr, boot2);
    assert(!oldEpoch->allocateStatusSequence(revision));
    auto recovered = logger(&fresh, &flash, boot2);
    assert(recovered->allocateStatusSequence(revision) && revision == 201);
    assert(recovered->suspendStatusSequence());
    for (MemoryFs* store : {&fresh, &flash}) {
        auto alone = logger(store == &fresh ? store : nullptr, store == &flash ? store : nullptr, boot2);
        assert(!alone->allocateStatusSequence(revision));
        bool suspended = false;
        for (auto& file : store->files) if (file.first.find("ack-") != std::string::npos)
            suspended |= file.second[61] == 1;
        assert(suspended);
    }
    std::cout << "Revisions: suspension mirrored, absent store blocked, explicit recovery and epoch adoption passed\n";

    revisionState = {};
    MemoryFs legacy, internal;
    std::string meta(80, 0); meta.replace(0, 4, "ELG1");
    metadataNumber(meta, 8, 1); metadataNumber(meta, 24, 1, 4);
    metadataNumber(meta, 32, 300); metadataNumber(meta, 60, 1, 1);
    legacy.files["/diag/ack-1"] = meta;
    auto missingDuringUpdate = logger(nullptr, &internal);
    assert(!missingDuringUpdate->allocateStatusSequence(revision));
    auto migrated = logger(&legacy, &internal);
    assert(migrated->allocateStatusSequence(revision) && revision == 301);
    assert(legacy.files["/diag/ack-0"].substr(0, 4) == "ELG2");
    auto migratedNoCard = logger(nullptr, &internal, boot2);
    assert(migratedNoCard->allocateStatusSequence(revision) && revision == 302);
    // A v1.00 suspension must not be mistaken for never-enrolled metadata.
    revisionState = {}; metadataNumber(meta, 60, 0, 1);
    legacy.files.clear(); legacy.files["/diag/ack-1"] = meta;
    auto legacySuspended = logger(&legacy);
    assert(!legacySuspended->allocateStatusSequence(revision));
    assert(revisionState.state & 1);
    assert(legacySuspended->restoreStatusSequence(300));
    assert(legacySuspended->allocateStatusSequence(revision) && revision == 301);
    std::cout << "Revisions: literal ELG1 migration, flash seeding, missing-card upgrade and legacy suspension passed\n";
}
static void revisionFailures() {
    for (bool failSd : {false, true}) {
        revisionState = {};
        MemoryFs sd, flash; auto log = logger(&sd, &flash);
        uint64_t revision = 0;
        assert(log->restoreStatusSequence(50));
        assert(log->allocateStatusSequence(revision) && revision == 51);
        auto& failed = failSd ? sd : flash;
        const unsigned staleBit = failSd ? 2 : 4;
        failed.tear = 20; failed.tearPath = "ack-";
        assert(log->allocateStatusSequence(revision) && revision == 52);
        assert(revisionState.state & staleBit);
        auto stale = logger(failSd ? &sd : nullptr, failSd ? nullptr : &flash, boot2);
        assert(!stale->allocateStatusSequence(revision));
        auto retry = logger(&sd, &flash, boot2);
        assert(retry->allocateStatusSequence(revision) && revision == 53);
        assert(!(revisionState.state & 6));
        failed.failRead = true; // full metadata write, uncertain read-back
        assert(retry->allocateStatusSequence(revision) && revision == 54);
        assert(revisionState.state & staleBit);
        failed.failRead = false;
        auto uncertain = logger(&sd, &flash, boot2);
        assert(uncertain->allocateStatusSequence(revision) && revision == 55);
        failed.readOnly = true;
        assert(uncertain->allocateStatusSequence(revision) && revision == 56);
        auto witnessWrites = revisionState.writes;
        assert(uncertain->allocateStatusSequence(revision) && revision == 57);
        assert(revisionState.writes == witnessWrites); // no repeated stale-marker write
        assert(!uncertain->suspendStatusSequence()); // witness still blocks healthy copy
        failed.readOnly = false;
        auto blocked = logger(&sd, &flash, boot2);
        assert(!blocked->allocateStatusSequence(revision));
        failed.readOnly = true;
        assert(blocked->restoreStatusSequence(100)); // healthy copy can enroll without failed one
        assert(revisionState.state & staleBit);
        auto missedEnrollment = logger(failSd ? &sd : nullptr, failSd ? nullptr : &flash, boot2);
        assert(!missedEnrollment->allocateStatusSequence(revision));
        failed.readOnly = false;
        auto partial = logger(&sd, &flash, boot2);
        assert(!partial->restoreStatusSequence(99) && partial->minimumStatusSequence() == 100);
        assert(partial->allocateStatusSequence(revision) && revision == 101);
        assert(!(revisionState.state & 6));
        failed.failList = true; partial->invalidateStorage();
        assert(partial->allocateStatusSequence(revision) && revision == 102);
        assert(revisionState.state & staleBit);
        assert(partial->restoreStatusSequence(200)); // load failure also allows enrollment
        failed.failList = false;
        assert(partial->allocateStatusSequence(revision) && revision == 201);
        assert(!(revisionState.state & 6));
    }
    revisionState = {};
    MemoryFs sd, flash; auto log = logger(&sd, &flash);
    assert(log->restoreStatusSequence(0));
    uint64_t revision = 0;
    revisionState.failRead = true;
    assert(!log->allocateStatusSequence(revision));
    revisionState.failRead = false;
    assert(!log->allocateStatusSequence(revision)); // uncertain state latched for this boot
    auto reboot = logger(&sd, nullptr, boot2);
    revisionState.failWrite = true; auto writes = sd.writes;
    assert(!reboot->allocateStatusSequence(revision) && sd.writes == writes + 1); // no transmission before witness
    revisionState.failWrite = false;
    auto recovered = logger(&sd, &flash, boot2);
    assert(recovered->allocateStatusSequence(revision) && revision == 2); // witness failure consumed 1
    flash.failList = true; recovered->invalidateStorage();
    assert(recovered->allocateStatusSequence(revision) && revision == 3);
    flash.failList = false;
    assert(recovered->allocateStatusSequence(revision) && revision == 4);
    std::cout << "Revisions: either journal torn/write/read-back/load failover, enrollment, resync and witness fail-closed passed\n";
}
static void refusalPreservesAuthority() {
    for (bool failSd : {false, true}) {
        revisionState = {};
        MemoryFs sd, flash; auto log = logger(&sd, &flash);
        assert(log->restoreStatusSequence(20));
        uint64_t revision = 0;
        auto& stale = failSd ? flash : sd;
        auto& good = failSd ? sd : flash;
        stale.readOnly = true;
        assert(log->allocateStatusSequence(revision) && revision == 21);
        const uint64_t state = revisionState.state;
        // Both saves fail. In particular the last good copy must stay nonstale.
        good.readOnly = true;
        assert(!log->allocateStatusSequence(revision) && revision == 21);
        assert(revisionState.state == state);
        // Saving only the stale copy is also insufficient this attempt.
        stale.readOnly = false;
        assert(!log->allocateStatusSequence(revision) && revision == 21);
        assert(revisionState.state == state);
        auto staleAlone = logger(failSd ? nullptr : &stale, failSd ? &stale : nullptr, boot2);
        assert(!staleAlone->allocateStatusSequence(revision));
        // The preserved authority can resume without enrollment on a new boot.
        good.readOnly = false;
        auto goodAlone = logger(failSd ? &good : nullptr, failSd ? nullptr : &good, boot2);
        assert(goodAlone->allocateStatusSequence(revision) && revision == 22);
        // A load refusal also must not change the mask.
        auto before = revisionState.state;
        good.failList = true; goodAlone->invalidateStorage();
        assert(!goodAlone->allocateStatusSequence(revision) && revisionState.state == before);
        good.failList = false;
    }
    revisionState = {};
    MemoryFs sd, flash; auto log = logger(&sd, &flash);
    assert(log->restoreStatusSequence(0));
    auto before = revisionState.state;
    sd.readOnly = flash.readOnly = true;
    assert(!log->restoreStatusSequence(100));
    assert((revisionState.state & 6) == (before & 6) && (revisionState.state & 1));
    std::cout << "Revisions: refused allocation/load/enrollment never adds stale bits; last authority survives reboot passed\n";
}
static void revisionMetadata(MemoryFs& fs, uint64_t revision, uint64_t epoch, bool suspended = false) {
    std::string meta(80, 0); meta.replace(0, 4, "ELG2");
    metadataNumber(meta, 8, 1); metadataNumber(meta, 24, 1, 4);
    metadataNumber(meta, 32, revision); metadataNumber(meta, 64, epoch);
    metadataNumber(meta, 60, !suspended, 1); metadataNumber(meta, 61, suspended, 1);
    fs.files["/diag/ack-1"] = meta;
}
static void missingWitnessRecovery() {
    revisionState = {};
    MemoryFs sd, flash; auto enrolled = logger(&sd, &flash);
    assert(enrolled->restoreStatusSequence(50));
    assert(enrolled->restoreStatusSequence(50)); // real epoch 16 survives on card
    uint64_t revision = 0;
    assert(enrolled->allocateStatusSequence(revision) && revision == 51);
    revisionState = {}; flash.files.clear(); // erase-all clears NVS and LittleFS, not SD
    auto erased = logger(&sd, &flash, boot2);
    assert(erased->allocateStatusSequence(revision) && revision == 52);
    assert(revisionState.state == 16 && !revisionState.missing);

    revisionState = {};
    auto agreed = logger(&sd, &flash, boot2);
    assert(agreed->allocateStatusSequence(revision) && revision == 53);
    revisionState = {}; revisionState.failRead = true;
    auto failed = logger(&sd, &flash, boot2);
    auto writes = sd.writes;
    assert(!failed->allocateStatusSequence(revision) && revisionState.missing && sd.writes == writes);
    revisionState.failRead = false;
    assert(!failed->allocateStatusSequence(revision)); // error latched, no automatic adoption
    auto reboot = logger(&sd, &flash, boot2);
    revisionState.failWrite = true;
    assert(!reboot->allocateStatusSequence(revision) && sd.writes == writes);
    revisionState.failWrite = false;

    revisionState = {};
    MemoryFs suspended; revisionMetadata(suspended, 80, 24, true);
    auto blocked = logger(&suspended);
    assert(!blocked->allocateStatusSequence(revision) && (revisionState.state & 1));
    auto blockedAgain = logger(&suspended, nullptr, boot2);
    assert(!blockedAgain->allocateStatusSequence(revision));

    revisionState = {};
    MemoryFs older, newer; revisionMetadata(older, 10, 8); revisionMetadata(newer, 20, 16);
    auto disagreement = logger(&older, &newer);
    assert(!disagreement->allocateStatusSequence(revision) && revisionState.missing);
    // Enrollment after reset exceeds ALL loaded epochs, including suspended media.
    revisionMetadata(newer, 20, 56, true);
    disagreement->invalidateStorage();
    assert(disagreement->restoreStatusSequence(80));
    assert((revisionState.state & ~uint64_t(7)) == 64);
    assert(disagreement->allocateStatusSequence(revision) && revision == 81);

    revisionState = {}; revisionState.missing = false; revisionState.state = 8;
    MemoryFs highEpoch; revisionMetadata(highEpoch, 90, 96);
    auto higher = logger(&highEpoch);
    assert(!higher->allocateStatusSequence(revision)); // lower witness cannot authorize newer epoch
    assert(higher->restoreStatusSequence(90));
    assert((revisionState.state & ~uint64_t(7)) == 104);
    // A lower-epoch copy alone cannot authorize allocation.
    MemoryFs low; revisionMetadata(low, 10, 8);
    auto lower = logger(nullptr, &low, boot2);
    assert(!lower->allocateStatusSequence(revision));
    std::cout << "Revisions: erase-all adoption, agreeing/disagreeing epochs, suspension, NVS errors and fresh enrollment epochs passed\n";
}
static void unreadableBatchFallback() {
    MemoryFs sd, flash; auto log = logger(&sd, &flash);
    add(*log, 3);
    sd.readOnly = true; add(*log, 2); sd.readOnly = false;
    auto sdPath = sd.segments().front(), flashPath = flash.segments().front();
    sd.files[sdPath].insert(0, "damaged\n"); flash.files[flashPath].insert(0, "bad\n");
    log->invalidateStorage();
    sd.failReadPath = sdPath;
    sd.failReadAfter = static_cast<uint32_t>(sd.files[sdPath].find('\n', 8) + 1);
    auto failures = log->stats().storageFailures;
    assert(read(*log) == 2 && batch.ids[0].sequence == 4);
    assert(log->stats().storageFailures > failures);
    ack(*log);
    assert(log->stats().dropped == 1 && log->stats().pendingLoss == 1); // flash corruption only
    // A persistent SD error must not hide a volatile event after flash drains.
    assert(log->submit(notice()) == EventLog::Submit::Accepted);
    assert(read(*log) == 1 && batch.ids[0].sequence == 6); ack(*log);
    assert(read(*log) == 0);
    sd.failReadPath.clear();
    assert(read(*log) == 3 && batch.ids[0].sequence == 1); ack(*log);
    assert(log->stats().dropped == 2); // SD corruption counted once, only on its own ack
    assert(read(*log) == 0);
    std::cout << "Batches: unreadable SD partial batch discarded, flash/RAM not starved, cursors and per-store corrupt losses preserved passed\n";
}
static void ackFailureBatchFallback() {
    MemoryFs sd, flash; auto log = logger(&sd, &flash);
    add(*log, 3);
    sd.readOnly = true; add(*log, 2);
    // Crossing corrupt data must not charge a loss until this store's ack saves.
    sd.files[sd.segments().front()].insert(0, "damaged\n");
    log->invalidateStorage();
    const auto retainedSd = sd.files;
    assert(read(*log) == 3 && batch.ids[0].sequence == 1);
    // Invalid server acknowledgments must not change store preference.
    assert(!log->acknowledge(batch, batch.ids, 2));
    assert(read(*log) == 3 && batch.ids[0].sequence == 1);
    auto failures = log->stats().storageFailures;
    assert(!log->acknowledge(batch, batch.ids, batch.count));
    assert(log->stats().storageFailures == failures + 1);
    assert(sd.files == retainedSd && log->stats().dropped == 0 && log->stats().pendingLoss == 0);
    assert(read(*log) == 2 && batch.ids[0].sequence == 4); ack(*log);
    assert(sd.files == retainedSd && log->stats().dropped == 0 && log->stats().pendingLoss == 0);
    // Successful flash acks do not undo the boot-local preference. New flash
    // history must also drain before another attempt at the read-only card.
    add(*log, 2);
    assert(read(*log) == 2 && batch.ids[0].sequence == 6); ack(*log);
    assert(read(*log) == 3 && batch.ids[0].sequence == 1);
    assert(!log->acknowledge(batch, batch.ids, batch.count));
    assert(sd.files == retainedSd && log->stats().dropped == 0 && log->stats().pendingLoss == 0);
    // With flash drained the SD batch remains eligible, with its original IDs.
    sd.readOnly = false;
    assert(read(*log) == 3 && batch.ids[0].sequence == 1); ack(*log);
    assert(log->stats().dropped == 1 && log->stats().pendingLoss == 1);
    assert(read(*log) == 0);
    log->service(0); // write the one recovered corruption notice, then drain it
    assert(read(*log) == 1 && std::strstr(batch.events[0], "\"code\":4009,")); ack(*log);
    EventIdentity nextSd, nextFlash;
    assert(log->submit(notice(), &nextSd) == EventLog::Submit::Accepted); log->service(1);
    sd.readOnly = true;
    assert(log->submit(notice(), &nextFlash) == EventLog::Submit::Accepted); log->service(1);
    sd.readOnly = false;
    assert(read(*log) == 1 && batch.ids[0].sequence == nextSd.sequence); ack(*log);
    assert(read(*log) == 1 && batch.ids[0].sequence == nextFlash.sequence); ack(*log);
    assert(read(*log) == 0 && log->stats().dropped == 1 && log->stats().pendingLoss == 0);
    std::cout << "Batches: readable/read-only SD ack failure, repeated flash progress, unchanged SD cursor/loss and recovery/order restored passed\n";
}
static void validationAndConcurrency() {
    MemoryFs sd; auto log = logger(&sd);
    EventInput input = notice(); input.code = 5001; assert(log->submit(input) == EventLog::Submit::Invalid);
    input.code = 7001; assert(log->submit(input) == EventLog::Submit::Invalid);
    input.code = 4999; assert(log->submit(input) == EventLog::Submit::Accepted);
    input.contextCount = 1; input.context[0] = EventContext::integer("free_bytes", 1);
    assert(log->submit(input) == EventLog::Submit::Invalid);
    input = notice(); input.contextCount = 1; input.context[0] = EventContext::enumeration("reset_reason", "arbitrary");
    assert(log->submit(input) == EventLog::Submit::Invalid);
    input.context[0] = EventContext::enumeration("reset_reason", "power_on");
    input.contextCount = 2; input.context[1] = input.context[0]; assert(log->submit(input) == EventLog::Submit::Invalid);
    input = notice(); input.code = 2002; input.transition = EventTransition::Raise;
    input.contextCount = 1; input.context[0] = EventContext::integer("battery_mv", 6001);
    assert(log->submit(input) == EventLog::Submit::Invalid);
    input.context[0] = EventContext::integer("battery_mv", -1); assert(log->submit(input) == EventLog::Submit::Invalid);
    input.context[0] = EventContext::boolean("battery_mv", false); assert(log->submit(input) == EventLog::Submit::Invalid);
    input.contextCount = 0; EventIdentity raised;
    assert(log->submit(input, &raised) == EventLog::Submit::Accepted);
    input.transition = EventTransition::Repeat; input.episodeSequence = raised.sequence;
    assert(log->submit(input) == EventLog::Submit::Accepted);
    input.transition = EventTransition::Clear; assert(log->submit(input) == EventLog::Submit::Accepted);
    input.episodeSequence = INT64_MAX; assert(log->submit(input) == EventLog::Submit::Invalid);
    input = notice(); input.utcMs = 1; assert(log->submit(input) == EventLog::Submit::Invalid);
    input.timeSource = EventTimeSource::Gps; input.syncAgeMs = 1;
    assert(log->submit(input) == EventLog::Submit::Accepted);
    input.utcMs = 253402300800000LL; assert(log->submit(input) == EventLog::Submit::Invalid);
    input = notice(); input.uptimeMs = UINT64_MAX; assert(log->submit(input) == EventLog::Submit::Invalid);
    EventLog oversize(&sd, nullptr); assert(oversize.begin(boot1, INT64_MAX, "test-123456789012345678901234567"));
    input = notice(); input.code = 2007; input.uptimeMs = INT64_MAX; input.timeSource = EventTimeSource::Sntp;
    input.utcMs = 253402300799999LL; input.syncAgeMs = INT64_MAX; input.contextCount = 5;
    input.context[0] = EventContext::integer("clock_count", 27); input.context[1] = EventContext::integer("attempt_count", 3);
    input.context[2] = EventContext::enumeration("recovery_state", "not_needed");
    input.context[3] = EventContext::boolean("pmu_ready", true); input.context[4] = EventContext::boolean("wire_end_failed", true);
    assert(oversize.submit(input) == EventLog::Submit::Accepted);
    assert(read(oversize) == 1 && std::strlen(batch.events[0]) <= kEventBytes);
    input.contextCount = 9; assert(oversize.submit(input) == EventLog::Submit::Invalid);

    auto concurrent = logger(nullptr); std::atomic<size_t> accepted{0};
    auto produce = [&]() { for (size_t i = 0; i < 1000; ++i)
        if (concurrent->submit(notice()) == EventLog::Submit::Accepted) ++accepted; };
    std::thread a(produce), b(produce), c(produce); a.join(); b.join(); c.join();
    assert(accepted == kEventQueueSize && concurrent->stats().dropped == 3000 - kEventQueueSize);
    assert(read(*concurrent) == kEventQueueSize); ack(*concurrent); assert(read(*concurrent) == 0);
}
static void lossCounterReadBackNoUnderflow() {
    // Issue #801: a cancelled/failed metadata read-back after writing the
    // loss-clear slot commits pending=0 on disk while save() returns false.
    // Reloading must clear the cached loss notice so fewer new drops never
    // underflow pending or corrupt both ack slots.
    MemoryFs sd; auto log = logger(&sd);
    sd.readOnly = true;
    for (size_t i = 0; i < kEventQueueSize; ++i) assert(log->submit(notice()) == EventLog::Submit::Accepted);
    for (size_t i = 0; i < 7; ++i) assert(log->submit(notice()) == EventLog::Submit::Full);
    sd.readOnly = false; sd.failNotice = true;
    log->service(kEventQueueSize);
    assert(log->stats().queued == 0 && log->stats().dropped == 7 && log->stats().pendingLoss == 7);
    // Append of the cached 7-drop notice succeeds, but read-back of the
    // pending=0 metadata slot is cancelled after the write already landed.
    sd.failNotice = false; sd.failMetaReadBack = true;
    log->service(1);
    assert(!sd.failMetaReadBack); // consumed by the cancelled read-back
    // Now add only 2 new drops (fewer than the old cached lossReported_=7).
    sd.readOnly = true;
    for (size_t i = 0; i < kEventQueueSize; ++i) assert(log->submit(notice()) == EventLog::Submit::Accepted);
    for (size_t i = 0; i < 2; ++i) assert(log->submit(notice()) == EventLog::Submit::Full);
    sd.readOnly = false;
    log->service(kEventQueueSize);
    log->service(1);
    assert(log->stats().queued == 0 && log->stats().dropped == 9 && log->stats().pendingLoss == 0);
    std::vector<std::string> notices;
    while (read(*log)) {
        for (size_t i = 0; i < batch.count; ++i)
            if (std::strstr(batch.events[i], "\"code\":4009,")) notices.emplace_back(batch.events[i]);
        ack(*log);
    }
    assert(notices.size() == 2);
    assert(notices[0].find("\"count\":7") != std::string::npos);
    assert(notices[1].find("\"count\":2") != std::string::npos);
    auto reopened = logger(&sd, nullptr, boot2);
    assert(read(*reopened) == 0);
    assert(reopened->stats().dropped == 9 && reopened->stats().pendingLoss == 0);
    std::cout << "EventLog #801: cancelled loss-clear read-back reloads cleanly without underflow passed\n";
}
static void segmentLimitEviction() {
    // Issue #796: 512 small sealed segments on a small-cluster card stay far
    // below the 16 MiB byte quota, so makeRoom() must also evict when a new
    // segment slot is required.
    MemoryFs sd; sd.allocationUnit = 4096;
    EventLog::Config config; config.sdQuota = kSdJournalQuota; config.sdCluster = 4096;
    config.revisionState = &revisionState;
    EventLog log(&sd, nullptr, config);
    assert(log.begin(boot1, 1, "test-1"));
    for (size_t i = 0; i < 512; ++i) {
        add(log);
        assert(log.seal());
    }
    assert(sd.segments().size() == 512);
    assert(sd.allocated() < kSdJournalQuota / 4);
    for (size_t i = 0; i < 5; ++i) {
        add(log);
        assert(log.seal());
    }
    assert(log.stats().queued == 0 && log.stats().backend == EventLog::Backend::Sd);
    assert(!log.storageFault().active);
    assert(sd.segments().size() == 512);
    assert(log.stats().dropped == 5);
    assert(!sd.files.count("/diag/seg-00000001.ready") && !sd.files.count("/diag/seg-00000005.ready"));
    assert(sd.files.count("/diag/seg-00000006.ready") && sd.files.count("/diag/seg-00000517.ready"));
    // Reclaiming an acknowledged segment frees a slot with zero extra loss.
    assert(read(log, 1) == 1); ack(log);
    add(log); assert(log.seal());
    assert(log.stats().dropped == 5 && sd.segments().size() == 512);
    assert(!sd.files.count("/diag/seg-00000006.ready") && sd.files.count("/diag/seg-00000518.ready"));
    std::cout << "EventLog #796: 512-segment limit evicts oldest segment instead of wedging SD passed\n";
}
static void resumableSinglePassInventory() {
    // Issue #797: inventory() enumerates /diag in one pass and keeps progress
    // across cooperative Deferred interruptions instead of restarting from 0.
    MemoryFs sd; auto seed = logger(&sd);
    for (size_t i = 0; i < 120; ++i) { add(*seed); assert(seed->seal()); }
    const size_t totalFiles = sd.files.size();
    assert(totalFiles >= 122); // 120 segments + ack-0 + ack-1
    auto reopened = logger(&sd, nullptr, boot2);
    sd.lists = 0; sd.listEntriesVisited = 0;
    sd.deferListAfter = 25;
    size_t attempts = 0;
    while (attempts < 20) {
        ++attempts;
        reopened->service(0);
        if (reopened->stats().dropped == 0 && sd.listEntriesVisited == totalFiles &&
            !sd.deferredFlag) break;
    }
    const size_t expectedPasses = (totalFiles + 24) / 25;
    assert(sd.lists == expectedPasses);
    assert(sd.listEntriesVisited == totalFiles);
    assert(!reopened->storageFault().observed);
    sd.deferListAfter = SIZE_MAX;
    size_t count = 0;
    while (read(*reopened)) { count += batch.count; ack(*reopened); }
    assert(count == 120);
    std::cout << "EventLog #797: single-pass resumable inventory completed " << totalFiles
              << " entries across " << sd.lists << " deferred slices passed\n";
}
static void sealAvailability() {
    MemoryFs sd, flash; auto log = logger(&sd, &flash);
    add(*log);
    sd.mounted = false;
    log->invalidateStorage();
    add(*log);
    assert(log->seal() && log->stats().queued == 0);
    assert(flash.files.count("/diag/seg-00000001.ready"));
    // Available but unreadable/rename-failing media still fails sealing.
    sd.mounted = true; sd.failList = true;
    assert(!log->seal());
    sd.failList = false; sd.failRename = true;
    log->invalidateStorage();
    assert(!log->seal());
    EventLog ram(nullptr, nullptr);
    assert(ram.begin(boot1, 1, "test-1"));
    assert(ram.submit(notice()) == EventLog::Submit::Accepted);
    assert(!ram.seal() && ram.stats().queued == 1);
    std::cout << "EventLog: seal skips unavailable media but retains usable-store and queued-RAM failures passed\n";
}
int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--protocol") { protocolInputs(); return 0; }
    invalidAccounting();
    sealAvailability();
    std::cout << "EventLog sizeof: " << sizeof(EventLog) << "; Batch sizeof: " << sizeof(EventLog::Batch) << " bytes\n";
    std::cerr << "identity\n"; basicAndIdentity();
    std::cerr << "cached append\n"; cachedAppendCost();
    std::cerr << "frames\n"; tornAndDamagedFrames();
    std::cerr << "acks\n"; ackRecovery();
    std::cerr << "overflow\n"; overflowAndFailure();
    std::cerr << "fallback\n"; fallbackAndFsFailures();
    std::cerr << "quota\n"; quotaAndRetention(); rejectedIsolation();
    std::cerr << "counters\n"; countersAndRevisions();
    mirroredRevisions(); revisionFailures(); refusalPreservesAuthority(); missingWitnessRecovery(); unreadableBatchFallback();
    ackFailureBatchFallback();
    lossCounterReadBackNoUnderflow();
    segmentLimitEviction();
    resumableSinglePassInventory();
    std::cerr << "validation\n"; validationAndConcurrency();
    std::cout << "EventLog: identity, recovery, faults, quota, fallback, protocol and concurrency passed\n";
    return 0;
}
