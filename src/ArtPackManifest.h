// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// Pure C++14, zero-dependency HD art pack manifest & O(1) directory index
// (ADR-003 §3.4 & §3.6 #5). Intentionally depends ONLY on the C++14 standard
// library and OS directory/stat primitives (zero stb_image, xuocore, SDL3,
// or renderer headers) so standalone L1 unit tests compile cleanly.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <unordered_map>
#include <vector>

// Logical UO asset classes supported by the HD override pipeline (ADR-003 §3.4).
// Numeric values 0..5 match ArtReplacerKind 1:1.
enum ArtAssetKind : uint8_t
{
    ArtAssetKind_Gump = 0,
    ArtAssetKind_Art = 1,
    ArtAssetKind_Land = 2,
    ArtAssetKind_Texmap = 3,
    ArtAssetKind_Light = 4,
    ArtAssetKind_Anim = 5,
    ArtAssetKind_Count = 6,
};

// Strictly 3 logical material channels ONLY (ADR-003 §3.1: albedo, _n, _e; NO _orm!).
enum ArtMaterialChannel : uint8_t
{
    ArtMaterialChannel_Albedo = 0,
    ArtMaterialChannel_Normal = 1,
    ArtMaterialChannel_Emissive = 2,
    ArtMaterialChannel_Count = 3,
};

static_assert(
    ArtMaterialChannel_Count == 3,
    "ADR-003 locks HD asset channels strictly to 3 maps: albedo, _n, _e (no _orm)");

struct ArtPackFileStamp
{
    uint64_t mtimeSec = 0;
    uint64_t mtimeNsec = 0;
    uint64_t fileSize = 0;

    bool operator==(const ArtPackFileStamp &other) const
    {
        return mtimeSec == other.mtimeSec && mtimeNsec == other.mtimeNsec &&
               fileSize == other.fileSize;
    }
};

struct ArtPackEntry
{
    ArtAssetKind kind = ArtAssetKind_Art;
    uint32_t id = 0;
    // Animation frame coordinates (used only when isAnimFrame == true)
    uint16_t animGraphic = 0;
    uint8_t animGroup = 0;
    uint8_t animDirection = 0;
    uint8_t animFrame = 0;
    bool isAnimFrame = false;

    // Resolved filesystem paths (empty when absent).
    // Strictly 3 channels: albedo, _n (normal), _e (emissive + scalar roughness/AO).
    std::string albedoPath;
    std::string normalPath;
    std::string emissivePath;

    // Per-channel file stamps captured from existing stat() calls (0 extra syscalls)
    // so in-place file overwrites trigger eviction callbacks on Rebuild() (ADR-003 §3.6 #5).
    ArtPackFileStamp albedoStamp;
    ArtPackFileStamp normalStamp;
    ArtPackFileStamp emissiveStamp;

    uint8_t texScale = 1; // Validated integer scale: 1, 2, or 4
    bool albedoIsKtx2 = false;
    bool normalIsKtx2 = false;
    bool emissiveIsKtx2 = false;
    bool fromManifestJson = false;

    bool HasSidecars() const { return !normalPath.empty() || !emissivePath.empty(); }
    bool IsHD() const { return albedoIsKtx2 || texScale > 1u || HasSidecars(); }
};

struct ArtPackChange
{
    ArtAssetKind kind = ArtAssetKind_Art;
    uint32_t id = 0;
    uint16_t animGraphic = 0;
    bool isAnimFrame = false;
    bool added = false;
    bool removed = false;
    bool modified = false;
};

struct ArtPackManifestStats
{
    uint64_t generation = 0;
    uint64_t entryCount = 0;
    uint64_t animFrameCount = 0;
    uint64_t rootMtimeSec = 0;
    uint64_t subtreeFingerprint = 0;
    uint64_t statCallsDuringBuild = 0;
    uint64_t statCallsOnLookup = 0; // Guaranteed 0 on cache hit and cache miss!
    uint64_t lookupHits = 0;
    uint64_t lookupMisses = 0;
    uint64_t rebuildCount = 0;
    uint64_t ignoredOrmFiles = 0;
};

struct ArtPackRebuildResult
{
    bool succeeded = false;
    bool rootExists = false;
    uint64_t generation = 0;
    std::vector<ArtPackChange> changes;
};

typedef void (*ArtPackEvictCallback)(
    ArtAssetKind kind, uint32_t id, bool isAnimFrame, uint16_t animGraphic, void *userData);

class ArtPackManifest
{
public:
    ArtPackManifest() = default;
    ~ArtPackManifest() = default;

    // Key builders (O(1) hash map keys)
    static uint64_t MakeKey(ArtAssetKind kind, uint32_t id);
    static uint64_t MakeAnimFrameKey(
        uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame);

    // Validated integer TexScale helpers: strictly {1, 2, 4}.
    static uint8_t ValidateTexScale(int rawScale, uint8_t fallback = 1);
    static uint8_t InferTexScaleFromDims(
        int physicalWidth, int physicalHeight, int logicalWidth, int logicalHeight);

    // Parses kind string ("gump", "art", "land", "texmap", "light", "anim" & plural aliases).
    static bool ParseKindName(const std::string &name, ArtAssetKind &outKind);
    static const char *KindName(ArtAssetKind kind);

    // Computes a recursive subtree fingerprint (root + subdirs + files mtime/size/count)
    // so APFS subdirectory additions and in-place overwrites are reliably detected (ADR-003 §3.6 #5).
    static bool ComputeSubtreeFingerprint(
        const std::string &rootDir,
        uint64_t &outFingerprint,
        uint64_t &outRootMtimeSec,
        uint64_t *outStatCalls = nullptr);

    // Clears all entries and resets state.
    void Clear();

    // Rebuilds the in-memory index from `rootDir` (directory scan + any manifest.json files),
    // computes exact delta vs. previous generation, and invokes `onEvict` for every added,
    // removed, or modified asset ID.
    ArtPackRebuildResult Rebuild(
        const std::string &rootDir,
        ArtPackEvictCallback onEvict = nullptr,
        void *userData = nullptr);

    // Parses a single manifest.json payload directly (primarily for unit tests and pack tooling).
    // Merges parsed entries into the manifest without requiring a full directory scan.
    bool LoadManifestJsonString(
        const std::string &jsonText,
        const std::string &baseDir,
        std::string *outError = nullptr,
        bool checkFilesOnDisk = false);

    // Checks recursive subtree mtime/fingerprint of the active root; rebuilds and fires `onEvict`
    // ONLY when the directory tree actually changed. Returns true if a rebuild occurred.
    bool CheckMtimeAndRebuild(
        ArtPackEvictCallback onEvict = nullptr,
        void *userData = nullptr,
        ArtPackRebuildResult *outResult = nullptr);

    // O(1) in-memory lookups: strictly 0 stat() syscalls on both hit and miss!
    const ArtPackEntry *Find(ArtAssetKind kind, uint32_t id) const;
    const ArtPackEntry *FindAnimFrame(
        uint16_t graphic, uint8_t group, uint8_t direction, uint8_t frame) const;
    bool Has(ArtAssetKind kind, uint32_t id) const;
    bool HasAnyOfKind(ArtAssetKind kind) const;

    const std::string &RootDir() const { return m_rootDir; }
    const std::string &PackId() const { return m_packId; }
    const std::string &PackFormat() const { return m_packFormat; }
    uint8_t DefaultTexScale() const { return m_defaultTexScale; }
    uint64_t Generation() const { return m_generation; }
    ArtPackManifestStats Stats() const;

private:
    static bool EntriesEqual(const ArtPackEntry &a, const ArtPackEntry &b);
    static bool IsSafeRelativePath(const std::string &relPath);
    static std::string JoinPath(const std::string &base, const std::string &rel);
    static std::string ToLowerAscii(const std::string &input);
    static int ExtensionPriority(const std::string &extLower);

    void ScanDirectoryTree(
        const std::string &rootDir,
        std::unordered_map<uint64_t, ArtPackEntry> &entries,
        std::unordered_map<uint64_t, ArtPackEntry> &animFrames,
        uint64_t &statCalls,
        uint64_t &ignoredOrmFiles);

    bool ParseManifestJsonInto(
        const std::string &jsonText,
        const std::string &baseDir,
        std::unordered_map<uint64_t, ArtPackEntry> &entries,
        std::unordered_map<uint64_t, ArtPackEntry> &animFrames,
        bool checkFilesOnDisk,
        uint64_t &statCalls,
        uint64_t &ignoredOrmFiles,
        std::string *outError);

    void RecomputeKindCounts();

    std::string m_rootDir;
    std::string m_packId;
    std::string m_packFormat;
    uint8_t m_defaultTexScale = 1;
    uint64_t m_generation = 0;
    uint64_t m_rootMtimeSec = 0;
    uint64_t m_subtreeFingerprint = 0;
    uint64_t m_statCallsDuringBuild = 0;
    uint64_t m_rebuildCount = 0;
    uint64_t m_ignoredOrmFiles = 0;
    mutable uint64_t m_lookupHits = 0;
    mutable uint64_t m_lookupMisses = 0;

    uint32_t m_kindCounts[ArtAssetKind_Count] = { 0, 0, 0, 0, 0, 0 };
    std::unordered_map<uint64_t, ArtPackEntry> m_entries;
    std::unordered_map<uint64_t, ArtPackEntry> m_animFrames;
};
