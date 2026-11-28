// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include "../GameWindow.h" // GetDisplaySize
#include "GumpWorldMap.h"
#include <algorithm>
#include <array>
#include <map>
#include <tuple>
#include <common/utils.h>
#include <cstdint>
#include <external/zlib_amalg.h> // crc32 (whole-file running checksum)
#include <vector>
#include <xuocore/uodata.h>
#include <xuocore/uodata_color.h>
#include "../CrossUO.h"
#include "../PressedObject.h"
#include "../Managers/ColorManager.h"
#include "../Managers/ConfigManager.h"
#include "../Managers/MapManager.h"
#include "../Managers/GumpManager.h"
#include "../Network/ModernProtocol.h"
#include "../SelectedObject.h"
#include "../ToolTip.h"
#include "../Managers/MouseManager.h"
#include "../GameObjects/GamePlayer.h"
#include "../Renderer/RenderAPI.h"
#include "xuocore/enumlist.h"

namespace
{
constexpr int MapLeft = 8;
constexpr int MapTop = 32;
constexpr int MapInset = 16;
constexpr int MarkerRadius = 5;
constexpr int LayersMenuX = 160;
constexpr int LayersMenuWidth = 152;
constexpr int LayerRowHeight = 21;

struct AtlasLayerStyle
{
    const char *Name;
    float4 Color;
};

const AtlasLayerStyle Layers[] = {
    { "Banks", { 1.00f, 0.81f, 0.27f, 1.0f } },
    { "Weapons & armor", { 0.99f, 0.48f, 0.39f, 1.0f } },
    { "Magic shops", { 0.81f, 0.59f, 1.00f, 1.0f } },
    { "Healers", { 1.00f, 0.70f, 0.76f, 1.0f } },
    { "Inns", { 0.46f, 0.74f, 1.00f, 1.0f } },
    { "Stables", { 1.00f, 0.66f, 0.35f, 1.0f } },
    { "Other shops", { 0.72f, 0.78f, 0.84f, 1.0f } },
    { "Ore discoveries", { 0.40f, 0.92f, 1.00f, 1.0f } },
    { "Wood discoveries", { 0.59f, 0.94f, 0.44f, 1.0f } },
};
constexpr size_t OreLayer = 7;
constexpr size_t WoodLayer = 8;
constexpr size_t LayerCount = sizeof(Layers) / sizeof(Layers[0]);

struct MarkerPosition
{
    uint16_t X;
    uint16_t Y;
    uint8_t Layer;

    bool operator<(const MarkerPosition &other) const
    {
        return std::tie(X, Y, Layer) < std::tie(other.X, other.Y, other.Layer);
    }
};

std::array<std::map<MarkerPosition, wstr_t>, MAX_MAPS_COUNT> s_Markers;

bool LayerVisible(size_t layer)
{
    return (g_ConfigManager.AtlasLayers & (1u << layer)) != 0;
}

void RedrawAtlas()
{
    if (auto *gump = g_GumpManager.GetGump(0, 0, GT_WORLD_MAP))
    {
        gump->WantRedraw = true;
    }
}

void DrawMarkerRect(int x, int y, uint32_t width, uint32_t height, const float4 &color)
{
    RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ color });
    RenderAdd_DrawUntexturedQuad(g_renderCmdList, DrawUntexturedQuadCmd{ x, y, width, height });
}

void DrawMarker(int x, int y, size_t layer)
{
    const auto &color = Layers[layer].Color;
    if (layer == OreLayer)
    {
        for (int dy = -4; dy <= 4; ++dy)
        {
            const int radius = 4 - std::abs(dy);
            DrawMarkerRect(x - radius, y + dy, radius * 2 + 1, 1, g_ColorBlack);
        }
        for (int dy = -2; dy <= 2; ++dy)
        {
            const int radius = 2 - std::abs(dy);
            DrawMarkerRect(x - radius, y + dy, radius * 2 + 1, 1, color);
        }
    }
    else if (layer == WoodLayer)
    {
        DrawMarkerRect(x - 4, y - 4, 9, 6, g_ColorBlack);
        DrawMarkerRect(x - 2, y + 2, 5, 3, g_ColorBlack);
        DrawMarkerRect(x - 3, y - 3, 7, 4, color);
        DrawMarkerRect(x - 1, y + 1, 3, 3, color);
    }
    else
    {
        DrawMarkerRect(x - 4, y - 4, 9, 9, g_ColorBlack);
        DrawMarkerRect(x - 3, y - 3, 7, 7, color);
    }
}
}

const int m_Scales[7] = { 1, 1, 1, 2, 4, 6, 10 };

class CGumpWorldMap::AtlasTexture final : public CGUIWorldMapTexture
{
    const CGumpWorldMap &m_Atlas;

public:
    explicit AtlasTexture(const CGumpWorldMap &atlas)
        : CGUIWorldMapTexture(MapLeft, MapTop)
        , m_Atlas(atlas)
    {
    }

    void Draw(bool checktrans) override
    {
        CGUIWorldMapTexture::Draw(checktrans);
        m_Atlas.DrawOverlay();
    }
};

void CGumpWorldMap::ReceiveMarkers(uint8_t op, const uint8_t *payload, size_t size)
{
    if (op != ModernProtocol::Op_Atlas || !ModernProtocol::HasCap(ModernProtocol::Cap_Atlas))
    {
        return;
    }

    // Validate each complete batch before applying it to the current character's map.
    constexpr size_t FixedSize = 7;
    struct ReceivedMarker
    {
        uint8_t Facet;
        MarkerPosition Position;
        wstr_t Label;
    };
    std::vector<ReceivedMarker> markers;
    while (size >= FixedSize)
    {
        const uint8_t layer = payload[0];
        const uint8_t facet = payload[1];
        const uint16_t x = ModernProtocol::ReadU16BE(payload + 2);
        const uint16_t y = ModernProtocol::ReadU16BE(payload + 4);
        const size_t labelSize = payload[6];
        if (layer >= LayerCount || facet >= s_Markers.size() || labelSize == 0 ||
            labelSize > 63 || labelSize > size - FixedSize)
        {
            return;
        }

        const uint8_t *label = payload + FixedSize;
        if (std::any_of(label, label + labelSize, [](uint8_t c) { return c < 32 || c > 126; }))
        {
            return;
        }
        markers.push_back({ facet, { x, y, layer }, wstr_t(label, label + labelSize) });
        const size_t recordSize = FixedSize + labelSize;
        size -= recordSize;
        payload += recordSize;
    }
    if (size != 0)
    {
        return;
    }

    for (auto &marker : markers)
    {
        s_Markers[marker.Facet][marker.Position] = std::move(marker.Label);
    }
    RedrawAtlas();
}

void CGumpWorldMap::ClearMarkers()
{
    for (auto &facet : s_Markers)
    {
        facet.clear();
    }
    RedrawAtlas();
}

CGumpWorldMap::CGumpWorldMap(short x, short y)
    : CGump(GT_WORLD_MAP, 0, x, y)
{
    Page = 2;

    Add(new CGUIPage(1));
    Add(new CGUIGumppic(0x15E8, 0, 0)); //Earth button

    Add(new CGUIPage(2));

    m_Minimizer = (CGUIButton *)Add(
        new CGUIButton(ID_GWM_MINIMIZE, 0x082D, 0x082D, 0x082D, (Width / 2) + 20, 0));
    m_Background = (CGUIResizepic *)Add(new CGUIResizepic(0, 0x0A3C, 0, 23, Width, Height));
    m_Resizer = (CGUIResizeButton *)Add(
        new CGUIResizeButton(ID_GWM_RESIZE, 0x0837, 0x0838, 0x0838, Width - 8, Height + 13));

    //Map settings
    static const astr_t mapNames[7] = { "Current map", "Britannia", "Trammel", "Illshenar",
                                        "Malas",       "Tokuno",    "TerMur" };

    //Scale settings
    static const astr_t scaleNames[7] = { "4:1", "2:1", "1:1", "1:2", "1:4", "1:6", "1:10" };

    //Link with player checkbox settings
    Text = (CGUIText *)Add(new CGUIText(0x03B2, 0, 0));
    Text->CreateTextureA(3, "Link with player");
    Text->SetX(Width - Text->m_Texture.Width);

    m_Checkbox = (CGUICheckbox *)Add(
        new CGUICheckbox(ID_GWM_LINK_WITH_PLAYER, 0x00D2, 0x00D3, 0x00D2, Text->GetX() - 26, 2));
    m_Checkbox->Checked = m_LinkWithPlayer;

    m_Scissor = (CGUIScissor *)Add(new CGUIScissor(true, 0, 0, MapLeft, MapTop, Width - MapInset, Height - MapInset));

    m_MapData = static_cast<CGUIWorldMapTexture *>(Add(new AtlasTexture(*this)));
    m_MapData->Serial = ID_GWM_MAP;

    // player name label over the map marker (drawn after the map texture, so
    // element order keeps it on top; position updated per frame)
    m_NameText = (CGUIText *)Add(new CGUIText(0x0044, 0, 0));
    if (g_Player != nullptr)
    {
        m_NameText->CreateTextureA(3, g_Player->GetName());
    }
    int map = GetCurrentMap();
    m_MapData->Index = map;

    m_MapData->MoveOnDrag = (m_LinkWithPlayer || g_CurrentMap == map);

    LoadMap(map);

    int width = 0;
    int height = 0;
    int playerX = g_Player->GetX();
    int playerY = g_Player->GetY();

    GetScaledDimensions(width, height, playerX, playerY);

    m_MapData->Width = width;
    m_MapData->Height = height;

    Add(new CGUIScissor(false));

    m_ComboboxScale = (CGUIComboBox *)Add(
        new CGUIComboBox(ID_GWM_SCALE_LIST, 0x098D, true, 0x09B5, 110, 0, 46, 7, false));
    m_ComboboxScale->TextOffsetY = -5;
    m_ComboboxScale->SelectedIndex = m_Scale;

    for (int i = 0; i < 7; i++)
    {
        m_ComboboxScale->Add(
            new CGUIComboboxText(0, 6, scaleNames[i], 36, TS_CENTER, UOFONT_FIXED));
    }

    m_ComboboxMap = (CGUIComboBox *)Add(
        new CGUIComboBox(ID_GWM_MAP_LIST, 0x098D, true, 0x09B5, 0, 0, 0, 7, false));
    m_ComboboxMap->TextOffsetY = -5;
    m_ComboboxMap->SelectedIndex = m_Map;

    for (int i = 0; i < 7; i++)
    {
        m_ComboboxMap->Add(new CGUIComboboxText(0, 6, mapNames[i], 98, TS_CENTER, UOFONT_FIXED));
    }

    m_LayersToggle = static_cast<CGUICheckbox *>(Add(
        new CGUICheckbox(ID_GWM_LAYERS, 0x00D2, 0x00D3, 0x00D2, LayersMenuX + 5, 2)));
    m_LayersToggle->SetTextParameters(3, astr_t("Layers"), 0x03B2, STP_RIGHT_CENTER);

    m_LayersMenu = static_cast<CGUIDataBox *>(Add(new CGUIDataBox()));
    const int menuHeight = LayerCount * LayerRowHeight + 16;
    m_LayersMenu->Add(new CGUIResizepic(0, 0x0A3C, LayersMenuX, 24, LayersMenuWidth, menuHeight));
    m_LayersMenu->Add(new CGUIHitBox(0, LayersMenuX, 24, LayersMenuWidth, menuHeight));
    for (size_t layer = 0; layer < LayerCount; ++layer)
    {
        auto *checkbox = static_cast<CGUICheckbox *>(m_LayersMenu->Add(new CGUICheckbox(
            ID_GWM_LAYER_FIRST + layer, 0x00D2, 0x00D3, 0x00D2,
            LayersMenuX + 11, 32 + static_cast<int>(layer) * LayerRowHeight)));
        checkbox->SetTextParameters(3, astr_t(Layers[layer].Name), 0x03B2, STP_RIGHT_CENTER);
        checkbox->Checked = LayerVisible(layer);
    }
    SetLayersMenuVisible(false);
}

CGumpWorldMap::~CGumpWorldMap()
= default;

int CGumpWorldMap::GetCurrentMap() const
{
    int map = m_Map;

    if (map == 0)
    {
        map = g_CurrentMap;
    }
    else
    {
        map--;
    }

    return map;
}

void CGumpWorldMap::SetLinkWithPlayer(bool val)
{
    m_LinkWithPlayer = val;
    m_Checkbox->Checked = val;
    m_MapData->MoveOnDrag = (m_LinkWithPlayer || g_CurrentMap == GetCurrentMap());
    WantRedraw = true;
}

void CGumpWorldMap::SetScale(int val)
{
    m_Scale = std::max(0, std::min(val, static_cast<int>(countof(m_Scales)) - 1));
    m_ComboboxScale->SelectedIndex = m_Scale;
    WantRedraw = true;
}

void CGumpWorldMap::SetMap(int val)
{
    m_Map = std::max(0, std::min(val, static_cast<int>(MAX_MAPS_COUNT)));
    m_ComboboxMap->SelectedIndex = m_Map;
    m_MapData->Index = GetCurrentMap();
    m_MapData->MoveOnDrag = (m_LinkWithPlayer || g_CurrentMap == m_MapData->Index);
    WantRedraw = true;
}

void CGumpWorldMap::CalculateGumpState()
{
    CGump::CalculateGumpState();

    if (g_GumpPressed)
    {
        if (g_PressedObject.LeftObject != nullptr &&
            ((CBaseGUI *)g_PressedObject.LeftObject)->Type == GOT_COMBOBOX)
        {
            g_GumpMovingOffset.Reset();

            if (Minimized)
            {
                g_GumpTranslate.X = (float)MinimizedX;
                g_GumpTranslate.Y = (float)MinimizedY;
            }
            else
            {
                g_GumpTranslate.X = (float)m_X;
                g_GumpTranslate.Y = (float)m_Y;
            }
        }
        else
        {
            WantRedraw = true;
        }
    }
}

void CGumpWorldMap::GetCurrentCenter(int &x, int &y, int &mouseX, int &mouseY) const
{
    x = -OffsetX + mouseX;
    y = -OffsetY + mouseY;

    int scale = m_Scale;

    if (scale == 0)
    {
        x /= 4;
        y /= 4;
    }
    else if (scale == 1)
    {
        x /= 2;
        y /= 2;
    }
    else if (scale > 2)
    {
        scale = m_Scales[scale];

        x *= scale;
        y *= scale;
    }
}

void CGumpWorldMap::ScaleOffsets(int newScale, int mouseX, int mouseY)
{
    int offsetX = 0;
    int offsetY = 0;

    GetCurrentCenter(offsetX, offsetY, mouseX, mouseY);

    int width = 0;
    int height = 0;

    m_Scale = newScale;

    GetScaledDimensions(width, height, offsetX, offsetY);

    offsetX = (Width / 2) - offsetX;
    if (offsetX > 0)
    {
        offsetX = 0;
    }

    offsetY = ((Height - 30) / 2) - offsetY;
    if (offsetY > 0)
    {
        offsetY = 0;
    }

    OffsetX = offsetX;
    OffsetY = offsetY;

    FixOffsets(OffsetX, OffsetY, Width, Height);
}

int CGumpWorldMap::ScaleCoordinate(int coordinate) const
{
    if (m_Scale < 2)
    {
        return coordinate * (4 >> m_Scale);
    }
    return coordinate / m_Scales[m_Scale];
}

void CGumpWorldMap::GetScaledDimensions(int &width, int &height, int &playerX, int &playerY)
{
    const auto &size = g_MapSize[GetCurrentMap()];
    width = ScaleCoordinate(size.Width);
    height = ScaleCoordinate(size.Height);
    playerX = ScaleCoordinate(playerX);
    playerY = ScaleCoordinate(playerY);
}

void CGumpWorldMap::FixOffsets(int &offsetX, int &offsetY, int &width, int &height)
{
    int mapWidth = 0;
    int mapHeight = 0;
    int playerX = 0;
    int playerY = 0;

    GetScaledDimensions(mapWidth, mapHeight, playerX, playerY);

    if (offsetX + mapWidth < width)
    {
        offsetX = width - mapWidth;
    }

    if (offsetY + mapHeight < height)
    {
        offsetY = height - mapHeight;
    }

    if (offsetX > 0)
    {
        offsetX = 0;
    }

    if (offsetY > 0)
    {
        offsetY = 0;
    }
}

// file-backed (web) or mapped (native): checksum through a bounded reader
// walk (chunked reads, one window fill per 64KB on web; a mapped copy on
// native - identical byte stream). One running whole-file CRC32: the chunk
// bytes feed a single zlib crc32 context, so the value is the file's real
// checksum regardless of the chunk boundaries (an XOR of per-chunk CRCs
// would depend on both)
static uint32_t crc32_checksum_filebacked(CMappedFile &file)
{
    if (!file.Loaded() || file.Size == 0)
    {
        return 0;
    }
    uLong crc = crc32(0l, Z_NULL, 0);
    std::vector<uint8_t> chunk;
    const size_t chunkSize = 64 * 1024;
    chunk.resize(std::min(size_t(file.Size), chunkSize));
    for (size_t off = 0; off < file.Size;)
    {
        const size_t n = std::min(size_t(file.Size) - off, chunk.size());
        file.Seek(off);
        file.ReadDataLE(chunk.data(), n);
        crc = crc32(crc, chunk.data(), uInt(n));
        off += n;
    }
    return uint32_t(crc);
}

void CGumpWorldMap::LoadMap(int map) const
{
    if (!Called || (!g_FileManager.m_MapUOP[map].Loaded() && !g_FileManager.m_MapMul[map].Loaded()) ||
        // the statics files may be plan-streamable rather than mapped (web);
        // the per-block walk below resolves through vfs_index_statics_block
        !vfs_map_files_present(map))
    {
        return;
    }

    if (g_MapTexture[map].Texture == RENDER_TEXTUREHANDLE_INVALID)
    {
        uint32_t worldCrc = 0;

        // the files checksum through the reader walk (one running whole-file
        // CRC32 each; per-file results combine by XOR - the cache name just
        // has to be deterministic per data state; empty/absent files add 0)
        if (g_FileManager.m_MapUOP[map].Loaded())
        {
            worldCrc = crc32_checksum_filebacked(g_FileManager.m_MapUOP[map]);
        }
        else
        {
            worldCrc = crc32_checksum_filebacked(g_FileManager.m_MapMul[map]);
        }

        // lane builds hash only the files they actually have: the
        // cache name just has to be deterministic per data state
        if (g_FileManager.m_StaticIdx[map].Loaded())
        {
            worldCrc ^= crc32_checksum_filebacked(g_FileManager.m_StaticIdx[map]);
        }
        if (g_FileManager.m_StaticMul[map].Loaded())
        {
            worldCrc ^= crc32_checksum_filebacked(g_FileManager.m_StaticMul[map]);
        }

        if (g_FileManager.m_MapMul[map].Loaded())
        {
            for (int i = 0; i < g_MapManager.PatchesCount; i++)
            {
                if (g_MapManager.m_MapPatchCount[i] != 0)
                {
                    worldCrc ^= crc32_checksum_filebacked(g_FileManager.m_MapDifl[i]);
                    worldCrc ^= crc32_checksum_filebacked(g_FileManager.m_MapDif[i]);
                }

                if (g_MapManager.m_StaticPatchCount[i] != 0)
                {
                    worldCrc ^= crc32_checksum_filebacked(g_FileManager.m_StaDifl[i]);
                    worldCrc ^= crc32_checksum_filebacked(g_FileManager.m_StaDifi[i]);
                }
            }
        }

        auto path = FilePath("data/worldmap%08X.xuo", worldCrc);
        bool fromFile = false;

        std::vector<uint16_t> buf;

        // cache-poisoning guard: a partial (cold-stream, web) render must
        // not poison the cache - skip it and recompute per open until the
        // lane delivered the file (native: the guard always passes, the
        // mapped files are whole by construction)
        const bool worldMapCacheable = g_FileManager.m_StaticMul[map].Loaded();
        if (worldMapCacheable && fs_path_exists(path))
        {
            fromFile = true;
            FILE *mapFile = fs_open(path, FS_READ);
            if (mapFile != nullptr)
            {
                fseek(mapFile, 0, SEEK_END);
                long size = ftell(mapFile) / sizeof(short);
                fseek(mapFile, 0, SEEK_SET);

                buf.resize(size, 0);

                if (buf.size() != size)
                {
                    Error(Client, "world map allocation failed (size: %ld)", size);
                    fs_close(mapFile);
                    return;
                }

                size_t read = fread(&buf[0], sizeof(short), size, mapFile);
                fs_close(mapFile);
                if (read != size)
                {
                    Error(Client, "reading world map file, need=%ld, read=%zi\n", size, read);
                    fromFile = false;
                }
                else
                {
                    Info(Client, "world map read from file");
                }
            }
            else
            {
                Error(Client, "error opening world map file: %s", fs_path_ascii(path));
            }
        }

        int wantSize = g_MapSize[map].Width * g_MapSize[map].Height;
        if (!fromFile)
        {
            buf.resize(wantSize, 0);

            if (buf.size() != wantSize)
            {
                Error(Client, "world map allocation failed (need size: %i)", wantSize);
                return;
            }

            int maxBlock = wantSize - 1;

            for (int bx = 0; bx < g_MapBlockSize[map].Width; bx++)
            {
                int mapX = (int)bx * 8;

                for (int by = 0; by < g_MapBlockSize[map].Height; by++)
                {
                    CIndexMap *indexMap = g_MapManager.GetIndex(map, (int)bx, (int)by);

                    if (indexMap == nullptr || !indexMap->HasMapBlock())
                    {
                        continue;
                    }

                    int mapY = (int)by * 8;
                    MAP_BLOCK info = {};

                    const MAP_BLOCK *mapBlock = vfs_index_map_block(indexMap);
                    if (mapBlock != nullptr)
                    {
                    int pos = 0;

                    for (int y = 0; y < 8; y++)
                    {
                        for (int x = 0; x < 8; x++)
                        {
                            const MAP_CELLS &cell = mapBlock->Cells[pos];
                            MAP_CELLS &infoCell = info.Cells[pos];
                            infoCell.TileID = cell.TileID;
                            infoCell.Z = cell.Z;
                            pos++;
                        }
                    }

                    const STATICS_BLOCK *sb = vfs_index_statics_block(indexMap);

                    if (sb != nullptr)
                    {
                        int count = indexMap->StaticCount;

                        for (int c = 0; c < count; c++)
                        {
                            const STATICS_BLOCK &staticBlock = sb[c];

                            if ((staticBlock.Color != 0u) && staticBlock.Color != 0xFFFF &&
                                !CRenderStaticObject::IsNoDrawTile(staticBlock.Color))
                            {
                                pos = (staticBlock.Y * 8) + staticBlock.X;
                                //if (pos > 64) continue;

                                MAP_CELLS &infoCell = info.Cells[pos];

                                if (infoCell.Z <= staticBlock.Z)
                                {
                                    infoCell.TileID = staticBlock.Color + 0x4000;
                                    infoCell.Z = staticBlock.Z;
                                }
                            }
                        }
                    }

                    pos = 0;

                    for (int y = 0; y < 8; y++)
                    {
                        int block = ((mapY + (int)y) * g_MapSize[map].Width) + mapX;

                        for (int x = 0; x < 8; x++)
                        {
                            uint16_t color =
                                0x8000 | uo_radar_color(info.Cells[pos].TileID);

                            buf[block] = color;

                            if (y < 7 && x < 7 && block < maxBlock)
                            {
                                buf[block + 1] = color;
                            }

                            block++;
                            pos++;
                        }
                    }
                    } // mapBlock != nullptr (web: cold stream lane skips the draw)
                }
            }

            if (worldMapCacheable)
            {
                fs_path_create(FilePath("data"));
                FILE *mapFile = fs_open(path, FS_WRITE); // "wb"
                if (mapFile != nullptr)
                {
                    size_t writen = fwrite(&buf[0], sizeof(short), buf.size(), mapFile);
                    fs_close(mapFile);
                    Error(Client, "writing world map file, need=%zi, writen=%zi\n", buf.size(), writen);
                }
            }
        }

        if (buf.size() == wantSize)
        {
            g_MapTexture[map].Width = g_MapSize[map].Width;
            g_MapTexture[map].Height = g_MapSize[map].Height;
            g_MapTexture[map].Texture = Render_CreateTexture2D(
                g_MapSize[map].Width,
                g_MapSize[map].Height,
                TextureGPUFormat::TextureGPUFormat_RGB5_A1,
                &buf[0],
                TextureFormat::TextureFormat_Unsigned_A1_BGR5);
            assert(g_MapTexture[map].Texture != RENDER_TEXTUREHANDLE_INVALID);
        }
        else
        {
            Error(
                Client,
                "world map build error: buffer=%zi, want=%i",
                buf.size(),
                g_MapSize[map].Width * g_MapSize[map].Height);
        }
    }
}

bool CGumpWorldMap::MarkerInsideMap(int x, int y) const
{
    return x >= MapLeft + MarkerRadius && y >= MapTop + MarkerRadius &&
           x < MapLeft + Width - MapInset - MarkerRadius &&
           y < MapTop + Height - MapInset - MarkerRadius;
}

void CGumpWorldMap::DrawOverlay() const
{
    const int facet = GetCurrentMap();
    const int left = MapLeft + m_MapData->OffsetX;
    const int top = MapTop + m_MapData->OffsetY;
    for (const auto &marker : s_Markers[facet])
    {
        const auto &position = marker.first;
        const int x = left + ScaleCoordinate(position.X);
        const int y = top + ScaleCoordinate(position.Y);
        if (LayerVisible(position.Layer) && MarkerInsideMap(x, y))
        {
            DrawMarker(x, y, position.Layer);
        }
    }

    if (g_Player != nullptr && facet == g_CurrentMap)
    {
        const int x = left + ScaleCoordinate(g_Player->GetX());
        const int y = top + ScaleCoordinate(g_Player->GetY());
        DrawMarkerRect(x - 5, y - 2, 11, 5, g_ColorBlack);
        DrawMarkerRect(x - 2, y - 5, 5, 11, g_ColorBlack);
        DrawMarkerRect(x - 3, y - 1, 7, 3, g_ColorWhite);
        DrawMarkerRect(x - 1, y - 3, 3, 7, g_ColorWhite);
    }
    RenderAdd_SetColor(g_renderCmdList, SetColorCmd{ g_ColorWhite });
}

void CGumpWorldMap::InitToolTip()
{
    if (g_SelectedObject.Object != m_MapData || m_MapMoving)
    {
        return;
    }

    const int mouseX = g_MouseManager.Position.X - m_X;
    const int mouseY = g_MouseManager.Position.Y - m_Y;
    const int left = MapLeft + m_MapData->OffsetX;
    const int top = MapTop + m_MapData->OffsetY;
    wstr_t label;
    int nearest = MarkerRadius * MarkerRadius + 1;
    for (const auto &marker : s_Markers[GetCurrentMap()])
    {
        const auto &position = marker.first;
        const auto &name = marker.second;
        const int x = left + ScaleCoordinate(position.X);
        const int y = top + ScaleCoordinate(position.Y);
        if (!LayerVisible(position.Layer) || !MarkerInsideMap(x, y))
        {
            continue;
        }
        const int dx = mouseX - x;
        const int dy = mouseY - y;
        const int distance = dx * dx + dy * dy;
        if (distance < nearest)
        {
            nearest = distance;
            label = name;
        }
        else if (distance == nearest && label.find(name) == wstr_t::npos && label.length() < 120)
        {
            label += L" / ";
            label += name;
        }
    }
    if (g_ToolTip.m_Object == m_MapData && g_ToolTip.Data != label)
    {
        g_ToolTip.Reset();
    }
    if (!label.empty())
    {
        g_ToolTip.Set(label, 220);
    }
}

void CGumpWorldMap::GenerateFrame()
{
    m_NameText->Visible = g_Player != nullptr && GetCurrentMap() == g_CurrentMap;
    if (m_NameText->Visible)
    {
        m_NameText->SetX(
            MapLeft + m_MapData->OffsetX + ScaleCoordinate(g_Player->GetX()) -
            m_NameText->m_Texture.Width / 2);
        m_NameText->SetY(MapTop + m_MapData->OffsetY + ScaleCoordinate(g_Player->GetY()) - 24);
    }
    CGump::GenerateFrame();
}

void CGumpWorldMap::PrepareContent()
{
    CurrentOffsetX = OffsetX;
    CurrentOffsetY = OffsetY;

    int map = GetCurrentMap();

    LoadMap(map);
    if (m_MapData->Index != map)
    {
        m_MapData->Index = map;
        m_MapData->MoveOnDrag = (m_LinkWithPlayer || g_CurrentMap == map);
        WantRedraw = true;
    }

    int mapWidth = 0;
    int mapHeight = 0;
    int playerX = 0;
    int playerY = 0;

    if (g_Player != nullptr)
    {
        playerX = g_Player->GetX();
        playerY = g_Player->GetY();
    }

    GetScaledDimensions(mapWidth, mapHeight, playerX, playerY);

    m_MapData->Width = mapWidth;
    m_MapData->Height = mapHeight;

    int oldX = CurrentOffsetX;
    int oldY = CurrentOffsetY;

    if (m_LinkWithPlayer && g_CurrentMap == map && g_Player != nullptr)
    {
        CurrentOffsetX = (Width / 2) - MapLeft - playerX;

        if (CurrentOffsetX > 0)
        {
            CurrentOffsetX = 0;
        }

        CurrentOffsetY = ((Height - 30) / 2) - MapTop - playerY;

        if (CurrentOffsetY > 0)
        {
            CurrentOffsetY = 0;
        }

        FixOffsets(CurrentOffsetX, CurrentOffsetY, Width, Height);

        if (OffsetX != CurrentOffsetX || OffsetY != CurrentOffsetY)
        {
            OffsetX = CurrentOffsetX;
            OffsetY = CurrentOffsetY;

            WantRedraw = true;
        }
    }
    else if (m_MapMoving)
    {
        CPoint2Di offset = g_MouseManager.LeftDroppedOffset();

        CurrentOffsetX += offset.X;
        CurrentOffsetY += offset.Y;

        if (CurrentOffsetX > 0)
        {
            CurrentOffsetX = 0;
        }

        if (CurrentOffsetY > 0)
        {
            CurrentOffsetY = 0;
        }

        FixOffsets(CurrentOffsetX, CurrentOffsetY, Width, Height);
    }

    m_MapData->OffsetX = CurrentOffsetX;
    m_MapData->OffsetY = CurrentOffsetY;

    if (oldX != CurrentOffsetX || oldY != CurrentOffsetY)
    {
        WantRedraw = true;
    }
}

void CGumpWorldMap::OnLeftMouseButtonDown()
{
    CGump::OnLeftMouseButtonDown();

    if (g_PressedObject.LeftObject == m_MapData)
    {
        SetLayersMenuVisible(false);
        if (m_LinkWithPlayer && g_CurrentMap == GetCurrentMap())
        {
            // dragging the map breaks the link (and re-enables map panning)
            SetLinkWithPlayer(false);
        }
        if (!m_LinkWithPlayer || g_CurrentMap != GetCurrentMap())
        {
            m_MapData->MoveOnDrag = false;
            m_MapMoving = true;
        }
    }
}

void CGumpWorldMap::OnLeftMouseButtonUp()
{
    CGump::OnLeftMouseButtonUp();

    if (g_PressedObject.LeftObject == m_MapData)
    {
        if (m_MapMoving)
        {
            CPoint2Di offset = g_MouseManager.LeftDroppedOffset();
            OffsetX += offset.X;
            OffsetY += offset.Y;
            FixOffsets(OffsetX, OffsetY, Width, Height);
        }

        m_MapMoving = false;
    }
}

void CGumpWorldMap::GUMP_BUTTON_EVENT_C
{
    if (serial == ID_GWM_MINIMIZE)
    {
        Minimized = true;
        SetLayersMenuVisible(false);
        Page = 1;
        WantUpdateContent = true;
    }
}

void CGumpWorldMap::SetLayersMenuVisible(bool visible)
{
    if (m_LayersMenu->Visible != visible)
    {
        m_LayersToggle->Checked = visible;
        m_LayersMenu->Visible = visible;
        m_LayersMenu->Enabled = visible;
        WantRedraw = true;
    }
}

void CGumpWorldMap::GUMP_CHECKBOX_EVENT_C
{
    if (serial == ID_GWM_LINK_WITH_PLAYER)
    {
        SetLinkWithPlayer(state);
    }
    else if (serial == ID_GWM_LAYERS)
    {
        SetLayersMenuVisible(state);
    }
    else if (serial >= ID_GWM_LAYER_FIRST &&
             serial < ID_GWM_LAYER_FIRST + static_cast<int>(LayerCount))
    {
        const auto bit = static_cast<uint16_t>(1u << (serial - ID_GWM_LAYER_FIRST));
        if (state)
        {
            g_ConfigManager.AtlasLayers |= bit;
        }
        else
        {
            g_ConfigManager.AtlasLayers &= ~bit;
        }
        WantRedraw = true;
        g_Game.RequestDesktopSave();
    }
}

void CGumpWorldMap::GUMP_COMBOBOX_SELECTION_EVENT_C
{
    if (serial >= ID_GWM_SCALE_LIST)
    {
        int index = serial - ID_GWM_SCALE_LIST;

        ScaleOffsets(index, (Width / 2), ((Height - 30) / 2));
    }
    else if (serial >= ID_GWM_MAP_LIST)
    {
        int index = serial - ID_GWM_MAP_LIST;

        int mapTest = index;

        if (mapTest == 0)
        {
            mapTest = g_CurrentMap;
        }
        else
        {
            mapTest--;
        }

        TRACE(Renderer, "g_MapTexture[mapTest].Texture = %i", g_MapTexture[mapTest].Texture);
        if (g_MapTexture[mapTest].Texture == RENDER_TEXTUREHANDLE_INVALID)
        {
            LoadMap(mapTest);
        }

        if (g_MapTexture[mapTest].Texture != RENDER_TEXTUREHANDLE_INVALID)
        {
            if (mapTest != m_Map)
            {
                OffsetX = 0;
                OffsetY = 0;
            }

            SetMap(index);
        }
        else
        {
            m_ComboboxMap->SelectedIndex = m_Map;
        }

        m_MapData->MoveOnDrag = (m_LinkWithPlayer || g_CurrentMap == GetCurrentMap());
    }

    int width = 0;
    int height = 0;
    int playerX = g_Player->GetX();
    int playerY = g_Player->GetY();

    GetScaledDimensions(width, height, playerX, playerY);

    m_MapData->Width = width;
    m_MapData->Height = height;
}

bool CGumpWorldMap::OnLeftMouseButtonDoubleClick()
{
    bool result = false;

    if (Page == 1)
    {
        Minimized = false;
        Page = 2;
        WantRedraw = true;

        result = true;
    }

    return result;
}

void CGumpWorldMap::OnMidMouseButtonScroll(bool up)
{
    if (!Minimized && !g_MouseManager.LeftButtonPressed && !g_MouseManager.RightButtonPressed &&
        g_Game.PolygonePixelsInXY(m_X + 8, m_Y + 31, Width - 16, Height - 16))
    {
        int ofs = 0;

        if (!up && m_Scale > 0)
        {
            ofs = -1;
        }
        else if (up && m_Scale < 6)
        {
            ofs = 1;
        }

        if (ofs != 0)
        {
            m_ComboboxScale->SelectedIndex += ofs;
            int mouseX = (Width / 2);         //g_MouseX - X + 8;
            int mouseY = ((Height - 30) / 2); //g_MouseY - Y + 31;

            ScaleOffsets(m_Scale + ofs, mouseX, mouseY);
            WantRedraw = true;

            int width = 0;
            int height = 0;
            int playerX = g_Player->GetX();
            int playerY = g_Player->GetY();

            GetScaledDimensions(width, height, playerX, playerY);

            m_MapData->Width = width;
            m_MapData->Height = height;
        }
    }
}

void CGumpWorldMap::UpdateSize()
{
    int screenX, screenY;
    GetDisplaySize(&screenX, &screenY);
    screenX -= 50;
    screenY -= 50;

    if (Height < MIN_WORLD_MAP_HEIGHT)
    {
        Height = MIN_WORLD_MAP_HEIGHT;
    }

    if (Height >= screenX)
    {
        Height = screenX;
    }

    if (Width < MIN_WORLD_MAP_WIDTH)
    {
        Width = MIN_WORLD_MAP_WIDTH;
    }

    if (Width >= screenY)
    {
        Width = screenY;
    }

    FixOffsets(OffsetX, OffsetY, Width, Height);
    m_Minimizer->SetX((Width / 2) + 20);
    m_Background->Width = Width;
    m_Background->Height = Height;
    m_Resizer->SetX(Width - 8);
    m_Resizer->SetY(Height + 13);
    Text->SetX(Width - Text->m_Texture.Width);
    m_Checkbox->SetX(Text->GetX() - 26);
    m_Scissor->Width = Width - 16;
    m_Scissor->Height = Height - 16;
    WantRedraw = true;
    WantUpdateContent = true;
}

void CGumpWorldMap::GUMP_RESIZE_START_EVENT_C
{
    m_StartResizeWidth = Width;
    m_StartResizeHeight = Height;
}

void CGumpWorldMap::GUMP_RESIZE_EVENT_C
{
    if ((m_StartResizeWidth != 0) && (m_StartResizeHeight != 0))
    {
        CPoint2Di offset = g_MouseManager.LeftDroppedOffset();
        Width = m_StartResizeWidth + offset.X;
        Height = m_StartResizeHeight + offset.Y;
        UpdateSize();
    }
}

void CGumpWorldMap::GUMP_RESIZE_END_EVENT_C
{
    m_StartResizeWidth = 0;
    m_StartResizeHeight = 0;
}
