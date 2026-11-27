// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 CrossUO Team

// Standalone C++14 L1 unit tests for MOD-032 (ADR-003):
//   1. Pure zero-dep ArtPackManifest (0 stat() on cache miss, recursive subtree
//      mtime rebuild + native-sprite eviction callback including in-place file
//      overwrites, extension priority .ktx2 > .png > .bmp > .jpg, TexScale
//      validation & dimension inference, _n/_e sidecar resolution, strict _orm
//      rejection, malformed JSON, embedded NUL & path-traversal safety, CC0 fixture).
//   2. Optional end-to-end upstream BasisU/KTX2 transcoding checks when compiled
//      with -DXUO_TEST_BASISU alongside external/basisu/basisu_transcoder.cpp
//      (verifying real upstream BinomialLLC/basis_universal + Zstd FSE-compressed
//      KTX2/UASTC -> Khronos-validated ASTC 4x4, BC3/DXT5, DXT5nm with R=0/B=0,
//      RGBA8, 4x4 block padding, BC3 pass-through normal-map guard, and bounds
//      safety under -fno-exceptions).

#include "ArtPackManifest.h"

#if defined(XUO_TEST_BASISU)
#include "external/basisu/basisu_transcoder.h"
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#endif

namespace
{

int g_failures = 0;

#define CHECK(cond)                                                                                \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond);                      \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

bool WriteFileBytes(const std::string &path, const std::string &content)
{
    std::ofstream ofs(path.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    if (!ofs.is_open())
    {
        return false;
    }
    ofs.write(content.data(), std::streamsize(content.size()));
    return ofs.good();
}

bool ReadFileText(const std::string &path, std::string &out)
{
    std::ifstream ifs(path.c_str(), std::ios::in | std::ios::binary);
    if (!ifs.is_open())
    {
        return false;
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    out = oss.str();
    return true;
}

void MakeDir(const std::string &path)
{
#if defined(_WIN32)
    _mkdir(path.c_str());
#else
    mkdir(path.c_str(), 0755);
#endif
}

struct EvictRecord
{
    ArtAssetKind kind;
    uint32_t id;
    bool isAnimFrame;
    uint16_t animGraphic;
};

void RecordEvictCallback(
    ArtAssetKind kind, uint32_t id, bool isAnimFrame, uint16_t animGraphic, void *userData)
{
    auto *vec = static_cast<std::vector<EvictRecord> *>(userData);
    EvictRecord rec;
    rec.kind = kind;
    rec.id = id;
    rec.isAnimFrame = isAnimFrame;
    rec.animGraphic = animGraphic;
    vec->push_back(rec);
}

std::string FindFixturePath()
{
    std::string self(__FILE__);
    const size_t slash = self.find_last_of("/\\");
    if (slash != std::string::npos)
    {
        return self.substr(0, slash) + "/fixtures/hd_manifest_fixture.json";
    }
    return "crossuo/tests/fixtures/hd_manifest_fixture.json";
}

void TestTexScaleValidationAndInference()
{
    CHECK(ArtPackManifest::ValidateTexScale(1) == 1u);
    CHECK(ArtPackManifest::ValidateTexScale(2) == 2u);
    CHECK(ArtPackManifest::ValidateTexScale(4) == 4u);
    CHECK(ArtPackManifest::ValidateTexScale(0, 1u) == 1u);
    CHECK(ArtPackManifest::ValidateTexScale(3, 2u) == 2u);
    CHECK(ArtPackManifest::ValidateTexScale(8, 1u) == 1u);
    CHECK(ArtPackManifest::ValidateTexScale(-2, 4u) == 4u);

    CHECK(ArtPackManifest::InferTexScaleFromDims(44, 44, 44, 44) == 1u);
    CHECK(ArtPackManifest::InferTexScaleFromDims(88, 88, 44, 44) == 2u);
    CHECK(ArtPackManifest::InferTexScaleFromDims(176, 176, 44, 44) == 4u);
    CHECK(ArtPackManifest::InferTexScaleFromDims(128, 128, 64, 64) == 2u);
    CHECK(ArtPackManifest::InferTexScaleFromDims(0, 0, 44, 44) == 1u);
}

void TestSyntheticCc0FixtureAndZeroStatMisses()
{
    const std::string fixturePath = FindFixturePath();
    std::string jsonText;
    CHECK(ReadFileText(fixturePath, jsonText));

    ArtPackManifest manifest;
    std::string err;
    CHECK(manifest.LoadManifestJsonString(jsonText, "/synthetic/pack", &err, false));
    CHECK(manifest.PackId() == "britannia-hd-synthetic-cc0");
    CHECK(manifest.PackFormat() == "ktx2-uastc");
    CHECK(manifest.DefaultTexScale() == 2u);

    const ArtPackEntry *land3 = manifest.Find(ArtAssetKind_Land, 3u);
    CHECK(land3 != nullptr);
    if (land3 != nullptr)
    {
        CHECK(land3->albedoPath == "/synthetic/pack/land/3.ktx2");
        CHECK(land3->normalPath == "/synthetic/pack/land/3_n.ktx2");
        CHECK(land3->emissivePath == "/synthetic/pack/land/3_e.ktx2");
        CHECK(land3->texScale == 2u);
        CHECK(land3->albedoIsKtx2);
        CHECK(land3->normalIsKtx2);
        CHECK(land3->emissiveIsKtx2);
        CHECK(land3->IsHD());
    }

    const ArtPackEntry *art1234 = manifest.Find(ArtAssetKind_Art, 1234u);
    CHECK(art1234 != nullptr);
    if (art1234 != nullptr)
    {
        CHECK(art1234->texScale == 4u);
        CHECK(art1234->normalPath == "/synthetic/pack/art/1234_n.ktx2");
        CHECK(art1234->emissivePath == "/synthetic/pack/art/1234_e.ktx2");
    }

    const ArtPackEntry *gump500 = manifest.Find(ArtAssetKind_Gump, 500u);
    CHECK(gump500 != nullptr);
    if (gump500 != nullptr)
    {
        CHECK(!gump500->albedoIsKtx2);
        CHECK(gump500->normalPath.empty());
        CHECK(gump500->emissivePath.empty());
        CHECK(gump500->texScale == 2u);
        CHECK(gump500->IsHD());
    }

    const ArtPackEntry *tex12 = manifest.Find(ArtAssetKind_Texmap, 12u);
    CHECK(tex12 != nullptr);
    if (tex12 != nullptr)
    {
        CHECK(tex12->normalPath == "/synthetic/pack/texmaps/12_n.ktx2");
        CHECK(tex12->emissivePath.empty());
    }

    const ArtPackEntry *light2 = manifest.Find(ArtAssetKind_Light, 2u);
    CHECK(light2 != nullptr);
    if (light2 != nullptr)
    {
        CHECK(light2->emissivePath == "/synthetic/pack/lights/2_e.png");
        CHECK(light2->texScale == 1u);
        CHECK(light2->HasSidecars());
        CHECK(light2->IsHD());
    }

    const ArtPackEntry *animFrame = manifest.FindAnimFrame(400u, 0u, 1u, 0u);
    CHECK(animFrame != nullptr);
    if (animFrame != nullptr)
    {
        CHECK(animFrame->isAnimFrame);
        CHECK(animFrame->animGraphic == 400u);
        CHECK(animFrame->normalPath == "/synthetic/pack/anim/400_0_1_0_n.ktx2");
        CHECK(animFrame->emissivePath == "/synthetic/pack/anim/400_0_1_0_e.ktx2");
    }

    // Verify 0 stat() syscalls across 10,000 cache misses
    const ArtPackManifestStats before = manifest.Stats();
    for (uint32_t id = 10000u; id < 20000u; ++id)
    {
        CHECK(manifest.Find(ArtAssetKind_Art, id) == nullptr);
    }
    const ArtPackManifestStats after = manifest.Stats();
    CHECK(after.statCallsOnLookup == 0ULL);
    CHECK(after.statCallsDuringBuild == before.statCallsDuringBuild);
    CHECK(after.lookupMisses == before.lookupMisses + 10000ULL);
}

void TestMalformedAndUnsafeManifestSafety()
{
    ArtPackManifest manifest;
    std::string err;

    CHECK(!manifest.LoadManifestJsonString("{not valid json", "/tmp", &err, false));
    CHECK(!err.empty());

    err.clear();
    CHECK(!manifest.LoadManifestJsonString(
        "{\"schemaVersion\": 99, \"entries\": []}", "/tmp", &err, false));

    // Reject embedded NUL (\u0000) in JSON string
    err.clear();
    CHECK(!manifest.LoadManifestJsonString(
        "{\"schemaVersion\": 1, \"entries\": [{\"kind\": \"art\", \"id\": 5, \"albedo\": \"art/5\\u0000.png\"}]}",
        "/tmp",
        &err,
        false));

    const std::string hostileJson =
        "{"
        "  \"schemaVersion\": 1,"
        "  \"defaultTexScale\": 2,"
        "  \"entries\": ["
        "    {\"kind\": \"art\", \"id\": 7, \"albedo\": \"../etc/passwd.png\"},"
        "    {\"kind\": \"art\", \"id\": 8, \"albedo\": \"/abs/path.ktx2\"},"
        "    {\"kind\": \"art\", \"id\": 9, \"albedo\": \"art/9.ktx2\", \"orm\": \"art/9_orm.ktx2\", \"texScale\": 3}"
        "  ]"
        "}";
    CHECK(manifest.LoadManifestJsonString(hostileJson, "/safe/root", &err, false));
    CHECK(manifest.Find(ArtAssetKind_Art, 7u) == nullptr);
    CHECK(manifest.Find(ArtAssetKind_Art, 8u) == nullptr);
    const ArtPackEntry *e9 = manifest.Find(ArtAssetKind_Art, 9u);
    CHECK(e9 != nullptr);
    if (e9 != nullptr)
    {
        CHECK(e9->texScale == 2u);
        CHECK(e9->normalPath.empty());
        CHECK(e9->emissivePath.empty());
    }
    CHECK(manifest.Stats().ignoredOrmFiles == 1ULL);
}

void TestDirectoryScanMtimeRebuildAndEviction()
{
#if !defined(_WIN32)
    char tmpl[] = "/tmp/xuo_mod032_manifest_XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (dir == nullptr)
    {
        return;
    }
    const std::string root(dir);
    const std::string artDir = root + "/art";
    const std::string landDir = root + "/land";
    const std::string animDir = root + "/anim";
    MakeDir(artDir);
    MakeDir(landDir);
    MakeDir(animDir);

    // .ktx2 beats .png; .png beats .bmp even though .bmp sorts first alphabetically!
    CHECK(WriteFileBytes(artDir + "/42.png", "PNG_FALLBACK"));
    CHECK(WriteFileBytes(artDir + "/42.ktx2", "KTX2_PREFERRED"));
    CHECK(WriteFileBytes(artDir + "/42_n.ktx2", "NORMAL_KTX2"));
    CHECK(WriteFileBytes(artDir + "/42_e.png", "EMISSIVE_PNG"));
    CHECK(WriteFileBytes(artDir + "/42_orm.ktx2", "FORBIDDEN_ORM"));
    CHECK(WriteFileBytes(artDir + "/77.bmp", "BMP_LOWER_PRIORITY"));
    CHECK(WriteFileBytes(artDir + "/77.png", "PNG_HIGHER_PRIORITY"));
    CHECK(WriteFileBytes(landDir + "/0x10.png", "HEX_LAND_16"));
    CHECK(WriteFileBytes(animDir + "/400_1_2_3.ktx2", "ANIM_FRAME"));
    CHECK(WriteFileBytes(animDir + "/400_1_2_3_n.ktx2", "ANIM_FRAME_N"));

    ArtPackManifest manifest;
    std::vector<EvictRecord> evictions;
    const ArtPackRebuildResult r1 = manifest.Rebuild(root, RecordEvictCallback, &evictions);
    CHECK(r1.succeeded);
    CHECK(r1.rootExists);
    CHECK(r1.generation == 1ULL);
    CHECK(evictions.size() == 4u); // art/42, art/77, land/16, anim/400_1_2_3
    CHECK(manifest.Stats().ignoredOrmFiles == 1ULL);

    const ArtPackEntry *a42 = manifest.Find(ArtAssetKind_Art, 42u);
    CHECK(a42 != nullptr);
    if (a42 != nullptr)
    {
        CHECK(a42->albedoIsKtx2);
        CHECK(a42->albedoPath == artDir + "/42.ktx2");
        CHECK(a42->normalPath == artDir + "/42_n.ktx2");
        CHECK(a42->emissivePath == artDir + "/42_e.png");
    }

    // Verify .png ALWAYS beats .bmp regardless of alphabetical scan order (Minor 9)
    const ArtPackEntry *a77 = manifest.Find(ArtAssetKind_Art, 77u);
    CHECK(a77 != nullptr);
    if (a77 != nullptr)
    {
        CHECK(a77->albedoPath == artDir + "/77.png");
    }

    const ArtPackEntry *l16 = manifest.Find(ArtAssetKind_Land, 16u);
    CHECK(l16 != nullptr);
    if (l16 != nullptr)
    {
        CHECK(!l16->albedoIsKtx2);
        CHECK(l16->texScale == 1u);
    }

    const ArtPackEntry *af = manifest.FindAnimFrame(400u, 1u, 2u, 3u);
    CHECK(af != nullptr);
    if (af != nullptr)
    {
        CHECK(af->normalPath == animDir + "/400_1_2_3_n.ktx2");
    }

    // Immediate CheckMtimeAndRebuild with no changes MUST be a clean no-op
    evictions.clear();
    CHECK(!manifest.CheckMtimeAndRebuild(RecordEvictCallback, &evictions));
    CHECK(evictions.empty());
    CHECK(manifest.Generation() == 1ULL);

    // Simulate IN-PLACE file overwrite on art/42.ktx2 (Major 6 / ADR-003 §3.6 #5):
    // same path, updated size/mtime -> MUST trigger rebuild AND fire onEvict for (Art, 42)!
    CHECK(WriteFileBytes(artDir + "/42.ktx2", "KTX2_OVERWRITTEN_IN_PLACE_WITH_LONGER_PAYLOAD"));
    evictions.clear();
    ArtPackRebuildResult rOverwrite;
    CHECK(manifest.CheckMtimeAndRebuild(RecordEvictCallback, &evictions, &rOverwrite));
    CHECK(rOverwrite.generation == 2ULL);
    CHECK(evictions.size() == 1u);
    if (evictions.size() == 1u)
    {
        CHECK(evictions[0].kind == ArtAssetKind_Art);
        CHECK(evictions[0].id == 42u);
    }

    // Simulate VFS patch dropping a new file into a subdirectory
    CHECK(WriteFileBytes(artDir + "/99@2x.png", "PATCHED_NEW_ART"));
    evictions.clear();
    ArtPackRebuildResult r2;
    CHECK(manifest.CheckMtimeAndRebuild(RecordEvictCallback, &evictions, &r2));
    CHECK(r2.generation == 3ULL);
    CHECK(evictions.size() == 1u);
    if (evictions.size() == 1u)
    {
        CHECK(evictions[0].kind == ArtAssetKind_Art);
        CHECK(evictions[0].id == 99u);
    }
    const ArtPackEntry *a99 = manifest.Find(ArtAssetKind_Art, 99u);
    CHECK(a99 != nullptr && a99->texScale == 2u);

    // Simulate removing a file -> eviction callback fires for removed ID
    unlink((landDir + "/0x10.png").c_str());
    evictions.clear();
    CHECK(manifest.CheckMtimeAndRebuild(RecordEvictCallback, &evictions));
    CHECK(evictions.size() == 1u);
    if (evictions.size() == 1u)
    {
        CHECK(evictions[0].kind == ArtAssetKind_Land);
        CHECK(evictions[0].id == 16u);
    }
    CHECK(manifest.Find(ArtAssetKind_Land, 16u) == nullptr);

    // Cleanup temp directory
    unlink((artDir + "/42.png").c_str());
    unlink((artDir + "/42.ktx2").c_str());
    unlink((artDir + "/42_n.ktx2").c_str());
    unlink((artDir + "/42_e.png").c_str());
    unlink((artDir + "/42_orm.ktx2").c_str());
    unlink((artDir + "/77.bmp").c_str());
    unlink((artDir + "/77.png").c_str());
    unlink((artDir + "/99@2x.png").c_str());
    unlink((animDir + "/400_1_2_3.ktx2").c_str());
    unlink((animDir + "/400_1_2_3_n.ktx2").c_str());
    rmdir(artDir.c_str());
    rmdir(landDir.c_str());
    rmdir(animDir.c_str());
    rmdir(root.c_str());
#endif
}

#if defined(XUO_TEST_BASISU)
void TestBasisUKtx2TranscodingPipeline()
{
    basisu::TranscoderInit();

    // 1. Verify ASTC 4x4 encoder produces 100% Khronos-spec valid 4x4 blocks (mode 0x042),
    //    and confirm illegal 6x2 mode 0x102 is rejected by upstream astc_helpers::unpack_block!
    uint8_t gradBlock[64];
    for (uint32_t i = 0u; i < 16u; ++i)
    {
        gradBlock[i * 4 + 0] = uint8_t(40u + i * 12u);
        gradBlock[i * 4 + 1] = uint8_t(200u - i * 8u);
        gradBlock[i * 4 + 2] = uint8_t(80u + i * 6u);
        gradBlock[i * 4 + 3] = 255u;
    }
    uint8_t astcBlock[16];
    basisu::EncodeASTC4x4BlockFromRGBA8(gradBlock, astcBlock);
    CHECK(basisu::ValidateASTC4x4Block(astcBlock));
    // Assert block mode bits[10:0] == 0x042 (B=0 -> W=4, A=2 -> H=4, R=4 -> 2-bit weights)
    const uint32_t encodedMode =
        uint32_t(astcBlock[0]) | (uint32_t(astcBlock[1] & 0x07u) << 8u);
    CHECK(encodedMode == 0x042u);
    const uint32_t B_width = ((encodedMode >> 7u) & 3u) + 4u;
    const uint32_t A_height = ((encodedMode >> 5u) & 3u) + 2u;
    CHECK(B_width == 4u && A_height == 4u);

    // Confirm old buggy 0x102 (6x2) block fails Khronos ASTC 4x4 validation!
    uint8_t illegalAstc[16];
    memcpy(illegalAstc, astcBlock, 16u);
    illegalAstc[0] = 0x02u;
    illegalAstc[1] = uint8_t((illegalAstc[1] & 0xF8u) | 0x01u);
    CHECK(!basisu::ValidateASTC4x4Block(illegalAstc));

    // Verify ASTC 4x4 decode roundtrip fidelity via upstream astc_helpers::decode_block
    uint8_t decodedGradAstc[64];
    basisu::DecodeASTC4x4BlockToRGBA8(astcBlock, decodedGradAstc);
    CHECK(abs(int(decodedGradAstc[0]) - int(gradBlock[0])) <= 12);
    CHECK(abs(int(decodedGradAstc[60]) - int(gradBlock[60])) <= 12);

    // 2. Real Zstandard FSE/Huffman-compressed (blockType == 2!) KTX2 + Khronos UASTC 4x4
    //    (16x16, 4x4 grid of blocks: block(bx,by) = RGBA(64+bx*40, 64+by*40, 240, 255)).
    static const uint8_t kRealZstdFseUastcKtx2[214] = {
        0xABu, 0x4Bu, 0x54u, 0x58u, 0x20u, 0x32u, 0x30u, 0xBBu, 0x0Du, 0x0Au, 0x1Au, 0x0Au,
        0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x10u, 0x00u, 0x00u, 0x00u,
        0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x01u, 0x00u, 0x00u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x02u, 0x00u, 0x00u, 0x00u,
        0x68u, 0x00u, 0x00u, 0x00u, 0x2Cu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xA0u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x36u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x2Cu, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x02u, 0x00u, 0x28u, 0x00u, 0xA6u, 0x01u, 0x01u, 0x00u,
        0x03u, 0x03u, 0x00u, 0x00u, 0x10u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x7Fu, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x28u, 0xB5u, 0x2Fu, 0xFDu, 0x00u, 0x68u, 0x6Du, 0x01u,
        0x00u, 0xA2u, 0x01u, 0x05u, 0x0Au, 0xF0u, 0x39u, 0xFFu, 0xFFu, 0x0Fu, 0xBCu, 0xBBu,
        0x02u, 0x5Fu, 0x64u, 0x3Fu, 0x9Du, 0xA7u, 0xE5u, 0x49u, 0x79u, 0x1Au, 0x6Cu, 0x72u,
        0x10u, 0xA8u, 0x10u, 0xB8u, 0x9Du, 0x03u, 0xF0u, 0xE5u, 0x10u, 0x9Eu, 0x11u, 0x1Au,
        0xE7u, 0x03u, 0x90u, 0x41u, 0xEBu, 0xC9u, 0xA9u, 0xB8u, 0x4Cu, 0x06u,
    };

    basisu::Ktx2HeaderInfo fseHdr;
    std::vector<basisu::TranscodedMipLevel> fseAstc;
    CHECK(basisu::TranscodeKtx2AllLevels(
              kRealZstdFseUastcKtx2,
              sizeof(kRealZstdFseUastcKtx2),
              basisu::TargetFormat_ASTC_4x4_RGBA,
              fseHdr,
              fseAstc) == basisu::TranscodeStatus_Ok);
    CHECK(fseHdr.pixelWidth == 16u && fseHdr.pixelHeight == 16u);
    CHECK(fseHdr.supercompressionScheme == basisu::KTX2_SS_ZSTANDARD);
    CHECK(fseHdr.isUastc);
    CHECK(fseAstc.size() == 1u && fseAstc[0].data.size() == 16u * 16u);
    for (size_t b = 0; b < 16u; ++b)
    {
        CHECK(basisu::ValidateASTC4x4Block(fseAstc[0].data.data() + b * 16u));
    }

    // Verify FSE Zstd UASTC -> RGBA8 exact pixel values on block (0,0) and block (3,3)
    std::vector<basisu::TranscodedMipLevel> fseRgba;
    CHECK(basisu::TranscodeKtx2AllLevels(
              kRealZstdFseUastcKtx2,
              sizeof(kRealZstdFseUastcKtx2),
              basisu::TargetFormat_RGBA8,
              fseHdr,
              fseRgba) == basisu::TranscodeStatus_Ok);
    CHECK(fseRgba.size() == 1u && fseRgba[0].data.size() == 16u * 16u * 4u);
    CHECK(fseRgba[0].data[0] == 64u && fseRgba[0].data[1] == 64u &&
          fseRgba[0].data[2] == 240u && fseRgba[0].data[3] == 255u);
    const size_t px15_15 = (15u * 16u + 15u) * 4u;
    CHECK(fseRgba[0].data[px15_15 + 0] == 184u && fseRgba[0].data[px15_15 + 1] == 184u);

    // 3. Multi-mip non-multiple-of-4 (10x10 -> 5x5 -> 2x2) KTX2 UASTC + Zstd transcoding
    const uint32_t w0 = 10u, h0 = 10u;
    const uint32_t w1 = 5u, h1 = 5u;
    const uint32_t w2 = 2u, h2 = 2u;
    std::vector<uint8_t> mip0(w0 * h0 * 4u);
    std::vector<uint8_t> mip1(w1 * h1 * 4u);
    std::vector<uint8_t> mip2(w2 * h2 * 4u);

    auto fillGradient = [](std::vector<uint8_t> &buf, uint32_t w, uint32_t h) {
        for (uint32_t y = 0; y < h; ++y)
        {
            for (uint32_t x = 0; x < w; ++x)
            {
                const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 4u;
                buf[idx + 0] = uint8_t(64u + (x * 128u) / (w > 1u ? w - 1u : 1u));
                buf[idx + 1] = uint8_t(64u + (y * 128u) / (h > 1u ? h - 1u : 1u));
                buf[idx + 2] = 240u;
                buf[idx + 3] = 255u;
            }
        }
    };
    fillGradient(mip0, w0, h0);
    fillGradient(mip1, w1, h1);
    fillGradient(mip2, w2, h2);

    const basisu::SyntheticMipInput inputs[3] = {
        { w0, h0, mip0.data() },
        { w1, h1, mip1.data() },
        { w2, h2, mip2.data() },
    };

    std::vector<uint8_t> ktx2Bytes;
    CHECK(basisu::BuildSyntheticKtx2Uastc(inputs, 3u, false, true, true, ktx2Bytes));
    CHECK(basisu::IsKtx2Data(ktx2Bytes.data(), ktx2Bytes.size()));

    basisu::Ktx2HeaderInfo hdr;
    CHECK(basisu::ParseKtx2Header(ktx2Bytes.data(), ktx2Bytes.size(), hdr) ==
          basisu::TranscodeStatus_Ok);
    CHECK(hdr.pixelWidth == 10u && hdr.pixelHeight == 10u && hdr.levelCount == 3u);

    // ASTC 4x4
    std::vector<basisu::TranscodedMipLevel> astcMips;
    CHECK(basisu::TranscodeKtx2AllLevels(
              ktx2Bytes.data(), ktx2Bytes.size(), basisu::TargetFormat_ASTC_4x4_RGBA, hdr, astcMips) ==
          basisu::TranscodeStatus_Ok);
    CHECK(astcMips.size() == 3u);
    CHECK(astcMips[0].paddedWidth == 12u && astcMips[0].paddedHeight == 12u);
    CHECK(astcMips[0].data.size() == 9u * 16u);
    CHECK(fabsf(astcMips[0].uScalePadded - (10.0f / 12.0f)) < 1e-5f);
    for (size_t b = 0; b < 9u; ++b)
    {
        CHECK(basisu::ValidateASTC4x4Block(astcMips[0].data.data() + b * 16u));
    }

    // BC3/DXT5
    std::vector<basisu::TranscodedMipLevel> bc3Mips;
    CHECK(basisu::TranscodeKtx2AllLevels(
              ktx2Bytes.data(), ktx2Bytes.size(), basisu::TargetFormat_BC3_RGBA, hdr, bc3Mips) ==
          basisu::TranscodeStatus_Ok);
    CHECK(bc3Mips.size() == 3u && bc3Mips[0].data.size() == 9u * 16u);

    // DXT5nm (verify X->Alpha, Y->Green, R=0, B=0 in RGB565 endpoints + Z reconstruction!)
    std::vector<basisu::TranscodedMipLevel> dxt5nmMips;
    CHECK(basisu::TranscodeKtx2AllLevels(
              ktx2Bytes.data(), ktx2Bytes.size(), basisu::TargetFormat_BC3_DXT5nm, hdr, dxt5nmMips) ==
          basisu::TranscodeStatus_Ok);
    CHECK(dxt5nmMips.size() == 3u && dxt5nmMips[0].data.size() == 9u * 16u);
    const uint8_t *nmBlk0 = dxt5nmMips[0].data.data();
    const uint16_t nmC0 = uint16_t(nmBlk0[8]) | (uint16_t(nmBlk0[9]) << 8u);
    const uint16_t nmC1 = uint16_t(nmBlk0[10]) | (uint16_t(nmBlk0[11]) << 8u);
    CHECK((nmC0 & 0xF81Fu) == 0u); // R5 == 0 and B5 == 0!
    CHECK((nmC1 & 0xF81Fu) == 0u);
    uint8_t decodedNm[64];
    basisu::DecodeDXT5nmBlockToRGBA8(nmBlk0, decodedNm);
    CHECK(decodedNm[2] > 180u);

    // 4. Major 8: Verify BC3 KTX2 WITHOUT normal-map hint does NOT raw-pass-through to DXT5nm!
    {
        uint8_t srcRgba[64];
        for (int i = 0; i < 16; ++i)
        {
            srcRgba[i * 4 + 0] = 200u; // X = 200
            srcRgba[i * 4 + 1] = 100u; // Y = 100
            srcRgba[i * 4 + 2] = 240u; // Z
            srcRgba[i * 4 + 3] = 50u;  // Alpha != X!
        }
        uint8_t bc3Blk[16];
        basisu::EncodeBC3BlockFromRGBA8(srcRgba, bc3Blk);
        // Build a minimal 4x4 VK_FORMAT_BC3_UNORM_BLOCK KTX2 WITHOUT xuoNormalMap KVD
        std::vector<uint8_t> bc3Ktx2(80u + 24u + 16u, 0u);
        static const uint8_t kMagic[12] = {
            0xABu, 0x4Bu, 0x54u, 0x58u, 0x20u, 0x32u, 0x30u, 0xBBu, 0x0Du, 0x0Au, 0x1Au, 0x0Au
        };
        memcpy(bc3Ktx2.data(), kMagic, 12u);
        auto w32 = [&](size_t off, uint32_t v) {
            bc3Ktx2[off + 0] = uint8_t(v & 0xFFu);
            bc3Ktx2[off + 1] = uint8_t((v >> 8u) & 0xFFu);
            bc3Ktx2[off + 2] = uint8_t((v >> 16u) & 0xFFu);
            bc3Ktx2[off + 3] = uint8_t((v >> 24u) & 0xFFu);
        };
        w32(12u, basisu::VK_FORMAT_BC3_UNORM_BLOCK);
        w32(16u, 1u);
        w32(20u, 4u);
        w32(24u, 4u);
        w32(36u, 1u);
        w32(40u, 1u);
        w32(80u, 104u); // byteOffset
        w32(88u, 16u);  // byteLength
        w32(96u, 16u);  // uncompressedByteLength
        memcpy(bc3Ktx2.data() + 104u, bc3Blk, 16u);

        basisu::Ktx2HeaderInfo bHdr;
        std::vector<basisu::TranscodedMipLevel> outNm;
        CHECK(basisu::TranscodeKtx2AllLevels(
                  bc3Ktx2.data(), bc3Ktx2.size(), basisu::TargetFormat_BC3_DXT5nm, bHdr, outNm) ==
              basisu::TranscodeStatus_Ok);
        CHECK(outNm.size() == 1u && outNm[0].data.size() == 16u);
        // Must have re-packed X (~200) into Alpha byte 0 (NOT passed raw alpha=50 through!)
        CHECK(abs(int(outNm[0].data[0]) - 200) <= 12);
    }

    // 5. Blocker 3: Malformed / hostile KTX2 bounds checks (MUST NOT abort under -fno-exceptions!)
    const uint8_t badMagic[16] = { 0 };
    CHECK(basisu::ParseKtx2Header(badMagic, sizeof(badMagic), hdr) ==
          basisu::TranscodeStatus_InvalidMagic);
    CHECK(basisu::ParseKtx2Header(ktx2Bytes.data(), 40u, hdr) ==
          basisu::TranscodeStatus_TruncatedHeader);

    // Oversized dimensions (> 4096) rejected cleanly
    std::vector<uint8_t> hugeDims = ktx2Bytes;
    hugeDims[20] = 0xA0u;
    hugeDims[21] = 0x86u;
    hugeDims[22] = 0x01u;
    hugeDims[23] = 0x00u; // pixelWidth = 100000
    CHECK(basisu::ParseKtx2Header(hugeDims.data(), hugeDims.size(), hdr) ==
          basisu::TranscodeStatus_InvalidDimensions);

    // Malicious uncompressedByteLength = 0xFFFFFFFFFFFFFFFFULL rejected cleanly (no OOM/abort!)
    std::vector<uint8_t> hugeUncomp = ktx2Bytes;
    for (size_t i = 0; i < 8u; ++i)
    {
        hugeUncomp[80u + 16u + i] = 0xFFu;
    }
    CHECK(basisu::ParseKtx2Header(hugeUncomp.data(), hugeUncomp.size(), hdr) ==
          basisu::TranscodeStatus_InvalidLevelIndex);
}
#endif

} // namespace

int main()
{
    TestTexScaleValidationAndInference();
    TestSyntheticCc0FixtureAndZeroStatMisses();
    TestMalformedAndUnsafeManifestSafety();
    TestDirectoryScanMtimeRebuildAndEviction();
#if defined(XUO_TEST_BASISU)
    TestBasisUKtx2TranscodingPipeline();
#endif

    if (g_failures == 0)
    {
        printf("art_replacer_test: ALL PASSED\n");
        return 0;
    }
    fprintf(stderr, "art_replacer_test: %d FAILURE(S)\n", g_failures);
    return 1;
}
