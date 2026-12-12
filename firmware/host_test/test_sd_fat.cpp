#include "../04_trip_logger/sd_fat_check.h"
#include "../04_trip_logger/sd_bench_check.h"
#include "stubs/fake_sd_fat.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <map>

using namespace fake_sd_fat;
using diagnostics::SdFatCheck;
using diagnostics::checkSdFat;

// Fake elapsed time: every raw read costs gReadCostMs.
static uint32_t gClockMs = 0, gReadCostMs = 0;
static uint32_t fakeNow() { return gClockMs; }

struct Card {
    std::map<uint32_t, std::array<uint8_t, 512>> overrides;
    uint32_t partition = 0;
    uint32_t unreadable = UINT32_MAX;
    unsigned reads = 0;
    uint32_t lastRead = 0;

    bool readRAW(uint8_t* out, uint32_t lba) {
        ++reads;
        lastRead = lba;
        gClockMs += gReadCostMs;
        if (lba == unreadable) return false;
        auto it = overrides.find(lba);
        if (it != overrides.end()) std::memcpy(out, it->second.data(), 512);
        else if (lba < partition) std::memset(out, 0, 512);
        else sector(out, lba - partition);
        return true;
    }
    uint8_t* edit(uint32_t lba) {
        auto inserted = overrides.emplace(lba, std::array<uint8_t, 512>{});
        uint8_t* out = inserted.first->second.data();
        if (inserted.second && lba >= partition) sector(out, lba - partition);
        return out;
    }
    // FatFs writes both FAT copies, so a normal edit changes both.
    void fatCopy(int copy, uint32_t cluster, uint32_t value) {
        put32(edit(partition + kFatStart + (copy - 1) * kFatSectors + cluster / 128) +
              4 * (cluster % 128), value);
    }
    void fat(uint32_t cluster, uint32_t value) {
        fatCopy(1, cluster, value);
        fatCopy(2, cluster, value);
    }
    // Fill a chain: first, first+1, ... first+count-1, then end of chain.
    void chain(uint32_t first, uint32_t count, uint32_t end = 0x0fffffff) {
        for (uint32_t i = 0; i + 1 < count; ++i) fat(first + i, first + i + 1);
        fat(first + count - 1, end);
    }
};

static void directory(uint8_t* entry, const char* name, uint32_t cluster, uint8_t attr = 0x10) {
    std::memcpy(entry, name, 11);
    entry[11] = attr;
    put16(entry + 20, uint16_t(cluster >> 16));
    put16(entry + 26, uint16_t(cluster));
}

static void file(uint8_t* slot, const char* name, uint32_t cluster, uint32_t size,
                 uint8_t attr = 0x20) {
    directory(slot, name, cluster, attr);
    put32(slot + 28, size);
}

constexpr uint32_t kClusterBytes = 512 * kSectorsPerCluster;

static void testBenchGuards() {
    struct MarkerCard {
        struct File {
            bool present, directory;
            bool& closed;
            explicit operator bool() const { return present; }
            bool isDirectory() const { return directory; }
            void close() { closed = true; }
        };
        bool present = false, directory = false, closed = false;
        File open(const char* path, const char* mode) {
            assert(std::strcmp(path, "/SDBENCH.OK") == 0 && std::strcmp(mode, "r") == 0);
            return {present, directory, closed};
        }
    };
    MarkerCard card;
    assert(!sd_bench::hasMarker(card) && card.closed);
    card = {true, true, false};
    assert(!sd_bench::hasMarker(card) && card.closed);
    card = {true, false, false};
    assert(sd_bench::hasMarker(card) && card.closed);

    using sd_bench::HeaderResult;
    Card fresh;
    assert(sd_bench::checkFatHeaders(fresh).result == HeaderResult::Passed && fresh.reads == 3);
    Card incident;
    incidentFat(incident.edit(kFatStart));
    auto bad = sd_bench::checkFatHeaders(incident);
    assert(bad.result == HeaderResult::ReservedEntries && bad.copy == 1 &&
           bad.fat0 == 0 && bad.fat1 == 0x7fffffff);
    Card second;
    constexpr auto secondFat = kFatStart + kFatSectors;
    put32(second.edit(secondFat) + 4, 0x07ffffff);
    // Only the clean-shutdown flag differs, which other systems set on one copy.
    assert(checkSdFat(second) == SdFatCheck::Passed);
    bad = sd_bench::checkFatHeaders(second);
    assert(bad.result == HeaderResult::ReservedEntries && bad.copy == 2 &&
           bad.fat0 == 0x0ffffff8 && bad.fat1 == 0x07ffffff);
    put32(second.edit(secondFat) + 4, 0xffffffff);
    assert(sd_bench::checkFatHeaders(second).result == HeaderResult::Passed);
    assert(checkSdFat(second) == SdFatCheck::Passed); // top four bits are reserved
    put32(second.edit(secondFat) + 4, 0x0ffffffe); // a real difference
    assert(checkSdFat(second) == SdFatCheck::Passed); // small mirror difference
    put32(second.edit(secondFat) + 4, 0x0fffffff);
    put32(second.edit(secondFat) + 8, 0x0ffffff8);
    assert(checkSdFat(second) == SdFatCheck::Passed); // small mirror difference
    second.unreadable = secondFat;
    bad = sd_bench::checkFatHeaders(second);
    assert(bad.result == HeaderResult::ReadError && bad.copy == 2);
    fresh.edit(0)[16] = 1;
    assert(sd_bench::checkFatHeaders(fresh).result == HeaderResult::Layout);

    Card partitioned;
    partitioned.partition = 2048;
    auto* mbr = partitioned.edit(0);
    mbr[510] = 0x55;
    mbr[511] = 0xaa;
    put32(mbr + 454, partitioned.partition);
    assert(sd_bench::checkFatHeaders(partitioned).result == HeaderResult::Passed &&
           partitioned.reads == 4);
}


// A healthy card with files in both folders: /trips at cluster 7, /diag at
// 261 -> 15, each file's chain following the size in its slot.
static Card healthyFiles() {
    Card card;
    auto* root = card.edit(kDataStart);
    directory(root, "TRIPS      ", 7);
    directory(root + 32, "DIAG       ", 261);
    card.fat(7, 0x0fffffff);
    card.chain(261, 1, 15);
    card.fat(15, 0x0ffffff8);
    auto* trips = card.edit(clusterSector(7));
    file(trips, "T000001 GPX", 100, 3 * kClusterBytes - 5);
    card.chain(100, 3);
    file(trips + 32, "T000002 GPX", 300, 40000);
    card.chain(300, 2);
    file(trips + 64, "T000003 GPX", 700, 1); // one cluster needed, two allocated
    card.chain(700, 2);
    // Never files: deleted, long-name piece, volume label and subfolder
    // slots may carry any cluster number.
    file(trips + 96, "T000009 GPX", 100, 99999);
    trips[96] = 0xe5;
    file(trips + 128, "LONGNAME   ", 1, 5, 0x0f);
    file(trips + 160, "LABEL      ", 5, 0, 0x08);
    file(trips + 192, "SUB        ", 100, 0, 0x10);
    file(trips + 224, "EMPTY   GPX", 0, 0); // created, nothing written yet
    file(trips + 256, "ZERO    GPX", 800, 0);
    auto* diag = card.edit(clusterSector(261));
    file(diag, "EVENTS  LOG", 500, 2 * kClusterBytes);
    card.chain(500, 2);
    file(diag + 32, "ACK     BIN", 520, 80);
    card.chain(520, 1);
    return card;
}

static void testInterruptedUpdates() {
    // unlink persists the deleted directory slot before freeing the chain;
    // stop after FAT 1, before its mirror. No live file owns these clusters.
    Card freed = healthyFiles();
    freed.edit(clusterSector(7))[32] = 0xe5;
    freed.fatCopy(1, 300, 0);
    freed.fatCopy(1, 301, 0);
    assert(checkSdFat(freed) == SdFatCheck::Passed);

    // Extend a file before persisting its new size, stopping between mirrors.
    // Sector 0 is revisited after checking /diag: count distinct sectors,
    // not cache misses, when applying the one-sector allowance.
    Card allocated = healthyFiles();
    allocated.fatCopy(1, 102, 103);
    allocated.fatCopy(1, 103, 0x0fffffff);
    assert(checkSdFat(allocated) == SdFatCheck::Passed);

    Card eight = healthyFiles();
    for (uint32_t c = 110; c < 118; ++c) eight.fatCopy(2, c, 0x0fffffff);
    assert(checkSdFat(eight) == SdFatCheck::Passed);
    eight.fatCopy(2, 118, 0x0fffffff);
    assert(checkSdFat(eight) == SdFatCheck::FatCopiesDiffer); // nine in one sector

    Card two = healthyFiles();
    two.fatCopy(2, 110, 0x0fffffff);
    two.fatCopy(2, 310, 0x0fffffff);
    assert(checkSdFat(two) == SdFatCheck::FatCopiesDiffer);
    Card large = healthyFiles();
    for (uint32_t c = 110; c < 400; ++c) large.fatCopy(2, c, 0x0fffffff);
    assert(checkSdFat(large) == SdFatCheck::FatCopiesDiffer);

    // Exact replay state: ftruncate has committed both FAT copies with EOC,
    // but the directory still says clusterBytes + 1. The next write reduces
    // it to clusterBytes. Exercise emulator (2 KiB) and real-card (32 KiB)
    // clusters, with synthetic directory contents only.
    for (uint8_t spc : {uint8_t(4), uint8_t(64)}) {
        Card truncated;
        truncated.edit(0)[13] = spc;
        put32(truncated.edit(0) + 32, kDataStart + 973600u * spc);
        const uint32_t bytes = 512u * spc;
        directory(truncated.edit(kDataStart), "TRIPS      ", 7);
        truncated.chain(7, 1);
        const uint32_t slots = kDataStart + (7 - 2) * spc;
        file(truncated.edit(slots), "T000001 GPX", 100, bytes + 1);
        truncated.chain(100, 1); // both FATs already shortened
        assert(checkSdFat(truncated) == SdFatCheck::Passed);
        put32(truncated.edit(slots) + 28, bytes); // directory update completes
        assert(checkSdFat(truncated) == SdFatCheck::Passed);
        put32(truncated.edit(slots) + 28, bytes + 1);
        truncated.fat(100, 0); // a free entry is not a valid truncation
        assert(checkSdFat(truncated) == SdFatCheck::FileChain);
        truncated.chain(100, 1);
        file(truncated.edit(slots) + 32, "T000002 GPX", 100, 1);
        assert(checkSdFat(truncated) == SdFatCheck::FileChain); // cross-link
    }
    std::puts("PASS SD FAT interrupted free/allocation/truncate and mismatch limits");
}

static void testFileChains() {
    using diagnostics::sd_fat::kReadLimit;
    Card healthy = healthyFiles();
    assert(checkSdFat(healthy) == SdFatCheck::Passed);
    // Reads (each FAT sector is read with its copy): boot sector 1, FAT
    // sector 0 (2), root slots (1), FAT sector 2 for cluster 261 (2) and
    // sector 0 again for cluster 15 (2); then /diag: sector 2 (2), its slots
    // (1), sectors 3 and 4 for the journal files (4); then /trips: sector 0
    // (2), its slots (1), sectors 2 and 5 for the trip files (4); the first
    // trip file lies in sector 0, which is already cached.
    assert(healthy.reads == 22);
    const unsigned healthyReads = healthy.reads;
    assert(healthyReads < kReadLimit);

    struct Damage { const char* what; void (*apply)(Card&); SdFatCheck expect; };
    const Damage damage[] = {
        {"free cluster in chain", [](Card& c) { c.fat(101, 0); }, SdFatCheck::FileChain},
        {"free last cluster", [](Card& c) { c.fat(102, 0); }, SdFatCheck::FileChain},
        {"stale size after truncate", [](Card& c) { c.fat(101, 0x0fffffff); }, SdFatCheck::Passed},
        {"stale size (high EOC)", [](Card& c) { c.fat(100, 0x0ffffff8); }, SdFatCheck::Passed},
        {"bad cluster", [](Card& c) { c.fat(101, 0x0ffffff7); }, SdFatCheck::FileChain},
        {"reserved", [](Card& c) { c.fat(101, 0x0ffffff0); }, SdFatCheck::FileChain},
        {"reserved entry 1", [](Card& c) { c.fat(101, 1); }, SdFatCheck::FileChain},
        {"outside the volume", [](Card& c) { c.fat(101, 973602); }, SdFatCheck::FileChain},
        {"loop", [](Card& c) { c.fat(102, 100); }, SdFatCheck::FileChain},
        {"loop onto itself", [](Card& c) { c.fat(101, 101); }, SdFatCheck::FileChain},
        {"two files share a cluster", [](Card& c) { c.fat(301, 101); }, SdFatCheck::FileChain},
        {"second file starts inside the first",
         [](Card& c) { file(c.edit(clusterSector(7)) + 32, "T000002 GPX", 101, 40000); },
         SdFatCheck::FileChain},
        {"file starts in /trips' own cluster",
         [](Card& c) { file(c.edit(clusterSector(7)) + 32, "T000002 GPX", 7, 40000); },
         SdFatCheck::FileChain},
        {"journal file in a trip file",
         [](Card& c) { file(c.edit(clusterSector(261)) + 32, "ACK     BIN", 301, 80); c.chain(301, 1); },
         SdFatCheck::FileChain},
        {"data but no chain",
         [](Card& c) { file(c.edit(clusterSector(7)) + 224, "EMPTY   GPX", 0, 12); },
         SdFatCheck::FileChain},
        {"size larger than the volume",
         [](Card& c) {
             put32(c.edit(0) + 32, kDataStart + 70000 * kSectorsPerCluster);
             file(c.edit(clusterSector(7)) + 32, "T000002 GPX", 300, 0xffffffff);
         },
         SdFatCheck::FileChain},
        {"copies differ in a file's FAT sector", [](Card& c) { c.fatCopy(2, 301, 0); },
         SdFatCheck::Passed},
        {"copy 1 lost a write", [](Card& c) { c.fatCopy(1, 701, 0); },
         SdFatCheck::Passed},
        {"journal file's sector differs", [](Card& c) { c.fatCopy(2, 520, 7); },
         SdFatCheck::Passed},
        {"unrelated entry in a read sector", [](Card& c) { c.fatCopy(2, 127, 1234); },
         SdFatCheck::Passed},
    };
    for (const auto& d : damage) {
        Card card = healthyFiles();
        d.apply(card);
        if (checkSdFat(card) != d.expect) {
            std::fprintf(stderr, "FAIL %s\n", d.what);
            assert(false);
        }
    }

    // A /diag file is checked before the /trips ones.
    Card both = healthyFiles();
    both.fat(101, 0);
    both.fat(520, 0);
    both.reads = 0;
    assert(checkSdFat(both) == SdFatCheck::FileChain);
    Card diagOnly = healthyFiles();
    diagOnly.fat(520, 0);
    diagOnly.reads = 0;
    assert(checkSdFat(diagOnly) == SdFatCheck::FileChain);
    assert(diagOnly.reads == both.reads);

    // Not damage: sectors the check never reads, unused entries in a read
    // sector, and the reserved top four bits.
    Card quiet = healthyFiles();
    quiet.fatCopy(2, 128 * 40, 99); // FAT sector 40 is never read
    quiet.fatCopy(1, 126, 0xf0000000u | 5);
    quiet.fatCopy(2, 126, 5);
    assert(checkSdFat(quiet) == SdFatCheck::Passed);

    // One FAT, or mirroring switched off: the second copy is not compared.
    Card oneFat = healthyFiles();
    // The single FAT sits where copy 2 was; the sectors after it are data
    // that would never match it, so any comparison would fail.
    oneFat.edit(0)[16] = 1;
    put16(oneFat.edit(0) + 14, kFatStart + kFatSectors);
    assert(checkSdFat(oneFat) == SdFatCheck::Passed);
    Card noMirror = healthyFiles();
    put16(noMirror.edit(0) + 40, 0x0080);
    noMirror.fatCopy(2, 301, 0);
    assert(checkSdFat(noMirror) == SdFatCheck::Passed);
    Card mirrored = healthyFiles();
    put16(mirrored.edit(0) + 40, 0x0000);
    mirrored.fatCopy(2, 301, 0);
    assert(checkSdFat(mirrored) == SdFatCheck::Passed);

    // The second copy sits where the BPB says, also behind an MBR partition.
    Card shifted;
    shifted.partition = 2048;
    auto* table = shifted.edit(0);
    std::memset(table, 0, 512);
    table[510] = 0x55;
    table[511] = 0xaa;
    put32(table + 454, shifted.partition);
    auto* root = shifted.edit(shifted.partition + kDataStart);
    directory(root, "TRIPS      ", 7);
    shifted.fat(7, 0x0fffffff);
    file(shifted.edit(shifted.partition + clusterSector(7)), "T000001 GPX", 100, 2 * kClusterBytes);
    shifted.chain(100, 2);
    assert(checkSdFat(shifted) == SdFatCheck::Passed);
    shifted.fatCopy(2, 101, 0);
    assert(checkSdFat(shifted) == SdFatCheck::Passed);
    shifted.fatCopy(2, 101, 0x0fffffff);
    shifted.fat(100, 0x0fffffff);
    assert(checkSdFat(shifted) == SdFatCheck::Passed); // stale size after truncate
    shifted.chain(100, 2);
    assert(checkSdFat(shifted) == SdFatCheck::Passed);

    // Read errors: the second copy and a directory slot sector.
    Card copyLost = healthyFiles();
    copyLost.unreadable = kFatStart + kFatSectors + 2; // copy of FAT sector 2
    assert(checkSdFat(copyLost) == SdFatCheck::ReadError);
    Card slotsLost = healthyFiles();
    slotsLost.unreadable = clusterSector(7);
    assert(checkSdFat(slotsLost) == SdFatCheck::ReadError);

    // Cluster ranges merge when adjacent: two contiguous files take one.
    // Past 32 separate ranges the table stops recording; what it holds is
    // still checked, and other damage is still found.
    Card many = healthyFiles();
    auto* slots = many.edit(clusterSector(7));
    for (unsigned i = 0; i < 16; ++i) { // overwrite the sector with 16 files
        file(slots + 32 * i, "FILE    GPX", 1000 + 2 * i, 10);
        many.chain(1000 + 2 * i, 1);
    }
    assert(checkSdFat(many) == SdFatCheck::Passed);
    auto* more = many.edit(clusterSector(7) + 1);
    for (unsigned i = 0; i < 16; ++i) { // 32 more, in a second sector
        file(more + 32 * i, "FILE    GPX", 2000 + 2 * i, 10);
        many.chain(2000 + 2 * i, 1);
    }
    assert(checkSdFat(many) == SdFatCheck::Passed);
    // The 33rd separate range is not recorded, but the first is still known.
    auto* third = many.edit(clusterSector(7) + 2);
    file(third, "FILE    GPX", 3000, 10);
    many.chain(3000, 1);
    file(third + 32, "FILE    GPX", 1000, 10); // shares the first file's cluster
    assert(checkSdFat(many) == SdFatCheck::FileChain);
    file(third + 32, "FILE    GPX", 3000, 10); // shares the unrecorded range
    assert(checkSdFat(many) == SdFatCheck::Passed); // not detected: documented limit
    file(third + 32, "FILE    GPX", 3002, 10);
    many.fat(3002, 0); // damage is still found with the table full
    assert(checkSdFat(many) == SdFatCheck::FileChain);

    // Budget: a /trips folder with far more files than the reads allow. The
    // check ends as passed at the limit, even with damage past it, and
    // reports damage that sits before it.
    Card budget = healthyFiles();
    for (unsigned sectorIndex = 0; sectorIndex < 4; ++sectorIndex) {
        auto* run = budget.edit(clusterSector(7) + sectorIndex);
        std::memset(run, 0, 512);
        for (unsigned i = 0; i < 16; ++i) {
            const uint32_t cluster = 4000 + 128 * (sectorIndex * 16 + i); // own FAT sector each
            file(run + 32 * i, "FILE    GPX", cluster, 10);
            budget.chain(cluster, 1);
        }
    }
    budget.reads = 0;
    assert(checkSdFat(budget) == SdFatCheck::Passed && budget.reads == kReadLimit);
    Card tail = budget;
    tail.fat(4000 + 128 * 63, 0); // last file: beyond the budget
    assert(checkSdFat(tail) == SdFatCheck::Passed);
    Card head = budget;
    head.fat(4000 + 128 * 2, 0); // third file: inside it
    assert(checkSdFat(head) == SdFatCheck::FileChain);
    // The final allowed read can still fail; skipped reads cannot.
    budget.reads = 0;
    checkSdFat(budget);
    budget.unreadable = budget.lastRead;
    assert(checkSdFat(budget) == SdFatCheck::ReadError);

    // Time: the same card with slow reads ends as passed once time is up,
    // damage before then is reported.
    gClockMs = 0; gReadCostMs = 500;
    Card slow = healthyFiles();
    slow.fat(101, 0);
    assert(checkSdFat(slow, fakeNow, 20000) == SdFatCheck::FileChain);
    gClockMs = 0;
    Card late = budget;
    late.unreadable = UINT32_MAX;
    late.reads = 0;
    late.fat(4000 + 128 * 63, 0);
    assert(checkSdFat(late, fakeNow, 20000) == SdFatCheck::Passed);
    assert(late.reads < kReadLimit);
    gReadCostMs = 0;
    std::puts("PASS SD FAT file chains, FAT copies, mirroring and budgets");
}

int main() {
    testInterruptedUpdates();
    testBenchGuards();
    testFileChains();
    Card fresh;
    assert(checkSdFat(fresh) == SdFatCheck::Passed && fresh.reads == 4);
    for (uint32_t flags : {0u, 0x04000000u, 0x08000000u, 0x0c000000u}) {
        // Another system sets these flag bits on one FAT copy only.
        Card windows;
        windows.fatCopy(1, 1, 0x03ffffff | flags);
        assert(checkSdFat(windows) == SdFatCheck::Passed);
    }
    Card fatfs;
    fatfs.fat(0, 0xfffffff8);
    fatfs.fat(1, 0xffffffff);
    fatfs.fat(2, 0xfffffff8);
    assert(checkSdFat(fatfs) == SdFatCheck::Passed);
    Card mkfsFat;
    mkfsFat.edit(0)[21] = 0xf0;
    mkfsFat.fat(0, 0x0ffffff0);
    mkfsFat.fat(1, 0x0ffffff8);
    assert(checkSdFat(mkfsFat) == SdFatCheck::Passed);

    Card incident;
    incidentFat(incident.edit(kFatStart));
    incidentFat(incident.edit(kFatStart + kFatSectors));
    assert(checkSdFat(incident) == SdFatCheck::ReservedEntries);
    assert(incident.reads == 3);
    std::memset(incident.edit(kFatStart), 0, 512);
    assert(checkSdFat(incident) == SdFatCheck::ReservedEntries); // copy 1 invalid
    std::memset(incident.edit(kFatStart + kFatSectors), 0, 512);
    assert(checkSdFat(incident) == SdFatCheck::ReservedEntries);
    Card badFlags;
    badFlags.fat(1, 0x0ffffff7);
    assert(checkSdFat(badFlags) == SdFatCheck::ReservedEntries);

    Card directories;
    auto* root = directories.edit(kDataStart);
    directory(root, "TRIPS      ", 0, 0x0f); // LFN
    directory(root + 32, "TRIPS      ", 0);
    root[32] = 0xe5; // deleted
    directory(root + 64, "DIAG       ", 0, 0x20); // regular file
    directory(root + 96, "TRIPS      ", 7);
    directory(root + 128, "DIAG       ", 261);
    directory(root + 192, "DIAG       ", 0); // ignored after end marker
    directories.fat(7, 0x0fffffff);
    directories.fat(261, 15);
    directories.fat(15, 0x0ffffff8);
    assert(checkSdFat(directories) == SdFatCheck::Passed);
    for (uint32_t value : {0u, 1u, 0x0ffffff0u, 0x0ffffff7u, 973602u}) {
        Card rootBad = directories;
        rootBad.fat(2, value);
        assert(checkSdFat(rootBad) == SdFatCheck::RootChain);
        Card tripsBad = directories;
        tripsBad.fat(7, value);
        assert(checkSdFat(tripsBad) == SdFatCheck::TripsChain);
        Card diagBad = directories;
        diagBad.fat(15, value);
        assert(checkSdFat(diagBad) == SdFatCheck::DiagChain);
    }
    directory(root + 96, "TRIPS      ", 0);
    assert(checkSdFat(directories) == SdFatCheck::TripsChain);
    directory(root + 96, "TRIPS      ", 7);
    directories.fat(15, 15);
    assert(checkSdFat(directories) == SdFatCheck::DiagChain);
    Card loop;
    loop.fat(2, 3);
    loop.fat(3, 2);
    assert(checkSdFat(loop) == SdFatCheck::RootChain && loop.reads == 4);

    Card laterRoot;
    laterRoot.fat(2, 3);
    laterRoot.fat(3, 0x0fffffff);
    // Fill the first cluster, including deleted slots, so the lookup must
    // follow the FAT to a second cluster.
    for (uint32_t i = 0; i < kSectorsPerCluster; ++i)
        std::memset(laterRoot.edit(kDataStart + i), 0xe5, 512);
    directory(laterRoot.edit(clusterSector(3)), "DIAG       ", 15);
    assert(checkSdFat(laterRoot) == SdFatCheck::DiagChain);
    laterRoot.fat(15, 0x0fffffff);
    assert(checkSdFat(laterRoot) == SdFatCheck::Passed);
    for (uint32_t i = 0; i < kSectorsPerCluster; ++i)
        std::memset(laterRoot.edit(clusterSector(3) + i), 0xe5, 512);
    directory(laterRoot.edit(clusterSector(3) + kSectorsPerCluster - 1), "DIAG       ", 15);
    laterRoot.reads = 0;
    assert(checkSdFat(laterRoot) == SdFatCheck::Passed);
    assert(laterRoot.reads == diagnostics::sd_fat::kReadLimit);
    Card fullRootLoop = laterRoot;
    fullRootLoop.fat(3, 2);
    fullRootLoop.reads = 0;
    assert(checkSdFat(fullRootLoop) == SdFatCheck::RootChain);
    assert(fullRootLoop.reads == diagnostics::sd_fat::kReadLimit);

    // A fragmented, valid directory on a small-cluster volume can need more
    // FAT sector reads than the guard allows, even with a nearly empty root.
    Card longChain;
    longChain.edit(0)[13] = 1;
    put32(longChain.edit(0) + 32, kDataStart + 70000);
    directory(longChain.edit(kDataStart), "TRIPS      ", 128);
    for (uint32_t cluster = 128; cluster < 128 * 100; cluster += 128)
        longChain.fat(cluster, cluster + 128);
    longChain.fat(128 * 100, 0x0fffffff);
    assert(checkSdFat(longChain) == SdFatCheck::Passed);
    assert(longChain.reads == diagnostics::sd_fat::kReadLimit);
    // The final allowed read can still fail. Only a skipped read passes.
    longChain.reads = 0;
    longChain.unreadable = longChain.lastRead; // the last read the limit allows
    assert(checkSdFat(longChain) == SdFatCheck::ReadError);
    assert(longChain.reads == diagnostics::sd_fat::kReadLimit);
    longChain.unreadable = UINT32_MAX;

    Card mbr;
    mbr.partition = 2048;
    auto* table = mbr.edit(0);
    table[510] = 0x55;
    table[511] = 0xaa;
    put32(table + 454, 63); // non-FAT partition
    table[450 + 16] = 0x07; // FatFs probes the LBA, regardless of type
    put32(table + 454 + 16, mbr.partition);
    assert(checkSdFat(mbr) == SdFatCheck::Passed);
    assert(diagnostics::journalSdCluster(mbr) == 32768);
    // Like FatFs find_volume(), an unreadable earlier entry is skipped and
    // the volume FatFs actually mounts is the one checked.
    mbr.unreadable = 63;
    assert(checkSdFat(mbr) == SdFatCheck::Passed);
    mbr.fat(2, 1);
    assert(checkSdFat(mbr) == SdFatCheck::RootChain);
    mbr.fat(2, 0x0fffffff);
    mbr.unreadable = mbr.partition;
    assert(checkSdFat(mbr) == SdFatCheck::ReadError); // nothing readable found
    mbr.unreadable = UINT32_MAX;
    mbr.fat(2, 1);
    assert(checkSdFat(mbr) == SdFatCheck::RootChain);

    Card legacy;
    auto* boot = legacy.edit(0);
    std::memset(boot + 32, 0, 480);
    boot[13] = 4;
    put16(boot + 14, 1);
    put16(boot + 17, 512);
    put16(boot + 19, 32768);
    put16(boot + 22, 32);
    assert(checkSdFat(legacy) == SdFatCheck::Passed && legacy.reads == 1);
    put16(boot + 19, 2880); // FAT12, same legacy BPB layout
    assert(checkSdFat(legacy) == SdFatCheck::Passed);

    Card malformed;
    put32(malformed.edit(0) + 44, 1);
    assert(checkSdFat(malformed) == SdFatCheck::InvalidBpb);
    put32(malformed.edit(0) + 36, 0);
    assert(checkSdFat(malformed) == SdFatCheck::InvalidBpb);
    for (uint32_t lba : {0u, kFatStart, kDataStart}) {
        Card readFailure;
        readFailure.unreadable = lba;
        assert(checkSdFat(readFailure) == SdFatCheck::ReadError);
    }
    // ExtFlags: FatFs always writes the first FAT and mirrors it. Refuse a
    // non-mirrored volume whose active copy is another FAT.
    for (uint16_t flags : {uint16_t(0x0000), uint16_t(0x0080), uint16_t(0x0001)}) {
        Card mirrored;
        put16(mirrored.edit(0) + 40, flags);
        assert(checkSdFat(mirrored) == SdFatCheck::Passed);
    }
    Card secondActive;
    put16(secondActive.edit(0) + 40, 0x0081);
    assert(checkSdFat(secondActive) == SdFatCheck::InvalidBpb);

    // Elapsed-time budget: a slow but healthy card passes once time runs
    // out; damage seen before then is still reported.
    gClockMs = 0; gReadCostMs = 1500;
    Card slow = laterRoot; // needs dozens of reads
    slow.reads = 0;
    assert(checkSdFat(slow, fakeNow, 20000) == SdFatCheck::Passed);
    assert(slow.reads < diagnostics::sd_fat::kReadLimit && gClockMs < 20000 + 2 * 1500);
    Card slowIncident;
    incidentFat(slowIncident.edit(kFatStart));
    incidentFat(slowIncident.edit(kFatStart + kFatSectors));
    assert(checkSdFat(slowIncident, fakeNow, 20000) == SdFatCheck::ReservedEntries);
    Card expired; // budget gone before the FAT read: unverified, not damaged
    incidentFat(expired.edit(kFatStart));
    gReadCostMs = 30000;
    assert(checkSdFat(expired, fakeNow, 20000) == SdFatCheck::Passed);
    gReadCostMs = 0;
    std::puts("PASS SD FAT guard: formats, exact incident, chains, MBR, ExtFlags, read/time limits and I/O errors");
}
