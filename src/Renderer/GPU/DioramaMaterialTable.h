// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include <stdint.h>

// ---------------------------------------------------------------------------
// MOD-040 / ADR-006: Deterministic Tiledata-Flag + Graphic-ID PBR Material Table
//
// Pure C++14 module (zero SDL3 or FileManager/MulStruct dependencies; safe
// under XUO_HEADLESS_UNIT_TEST). Classifies UO land tiles, static tiles, and
// CMultiObject house components into calibrated PBR material parameters and
// curated 3D diorama extrusion templates.
// ---------------------------------------------------------------------------

// UO TileData flag bitmasks (matches MulLandTile2::Flags & MulStaticTile2::Flags).
static constexpr uint64_t kDioramaTileFlag_Background  = 0x00000001ull;
static constexpr uint64_t kDioramaTileFlag_Weapon      = 0x00000002ull;
static constexpr uint64_t kDioramaTileFlag_Transparent = 0x00000004ull;
static constexpr uint64_t kDioramaTileFlag_Translucent = 0x00000008ull;
static constexpr uint64_t kDioramaTileFlag_Wall        = 0x00000010ull;
static constexpr uint64_t kDioramaTileFlag_Damaging    = 0x00000020ull;
static constexpr uint64_t kDioramaTileFlag_Impassable  = 0x00000040ull;
static constexpr uint64_t kDioramaTileFlag_Wet         = 0x00000080ull;
static constexpr uint64_t kDioramaTileFlag_Surface     = 0x00000200ull;
static constexpr uint64_t kDioramaTileFlag_Bridge      = 0x00000400ull;
static constexpr uint64_t kDioramaTileFlag_Window      = 0x00001000ull;
static constexpr uint64_t kDioramaTileFlag_NoShoot     = 0x00002000ull;
static constexpr uint64_t kDioramaTileFlag_Internal    = 0x00010000ull;
static constexpr uint64_t kDioramaTileFlag_Foliage     = 0x00020000ull;
static constexpr uint64_t kDioramaTileFlag_LightSource = 0x00800000ull;
static constexpr uint64_t kDioramaTileFlag_Animated    = 0x01000000ull;
static constexpr uint64_t kDioramaTileFlag_Roof        = 0x10000000ull;
static constexpr uint64_t kDioramaTileFlag_Door        = 0x20000000ull;
static constexpr uint64_t kDioramaTileFlag_StairBack   = 0x40000000ull;
static constexpr uint64_t kDioramaTileFlag_StairRight  = 0x80000000ull;

enum class DioramaMaterialClass : uint8_t
{
    Unknown = 0,
    Grass = 1,
    Dirt = 2,
    Sand = 3,
    Snow = 4,
    Stone = 5,
    Wood = 6,
    Metal = 7,
    Water = 8,
    Lava = 9,
    Foliage = 10,
    Roof = 11,
    Wall = 12,
    Doorway = 13,
};

enum class DioramaExtrusionTemplate : uint8_t
{
    None = 0,
    TerrainQuad = 1,
    FlatFloorDecal = 2,
    ThinWallNorthWest = 3,
    ThinWallNorthEast = 4,
    WallCornerPillar = 5,
    DoorwayArchFrame = 6,
    ColumnPillar = 7,
    BridgeDeck = 8,
    RoofSlope = 9,
    OrientedPbrCard = 10,
    MultiHouseBlock = 11,
};

// 2-bit shading class packed into WorldNormal.a (R10G10B10A2_UNORM).
static constexpr uint8_t kDioramaShadingClass_StandardPbr = 0u;
static constexpr uint8_t kDioramaShadingClass_Water = 1u;
static constexpr uint8_t kDioramaShadingClass_Foliage = 2u;
static constexpr uint8_t kDioramaShadingClass_Emissive = 3u;

struct DioramaTileDescriptor
{
    uint16_t graphic = 0u;
    uint64_t tileFlags = 0ull;
    uint8_t height = 0u;
    bool isLand = false;
    bool isMulti = false;
    uint16_t hue = 0u;
    const char *nameHint = nullptr;
};

struct DioramaMaterialParams
{
    float baseColorTint[3];
    float emissiveColor[3];
    float roughness;
    float metallic;
    float ao;
    float wetness;
    float emissiveIntensity;
    DioramaMaterialClass materialClass;
    DioramaExtrusionTemplate extrusionTemplate;
    uint8_t shadingClass;
    bool castsShadow;
    bool isRoof;
    bool isWall;
    bool isDoorway;
    bool isWater;
    bool isFoliage;
    bool isLavaOrFire;
};

DioramaMaterialParams DioramaMaterialTable_Classify(const DioramaTileDescriptor &desc);

DioramaMaterialParams DioramaMaterialTable_ClassifyLand(
    uint16_t landGraphic, uint64_t landFlags, const char *nameHint = nullptr);

DioramaMaterialParams DioramaMaterialTable_ClassifyStatic(
    uint16_t staticGraphic,
    uint64_t staticFlags,
    uint8_t height,
    bool isMulti = false,
    uint16_t hue = 0u,
    const char *nameHint = nullptr);

const char *DioramaMaterialTable_ClassName(DioramaMaterialClass cls);
const char *DioramaMaterialTable_TemplateName(DioramaExtrusionTemplate tmpl);
