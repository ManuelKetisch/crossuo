// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#define UO_RENDER_LIST_SORT 1
#define UO_CHECKERBOARD_SEQUENCE_RENDER_LIST 1

#include "../Misc.h" // RandomInt
#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <SDL3/SDL_rect.h>
#include <SDL3/SDL_timer.h>
#include <climits> // INT_MAX
#include <cstdlib> // getenv
#include <common/str.h>
#include "GameScreen.h"
#include "VfsStatusHud.h"
#include "GameBlockedScreen.h"
#include "ScreenshotBuilder.h"
#include <xuocore/uodata.h>
#include "../Config.h"
#include "../ArtReplacer.h"
#include "../Macro.h"
#include "../Target.h"
#include "../Weather.h"
#include "../TargetGump.h"
#include "../CrossUO.h"
#if defined(XUO_ASSISTANT)
#include "../Assistant/AssistantWindow.h" // AssistantWindow_IsVisible (click gating)
#include "../Assistant/ModernHudHost.h"   // ModernHud_WantsMouse (opt-in Modern HUD)
#include "../Assistant/core/modernconfig.h"
#include <external/gfx/imgui/imgui.h>     // ImGui::GetIO (WantCaptureMouse)
#endif
#include "../QuestArrow.h"
#include "../PressedObject.h"
#include "../SelectedObject.h"
#include "../ClickObject.h"
#include "../GameWindow.h"
#include "../Managers/ConfigManager.h"
#include "../Managers/MapManager.h"
#include "../Managers/MouseManager.h"
#include "../Managers/AnimationManager.h"
#include "../Managers/GumpManager.h"
#include "../Managers/FontsManager.h"
#include "../Managers/ClilocManager.h"
#include "../Managers/MacroManager.h"
#include "../Managers/ObjectPropertiesManager.h"
#include "../Managers/ScreenEffectManager.h"
#include "../GameObjects/GameEffectMoving.h"
#include "../GameObjects/ObjectOnCursor.h"
#include "../GameObjects/MapBlock.h"
#include "../GameObjects/GamePlayer.h"
#include "../GameObjects/LandObject.h"
#include "../GameObjects/CustomHouseMultiObject.h"
#include "../Gumps/GumpMap.h"
#include "../Gumps/GumpDrag.h"
#include "../Gumps/GumpPaperdoll.h"
#include "../Gumps/GumpCustomHouse.h"
#include "../Gumps/GumpConsoleType.h"
#include "../Gumps/GumpFpsCounter.h"
#include "../Gumps/GumpTargetSystem.h"
#include "../Gumps/GumpSkills.h"
#include "../Gumps/GumpContainer.h"
#include "../Gumps/GumpPopupMenu.h"
#include "../Gumps/GumpResourceTracker.h"
#include "../Network/Packets.h"
#include "../Walker/PathFinder.h"
#include "../TextEngine/CombatTextManager.h"
#include "../TextEngine/GameConsole.h"
#include "../TextEngine/TextData.h"
#include "../Renderer/RenderAPI.h"
#include "../Renderer/HD2DPassHost.h"
#include "../Renderer/HD2DLighting.h"
#include "../Renderer/HD2DTelegraphs.h"
#include "../Renderer/HD2DWater.h"
#if defined(XUO_SDL_GPU)
#include "../Renderer/GPU/RenderGPUDevice.h"
#include "../Renderer/GPU/HD2DGpuPipelines.h"
#endif
#include <external/gfx/hd2d_particles.h>
#include "../Renderer/RenderShader.h" // g_ColorizerShader and friends
#include "../Renderer/RenderCircleOfTransparency.h" // g_CircleOfTransparency
#include "../Utility/PerfMarker.h"
#if defined(XUO_ASSISTANT)
#include "AssistantWindow.h"
#endif

extern bool g_var_DisableRenderGame;

namespace {

static inline bool IsSmoothCameraEnabled()
{
#if defined(XUO_ASSISTANT)
    return xuoassist::g_ModernConfig.SmoothCamera;
#else
    return false;
#endif
}

static inline bool IsMicroShakeEnabled()
{
#if defined(XUO_ASSISTANT)
    return xuoassist::g_ModernConfig.MicroShake;
#else
    return false;
#endif
}

static inline bool ComputeWorldCameraOffset(
    float smoothFracX,
    float smoothFracY,
    float &outOffX,
    float &outOffY)
{
    float shakeDx = 0.0f;
    float shakeDy = 0.0f;
    g_CombatTextManager.GetShakeOffset(g_Ticks, IsMicroShakeEnabled(), shakeDx, shakeDy);
    const bool smoothCam = IsSmoothCameraEnabled();
    outOffX = (smoothCam ? smoothFracX : 0.0f) + shakeDx;
    outOffY = (smoothCam ? smoothFracY : 0.0f) + shakeDy;
    return (outOffX != 0.0f || outOffY != 0.0f);
}

static inline double HighResNowSec()
{
    const uint64_t freq = SDL_GetPerformanceFrequency();
    if (freq == 0u)
    {
        return static_cast<double>(SDL_GetTicks()) * 0.001;
    }
    return static_cast<double>(SDL_GetPerformanceCounter()) / static_cast<double>(freq);
}

static inline void DrawObjectHandleWithSubPixel(CGameObject *obj, bool smoothCam)
{
    if (obj == nullptr)
    {
        return;
    }
    if (smoothCam && obj->NPC)
    {
        CGameCharacter *gc = obj->GameCharacterPtr();
        if (gc != nullptr)
        {
            const float subX = gc->FloatOffsetX - static_cast<float>(gc->OffsetX);
            const float subY =
                (gc->FloatOffsetY - gc->FloatOffsetZ) - static_cast<float>(gc->OffsetY - gc->OffsetZ);
            if (subX != 0.0f || subY != 0.0f)
            {
                RenderAdd_SetModelViewTranslation(
                    g_renderCmdList, SetModelViewTranslationCmd{ { subX, subY, 0.0f } });
                obj->DrawObjectHandlesTexture();
                RenderAdd_SetModelViewTranslation(
                    g_renderCmdList, SetModelViewTranslationCmd{ { -subX, -subY, 0.0f } });
                return;
            }
        }
    }
    obj->DrawObjectHandlesTexture();
}

template <typename TargetGumpT>
static inline void DrawTargetGumpWithSubPixel(const TargetGumpT &targetGump, bool smoothCam)
{
    if (smoothCam && targetGump.TargetedCharacter != nullptr)
    {
        const CGameCharacter *gc = targetGump.TargetedCharacter;
        const float subX = gc->FloatOffsetX - static_cast<float>(gc->OffsetX);
        const float subY =
            (gc->FloatOffsetY - gc->FloatOffsetZ) - static_cast<float>(gc->OffsetY - gc->OffsetZ);
        if (subX != 0.0f || subY != 0.0f)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList, SetModelViewTranslationCmd{ { subX, subY, 0.0f } });
            targetGump.Draw();
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList, SetModelViewTranslationCmd{ { -subX, -subY, 0.0f } });
            return;
        }
    }
    targetGump.Draw();
}

struct Pass1bSmoothCamFracArgs
{
    float fracX = 0.0f;
    float fracY = 0.0f;
};
static_assert(
    sizeof(Pass1bSmoothCamFracArgs) == sizeof(float) * 2u,
    "Pass1bSmoothCamFracArgs must remain a packed float[2] for SDL_GPU MOD018_Pass1bCamFrac");

static Pass1bSmoothCamFracArgs s_pass1bCamFrac = {};

static void ApplyPass1bSmoothProjectionCallback(void *userData)
{
    const Pass1bSmoothCamFracArgs *args = static_cast<const Pass1bSmoothCamFracArgs *>(userData);
    if (args == nullptr || g_renderCmdList == nullptr)
    {
        return;
    }
    SmoothCameraMath::ApplyOrthoSubPixelTranslation(
        g_renderCmdList->state.projection, args->fracX, args->fracY);
}

#if defined(XUO_SDL_GPU)
static inline void UnpackRadarColor555(uint16_t raw16, float outRgb[3])
{
    const uint16_t r = (raw16 >> 10u) & 0x1Fu;
    const uint16_t g = (raw16 >> 5u) & 0x1Fu;
    const uint16_t b = raw16 & 0x1Fu;
    outRgb[0] = float(r) / 31.0f;
    outRgb[1] = float(g) / 31.0f;
    outRgb[2] = float(b) / 31.0f;
}

static bool LookupRadarBaseColor(uint32_t radarIndex, float outRgb[3])
{
    if (g_FileManager.m_RadarcolMul.Start == nullptr ||
        (size_t(radarIndex) + 1u) * sizeof(uint16_t) > g_FileManager.m_RadarcolMul.Size)
    {
        return false;
    }
    const uint16_t *table = reinterpret_cast<const uint16_t *>(g_FileManager.m_RadarcolMul.Start);
    const uint16_t val = table[radarIndex];
    if (val == 0u)
    {
        return false;
    }
    UnpackRadarColor555(val, outRgb);
    return true;
}

static inline uint32_t MixHashU32(uint32_t h, uint32_t v)
{
    h ^= v;
    h *= 16777619u;
    return h;
}

static uint32_t ComputeMapBlockSignature(
    CMapBlock *mb,
    int patchesCount,
    uint32_t neighborLoadedMask = 0u,
    bool *outHasMulti = nullptr)
{
    uint32_t h = 2166136261u;
    h = MixHashU32(h, uint32_t(patchesCount));
    h = MixHashU32(h, neighborLoadedMask);
    bool hasMulti = false;
    for (int lx = 0; lx < 8; ++lx)
    {
        for (int ly = 0; ly < 8; ++ly)
        {
            for (CRenderWorldObject *ro = mb->GetRender(lx, ly); ro != nullptr; ro = ro->m_NextXY)
            {
                if (ro->IsStaticObject() || ro->IsMultiObject())
                {
                    if (ro->IsMultiObject())
                    {
                        hasMulti = true;
                    }
                    CRenderStaticObject *rso = ro->StaticGroupObjectPtr();
                    const uint16_t gfx = (rso != nullptr) ? rso->RenderGraphic : ro->Graphic;
                    h = MixHashU32(
                        h,
                        (uint32_t(gfx) << 16u) ^ (uint32_t(uint8_t(ro->GetZ())) << 8u) ^
                            (ro->IsMultiObject() ? 0x80u : 0x00u));
                }
            }
        }
    }
    if (outHasMulti != nullptr)
    {
        *outHasMulti = hasMulti;
    }
    return h;
}

struct DioramaBlockSigCacheEntry
{
    CMapBlock *blockPtr = nullptr;
    int patchesCount = -1;
    uint32_t neighborLoadedMask = 0u;
    uint32_t signature = 0u;
    uint64_t lastVerifiedFrame = 0ull;
    bool hasMulti = false;
};

static std::unordered_map<uint64_t, DioramaBlockSigCacheEntry> s_dioramaBlockSigCache;
static uint64_t s_dioramaSigFrame = 0ull;
static int s_dioramaSigLastMap = -1;
static uint32_t s_dioramaSigLastTeleportGen = 0u;
static uint32_t s_dioramaSigLastFoliageMode = ~0u;
static DioramaChunkInput s_dioramaReusableChunkInput;

static int8_t SampleBlockLandZ(int map, int worldX, int worldY, int8_t fallbackZ)
{
    if (worldX < 0 || worldY < 0 || map < 0 || map >= MAX_MAPS_COUNT)
    {
        return fallbackZ;
    }
    const int bx = worldX / 8;
    const int by = worldY / 8;
    if (bx >= g_MapBlockSize[map].Width || by >= g_MapBlockSize[map].Height)
    {
        return fallbackZ;
    }
    const uint32_t blockIdx = uint32_t(bx * g_MapBlockSize[map].Height + by);
    if (blockIdx >= g_MapManager.MaxBlockIndex)
    {
        return fallbackZ;
    }
    CMapBlock *mb = g_MapManager.GetBlock(blockIdx);
    if (mb != nullptr && mb->Loaded)
    {
        CLandObject *land = mb->GetLand(worldX % 8, worldY % 8);
        if (land != nullptr)
        {
            return int8_t(land->GetZ());
        }
    }
    return fallbackZ;
}

static void QueryLocalTerrainSlopeAndSEWall(
    int tileX, int tileY, int tileZ, float &outSlopeZ, bool &outAdjacentSEWall)
{
    outSlopeZ = 0.0f;
    outAdjacentSEWall = false;

    const int map = g_MapManager.GetActualMap();
    if (map < 0 || map >= MAX_MAPS_COUNT || tileX < 0 || tileY < 0)
    {
        return;
    }

    auto fetchBlock = [&](int wx, int wy) -> CMapBlock * {
        if (wx < 0 || wy < 0)
        {
            return nullptr;
        }
        const int bx = wx / 8;
        const int by = wy / 8;
        if (bx >= g_MapBlockSize[map].Width || by >= g_MapBlockSize[map].Height)
        {
            return nullptr;
        }
        const uint32_t idx = uint32_t(bx * g_MapBlockSize[map].Height + by);
        if (idx >= g_MapManager.MaxBlockIndex)
        {
            return nullptr;
        }
        CMapBlock *mb = g_MapManager.GetBlock(idx);
        return (mb != nullptr && mb->Loaded) ? mb : nullptr;
    };

    if (CMapBlock *mb = fetchBlock(tileX, tileY))
    {
        CLandObject *land = mb->GetLand(tileX % 8, tileY % 8);
        if (land != nullptr && land->IsStretched)
        {
            const int zN = int(land->GetZ());
            const int zE = int(DioramaWorldMesh_DecodeStretchedEastZ(land->m_Rect.h));
            const int zW = int(land->m_Rect.y / 4);
            const int zS = int(land->m_Rect.w / 4);
            const int minC = std::min(std::min(zN, zE), std::min(zW, zS));
            const int maxC = std::max(std::max(zN, zE), std::max(zW, zS));
            outSlopeZ = float(maxC - minC);
        }
    }

    const int offsets[2][2] = { { 1, 0 }, { 0, 1 } };
    for (int k = 0; k < 2 && !outAdjacentSEWall; ++k)
    {
        const int wx = tileX + offsets[k][0];
        const int wy = tileY + offsets[k][1];
        if (CMapBlock *nmb = fetchBlock(wx, wy))
        {
            for (CRenderWorldObject *ro = nmb->GetRender(wx % 8, wy % 8); ro != nullptr;
                 ro = ro->m_NextXY)
            {
                if (ro->NoDrawTile || ro->IsGameObject())
                {
                    continue;
                }
                CRenderStaticObject *rso = ro->StaticGroupObjectPtr();
                if (rso == nullptr || rso->GetStaticData() == nullptr || !rso->IsWall() ||
                    rso->IsDoor())
                {
                    continue;
                }
                const float wallBaseZ = float(ro->GetZ());
                const float wallTopZ = wallBaseZ + float(std::max<int>(rso->GetStaticHeight(), 16));
                if (DioramaWorldMesh_ShouldClipAgainstDioramaWall(
                        tileX, tileY, float(tileZ), wx, wy, wallBaseZ, wallTopZ, false))
                {
                    outAdjacentSEWall = true;
                    break;
                }
            }
        }
    }
}

static void SyncDioramaWorldChunks(
    int maxDrawZ, float camFracX, float camFracY, float worldDepthRef)
{
    if (!HD2DGpuPipelines_ShouldCollectDioramaChunks())
    {
        return;
    }

    const int actualMap = g_MapManager.GetActualMap();
    if (actualMap < 0 || actualMap >= MAX_MAPS_COUNT)
    {
        return;
    }

    const uint32_t teleportGen =
        (g_Player != nullptr) ? g_Player->PositionResetGeneration : 0u;
    HD2DGpuPipelines_SetDioramaCameraCutaway(
        int32_t(maxDrawZ), g_NoDrawRoof, teleportGen, camFracX, camFracY, worldDepthRef);

    HD2DGpuPipelines_BeginDioramaVisibleChunks(
        static_cast<uint8_t>(actualMap), int32_t(maxDrawZ), g_NoDrawRoof);

    const int mapBlockWidth = g_MapBlockSize[actualMap].Width;
    const int mapBlockHeight = g_MapBlockSize[actualMap].Height;
    const uint32_t maxBlockIndex = g_MapManager.MaxBlockIndex;
    const int patchesCount = g_MapManager.PatchesCount;
    const bool editingCustomHouse = (g_CustomHouseGump != nullptr);

    const uint32_t foliageModeBits =
        (uint32_t(g_Season) << 2u) |
        (g_ConfigManager.GetDrawStumps() ? 2u : 0u) |
        (g_ConfigManager.GetNoVegetation() ? 1u : 0u);

    ++s_dioramaSigFrame;
    if (actualMap != s_dioramaSigLastMap || teleportGen != s_dioramaSigLastTeleportGen ||
        foliageModeBits != s_dioramaSigLastFoliageMode ||
        s_dioramaBlockSigCache.size() > 1024u)
    {
        s_dioramaBlockSigCache.clear();
        s_dioramaSigLastMap = actualMap;
        s_dioramaSigLastTeleportGen = teleportGen;
        s_dioramaSigLastFoliageMode = foliageModeBits;
    }

    const auto isNeighborBlockLoaded = [&](int nbx, int nby) -> bool {
        if (nbx < 0 || nby < 0 || nbx >= mapBlockWidth || nby >= mapBlockHeight)
        {
            return false;
        }
        const uint32_t nIdx = uint32_t(nbx * mapBlockHeight + nby);
        if (nIdx >= maxBlockIndex)
        {
            return false;
        }
        CMapBlock *nmb = g_MapManager.GetBlock(nIdx);
        return (nmb != nullptr && nmb->Loaded);
    };

    for (int bx = g_RenderBounds.MinBlockX; bx <= g_RenderBounds.MaxBlockX; ++bx)
    {
        for (int by = g_RenderBounds.MinBlockY; by <= g_RenderBounds.MaxBlockY; ++by)
        {
            const uint32_t blockIndex = uint32_t(bx * mapBlockHeight + by);
            if (blockIndex >= maxBlockIndex)
            {
                continue;
            }
            CMapBlock *mb = g_MapManager.GetBlock(blockIndex);
            if (mb == nullptr || !mb->Loaded)
            {
                continue;
            }

            uint32_t neighborLoadedMask = 0u;
            if (isNeighborBlockLoaded(bx + 1, by))
            {
                neighborLoadedMask |= 1u << 0u;
            }
            if (isNeighborBlockLoaded(bx, by + 1))
            {
                neighborLoadedMask |= 1u << 1u;
            }
            if (isNeighborBlockLoaded(bx + 1, by + 1))
            {
                neighborLoadedMask |= 1u << 2u;
            }

            const DioramaChunkKey key = { static_cast<uint8_t>(actualMap), int32_t(bx),
                                          int32_t(by) };

            // Memoize ComputeMapBlockSignature across frames so dense Britain does not walk
            // 15,000+ static linked-list nodes every frame; re-verify immediately on block,
            // patch, neighbor, or custom-house changes, and periodically for dynamic multis.
            const uint64_t cacheKey =
                (uint64_t(uint32_t(bx)) << 32u) | uint64_t(uint32_t(by));
            DioramaBlockSigCacheEntry &cacheEntry = s_dioramaBlockSigCache[cacheKey];
            const bool needsRehash =
                (cacheEntry.blockPtr != mb) ||
                (cacheEntry.patchesCount != patchesCount) ||
                (cacheEntry.neighborLoadedMask != neighborLoadedMask) ||
                editingCustomHouse ||
                (cacheEntry.hasMulti &&
                 (s_dioramaSigFrame - cacheEntry.lastVerifiedFrame) >= 8ull) ||
                (!cacheEntry.hasMulti &&
                 ((uint64_t(bx * 31 + by) + s_dioramaSigFrame) & 63ull) == 0ull);
            if (needsRehash)
            {
                bool blockHasMulti = false;
                cacheEntry.signature =
                    ComputeMapBlockSignature(mb, patchesCount, neighborLoadedMask, &blockHasMulti);
                cacheEntry.blockPtr = mb;
                cacheEntry.patchesCount = patchesCount;
                cacheEntry.neighborLoadedMask = neighborLoadedMask;
                cacheEntry.hasMulti = blockHasMulti;
                cacheEntry.lastVerifiedFrame = s_dioramaSigFrame;
            }
            const uint32_t sig = MixHashU32(cacheEntry.signature, foliageModeBits);
            if (!HD2DGpuPipelines_NeedsDioramaChunkBuild(key, sig))
            {
                continue;
            }

            DioramaChunkInput &input = s_dioramaReusableChunkInput;
            input.key = key;
            input.maxDrawZ = int32_t(maxDrawZ);
            input.noDrawRoof = g_NoDrawRoof;
            input.contentSignature = sig;
            input.statics.clear();

            for (int lx = 0; lx < kDioramaChunkTiles; ++lx)
            {
                for (int ly = 0; ly < kDioramaChunkTiles; ++ly)
                {
                    DioramaLandCell &cell = input.land[lx][ly];
                    cell = DioramaLandCell{};
                    CLandObject *land = mb->GetLand(lx, ly);
                    if (land == nullptr || land->NoDrawTile || land->Ignored())
                    {
                        cell.ignored = true;
                        continue;
                    }

                    const int worldX = bx * 8 + lx;
                    const int worldY = by * 8 + ly;
                    const int8_t z0 = int8_t(land->GetZ());
                    cell.tileId = land->OriginalGraphic;
                    cell.z = z0;
                    if (land->IsStretched)
                    {
                        cell.zX1 = DioramaWorldMesh_DecodeStretchedEastZ(land->m_Rect.h);
                        cell.zY1 = int8_t(land->m_Rect.y / 4);
                        cell.zX1Y1 = int8_t(land->m_Rect.w / 4);
                    }
                    else
                    {
                        cell.zX1 = SampleBlockLandZ(actualMap, worldX + 1, worldY, z0);
                        cell.zY1 = SampleBlockLandZ(actualMap, worldX, worldY + 1, z0);
                        cell.zX1Y1 = SampleBlockLandZ(actualMap, worldX + 1, worldY + 1, z0);
                    }

                    if (cell.tileId < g_Data.m_Land.size())
                    {
                        const MulLandTile2 &td = g_Data.m_Land[cell.tileId];
                        cell.tileFlags = td.Flags;
                        std::strncpy(cell.nameHint, td.Name, sizeof(cell.nameHint) - 1u);
                        cell.nameHint[sizeof(cell.nameHint) - 1u] = '\0';
                    }
                    cell.hasBaseColor = LookupRadarBaseColor(uint32_t(cell.tileId), cell.baseColorRgb);

                    for (CRenderWorldObject *ro = mb->GetRender(lx, ly); ro != nullptr;
                         ro = ro->m_NextXY)
                    {
                        if (ro->NoDrawTile || (!ro->IsStaticObject() && !ro->IsMultiObject()))
                        {
                            continue;
                        }
                        CRenderStaticObject *rso = ro->StaticGroupObjectPtr();
                        if (rso == nullptr || rso->GetStaticData() == nullptr)
                        {
                            continue;
                        }
                        if (!rso->CheckDrawFoliage() || !rso->CheckDrawVegetation())
                        {
                            continue;
                        }
                        DioramaStaticInstance inst;
                        inst.localX = uint8_t(lx);
                        inst.localY = uint8_t(ly);
                        inst.z = int8_t(ro->GetZ());
                        inst.graphic = rso->RenderGraphic;
                        inst.tileFlags = rso->GetStaticData()->Flags;
                        inst.height = rso->GetStaticHeight();
                        inst.hue = rso->RenderColor;
                        inst.isMulti = ro->IsMultiObject();
                        std::strncpy(
                            inst.nameHint,
                            rso->GetStaticData()->Name,
                            sizeof(inst.nameHint) - 1u);
                        inst.nameHint[sizeof(inst.nameHint) - 1u] = '\0';
                        inst.hasBaseColor = LookupRadarBaseColor(
                            0x4000u + uint32_t(inst.graphic), inst.baseColorRgb);
                        input.statics.push_back(inst);
                    }
                }
            }

            HD2DGpuPipelines_SubmitDioramaChunk(input);
        }
    }

    HD2DGpuPipelines_EndDioramaVisibleChunks();
}
#endif

} // namespace

// PR #218 follow-up: big assets whose sprite reaches into the game view must
// keep rendering even when their anchor tile sits outside the window. The
// render range is widened by these tile margins and AddTileToRenderList then
// culls precisely against each object's real frame rectangle, so the extra
// tiles never make it into the draw list - no rendering cost regression.
constexpr int CULL_MARGIN_TILES_X = 8;  // ~176px: covers sprite half-widths
constexpr int CULL_MARGIN_TILES_Y = 12; // ~264px: covers tall sprite heights
// anchor pre-reject margin (px) for objects whose frame is not queried here
// (land tiles, characters, effects); larger than any of their sprites
constexpr int CULL_SPRITE_MARGIN = 256;
constexpr int CULL_LAND_MARGIN = 24; // land diamond half-extent + slack

CGameScreen g_GameScreen;
RENDER_VARIABLES_FOR_GAME_WINDOW g_RenderBounds;

CGameScreen::CGameScreen()
    : CBaseScreen(m_GameScreenGump)
{
    m_RenderList.resize(1000);

    memset(&g_RenderBounds, 0, sizeof(g_RenderBounds));

    memset(&m_ObjectHandlesList[0], 0, sizeof(m_ObjectHandlesList));
    memset(&m_Light[0], 0, sizeof(m_Light));
    HD2DWater_Init();
    HD2DLighting_Init();
    HD2DTelegraphs_RegisterProtocol();
}

CGameScreen::~CGameScreen()
{
    HD2DLighting_Shutdown();
    HD2DTelegraphs_Shutdown();
    HD2DWater_Shutdown();
    HD2DPassHost_Shutdown();
}

void CGameScreen::Init()
{
    CBaseScreen::Init();
    HD2DTelegraphs_ClearZones();
    HD2DTelegraphs_Init();

    g_GameWindow.SetWindowResizable(true);
    if (m_Maximized)
    {
        g_GameWindow.MaximizeWindow();
    }

    g_ScreenEffectManager.UseSunrise();
    SmoothScreenAction = 0;

    m_SmoothLastTickSec = 0.0;
    m_SmoothCameraInitialized = false;
    m_SmoothCamWorldX = 0.0f;
    m_SmoothCamWorldY = 0.0f;
    m_SmoothCamFracX = 0.0f;
    m_SmoothCamFracY = 0.0f;
    m_SmoothCamLastMap = -1;
    m_SmoothCamLastPlayerSerial = 0;
    m_SmoothCamLastResetGen = 0;
    m_SmoothCamLastTileX = 0;
    m_SmoothCamLastTileY = 0;
    m_SmoothCamLastTileZ = 0;
    m_TargetGlobalScale = SmoothCameraMath::ClampZoomScale(g_GlobalScale);
    m_LastAppliedGlobalScale = g_GlobalScale;
    m_TargetZoomInitialized = false;
    //g_GumpManager.Add(new CGumpToolbar(300, 600)); // FIXME: this is not the place
}

void CGameScreen::SetMaximized(bool maximized)
{
    m_Maximized = maximized;
}

void CGameScreen::ProcessSmoothAction(uint8_t action)
{
    if (action == 0xFF)
    {
        action = SmoothScreenAction;
    }

    if (action == ID_SMOOTH_GS_LOGOUT)
    {
        g_LogoutAfterClick = true;
    }
}

void CGameScreen::InitToolTip()
{
    CRenderObject *obj = g_SelectedObject.Object;
    CGump *gump = g_SelectedObject.Gump;

    if (obj != nullptr && g_TooltipsEnabled)
    {
        uint32_t serial = 0;

        if (obj->IsGameObject())
        {
            serial = g_SelectedObject.Serial;
        }
        else if (gump != nullptr && obj->IsGUI())
        {
            if (gump->GumpType == GT_TRADE ||
                (gump->GumpType == GT_SHOP && ((CBaseGUI *)obj)->Type == GOT_SHOPITEM))
            {
                serial = g_SelectedObject.Serial;
            }
            else if (!gump->Minimized)
            {
                if (gump->GumpType == GT_CONTAINER &&
                    g_SelectedObject.Serial != CGumpContainer::ID_GC_LOCK_MOVING &&
                    g_SelectedObject.Serial != CGumpContainer::ID_GC_MINIMIZE)
                {
                    serial = g_SelectedObject.Serial;
                }
                else if (
                    gump->GumpType == GT_PAPERDOLL &&
                    g_SelectedObject.Serial >= CGumpPaperdoll::ID_GP_ITEMS && g_World != nullptr)
                {
                    CGameCharacter *character = g_World->FindWorldCharacter(gump->Serial);

                    if (character != nullptr)
                    {
                        CGameObject *item = character->FindLayer(
                            g_SelectedObject.Serial - CGumpPaperdoll::ID_GP_ITEMS);

                        if (item != nullptr)
                        {
                            serial = item->Serial;
                        }
                    }
                }
            }
        }

        if (serial != 0u)
        {
            g_ObjectPropertiesManager.Display(serial);
            return;
        }
    }

    if (g_ConfigManager.UseToolTips && gump != nullptr)
    {
        if (gump == &m_GameScreenGump)
        {
            m_GameScreenGump.InitToolTip();
        }
        else
        {
            g_GumpManager.InitToolTip();
        }
    }
}

void CGameScreen::UpdateMaxDrawZ()
{
    int playerX = g_Player->GetX();
    int playerY = g_Player->GetY();
    int playerZ = g_Player->GetZ();

    if (playerX == g_Player->OldX && playerY == g_Player->OldY && playerZ == g_Player->OldZ)
    {
        return;
    }

    g_Player->OldX = g_Player->GetX();
    g_Player->OldY = g_Player->GetY();
    g_Player->OldZ = g_Player->GetZ();

    g_NoDrawRoof = g_ConfigManager.GetNoDrawRoofs();
    char maxGroundZ = 127;
    g_MaxGroundZ = 127;
    m_MaxDrawZ = 127;

    int bx = playerX / 8;
    int by = playerY / 8;

    int blockIndex = (bx * g_MapBlockSize[g_CurrentMap].Height) + by;
    CMapBlock *mb = g_MapManager.GetBlock(blockIndex);

    if (mb != nullptr)
    {
        int x = playerX % 8;
        int y = playerY % 8;

        int pz14 = playerZ + 14;
        int pz16 = playerZ + 16;

        for (CRenderWorldObject *ro = mb->GetRender(x, y); ro != nullptr; ro = ro->m_NextXY)
        {
            char tileZ = ro->GetZ();

            if (!ro->IsGameObject())
            {
                if (ro->IsLandObject())
                {
                    if (pz16 <= tileZ)
                    {
                        maxGroundZ = pz16;
                        g_MaxGroundZ = pz16;
                        m_MaxDrawZ = g_MaxGroundZ;

                        break;
                    }

                    continue;
                }
                if (!ro->IsStaticObject() && !ro->IsMultiObject())
                {
                    continue;
                }
            }
            else if (((CGameObject *)ro)->NPC)
            {
                continue;
            }

            if (tileZ > pz14 && m_MaxDrawZ > tileZ &&
                ((((CRenderStaticObject *)ro)->GetStaticData()->Flags & 0x20004) == 0u) &&
                (!ro->IsRoof() || ro->IsSurface()))
            {
                m_MaxDrawZ = tileZ;

                g_NoDrawRoof = true;
            }
        }

        int tempZ = m_MaxDrawZ;
        g_MaxGroundZ = m_MaxDrawZ;

        playerX++;
        playerY++;

        bx = playerX / 8;
        by = playerY / 8;

        blockIndex = (bx * g_MapBlockSize[g_CurrentMap].Height) + by;
        CMapBlock *mb11 = g_MapManager.GetBlock(blockIndex);

        if (mb11 != nullptr)
        {
            x = playerX % 8;
            y = playerY % 8;

            for (CRenderWorldObject *ro = mb11->GetRender(x, y); ro != nullptr; ro = ro->m_NextXY)
            {
                if (!ro->IsGameObject())
                {
                    if (!ro->IsStaticObject() && !ro->IsMultiObject())
                    {
                        continue;
                    }
                }
                else if (((CGameObject *)ro)->NPC)
                {
                    continue;
                }

                char tileZ = ro->GetZ();

                if (tileZ > pz14 && m_MaxDrawZ > tileZ &&
                    ((((CRenderStaticObject *)ro)->GetStaticData()->Flags & 0x204) == 0u) &&
                    ro->IsRoof())
                {
                    m_MaxDrawZ = tileZ;
                    g_MapManager.ClearBlockAccess();
                    g_MaxGroundZ = g_MapManager.CalculateNearZ(tileZ, playerX, playerY, tileZ);

                    g_NoDrawRoof = true;
                }
            }

            tempZ = g_MaxGroundZ;
        }

        m_MaxDrawZ = g_MaxGroundZ;

        if (tempZ < pz16)
        {
            m_MaxDrawZ = pz16;
            g_MaxGroundZ = pz16;
        }

        g_MaxGroundZ = maxGroundZ;
    }
}

void CGameScreen::ApplyTransparentFoliageToUnion(uint16_t graphic, int x, int y, int z)
{
    int bx = x / 8;
    int by = y / 8;

    int blockIndex = (bx * g_MapBlockSize[g_CurrentMap].Height) + by;
    CMapBlock *mb = g_MapManager.GetBlock(blockIndex);

    if (mb != nullptr)
    {
        int tx = x % 8;
        int ty = y % 8;

        for (CRenderWorldObject *obj = mb->GetRender(tx, ty); obj != nullptr; obj = obj->m_NextXY)
        {
            uint16_t testGraphic = obj->Graphic;

            if (obj->IsGameObject() && !((CGameObject *)obj)->NPC && ((CGameItem *)obj)->MultiBody)
            {
                testGraphic = ((CGameItem *)obj)->MultiTileGraphic;
            }

            if (testGraphic == graphic && obj->GetZ() == z)
            {
                obj->StaticGroupObjectPtr()->FoliageTransparentIndex = g_FoliageIndex;
            }
        }
    }
}

void CGameScreen::CheckFoliageUnion(uint16_t graphic, int x, int y, int z)
{
    for (int i = 0; i < TREE_COUNT; i++)
    {
        const TREE_UNIONS &info = TREE_INFO[i];

        if (info.GraphicStart <= graphic && graphic <= info.GraphicEnd)
        {
            while (graphic > info.GraphicStart)
            {
                graphic--;
                x--;
                y++;
            }

            for (graphic = info.GraphicStart; graphic <= info.GraphicEnd; graphic++, x++, y--)
            {
                ApplyTransparentFoliageToUnion(graphic, x, y, z);
            }

            break;
        }
    }
}

void CGameScreen::CalculateRenderList()
{
    m_RenderListCount = 0;

    if (g_Player == nullptr)
    {
        return;
    }

    if (g_Target.IsTargeting() && (g_Target.MultiGraphic != 0u) &&
        g_SelectedObject.Object != nullptr && g_SelectedObject.Object->IsWorldObject())
    {
        int grZ = 0;
        int stZ = 0;
        CRenderObject *sel = g_SelectedObject.Object;
        g_MapManager.GetMapZ(sel->GetX(), sel->GetY(), grZ, stZ);

        if (((CRenderWorldObject *)sel)->IsStaticObject() && ((CRenderWorldObject *)sel)->IsWet())
        {
            grZ = ((CRenderWorldObject *)sel)->GetZ();
        }

        g_Target.LoadMulti(sel->GetX() - g_Target.MultiX, sel->GetY() - g_Target.MultiY, grZ);
    }

    m_CanProcessAlpha = (m_ProcessAlphaTimer < g_Ticks);

    if (m_CanProcessAlpha)
    {
        m_ProcessAlphaTimer = g_Ticks + 50;
    }

    g_FoliageIndex++;

    if (g_FoliageIndex >= 100)
    {
        g_FoliageIndex = 1;
    }

    switch (g_ConfigManager.GetDrawAuraState())
    {
        case DAS_IN_WARMODE:
        {
            g_DrawAura =
                g_Player->Warmode && (!g_ConfigManager.DrawAuraWithCtrlPressed || g_CtrlPressed);
            break;
        }
        case DAS_ALWAYS:
        {
            g_DrawAura = (!g_ConfigManager.DrawAuraWithCtrlPressed || g_CtrlPressed);
            break;
        }
        default:
        {
            g_DrawAura = false;
            break;
        }
    }

    m_ObjectHandlesCount = 0;
    bool useObjectHandles =
        (!g_GrayedPixels && g_ConfigManager.ObjectHandles && g_ShiftPressed && g_CtrlPressed);

    for (CGameObject *go = (CGameObject *)g_World->m_Items; go != nullptr; go = (CGameObject *)go->m_Next)
    {
        if (go->NPC || go->IsCorpse())
        {
            go->m_FrameInfo = g_AnimationManager.CollectFrameInformation(go);

            if (go->IsPlayer())
            {
                int playerZOffset = (g_Player->GetZ() * 4) - g_Player->OffsetZ;

                DRAW_FRAME_INFORMATION &dfInfo = go->m_FrameInfo;

                g_PlayerRect.X =
                    g_RenderBounds.GameWindowCenterX - dfInfo.OffsetX + g_Player->OffsetX;
                g_PlayerRect.Y = g_RenderBounds.GameWindowCenterY + g_Player->OffsetY -
                                 playerZOffset - dfInfo.OffsetY;
                g_PlayerRect.Width = dfInfo.Width;
                g_PlayerRect.Height = dfInfo.Height;
            }
        }
    }

#if UO_CHECKERBOARD_SEQUENCE_RENDER_LIST == 1
    int minX = g_RenderBounds.RealMinRangeX;
    int minY = g_RenderBounds.RealMinRangeY;

    int maxX = g_RenderBounds.RealMaxRangeX;
    int maxY = g_RenderBounds.RealMaxRangeY;

    int mapBlockHeight = g_MapBlockSize[g_MapManager.GetActualMap()].Height;
    uint32_t maxBlockIndex = g_MapManager.MaxBlockIndex;

    for (int i = 0; i < 2; i++)
    {
        int minValue = minY;
        int maxValue = maxY;

        if (i != 0)
        {
            minValue = minX;
            maxValue = maxX;
        }

        for (int lead = minValue; lead < maxValue; lead++)
        {
            int x = minX;
            int y = (int)lead;

            if (i != 0)
            {
                x = (int)lead;
                y = maxY;
            }

            while (true)
            {
                if (x < minX || x > maxX || y < minY || y > maxY)
                {
                    break;
                }

                int blockX = x / 8;
                int blockY = y / 8;

                uint32_t blockIndex = (blockX * mapBlockHeight) + blockY;

                if (blockIndex < maxBlockIndex)
                {
                    CMapBlock *block = g_MapManager.GetBlock(blockIndex);

                    if (block == nullptr)
                    {
                        block = g_MapManager.AddBlock(blockIndex);
                        block->X = blockX;
                        block->Y = blockY;
                    }

                    // web streaming: an existing block can still be
                    // terrain-less (created by AddRender before its group
                    // was warm, or a failed load) - retry it here or it
                    // renders as a black block-sized diamond until a full
                    // reload (the budgeted Init pass is the only other retry)
                    if (!block->Loaded)
                    {
                        g_MapManager.LoadBlock(block);
                    }

                    AddTileToRenderList(block->GetRender(x % 8, y % 8), x, y, useObjectHandles);
                }
                else
                {
                    DEBUG(Client, "expected: %i %i\n", blockIndex, g_MapManager.MaxBlockIndex);
                }

                x++;
                y--;
            }
        }
    }
#else
    for (int bx = g_RenderBounds.MinBlockX; bx <= g_RenderBounds.MaxBlockX; bx++)
    {
        for (int by = g_RenderBounds.MinBlockY; by <= g_RenderBounds.MaxBlockY; by++)
        {
            int blockIndex = (bx * g_MapBlockSize[g_CurrentMap].Height) + by;

            CMapBlock *mb = g_MapManager.GetBlock(blockIndex);

            if (mb == nullptr)
            {
                mb = g_MapManager.AddBlock(blockIndex);
                mb->X = bx;
                mb->Y = by;
            }

            // web streaming: retry terrain-less blocks (see the checkerboard
            // branch above)
            if (!mb->Loaded)
            {
                g_MapManager.LoadBlock(mb);
            }

            for (int x = 0; x < 8; x++)
            {
                int currentX = bx * 8 + x;

                if (currentX < g_RenderBounds.RealMinRangeX ||
                    currentX > g_RenderBounds.RealMaxRangeX)
                    continue;

                for (int y = 0; y < 8; y++)
                {
                    int currentY = by * 8 + y;

                    if (currentY < g_RenderBounds.RealMinRangeY ||
                        currentY > g_RenderBounds.RealMaxRangeY)
                        continue;

                    AddTileToRenderList(mb->GetRender(x, y), currentX, currentY, useObjectHandles);
                }
            }
        }
    }
#endif

    if (m_CanProcessAlpha)
    {
        for (int i = 0; i < m_RenderListCount; i++)
        {
            CRenderWorldObject *obj = m_RenderList[i].Object;

            if (obj != nullptr && obj->IsStaticGroupObject())
            {
                CRenderStaticObject *rst = obj->StaticGroupObjectPtr();

                if (rst->IsFoliage())
                {
                    if (rst->FoliageTransparentIndex == g_FoliageIndex)
                    {
                        rst->ProcessAlpha(FOLIAGE_ALPHA);
                    }
                    else
                    {
                        rst->ProcessAlpha(0xFF);
                    }
                }
            }
        }
    }

    if (m_ObjectHandlesCount > MAX_OBJECT_HANDLES)
    {
        m_ObjectHandlesCount = MAX_OBJECT_HANDLES;
    }

    for (CGameObject *go = (CGameObject *)g_World->m_Items; go != nullptr; go = (CGameObject *)go->m_Next)
    {
        if (go->UseInRender != RenderIndex && (go->NPC || go->IsCorpse()) &&
            go->m_TextControl->m_Items != nullptr)
        {
            go->UpdateDrawCoordinates();
            go->UseInRender = RenderIndex;
        }
    }

#if UO_RENDER_LIST_SORT == 1
    RenderIndex++;

    if (RenderIndex >= 100)
    {
        RenderIndex = 1;
    }
#endif

    UpdateDrawPos = false;
}

void CGameScreen::AddTileToRenderList(
    CRenderWorldObject *obj, int worldX, int worldY, bool useObjectHandles, int maxZ)
{
    uint16_t grayColor = 0;

    if (g_ConfigManager.GrayOutOfRangeObjects)
    {
        if (GetDistance(g_Player, CPoint2Di(worldX, worldY)) >
            g_ConfigManager.GetEffectiveVisualViewRange())
        {
            grayColor = 0x038E;
        }
    }

    if (g_CustomHouseGump != nullptr)
    {
        SDL_Rect rect = { g_CustomHouseGump->StartPos.X,
                          g_CustomHouseGump->StartPos.Y,
                          g_CustomHouseGump->EndPos.X,
                          g_CustomHouseGump->EndPos.Y + 1 };
        SDL_Point pos = { worldX, worldY };

        if (SDL_PointInRect(&pos, &rect) == 0u)
        {
            grayColor = 0x038E;
        }
    }

    for (; obj != nullptr; obj = obj->m_NextXY)
    {
#if UO_RENDER_LIST_SORT == 1
        if (obj->CurrentRenderIndex == RenderIndex || obj->NoDrawTile)
        {
            continue;
        }
#endif

        if ((UpdateDrawPos && obj->CurrentRenderIndex != RenderIndex) || obj->Changed)
        {
            obj->UpdateDrawCoordinates();
        }

        obj->UseInRender = 0xFF;
        int drawX = obj->DrawX;
        int drawY = obj->DrawY;

        // cheap anchor pre-reject; statics/multis get an exact frame-rect
        // test below. breaking on the right side is safe: within a tile's
        // object chain drawX varies by less than the margin
        if (drawX < g_RenderBounds.MinPixelsX - CULL_SPRITE_MARGIN)
        {
            continue;
        }
        if (drawX > g_RenderBounds.MaxPixelsX + CULL_SPRITE_MARGIN)
        {
            break;
        }

        bool aphaChanged = false;

        int z = obj->GetZ();

        // pure statics/multis are culled exactly against their frame rect
        // below; land, game objects and effects use the margin fallback
        bool isTileStatic = false;
#if UO_RENDER_LIST_SORT == 1
        int maxObjectZ = obj->PriorityZ;

        CRenderStaticObject *rso = obj->StaticGroupObjectPtr();

        if (rso != nullptr)
        {
            if (rso->IsGameObject())
            {
                if (((CGameObject *)rso)->NPC)
                {
                    maxObjectZ += DEFAULT_CHARACTER_HEIGHT;
                }
                else
                {
                    maxObjectZ += rso->GetStaticHeight();
                }
            }
            else
            {
                if (!rso->CheckDrawFoliage())
                {
                    continue;
                }
                if (g_NoDrawRoof && rso->IsRoof())
                {
                    if (m_CanProcessAlpha)
                    {
                        aphaChanged = obj->ProcessAlpha(0);
                    }
                    else
                    {
                        aphaChanged = (obj->m_DrawTextureColor[3] != 0);
                    }

                    if (!aphaChanged)
                    {
                        continue;
                    }
                }
                else if (!rso->CheckDrawVegetation())
                {
                    continue;
                }

                maxObjectZ += rso->GetStaticHeight();
            }
        }

        // exact cull for pure statics and multis against the real frame rect:
        // keep anything whose sprite overlaps the window, drop anything whose
        // sprite does not - pop-in fixed without accepting every offscreen
        // object (the cost that killed the original PR #218). Game objects
        // (items, NPCs) draw via the animation manager with unreliable
        // RenderGraphic semantics here, so they use the margin branch below
        isTileStatic = (rso != nullptr && (obj->RenderType == ROT_STATIC_OBJECT ||
                                           obj->RenderType == ROT_MULTI_OBJECT));
        if (isTileStatic)
        {
            // multis draw via DrawStaticArt (no anim offset), statics via
            // DrawStaticArtAnimated (id + anim offset) - mirror that here
            const uint16_t frameId = (obj->RenderType == ROT_MULTI_OBJECT)
                                         ? rso->RenderGraphic
                                         : uint16_t(rso->RenderGraphic +
                                                    g_Index.m_Static[rso->RenderGraphic].Offset);
            auto *spr = g_Game.ExecuteStaticArt(frameId);
            if (spr == nullptr)
            {
                continue; // nodraw tile
            }
            const CIndexObject &io = g_Index.m_Static[frameId];
            // ADR-003 §3.3: cull strictly in logical 1x UO pixel space
            // (frame draws at (x - io.Width, y - io.Height) sized spr->Width x spr->Height).
            const int logicalW = int(spr->Width);
            const int logicalH = int(spr->Height);
            if (logicalW <= 0 || logicalH <= 0)
            {
                continue;
            }
            const int left = drawX - io.Width;
            const int top = drawY - io.Height;
            if (left + logicalW < g_RenderBounds.MinPixelsX || left > g_RenderBounds.MaxPixelsX ||
                top + logicalH < g_RenderBounds.MinPixelsY || top > g_RenderBounds.MaxPixelsY)
            {
                continue;
            }
        }

        if (maxObjectZ > maxZ)
        {
            break;
        }

        obj->CurrentRenderIndex = RenderIndex;
#endif

        if (obj->IsInternal())
        {
            continue;
        }
        if (!obj->IsLandObject() && z >= m_MaxDrawZ)
        {
            if (!aphaChanged)
            {
                if (m_CanProcessAlpha)
                {
                    aphaChanged = obj->ProcessAlpha(0);
                }
                else
                {
                    aphaChanged = (obj->m_DrawTextureColor[3] != 0);
                }

                if (!aphaChanged)
                {
                    continue;
                }
            }
        }

        int testMinZ = drawY + (z * 4);
        int testMaxZ = drawY;

        CLandObject *land = obj->LandObjectPtr();

        if (land != nullptr && land->IsStretched)
        {
            testMinZ -= (land->MinZ * 4);
        }
        else
        {
            testMinZ = testMaxZ;
        }

        // tile statics/multis were already culled exactly above; land, game
        // objects and effects fall back to an anchor test with a sprite-size
        // margin
        if (!isTileStatic)
        {
            const int margin = obj->IsLandObject() ? CULL_LAND_MARGIN : CULL_SPRITE_MARGIN;
            if (testMinZ < g_RenderBounds.MinPixelsY - margin ||
                testMaxZ > g_RenderBounds.MaxPixelsY + margin)
            {
                continue;
            }
        }

        if (obj->IsGameObject())
        {
            CGameObject *go = (CGameObject *)obj;

            if (go->NPC)
            {
                CGameCharacter *character = go->GameCharacterPtr();

                CTextContainer &textContainer = character->m_DamageTextControl;

                if (!textContainer.Empty())
                {
                    const AnimationState anim = { go->GetGraphicForAnimation(), 0, 0 };
                    const auto dims = g_AnimationManager.GetAnimationDimensions(
                        go->AnimIndex, anim, go->IsMounted(), go->IsCorpse());
                    int textDrawX = drawX + character->OffsetX;
                    int textDrawY = drawY + character->OffsetY -
                                    (character->OffsetZ + dims.Height + dims.CenterY);

                    for (CTextData *text = (CTextData *)textContainer.m_Items; text != nullptr;)
                    {
                        CTextData *next = (CTextData *)text->m_Next;

                        if (text->m_TextSprite.Empty())
                        {
                            text = next;
                            continue;
                        }

                        if (text->Timer < g_Ticks)
                        {
                            if (text->Transparent)
                            {
                                textContainer.Delete(text);
                                text = next;
                                continue;
                            }

                            text->Timer = g_Ticks + DAMAGE_TEXT_TRANSPARENT_DELAY;
                            text->Transparent = true;
                            text->Color = 0x00FF;
                        }

                        text->RealDrawX = textDrawX - text->GetX();
                        text->RealDrawY = textDrawY + text->GetY();

                        if (text->Transparent)
                        {
                            if ((uint8_t)text->Color >= DAMAGE_TEXT_ALPHA_STEP)
                            {
                                text->Color -= DAMAGE_TEXT_ALPHA_STEP;
                            }
                            else
                            {
                                text->Color = 0;
                            }
                        }

                        if (text->MoveTimer < g_Ticks)
                        {
                            text->SetY(text->GetY() - DAMAGE_TEXT_STEP);
                            text->MoveTimer = g_Ticks + DAMAGE_TEXT_MOVE_DELAY;
                        }

                        text = next;
                    }
                }
            }

            if ((go->NPC || (!go->Locked() && !((CGameItem *)go)->MultiBody)) && useObjectHandles &&
                !go->ClosedObjectHandle) // && m_ObjectHandlesCount < MAX_OBJECT_HANDLES)
            {
                int index = m_ObjectHandlesCount % MAX_OBJECT_HANDLES;

                m_ObjectHandlesList[index] = go;

                m_ObjectHandlesCount++;
            }

            else if (go->IsHuman() && g_ConfigManager.AlwaysDisplayHumanoidsName)
            {
                int index = m_ObjectHandlesCount % MAX_OBJECT_HANDLES;

                m_ObjectHandlesList[index] = go;

                m_ObjectHandlesCount++;
            }

#if UO_RENDER_LIST_SORT == 1
            if (go->NPC || go->IsCorpse())
            {
                AddOffsetCharacterTileToRenderList(go, useObjectHandles);
            }
#endif
        }
        else if (
            obj->IsFoliage() &&
            obj->StaticGroupObjectPtr()->FoliageTransparentIndex != g_FoliageIndex)
        {
            char index = 0;

            bool foliageCanBeChecked =
                (g_RenderBounds.PlayerX <= worldX && g_RenderBounds.PlayerY <= worldY);

            if (!foliageCanBeChecked)
            {
                foliageCanBeChecked =
                    (g_RenderBounds.PlayerY <= worldY && g_RenderBounds.PlayerX <= worldX + 1);

                if (!foliageCanBeChecked)
                {
                    foliageCanBeChecked =
                        (g_RenderBounds.PlayerX <= worldX && g_RenderBounds.PlayerY <= worldY + 1);
                }
            }

            if (foliageCanBeChecked)
            {
                auto *spr = g_Game.ExecuteStaticArt(obj->Graphic);
                if (spr != nullptr)
                {
                    CImageBounds fib(
                        drawX - spr->Width / 2 + spr->ImageOffsetX,
                        drawY - spr->Height + spr->ImageOffsetY,
                        spr->ImageWidth,
                        spr->ImageHeight);
                    if (fib.InRect(g_PlayerRect))
                    {
                        index = g_FoliageIndex;
                        CheckFoliageUnion(obj->Graphic, obj->GetX(), obj->GetY(), z);
                    }
                }
            }
            obj->StaticGroupObjectPtr()->FoliageTransparentIndex = index;
        }

        if (m_CanProcessAlpha && !aphaChanged)
        {
            if (obj->IsTranslucent())
            {
                obj->ProcessAlpha(TRANSLUCENT_ALPHA);
            }
            else if (!obj->IsFoliage() && obj->m_DrawTextureColor[3] != 0xFF)
            {
                obj->ProcessAlpha(0xFF);
            }
        }

        if (m_RenderListCount >= (int)m_RenderList.size())
        {
            size_t newSize = m_RenderList.size() + 1000;

            m_RenderList.resize(newSize);

            if (m_RenderList.size() != newSize)
            {
                Warning(Client, "out of memory for render list (need size: %zi)", newSize);
                m_RenderList.resize(newSize - 1000);
                if (m_RenderList.size() != newSize - 1000)
                {
                    Error(
                        Client,
                        "out of memory for render list - SECOND TRY (need size: %zi)",
                        newSize - 1000);
                    m_RenderListCount = 0;
                    return;
                }
            }
        }

        /*TRACE(
            Client,
            "Item[0x%04X]: x=%i y=%i (dx=%i, dy=%i)\n",
            obj->Graphic,
            drawX,
            drawY,
            obj->DrawX,
            obj->DrawY);*/

        m_RenderList[m_RenderListCount].Object = obj;
        m_RenderList[m_RenderListCount].GrayColor = grayColor;
        obj->UseInRender = RenderIndex;

        if ((grayColor == 0u) && g_CustomHouseGump != nullptr && g_Target.IsTargeting() &&
            obj == g_SelectedObject.Object)
        {
            int zOffset = 0;

            if (g_CustomHouseGump->CurrentFloor == 1)
            {
                zOffset = -7;
            }

            if (obj->GetZ() >= g_Player->GetZ() + zOffset && obj->GetZ() < g_Player->GetZ() + 20)
            {
                if (g_CustomHouseGump->Erasing)
                {
                    CUSTOM_HOUSE_BUILD_TYPE type;

                    if (g_CustomHouseGump->CanEraseHere(obj, type))
                    {
                        m_RenderList[m_RenderListCount].GrayColor = 0x0021;
                    }
                }
                else
                {
                    m_RenderList[m_RenderListCount].GrayColor = 0x0035;
                }
            }
        }

        m_RenderListCount++;
    }
}

void CGameScreen::AddOffsetCharacterTileToRenderList(CGameObject *obj, bool useObjectHandles)
{
    int characterX = obj->GetX();
    int characterY = obj->GetY();

    CGameCharacter *character = obj->GameCharacterPtr();

    // Make all characters draw in right order.
    // TODO: Some cases are still broken. It moves tiles to different layers etc. But it should not be directly player related.
    bool bAdjust =
        character &&
        ((character->Direction & 7) == 6 || (character->Direction & 7) == 2 ||
         (!character->m_Steps.empty() && ((character->m_Steps.back().Direction & 7) == 6 ||
                                          (character->m_Steps.back().Direction & 7) == 2)));

    const int coordinates[8][2] = {
        { characterX + 1, characterY - 1 },
        { characterX + 1, characterY - 2 },
        { characterX + 2, characterY - 2 },
        { characterX - 1, characterY + 2 },
        { characterX, characterY + 1 },
        { characterX + 1, characterY },
        { characterX + 2, characterY - 1 },
        { characterX + 1, characterY + 1 },
    };

    const int size = 8;

    int maxZ = obj->PriorityZ;

    int mapBlockHeight = g_MapBlockSize[g_CurrentMap].Height;
    uint32_t maxBlockIndex = g_MapManager.MaxBlockIndex;

    for (int i = 0; i < size; i++)
    {
        int x = coordinates[i][0];

        if (x < g_RenderBounds.RealMinRangeX || x > g_RenderBounds.RealMaxRangeX)
        {
            continue;
        }

        int y = coordinates[i][1];

        if (y < g_RenderBounds.RealMinRangeY || y > g_RenderBounds.RealMaxRangeY)
        {
            continue;
        }

        int blockX = x / 8;
        int blockY = y / 8;

        uint32_t blockIndex = (blockX * mapBlockHeight) + blockY;

        if (blockIndex < maxBlockIndex)
        {
            CMapBlock *block = g_MapManager.GetBlock(blockIndex);

            if (block == nullptr)
            {
                block = g_MapManager.AddBlock(blockIndex);
                block->X = blockX;
                block->Y = blockY;
                g_MapManager.LoadBlock(block);
            }

            int currentMaxZ = maxZ;

            // Draw whole character in front of walls.
            if (i <= 1 && bAdjust)
                currentMaxZ += 30;

            AddTileToRenderList(
                block->GetRender(x % 8, y % 8), x, y, useObjectHandles, currentMaxZ);
        }
    }
}

void CGameScreen::CalculateGameWindowBounds()
{
    g_GrayedPixels = g_Player->IsDead();

    if (g_GrayedPixels && g_Season != ST_DESOLATION)
    {
        g_Game.ChangeSeason(ST_DESOLATION, DEATH_MUSIC_INDEX);
    }

    const int oldPlayerX = g_RenderBounds.PlayerX;
    const int oldPlayerY = g_RenderBounds.PlayerY;

    g_RenderBounds.PlayerX = g_Player->GetX();
    g_RenderBounds.PlayerY = g_Player->GetY();
    g_RenderBounds.PlayerZ = g_Player->GetZ();

    int oldDrawOffsetX = g_RenderBounds.WindowDrawOffsetX;
    int oldDrawOffsetY = g_RenderBounds.WindowDrawOffsetY;
    const float oldGlobalScale = g_GlobalScale;

    g_RenderBounds.GameWindowPosX = g_ConfigManager.GameWindowX;
    g_RenderBounds.GameWindowPosY = g_ConfigManager.GameWindowY;

    g_RenderBounds.GameWindowWidth = g_ConfigManager.GameWindowWidth;
    g_RenderBounds.GameWindowHeight = g_ConfigManager.GameWindowHeight;

    m_GameScreenGump.UpdateContent();

    const double nowSec = HighResNowSec();
    const float dtSec = (m_SmoothLastTickSec > 0.0)
                            ? SmoothCameraMath::ClampDeltaSec(nowSec - m_SmoothLastTickSec)
                            : 0.0f;
    m_SmoothLastTickSec = nowSec;

    const bool smoothCam = IsSmoothCameraEnabled();

    int eqX = 0;
    int eqY = 0;
    if (g_Ticks < g_Weather.EarthquakeTimer)
    {
        eqX = RandomInt(EarthquakeMagnitude * 3);
        eqY = RandomInt(EarthquakeMagnitude * 3);
    }

    if (smoothCam)
    {
        const int vpCenterX = g_RenderBounds.GameWindowPosX + (g_RenderBounds.GameWindowWidth / 2);
        const int vpCenterY = g_RenderBounds.GameWindowPosY + (g_RenderBounds.GameWindowHeight / 2);

        const float targetCamWorldX =
            static_cast<float>((g_Player->GetX() - g_Player->GetY()) * 22) + g_Player->FloatOffsetX;
        const float targetCamWorldY =
            static_cast<float>((g_Player->GetX() + g_Player->GetY()) * 22 - (g_Player->GetZ() * 4)) +
            g_Player->FloatOffsetY - g_Player->FloatOffsetZ;

        const bool mapOrPlayerChanged =
            (m_SmoothCamLastMap != g_CurrentMap) ||
            (m_SmoothCamLastPlayerSerial != g_Player->Serial);
        const bool externalReset =
            (m_SmoothCamLastResetGen != g_Player->PositionResetGeneration);

        const bool snapNow = SmoothCameraMath::ShouldSnapCamera(
            m_SmoothCameraInitialized,
            true,
            mapOrPlayerChanged,
            externalReset,
            m_SmoothCamLastTileX,
            m_SmoothCamLastTileY,
            m_SmoothCamLastTileZ,
            g_Player->GetX(),
            g_Player->GetY(),
            g_Player->GetZ(),
            m_SmoothCamWorldX,
            m_SmoothCamWorldY,
            targetCamWorldX,
            targetCamWorldY);

        SmoothCameraMath::StepDampedCamera(
            m_SmoothCamWorldX, m_SmoothCamWorldY, targetCamWorldX, targetCamWorldY, dtSec, snapNow);

        m_SmoothCameraInitialized = true;
        m_SmoothCamLastMap = g_CurrentMap;
        m_SmoothCamLastPlayerSerial = g_Player->Serial;
        m_SmoothCamLastResetGen = g_Player->PositionResetGeneration;
        m_SmoothCamLastTileX = g_Player->GetX();
        m_SmoothCamLastTileY = g_Player->GetY();
        m_SmoothCamLastTileZ = g_Player->GetZ();

        const float desiredOffsetX = m_SmoothCamWorldX - static_cast<float>(vpCenterX + eqX);
        const float desiredOffsetY = m_SmoothCamWorldY - static_cast<float>(vpCenterY + eqY);
        const SmoothCameraMath::CameraOffsetSplit split =
            SmoothCameraMath::SplitCameraOffset(desiredOffsetX, desiredOffsetY);

        g_RenderBounds.WindowDrawOffsetX = split.intOffsetX;
        g_RenderBounds.WindowDrawOffsetY = split.intOffsetY;
        g_RenderBounds.GameWindowCenterX =
            ((g_Player->GetX() - g_Player->GetY()) * 22) - split.intOffsetX;
        g_RenderBounds.GameWindowCenterY =
            ((g_Player->GetX() + g_Player->GetY()) * 22) - split.intOffsetY;
        m_SmoothCamFracX = split.fracX;
        m_SmoothCamFracY = split.fracY;
    }
    else
    {
        m_SmoothCameraInitialized = false;
        m_SmoothCamFracX = 0.0f;
        m_SmoothCamFracY = 0.0f;

        g_RenderBounds.GameWindowCenterX =
            g_RenderBounds.GameWindowPosX + (g_RenderBounds.GameWindowWidth / 2) + eqX;
        g_RenderBounds.GameWindowCenterY =
            (g_RenderBounds.GameWindowPosY + g_RenderBounds.GameWindowHeight / 2) +
            (g_Player->GetZ() * 4) + eqY;

        g_RenderBounds.GameWindowCenterX -= g_Player->OffsetX;
        g_RenderBounds.GameWindowCenterY -= (g_Player->OffsetY - g_Player->OffsetZ);

        g_RenderBounds.WindowDrawOffsetX =
            ((g_Player->GetX() - g_Player->GetY()) * 22) - g_RenderBounds.GameWindowCenterX;
        g_RenderBounds.WindowDrawOffsetY =
            ((g_Player->GetX() + g_Player->GetY()) * 22) - g_RenderBounds.GameWindowCenterY;
    }

    if (g_ConfigManager.GetUseScaling())
    {
        if (!m_TargetZoomInitialized ||
            std::fabs(g_GlobalScale - m_LastAppliedGlobalScale) > 1e-5f)
        {
            m_TargetGlobalScale = SmoothCameraMath::ClampZoomScale(g_GlobalScale);
            m_TargetZoomInitialized = true;
        }

        g_GlobalScale = SmoothCameraMath::StepEasedZoom(
            g_GlobalScale, m_TargetGlobalScale, dtSec, smoothCam);
        m_LastAppliedGlobalScale = g_GlobalScale;

        const auto left = (float)g_RenderBounds.GameWindowPosX;
        const auto right = (float)(g_RenderBounds.GameWindowWidth + left);
        const auto top = (float)g_RenderBounds.GameWindowPosY;
        const auto bottom = (float)(g_RenderBounds.GameWindowHeight + top);

        const auto newRight = right * g_GlobalScale;
        const auto newBottom = bottom * g_GlobalScale;

        g_RenderBounds.GameWindowScaledOffsetX = (int)((left * g_GlobalScale) - (newRight - right));
        g_RenderBounds.GameWindowScaledOffsetY =
            (int)((top * g_GlobalScale) - (newBottom - bottom));

        g_RenderBounds.GameWindowScaledWidth =
            (int)(newRight - g_RenderBounds.GameWindowScaledOffsetX);
        g_RenderBounds.GameWindowScaledHeight =
            (int)(newBottom - g_RenderBounds.GameWindowScaledOffsetY);
    }
    else
    {
        g_GlobalScale = 1.0f;
        m_TargetGlobalScale = 1.0f;
        m_LastAppliedGlobalScale = 1.0f;
        m_TargetZoomInitialized = true;

        g_RenderBounds.GameWindowScaledOffsetX = 0;
        g_RenderBounds.GameWindowScaledOffsetY = 0;

        g_RenderBounds.GameWindowScaledWidth = 0;
        g_RenderBounds.GameWindowScaledHeight = 0;
    }

    // PR #218: widened so sprites anchored outside the window are still
    // visited and kept alive by the exact frame-rect cull below
    int rangeX = (int)(((g_RenderBounds.GameWindowWidth / 44) + 1) * g_GlobalScale) +
                 CULL_MARGIN_TILES_X;
    int rangeY = (int)(((g_RenderBounds.GameWindowHeight / 44) + 1) * g_GlobalScale) +
                 CULL_MARGIN_TILES_Y;

    if (rangeX < rangeY)
    {
        rangeX = rangeY;
    }
    else
    {
        rangeY = rangeX;
    }

    g_RenderBounds.RealMinRangeX = g_Player->GetX() - rangeX;

    if (g_RenderBounds.RealMinRangeX < 0)
    {
        g_RenderBounds.RealMinRangeX = 0;
    }

    g_RenderBounds.RealMaxRangeX = g_Player->GetX() + rangeX;

    if (g_RenderBounds.RealMaxRangeX >= g_MapSize[g_CurrentMap].Width)
    {
        g_RenderBounds.RealMaxRangeX = g_MapSize[g_CurrentMap].Width;
    }

    g_RenderBounds.RealMinRangeY = g_Player->GetY() - rangeY;

    if (g_RenderBounds.RealMinRangeY < 0)
    {
        g_RenderBounds.RealMinRangeY = 0;
    }

    g_RenderBounds.RealMaxRangeY = g_Player->GetY() + rangeY;

    if (g_RenderBounds.RealMaxRangeY >= g_MapSize[g_CurrentMap].Height)
    {
        g_RenderBounds.RealMaxRangeY = g_MapSize[g_CurrentMap].Height;
    }

    g_RenderBounds.MinBlockX = (g_RenderBounds.RealMinRangeX / 8) - 1;
    g_RenderBounds.MinBlockY = (g_RenderBounds.RealMinRangeY / 8) - 1;
    g_RenderBounds.MaxBlockX = (g_RenderBounds.RealMaxRangeX / 8) + 1;
    g_RenderBounds.MaxBlockY = (g_RenderBounds.RealMaxRangeY / 8) + 1;

    if (g_RenderBounds.MinBlockX < 0)
    {
        g_RenderBounds.MinBlockX = 0;
    }

    if (g_RenderBounds.MinBlockY < 0)
    {
        g_RenderBounds.MinBlockY = 0;
    }

    if (g_RenderBounds.MaxBlockX >= g_MapBlockSize[g_CurrentMap].Width)
    {
        g_RenderBounds.MaxBlockX = g_MapBlockSize[g_CurrentMap].Width - 1;
    }

    if (g_RenderBounds.MaxBlockY >= g_MapBlockSize[g_CurrentMap].Height)
    {
        g_RenderBounds.MaxBlockY = g_MapBlockSize[g_CurrentMap].Height - 1;
    }

    int drawOffset = (int)(g_GlobalScale * 40.0);

    const auto maxX = g_RenderBounds.GameWindowPosX + g_RenderBounds.GameWindowWidth + drawOffset;
    const auto maxY = g_RenderBounds.GameWindowPosY + g_RenderBounds.GameWindowHeight + drawOffset;
    const auto newMaxX = maxX * g_GlobalScale;
    const auto newMaxY = maxY * g_GlobalScale;

    g_RenderBounds.MinPixelsX =
        (int)(((g_RenderBounds.GameWindowPosX - drawOffset) * g_GlobalScale) - (newMaxX - maxX));
    g_RenderBounds.MaxPixelsX = (int)newMaxX;

    g_RenderBounds.MinPixelsY =
        (int)(((g_RenderBounds.GameWindowPosY - drawOffset) * g_GlobalScale) - (newMaxY - maxY)); // -playerZOffset;
    g_RenderBounds.MaxPixelsY = (int)newMaxY; // + playerZOffset;

    if (UpdateDrawPos || oldDrawOffsetX != g_RenderBounds.WindowDrawOffsetX ||
        oldDrawOffsetY != g_RenderBounds.WindowDrawOffsetY ||
        oldPlayerX != g_RenderBounds.PlayerX || oldPlayerY != g_RenderBounds.PlayerY ||
        std::fabs(oldGlobalScale - g_GlobalScale) > 1e-6f)
    {
        UpdateDrawPos = true;
        RenderListInitalized = false;
    }

    UpdateMaxDrawZ();

    const bool classicUseLight = (g_PersonalLightLevel < g_LightLevel);
    const bool hd2dActive = HD2DPassHost_IsActive();
    UseLight = classicUseLight || hd2dActive;

    if (classicUseLight && !hd2dActive)
    {
        int testWidth = g_RenderBounds.GameWindowWidth;
        int testHeight = g_RenderBounds.GameWindowHeight;

        if (g_ConfigManager.GetUseScaling())
        {
            testWidth = g_RenderBounds.GameWindowScaledWidth;
            testHeight = g_RenderBounds.GameWindowScaledHeight;
        }

        if (!g_LightBuffer.Ready(testWidth, testHeight))
        {
            g_LightBuffer.Init(testWidth, testHeight);
        }
    }
}

void CGameScreen::AddLight(CRenderWorldObject *rwo, CRenderWorldObject *lightObject, int x, int y)
{
    if (m_LightPrePassDone)
    {
        return;
    }

    if (m_LightCount < MAX_LIGHT_SOURCES)
    {
        bool canBeAdded = true;

        int testX = rwo->GetX() + 1;
        int testY = rwo->GetY() + 1;

        int bx = testX / 8;
        int by = testY / 8;

        int blockIndex = (bx * g_MapBlockSize[g_CurrentMap].Height) + by;
        CMapBlock *mb = g_MapManager.GetBlock(blockIndex);

        if (mb != nullptr)
        {
            bx = testX % 8;
            by = testY % 8;

            char z5 = rwo->GetZ() + 5;

            for (CRenderWorldObject *obj = mb->GetRender(bx, by); obj != nullptr;
                 obj = obj->m_NextXY)
            {
                if (!obj->IsStaticGroupObject() ||
                    (obj->IsGameObject() && ((CGameObject *)obj)->NPC) || obj->NoDrawTile ||
                    obj->IsTransparent())
                {
                    continue;
                }

                if (obj->GetZ() < m_MaxDrawZ && obj->GetZ() >= z5)
                {
                    canBeAdded = false;
                    break;
                }
            }
        }

        if (canBeAdded)
        {
            LIGHT_DATA &light = m_Light[m_LightCount];

            uint16_t graphic = lightObject->Graphic;

            if ((graphic >= 0x3E02 && graphic <= 0x3E0B) ||
                (graphic >= 0x3914 && graphic <= 0x3929))
            {
                light.ID = 2;
            }
            else if (rwo == lightObject && rwo->IsGameObject())
            {
                light.ID = ((CGameItem *)lightObject)->LightID;
            }
            else
            {
                light.ID = (uint8_t)lightObject->GetLightID();
            }

            if (light.ID >= MAX_LIGHTS_DATA_INDEX_COUNT)
            {
                return;
            }

            if (g_ConfigManager.ColoredLighting)
            {
                light.Color = g_Game.GetLightColor(graphic);
            }
            else
            {
                light.Color = 0;
            }

            light.DrawX = x;
            light.DrawY = y;
            light.WorldX = int16_t(rwo->GetX());
            light.WorldY = int16_t(rwo->GetY());
            light.WorldZ = int8_t(rwo->GetZ());
            light.Graphic = graphic;
            light.Serial = lightObject->Serial;
            light.Kind = HD2DLightKind_World;

            if (HD2DPassHost_IsActive())
            {
                const uint16_t effectiveHue =
                    (light.Color != 0u) ? light.Color : uint16_t(lightObject->Color & 0x3FFFu);
                const HD2DLightClassification cls =
                    HD2DLighting_ClassifyWorldLight(light.ID, graphic, effectiveHue);
                const float flickerPhase = HD2DLighting_ComputeFlickerPhase(
                    light.WorldX, light.WorldY, light.Serial, graphic);

                light.Radius = cls.radius;
                light.R = cls.r;
                light.G = cls.g;
                light.B = cls.b;
                light.Intensity = cls.intensity;
                light.FlickerPhase = flickerPhase;
                light.FlickerAmp = cls.flickerAmp;

                HD2DPointLight pt;
                float ptX = float(x);
                float ptY = float(y);
                if (IsSmoothCameraEnabled())
                {
                    ptX += m_SmoothCamFracX;
                    ptY += m_SmoothCamFracY;
                    if (rwo != nullptr && rwo->IsGameObject() && ((CGameObject *)rwo)->NPC)
                    {
                        CGameCharacter *gcLight = rwo->GameCharacterPtr();
                        if (gcLight != nullptr)
                        {
                            ptX += gcLight->FloatOffsetX - static_cast<float>(gcLight->OffsetX);
                            ptY += (gcLight->FloatOffsetY - gcLight->FloatOffsetZ) -
                                   static_cast<float>(gcLight->OffsetY - gcLight->OffsetZ);
                        }
                    }
                }
                pt.screenX = ptX;
                pt.screenY = ptY;
                pt.worldX = light.WorldX;
                pt.worldY = light.WorldY;
                pt.worldZ = light.WorldZ;
                pt.lightId = light.ID;
                pt.graphic = graphic;
                pt.color = effectiveHue;
                pt.serial = light.Serial;
                pt.radius = cls.radius;
                pt.aspectY = cls.aspectY;
                pt.r = cls.r;
                pt.g = cls.g;
                pt.b = cls.b;
                pt.intensity = cls.intensity;
                pt.falloffPower = cls.falloffPower;
                pt.flickerPhase = flickerPhase;
                pt.flickerAmp = cls.flickerAmp;
                pt.flickerSpeed = cls.flickerSpeed;
                pt.kind = HD2DLightKind_World;
                HD2DLighting_AddPointLight(pt);
            }
            else
            {
                light.Radius = 0.0f;
                light.R = 1.0f;
                light.G = 1.0f;
                light.B = 1.0f;
                light.Intensity = 1.0f;
                light.FlickerPhase = 0.0f;
                light.FlickerAmp = 0.0f;
            }

            m_LightCount++;
        }
    }
}

void CGameScreen::AddEffectLight(CGameEffect *effect, int x, int y)
{
    if (!HD2DPassHost_IsActive() || effect == nullptr)
    {
        return;
    }

    const uint16_t gfx = effect->GetCurrentGraphic();
    const HD2DLightClassification cls =
        HD2DLighting_ClassifySpellEffect(gfx, effect->Color, uint8_t(effect->EffectType));
    if (!cls.isEmissive)
    {
        return;
    }

    const int16_t wx = int16_t(effect->GetX());
    const int16_t wy = int16_t(effect->GetY());
    const int8_t wz = int8_t(effect->GetZ());
    const float flickerPhase =
        HD2DLighting_ComputeFlickerPhase(wx, wy, effect->Serial, gfx);
    const uint8_t kind =
        (effect->EffectType == EF_MOVING) ? HD2DLightKind_MovingSpell : HD2DLightKind_Spell;

    HD2DPointLight pt;
    pt.screenX = float(x) + (IsSmoothCameraEnabled() ? m_SmoothCamFracX : 0.0f);
    pt.screenY = float(y) + (IsSmoothCameraEnabled() ? m_SmoothCamFracY : 0.0f);
    pt.worldX = wx;
    pt.worldY = wy;
    pt.worldZ = wz;
    pt.lightId = 2u;
    pt.graphic = gfx;
    pt.color = uint16_t(effect->Color & 0x3FFFu);
    pt.serial = effect->Serial;
    pt.radius = cls.radius;
    pt.aspectY = cls.aspectY;
    pt.r = cls.r;
    pt.g = cls.g;
    pt.b = cls.b;
    pt.intensity = cls.intensity;
    pt.falloffPower = cls.falloffPower;
    pt.flickerPhase = flickerPhase;
    pt.flickerAmp = cls.flickerAmp;
    pt.flickerSpeed = cls.flickerSpeed;
    pt.kind = kind;

    if (!HD2DLighting_AddPointLight(pt))
    {
        return;
    }

    if (m_LightCount < MAX_LIGHT_SOURCES)
    {
        LIGHT_DATA &light = m_Light[m_LightCount];
        light.ID = pt.lightId;
        light.Color = pt.color;
        light.DrawX = x;
        light.DrawY = y;
        light.WorldX = wx;
        light.WorldY = wy;
        light.WorldZ = wz;
        light.Graphic = gfx;
        light.Serial = effect->Serial;
        light.Radius = cls.radius;
        light.R = cls.r;
        light.G = cls.g;
        light.B = cls.b;
        light.Intensity = cls.intensity;
        light.FlickerPhase = flickerPhase;
        light.FlickerAmp = cls.flickerAmp;
        light.Kind = kind;
        m_LightCount++;
    }
}

namespace {

static bool IsPass1aFlatStaticObject(CRenderWorldObject *obj)
{
    if (obj == nullptr || obj->LandObjectPtr() != nullptr)
    {
        return false;
    }
    if (obj->RenderType == ROT_EFFECT)
    {
        return false;
    }
    if (obj->IsGameObject())
    {
        const CGameObject *go = (const CGameObject *)obj;
        if (go->NPC || go->IsCorpse())
        {
            return false;
        }
    }
    CRenderStaticObject *rso = obj->StaticGroupObjectPtr();
    if (rso == nullptr || rso->GetStaticData() == nullptr)
    {
        return false;
    }
    return (rso->IsSurface() || rso->IsBackground() || rso->IsWet()) &&
           rso->GetStaticHeight() == 0 &&
           !rso->IsRoof() &&
           !rso->IsBridge() &&
           !rso->IsFoliage() &&
           !rso->IsWall();
}

static float ComputeWorldObjectDepthKey(
    CRenderWorldObject *obj, float worldDepthRef, float *outPriorityZ)
{
    int dx = obj->GetX();
    int dy = obj->GetY();
    float priorityZ = float(obj->PriorityZ);

    // moving objects count towards their destination diagonal so
    // the tiles stepped into do not cover the feet mid-step
    if (obj->IsGameObject() && ((CGameObject *)obj)->NPC)
    {
        CGameCharacter *gc = (CGameCharacter *)obj;
        const bool smoothCam = IsSmoothCameraEnabled();
        const float ox = smoothCam ? gc->FloatOffsetX : static_cast<float>(gc->OffsetX);
        const float oy = smoothCam ? gc->FloatOffsetY : static_cast<float>(gc->OffsetY);
        const float oz = smoothCam ? gc->FloatOffsetZ : static_cast<float>(gc->OffsetZ);
        constexpr float kEps = 1e-4f;
        if (ox > kEps && std::fabs(oy) <= kEps) // Northeast
        {
            dx++;
        }
        else if (ox > kEps && oy > kEps) // East
        {
            priorityZ += (oz > 0.0f) ? oz : 0.0f;
            dx++;
        }
        else if (std::fabs(ox) <= kEps && oy > kEps) // Southeast
        {
            dx++;
            dy++;
        }
        else if (ox < -kEps && oy > kEps) // South
        {
            priorityZ += (oz > 0.0f) ? oz : 0.0f;
            dy++;
        }
        else if (ox < -kEps && std::fabs(oy) <= kEps) // Southwest
        {
            dy++;
        }
    }
    else if (obj->RenderType == ROT_EFFECT)
    {
        // moving spell effects keep screen-space offsets like
        // walkers. only EF_MOVING effects are
        // actually CGameEffectMoving - plain effects would be an
        // out-of-bounds read of the Offset fields
        if (((CGameEffect *)obj)->EffectType == EF_MOVING)
        {
            CGameEffectMoving *fx = (CGameEffectMoving *)obj;
            const int ox = fx->OffsetX;
            const int oy = fx->OffsetY;
            if (ox > 0 && oy == 0) // Northeast
            {
                dx++;
            }
            else if (ox > 0 && oy > 0) // East
            {
                priorityZ += (fx->OffsetZ > 0) ? fx->OffsetZ : 0;
                dx++;
            }
            else if (ox == 0 && oy > 0) // Southeast
            {
                dx++;
                dy++;
            }
            else if (ox < 0 && oy > 0) // South
            {
                priorityZ += (fx->OffsetZ > 0) ? fx->OffsetZ : 0;
                dy++;
            }
            else if (ox < 0 && oy == 0) // Southwest
            {
                dy++;
            }
        }
    }

    if (outPriorityZ != nullptr)
    {
        *outPriorityZ = priorityZ;
    }
    return (float(dx + dy) - worldDepthRef) + (127.0f + priorityZ) * 0.01f;
}

static std::vector<int> s_hd2dLandIndices;
static std::vector<int> s_hd2dFlatFloorIndices;
static std::vector<int> s_hd2dUprightIndices;
static bool s_hd2dDeferredStaticCasters = false;

static inline bool HasNearbyWaterTileForReflection(int16_t cx, int16_t cy)
{
    for (int dy = 0; dy <= 3; ++dy)
    {
        for (int dx = -1; dx <= 3; ++dx)
        {
            if (HD2DWater_HasTileAt(int16_t(int(cx) + dx), int16_t(int(cy) + dy)))
            {
                return true;
            }
        }
    }
    return false;
}

} // namespace

void CGameScreen::RunHD2DPrePass()
{
    HD2DPassHost_ClearFrameData();
    HD2DWater_Init();
    HD2DTelegraphs_Init();
    HD2DLighting_Init();
    HD2DTelegraphs_Tick(g_Ticks);
    m_LightCount = 0;
    m_LightPrePassDone = false;

    const bool hd2dActive = HD2DPassHost_IsActive();
    const bool collectLights = UseLight || hd2dActive;
    s_hd2dDeferredStaticCasters = false;
#if defined(XUO_SDL_GPU)
    s_hd2dDeferredStaticCasters = HD2DGpuPipelines_IsTierBDioramaWorldActive();
#endif

    if (hd2dActive)
    {
        HD2DLightingContext lightCtx;
        lightCtx.viewportX = g_RenderBounds.GameWindowPosX;
        lightCtx.viewportY = g_RenderBounds.GameWindowPosY;
        lightCtx.viewportWidth = g_RenderBounds.GameWindowWidth;
        lightCtx.viewportHeight = g_RenderBounds.GameWindowHeight;
        lightCtx.sceneScale = float(g_GlobalScale);
        lightCtx.visualPreset = HD2DPassHost_GetVisualPreset();
        lightCtx.lightLevel = g_LightLevel;
        lightCtx.personalLightLevel = g_PersonalLightLevel;
        lightCtx.mapIndex = g_CurrentMap;
        lightCtx.darkNights = g_ConfigManager.DarkNights;
        lightCtx.ticksMs = g_Ticks;
        lightCtx.playerX = g_RenderBounds.PlayerX;
        lightCtx.playerY = g_RenderBounds.PlayerY;
        lightCtx.windowDrawOffsetX = g_RenderBounds.WindowDrawOffsetX;
        lightCtx.windowDrawOffsetY = g_RenderBounds.WindowDrawOffsetY;
        HD2DLighting_BeginFrame(lightCtx);
    }

    // Single-pass classification of m_RenderList into land, flat-floor, and upright lists
    // eliminates 3 redundant full scans and repeated LandObjectPtr/IsPass1aFlatStaticObject checks.
    s_hd2dLandIndices.clear();
    s_hd2dFlatFloorIndices.clear();
    s_hd2dUprightIndices.clear();
    const bool smoothCam = IsSmoothCameraEnabled();

    for (int i = 0; i < m_RenderListCount; i++)
    {
        CRenderWorldObject *obj = m_RenderList[i].Object;
        if (obj == nullptr)
        {
            continue;
        }
        if (obj->LandObjectPtr() != nullptr)
        {
            s_hd2dLandIndices.push_back(i);
            continue;
        }

        const bool isFlatStatic = IsPass1aFlatStaticObject(obj);
        if (isFlatStatic)
        {
            s_hd2dFlatFloorIndices.push_back(i);
        }
        else
        {
            s_hd2dUprightIndices.push_back(i);
        }

        if (obj->IsGameObject())
        {
            CGameObject *go = (CGameObject *)obj;
            if (go->NPC)
            {
                CGameCharacter *gc = go->GameCharacterPtr();
                if (gc != nullptr)
                {
                    const float mox = smoothCam ? gc->FloatOffsetX : static_cast<float>(gc->OffsetX);
                    const float moy = smoothCam ? gc->FloatOffsetY : static_cast<float>(gc->OffsetY);
                    const float moz = smoothCam ? gc->FloatOffsetZ : static_cast<float>(gc->OffsetZ);
                    HD2DShadowCaster caster = {};
                    caster.worldX = float(gc->GetX()) + (mox + moy) / 44.0f;
                    caster.worldY = float(gc->GetY()) + (moy - mox) / 44.0f;
                    caster.worldZ = float(gc->GetZ()) + moz * 0.25f;
                    caster.halfWidth =
                        (gc->m_FrameInfo.Width > 0) ? (float(gc->m_FrameInfo.Width) * 0.5f) : 14.0f;
                    caster.height = (gc->m_FrameInfo.Height > 0)
                                        ? float(gc->m_FrameInfo.Height)
                                        : float(DEFAULT_CHARACTER_HEIGHT * 4);
                    caster.spriteId = uint32_t(gc->GetGraphicForAnimation());
                    caster.kind = HD2DShadowCasterKind_Mobile;
                    HD2DPassHost_AddShadowCaster(caster);

                    if (collectLights && gc->IsHuman())
                    {
                        int lightOffset = 20;
                        if (gc->FindLayer(OL_MOUNT) != nullptr && !gc->IsDrivingBoat())
                        {
                            lightOffset += 20;
                        }
                        const int drawX = gc->DrawX + gc->OffsetX;
                        const int drawY = gc->DrawY + gc->OffsetY - gc->OffsetZ;
                        for (CGameItem *eq : gc->m_DrawLayeredObjects)
                        {
                            if (eq != nullptr && eq->IsLightSource())
                            {
                                AddLight(gc, eq, drawX, drawY - lightOffset);
                            }
                        }
                    }
                }
            }
            else
            {
                CGameItem *item = (CGameItem *)go;
                if (item->Container == 0xFFFFFFFF)
                {
                    if (collectLights)
                    {
                        if (item->MultiBody)
                        {
                            if (item->MultiTileGraphic != 0u && item->IsLightSource())
                            {
                                AddLight(item, item, item->DrawX, item->DrawY);
                            }
                        }
                        else if (!item->IsCorpse() && item->IsLightSource())
                        {
                            AddLight(item, item, item->DrawX, item->DrawY);
                        }
                    }

                    if (!item->IsCorpse() && !isFlatStatic &&
                        item->GetStaticData() != nullptr &&
                        (item->GetStaticHeight() > 0 || item->IsWall() || item->IsFoliage()))
                    {
                        const uint16_t gfx =
                            item->MultiBody ? item->MultiTileGraphic : item->Graphic;
                        if (!(item->MultiBody && gfx == 0u))
                        {
                            const CSize dims = g_Game.GetStaticArtDimension(gfx);
                            HD2DShadowCaster caster = {};
                            caster.worldX = float(item->GetX());
                            caster.worldY = float(item->GetY());
                            caster.worldZ = float(item->GetZ());
                            caster.halfWidth = (dims.Width > 0) ? (float(dims.Width) * 0.5f) : 12.0f;
                            caster.height = (dims.Height > 0)
                                                ? float(dims.Height)
                                                : float(item->GetStaticHeight() * 4);
                            caster.spriteId = uint32_t(gfx);
                            caster.kind = HD2DShadowCasterKind_Item;
                            HD2DPassHost_AddShadowCaster(caster);
                        }
                    }
                }
            }
        }
        else if (CRenderStaticObject *rso = obj->StaticGroupObjectPtr())
        {
            if (rso->GetStaticData() == nullptr)
            {
                continue;
            }

            if (collectLights && rso->IsLightSource())
            {
                AddLight(rso, rso, rso->DrawX, rso->DrawY);
            }

            // In Tier B Diorama, 3D shadow maps handle all static/foliage shadows; Pass 1b
            // only uses static/foliage casters for shoreline water reflections (added lazily
            // right before Pass 1b only when water tiles are actually on screen).
            if (!s_hd2dDeferredStaticCasters && !isFlatStatic &&
                obj->m_DrawTextureColor[3] != 0 &&
                !(g_NoDrawRoof && rso->IsRoof()) &&
                (rso->GetStaticHeight() > 0 || rso->IsWall() || rso->IsFoliage()))
            {
                const CSize dims = g_Game.GetStaticArtDimension(rso->RenderGraphic);
                HD2DShadowCaster caster = {};
                caster.worldX = float(rso->GetX());
                caster.worldY = float(rso->GetY());
                caster.worldZ = float(rso->GetZ());
                caster.halfWidth = (dims.Width > 0) ? (float(dims.Width) * 0.5f) : 16.0f;
                caster.height = (dims.Height > 0)
                                    ? float(dims.Height)
                                    : float(rso->GetStaticHeight() * 4);
                caster.spriteId = uint32_t(rso->RenderGraphic);
                caster.kind = rso->IsFoliage() ? HD2DShadowCasterKind_TreeFoliage
                                               : HD2DShadowCasterKind_Static;
                HD2DPassHost_AddShadowCaster(caster);
            }
        }
    }

    m_LightPrePassDone = true;
}

void CGameScreen::CollectCharacterHitsBar(CRenderWorldObject *obj, int x, int y)
{
    if ((g_ConfigManager.GetDrawStatusState() != 0u) && obj->IsGameObject() &&
        ((CGameObject *)obj)->NPC && !((CGameCharacter *)obj)->IsDead())
    {
        CGameCharacter *gc = (CGameCharacter *)obj;
        if (g_ConfigManager.DrawStatusForHumanoids && !gc->IsHuman())
        {
            return;
        }

        uint16_t color = g_ConfigManager.GetColorByNotoriety(gc->Notoriety);
        uint16_t healthColor = 90;
        int width = gc->MaxHits;
        if (width > 0)
        {
            width = (gc->Hits * 100) / width;
            if (width > 100)
            {
                width = 100;
            }

            if (width < 1)
            {
                width = 0;
            }
        }
        else
        {
            return;
        }

        if (g_ConfigManager.DrawStatusConditionState == DCSCS_ALWAYS ||
            (g_ConfigManager.DrawStatusConditionState == DCSCS_NOT_MAX &&
             gc->Hits != gc->MaxHits) ||
            (g_ConfigManager.DrawStatusConditionState == DCSCS_LOWER &&
             width < g_ConfigManager.DrawStatusConditionValue))
        {
            x += gc->OffsetX;
            y += gc->OffsetY - gc->OffsetZ;

            if (g_ConfigManager.GetDrawStatusState() == DCSS_ABOVE)
            {
                const AnimationState anim = { gc->GetGraphicForAnimation(), 0, 0 };
                const auto dims = g_AnimationManager.GetAnimationDimensions(
                    gc->AnimIndex, anim, gc->IsMounted(), gc->IsCorpse());
                y -= (dims.Height + dims.CenterY) + 24;
                gc->UpdateHitsTexture(width);
                x -= (gc->m_HitsTexture.Width / 2) - 3;
            }
            else
            {
                x -= 20;
                if (g_ConfigManager.GetDrawStatusState() == DCSS_UNDER)
                {
                    if (g_TargetGump.TargetedCharacter == obj)
                    {
                        return;
                    }
                    if (g_AttackTargetGump.TargetedCharacter == obj)
                    {
                        return;
                    }
                    if (g_NewTargetSystem.TargetedCharacter == obj)
                    {
                        return;
                    }
                    width = (34 * width) / 100;
                    if (gc->IsPoisoned())
                    {
                        healthColor = 63; // Character status line (green)
                    }
                    else if (gc->YellowHits())
                    {
                        healthColor = 53; // Character status line (yellow)
                    }
                }
            }

            const bool smoothCam = IsSmoothCameraEnabled();
            const float subX =
                smoothCam ? (gc->FloatOffsetX - static_cast<float>(gc->OffsetX)) : 0.0f;
            const float subY =
                smoothCam ? ((gc->FloatOffsetY - gc->FloatOffsetZ) -
                             static_cast<float>(gc->OffsetY - gc->OffsetZ))
                          : 0.0f;
            m_HitsStack.push_back(
                { x, y, color, width, healthColor, &gc->m_HitsTexture, subX, subY });
        }
    }
}

void CGameScreen::DrawGameWindowHD2D(const HD2DFrameDesc &frameDesc)
{
    const int playerZPlus5 = g_RenderBounds.PlayerZ + 5;
    RenderAdd_SetColor(
        g_renderCmdList, SetColorCmd{ { g_DrawColor, g_DrawColor, g_DrawColor, 1.0f } });

    if (g_ConfigManager.UseCircleTrans)
    {
        if (g_CircleOfTransparency.Create(g_ConfigManager.CircleTransRadius))
        {
            // Keep g_CircleOfTransparency.X/Y in window coordinates for SelectObject()
            // hit-testing; Scene FBO state->viewport.left/top matches window coords while
            // uViewport = (0, 0), so RenderState_SetCircleTrans maps directly to FBO pixels.
            int drawX = g_RenderBounds.GameWindowCenterX + g_Player->OffsetX;
            int drawY = g_RenderBounds.GameWindowCenterY + g_Player->OffsetY -
                        (g_RenderBounds.PlayerZ * 4 + g_Player->OffsetZ);
            g_CircleOfTransparency.Draw(drawX, drawY);
        }
#if defined(USE_GL3) || defined(USE_GLES)
        else
        {
            RenderAdd_SetCircleTrans(g_renderCmdList, SetCircleTransCmd{});
        }
#endif
    }
#if defined(USE_GL3) || defined(USE_GLES)
    else
    {
        RenderAdd_SetCircleTrans(g_renderCmdList, SetCircleTransCmd{});
    }
#endif

    SCOPED_GL_DEBUG_MARKER_LABEL("GameScreen_HD2D");
    m_HitsStack.clear();

    // Pre-Pass: hoist AddLight & HD2DShadowCaster extraction ahead of Pass 1b.
    RunHD2DPrePass();

    RenderAdd_SetDepth(g_renderCmdList, DepthStateCmd{ DepthFunc::DepthFunc_LessOrEqual });
    RenderAdd_SetDepthMask(g_renderCmdList, DepthMaskCmd{ true });
    RenderAdd_ClearRT(g_renderCmdList, ClearRTCmd{ ClearRT::ClearRT_Depth });

    const float worldDepthRef = frameDesc.worldDepthRef;
    float camOffX = 0.0f;
    float camOffY = 0.0f;
    const bool hasSmoothFrac =
        ComputeWorldCameraOffset(m_SmoothCamFracX, m_SmoothCamFracY, camOffX, camOffY);

    bool suppress2DTerrainAndWalls = false;
    bool tierBActive = false;
#if defined(XUO_SDL_GPU)
    if (HD2DGpuPipelines_ShouldCollectDioramaChunks())
    {
        SyncDioramaWorldChunks(GetMaxDrawZ(), camOffX, camOffY, worldDepthRef);
    }
    tierBActive = HD2DGpuPipelines_IsTierBDioramaWorldActive();
    suppress2DTerrainAndWalls = HD2DGpuPipelines_ShouldSuppress2DTerrainAndWalls();
#endif

    if (hasSmoothFrac)
    {
        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { camOffX, camOffY, 0.0f } });
    }

    // Pass 1a-land: all CLandObject ground tiles (partitioned in RunHD2DPrePass) + surface recording.
    for (size_t li = 0u; li < s_hd2dLandIndices.size(); ++li)
    {
        RENDER_OBJECT_DATA &rod = m_RenderList[s_hd2dLandIndices[li]];
        CRenderWorldObject *obj = rod.Object;
        CLandObject *land = obj->LandObjectPtr();

        g_OutOfRangeColor = rod.GrayColor;
        g_UseCircleTrans = (g_ConfigManager.UseCircleTrans && obj->TranparentTest(playerZPlus5));

        const int x = obj->DrawX;
        const int y = obj->DrawY;
        float priorityZ = 0.0f;
        const float depthKey = ComputeWorldObjectDepthKey(obj, worldDepthRef, &priorityZ);
        if (!suppress2DTerrainAndWalls)
        {
            g_WorldObjectDepth = depthKey;
            obj->Draw(x, y);
            g_WorldObjectDepth = 0.0f;
        }

        if (land->GetZ() <= g_MaxGroundZ)
        {
            float corners[4];
            if (land->IsStretched)
            {
                const float baseY = float(y + (land->GetZ() * 4));
                corners[0] = (baseY - 22.0f) - float(land->m_Rect.x); // Top (North)
                corners[1] = baseY - float(land->m_Rect.y);           // Left (West)
                corners[2] = baseY - float(land->m_Rect.h);           // Right (East)
                corners[3] = (baseY + 22.0f) - float(land->m_Rect.w); // Bottom (South)
            }
            else
            {
                corners[0] = float(y - 22);
                corners[1] = float(y);
                corners[2] = float(y);
                corners[3] = float(y + 22);
            }
            const int8_t surfZ = int8_t(land->IsStretched ? land->AverageZ : land->GetZ());
            if (suppress2DTerrainAndWalls && land->OriginalGraphic < g_Data.m_Land.size() &&
                ::IsWet(g_Data.m_Land[land->OriginalGraphic].Flags))
            {
                // Preserve wet-land Pass 1b water recording when 2D land->Draw() is suppressed.
                HD2DWater_RecordTile(
                    int16_t(land->GetX()),
                    int16_t(land->GetY()),
                    surfZ,
                    priorityZ,
                    depthKey,
                    float(x),
                    corners,
                    land->IsStretched,
                    false);
            }
            HD2DPassHost_RecordPass1aSurface(
                int16_t(land->GetX()), int16_t(land->GetY()), surfZ, priorityZ, corners);
        }
    }

    // Pass 1a-floor: flat floor statics/decals (partitioned in RunHD2DPrePass) + surface recording.
    for (size_t fi = 0u; fi < s_hd2dFlatFloorIndices.size(); ++fi)
    {
        RENDER_OBJECT_DATA &rod = m_RenderList[s_hd2dFlatFloorIndices[fi]];
        CRenderWorldObject *obj = rod.Object;

        g_OutOfRangeColor = rod.GrayColor;
        g_UseCircleTrans = (g_ConfigManager.UseCircleTrans && obj->TranparentTest(playerZPlus5));

        const int x = obj->DrawX;
        const int y = obj->DrawY;
        float priorityZ = 0.0f;
        const float depthKey = ComputeWorldObjectDepthKey(obj, worldDepthRef, &priorityZ);
        if (!suppress2DTerrainAndWalls)
        {
            g_WorldObjectDepth = depthKey;
            obj->Draw(x, y);
            g_WorldObjectDepth = 0.0f;
        }

        const float flatCorners[4] = { float(y - 22), float(y), float(y), float(y + 22) };
        if (obj->IsGameObject())
        {
            CRenderStaticObject *wetRso = obj->StaticGroupObjectPtr();
            if (wetRso != nullptr && wetRso->GetStaticData() != nullptr &&
                obj->m_DrawTextureColor[3] != 0 && wetRso->IsWet() &&
                HD2DWater_IsWetStaticFlags(
                    wetRso->GetStaticData()->Flags, wetRso->GetStaticHeight()))
            {
                const float water1aDepth =
                    (float(obj->GetX() + obj->GetY()) - worldDepthRef) +
                    (127.0f + priorityZ) * 0.01f;
                HD2DWater_RecordTile(
                    int16_t(obj->GetX()),
                    int16_t(obj->GetY()),
                    int8_t(obj->GetZ()),
                    priorityZ,
                    water1aDepth,
                    float(x),
                    flatCorners,
                    false,
                    true);
            }
        }
        HD2DPassHost_RecordPass1aSurface(
            int16_t(obj->GetX()),
            int16_t(obj->GetY()),
            int8_t(obj->GetZ()),
            priorityZ,
            flatCorners);
    }

#if defined(XUO_SDL_GPU)
    // If Tier B deferred static/foliage shadow casters in RunHD2DPrePass(), add only those
    // actually adjacent to visible water tiles for Pass 1b shoreline reflections (or all if
    // Tier B became inactive mid-frame).
    if (s_hd2dDeferredStaticCasters)
    {
        const bool needWaterOnly = tierBActive;
        const bool wantShorelineReflections =
            (!needWaterOnly) ||
            (HD2DWater_GetTileCount() > 0u && HD2DWater_AreReflectionsEnabled());
        if (wantShorelineReflections)
        {
            for (size_t ui = 0u; ui < s_hd2dUprightIndices.size(); ++ui)
            {
                CRenderWorldObject *obj = m_RenderList[s_hd2dUprightIndices[ui]].Object;
                if (obj == nullptr || obj->IsGameObject())
                {
                    continue;
                }
                CRenderStaticObject *rso = obj->StaticGroupObjectPtr();
                if (rso == nullptr || rso->GetStaticData() == nullptr ||
                    obj->m_DrawTextureColor[3] == 0 || (g_NoDrawRoof && rso->IsRoof()) ||
                    !(rso->GetStaticHeight() > 0 || rso->IsWall() || rso->IsFoliage()))
                {
                    continue;
                }
                if (needWaterOnly &&
                    !HasNearbyWaterTileForReflection(int16_t(rso->GetX()), int16_t(rso->GetY())))
                {
                    continue;
                }
                const CSize dims = g_Game.GetStaticArtDimension(rso->RenderGraphic);
                HD2DShadowCaster caster = {};
                caster.worldX = float(rso->GetX());
                caster.worldY = float(rso->GetY());
                caster.worldZ = float(rso->GetZ());
                caster.halfWidth = (dims.Width > 0) ? (float(dims.Width) * 0.5f) : 16.0f;
                caster.height = (dims.Height > 0)
                                    ? float(dims.Height)
                                    : float(rso->GetStaticHeight() * 4);
                caster.spriteId = uint32_t(rso->RenderGraphic);
                caster.kind = rso->IsFoliage() ? HD2DShadowCasterKind_TreeFoliage
                                               : HD2DShadowCasterKind_Static;
                HD2DPassHost_AddShadowCaster(caster);
            }
        }
    }
#endif

    // Pass 1b: Ground overlays (telegraphs, stencil directional shadows & contact AO).
    // HD2DShadows and HD2DWater read state.projection directly without modelTranslation, so
    // fold (m_SmoothCamFracX, m_SmoothCamFracY) into state.projection via P * T(fracX, fracY, 0)
    // for Pass 1b and restore the exact unshifted ortho matrix immediately afterward.
    if (hasSmoothFrac)
    {
        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { -camOffX, -camOffY, 0.0f } });
        s_pass1bCamFrac.fracX = camOffX;
        s_pass1bCamFrac.fracY = camOffY;
        CustomPassCmd pass1bShiftCmd;
        pass1bShiftCmd.callback = &ApplyPass1bSmoothProjectionCallback;
        pass1bShiftCmd.userData = &s_pass1bCamFrac;
        pass1bShiftCmd.label = "MOD018_Pass1bCamFrac";
        pass1bShiftCmd.invalidateState = false;
        RenderAdd_CustomPass(g_renderCmdList, pass1bShiftCmd);
    }
    HD2DPassHost_RunPass1b();
    if (hasSmoothFrac)
    {
        HD2DPassHost_RestoreWorldViewParams(frameDesc.cameraNearZ, frameDesc.cameraFarZ);
        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { camOffX, camOffY, 0.0f } });
    }

    // Pass 1c: Upright statics, walls, roofs, bridges, foliage, mobiles, and translucent FX.
    for (size_t ui = 0u; ui < s_hd2dUprightIndices.size(); ++ui)
    {
        RENDER_OBJECT_DATA &rod = m_RenderList[s_hd2dUprightIndices[ui]];
        CRenderWorldObject *obj = rod.Object;

        if (suppress2DTerrainAndWalls && !obj->IsGameObject())
        {
            CRenderStaticObject *rso = obj->StaticGroupObjectPtr();
            if (rso != nullptr && (rso->IsWall() || rso->IsRoof()) && !rso->IsDoor() &&
                !rso->IsFoliage())
            {
                continue;
            }
        }

        g_OutOfRangeColor = rod.GrayColor;
        g_UseCircleTrans = (g_ConfigManager.UseCircleTrans && obj->TranparentTest(playerZPlus5));

        const int x = obj->DrawX;
        const int y = obj->DrawY;
        float depthKey = ComputeWorldObjectDepthKey(obj, worldDepthRef, nullptr);
#if defined(XUO_SDL_GPU)
        if (tierBActive && obj->IsGameObject() && ((CGameObject *)obj)->NPC)
        {
            float localSlopeZ = 0.0f;
            bool adjacentSEWall = false;
            QueryLocalTerrainSlopeAndSEWall(
                obj->GetX(), obj->GetY(), int(obj->GetZ()), localSlopeZ, adjacentSEWall);
            const DioramaFootPlaneBiasResult rsk12 =
                DioramaWorldMesh_ComputeUprightSpriteFootPlaneBias(
                    obj->GetX(),
                    obj->GetY(),
                    float(obj->GetZ()),
                    localSlopeZ,
                    adjacentSEWall,
                    worldDepthRef);
            depthKey += (rsk12.finalDepthKey - rsk12.baseDepthKey);
        }
#endif
        g_WorldObjectDepth = depthKey;
        obj->Draw(x, y);
        g_WorldObjectDepth = 0.0f;

        CollectCharacterHitsBar(obj, x, y);
    }

    if (hasSmoothFrac)
    {
        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { -camOffX, -camOffY, 0.0f } });
    }

    RenderAdd_DisableDepth(g_renderCmdList);
    // NOTE: m_ObjectHandlesList is intentionally hoisted out of the HDR Scene FBO
    // and drawn in DrawHoistedWorldUI() after HD2DPassHost_EndWorldAndComposite().
}

void CGameScreen::DrawHoistedWorldUI(bool isGhost, uint32_t deathScreenTimer)
{
    SCOPED_GL_DEBUG_MARKER_LABEL("Hoisted-World-UI");

    const bool smoothCam = IsSmoothCameraEnabled();
    float camOffX = 0.0f;
    float camOffY = 0.0f;
    const bool hasSmoothFrac =
        ComputeWorldCameraOffset(m_SmoothCamFracX, m_SmoothCamFracY, camOffX, camOffY);

    if (hasSmoothFrac)
    {
        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { camOffX, camOffY, 0.0f } });
    }

    for (int i = 0; i < m_ObjectHandlesCount; i++)
    {
        DrawObjectHandleWithSubPixel(m_ObjectHandlesList[i], smoothCam);
    }

    if (deathScreenTimer == 0u)
    {
        if (!isGhost)
        {
            SCOPED_GL_DEBUG_MARKER_LABEL("Colorizer");
            g_ColorizerShader.Enable();
            DrawTargetGumpWithSubPixel(g_NewTargetSystem, smoothCam);
            DrawTargetGumpWithSubPixel(g_TargetGump, smoothCam);
            DrawTargetGumpWithSubPixel(g_AttackTargetGump, smoothCam);
            g_ColorizerShader.Disable();
        }

        if (hasSmoothFrac)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList,
                SetModelViewTranslationCmd{ { -camOffX, -camOffY, 0.0f } });
        }

        DrawGameWindowText(true);
        DrawSmoothMonitorEffect();
    }
    else
    {
        if (hasSmoothFrac)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList,
                SetModelViewTranslationCmd{ { -camOffX, -camOffY, 0.0f } });
        }
        RenderAdd_DrawUntexturedQuad(
            g_renderCmdList,
            DrawUntexturedQuadCmd{ g_RenderBounds.GameWindowPosX,
                                   g_RenderBounds.GameWindowPosY,
                                   uint32_t(g_RenderBounds.GameWindowWidth),
                                   uint32_t(g_RenderBounds.GameWindowHeight),
                                   g_ColorBlack });

        g_FontManager.DrawA(
            3,
            "You are dead.",
            0,
            g_RenderBounds.GameWindowPosX + (g_RenderBounds.GameWindowWidth / 2) - 50,
            g_RenderBounds.GameWindowPosY + (g_RenderBounds.GameWindowHeight / 2) - 20);
    }
}

void CGameScreen::DrawGameWindow(bool render)
{
    const int playerZPlus5 = g_RenderBounds.PlayerZ + 5;
    if (render)
    {
        RenderAdd_SetColor(
            g_renderCmdList, SetColorCmd{ { g_DrawColor, g_DrawColor, g_DrawColor, 1.0f } });
        if (g_ConfigManager.UseCircleTrans)
        {
            if (g_CircleOfTransparency.Create(g_ConfigManager.CircleTransRadius))
            {
                int drawX = g_RenderBounds.GameWindowCenterX + g_Player->OffsetX;
                int drawY = g_RenderBounds.GameWindowCenterY + g_Player->OffsetY -
                            (g_RenderBounds.PlayerZ * 4 + g_Player->OffsetZ);
                g_CircleOfTransparency.Draw(drawX, drawY);
            }
#if defined(USE_GL3) || defined(USE_GLES)
            else
            {
                RenderAdd_SetCircleTrans(g_renderCmdList, SetCircleTransCmd{});
            }
#endif
        }
#if defined(USE_GL3) || defined(USE_GLES)
        else
        {
            RenderAdd_SetCircleTrans(g_renderCmdList, SetCircleTransCmd{});
        }
#endif
        SCOPED_GL_DEBUG_MARKER_LABEL("GameScreen");
        m_HitsStack.clear();
        // world pass: LEQUAL depth with a per-vertex isometric depth key
        // ((x+y) tile distance from the player + a small z term, closer =
        // smaller) resolves overlaps between land and tall statics while the
        // land-first batch merging stays valid
        // explicit func: EnableDepthState only calls glEnable, and GL's
        // glDepthFunc default is LESS - equal depths (clothing over the body
        // quads drawn just before) would fail the test
        RenderAdd_SetDepth(
            g_renderCmdList, DepthStateCmd{ DepthFunc::DepthFunc_LessOrEqual });
        // the depth buffer was cleared with the frame, but overlays drawn
        // before this point (death screen) may have written stale values
        RenderAdd_ClearRT(g_renderCmdList, ClearRTCmd{ ClearRT::ClearRT_Depth });
        const float worldDepthRef =
            (g_Player != nullptr) ? float(g_Player->GetX() + g_Player->GetY()) : 0.0f;
        const bool smoothCam = IsSmoothCameraEnabled();
        float camOffX = 0.0f;
        float camOffY = 0.0f;
        const bool hasSmoothFrac =
            ComputeWorldCameraOffset(m_SmoothCamFracX, m_SmoothCamFracY, camOffX, camOffY);
        if (hasSmoothFrac)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList,
                SetModelViewTranslationCmd{ { camOffX, camOffY, 0.0f } });
        }
        // two passes: all ground tiles first (the depth buffer keeps the
        // ground-under-objects order, and contiguous land tiles merge into a
        // few draw calls), then statics/characters in the original isometric
        // order
        for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < m_RenderListCount; i++)
        {
            RENDER_OBJECT_DATA &rod = m_RenderList[i];
            CRenderWorldObject *obj = rod.Object;
            if (obj != nullptr)
            {
                const bool isLand = (obj->LandObjectPtr() != nullptr);
                if ((pass == 0) != isLand)
                {
                    continue;
                }
                g_OutOfRangeColor = rod.GrayColor;
                g_UseCircleTrans =
                    (g_ConfigManager.UseCircleTrans && obj->TranparentTest(playerZPlus5));

                int x = obj->DrawX;
                int y = obj->DrawY;
                // depth key: a bigger key is closer to the camera, and the
                // ortho projection inverts z, so closer objects land at
                // smaller window-z and win under LEQUAL; the tile-sum
                // dominates across diagonals, the priority term orders
                // objects within the same diagonal
                int dx = obj->GetX();
                int dy = obj->GetY();
                float priorityZ = float(obj->PriorityZ);
                // moving objects count towards their destination diagonal so
                // the tiles stepped into do not cover the feet mid-step
                if (obj->IsGameObject() && ((CGameObject *)obj)->NPC)
                {
                    CGameCharacter *gc = (CGameCharacter *)obj;
                    const float ox = smoothCam ? gc->FloatOffsetX : static_cast<float>(gc->OffsetX);
                    const float oy = smoothCam ? gc->FloatOffsetY : static_cast<float>(gc->OffsetY);
                    const float oz = smoothCam ? gc->FloatOffsetZ : static_cast<float>(gc->OffsetZ);
                    constexpr float kEps = 1e-4f;
                    if (ox > kEps && std::fabs(oy) <= kEps) // Northeast
                    {
                        dx++;
                    }
                    else if (ox > kEps && oy > kEps) // East
                    {
                        priorityZ += (oz > 0.0f) ? oz : 0.0f;
                        dx++;
                    }
                    else if (std::fabs(ox) <= kEps && oy > kEps) // Southeast
                    {
                        dx++;
                        dy++;
                    }
                    else if (ox < -kEps && oy > kEps) // South
                    {
                        priorityZ += (oz > 0.0f) ? oz : 0.0f;
                        dy++;
                    }
                    else if (ox < -kEps && std::fabs(oy) <= kEps) // Southwest
                    {
                        dy++;
                    }
                }
                else if (obj->RenderType == ROT_EFFECT)
                {
                    // moving spell effects keep screen-space offsets like
                    // walkers. only EF_MOVING effects are
                    // actually CGameEffectMoving - plain effects would be an
                    // out-of-bounds read of the Offset fields
                    if (((CGameEffect *)obj)->EffectType == EF_MOVING)
                    {
                        CGameEffectMoving *fx = (CGameEffectMoving *)obj;
                        const int ox = fx->OffsetX;
                        const int oy = fx->OffsetY;
                        if (ox > 0 && oy == 0) // Northeast
                        {
                            dx++;
                        }
                        else if (ox > 0 && oy > 0) // East
                        {
                            priorityZ += (fx->OffsetZ > 0) ? fx->OffsetZ : 0;
                            dx++;
                        }
                        else if (ox == 0 && oy > 0) // Southeast
                        {
                            dx++;
                            dy++;
                        }
                        else if (ox < 0 && oy > 0) // South
                        {
                            priorityZ += (fx->OffsetZ > 0) ? fx->OffsetZ : 0;
                            dy++;
                        }
                        else if (ox < 0 && oy == 0) // Southwest
                        {
                            dy++;
                        }
                    }
                }
                g_WorldObjectDepth = (float(dx + dy) - worldDepthRef) +
                                     (127.0f + priorityZ) * 0.01f;
                obj->Draw(x, y);
                g_WorldObjectDepth = 0.0f;
                if (pass == 0)
                {
                    continue; // overlays (health bars) belong to the object pass
                }
                if ((g_ConfigManager.GetDrawStatusState() != 0u) && obj->IsGameObject() &&
                    ((CGameObject *)obj)->NPC && !((CGameCharacter *)obj)->IsDead())
                {
                    CGameCharacter *gc = (CGameCharacter *)obj;
                    if (g_ConfigManager.DrawStatusForHumanoids && !gc->IsHuman())
                    {
                        continue;
                    }

                    uint16_t color = g_ConfigManager.GetColorByNotoriety(gc->Notoriety);
                    uint16_t healthColor = 90;
                    int width = gc->MaxHits;
                    if (width > 0)
                    {
                        width = (gc->Hits * 100) / width;
                        if (width > 100)
                        {
                            width = 100;
                        }

                        if (width < 1)
                        {
                            width = 0;
                        }
                    }
                    else
                    {
                        continue;
                    }

                    if (g_ConfigManager.DrawStatusConditionState == DCSCS_ALWAYS ||
                        (g_ConfigManager.DrawStatusConditionState == DCSCS_NOT_MAX &&
                         gc->Hits != gc->MaxHits) ||
                        (g_ConfigManager.DrawStatusConditionState == DCSCS_LOWER &&
                         width < g_ConfigManager.DrawStatusConditionValue))
                    {
                        x += gc->OffsetX;
                        y += gc->OffsetY - gc->OffsetZ;

                        if (g_ConfigManager.GetDrawStatusState() == DCSS_ABOVE)
                        {
                            const AnimationState anim = { gc->GetGraphicForAnimation(), 0, 0 };
                            const auto dims = g_AnimationManager.GetAnimationDimensions(
                                gc->AnimIndex, anim, gc->IsMounted(), gc->IsCorpse());
                            y -= (dims.Height + dims.CenterY) + 24;
                            gc->UpdateHitsTexture(width);
                            x -= (gc->m_HitsTexture.Width / 2) - 3;
                        }
                        else
                        {
                            x -= 20;
                            if (g_ConfigManager.GetDrawStatusState() == DCSS_UNDER)
                            {
                                if (g_TargetGump.TargetedCharacter == obj)
                                {
                                    continue;
                                }
                                if (g_AttackTargetGump.TargetedCharacter == obj)
                                {
                                    continue;
                                }
                                if (g_NewTargetSystem.TargetedCharacter == obj)
                                {
                                    continue;
                                }
                                width = (34 * width) / 100;
                                if (gc->IsPoisoned())
                                {
                                    healthColor = 63; //Character status line (green)
                                }
                                else if (gc->YellowHits())
                                {
                                    healthColor = 53; //Character status line (green)
                                }
                            }
                        }

                        const float subX =
                            smoothCam ? (gc->FloatOffsetX - static_cast<float>(gc->OffsetX)) : 0.0f;
                        const float subY =
                            smoothCam ? ((gc->FloatOffsetY - gc->FloatOffsetZ) -
                                         static_cast<float>(gc->OffsetY - gc->OffsetZ))
                                      : 0.0f;
                        m_HitsStack.push_back(
                            { x, y, color, width, healthColor, &gc->m_HitsTexture, subX, subY });
                    }
                }
            }
        }

        RenderAdd_DisableDepth(g_renderCmdList);
        //UnuseShader();
        for (int i = 0; i < m_ObjectHandlesCount; i++)
        {
            DrawObjectHandleWithSubPixel(m_ObjectHandlesList[i], smoothCam);
        }

        if (hasSmoothFrac)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList,
                SetModelViewTranslationCmd{ { -camOffX, -camOffY, 0.0f } });
        }
    }
    else
    {
        const bool useCircleTrans =
            (g_ConfigManager.UseCircleTrans &&
             g_CircleOfTransparency.m_Sprite.Select(
                 g_CircleOfTransparency.X, g_CircleOfTransparency.Y));

        for (int i = 0; i < m_RenderListCount; i++)
        {
            CRenderWorldObject *obj = m_RenderList[i].Object;
            if (obj != nullptr)
            {
                g_UseCircleTrans = (useCircleTrans && obj->TranparentTest(playerZPlus5));
                obj->Select(obj->DrawX, obj->DrawY);
            }
        }

        for (int i = 0; i < m_ObjectHandlesCount; i++)
        {
            m_ObjectHandlesList[i]->SelectObjectHandlesTexture();
        }
    }
}

void CGameScreen::DrawGameWindowLight()
{
    SCOPED_GL_DEBUG_MARKER_LABEL("CGameScreen::DrawGameWindowLight");
    RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });

    const bool hd2dActive = HD2DPassHost_IsActive();
    if (hd2dActive && HD2DPassHost_RunLightPass())
    {
        return;
    }

    if (!UseLight)
    {
        return;
    }

    g_LightColorizerShader.Enable();

    if (/*g_LightBuffer.Ready() &&*/ g_LightBuffer.Use())
    {
        float newLightColor = ((32 - g_LightLevel + g_PersonalLightLevel) / 32.0f);

        if (!g_ConfigManager.DarkNights)
        {
            newLightColor += 0.2f;
        }

        RenderAdd_SetClearColor(
            g_renderCmdList,
            SetClearColorCmd{ { newLightColor, newLightColor, newLightColor, 1.f } });
        RenderAdd_ClearRT(g_renderCmdList, ClearRTCmd{ ClearRT::ClearRT_Color });
        RenderAdd_SetClearColor(g_renderCmdList, SetClearColorCmd{ g_ColorBlack });
        RenderAdd_SetBlend(
            g_renderCmdList,
            BlendStateCmd{ BlendFactor::BlendFactor_One, BlendFactor::BlendFactor_One });

        int offsetX = 0;
        int offsetY = 0;

        if (g_ConfigManager.GetUseScaling())
        {
            offsetX = g_RenderBounds.GameWindowPosX - g_RenderBounds.GameWindowScaledOffsetX;
            offsetY = g_RenderBounds.GameWindowPosY - g_RenderBounds.GameWindowScaledOffsetY;
        }

        float translateOffsetX = (float)offsetX;
        float translateOffsetY = (float)offsetY;

        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { translateOffsetX, translateOffsetY, 0.f } });

        for (int i = 0; i < m_LightCount; i++)
        {
            g_Game.DrawLight(m_Light[i]);
        }

        RenderAdd_SetModelViewTranslation(
            g_renderCmdList,
            SetModelViewTranslationCmd{ { -translateOffsetX, -translateOffsetY, 0.f } });

        g_LightColorizerShader.Disable();
        g_LightBuffer.Release();

        if (hd2dActive)
        {
            HD2DPassHost_RestoreWorldViewParams(-150, 150);
        }
        else
        {
            const auto windowSize = g_GameWindow.GetSize();
            auto viewParams = SetViewParamsCmd{ g_RenderBounds.GameWindowPosX,
                                                g_RenderBounds.GameWindowPosY,
                                                g_RenderBounds.GameWindowWidth,
                                                g_RenderBounds.GameWindowHeight,
                                                windowSize.Width,
                                                windowSize.Height,
                                                -150,
                                                150,
                                                float(g_GlobalScale) };

            RenderAdd_SetViewParams(g_renderCmdList, viewParams);
        }

        RenderAdd_SetBlend(
            g_renderCmdList,
            BlendStateCmd{ BlendFactor::BlendFactor_Zero, BlendFactor::BlendFactor_SrcColor });

        if (g_ConfigManager.GetUseScaling())
        {
            g_LightBuffer.Draw(
                g_RenderBounds.GameWindowScaledOffsetX, g_RenderBounds.GameWindowScaledOffsetY);
        }
        else
        {
            g_LightBuffer.Draw(g_RenderBounds.GameWindowPosX, g_RenderBounds.GameWindowPosY);
        }

        RenderAdd_DisableBlend(g_renderCmdList);
    }

    g_LightColorizerShader.Disable();
}

void CGameScreen::DrawGameWindowText(bool render)
{
    if (render)
    {
        const bool smoothCam = IsSmoothCameraEnabled();
        float camOffX = 0.0f;
        float camOffY = 0.0f;
        const bool hasSmoothFrac =
            ComputeWorldCameraOffset(m_SmoothCamFracX, m_SmoothCamFracY, camOffX, camOffY);
        if (hasSmoothFrac)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList,
                SetModelViewTranslationCmd{ { camOffX, camOffY, 0.0f } });
        }

        g_FontColorizerShader.Enable();
        g_WorldTextRenderer.WorldDraw();
        g_FontColorizerShader.Disable();

        if ((g_ConfigManager.GetDrawStatusState() != 0u) &&
            (static_cast<unsigned int>(!m_HitsStack.empty()) != 0u))
        {
            if (g_ConfigManager.GetDrawStatusState() == DCSS_ABOVE)
            {
                for (auto it = m_HitsStack.begin(); it != m_HitsStack.end(); ++it)
                {
                    const bool hasSub = smoothCam && (it->SubX != 0.0f || it->SubY != 0.0f);
                    if (hasSub)
                    {
                        RenderAdd_SetModelViewTranslation(
                            g_renderCmdList,
                            SetModelViewTranslationCmd{ { it->SubX, it->SubY, 0.0f } });
                    }
                    CTextSprite *texture = it->HitsTexture;
                    texture->Draw(it->X, it->Y);
                    if (hasSub)
                    {
                        RenderAdd_SetModelViewTranslation(
                            g_renderCmdList,
                            SetModelViewTranslationCmd{ { -it->SubX, -it->SubY, 0.0f } });
                    }
                }
            }
            else
            {
                g_ColorizerShader.Enable();
                for (int i = 0; i < 2; i++)
                {
                    for (auto it = m_HitsStack.begin(); it != m_HitsStack.end(); ++it)
                    {
                        const bool hasSub = smoothCam && (it->SubX != 0.0f || it->SubY != 0.0f);
                        if (hasSub)
                        {
                            RenderAdd_SetModelViewTranslation(
                                g_renderCmdList,
                                SetModelViewTranslationCmd{ { it->SubX, it->SubY, 0.0f } });
                        }
                        if (i == 0)
                        {
                            g_Game.DrawGump(0x1068, it->Color, it->X, it->Y);
                        }
                        else if (it->Width != 0)
                        {
                            g_Game.DrawGump(0x1069, it->HealthColor, it->X, it->Y, it->Width, 0);
                        }
                        if (hasSub)
                        {
                            RenderAdd_SetModelViewTranslation(
                                g_renderCmdList,
                                SetModelViewTranslationCmd{ { -it->SubX, -it->SubY, 0.0f } });
                        }
                    }
                }
                g_ColorizerShader.Disable();
            }
        }

        for (CGameObject *obj = (CGameObject *)g_World->m_Items; obj != nullptr; obj = (CGameObject *)obj->m_Next)
        {
            if (obj->NPC)
            {
                CGameCharacter *gc = obj->GameCharacterPtr();
                CTextContainer &textContainer = gc->m_DamageTextControl;
                if (textContainer.Empty())
                {
                    continue;
                }

                float dmgSubX = 0.0f;
                float dmgSubY = 0.0f;
                bool hasDmgSub = false;
                if (smoothCam)
                {
                    dmgSubX = gc->FloatOffsetX - static_cast<float>(gc->OffsetX);
                    dmgSubY = (gc->FloatOffsetY - gc->FloatOffsetZ) -
                              static_cast<float>(gc->OffsetY - gc->OffsetZ);
                    if (dmgSubX != 0.0f || dmgSubY != 0.0f)
                    {
                        RenderAdd_SetModelViewTranslation(
                            g_renderCmdList,
                            SetModelViewTranslationCmd{ { dmgSubX, dmgSubY, 0.0f } });
                        hasDmgSub = true;
                    }
                }

                for (CTextData *text = (CTextData *)textContainer.m_Items; text != nullptr; text = (CTextData *)text->m_Next)
                {
                    if (!text->m_TextSprite.Empty())
                    {
                        if (text->Transparent)
                        {
                            RenderAdd_SetBlend(
                                g_renderCmdList,
                                BlendStateCmd{ BlendFactor::BlendFactor_SrcAlpha,
                                               BlendFactor::BlendFactor_OneMinusSrcAlpha });
                            RenderAdd_SetColor(
                                g_renderCmdList,
                                SetColorCmd{ { 1.f, 1.f, 1.f, (uint8_t)text->Color / 255.f } });

                            text->m_TextSprite.Draw(text->RealDrawX, text->RealDrawY);

                            RenderAdd_DisableBlend(g_renderCmdList);
                        }
                        else
                        {
                            text->m_TextSprite.Draw(text->RealDrawX, text->RealDrawY);
                        }
                    }
                }

                if (hasDmgSub)
                {
                    RenderAdd_SetModelViewTranslation(
                        g_renderCmdList,
                        SetModelViewTranslationCmd{ { -dmgSubX, -dmgSubY, 0.0f } });
                }
            }
        }
        RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });

        if (hasSmoothFrac)
        {
            RenderAdd_SetModelViewTranslation(
                g_renderCmdList,
                SetModelViewTranslationCmd{ { -camOffX, -camOffY, 0.0f } });
        }
    }
    else
    {
        g_WorldTextRenderer.Select(nullptr);
    }
}

void CGameScreen::PrepareContent()
{
    // test harness (XUO_CIRCLE_TRANS): exercise the circle-of-transparency
    // rendering path during automated benchmark runs
    static const bool circleTrans = getenv("XUO_CIRCLE_TRANS") != nullptr;
    if (circleTrans)
    {
        g_ConfigManager.UseCircleTrans = true;
    }

    g_WorldTextRenderer.CalculateWorldPositions(false);

    m_GameScreenGump.PrepareContent();

    g_GumpManager.PrepareContent();

    if (g_SelectedObject.Gump != nullptr &&
        (g_SelectedObject.Gump->GumpType == GT_STATUSBAR ||
         g_SelectedObject.Gump->GumpType == GT_POPUP_MENU) &&
        g_SelectedObject.Gump->Serial != g_PlayerSerial)
    {
        g_StatusbarUnderMouse = g_SelectedObject.Gump->Serial;
    }
    else
    {
        g_StatusbarUnderMouse = 0;
    }

    //if (g_SelectedObject.Object() != nullptr && g_SelectedObject.Object()->IsGameObject() && g_PressedObject.LeftObject == g_SelectedObject.Object())
    if (g_PressedObject.LeftObject != nullptr && g_PressedObject.LeftObject->IsGameObject() &&
        g_MouseManager.LastLeftButtonClickTimer < g_Ticks)
    {
        CPoint2Di offset = g_MouseManager.LeftDroppedOffset();

        if (CanBeDraggedByOffset(offset) ||
            (g_MouseManager.LastLeftButtonClickTimer + g_MouseManager.DoubleClickDelay < g_Ticks))
        {
            CGameItem *selobj = g_World->FindWorldItem(g_PressedObject.LeftSerial);

            if (selobj != nullptr && !g_ObjectInHand.Enabled && !selobj->Locked() &&
                GetDistance(g_Player, selobj) <= DRAG_ITEMS_DISTANCE)
            {
                if (selobj->Serial >= 0x40000000 && !g_GrayedPixels) //Item selection
                {
                    if (selobj->IsStackable() && selobj->Count > 1 && !g_ShiftPressed)
                    {
                        CGumpDrag *newgump = new CGumpDrag(
                            g_PressedObject.LeftSerial,
                            g_MouseManager.Position.X - 80,
                            g_MouseManager.Position.Y - 34);

                        g_GumpManager.AddGump(newgump);
                        g_GameWindow.EmulateOnLeftMouseButtonDown();
                        selobj->Dragged = true;
                    }
                    else if (!g_Target.IsTargeting())
                    {
                        g_Game.PickupItem(selobj);
                        g_PressedObject.ClearLeft(); //g_LastObjectLeftMouseDown = 0;
                    }
                }
            }
            else if (!g_ObjectInHand.Enabled)
            {
                CGameCharacter *selchar = g_World->FindWorldCharacter(g_PressedObject.LeftSerial);

                if (selchar != nullptr) //Character selection
                {
                    g_Game.OpenStatus(selchar->Serial);
                    g_GeneratedMouseDown = true;
                    g_GameWindow.EmulateOnLeftMouseButtonDown();
                }
            }
        }
    }
}

void CGameScreen::PreRender()
{
    if (!RenderListInitalized)
    {
        CalculateRenderList();
    }

    if (g_DeathScreenTimer < g_Ticks)
    {
        if ((g_DeathScreenTimer != 0u) && g_ScreenEffectManager.UseSunrise())
        {
            SmoothScreenAction = 0;
            // the classic client dismisses the death screen with a 0x2C
            // "become ghost" response (ignored by RunUO-family servers,
            // meaningful elsewhere)
            CPacketResurrectChoice(2).Send();
        }

        g_DeathScreenTimer = 0;
    }
    else if (!g_Player->IsDead())
    {
        g_DeathScreenTimer = 0;
    }
}

void CGameScreen::Render()
{
    PreRender();

    static uint32_t lastRender = 0;
    static int currentFPS = 0;
    static int FPScount = 0;
    static int FPSMax = 0;
    static int FPSMin = INT_MAX;

    if (lastRender < g_Ticks)
    {
        DEBUG(Client, "FPS=%i (Min=%d, Max=%d)", FPScount, FPSMin, FPSMax);
        FPScount = currentFPS;
        FPSMax = currentFPS > FPSMax ? currentFPS : FPSMax;
        FPSMin = currentFPS < FPSMin && currentFPS != 0 ? currentFPS : FPSMin;
        currentFPS = 1;
        lastRender = g_Ticks + 1000;
    }
    else
    {
        currentFPS++;
    }

#if defined(USE_GL3) || defined(USE_GLES)
    Render_ResetCmdList(g_renderCmdList, Render_DefaultState());
    g_FontManager.ClearTextSpritePool(); // Clear previous frame's text sprites
    RenderAdd_FlushState(g_renderCmdList);
    RenderAdd_ClearRT(g_renderCmdList, ClearRTCmd{});
#else
    Render_GL1BeginDraw();
#endif // #if defined(USE_GL3) || defined(USE_GLES)

    if (DrawSmoothMonitor() != 0)
    {
        return;
    }

    uint32_t deathScreenTimer = g_DeathScreenTimer;
    if ((deathScreenTimer != 0u) && g_ScreenEffectManager.Mode != SEM_NONE)
    {
        deathScreenTimer = 0;
    }

    CSelectedObject tempSelected;
    CPressedObject tempPressed;
    if (g_GameState == GS_GAME_BLOCKED)
    {
        tempSelected.Init(g_SelectedObject);
        g_SelectedObject.Clear();
        tempPressed.Init(g_PressedObject);
        g_PressedObject.ClearAll();
    }

    g_RenderedObjectsCountInGameWindow = 0;
    g_TargetGump.Color = 0;
    g_TargetGump.TargetedCharacter = nullptr;
    g_AttackTargetGump.Color = 0;
    g_AttackTargetGump.TargetedCharacter = nullptr;
    g_NewTargetSystem.ColorGump = 0;
    g_NewTargetSystem.TargetedCharacter = nullptr;

    m_LightCount = 0;
    m_LightPrePassDone = false;

    const auto windowSize = g_GameWindow.GetSize();
    // near/far wide enough for the world pass isometric depth key
    // (tile distance from the player stays within a few hundred units)
    auto viewParams = SetViewParamsCmd{ g_RenderBounds.GameWindowPosX,
                                        g_RenderBounds.GameWindowPosY,
                                        g_RenderBounds.GameWindowWidth,
                                        g_RenderBounds.GameWindowHeight,
                                        windowSize.Width,
                                        windowSize.Height,
                                        -1024,
                                        1024,
                                        float(g_GlobalScale) };
    RenderAdd_SetViewParams(g_renderCmdList, viewParams);

    {
        float fctCamOffX = 0.0f;
        float fctCamOffY = 0.0f;
        ComputeWorldCameraOffset(m_SmoothCamFracX, m_SmoothCamFracY, fctCamOffX, fctCamOffY);
        CombatTextViewport fctVp;
        fctVp.WinPosX = static_cast<float>(g_RenderBounds.GameWindowPosX);
        fctVp.WinPosY = static_cast<float>(g_RenderBounds.GameWindowPosY);
        fctVp.WinWidth = static_cast<float>(g_RenderBounds.GameWindowWidth);
        fctVp.WinHeight = static_cast<float>(g_RenderBounds.GameWindowHeight);
        fctVp.Scale = static_cast<float>(g_GlobalScale);
        fctVp.UseScaling = g_ConfigManager.GetUseScaling();
        fctVp.CamFracX = fctCamOffX;
        fctVp.CamFracY = fctCamOffY;
        g_CombatTextManager.SetLastFrameViewport(fctVp);
    }

    g_DrawColor = 1.0f;

    if (!g_var_DisableRenderGame)
    {
        const bool isGhost = g_GrayedPixels;
        bool renderedHD2D = false;

        if (HD2DPassHost_IsActive())
        {
            HD2DFrameDesc frameDesc;
            frameDesc.viewportX = g_RenderBounds.GameWindowPosX;
            frameDesc.viewportY = g_RenderBounds.GameWindowPosY;
            frameDesc.viewportWidth = g_RenderBounds.GameWindowWidth;
            frameDesc.viewportHeight = g_RenderBounds.GameWindowHeight;
            frameDesc.windowWidth = windowSize.Width;
            frameDesc.windowHeight = windowSize.Height;
            frameDesc.sceneScale = float(g_GlobalScale);
            frameDesc.cameraNearZ = -1024;
            frameDesc.cameraFarZ = 1024;
            frameDesc.worldDepthRef =
                (g_Player != nullptr) ? float(g_Player->GetX() + g_Player->GetY()) : 0.0f;
            frameDesc.visualPreset = HD2DPassHost_GetVisualPreset();
            frameDesc.ghostTint = isGhost;
            frameDesc.deathScreen = (deathScreenTimer != 0u);
            frameDesc.pixelScale = g_GameWindow.GetPixelDensity();
            const bool hasHdWorldArt = art_replacer_has_any_kind(ART_REPLACER_ART) ||
                                       art_replacer_has_any_kind(ART_REPLACER_TEXMAP) ||
                                       art_replacer_has_any_kind(ART_REPLACER_LAND);
#if defined(XUO_ASSISTANT)
            const bool wantSpatialPixelArt2x =
                (xuoassist::g_ModernConfig.RendererTier ==
                 static_cast<int>(xuoassist::ModernRendererTier::TierB_Diorama))
                    ? (xuoassist::g_ModernConfig.UpscalerMode ==
                       static_cast<int>(xuoassist::ModernUpscalerMode::MMpx))
                    : (xuoassist::g_ModernConfig.UpscaleFilter ==
                       static_cast<int>(xuoassist::ModernUpscaleFilter::MMpx));
#else
            const bool wantSpatialPixelArt2x = false;
#endif
            // Render HD 4x world art at physical HiDPI resolution so Retina displays preserve
            // full 4x texture/normal detail (and halve minification shimmer while moving),
            // while keeping MMpx at 1x logical -> 2x spatial pixel-art reconstruction.
            frameDesc.usePhysicalRes =
                (frameDesc.pixelScale > 1.01f) && hasHdWorldArt && !wantSpatialPixelArt2x;

            if (HD2DPassHost_BeginFrame(frameDesc) && HD2DPassHost_BeginWorldPass(frameDesc))
            {
                if (isGhost)
                {
                    g_DeathShader.Enable();
                }
                else
                {
                    g_ColorizerShader.Enable();
                }

                GL_DEBUG_MARKER_PUSH("GameScreen_HD2D");
                DrawGameWindowHD2D(frameDesc);
                GL_DEBUG_MARKER_POP();

                if (deathScreenTimer == 0u && !isGhost)
                {
                    DrawGameWindowLight();
                    g_Weather.Draw(g_RenderBounds.GameWindowPosX, g_RenderBounds.GameWindowPosY);
                }

                HD2DPassHost_EndWorldAndComposite(frameDesc);
                DrawHoistedWorldUI(isGhost, deathScreenTimer);
                renderedHD2D = true;
            }
        }

        if (!renderedHD2D)
        {
            if (hd2d_particles_global_pool()->count > 0u)
            {
                hd2d_particles_pool_clear(hd2d_particles_global_pool());
            }
            if (isGhost)
            {
                g_DeathShader.Enable();
            }
            else
            {
                g_ColorizerShader.Enable();
            }

            GL_DEBUG_MARKER_PUSH("GameScreen");
            DrawGameWindow(true);
            GL_DEBUG_MARKER_POP();

            //UnuseShader();
            {
                SCOPED_GL_DEBUG_MARKER_LABEL("Post-GameScreen");
                if (deathScreenTimer == 0u)
                {
                    if (!isGhost)
                    {
                        DrawGameWindowLight();
                        {
                            SCOPED_GL_DEBUG_MARKER_LABEL("Colorizer");
                            const bool smoothTarget = IsSmoothCameraEnabled();
                            float targetOffX = 0.0f;
                            float targetOffY = 0.0f;
                            const bool hasTargetFrac = ComputeWorldCameraOffset(
                                m_SmoothCamFracX, m_SmoothCamFracY, targetOffX, targetOffY);
                            if (hasTargetFrac)
                            {
                                RenderAdd_SetModelViewTranslation(
                                    g_renderCmdList,
                                    SetModelViewTranslationCmd{
                                        { targetOffX, targetOffY, 0.0f } });
                            }
                            g_ColorizerShader.Enable();
                            DrawTargetGumpWithSubPixel(g_NewTargetSystem, smoothTarget);
                            DrawTargetGumpWithSubPixel(g_TargetGump, smoothTarget);
                            DrawTargetGumpWithSubPixel(g_AttackTargetGump, smoothTarget);
                            g_ColorizerShader.Disable();
                            if (hasTargetFrac)
                            {
                                RenderAdd_SetModelViewTranslation(
                                    g_renderCmdList,
                                    SetModelViewTranslationCmd{
                                        { -targetOffX, -targetOffY, 0.0f } });
                            }
                        }
                        g_Weather.Draw(g_RenderBounds.GameWindowPosX, g_RenderBounds.GameWindowPosY);
                    }

                    DrawGameWindowText(true);
                    DrawSmoothMonitorEffect();
                }
                else
                {
                    RenderAdd_DrawUntexturedQuad(
                        g_renderCmdList,
                        DrawUntexturedQuadCmd{ g_RenderBounds.GameWindowPosX,
                                               g_RenderBounds.GameWindowPosY,
                                               uint32_t(g_RenderBounds.GameWindowWidth),
                                               uint32_t(g_RenderBounds.GameWindowHeight),
                                               g_ColorBlack });

                    g_FontManager.DrawA(
                        3,
                        "You are dead.",
                        0,
                        g_RenderBounds.GameWindowPosX + (g_RenderBounds.GameWindowWidth / 2) - 50,
                        g_RenderBounds.GameWindowPosY + (g_RenderBounds.GameWindowHeight / 2) - 20);
                }
            }
        }
    }
    g_OutOfRangeColor = 0;
    g_GrayedPixels = false;
    m_LightPrePassDone = false;
    //UnuseShader();

    if (deathScreenTimer == 0u)
    {
        SCOPED_GL_DEBUG_MARKER_LABEL("SystemChat");
        g_SystemChat.DrawSystemChat(
            g_RenderBounds.GameWindowPosX,
            g_RenderBounds.GameWindowPosY,
            g_RenderBounds.GameWindowHeight);
        g_QuestArrow.Draw();
    }

    {
        SCOPED_GL_DEBUG_MARKER_LABEL("Debug Text");
        auto viewParamsCmd = SetViewParamsCmd{
            0, 0, windowSize.Width, windowSize.Height, windowSize.Width, windowSize.Height, -150, 150
        };
        RenderAdd_SetViewParams(g_renderCmdList, viewParamsCmd);
        m_GameScreenGump.Draw();

        if (g_DeveloperMode == DM_SHOW_FPS_ONLY)
        {
            auto *counter = static_cast<CGumpFpsCounter *>(g_GumpManager.GetGump(0, 0, GT_FPS_COUNTER));
            if (counter != nullptr)
            {
                char reading[160];
                snprintf(
                    reading,
                    sizeof(reading),
                    "FPS=%i (%ims) (Min=%d, Max=%d) scale=%.1f\n%s",
                    FPScount,
                    g_FrameDelay[WINDOW_ACTIVE],
                    FPSMin == INT_MAX ? 0 : FPSMin,
                    FPSMax,
                    g_GlobalScale,
                    g_PingString.c_str());
                counter->SetReading(reading);
            }
        }
        else if (g_DeveloperMode == DM_DEBUGGING)
        {
            char dbf[150] = { 0 };

            sprintf_s(
                dbf,
                "FPS=%i (%ims) (Min=%d, Max=%d) %sDir=%i Z=%i (MDZ=%i) scale=%.1f",
                FPScount,
                g_FrameDelay[WINDOW_ACTIVE],
                FPSMin,
                FPSMax,
                g_PingString.c_str(),
                g_Player->Direction,
                g_RenderBounds.PlayerZ,
                m_MaxDrawZ,
                g_GlobalScale);

            g_FontManager.DrawA(3, dbf, 0x35, 20, 30);

            sprintf_s(
                dbf,
                "Rendered %i object counts:\nLand=%i Statics=%i Game=%i Multi=%i Lights=%i",
                g_RenderedObjectsCountInGameWindow,
                g_LandObjectsCount,
                g_StaticsObjectsCount,
                g_GameObjectsCount,
                g_MultiObjectsCount,
                m_LightCount);

            g_FontManager.DrawA(3, dbf, 0x35, 20, 54);

            if (g_SelectedObject.Object != nullptr && g_SelectedObject.Object->IsWorldObject())
            {
                CRenderWorldObject *selRwo = (CRenderWorldObject *)g_SelectedObject.Object;
                CLandObject *land = selRwo->LandObjectPtr();
                char soName[20] = "UnknownObject";

                switch (selRwo->RenderType)
                {
                    case ROT_LAND_OBJECT:
                    {
                        if (!land->IsStretched)
                        {
                            sprintf_s(soName, "Land");
                        }
                        else
                        {
                            sprintf_s(soName, "LandTex (mz=%i)", land->MinZ);
                        }

                        break;
                    }
                    case ROT_STATIC_OBJECT:
                    {
                        sprintf_s(soName, "Static");
                        break;
                    }
                    case ROT_GAME_OBJECT:
                    {
                        sprintf_s(soName, "GameObject");
                        break;
                    }
                    case ROT_MULTI_OBJECT:
                    {
                        sprintf_s(soName, "Multi");

                        if (((CMultiObject *)selRwo)->IsCustomHouseMulti())
                        {
                            sprintf_s(soName, "Multi CH %04X", ((CMultiObject *)selRwo)->State);
                        }
                        else
                        {
                            sprintf_s(soName, "Multi");
                        }
                        break;
                    }
                    default:
                        break;
                }

                int tz = selRwo->GetZ();

                // If this is a texture tile
                if (land != nullptr && land->IsStretched)
                {
                    tz = (char)land->Serial;
                }

                uint32_t tiledataFlags = (uint32_t)(
                    selRwo->IsStaticGroupObject() ?
                        ((CRenderStaticObject *)selRwo)->GetStaticData()->Flags :
                        0);

                sprintf_s(
                    dbf,
                    "Selected:\n%s: G=0x%04X C:0x%04X TF=0x%08X X=%i Y=%i Z=%i (%i) PriZ=%i",
                    soName,
                    selRwo->Graphic,
                    selRwo->Color,
                    tiledataFlags,
                    selRwo->GetX(),
                    selRwo->GetY(),
                    selRwo->GetZ(),
                    tz,
                    selRwo->PriorityZ);

                const astr_t flagNames[] = { "Background", "Weapon",     "Transparent", "Translucent",
                                            "Wall",       "Damaging",   "Impassable",  "Wet",
                                            "Unknown",    "Surface",    "Bridge",      "Stackable",
                                            "Window",     "NoShoot",    "PrefixA",     "PrefixAn",
                                            "Internal",   "Foliage",    "PartialHue",  "Unknown1",
                                            "Map",        "Container",  "Wearable",    "LightSource",
                                            "Animated",   "NoDiagonal", "Unknown2",    "Armor",
                                            "Roof",       "Door",       "StairBack",   "StairRight" };

                astr_t flagsData{};
                for (int f = 0; f < 32; f++)
                {
                    if ((tiledataFlags & (1 << f)) != 0u)
                    {
                        flagsData += astr_t("\n") + flagNames[f];
                    }
                }

                flagsData = astr_t(dbf) + flagsData;

                g_FontManager.DrawA(3, flagsData, 0x0035, 20, 102);
            }
        }
    }

    {
        GL_DEBUG_MARKER_PUSH("UI");
        g_GumpManager.Draw(false);
        GL_DEBUG_MARKER_POP();
        GL_DEBUG_MARKER_PUSH("Console");
        g_GameConsole.DrawW(
            (uint8_t)g_ConfigManager.SpeechFont,
            g_ConfigManager.SpeechColor,
            g_RenderBounds.GameWindowPosX,
            g_RenderBounds.GameWindowPosY + g_RenderBounds.GameWindowHeight - 18,
            TS_LEFT,
            UOFONT_BLACK_BORDER | UOFONT_FIXED);
        GL_DEBUG_MARKER_POP();
        if (g_GameState == GS_GAME_BLOCKED)
        {
            g_SelectedObject.Init(tempSelected);
            g_PressedObject.Init(tempPressed);
            g_GameBlockedScreen.SelectObject();
            g_GameBlockedScreen.Render();
        }
        else
        {
            SCOPED_GL_DEBUG_MARKER_LABEL("Cursor");
            InitToolTip();
            g_MouseManager.Draw(g_MouseManager.GetGameCursor()); //Game Gump mouse cursor
        }
    }

    CVfsStatusHud::Draw(); // streamed-install HUD, top-right (gone when idle)
    g_ScreenshotBuilder.CaptureFrame();
#if defined(USE_GL3) || defined(USE_GLES)
    RenderDebug_ProcessFrame(g_renderCmdList);
    RenderDraw_Execute(g_renderCmdList);
#if defined(XUO_ASSISTANT)
    // the assistant draws inside the game context, before the frame is shown
    AssistantWindow_DrawOverlay();
#endif
    // Render_SwapBuffers submits whatever is still batched (the assistant
    // overlay, the HUD text, the mouse cursor) and uses their textures, so it
    // MUST run before the text sprite pool is torn down - clearing it first
    // deletes texture names the flush is about to bind (GL_INVALID_OPERATION,
    // "non-gen name")
    Render_SwapBuffers();
    g_FontManager.ClearTextSpritePool(); // Clear text sprites (GPU is done with them)
#else
#if defined(XUO_ASSISTANT)
    // the assistant draws inside the game context, before the frame is shown
    AssistantWindow_DrawOverlay();
#endif
    Render_GL1EndDraw();
#endif // #if defined(USE_GL3) || defined(USE_GLES)
    g_ScreenshotBuilder.GPUDataReady();
}

void CGameScreen::SelectObject()
{
    const auto oldScale = g_GlobalScale;
    g_GlobalScale = 1.0;
    g_SelectedObject.Clear();
    g_StatusbarUnderMouse = 0;
    g_GumpManager.Select(false);
    if (g_SelectedObject.Gump != nullptr)
    {
        if (g_SelectedObject.Object->IsText())
        {
            ((CRenderTextObject *)g_SelectedObject.Object)->ToTop();
        }
    }
    else if (m_GameScreenGump.Select() == nullptr)
    {
        CPoint2Di oldMouse = g_MouseManager.Position;
        const bool smoothCam = IsSmoothCameraEnabled();

        if (smoothCam)
        {
            float mappedX = static_cast<float>(oldMouse.X);
            float mappedY = static_cast<float>(oldMouse.Y);
            SmoothCameraMath::MapMouseToWorldDrawSpace(
                static_cast<float>(oldMouse.X),
                static_cast<float>(oldMouse.Y),
                static_cast<float>(g_RenderBounds.GameWindowPosX),
                static_cast<float>(g_RenderBounds.GameWindowPosY),
                static_cast<float>(g_RenderBounds.GameWindowWidth),
                static_cast<float>(g_RenderBounds.GameWindowHeight),
                oldScale,
                g_ConfigManager.GetUseScaling(),
                m_SmoothCamFracX,
                m_SmoothCamFracY,
                mappedX,
                mappedY);
            g_MouseManager.Position.X = static_cast<int>(std::lround(mappedX));
            g_MouseManager.Position.Y = static_cast<int>(std::lround(mappedY));
        }
        else if (g_ConfigManager.GetUseScaling() && oldScale != 1.0f &&
                 g_RenderBounds.GameWindowWidth > 0 && g_RenderBounds.GameWindowHeight > 0)
        {
            const float scale = oldScale;
            const float px = (float)g_RenderBounds.GameWindowPosX;
            const float py = (float)g_RenderBounds.GameWindowPosY;
            const float pw = (float)g_RenderBounds.GameWindowWidth;
            const float ph = (float)g_RenderBounds.GameWindowHeight;
            const float left = px + pw * (1.0f - scale);
            const float right = (px + pw) * scale;
            const float top = py + ph * (1.0f - scale);
            const float bottom = (py + ph) * scale;

            g_MouseManager.Position.X =
                (int)(left + (oldMouse.X - px) * (right - left) / pw);
            g_MouseManager.Position.Y =
                (int)(top + (oldMouse.Y - py) * (bottom - top) / ph);
        }

        if (g_DeathScreenTimer == 0u)
        {
            DrawGameWindowText(false);
            if (g_SelectedObject.Object != nullptr && g_SelectedObject.Object->IsText())
            {
                g_WorldTextRenderer.ToTop((CRenderTextObject *)g_SelectedObject.Object);
            }
        }

        if (g_SelectedObject.Object == nullptr) // If nothing was selected, walk the objects
        {
            // If the raw mouse cursor is inside the game window, scan it
            if (oldMouse.X < g_RenderBounds.GameWindowPosX ||
                oldMouse.Y < g_RenderBounds.GameWindowPosY ||
                oldMouse.X > (g_RenderBounds.GameWindowPosX + g_RenderBounds.GameWindowWidth) ||
                oldMouse.Y > (g_RenderBounds.GameWindowPosY + g_RenderBounds.GameWindowHeight))
            {
                // do nothing
            }
            else
            {
                g_GlobalScale = oldScale;
                DrawGameWindow(false);
            }
        }

        g_MouseManager.Position = oldMouse;
    }

    g_GlobalScale = oldScale;
    if (g_SelectedObject.Object != g_LastSelectedObject.Object)
    {
        if (g_LastSelectedObject.Object != nullptr)
        {
            g_LastSelectedObject.Object->OnMouseExit();
        }

        if (g_SelectedObject.Object != nullptr)
        {
            g_SelectedObject.Object->OnMouseEnter();
        }
    }

    g_LastSelectedObject.Init(g_SelectedObject);
}

#if defined(XUO_ASSISTANT)
// A visible assistant overlay that ImGui wants the mouse for must keep game
// clicks to itself; the client processes clicks in its own pipeline otherwise.
// Press and release are gated together (same flag on both) so no press/drag
// state is left stuck behind the overlay.
static bool AssistantOverlay_WantsMouse()
{
    if (ModernHud_WantsMouse())
    {
        return true;
    }
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return false;
    }
    return AssistantWindow_IsVisible() && ImGui::GetIO().WantCaptureMouse;
}
#endif

void CGameScreen::OnLeftMouseButtonDown()
{
#if defined(XUO_ASSISTANT)
    if (AssistantOverlay_WantsMouse())
    {
        return;
    }
#endif
    CGumpSkills *skillGump = (CGumpSkills *)g_GumpManager.GetGump(0, 0, GT_SKILLS);
    if (skillGump != nullptr)
    {
        skillGump->UpdateGroupText();
    }

    if (g_SelectedObject.Gump == &m_GameScreenGump)
    {
        m_GameScreenGump.OnLeftMouseButtonDown();
    }
    else if (g_SelectedObject.Gump != nullptr)
    {
        //g_SelectGumpObjects = true;
        g_GumpManager.OnLeftMouseButtonDown(false);
        //g_SelectGumpObjects = false;
    }

    if (g_PopupMenu != nullptr && g_SelectedObject.Gump != g_PopupMenu)
    {
        g_GumpManager.RemoveGump(g_PopupMenu);
    }
}

void CGameScreen::OnLeftMouseButtonUp()
{
#if defined(XUO_ASSISTANT)
    if (AssistantOverlay_WantsMouse() &&
        (g_PressedObject.LeftGump == nullptr || g_ObjectInHand.Enabled))
    {
        return;
    }
#endif
    if (g_QuestArrow.Enabled &&
        g_QuestArrow.Contains(g_MouseManager.Position.X, g_MouseManager.Position.Y))
    {
        CPacketQuestArrowClick(false).Send(); // left click advances the quest
        return;
    }
    if (g_PressedObject.LeftGump == &m_GameScreenGump)
    {
        m_GameScreenGump.OnLeftMouseButtonUp();
        return;
    }
    if (g_MouseManager.LeftButtonPressed &&
        (g_PressedObject.LeftGump != nullptr || g_ObjectInHand.Enabled))
    {
        if (g_GumpManager.OnLeftMouseButtonUp(false))
        {
            return;
        }
    }

    int gameWindowPosX = g_ConfigManager.GameWindowX - 4;
    int gameWindowPosY = g_ConfigManager.GameWindowY - 4;
    if (g_MouseManager.Position.X < gameWindowPosX || g_MouseManager.Position.Y < gameWindowPosY ||
        g_MouseManager.Position.X > (gameWindowPosX + g_ConfigManager.GameWindowWidth) ||
        g_MouseManager.Position.Y > (gameWindowPosY + g_ConfigManager.GameWindowHeight))
    {
        return;
    }

    if (g_SelectedObject.Object != nullptr)
    {
        CRenderWorldObject *rwo = nullptr;
        if (g_SelectedObject.Object->IsWorldObject())
        {
            rwo = (CRenderWorldObject *)g_SelectedObject.Object;
        }

        if (g_CustomHouseGump != nullptr && g_Target.IsTargeting())
        {
            g_CustomHouseGump->OnTargetWorld(rwo);
            g_MouseManager.LastLeftButtonClickTimer = 0;
            return;
        }

        if (g_Target.IsTargeting() && !g_ObjectInHand.Enabled)
        {
            if (g_SelectedObject.Object->IsText())
            {
                CTextData *td = (CTextData *)g_SelectedObject.Object;
                if (td->Type == TT_OBJECT)
                {
                    CGameObject *obj = g_World->FindWorldObject(td->Serial);
                    if (obj != nullptr && (obj->NPC || obj->IsCorpse()))
                    {
                        g_Target.SendTargetObject(td->Serial);
                    }
                }
                g_MouseManager.LastLeftButtonClickTimer = 0;
                return;
            }
            if (rwo != nullptr)
            {
                if (rwo->IsGameObject())
                {
                    g_Target.SendTargetObject(rwo->Serial);
                }
                else if (rwo->IsLandObject())
                {
                    g_Target.SendTargetTile(
                        0 /*g_SelectedObject->Index*/, rwo->GetX(), rwo->GetY(), rwo->GetZ());
                }
                else if (rwo->IsStaticObject() || rwo->IsMultiObject())
                {
                    MulStaticTile2 *st = nullptr;
                    if (g_Config.ClientVersion >= CV_7090 && rwo->IsSurface())
                    {
                        st = ((CRenderStaticObject *)rwo)->GetStaticData();
                    }

                    short targetZ = rwo->GetZ();
                    if (st != nullptr)
                    {
                        targetZ += st->Height;
                    }

                    g_Target.SendTargetTile(rwo->Graphic, rwo->GetX(), rwo->GetY(), (char)targetZ);
                }
                g_MouseManager.LastLeftButtonClickTimer = 0;
                return;
            }
        }

        if (rwo != nullptr)
        {
            uint32_t drop_container = 0xFFFFFFFF;
            bool can_drop = false;
            uint16_t dropX = 0;
            uint16_t dropY = 0;
            char dropZ = 0;
            if (rwo->IsGameObject() && g_ObjectInHand.Enabled)
            {
                CGameObject *target = (CGameObject *)rwo;
                can_drop = (GetDistance(g_Player, target) <= DRAG_ITEMS_DISTANCE);
                if (can_drop && target != nullptr)
                {
                    if (target->IsContainer() || target->NPC)
                    {
                        dropX = 0xFFFF;
                        dropY = 0xFFFF;
                        dropZ = 0;
                        drop_container = target->Serial;
                    }
                    else if (
                        target->IsSurface() ||
                        (target->IsStackable() && target->Graphic == g_ObjectInHand.Graphic))
                    {
                        if (!target->IsSurface())
                        {
                            drop_container = target->Serial;
                        }
                        dropX = target->GetX();
                        dropY = target->GetY();
                        dropZ = target->GetZ();
                    }
                }
                else
                {
                    g_Game.PlaySoundEffect(0x0051);
                }
            }
            else if (
                (rwo->IsLandObject() || rwo->IsStaticObject() || rwo->IsMultiObject()) &&
                g_ObjectInHand.Enabled)
            {
                can_drop =
                    (GetDistance(g_Player, CPoint2Di(rwo->GetX(), rwo->GetY())) <=
                     DRAG_ITEMS_DISTANCE);
                if (can_drop)
                {
                    dropX = rwo->GetX();
                    dropY = rwo->GetY();
                    dropZ = rwo->GetZ();
                }
                else
                {
                    g_Game.PlaySoundEffect(0x0051);
                }
            }

            if (can_drop /*&& ObjectInHand != nullptr*/)
            {
                if (drop_container == 0xFFFFFFFF && (dropX == 0u) && (dropY == 0u))
                {
                    can_drop = false;
                }

                if (can_drop)
                {
                    if (rwo->IsMultiObject() ||
                        rwo->IsStaticObject()) // TODO : Other object need Height ?
                    {
                        dropZ += rwo->StaticGroupObjectPtr()->GetStaticHeight();
                    }
                    g_Game.DropItem(drop_container, dropX, dropY, dropZ);
                }
            }
            else if (!g_ObjectInHand.Enabled)
            {
                if (rwo->IsGameObject())
                {
                    if (!g_ClickObject.Enabled)
                    {
                        g_ClickObject.Init(rwo);
                        g_ClickObject.Timer = g_Ticks + g_MouseManager.DoubleClickDelay;
                    }
                }
                else
                {
                    if (rwo->IsStaticObject() || rwo->IsMultiObject())
                    {
                        CTextData *td =
                            (CTextData *)rwo->StaticGroupObjectPtr()->m_TextControl->m_Items;
                        if (td == nullptr || td->Timer < g_Ticks)
                        {
                            uint16_t id = rwo->Graphic;
                            auto str = g_ClilocManager.Cliloc(g_Language)
                                           ->GetW(1020000 + id, true, g_Data.m_Static[id].Name);
                            if (str.length() != 0u)
                            {
                                // const uint8_t font = g_ConfigManager.ToolTipsTextFont; ?
                                if (g_Config.ClientVersion >= CV_6000)
                                {
                                    g_Game.CreateUnicodeTextMessage(
                                        TT_CLIENT, 0, 1, 0x03B2, str, rwo);
                                }
                                else
                                {
                                    g_Game.CreateTextMessage(
                                        TT_CLIENT, 0, 3, 0x03B2, str_from(str), rwo);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (g_EntryPointer != &g_GameConsole && g_EntryPointer != nullptr)
    {
        CGump *gumpEntry = g_GumpManager.GetTextEntryOwner();
        if (g_ConfigManager.GetConsoleNeedEnter())
        {
            g_EntryPointer = nullptr;
        }
        else
        {
            g_EntryPointer = &g_GameConsole;
        }

        if (gumpEntry != nullptr)
        {
            gumpEntry->FrameCreated = false;
        }
    }
}

static bool QuickLootWorldItem(CGameItem *item)
{
    constexpr auto UseModifiers = SDL_KMOD_ALT | SDL_KMOD_SHIFT | SDL_KMOD_CTRL | SDL_KMOD_GUI;
    if (item == nullptr || item->Container != 0xFFFFFFFF ||
        (SDL_GetModState() & UseModifiers) != 0 || !g_Game.CanQuickLoot(item))
    {
        return false;
    }
    g_Game.LootItem(item, item->Count);
    return true;
}

bool CGameScreen::OnLeftMouseButtonDoubleClick()
{
#if defined(XUO_ASSISTANT)
    if (AssistantOverlay_WantsMouse())
    {
        return false;
    }
#endif
    bool result = false;
    uint32_t charUnderMouse = 0;
    if ((g_SelectedObject.Gump != nullptr) && g_GumpManager.OnLeftMouseButtonDoubleClick(false))
    {
        result = true;
    }
    else if (g_SelectedObject.Object != nullptr)
    {
        if (g_SelectedObject.Object->IsGameObject())
        {
            CGameObject *obj = (CGameObject *)g_SelectedObject.Object;
            if (!obj->NPC)
            {
                if (!QuickLootWorldItem(static_cast<CGameItem *>(obj)))
                {
                    g_Game.DoubleClick(g_SelectedObject.Serial);
                }
            }
            else
            {
                charUnderMouse = g_SelectedObject.Serial;
            }
            result = true;
        }
        else if (g_SelectedObject.Object->IsText())
        {
            CTextData *td = (CTextData *)g_SelectedObject.Object;
            if (td->Type == TT_OBJECT)
            {
                uint32_t serial = td->Serial;
                CGameObject *obj = g_World->FindWorldObject(serial);
                if (obj != nullptr && (obj->NPC || obj->IsCorpse()))
                {
                    if (obj->NPC)
                    {
                        charUnderMouse = serial;
                    }
                    else
                    {
                        g_Game.DoubleClick(serial);
                    }
                    result = true;
                }
                else if (obj != nullptr)
                {
                    result = QuickLootWorldItem(static_cast<CGameItem *>(obj));
                }
            }
        }
    }

    if (charUnderMouse != 0)
    {
        if (!g_ConfigManager.DisableNewTargetSystem &&
            (charUnderMouse != g_PlayerSerial || !g_Player->IsMounted()))
        {
            g_GumpManager.CloseGump(g_NewTargetSystem.Serial, 0, GT_TARGET_SYSTEM);
            g_NewTargetSystem.Serial = charUnderMouse;
            if (g_GumpManager.UpdateContent(charUnderMouse, 0, GT_TARGET_SYSTEM) == nullptr)
            {
                CPacketStatusRequest(charUnderMouse).Send();
                g_GumpManager.AddGump(new CGumpTargetSystem(
                    charUnderMouse, g_NewTargetSystem.GumpX, g_NewTargetSystem.GumpY));
            }
        }

        if (g_Player->Warmode && charUnderMouse != g_PlayerSerial)
        {
            g_Game.Attack(charUnderMouse);
        }
        else
        {
            g_Game.DoubleClick(charUnderMouse);
        }
    }
    return result;
}

void CGameScreen::OnRightMouseButtonDown()
{
#if defined(XUO_ASSISTANT)
    if (AssistantOverlay_WantsMouse())
    {
        return;
    }
#endif
    if (g_PressedObject.RightGump != nullptr)
    {
        g_GumpManager.OnRightMouseButtonDown(false);
    }

    if (g_PopupMenu != nullptr && g_SelectedObject.Gump != g_PopupMenu)
    {
        g_GumpManager.RemoveGump(g_PopupMenu);
    }
}

void CGameScreen::OnRightMouseButtonUp()
{
#if defined(XUO_ASSISTANT)
    if (AssistantOverlay_WantsMouse())
    {
        return;
    }
#endif
    if (g_QuestArrow.Enabled &&
        g_QuestArrow.Contains(g_MouseManager.Position.X, g_MouseManager.Position.Y))
    {
        CPacketQuestArrowClick(true).Send(); // right click cancels the quest
        return;
    }

    if (g_PressedObject.RightGump != nullptr)
    {
        g_GumpManager.OnRightMouseButtonUp(false);
    }
    else if (
        g_PressedObject.RightObject != nullptr && g_PressedObject.RightObject->IsGameObject() &&
        g_SelectedGameObjectHandle == g_PressedObject.RightSerial)
    {
        ((CGameObject *)g_PressedObject.RightObject)->ClosedObjectHandle = true;
    }

    if ((g_ShiftPressed && !g_CtrlPressed && !g_AltPressed) &&
        g_ConfigManager.HoldShiftForEnablePathfind && g_ConfigManager.EnablePathfind &&
        g_SelectedObject.Object != nullptr && g_SelectedObject.Object->IsWorldObject() &&
        !g_PathFinder.AutoWalking)
    {
        CRenderWorldObject *rwo = (CRenderWorldObject *)g_SelectedObject.Object;
        if (rwo->IsLandObject() || rwo->IsSurface())
        {
            if (g_PathFinder.WalkTo(rwo->GetX(), rwo->GetY(), rwo->GetZ(), 0))
            {
                g_Game.CreateTextMessage(TT_OBJECT, g_PlayerSerial, 3, 0, "Pathfinding!");
            }
        }
    }
}

bool CGameScreen::OnRightMouseButtonDoubleClick()
{
#if defined(XUO_ASSISTANT)
    if (AssistantOverlay_WantsMouse())
    {
        return false;
    }
#endif
    if (g_ConfigManager.EnablePathfind && g_SelectedObject.Object != nullptr &&
        g_SelectedObject.Object->IsWorldObject() && !g_PathFinder.AutoWalking)
    {
        CRenderWorldObject *rwo = (CRenderWorldObject *)g_SelectedObject.Object;
        if (rwo->IsLandObject() || rwo->IsSurface())
        {
            if (g_PathFinder.WalkTo(rwo->GetX(), rwo->GetY(), rwo->GetZ(), 0))
            {
                g_Game.CreateTextMessage(TT_OBJECT, g_PlayerSerial, 3, 0, "Pathfinding!");
                return true;
            }
        }
    }

    return false;
}

void CGameScreen::OnMidMouseButtonScroll(bool up)
{
    if (g_SelectedObject.Gump != nullptr)
    {
        g_GumpManager.OnMidMouseButtonScroll(up, false);
    }
    else if (g_ConfigManager.GetUseScaling() || WebIsTouchDevice())
    {
        int gameWindowPosX = g_ConfigManager.GameWindowX - 4;
        int gameWindowPosY = g_ConfigManager.GameWindowY - 4;

        if (g_MouseManager.Position.X < gameWindowPosX ||
            g_MouseManager.Position.Y < gameWindowPosY ||
            g_MouseManager.Position.X > (gameWindowPosX + g_ConfigManager.GameWindowWidth) ||
            g_MouseManager.Position.Y > (gameWindowPosY + g_ConfigManager.GameWindowHeight))
        {
            return;
        }

        if (!m_TargetZoomInitialized ||
            std::fabs(g_GlobalScale - m_LastAppliedGlobalScale) > 1e-5f)
        {
            m_TargetGlobalScale = SmoothCameraMath::ClampZoomScale(g_GlobalScale);
            m_TargetZoomInitialized = true;
        }

        if (up)
        {
            m_TargetGlobalScale += 0.1f;
        }
        else
        {
            m_TargetGlobalScale -= 0.1f;
        }

        m_TargetGlobalScale = SmoothCameraMath::ClampZoomScale(m_TargetGlobalScale);

        if (!IsSmoothCameraEnabled())
        {
            g_GlobalScale = m_TargetGlobalScale;
            m_LastAppliedGlobalScale = g_GlobalScale;
        }
    }
}

void CGameScreen::OnDragging()
{
    if (g_PressedObject.LeftGump != nullptr)
    {
        g_GumpManager.OnDragging(false);
    }
}

void CGameScreen::OnTextInput(const TextEvent &ev)
{
    if (g_EntryPointer == nullptr)
    {
        return; //Ignore no print keys
    }

    const auto ch = EvChar(ev);
    if (g_EntryPointer != &g_GameConsole && ch != 0x11 && ch != 0x17)
    {
        if (g_GumpManager.OnTextInput(ev, false))
        {
            return;
        }
    }

    const auto mod = SDL_GetModState();
    const bool altGR = (mod & SDL_KMOD_RALT) != 0;
    const bool altPressed = (mod & SDL_KMOD_ALT) != 0;
    const bool ctrlPressed = (mod & SDL_KMOD_CTRL) != 0;

    if ((altGR || (!altPressed && !ctrlPressed)) &&
        (int)g_EntryPointer->Length() < std::max(g_EntryPointer->MaxLength, 60))
    {
        g_EntryPointer->Insert(ch);
    }
}

void CGameScreen::OnKeyDown(const KeyEvent &ev)
{
    const auto key = EvKey(ev);
    if (key == KEY_TAB && ev.repeat)
    {
        return;
    }

    if (g_GumpManager.OnKeyDown(ev, false))
    {
        return;
    }

    if (g_EntryPointer == &g_GameConsole)
    {
        g_EntryPointer->OnKey(nullptr, key);
    }

    switch (key)
    {
        case KEY_CLEAR:
        case KEY_RETURN:
        case KEY_RETURN2:
        {
            if (g_EntryPointer != nullptr)
            {
                if (g_EntryPointer == &g_GameConsole)
                {
                    if (g_ConsolePrompt != 0u)
                    {
                        g_Game.ConsolePromptSend();
                    }
                    else if (g_EntryPointer->Length() != 0u)
                    {
                        g_GameConsole.SaveConsoleMessage();
                        g_GameConsole.Send();
                    }
                    g_GameConsole.Clear();
                }

                if (g_ConfigManager.GetConsoleNeedEnter())
                {
                    g_EntryPointer = nullptr;
                }
                else
                {
                    g_EntryPointer = &g_GameConsole;
                }
            }
            else
            {
                g_EntryPointer = &g_GameConsole;
            }

            if (g_GumpConsoleType != nullptr)
            {
                g_GumpConsoleType->SetConsolePrefix();
            }
            break;
        }
        case KEY_PAGEUP:
        {
            //walk N (0)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 0);
            }
            break;
        }
        case KEY_PAGEDOWN:
        {
            //walk E (2)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 2);
            }
            break;
        }
        case KEY_HOME:
        {
            //walk W (6)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 6);
            }
            break;
        }
        case KEY_END:
        {
            //walk S (4)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 4);
            }
            break;
        }
        case KEY_UP:
        {
            //Walk NW (7)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 7);
            }
            break;
        }
        case KEY_LEFT:
        {
            if (g_GameConsole.Length() > 0)
            {
                return;
            }
            //Walk SW (5)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 5);
            }
            break;
        }
        case KEY_DOWN:
        {
            //Walk SE (3)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 3);
            }
            break;
        }
        case KEY_RIGHT:
        {
            if (g_GameConsole.Length() > 0)
            {
                return;
            }
            //Walk NE (1)
            if (!g_PathFinder.AutoWalking)
            {
                g_PathFinder.Walk(g_ConfigManager.AlwaysRun, 1);
            }
            break;
        }
        case KEY_ESCAPE:
        {
            if (g_Target.IsTargeting())
            {
                g_Target.SendCancelTarget();
            }
            else if (
                (g_NewTargetSystem.Serial != 0u) &&
                (!g_ConfigManager.CancelNewTargetSystemOnShiftEsc || g_ShiftPressed))
            {
                g_NewTargetSystem.Serial = 0;
            }
            else if (g_PathFinder.AutoWalking && g_PathFinder.PathFindidngCanBeCancelled)
            {
                g_PathFinder.StopAutoWalk();
            }

            if (g_ConsolePrompt != 0u)
            {
                g_Game.ConsolePromptCancel();
            }
            break;
        }
        default:
            break;
    }

    if (key == KEY_TAB)
    {
        if (g_ConfigManager.HoldTabForCombat)
        {
            g_Game.ChangeWarmode(1);
        }
        else
        {
            g_Game.ChangeWarmode();
        }
    }

    const auto mod = SDL_GetModState();
    const bool altPressed = (mod & SDL_KMOD_ALT) != 0;
    const bool ctrlPressed = (mod & SDL_KMOD_CTRL) != 0;
    const bool shiftPressed = (mod & SDL_KMOD_SHIFT) != 0;

    // Disable macros to avoid mixing with a chat input.
    // If you activate the chat, you want to write a message not run a macro.
    if (g_ConfigManager.GetConsoleNeedEnter() && g_EntryPointer == &g_GameConsole)
    {
        return;
    }
    else if (key == SDLK_Q && ctrlPressed)
    {
        g_GameConsole.ChangeConsoleMessage(false);
    }

    // MOD-020: Optional Contextual Interact (F) and WASD key conflict guard.
    // Strictly gated by the null-safe chat / gump / Modern HUD / Assistant / modifier gate.
    if (ev.scancode == SDL_SCANCODE_F)
    {
        const ModernInputGate::SafetyGateState gate =
            CMouseManager::CaptureModernInputGateState();
        if (CMouseManager::IsContextualInteractEnabled() &&
            ModernInputGate::CanProcessModernGameplayInput(gate) &&
            !g_ObjectInHand.Enabled)
        {
            if (!ev.repeat)
            {
                g_MouseManager.TryContextualInteract(g_Ticks);
            }
            return;
        }
    }
    else if (
        ev.scancode == SDL_SCANCODE_W || ev.scancode == SDL_SCANCODE_A ||
        ev.scancode == SDL_SCANCODE_S || ev.scancode == SDL_SCANCODE_D)
    {
        const ModernInputGate::SafetyGateState gate =
            CMouseManager::CaptureModernInputGateState();
        if (CMouseManager::IsWasdEnabled() &&
            ModernInputGate::CanProcessModernGameplayInput(gate))
        {
            return;
        }
    }

    auto *macro = g_MacroManager.FindMacro(key, altPressed, ctrlPressed, shiftPressed);
    const bool canExecuteMacro =
        !(g_ConfigManager.DisableMacroInChat && g_EntryPointer == &g_GameConsole &&
          g_GameConsole.InChat());
    if (macro != nullptr && canExecuteMacro)
    {
        g_MacroManager.ChangePointer((CMacroObject *)macro->m_Items);
        g_MacroManager.WaitingBandageTarget = false;
        g_MacroManager.WaitForTargetTimer = 0;
        g_MacroManager.Execute();
    }
}

void CGameScreen::OnKeyUp(const KeyEvent &ev)
{
    const auto key = EvKey(ev);
    if (key == KEY_TAB && g_GameState == GS_GAME)
    {
        if (g_ConfigManager.HoldTabForCombat)
        {
            g_Game.ChangeWarmode(0);
        }
    }
}
