// SPDX-License-Identifier: AGPL-3.0-or-later

#include "DioramaMaterialTable.h"

#include <cctype>
#include <cstring>

namespace {

static bool NameContainsICase(const char *haystack, const char *needle)
{
    if (haystack == nullptr || needle == nullptr || haystack[0] == '\0' || needle[0] == '\0')
    {
        return false;
    }
    const size_t nLen = std::strlen(needle);
    for (size_t i = 0u; haystack[i] != '\0'; ++i)
    {
        size_t j = 0u;
        while (j < nLen && haystack[i + j] != '\0')
        {
            const int hc = std::tolower(static_cast<unsigned char>(haystack[i + j]));
            const int nc = std::tolower(static_cast<unsigned char>(needle[j]));
            if (hc != nc)
            {
                break;
            }
            ++j;
        }
        if (j == nLen)
        {
            return true;
        }
    }
    return false;
}

static bool IsLandWaterGraphic(uint16_t g)
{
    return (g >= 0x00A8u && g <= 0x00ABu) || (g >= 0x0136u && g <= 0x0137u);
}

static bool IsLandLavaGraphic(uint16_t g)
{
    return (g >= 0x01F4u && g <= 0x01F7u) || (g >= 0x12EEu && g <= 0x12F5u);
}

static bool IsLandSnowGraphic(uint16_t g)
{
    return (g >= 0x0101u && g <= 0x012Du) || (g >= 0x016Eu && g <= 0x017Bu);
}

static bool IsLandSandGraphic(uint16_t g)
{
    return (g >= 0x0016u && g <= 0x003Bu) || (g >= 0x0190u && g <= 0x019Fu);
}

static bool IsLandStoneGraphic(uint16_t g)
{
    return (g >= 0x00E8u && g <= 0x00FBu) || (g >= 0x021Fu && g <= 0x0256u) ||
           (g >= 0x0515u && g <= 0x052Fu) || (g >= 0x01D3u && g <= 0x01DBu);
}

static bool IsLandWoodGraphic(uint16_t g)
{
    return (g >= 0x01F0u && g <= 0x01F3u) || (g >= 0x04A9u && g <= 0x04BEu);
}

static bool IsLandDirtGraphic(uint16_t g)
{
    return (g >= 0x0071u && g <= 0x00A7u) || (g >= 0x00DCu && g <= 0x00E7u) ||
           (g >= 0x0150u && g <= 0x015Cu);
}

static bool IsStaticWaterGraphic(uint16_t g)
{
    return (g >= 0x1796u && g <= 0x17B2u) || (g >= 0x346Eu && g <= 0x3530u);
}

static bool IsStaticLavaOrFireGraphic(uint16_t g)
{
    return (g >= 0x0DE3u && g <= 0x0DEAu) || (g == 0x0E31u) ||
           (g >= 0x19ABu && g <= 0x19B6u) || (g >= 0x398Cu && g <= 0x3996u) ||
           (g >= 0x09FBu && g <= 0x0A25u) || (g >= 0x12EEu && g <= 0x12FDu) ||
           (g >= 0x197Au && g <= 0x19A9u) || (g >= 0x3286u && g <= 0x32B1u);
}

static bool IsStaticDoorOrArchGraphic(uint16_t g)
{
    // Authentic UO wooden/metal/barred doors and gates only.
    // NOTE: 0x0057..0x0065 are solid castle stone walls/parapets and 0x00C6..0x00CD are
    // solid rough stone walls/posts — never classify them as hollow doorway arch frames!
    return (g >= 0x0675u && g <= 0x06F6u) || (g >= 0x0824u && g <= 0x0875u);
}

static bool IsStaticColumnGraphic(uint16_t g, const char *nameHint)
{
    if (NameContainsICase(nameHint, "pillar") || NameContainsICase(nameHint, "column") ||
        NameContainsICase(nameHint, "post"))
    {
        return true;
    }
    return (g >= 0x00B8u && g <= 0x00C3u) || (g >= 0x017Du && g <= 0x0184u) ||
           (g >= 0x029Cu && g <= 0x02A4u);
}

static bool IsStaticMetalGraphic(uint16_t g, const char *nameHint)
{
    if (NameContainsICase(nameHint, "iron") || NameContainsICase(nameHint, "steel") ||
        NameContainsICase(nameHint, "metal") || NameContainsICase(nameHint, "gold") ||
        NameContainsICase(nameHint, "brass") || NameContainsICase(nameHint, "bronze") ||
        NameContainsICase(nameHint, "copper") || NameContainsICase(nameHint, "anvil") ||
        NameContainsICase(nameHint, "grate") || NameContainsICase(nameHint, "armor") ||
        NameContainsICase(nameHint, "shield") || NameContainsICase(nameHint, "sword"))
    {
        return true;
    }
    return (g >= 0x0FB0u && g <= 0x0FB1u) || (g >= 0x0821u && g <= 0x0823u) ||
           (g >= 0x06F5u && g <= 0x06F6u) || (g >= 0x0EEBu && g <= 0x0EF2u);
}

static bool IsStaticWoodGraphic(uint16_t g, const char *nameHint)
{
    if (NameContainsICase(nameHint, "wood") || NameContainsICase(nameHint, "plank") ||
        NameContainsICase(nameHint, "log") || NameContainsICase(nameHint, "table") ||
        NameContainsICase(nameHint, "chair") || NameContainsICase(nameHint, "bench") ||
        NameContainsICase(nameHint, "crate") || NameContainsICase(nameHint, "barrel") ||
        NameContainsICase(nameHint, "chest") || NameContainsICase(nameHint, "board") ||
        NameContainsICase(nameHint, "beam") || NameContainsICase(nameHint, "fence"))
    {
        return true;
    }
    return (g >= 0x0006u && g <= 0x0024u) || (g >= 0x04A9u && g <= 0x04C5u) ||
           (g >= 0x0B2Cu && g <= 0x0B90u);
}

static bool IsStaticStoneGraphic(uint16_t g, const char *nameHint)
{
    if (NameContainsICase(nameHint, "stone") || NameContainsICase(nameHint, "marble") ||
        NameContainsICase(nameHint, "brick") || NameContainsICase(nameHint, "cobble") ||
        NameContainsICase(nameHint, "rock") || NameContainsICase(nameHint, "boulder") ||
        NameContainsICase(nameHint, "statue") || NameContainsICase(nameHint, "sandstone") ||
        NameContainsICase(nameHint, "flagstone"))
    {
        return true;
    }
    return (g >= 0x0025u && g <= 0x0056u) || (g >= 0x0066u && g <= 0x00B7u) ||
           (g >= 0x0495u && g <= 0x04A8u) || (g >= 0x0515u && g <= 0x053Fu);
}

static DioramaMaterialParams MakeBaseParams(
    DioramaMaterialClass cls,
    float r,
    float g,
    float b,
    float roughness,
    float metallic,
    float ao,
    float wetness)
{
    DioramaMaterialParams p = {};
    p.baseColorTint[0] = r;
    p.baseColorTint[1] = g;
    p.baseColorTint[2] = b;
    p.emissiveColor[0] = 0.0f;
    p.emissiveColor[1] = 0.0f;
    p.emissiveColor[2] = 0.0f;
    p.roughness = roughness;
    p.metallic = metallic;
    p.ao = ao;
    p.wetness = wetness;
    p.emissiveIntensity = 0.0f;
    p.materialClass = cls;
    p.extrusionTemplate = DioramaExtrusionTemplate::None;
    p.shadingClass = kDioramaShadingClass_StandardPbr;
    p.castsShadow = false;
    p.isRoof = false;
    p.isWall = false;
    p.isDoorway = false;
    p.isWater = false;
    p.isFoliage = false;
    p.isLavaOrFire = false;
    return p;
}

static DioramaExtrusionTemplate PickWallTemplate(uint16_t graphic, bool isMulti)
{
    if (isMulti)
    {
        return DioramaExtrusionTemplate::MultiHouseBlock;
    }
    // Deterministic orientation heuristic from UO wall parity:
    // even IDs frequently align NW-SE, odd IDs align NE-SW, every 4th corner pillar.
    const uint16_t mod4 = graphic & 3u;
    if (mod4 == 0u)
    {
        return DioramaExtrusionTemplate::WallCornerPillar;
    }
    if ((graphic & 1u) == 0u)
    {
        return DioramaExtrusionTemplate::ThinWallNorthWest;
    }
    return DioramaExtrusionTemplate::ThinWallNorthEast;
}

} // namespace

DioramaMaterialParams DioramaMaterialTable_Classify(const DioramaTileDescriptor &desc)
{
    const uint64_t f = desc.tileFlags;
    const uint16_t g = desc.graphic;
    const char *name = desc.nameHint;

    // -----------------------------------------------------------------------
    // 1. Land Tile Classification (map*.mul)
    // -----------------------------------------------------------------------
    if (desc.isLand)
    {
        if ((f & kDioramaTileFlag_Wet) != 0ull || IsLandWaterGraphic(g) ||
            NameContainsICase(name, "water"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Water, 0.14f, 0.34f, 0.48f, 0.08f, 0.0f, 1.0f, 1.0f);
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            p.shadingClass = kDioramaShadingClass_Water;
            p.isWater = true;
            return p;
        }

        if (IsLandLavaGraphic(g) || NameContainsICase(name, "lava") ||
            NameContainsICase(name, "magma"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Lava, 0.24f, 0.08f, 0.04f, 0.45f, 0.0f, 1.0f, 0.0f);
            p.emissiveColor[0] = 2.60f;
            p.emissiveColor[1] = 0.72f;
            p.emissiveColor[2] = 0.12f;
            p.emissiveIntensity = 2.60f;
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            p.shadingClass = kDioramaShadingClass_Emissive;
            p.isLavaOrFire = true;
            return p;
        }

        if (IsLandSnowGraphic(g) || NameContainsICase(name, "snow") ||
            NameContainsICase(name, "ice"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Snow, 0.84f, 0.88f, 0.94f, 0.58f, 0.0f, 1.0f, 0.15f);
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            return p;
        }

        if (IsLandSandGraphic(g) || NameContainsICase(name, "sand") ||
            NameContainsICase(name, "desert"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Sand, 0.76f, 0.68f, 0.48f, 0.88f, 0.0f, 1.0f, 0.0f);
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            return p;
        }

        if (IsLandStoneGraphic(g) || NameContainsICase(name, "stone") ||
            NameContainsICase(name, "rock") || NameContainsICase(name, "cobble") ||
            NameContainsICase(name, "cave") || NameContainsICase(name, "marble") ||
            NameContainsICase(name, "brick"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Stone, 0.46f, 0.45f, 0.44f, 0.82f, 0.0f, 0.98f, 0.05f);
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            return p;
        }

        if (IsLandWoodGraphic(g) || NameContainsICase(name, "wood") ||
            NameContainsICase(name, "plank"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Wood, 0.44f, 0.31f, 0.20f, 0.78f, 0.0f, 0.96f, 0.0f);
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            return p;
        }

        if (IsLandDirtGraphic(g) || NameContainsICase(name, "dirt") ||
            NameContainsICase(name, "mud") || NameContainsICase(name, "furrow") ||
            NameContainsICase(name, "earth"))
        {
            DioramaMaterialParams p =
                MakeBaseParams(DioramaMaterialClass::Dirt, 0.42f, 0.33f, 0.24f, 0.92f, 0.0f, 0.96f, 0.0f);
            p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
            return p;
        }

        // Default land terrain: Britannia grass / forest floor
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Grass, 0.31f, 0.46f, 0.22f, 0.88f, 0.0f, 0.98f, 0.0f);
        p.extrusionTemplate = DioramaExtrusionTemplate::TerrainQuad;
        return p;
    }

    // -----------------------------------------------------------------------
    // 2. Static & CMultiObject Tile Classification (statics*.mul / multi.mul)
    // -----------------------------------------------------------------------
    const bool isWet = ((f & kDioramaTileFlag_Wet) != 0ull) || IsStaticWaterGraphic(g) ||
                       NameContainsICase(name, "water");
    const bool isRoof = ((f & kDioramaTileFlag_Roof) != 0ull) || NameContainsICase(name, "roof") ||
                        NameContainsICase(name, "shingle") || NameContainsICase(name, "thatch") ||
                        NameContainsICase(name, "gable");
    const bool isWindow = ((f & kDioramaTileFlag_Window) != 0ull) ||
                          NameContainsICase(name, "window");
    const bool isWall = ((f & kDioramaTileFlag_Wall) != 0ull) || NameContainsICase(name, "wall");
    const bool hasExplicitDoorName =
        NameContainsICase(name, "door") || NameContainsICase(name, "gate") ||
        NameContainsICase(name, "arch");
    const bool isDoor = ((f & kDioramaTileFlag_Door) != 0ull) ||
                        (isWindow && !isWall) ||
                        (!isWall && IsStaticDoorOrArchGraphic(g)) ||
                        hasExplicitDoorName;
    const bool isImpassable = ((f & kDioramaTileFlag_Impassable) != 0ull);
    const bool hasFoliageFlag = ((f & kDioramaTileFlag_Foliage) != 0ull);
    const bool isTreeTerrain = NameContainsICase(name, "terrain");
    const bool isTreeStump = NameContainsICase(name, "stump");
    const bool isShipRigging =
        NameContainsICase(name, "sail") || NameContainsICase(name, "mast") ||
        NameContainsICase(name, "spar");
    const bool isFlatFallenLeaves =
        !hasFoliageFlag && desc.height == 0u &&
        (NameContainsICase(name, "leaves") || NameContainsICase(name, "palm frond"));
    const bool isGroundVine =
        NameContainsICase(name, "vine") && !isImpassable && !hasFoliageFlag;
    const bool isLowHerbClutter =
        !isImpassable && !hasFoliageFlag && desc.height <= 3u &&
        (NameContainsICase(name, "fern") || NameContainsICase(name, "flower") ||
         NameContainsICase(name, "grass") || NameContainsICase(name, "mushroom") ||
         NameContainsICase(name, "cattail") || NameContainsICase(name, "bulrush") ||
         NameContainsICase(name, "rush") || NameContainsICase(name, "pampas") ||
         NameContainsICase(name, "weed") || NameContainsICase(name, "plant"));
    const bool isFoliage =
        !isTreeTerrain && !isTreeStump && !isShipRigging && !isFlatFallenLeaves &&
        !isGroundVine && !isRoof &&
        (hasFoliageFlag || NameContainsICase(name, "tree") ||
         NameContainsICase(name, "foliage") || NameContainsICase(name, "leaves") ||
         NameContainsICase(name, "bush") || NameContainsICase(name, "sapling") ||
         NameContainsICase(name, "hedge") || NameContainsICase(name, "palm"));
    const bool isBridgeOrStair = ((f & kDioramaTileFlag_Bridge) != 0ull) ||
                                 ((f & kDioramaTileFlag_StairBack) != 0ull) ||
                                 ((f & kDioramaTileFlag_StairRight) != 0ull);
    // Architectural windows and windowed walls carry UO's TileFlag::LightSource so the classic
    // client emits window light shafts, NOT because the masonry itself is glowing lava/fire.
    const bool isEmissiveFire =
        (((f & kDioramaTileFlag_LightSource) != 0ull) && !isWall && !isDoor && !isRoof && !isWindow) ||
        ((f & kDioramaTileFlag_Damaging) != 0ull) ||
        IsStaticLavaOrFireGraphic(g) || NameContainsICase(name, "lava") ||
        NameContainsICase(name, "fire") || NameContainsICase(name, "flame") ||
        NameContainsICase(name, "brazier") ||
        NameContainsICase(name, "torch") ||
        NameContainsICase(name, "lantern") ||
        NameContainsICase(name, "candle") ||
        NameContainsICase(name, "forge");

    if (isEmissiveFire)
    {
        const bool isLava = IsStaticLavaOrFireGraphic(g) &&
                            (NameContainsICase(name, "lava") || (g >= 0x12EEu && g <= 0x12FDu) ||
                             (g >= 0x3286u && g <= 0x32B1u));
        DioramaMaterialParams p = MakeBaseParams(
            DioramaMaterialClass::Lava,
            isLava ? 0.28f : 0.35f,
            isLava ? 0.10f : 0.26f,
            isLava ? 0.05f : 0.18f,
            isLava ? 0.42f : 0.38f,
            isLava ? 0.0f : 0.65f, // Braziers/lanterns have metallic housing
            1.0f,
            0.0f);
        p.emissiveColor[0] = isLava ? 2.80f : 2.35f;
        p.emissiveColor[1] = isLava ? 0.78f : 1.15f;
        p.emissiveColor[2] = isLava ? 0.14f : 0.32f;
        p.emissiveIntensity = isLava ? 2.80f : 2.35f;
        p.shadingClass = kDioramaShadingClass_Emissive;
        p.isLavaOrFire = true;
        p.extrusionTemplate =
            (desc.height == 0u) ? DioramaExtrusionTemplate::FlatFloorDecal
                                : DioramaExtrusionTemplate::OrientedPbrCard;
        p.castsShadow = (desc.height > 4u);
        return p;
    }

    if (isWet)
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Water, 0.16f, 0.36f, 0.50f, 0.06f, 0.0f, 1.0f, 1.0f);
        p.shadingClass = kDioramaShadingClass_Water;
        p.isWater = true;
        p.extrusionTemplate = DioramaExtrusionTemplate::FlatFloorDecal;
        p.castsShadow = false;
        return p;
    }

    if (isDoor)
    {
        const bool metalDoor = IsStaticMetalGraphic(g, name);
        DioramaMaterialParams p = MakeBaseParams(
            DioramaMaterialClass::Doorway,
            metalDoor ? 0.42f : 0.46f,
            metalDoor ? 0.43f : 0.32f,
            metalDoor ? 0.46f : 0.21f,
            metalDoor ? 0.36f : 0.72f,
            metalDoor ? 0.85f : 0.05f,
            0.92f,
            0.0f);
        p.isDoorway = true;
        p.castsShadow = true;
        p.extrusionTemplate = DioramaExtrusionTemplate::DoorwayArchFrame;
        return p;
    }

    if (isRoof)
    {
        const bool isWoodOrThatch = IsStaticWoodGraphic(g, name) || NameContainsICase(name, "thatch");
        DioramaMaterialParams p = MakeBaseParams(
            DioramaMaterialClass::Roof,
            isWoodOrThatch ? 0.52f : 0.38f,
            isWoodOrThatch ? 0.38f : 0.34f,
            isWoodOrThatch ? 0.24f : 0.36f,
            isWoodOrThatch ? 0.86f : 0.74f,
            0.0f,
            0.94f,
            0.05f);
        p.isRoof = true;
        p.castsShadow = true;
        p.extrusionTemplate = DioramaExtrusionTemplate::RoofSlope;
        return p;
    }

    if (isTreeTerrain || isFlatFallenLeaves)
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Grass, 0.28f, 0.42f, 0.20f, 0.88f, 0.0f, 0.96f, 0.0f);
        p.extrusionTemplate = DioramaExtrusionTemplate::FlatFloorDecal;
        p.castsShadow = false;
        return p;
    }

    if (isGroundVine || isLowHerbClutter)
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Foliage, 0.24f, 0.44f, 0.18f, 0.80f, 0.0f, 0.94f, 0.0f);
        p.shadingClass = kDioramaShadingClass_Foliage;
        p.extrusionTemplate = DioramaExtrusionTemplate::None;
        p.castsShadow = false;
        return p;
    }

    if (isFoliage)
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Foliage, 0.24f, 0.44f, 0.18f, 0.76f, 0.0f, 0.90f, 0.0f);
        p.shadingClass = kDioramaShadingClass_Foliage;
        p.isFoliage = true;
        p.castsShadow = true;
        p.extrusionTemplate = DioramaExtrusionTemplate::OrientedPbrCard;
        return p;
    }

    if (isTreeStump)
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Wood, 0.42f, 0.30f, 0.19f, 0.82f, 0.0f, 0.92f, 0.0f);
        p.castsShadow = (desc.height > 2u);
        p.extrusionTemplate = DioramaExtrusionTemplate::OrientedPbrCard;
        return p;
    }

    if (isWall)
    {
        const bool isWoodWall = IsStaticWoodGraphic(g, name);
        const bool isMetalWall = !isWoodWall && IsStaticMetalGraphic(g, name);
        DioramaMaterialParams p = MakeBaseParams(
            DioramaMaterialClass::Wall,
            isMetalWall ? 0.45f : (isWoodWall ? 0.46f : 0.54f),
            isMetalWall ? 0.46f : (isWoodWall ? 0.33f : 0.52f),
            isMetalWall ? 0.49f : (isWoodWall ? 0.22f : 0.49f),
            isMetalWall ? 0.34f : (isWoodWall ? 0.76f : 0.80f),
            isMetalWall ? 0.88f : 0.0f,
            0.90f,
            0.0f);
        p.isWall = true;
        p.castsShadow = true;
        p.extrusionTemplate = IsStaticColumnGraphic(g, name)
                                  ? DioramaExtrusionTemplate::ColumnPillar
                                  : PickWallTemplate(g, desc.isMulti);
        return p;
    }

    if (isBridgeOrStair)
    {
        const bool isWoodBridge = IsStaticWoodGraphic(g, name);
        DioramaMaterialParams p = MakeBaseParams(
            isWoodBridge ? DioramaMaterialClass::Wood : DioramaMaterialClass::Stone,
            isWoodBridge ? 0.46f : 0.52f,
            isWoodBridge ? 0.33f : 0.51f,
            isWoodBridge ? 0.21f : 0.49f,
            isWoodBridge ? 0.78f : 0.82f,
            0.0f,
            0.94f,
            0.0f);
        p.castsShadow = (desc.height > 2u);
        p.extrusionTemplate = DioramaExtrusionTemplate::BridgeDeck;
        return p;
    }

    // Flat floor static decals (surface/background with height == 0)
    const bool isFlatFloor = (desc.height == 0u) &&
                             (((f & kDioramaTileFlag_Surface) != 0ull) ||
                              ((f & kDioramaTileFlag_Background) != 0ull));

    if (IsStaticMetalGraphic(g, name))
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Metal, 0.58f, 0.56f, 0.54f, 0.28f, 0.90f, 0.95f, 0.0f);
        p.castsShadow = (desc.height > 2u);
        p.extrusionTemplate =
            isFlatFloor ? DioramaExtrusionTemplate::FlatFloorDecal
                        : (IsStaticColumnGraphic(g, name)
                               ? DioramaExtrusionTemplate::ColumnPillar
                               : DioramaExtrusionTemplate::OrientedPbrCard);
        return p;
    }

    if (IsStaticWoodGraphic(g, name))
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Wood, 0.46f, 0.33f, 0.21f, 0.76f, 0.0f, 0.94f, 0.0f);
        p.castsShadow = (desc.height > 2u);
        p.extrusionTemplate =
            isFlatFloor ? DioramaExtrusionTemplate::FlatFloorDecal
                        : (IsStaticColumnGraphic(g, name)
                               ? DioramaExtrusionTemplate::ColumnPillar
                               : (desc.isMulti ? DioramaExtrusionTemplate::MultiHouseBlock
                                               : DioramaExtrusionTemplate::OrientedPbrCard));
        return p;
    }

    if (IsStaticStoneGraphic(g, name) || IsStaticColumnGraphic(g, name))
    {
        DioramaMaterialParams p =
            MakeBaseParams(DioramaMaterialClass::Stone, 0.52f, 0.50f, 0.48f, 0.82f, 0.0f, 0.93f, 0.0f);
        p.castsShadow = (desc.height > 2u);
        p.extrusionTemplate =
            isFlatFloor ? DioramaExtrusionTemplate::FlatFloorDecal
                        : (IsStaticColumnGraphic(g, name)
                               ? DioramaExtrusionTemplate::ColumnPillar
                               : (desc.isMulti ? DioramaExtrusionTemplate::MultiHouseBlock
                                               : DioramaExtrusionTemplate::OrientedPbrCard));
        return p;
    }

    // Generic fallback static / multi component
    DioramaMaterialParams p =
        MakeBaseParams(DioramaMaterialClass::Stone, 0.50f, 0.48f, 0.45f, 0.80f, 0.0f, 0.95f, 0.0f);
    p.castsShadow = (desc.height > 2u);
    if (isFlatFloor)
    {
        p.extrusionTemplate = DioramaExtrusionTemplate::FlatFloorDecal;
    }
    else if (desc.isMulti)
    {
        p.extrusionTemplate = DioramaExtrusionTemplate::MultiHouseBlock;
    }
    else if (desc.height > 0u || (f & kDioramaTileFlag_Impassable) != 0ull)
    {
        p.extrusionTemplate = DioramaExtrusionTemplate::OrientedPbrCard;
    }
    else
    {
        p.extrusionTemplate = DioramaExtrusionTemplate::FlatFloorDecal;
    }
    return p;
}

DioramaMaterialParams DioramaMaterialTable_ClassifyLand(
    uint16_t landGraphic, uint64_t landFlags, const char *nameHint)
{
    DioramaTileDescriptor d;
    d.graphic = landGraphic;
    d.tileFlags = landFlags;
    d.height = 0u;
    d.isLand = true;
    d.isMulti = false;
    d.nameHint = nameHint;
    return DioramaMaterialTable_Classify(d);
}

DioramaMaterialParams DioramaMaterialTable_ClassifyStatic(
    uint16_t staticGraphic,
    uint64_t staticFlags,
    uint8_t height,
    bool isMulti,
    uint16_t hue,
    const char *nameHint)
{
    DioramaTileDescriptor d;
    d.graphic = staticGraphic;
    d.tileFlags = staticFlags;
    d.height = height;
    d.isLand = false;
    d.isMulti = isMulti;
    d.hue = hue;
    d.nameHint = nameHint;
    return DioramaMaterialTable_Classify(d);
}

const char *DioramaMaterialTable_ClassName(DioramaMaterialClass cls)
{
    switch (cls)
    {
        case DioramaMaterialClass::Grass:
            return "Grass";
        case DioramaMaterialClass::Dirt:
            return "Dirt";
        case DioramaMaterialClass::Sand:
            return "Sand";
        case DioramaMaterialClass::Snow:
            return "Snow";
        case DioramaMaterialClass::Stone:
            return "Stone";
        case DioramaMaterialClass::Wood:
            return "Wood";
        case DioramaMaterialClass::Metal:
            return "Metal";
        case DioramaMaterialClass::Water:
            return "Water";
        case DioramaMaterialClass::Lava:
            return "Lava";
        case DioramaMaterialClass::Foliage:
            return "Foliage";
        case DioramaMaterialClass::Roof:
            return "Roof";
        case DioramaMaterialClass::Wall:
            return "Wall";
        case DioramaMaterialClass::Doorway:
            return "Doorway";
        case DioramaMaterialClass::Unknown:
        default:
            return "Unknown";
    }
}

const char *DioramaMaterialTable_TemplateName(DioramaExtrusionTemplate tmpl)
{
    switch (tmpl)
    {
        case DioramaExtrusionTemplate::TerrainQuad:
            return "TerrainQuad";
        case DioramaExtrusionTemplate::FlatFloorDecal:
            return "FlatFloorDecal";
        case DioramaExtrusionTemplate::ThinWallNorthWest:
            return "ThinWallNorthWest";
        case DioramaExtrusionTemplate::ThinWallNorthEast:
            return "ThinWallNorthEast";
        case DioramaExtrusionTemplate::WallCornerPillar:
            return "WallCornerPillar";
        case DioramaExtrusionTemplate::DoorwayArchFrame:
            return "DoorwayArchFrame";
        case DioramaExtrusionTemplate::ColumnPillar:
            return "ColumnPillar";
        case DioramaExtrusionTemplate::BridgeDeck:
            return "BridgeDeck";
        case DioramaExtrusionTemplate::RoofSlope:
            return "RoofSlope";
        case DioramaExtrusionTemplate::OrientedPbrCard:
            return "OrientedPbrCard";
        case DioramaExtrusionTemplate::MultiHouseBlock:
            return "MultiHouseBlock";
        case DioramaExtrusionTemplate::None:
        default:
            return "None";
    }
}
