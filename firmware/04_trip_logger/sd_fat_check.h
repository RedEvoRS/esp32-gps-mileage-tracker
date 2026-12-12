#pragma once
#include "journal_sd_geometry.h"

namespace diagnostics {
enum class SdFatCheck : uint8_t {
    Passed, ReadError, InvalidBpb, ReservedEntries, RootChain, TripsChain, DiagChain,
    FatCopiesDiffer, FileChain
};

inline const char* sdFatReason(SdFatCheck result) {
    switch (result) {
        case SdFatCheck::Passed: return "passed";
        case SdFatCheck::ReadError: return "read_error";
        case SdFatCheck::InvalidBpb: return "invalid_bpb";
        case SdFatCheck::ReservedEntries: return "fat_reserved";
        case SdFatCheck::RootChain: return "root_chain";
        case SdFatCheck::TripsChain: return "trips_chain";
        case SdFatCheck::DiagChain: return "diag_chain";
        case SdFatCheck::FatCopiesDiffer: return "fat_copies_differ";
        case SdFatCheck::FileChain: return "file_chain";
    }
    return "invalid_bpb";
}

namespace sd_fat {
// A boot guard, not a full filesystem scan. Bound I/O independently of the
// directory chain limit so an unusually large root cannot stall startup.
// Running out of either budget ends the check as passed, never as damage.
// Every FAT sector it reads costs two reads (the second FAT copy is compared
// with the first), and each trip or journal file it follows costs a directory
// slot plus the FAT sectors holding its chain.
constexpr unsigned kReadLimit = 96;
// Cluster ranges already claimed by a chain, for cross-link detection. Merged
// when adjacent, so contiguous files share one range. A full table stops the
// recording, not the check: later clusters are still tested against the
// ranges kept.
constexpr unsigned kMaxRanges = 32;
// Directory slots staged per sector (512 / 32), so the sector buffer is free
// for FAT reads while their chains are followed.
constexpr unsigned kSlotsPerSector = kSectorBytes / 32;
constexpr uint32_t kFatMask = 0x0fffffff;
constexpr uint32_t kEndOfChain = 0x0ffffff8;
constexpr uint32_t kFirstReservedCluster = 0x0ffffff0;
constexpr uint32_t kDirectorySectors = (65536 * 32) / kSectorBytes;

template<class Card> class Checker {
public:
    // now/budgetMs optionally bound elapsed time too: one raw read can retry
    // for over a second on a marginal card, and the cancelled-shutdown
    // remount runs under the 60 s loop watchdog.
    explicit Checker(Card& card, uint32_t (*now)() = nullptr, uint32_t budgetMs = 0)
        : card_(card), now_(now), budgetMs_(budgetMs), started_(now ? now() : 0) {}

    SdFatCheck check() {
        uint32_t start;
        auto boot = findBootSector(
            [this](uint8_t* out, uint32_t lba) { return read(out, lba); }, data_, start);
        if (boot == BootSector::ReadError) return SdFatCheck::ReadError;
        if (boot != BootSector::Found || !basicBpb(data_)) return SdFatCheck::InvalidBpb;

        const uint32_t rootEntries = le16(data_ + 17);
        // A mounted FAT12/16 has a fixed root directory and a 16-bit FAT
        // size. Keep accepting it without applying any FAT32 checks.
        if (rootEntries && le16(data_ + 22)) return SdFatCheck::Passed;

        sectorsPerCluster_ = data_[13];
        const uint32_t reserved = le16(data_ + 14);
        const uint32_t fats = data_[16];
        const uint32_t fatSize = le32(data_ + 36);
        const uint32_t total = le16(data_ + 19) ? le16(data_ + 19) : le32(data_ + 32);
        const uint64_t dataOffset = reserved + uint64_t(fats) * fatSize;
        if (rootEntries || le16(data_ + 22) || le16(data_ + 42) || !fatSize ||
            dataOffset >= total || uint64_t(start) + total - 1 > UINT32_MAX)
            return SdFatCheck::InvalidBpb;
        const uint32_t clusters = (total - uint32_t(dataOffset)) / sectorsPerCluster_;
        lastCluster_ = clusters + 1;
        const uint32_t entriesPerSector = kSectorBytes / 4;
        const uint32_t root = le32(data_ + 44);
        if (clusters <= 0xfff5 || clusters > 0x0ffffff5 ||
            uint64_t(fatSize) * entriesPerSector < uint64_t(clusters) + 2 || !validCluster(root))
            return SdFatCheck::InvalidBpb;
        // FatFs ignores ExtFlags: it reads and writes the first FAT and
        // mirrors every change to the second. A volume with mirroring
        // disabled (bit 7) and another copy active would be written through
        // its stale copy, so refuse it as an unsupported layout.
        const uint32_t extFlags = le16(data_ + 40);
        if ((extFlags & 0x80) && (extFlags & 0x0f) != 0) return SdFatCheck::InvalidBpb;

        // FatFs writes every change to FAT 1 and mirrors it to FAT 2 (it
        // ignores ExtFlags), so the copies differ after a lost, torn or
        // misplaced write. Compare them for each FAT sector the check reads
        // (one sector with differences is tolerated, see fatEntry()).
        // Skip that on a single-FAT volume (FatFs formats one) and when
        // mirroring is disabled (bit 7): such a volume, last written by
        // another system, may legitimately have a stale second copy.
        // FSInfo is only a hint and is deliberately ignored.
        compareCopies_ = fats == 2 && !(extFlags & 0x80);
        fatSize_ = fatSize;
        fatStart_ = start + reserved;
        dataStart_ = start + uint32_t(dataOffset);
        const uint32_t mediaEntry = 0x0fffff00 | data_[21];
        uint32_t entry;
        if (!fatEntry(0, entry)) return fatFailure();
        if (entry != mediaEntry) return SdFatCheck::ReservedEntries;
        if (!fatEntry(1, entry)) return fatFailure();
        // FAT[1] can carry the clean-shutdown and hard-error flag bits.
        if ((entry | 0x0c000000) < kEndOfChain) return SdFatCheck::ReservedEntries;

        // The three folder chains come first: they are the cheapest checks
        // and the ones the original incident broke.
        auto result = chain(root, SdFatCheck::RootChain);
        if (result != SdFatCheck::Passed || unverified_) return result;
        if (tripsFound_) result = chain(trips_, SdFatCheck::TripsChain);
        if (result != SdFatCheck::Passed || unverified_) return result;
        if (diagFound_) result = chain(diag_, SdFatCheck::DiagChain);
        if (result != SdFatCheck::Passed || unverified_) return result;
        // Then the files. /diag holds only a few journal files, so it goes
        // first; /trips takes whatever budget is left.
        if (diagFound_) result = files(diag_, SdFatCheck::DiagChain, false);
        if (result != SdFatCheck::Passed || unverified_) return result;
        if (tripsFound_) result = files(trips_, SdFatCheck::TripsChain, true);
        return result;
    }

private:
    bool budgetLeft() const {
        return reads_ < kReadLimit && (!now_ || uint32_t(now_() - started_) < budgetMs_);
    }

    bool read(uint8_t* out, uint32_t lba) {
        ++reads_;
        return card_.readRAW(out, lba);
    }

    bool validCluster(uint32_t cluster) const {
        return cluster >= 2 && cluster <= lastCluster_ && cluster < kFirstReservedCluster;
    }

    // What a failed fatEntry() means: unequal copies are damage, a read that
    // never happened for lack of budget is not.
    SdFatCheck fatFailure() const {
        if (copiesDiffer_) return SdFatCheck::FatCopiesDiffer;
        return unverified_ ? SdFatCheck::Passed : SdFatCheck::ReadError;
    }

    // Entry values are 28 bits; the top four bits are reserved and FatFs
    // keeps whatever is there. FAT[1] also carries the clean-shutdown and
    // hard-error flags (bits 27 and 26), which other systems set and clear
    // on one copy.
    static bool sameFatSector(const uint8_t* a, const uint8_t* b, bool first) {
        for (uint32_t i = 0; i < kSectorBytes / 4; ++i) {
            uint32_t mask = kFatMask;
            if (first && i == 1) mask &= ~0x0c000000u;
            if ((le32(a + 4 * i) ^ le32(b + 4 * i)) & mask) return false;
        }
        return true;
    }

    // Returns false when the entry could not be read (check fatFailure()).
    //
    // One FAT sector whose copies differ is tolerated; a second differing
    // sector fails. FatFs flushes a FAT sector to FAT 1 and then to FAT 2 as
    // two writes a few milliseconds apart, and every upload deletes a trip
    // and every allocation or boot touches it, so a power cut, reset or
    // pulled card between those two writes is an ordinary event that leaves
    // exactly one sector with differences (FatFs reads FAT 1 only and
    // rewrites both copies at that sector's next flush). Emulator runs on
    // the first version of this check, which failed on any difference,
    // showed that this was 4.2% of aimed cuts and resets.
    //
    // There is deliberately no limit on how many entries may differ in that
    // one sector. A flush carries every entry changed since the sector was
    // last written, and FatFs frees a whole file's chain before it flushes:
    // about 430 KB of GPX per hour of driving is 14 clusters of 32 KiB, so a
    // 40-minute trip already puts 9 or more entries into one interrupted
    // flush, and a trip of 4 MiB or more fills the whole sector (128).
    // Any smaller cap would reject ordinary interrupted deletes of long
    // trips. The price is that one sector with a larger difference (a lost
    // or reverted FAT 1 write) is no longer reported by this comparison;
    // the file chains and the second differing sector still are.
    bool fatEntry(uint32_t cluster, uint32_t& entry) {
        const uint32_t byte = cluster * 4;
        const uint32_t index = byte / kSectorBytes;
        const uint32_t lba = fatStart_ + index;
        if (lba != fatSector_) {
            if (!budgetLeft()) {
                unverified_ = true;
                return false;
            }
            fatSector_ = UINT32_MAX;
            if (!read(fat_, lba)) return false;
            // data_ is free here: callers never hold a directory sector
            // across a FAT lookup. If the budget ends between the two reads,
            // the sector is used as before, unverified against its copy.
            if (compareCopies_ && budgetLeft()) {
                if (!read(data_, lba + fatSize_)) return false;
                if (!sameFatSector(fat_, data_, index == 0)) {
                    // The tolerated sector may be read again after another
                    // sector replaced it in the one-sector cache.
                    if (toleratedSector_ && toleratedLba_ != lba) {
                        copiesDiffer_ = true;
                        return false;
                    }
                    toleratedSector_ = true;
                    toleratedLba_ = lba;
                }
            }
            fatSector_ = lba;
        }
        entry = le32(fat_ + byte % kSectorBytes) & kFatMask;
        return true;
    }

    // True the first time a cluster is claimed by any chain; false if a chain
    // already claimed it (a cross-link, or a chain that loops back).
    bool claim(uint32_t cluster) {
        for (unsigned i = 0; i < rangeCount_; ++i)
            if (cluster >= ranges_[i].first && cluster < ranges_[i].end) return false;
        for (unsigned i = 0; i < rangeCount_; ++i) {
            if (ranges_[i].end == cluster) {
                ranges_[i].end = cluster + 1;
                return true;
            }
        }
        if (rangeCount_ < kMaxRanges) ranges_[rangeCount_++] = {cluster, cluster + 1};
        return true;
    }

    bool scanRootCluster(uint32_t cluster) {
        const uint32_t start = dataStart_ + (cluster - 2) * sectorsPerCluster_;
        for (uint32_t i = 0; i < sectorsPerCluster_ && !rootScanned_ && budgetLeft(); ++i) {
            if (!read(data_, start + i)) return false;
            for (uint32_t offset = 0; offset < kSectorBytes; offset += 32) {
                const uint8_t* entry = data_ + offset;
                if (entry[0] == 0) {
                    rootScanned_ = true;
                    break;
                }
                // LFN and volume labels have bit 3 set, directories bit 4.
                if (entry[0] == 0xe5 || (entry[11] & 0x18) != 0x10) continue;
                if (!tripsFound_ && std::memcmp(entry, "TRIPS      ", 11) == 0) {
                    trips_ = (le16(entry + 20) << 16) | le16(entry + 26);
                    tripsFound_ = true;
                }
                if (!diagFound_ && std::memcmp(entry, "DIAG       ", 11) == 0) {
                    diag_ = (le16(entry + 20) << 16) | le16(entry + 26);
                    diagFound_ = true;
                }
                if (tripsFound_ && diagFound_) {
                    rootScanned_ = true;
                    break;
                }
            }
        }
        return true;
    }

    uint32_t directoryClusterLimit() const {
        return (kDirectorySectors + sectorsPerCluster_ - 1) / sectorsPerCluster_;
    }

    SdFatCheck chain(uint32_t cluster, SdFatCheck badChain) {
        const uint32_t limit = directoryClusterLimit();
        for (uint32_t i = 0; i < limit; ++i) {
            if (!validCluster(cluster) || !claim(cluster)) return badChain;
            uint32_t next;
            // At the I/O limit, keep following entries in the cached FAT
            // sector. A cache miss ends the check unless a read actually failed.
            if (!fatEntry(cluster, next)) return fatFailure();
            if (next < kEndOfChain && !validCluster(next)) return badChain;
            if (badChain == SdFatCheck::RootChain && !rootScanned_ &&
                budgetLeft() && !scanRootCluster(cluster))
                return SdFatCheck::ReadError;
            if (next >= kEndOfChain) return SdFatCheck::Passed;
            cluster = next;
        }
        return badChain; // Too long, including a loop within cached FAT sectors.
    }

    // Follow one file's chain. FatFs allocates a cluster before it stores the
    // new size in the directory slot, so a chain longer than the size needs is
    // normal after a power cut. A chain that runs into a free or reserved
    // entry, or reuses a cluster, is not.
    //
    // Shortening a file is the reverse, and only /trips does it: the trip
    // repair truncates a trip (`ftruncate`, the one `f_truncate` in the
    // firmware), and FatFs writes the new end of chain and frees the tail
    // (FAT 1, then FAT 2) and only then the directory slot with the new size
    // (`f_truncate`, ff.c 4956-4983: `remove_chain` at 4979, `objsize` at 4982,
    // stored by the later `f_sync`, 4226-4235). A cut in between leaves a chain
    // that ends cleanly before the old size does. One such /trips file is
    // tolerated (`mayShorten`); a second one fails, as does any chain that
    // runs into a free entry instead of ending (a truncation to zero, which
    // the repair never does, or a lost write).
    //
    // A /diag file never gets that allowance, because no firmware path can
    // leave a /diag file larger than its chain. Checked against ESP-IDF
    // v5.5.5 `components/fatfs/src/ff.c` and `vfs/vfs_fat.c`; the journal
    // (`journal_vfs.h`) only opens with O_APPEND or O_TRUNC, writes, fsyncs
    // and closes, and renames or unlinks whole files:
    //  - O_TRUNC is `FA_CREATE_ALWAYS` (vfs_fat.c 320-321). `f_open` first
    //    zeroes the slot's cluster and size in the directory window
    //    (ff.c 3816-3818) and then calls `remove_chain` (3821). Its first
    //    `get_fat` moves the window to a FAT sector (1198, 1092), and
    //    `move_window` flushes the dirty directory sector first (1060-1076),
    //    so the size is zero on the card before any cluster is freed. A cut
    //    leaves an empty file (and perhaps leaked clusters, which no chain
    //    reaches), never a file with its size and a shortened chain.
    //  - O_APPEND is `FA_OPEN_ALWAYS` plus an `f_lseek` to the current size
    //    before each write (vfs_fat.c 322-323, 455-456), which allocates nothing.
    //    `f_write` stretches the chain (`create_chain`, ff.c 4084/4093;
    //    FAT writes at 1605-1607) long before `f_sync` stores the larger size
    //    (4226-4235), so the chain is longer than the size, the normal case
    //    the check accepts above.
    //  - `f_rename` registers the new slot, then removes the old one and
    //    syncs (ff.c 5244, 5269-5271); `f_unlink` removes the slot (5076) before it
    //    frees the chain (5079). Neither shortens a chain under a surviving
    //    size.
    // An early-ending /diag file therefore means real damage.
    SdFatCheck fileChain(uint32_t cluster, uint32_t size, bool mayShorten) {
        if (!size) return SdFatCheck::Passed;
        if (!cluster) return SdFatCheck::FileChain; // data with no chain
        const uint64_t clusterBytes = uint64_t(sectorsPerCluster_) * kSectorBytes;
        const uint64_t needed = (uint64_t(size) + clusterBytes - 1) / clusterBytes;
        if (needed > lastCluster_ - 1) return SdFatCheck::FileChain; // larger than the volume
        for (uint64_t n = 1; n <= needed; ++n) {
            if (!validCluster(cluster) || !claim(cluster)) return SdFatCheck::FileChain;
            uint32_t next;
            if (!fatEntry(cluster, next)) return fatFailure();
            if (next < kEndOfChain && !validCluster(next)) return SdFatCheck::FileChain;
            if (n == needed) {
                // A cluster allocated ahead of the size is fine unless it
                // already belongs to another chain, or to this one.
                if (next < kEndOfChain && !claim(next)) return SdFatCheck::FileChain;
                break;
            }
            if (next >= kEndOfChain) { // ends before the size does
                if (!mayShorten || shortenedFile_) return SdFatCheck::FileChain;
                shortenedFile_ = true;
                break;
            }
            cluster = next;
        }
        return SdFatCheck::Passed;
    }

    // Check the chain of every file in one folder, in directory order. The
    // folder's own chain was validated by chain() before this runs.
    SdFatCheck files(uint32_t cluster, SdFatCheck badChain, bool mayShorten) {
        struct File { uint32_t cluster, size; };
        const uint32_t limit = directoryClusterLimit();
        for (uint32_t i = 0; i < limit; ++i) {
            if (!validCluster(cluster)) return badChain;
            uint32_t next;
            // Look this up first: the file chains below replace the FAT sector.
            if (!fatEntry(cluster, next)) return fatFailure();
            if (next < kEndOfChain && !validCluster(next)) return badChain;
            const uint32_t first = dataStart_ + (cluster - 2) * sectorsPerCluster_;
            for (uint32_t s = 0; s < sectorsPerCluster_; ++s) {
                if (!budgetLeft()) {
                    unverified_ = true;
                    return SdFatCheck::Passed;
                }
                if (!read(data_, first + s)) return SdFatCheck::ReadError;
                File staged[kSlotsPerSector];
                unsigned count = 0;
                bool end = false;
                for (uint32_t offset = 0; offset < kSectorBytes; offset += 32) {
                    const uint8_t* slot = data_ + offset;
                    if (slot[0] == 0) {
                        end = true;
                        break;
                    }
                    // Skip deleted slots, long-name pieces and the volume label
                    // (bit 3) and subfolders (bit 4); the rest are files.
                    if (slot[0] == 0xe5 || (slot[11] & 0x18)) continue;
                    staged[count++] = {(le16(slot + 20) << 16) | le16(slot + 26), le32(slot + 28)};
                }
                for (unsigned f = 0; f < count; ++f) {
                    auto result = fileChain(staged[f].cluster, staged[f].size, mayShorten);
                    if (result != SdFatCheck::Passed || unverified_) return result;
                }
                if (end) return SdFatCheck::Passed;
            }
            if (next >= kEndOfChain) return SdFatCheck::Passed;
            cluster = next;
        }
        return SdFatCheck::Passed;
    }

    Card& card_;
    uint32_t (*now_)();
    uint32_t budgetMs_;
    uint32_t started_;
    uint8_t data_[kSectorBytes], fat_[kSectorBytes];
    uint32_t fatSector_ = UINT32_MAX;
    uint32_t fatStart_, dataStart_, sectorsPerCluster_, lastCluster_, fatSize_ = 0;
    uint32_t trips_ = 0, diag_ = 0;
    struct Range { uint32_t first, end; } ranges_[kMaxRanges];
    unsigned rangeCount_ = 0;
    unsigned reads_ = 0;
    bool rootScanned_ = false, tripsFound_ = false, diagFound_ = false;
    bool compareCopies_ = false, copiesDiffer_ = false;
    // One interrupted FAT flush and one interrupted truncation are tolerated.
    bool toleratedSector_ = false, shortenedFile_ = false;
    uint32_t toleratedLba_ = 0;
    // A read was skipped for lack of budget: the rest is unverified, not bad.
    bool unverified_ = false;
};
} // namespace sd_fat

template<class Card>
SdFatCheck checkSdFat(Card& card, uint32_t (*now)() = nullptr, uint32_t budgetMs = 0) {
    return sd_fat::Checker<Card>(card, now, budgetMs).check();
}
} // namespace diagnostics
