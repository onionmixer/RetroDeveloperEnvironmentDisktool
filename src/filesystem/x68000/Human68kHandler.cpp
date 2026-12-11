#include "rdedisktool/filesystem/x68000/Human68kHandler.h"
#include <cstring>
#include <algorithm>
#include <cctype>
#include <stdexcept>

namespace rde {

Human68kHandler::Human68kHandler() = default;

//=============================================================================
// Sector Addressing for X68000
//=============================================================================

void Human68kHandler::logicalToPhysical(uint32_t logicalSector,
                                        size_t& track, size_t& head, size_t& sector) const {
    // X68000 2HD: 8 sectors per track, 1024 bytes per sector
    // Logical sector 0 = Track 0, Head 0, Sector 0
    // For DiskImage interface: track = cylinder * heads + head

    size_t sectorsPerCylinder = m_sectorsPerTrack * m_numberOfHeads;
    size_t cylinder = logicalSector / sectorsPerCylinder;
    size_t remaining = logicalSector % sectorsPerCylinder;

    head = remaining / m_sectorsPerTrack;
    sector = remaining % m_sectorsPerTrack;  // 0-indexed for DiskImage
    track = cylinder * m_numberOfHeads + head;
}

std::vector<uint8_t> Human68kHandler::readLogicalSector(uint32_t logicalSector) const {
    size_t track, head, sector;
    logicalToPhysical(logicalSector, track, head, sector);

    // DiskImage uses track (which includes head), side, sector
    // For X68000: track already encodes cylinder * heads + head
    size_t cylinder = track / m_numberOfHeads;
    size_t side = track % m_numberOfHeads;

    // X68000 disk images use 1-indexed sectors (1-8)
    return m_disk->readSector(cylinder, side, sector + 1);
}

void Human68kHandler::writeLogicalSector(uint32_t logicalSector, const std::vector<uint8_t>& data) {
    size_t track, head, sector;
    logicalToPhysical(logicalSector, track, head, sector);

    size_t cylinder = track / m_numberOfHeads;
    size_t side = track % m_numberOfHeads;

    // X68000 disk images use 1-indexed sectors (1-8)
    m_disk->writeSector(cylinder, side, sector + 1, data);
}

//=============================================================================
// BPB Parsing
//=============================================================================

void Human68kHandler::repairOversizedBpb() {
    if (!m_bpbNeedsRepair) {
        return;
    }
    auto boot = readLogicalSector(0);
    if (m_bpbTotal32) {
        boot[0x20] = m_totalSectors & 0xFF;
        boot[0x21] = (m_totalSectors >> 8) & 0xFF;
        boot[0x22] = 0;
        boot[0x23] = 0;
    } else {
        boot[0x13] = m_totalSectors & 0xFF;
        boot[0x14] = (m_totalSectors >> 8) & 0xFF;
    }
    writeLogicalSector(0, boot);
    m_bpbNeedsRepair = false;
}

std::vector<std::string> Human68kHandler::mountWarnings() const {
    if (m_bpbOversizedTotal == 0) {
        return {};
    }
    return {"BPB total sectors " + std::to_string(m_bpbOversizedTotal) +
            " exceed the image (" + std::to_string(m_totalSectors) + " sectors); using " +
            std::to_string(m_totalSectors) + ". The BPB is corrected when the disk is changed."};
}

FileSystemHandler::RepairResult Human68kHandler::repairOlderWrites(bool apply) {
    RepairResult out;
    if (m_bpbNeedsRepair) {
        out.fixes.push_back("BPB total sectors " + std::to_string(m_bpbOversizedTotal) +
                            " (more than the image) -> " + std::to_string(m_totalSectors));
        if (apply) {
            repairOversizedBpb();
        }
    }
    return out;
}

ValidationResult Human68kHandler::validateExtended() const {
    ValidationResult result;
    if (m_bpbNeedsRepair) {
        result.addError("BPB total sectors " + std::to_string(m_bpbOversizedTotal) +
                        " exceed the image (" + std::to_string(m_totalSectors) + " sectors)",
                        "BPB");
    } else {
        result.addInfo("BPB total sectors match the image (" +
                       std::to_string(m_totalSectors) + ")");
    }
    // Entry names with a path separator (older rdedisktool versions stored
    // "SUB/A.TXT" as one root name when asked to add into a subdirectory).
    std::vector<uint16_t> visited;
    checkEntryNames(0, "", visited, result);
    return result;
}

void Human68kHandler::checkEntryNames(uint16_t cluster, const std::string& path,
                                      std::vector<uint16_t>& visited,
                                      ValidationResult& result) const {
    std::vector<DirEntry> entries;
    try {
        entries = getDirectoryEntries(cluster);
    } catch (const std::exception&) {
        return;  // unreadable chain: not this check's business
    }
    for (const auto& entry : entries) {
        const uint8_t first = static_cast<uint8_t>(entry.name[0]);
        if (first == DIR_FREE || first == DIR_END || (entry.attr & ATTR_VOLUME_ID)) {
            continue;
        }
        const bool dotEntry =
            (std::memcmp(entry.name, ".       ", 8) == 0 ||
             std::memcmp(entry.name, "..      ", 8) == 0) &&
            std::memcmp(entry.ext, "   ", 3) == 0;
        if (dotEntry) {
            continue;
        }
        // A '\\' can be the second byte of a Shift_JIS character: a lead byte
        // (81-9F, E0-FC) followed by a trail byte (40-7E, 80-FC) in the same
        // field is one character; any other '/' or '\\' is a separator.
        auto isLead = [](uint8_t b) { return (b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC); };
        auto isTrail = [](uint8_t b) { return (b >= 0x40 && b <= 0x7E) || (b >= 0x80 && b <= 0xFC); };
        bool bad = false;
        const struct { const char* p; int n; } fields[2] = {{entry.name, 8}, {entry.ext, 3}};
        for (const auto& f : fields) {
            for (int i = 0; i < f.n && !bad; ++i) {
                const uint8_t c = static_cast<uint8_t>(f.p[i]);
                if (isLead(c) && i + 1 < f.n && isTrail(static_cast<uint8_t>(f.p[i + 1]))) {
                    ++i;  // double-byte character
                } else if (c == '/' || c == '\\') {
                    bad = true;
                }
            }
        }
        const std::string name = formatFilename(entry.name, entry.ext);
        if (bad) {
            result.addWarning("Entry name contains a path separator: \"" + name +
                              "\" (not reachable by path; rename or delete it)",
                              path.empty() ? "/" : path);
        }
        if ((entry.attr & ATTR_DIRECTORY) && entry.startCluster >= 2 &&
            entry.startCluster < m_totalClusters + 2 &&
            std::find(visited.begin(), visited.end(), entry.startCluster) == visited.end()) {
            visited.push_back(entry.startCluster);
            checkEntryNames(entry.startCluster, path + "/" + name, visited, result);
        }
    }
}

bool Human68kHandler::parseBPB() {
    // Read boot sector (logical sector 0)
    auto bootSector = readLogicalSector(0);

    if (bootSector.size() < 32) {
        return false;
    }

    // Check for JMP instruction at start (optional for Human68k)
    // X68000 boot sectors may start differently

    // Parse BPB at offset 0x0B (same as FAT12)
    m_bytesPerSector = bootSector[0x0B] | (bootSector[0x0C] << 8);
    m_sectorsPerCluster = bootSector[0x0D];
    m_reservedSectors = bootSector[0x0E] | (bootSector[0x0F] << 8);
    m_numberOfFATs = bootSector[0x10];
    m_rootEntryCount = bootSector[0x11] | (bootSector[0x12] << 8);
    m_totalSectors = bootSector[0x13] | (bootSector[0x14] << 8);
    m_mediaDescriptor = bootSector[0x15];
    m_sectorsPerFAT = bootSector[0x16] | (bootSector[0x17] << 8);
    m_sectorsPerTrack = bootSector[0x18] | (bootSector[0x19] << 8);
    m_numberOfHeads = bootSector[0x1A] | (bootSector[0x1B] << 8);

    if (m_totalSectors == 0 && bootSector.size() >= 0x24) {
        uint32_t totalSectors32 = static_cast<uint32_t>(bootSector[0x20]) |
                                  (static_cast<uint32_t>(bootSector[0x21]) << 8) |
                                  (static_cast<uint32_t>(bootSector[0x22]) << 16) |
                                  (static_cast<uint32_t>(bootSector[0x23]) << 24);
        if (totalSectors32 > 0 && totalSectors32 <= 0xFFFFu) {
            m_totalSectors = static_cast<uint16_t>(totalSectors32);
            m_bpbTotal32 = true;
        }
    }

    // A total larger than the image would put clusters past its end (older
    // rdedisktool versions wrote twice the real count): use the image size,
    // and correct the BPB on the next change (repairOversizedBpb).
    m_bpbOversizedTotal = 0;
    m_bpbNeedsRepair = false;
    if (m_bytesPerSector != 0) {
        const size_t physical = m_disk->getGeometry().totalSize() / m_bytesPerSector;
        if (physical > 0 && m_totalSectors > physical) {
            m_bpbOversizedTotal = m_totalSectors;
            m_totalSectors = static_cast<uint16_t>(physical);
            m_bpbNeedsRepair = true;
        }
    }

    // Strict BPB validation: refuse mutation if BPB is invalid.
    const bool bytesPerSectorValid = (m_bytesPerSector == 256 || m_bytesPerSector == 512 ||
                                      m_bytesPerSector == 1024 || m_bytesPerSector == 2048);
    const bool sectorsPerClusterValid = (m_sectorsPerCluster != 0) &&
                                        ((m_sectorsPerCluster & (m_sectorsPerCluster - 1)) == 0);
    const bool fatsValid = (m_numberOfFATs >= 1 && m_numberOfFATs <= 4);

    if (!bytesPerSectorValid || !sectorsPerClusterValid || m_reservedSectors == 0 ||
        !fatsValid || m_rootEntryCount == 0 || m_totalSectors == 0 ||
        m_sectorsPerFAT == 0 || m_sectorsPerTrack == 0 || m_numberOfHeads == 0) {
        return false;
    }

    m_rootDirSectors = ((m_rootEntryCount * 32) + (m_bytesPerSector - 1)) / m_bytesPerSector;
    m_firstDataSector = m_reservedSectors + (m_numberOfFATs * m_sectorsPerFAT) + m_rootDirSectors;

    if (m_firstDataSector >= m_totalSectors) {
        return false;
    }

    m_dataSectors = m_totalSectors - m_firstDataSector;
    m_totalClusters = m_dataSectors / m_sectorsPerCluster;
    if (m_totalClusters == 0) {
        return false;
    }

    return true;
}

//=============================================================================
// FAT Operations
//=============================================================================

std::vector<uint8_t> Human68kHandler::readFAT() const {
    std::vector<uint8_t> fat;
    fat.reserve(m_sectorsPerFAT * m_bytesPerSector);

    for (uint16_t i = 0; i < m_sectorsPerFAT; ++i) {
        auto sector = readLogicalSector(m_reservedSectors + i);
        fat.insert(fat.end(), sector.begin(), sector.end());
    }

    return fat;
}

void Human68kHandler::writeFAT(const std::vector<uint8_t>& fat) {
    // Write to all FAT copies
    for (uint8_t fatNum = 0; fatNum < m_numberOfFATs; ++fatNum) {
        uint32_t fatStart = m_reservedSectors + (fatNum * m_sectorsPerFAT);

        for (uint16_t i = 0; i < m_sectorsPerFAT; ++i) {
            std::vector<uint8_t> sector(m_bytesPerSector, 0);
            size_t offset = i * m_bytesPerSector;
            size_t copySize = std::min(static_cast<size_t>(m_bytesPerSector), fat.size() - offset);

            if (offset < fat.size()) {
                std::copy(fat.begin() + offset, fat.begin() + offset + copySize, sector.begin());
            }

            writeLogicalSector(fatStart + i, sector);
        }
    }
}

uint16_t Human68kHandler::getFATEntry(const std::vector<uint8_t>& fat, uint16_t cluster) const {
    // FAT12 entry extraction
    size_t offset = cluster + (cluster / 2);

    if (offset + 1 >= fat.size()) {
        return FAT12_EOF;
    }

    uint16_t value = fat[offset] | (fat[offset + 1] << 8);

    if (cluster & 1) {
        value >>= 4;
    } else {
        value &= 0x0FFF;
    }

    return value;
}

void Human68kHandler::setFATEntry(std::vector<uint8_t>& fat, uint16_t cluster, uint16_t value) {
    // FAT12 entry setting
    size_t offset = cluster + (cluster / 2);

    if (offset + 1 >= fat.size()) {
        return;
    }

    if (cluster & 1) {
        fat[offset] = (fat[offset] & 0x0F) | ((value & 0x0F) << 4);
        fat[offset + 1] = (value >> 4) & 0xFF;
    } else {
        fat[offset] = value & 0xFF;
        fat[offset + 1] = (fat[offset + 1] & 0xF0) | ((value >> 8) & 0x0F);
    }
}

std::vector<uint16_t> Human68kHandler::getClusterChain(uint16_t startCluster) const {
    std::vector<uint16_t> chain;
    auto fat = readFAT();

    uint16_t cluster = startCluster;
    while (cluster >= 2 && cluster < FAT12_RESERVED) {
        chain.push_back(cluster);
        cluster = getFATEntry(fat, cluster);

        // Prevent infinite loops
        if (chain.size() > m_totalClusters) {
            break;
        }
    }

    return chain;
}

uint16_t Human68kHandler::allocateCluster(std::vector<uint8_t>& fat) {
    // Start from cluster 2 (0 and 1 are reserved)
    for (uint16_t cluster = 2; cluster < m_totalClusters + 2; ++cluster) {
        if (getFATEntry(fat, cluster) == FAT12_FREE) {
            setFATEntry(fat, cluster, FAT12_EOF);
            return cluster;
        }
    }
    return 0;  // No free clusters
}

void Human68kHandler::freeClusterChain(std::vector<uint8_t>& fat, uint16_t startCluster) {
    uint16_t cluster = startCluster;
    while (cluster >= 2 && cluster < FAT12_RESERVED) {
        uint16_t next = getFATEntry(fat, cluster);
        setFATEntry(fat, cluster, FAT12_FREE);
        cluster = next;
    }
}

//=============================================================================
// Cluster I/O
//=============================================================================

std::vector<uint8_t> Human68kHandler::readCluster(uint16_t cluster) const {
    std::vector<uint8_t> data;
    data.reserve(m_sectorsPerCluster * m_bytesPerSector);

    uint32_t firstSector = m_firstDataSector + (cluster - 2) * m_sectorsPerCluster;

    for (uint8_t i = 0; i < m_sectorsPerCluster; ++i) {
        auto sector = readLogicalSector(firstSector + i);
        data.insert(data.end(), sector.begin(), sector.end());
    }

    return data;
}

void Human68kHandler::writeCluster(uint16_t cluster, const std::vector<uint8_t>& data) {
    uint32_t firstSector = m_firstDataSector + (cluster - 2) * m_sectorsPerCluster;

    for (uint8_t i = 0; i < m_sectorsPerCluster; ++i) {
        std::vector<uint8_t> sector(m_bytesPerSector, 0);
        size_t offset = i * m_bytesPerSector;
        size_t copySize = std::min(static_cast<size_t>(m_bytesPerSector),
                                   data.size() > offset ? data.size() - offset : 0);

        if (copySize > 0) {
            std::copy(data.begin() + offset, data.begin() + offset + copySize, sector.begin());
        }

        writeLogicalSector(firstSector + i, sector);
    }
}

//=============================================================================
// Directory Operations
//=============================================================================

std::vector<Human68kHandler::DirEntry> Human68kHandler::readRootDirectory() const {
    std::vector<DirEntry> entries;

    uint32_t rootStart = m_reservedSectors + (m_numberOfFATs * m_sectorsPerFAT);

    for (uint16_t i = 0; i < m_rootDirSectors; ++i) {
        auto sector = readLogicalSector(rootStart + i);

        size_t entriesPerSector = m_bytesPerSector / sizeof(DirEntry);
        for (size_t j = 0; j < entriesPerSector; ++j) {
            DirEntry entry;
            std::memcpy(&entry, sector.data() + j * sizeof(DirEntry), sizeof(DirEntry));
            entries.push_back(entry);
        }
    }

    return entries;
}

void Human68kHandler::writeRootDirectory(const std::vector<DirEntry>& entries) {
    uint32_t rootStart = m_reservedSectors + (m_numberOfFATs * m_sectorsPerFAT);
    size_t entriesPerSector = m_bytesPerSector / sizeof(DirEntry);

    for (uint16_t i = 0; i < m_rootDirSectors; ++i) {
        std::vector<uint8_t> sector(m_bytesPerSector, 0);

        for (size_t j = 0; j < entriesPerSector; ++j) {
            size_t entryIdx = i * entriesPerSector + j;
            if (entryIdx < entries.size()) {
                std::memcpy(sector.data() + j * sizeof(DirEntry),
                           &entries[entryIdx], sizeof(DirEntry));
            }
        }

        writeLogicalSector(rootStart + i, sector);
    }
}

int Human68kHandler::findDirectoryEntry(const std::vector<DirEntry>& entries,
                                        const std::string& filename) const {
    char name[8], ext[3];
    parseFilename(filename, name, ext);

    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];

        // Skip free and end entries
        if (static_cast<uint8_t>(entry.name[0]) == DIR_FREE ||
            static_cast<uint8_t>(entry.name[0]) == DIR_END) {
            continue;
        }

        // Skip volume label
        if (entry.attr & ATTR_VOLUME_ID) {
            continue;
        }

        if (std::memcmp(entry.name, name, 8) == 0 &&
            std::memcmp(entry.ext, ext, 3) == 0) {
            return static_cast<int>(i);
        }
    }

    return -1;
}

//=============================================================================
// Filename Handling
//=============================================================================

std::string Human68kHandler::formatFilename(const char* name, const char* ext) const {
    std::string result;

    // Copy name, trim trailing spaces
    for (int i = 7; i >= 0; --i) {
        if (name[i] != ' ') {
            result = std::string(name, i + 1);
            break;
        }
    }

    // Add extension if present
    bool hasExt = false;
    for (int i = 0; i < 3; ++i) {
        if (ext[i] != ' ') {
            hasExt = true;
            break;
        }
    }

    if (hasExt) {
        result += '.';
        for (int i = 2; i >= 0; --i) {
            if (ext[i] != ' ') {
                result += std::string(ext, i + 1);
                break;
            }
        }
    }

    return result;
}

void Human68kHandler::parseFilename(const std::string& filename, char* name, char* ext) const {
    std::memset(name, ' ', 8);
    std::memset(ext, ' ', 3);

    // Find extension
    size_t dotPos = filename.rfind('.');
    std::string baseName, extension;

    if (dotPos != std::string::npos) {
        baseName = filename.substr(0, dotPos);
        extension = filename.substr(dotPos + 1);
    } else {
        baseName = filename;
    }

    // Convert to uppercase and copy
    for (size_t i = 0; i < std::min(baseName.length(), size_t(8)); ++i) {
        name[i] = std::toupper(static_cast<unsigned char>(baseName[i]));
    }

    for (size_t i = 0; i < std::min(extension.length(), size_t(3)); ++i) {
        ext[i] = std::toupper(static_cast<unsigned char>(extension[i]));
    }
}

//=============================================================================
// FileSystemHandler Interface Implementation
//=============================================================================

bool Human68kHandler::initialize(DiskImage* disk) {
    m_disk = disk;

    if (!m_disk || m_disk->getRawData().empty()) {
        return false;
    }

    return parseBPB();
}

std::vector<FileEntry> Human68kHandler::listFiles(const std::string& path) {
    std::vector<FileEntry> files;

    if (path.empty() || path == "/" || path == "\\") {
        // List root directory
        auto entries = readRootDirectory();

        for (const auto& entry : entries) {
            if (static_cast<uint8_t>(entry.name[0]) == DIR_FREE ||
                static_cast<uint8_t>(entry.name[0]) == DIR_END) {
                continue;
            }

            if (entry.attr & ATTR_VOLUME_ID) {
                continue;
            }

            files.push_back(dirEntryToFileEntry(entry));
        }
    } else {
        // Subdirectory listing
        auto [cluster, name] = resolvePath(path);
        if (cluster == 0) {
            return files;  // Path not found
        }

        auto entries = getDirectoryEntries(cluster);
        for (const auto& entry : entries) {
            if (static_cast<uint8_t>(entry.name[0]) == DIR_FREE ||
                static_cast<uint8_t>(entry.name[0]) == DIR_END) {
                continue;
            }

            // Skip . and .. entries
            if (entry.name[0] == '.') {
                continue;
            }

            if (entry.attr & ATTR_VOLUME_ID) {
                continue;
            }

            files.push_back(dirEntryToFileEntry(entry));
        }
    }

    return files;
}

FileEntry Human68kHandler::dirEntryToFileEntry(const DirEntry& entry) const {
    FileEntry fe;
    fe.name = formatFilename(entry.name, entry.ext);
    fe.size = entry.fileSize;
    fe.isDirectory = (entry.attr & ATTR_DIRECTORY) != 0;
    fe.attributes = entry.attr;

    // Convert DOS date/time to std::time_t
    // Date: bits 0-4 = day, 5-8 = month, 9-15 = year from 1980
    // Time: bits 0-4 = seconds/2, 5-10 = minutes, 11-15 = hours
    struct std::tm tm = {};
    tm.tm_year = ((entry.date >> 9) & 0x7F) + 80;  // Years since 1900
    tm.tm_mon = ((entry.date >> 5) & 0x0F) - 1;    // 0-11
    tm.tm_mday = entry.date & 0x1F;
    tm.tm_hour = (entry.time >> 11) & 0x1F;
    tm.tm_min = (entry.time >> 5) & 0x3F;
    tm.tm_sec = (entry.time & 0x1F) * 2;

    fe.modifiedTime = std::mktime(&tm);

    return fe;
}

std::vector<uint8_t> Human68kHandler::readFile(const std::string& filename) {
    // A name with a separator is a path: look in its parent directory only
    // (never match the whole string against root, where an older rdedisktool
    // could have stored an entry literally named "SUB/A.TXT").
    std::vector<DirEntry> entries;
    int idx = -1;
    std::string parent, leaf;
    uint16_t dirCluster = 0;
    if (filename.find_first_of("/\\") == std::string::npos) {
        entries = readRootDirectory();
        idx = findDirectoryEntry(entries, filename);
    } else if (splitParentPath(filename, parent, leaf) &&
               resolveDirCluster(parent, dirCluster)) {
        entries = getDirectoryEntries(dirCluster);
        idx = findDirectoryEntry(entries, leaf);
    }

    if (idx < 0) {
        throw std::runtime_error("File not found: " + filename);
    }

    const auto& entry = entries[idx];
    std::vector<uint8_t> data;
    data.reserve(entry.fileSize);

    auto chain = getClusterChain(entry.startCluster);

    for (uint16_t cluster : chain) {
        auto clusterData = readCluster(cluster);
        data.insert(data.end(), clusterData.begin(), clusterData.end());
    }

    // Trim to actual file size
    if (data.size() > entry.fileSize) {
        data.resize(entry.fileSize);
    }

    return data;
}

bool Human68kHandler::writeFile(const std::string& filename,
                               const std::vector<uint8_t>& data,
                               const FileMetadata& metadata) {
    repairOversizedBpb();
    std::string parent, leaf;
    uint16_t dirCluster = 0;
    if (!splitParentPath(filename, parent, leaf) || !resolveDirCluster(parent, dirCluster)) {
        return false;  // Parent directory missing (it is never created here)
    }

    {
        auto current = getDirectoryEntries(dirCluster);
        int existing = findDirectoryEntry(current, leaf);
        if (existing >= 0 && (current[existing].attr & ATTR_DIRECTORY)) {
            return false;  // A directory has this name
        }
    }

    // Delete existing file if present
    deleteFile(filename);

    auto entries = getDirectoryEntries(dirCluster);
    auto fat = readFAT();

    if (findDirectoryEntry(entries, leaf) >= 0) {
        return false;  // Still there (duplicate entries on a damaged disk)
    }

    // Find free directory entry
    int freeIdx = -1;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (static_cast<uint8_t>(entries[i].name[0]) == DIR_FREE ||
            static_cast<uint8_t>(entries[i].name[0]) == DIR_END) {
            freeIdx = static_cast<int>(i);
            break;
        }
    }

    if (freeIdx < 0) {
        // Root has a fixed size; a subdirectory grows by one cluster.
        const size_t oldSize = entries.size();
        if (dirCluster == 0 || !extendDirectory(fat, dirCluster, entries)) {
            return false;  // No free directory entries
        }
        freeIdx = static_cast<int>(oldSize);
    }

    // Allocate clusters for data
    uint16_t firstCluster = 0;
    uint16_t prevCluster = 0;
    size_t bytesPerCluster = m_sectorsPerCluster * m_bytesPerSector;
    size_t clustersNeeded = (data.size() + bytesPerCluster - 1) / bytesPerCluster;

    if (clustersNeeded == 0) {
        clustersNeeded = 1;  // At least one cluster for empty files? Or 0?
    }

    for (size_t i = 0; i < clustersNeeded; ++i) {
        uint16_t cluster = allocateCluster(fat);
        if (cluster == 0) {
            // Out of space - free already allocated clusters
            if (firstCluster != 0) {
                freeClusterChain(fat, firstCluster);
            }
            return false;
        }

        if (firstCluster == 0) {
            firstCluster = cluster;
        }

        if (prevCluster != 0) {
            setFATEntry(fat, prevCluster, cluster);
        }

        // Write data to cluster
        std::vector<uint8_t> clusterData(bytesPerCluster, 0);
        size_t offset = i * bytesPerCluster;
        size_t copySize = std::min(bytesPerCluster, data.size() - offset);
        if (copySize > 0 && offset < data.size()) {
            std::copy(data.begin() + offset, data.begin() + offset + copySize, clusterData.begin());
        }
        writeCluster(cluster, clusterData);

        prevCluster = cluster;
    }

    // Create directory entry
    DirEntry& entry = entries[freeIdx];
    std::memset(&entry, 0, sizeof(DirEntry));
    parseFilename(leaf, entry.name, entry.ext);
    entry.attr = ATTR_ARCHIVE;
    entry.startCluster = firstCluster;
    entry.fileSize = static_cast<uint32_t>(data.size());

    // Set current date/time (simplified)
    // Using a default date for now
    entry.date = ((2024 - 1980) << 9) | (1 << 5) | 1;  // 2024-01-01
    entry.time = (12 << 11) | (0 << 5) | 0;  // 12:00:00

    // Write FAT and directory (the FAT first: a grown directory's new
    // cluster must be in its chain before setDirectoryEntries follows it)
    writeFAT(fat);
    setDirectoryEntries(dirCluster, entries);

    return true;
}

bool Human68kHandler::deleteFile(const std::string& filename) {
    repairOversizedBpb();
    std::string parent, leaf;
    uint16_t dirCluster = 0;
    if (!splitParentPath(filename, parent, leaf) || !resolveDirCluster(parent, dirCluster)) {
        return false;  // File not found
    }
    auto entries = getDirectoryEntries(dirCluster);
    int idx = findDirectoryEntry(entries, leaf);

    if (idx < 0) {
        return false;  // File not found
    }

    auto& entry = entries[idx];

    // Cannot delete directories with this method
    if (entry.attr & ATTR_DIRECTORY) {
        return false;
    }

    // Free cluster chain
    auto fat = readFAT();
    if (entry.startCluster >= 2) {
        freeClusterChain(fat, entry.startCluster);
    }

    // Mark entry as deleted
    entry.name[0] = static_cast<char>(DIR_FREE);

    writeFAT(fat);
    setDirectoryEntries(dirCluster, entries);

    return true;
}

bool Human68kHandler::renameFile(const std::string& oldName, const std::string& newName) {
    repairOversizedBpb();
    // Find last path separator (handles mixed / and \ separators)
    auto findLastSeparator = [](const std::string& path) -> size_t {
        size_t fwd = path.rfind('/');
        size_t back = path.rfind('\\');
        if (fwd == std::string::npos) return back;
        if (back == std::string::npos) return fwd;
        return std::max(fwd, back);
    };

    // Split oldName into parent directory and baseName
    size_t oldLastSlash = findLastSeparator(oldName);

    uint16_t parentCluster = 0;
    std::string oldBaseName;

    if (oldLastSlash != std::string::npos && oldLastSlash > 0) {
        std::string parentPath = oldName.substr(0, oldLastSlash);
        oldBaseName = oldName.substr(oldLastSlash + 1);
        auto [pCluster, pName] = resolvePath(parentPath);
        if (pCluster == 0) {
            return false;  // Parent directory not found
        }
        parentCluster = pCluster;
    } else {
        oldBaseName = (oldLastSlash == 0) ? oldName.substr(1) : oldName;
    }

    if (oldBaseName.empty()) {
        return false;
    }

    // Split newName into parent directory and baseName
    size_t newLastSlash = findLastSeparator(newName);

    uint16_t newParentCluster = 0;
    std::string newBaseName;

    if (newLastSlash != std::string::npos && newLastSlash > 0) {
        std::string newParentPath = newName.substr(0, newLastSlash);
        newBaseName = newName.substr(newLastSlash + 1);
        auto [pCluster, pName] = resolvePath(newParentPath);
        if (pCluster == 0) {
            return false;  // Parent directory not found
        }
        newParentCluster = pCluster;
    } else {
        newBaseName = (newLastSlash == 0) ? newName.substr(1) : newName;
    }

    if (newBaseName.empty()) {
        return false;
    }

    // Cross-directory rename not supported
    if (parentCluster != newParentCluster) {
        return false;
    }

    // Read parent directory entries
    auto entries = getDirectoryEntries(parentCluster);

    int oldIndex = findDirectoryEntry(entries, oldBaseName);
    if (oldIndex < 0) {
        return false;  // Source not found
    }

    int newIndex = findDirectoryEntry(entries, newBaseName);
    if (newIndex >= 0 && newIndex != oldIndex) {
        return false;  // Destination name collision
    }

    // Update the entry name (baseName only — parseFilename doesn't handle path separators)
    parseFilename(newBaseName, entries[oldIndex].name, entries[oldIndex].ext);

    // Write back to parent directory
    setDirectoryEntries(parentCluster, entries);

    return true;
}

size_t Human68kHandler::getFreeSpace() const {
    return countFreeClusters() * m_sectorsPerCluster * m_bytesPerSector;
}

size_t Human68kHandler::getTotalSpace() const {
    return m_totalClusters * m_sectorsPerCluster * m_bytesPerSector;
}

bool Human68kHandler::fileExists(const std::string& filename) const {
    std::string parent, leaf;
    uint16_t dirCluster = 0;
    if (!splitParentPath(filename, parent, leaf) || !resolveDirCluster(parent, dirCluster)) {
        return false;
    }
    return findDirectoryEntry(getDirectoryEntries(dirCluster), leaf) >= 0;
}

bool Human68kHandler::format(const std::string& volumeName) {
    if (!m_disk) {
        return false;
    }

    // When formatting a brand-new image via setDisk(), BPB cache values may still
    // be defaults (or zero). Recompute key fields from image geometry.
    const DiskGeometry geom = m_disk->getGeometry();
    if (geom.bytesPerSector > 0) {
        m_bytesPerSector = static_cast<uint16_t>(geom.bytesPerSector);
    }
    if (geom.sectorsPerTrack > 0) {
        m_sectorsPerTrack = static_cast<uint16_t>(geom.sectorsPerTrack);
    }
    if (geom.sides > 0) {
        m_numberOfHeads = static_cast<uint16_t>(geom.sides);
    }

    const size_t totalSectors = geom.totalSectors();
    if (totalSectors > 0) {
        m_totalSectors = static_cast<uint16_t>(std::min<size_t>(totalSectors, 0xFFFF));
    }

    m_rootDirSectors = static_cast<uint16_t>(((m_rootEntryCount * 32) + (m_bytesPerSector - 1)) / m_bytesPerSector);
    m_firstDataSector = static_cast<uint16_t>(m_reservedSectors + (m_numberOfFATs * m_sectorsPerFAT) + m_rootDirSectors);
    if (m_firstDataSector >= m_totalSectors) {
        return false;
    }
    m_dataSectors = static_cast<uint16_t>(m_totalSectors - m_firstDataSector);
    m_totalClusters = static_cast<uint16_t>(m_dataSectors / m_sectorsPerCluster);
    if (m_totalClusters == 0) {
        return false;
    }

    // Initialize boot sector
    std::vector<uint8_t> bootSector(m_bytesPerSector, 0);

    // X68000 boot sector - JMP instruction
    bootSector[0] = 0xEB;
    bootSector[1] = 0x3C;
    bootSector[2] = 0x90;

    // OEM name
    std::memcpy(bootSector.data() + 3, "HUMAN68K", 8);

    // BPB
    bootSector[0x0B] = m_bytesPerSector & 0xFF;
    bootSector[0x0C] = (m_bytesPerSector >> 8) & 0xFF;
    bootSector[0x0D] = m_sectorsPerCluster;
    bootSector[0x0E] = m_reservedSectors & 0xFF;
    bootSector[0x0F] = (m_reservedSectors >> 8) & 0xFF;
    bootSector[0x10] = m_numberOfFATs;
    bootSector[0x11] = m_rootEntryCount & 0xFF;
    bootSector[0x12] = (m_rootEntryCount >> 8) & 0xFF;
    bootSector[0x13] = m_totalSectors & 0xFF;
    bootSector[0x14] = (m_totalSectors >> 8) & 0xFF;
    bootSector[0x15] = m_mediaDescriptor;
    bootSector[0x16] = m_sectorsPerFAT & 0xFF;
    bootSector[0x17] = (m_sectorsPerFAT >> 8) & 0xFF;
    bootSector[0x18] = m_sectorsPerTrack & 0xFF;
    bootSector[0x19] = (m_sectorsPerTrack >> 8) & 0xFF;
    bootSector[0x1A] = m_numberOfHeads & 0xFF;
    bootSector[0x1B] = (m_numberOfHeads >> 8) & 0xFF;

    writeLogicalSector(0, bootSector);

    // Initialize FAT
    std::vector<uint8_t> fat(m_sectorsPerFAT * m_bytesPerSector, 0);

    // First two entries are reserved
    fat[0] = m_mediaDescriptor;
    fat[1] = 0xFF;
    fat[2] = 0xFF;

    writeFAT(fat);

    // Initialize root directory
    std::vector<DirEntry> entries(m_rootEntryCount);
    std::memset(entries.data(), 0, entries.size() * sizeof(DirEntry));

    // Add volume label if provided
    if (!volumeName.empty()) {
        DirEntry& volEntry = entries[0];
        std::memset(volEntry.name, ' ', 8);
        std::memset(volEntry.ext, ' ', 3);

        size_t copyLen = std::min(volumeName.length(), size_t(11));
        for (size_t i = 0; i < copyLen; ++i) {
            if (i < 8) {
                volEntry.name[i] = std::toupper(static_cast<unsigned char>(volumeName[i]));
            } else {
                volEntry.ext[i - 8] = std::toupper(static_cast<unsigned char>(volumeName[i]));
            }
        }

        volEntry.attr = ATTR_VOLUME_ID;
    }

    writeRootDirectory(entries);

    return true;
}

std::string Human68kHandler::getVolumeName() const {
    auto entries = readRootDirectory();

    for (const auto& entry : entries) {
        if (static_cast<uint8_t>(entry.name[0]) == DIR_FREE ||
            static_cast<uint8_t>(entry.name[0]) == DIR_END) {
            continue;
        }

        if (entry.attr == ATTR_VOLUME_ID) {
            return formatFilename(entry.name, entry.ext);
        }
    }

    return "";
}

uint16_t Human68kHandler::countFreeClusters() const {
    auto fat = readFAT();
    uint16_t freeCount = 0;

    for (uint16_t cluster = 2; cluster < m_totalClusters + 2; ++cluster) {
        if (getFATEntry(fat, cluster) == FAT12_FREE) {
            ++freeCount;
        }
    }

    return freeCount;
}

Human68kHandler::ClusterInfo Human68kHandler::getClusterInfo() const {
    ClusterInfo info = {};
    auto fat = readFAT();

    info.totalClusters = m_totalClusters;

    for (uint16_t cluster = 2; cluster < m_totalClusters + 2; ++cluster) {
        uint16_t entry = getFATEntry(fat, cluster);

        if (entry == FAT12_FREE) {
            ++info.freeClusters;
        } else if (entry == FAT12_BAD) {
            ++info.badClusters;
        } else if (entry >= FAT12_RESERVED && entry < FAT12_BAD) {
            ++info.reservedClusters;
        } else {
            ++info.usedClusters;
        }
    }

    return info;
}

//=============================================================================
// Directory Operations
//=============================================================================

bool Human68kHandler::createDirectory(const std::string& path) {
    repairOversizedBpb();
    // Find parent directory (every component must be a directory)
    std::string parentPath, dirName;
    uint16_t parentCluster = 0;  // 0 = root directory
    if (!splitParentPath(path, parentPath, dirName) ||
        !resolveDirCluster(parentPath, parentCluster)) {
        return false;  // Parent not found
    }
    auto parentEntries = getDirectoryEntries(parentCluster);

    // Check if directory already exists
    if (findDirectoryEntry(parentEntries, dirName) >= 0) {
        return false;
    }

    // Find free entry
    int freeIdx = -1;
    for (size_t i = 0; i < parentEntries.size(); ++i) {
        if (static_cast<uint8_t>(parentEntries[i].name[0]) == DIR_FREE ||
            static_cast<uint8_t>(parentEntries[i].name[0]) == DIR_END) {
            freeIdx = static_cast<int>(i);
            break;
        }
    }

    if (freeIdx < 0 && parentCluster == 0) {
        return false;  // the root directory has a fixed size
    }
    auto fat = readFAT();
    if (freeIdx < 0) {
        // A full subdirectory grows by one cluster.
        const size_t oldSize = parentEntries.size();
        if (!extendDirectory(fat, parentCluster, parentEntries)) {
            return false;
        }
        freeIdx = static_cast<int>(oldSize);
    }

    // Allocate cluster for new directory
    uint16_t newCluster = allocateCluster(fat);
    if (newCluster == 0) {
        return false;
    }

    // Create directory entry
    DirEntry& entry = parentEntries[freeIdx];
    std::memset(&entry, 0, sizeof(DirEntry));
    parseFilename(dirName, entry.name, entry.ext);
    entry.attr = ATTR_DIRECTORY;
    entry.startCluster = newCluster;
    entry.fileSize = 0;

    // Initialize new directory with . and .. entries
    std::vector<DirEntry> newDirEntries(m_bytesPerSector / sizeof(DirEntry));
    std::memset(newDirEntries.data(), 0, newDirEntries.size() * sizeof(DirEntry));

    // . entry (self)
    std::memcpy(newDirEntries[0].name, ".       ", 8);
    std::memcpy(newDirEntries[0].ext, "   ", 3);
    newDirEntries[0].attr = ATTR_DIRECTORY;
    newDirEntries[0].startCluster = newCluster;

    // .. entry (parent)
    std::memcpy(newDirEntries[1].name, "..      ", 8);
    std::memcpy(newDirEntries[1].ext, "   ", 3);
    newDirEntries[1].attr = ATTR_DIRECTORY;
    newDirEntries[1].startCluster = parentCluster;

    // Write new directory cluster
    std::vector<uint8_t> clusterData(m_sectorsPerCluster * m_bytesPerSector, 0);
    std::memcpy(clusterData.data(), newDirEntries.data(),
                std::min(clusterData.size(), newDirEntries.size() * sizeof(DirEntry)));
    writeCluster(newCluster, clusterData);

    // Write FAT and parent directory
    writeFAT(fat);

    if (parentCluster == 0) {
        writeRootDirectory(parentEntries);
    } else {
        setDirectoryEntries(parentCluster, parentEntries);
    }

    return true;
}

bool Human68kHandler::deleteDirectory(const std::string& path) {
    repairOversizedBpb();
    auto [cluster, name] = resolvePath(path);
    if (cluster == 0) {
        return false;  // Directory not found
    }

    // Check if directory is empty
    auto entries = getDirectoryEntries(cluster);
    for (const auto& entry : entries) {
        if (static_cast<uint8_t>(entry.name[0]) == DIR_FREE ||
            static_cast<uint8_t>(entry.name[0]) == DIR_END) {
            continue;
        }

        // Skip . and ..
        if (entry.name[0] == '.') {
            continue;
        }

        return false;  // Directory not empty
    }

    // Find and delete directory entry in parent
    size_t lastSlash = path.rfind('/');
    if (lastSlash == std::string::npos) {
        lastSlash = path.rfind('\\');
    }

    std::vector<DirEntry> parentEntries;
    uint16_t parentCluster = 0;
    std::string dirName;

    if (lastSlash != std::string::npos && lastSlash > 0) {
        std::string parentPath = path.substr(0, lastSlash);
        dirName = path.substr(lastSlash + 1);
        auto [pCluster, pName] = resolvePath(parentPath);
        parentCluster = pCluster;
        parentEntries = (parentCluster == 0) ? readRootDirectory() : getDirectoryEntries(parentCluster);
    } else {
        dirName = (lastSlash == 0) ? path.substr(1) : path;
        parentEntries = readRootDirectory();
    }

    int idx = findDirectoryEntry(parentEntries, dirName);
    if (idx < 0) {
        return false;
    }

    // Free cluster and mark entry as deleted
    auto fat = readFAT();
    freeClusterChain(fat, parentEntries[idx].startCluster);
    parentEntries[idx].name[0] = static_cast<char>(DIR_FREE);

    writeFAT(fat);

    if (parentCluster == 0) {
        writeRootDirectory(parentEntries);
    } else {
        setDirectoryEntries(parentCluster, parentEntries);
    }

    return true;
}

bool Human68kHandler::isDirectory(const std::string& path) const {
    auto [cluster, name] = resolvePath(path);
    return cluster != 0 || path.empty() || path == "/" || path == "\\";
}

//=============================================================================
// Subdirectory Support
//=============================================================================

std::pair<uint16_t, std::string> Human68kHandler::resolvePath(const std::string& path) const {
    if (path.empty() || path == "/" || path == "\\") {
        return {0, ""};  // Root directory
    }

    std::string cleanPath = path;
    // Remove leading slash
    if (!cleanPath.empty() && (cleanPath[0] == '/' || cleanPath[0] == '\\')) {
        cleanPath = cleanPath.substr(1);
    }

    // Split path into components
    std::vector<std::string> components;
    size_t start = 0;
    for (size_t i = 0; i <= cleanPath.length(); ++i) {
        if (i == cleanPath.length() || cleanPath[i] == '/' || cleanPath[i] == '\\') {
            if (i > start) {
                components.push_back(cleanPath.substr(start, i - start));
            }
            start = i + 1;
        }
    }

    if (components.empty()) {
        return {0, ""};
    }

    // Traverse path
    uint16_t currentCluster = 0;  // Start at root
    auto entries = readRootDirectory();

    for (size_t i = 0; i < components.size(); ++i) {
        int idx = findDirectoryEntry(entries, components[i]);
        if (idx < 0) {
            return {0, ""};  // Not found
        }

        if (!(entries[idx].attr & ATTR_DIRECTORY)) {
            if (i == components.size() - 1) {
                // Last component is a file - return parent cluster
                return {currentCluster, components[i]};
            }
            return {0, ""};  // Not a directory
        }

        currentCluster = entries[idx].startCluster;

        if (i < components.size() - 1) {
            entries = getDirectoryEntries(currentCluster);
        }
    }

    return {currentCluster, components.back()};
}

bool Human68kHandler::splitParentPath(const std::string& path, std::string& parent,
                                      std::string& leaf) {
    const size_t sep = path.find_last_of("/\\");
    if (sep == std::string::npos) {
        parent.clear();
        leaf = path;
    } else {
        parent = path.substr(0, sep);
        leaf = path.substr(sep + 1);
    }
    return !(leaf.empty() || leaf == "." || leaf == "..");
}

bool Human68kHandler::resolveDirCluster(const std::string& path, uint16_t& cluster) const {
    uint16_t current = 0;  // root
    size_t start = 0;
    while (start <= path.size()) {
        size_t end = path.find_first_of("/\\", start);
        if (end == std::string::npos) {
            end = path.size();
        }
        const std::string component = path.substr(start, end - start);
        start = end + 1;
        if (component.empty()) {
            continue;  // leading, trailing or repeated separator
        }
        if (component == "." || component == "..") {
            return false;
        }
        auto entries = getDirectoryEntries(current);
        int idx = findDirectoryEntry(entries, component);
        if (idx < 0 || !(entries[idx].attr & ATTR_DIRECTORY) ||
            entries[idx].startCluster < 2 ||
            entries[idx].startCluster >= m_totalClusters + 2) {
            return false;
        }
        current = entries[idx].startCluster;
    }
    cluster = current;
    return true;
}

bool Human68kHandler::extendDirectory(std::vector<uint8_t>& fat, uint16_t dirCluster,
                                      std::vector<DirEntry>& entries) {
    if (dirCluster < 2) {
        return false;  // the root directory cannot grow
    }
    uint16_t tail = dirCluster;
    size_t steps = 0;
    for (uint16_t next = getFATEntry(fat, tail); next >= 2 && next < FAT12_RESERVED;
         next = getFATEntry(fat, tail)) {
        tail = next;
        if (++steps > m_totalClusters) {
            return false;  // looped chain
        }
    }
    const uint16_t added = allocateCluster(fat);  // marked end of chain
    if (added == 0) {
        return false;
    }
    setFATEntry(fat, tail, added);
    // Clear the new cluster now: it is not referenced until the caller
    // writes the FAT, and must never join the chain with stale bytes.
    writeCluster(added, std::vector<uint8_t>(m_sectorsPerCluster * m_bytesPerSector, 0));
    const size_t perCluster = (m_sectorsPerCluster * m_bytesPerSector) / sizeof(DirEntry);
    DirEntry empty;
    std::memset(&empty, 0, sizeof(DirEntry));
    // entries already covers the whole old chain; the new cluster follows it
    entries.resize(entries.size() + perCluster, empty);
    return true;
}

std::vector<Human68kHandler::DirEntry> Human68kHandler::readDirectoryCluster(uint16_t cluster) const {
    std::vector<DirEntry> entries;
    auto data = readCluster(cluster);

    size_t numEntries = data.size() / sizeof(DirEntry);
    entries.resize(numEntries);
    std::memcpy(entries.data(), data.data(), numEntries * sizeof(DirEntry));

    return entries;
}

void Human68kHandler::writeDirectoryCluster(uint16_t cluster, const std::vector<DirEntry>& entries) {
    std::vector<uint8_t> data(m_sectorsPerCluster * m_bytesPerSector, 0);
    size_t copySize = std::min(data.size(), entries.size() * sizeof(DirEntry));
    std::memcpy(data.data(), entries.data(), copySize);
    writeCluster(cluster, data);
}

int Human68kHandler::findEntryInDirectory(uint16_t cluster, const std::string& name) const {
    auto entries = getDirectoryEntries(cluster);
    return findDirectoryEntry(entries, name);
}

std::vector<Human68kHandler::DirEntry> Human68kHandler::getDirectoryEntries(uint16_t cluster) const {
    if (cluster == 0) {
        return readRootDirectory();
    }

    std::vector<DirEntry> allEntries;
    auto chain = getClusterChain(cluster);

    for (uint16_t c : chain) {
        auto entries = readDirectoryCluster(c);
        allEntries.insert(allEntries.end(), entries.begin(), entries.end());
    }

    return allEntries;
}

void Human68kHandler::setDirectoryEntries(uint16_t cluster, const std::vector<DirEntry>& entries) {
    if (cluster == 0) {
        writeRootDirectory(entries);
        return;
    }

    auto chain = getClusterChain(cluster);
    size_t entriesPerCluster = (m_sectorsPerCluster * m_bytesPerSector) / sizeof(DirEntry);

    for (size_t i = 0; i < chain.size(); ++i) {
        std::vector<DirEntry> clusterEntries;
        size_t start = i * entriesPerCluster;
        size_t end = std::min(start + entriesPerCluster, entries.size());

        if (start < entries.size()) {
            clusterEntries.assign(entries.begin() + start, entries.begin() + end);
        }

        // Pad to full cluster
        clusterEntries.resize(entriesPerCluster);
        writeDirectoryCluster(chain[i], clusterEntries);
    }
}

} // namespace rde
