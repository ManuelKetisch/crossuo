// SPDX-License-Identifier: AGPL-3.0-or-later

#include "atlas_tools.h"

#if defined(XUO_ASSISTANT)

#include "mapwindow.h"
#include "AssetViewer/AssetGrid.h"
#include "CrossUO.h"
#include "Gumps/AtlasPlaces.h"
#include "GameObjects/GameItem.h"
#include "Managers/ConfigManager.h"
#include "Party.h"
#include "Network/Packets.h"
#include "Network/ModernProtocol.h"
#include <common/fs.h>
#include <xuocore/uodata.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <set>

namespace xuoassist
{
namespace
{

constexpr int IconSize = 22;
constexpr size_t NewPlace = std::numeric_limits<size_t>::max();
constexpr size_t MaxSearchResults = 500;

bool s_PlacesOpen = false;
bool s_EditPlace = false;
size_t s_EditIndex = NewPlace;
Atlas::Place s_Draft;
char s_Name[129] = {};
char s_Category[129] = {};
char s_Collection[129] = {};
char s_Search[129] = {};
char s_FilePath[1024] = {};
char s_ExportCollection[129] = {};
char s_PartyChat[129] = {};
char s_RallyLabel[64] = "Rally point";
uint32_t s_PartyLeader = 0;
uint32_t s_PartyPollAt = 0;
uint32_t s_NextStructureSurvey = 0;
astr_t s_Feedback;
bool s_HasDestination = false;
Atlas::Place s_Destination;

bool LayerVisible(size_t layer)
{
    return (g_ConfigManager.AtlasLayers & (1u << layer)) != 0;
}

bool PlaceVisible(const Atlas::Place &place)
{
    return Atlas::IsCategoryVisible(place.Category) && Atlas::IsCollectionVisible(place.Collection);
}

void BeginEdit(size_t index, const Atlas::Place &place)
{
    s_EditPlace = true;
    s_EditIndex = index;
    s_Draft = place;
    std::snprintf(s_Name, sizeof(s_Name), "%s", place.Name.c_str());
    std::snprintf(s_Category, sizeof(s_Category), "%s", place.Category.c_str());
    std::snprintf(s_Collection, sizeof(s_Collection), "%s", place.Collection.c_str());
    s_Feedback.clear();
}

bool DrawGameArt(ImDrawList *draw, const ImVec2 &center, uint16_t graphic, int size)
{
    if (graphic == 0)
    {
        return false;
    }
    const auto texture = AssetGrid_AcquireThumb(AssetTextureKind::Static, graphic, size);
    if (texture.GetTexID() == ImTextureID_Invalid)
    {
        return false;
    }
    const float half = size * .5f;
    draw->AddImage(
        texture, ImVec2(center.x - half, center.y - half), ImVec2(center.x + half, center.y + half));
    return true;
}

void DrawText(ImDrawList *draw, ImVec2 pos, const astr_t &label, ImU32 color, float size = 0.0f)
{
    if (size <= 0)
    {
        size = ImGui::GetFontSize();
    }
    const auto p = ImVec2(pos.x + 1, pos.y + 1);
    draw->AddText(ImGui::GetFont(), size, p, IM_COL32_BLACK, label.c_str());
    draw->AddText(ImGui::GetFont(), size, pos, color, label.c_str());
}

void DrawPlaceEditor()
{
    ImGui::SeparatorText(s_EditIndex == NewPlace ? "New place" : "Edit place");
    ImGui::InputText("Name", s_Name, sizeof(s_Name));
    ImGui::InputText("Category", s_Category, sizeof(s_Category));
    ImGui::InputText("Collection", s_Collection, sizeof(s_Collection));
    ImGui::Combo("Facet", &s_Draft.Facet, g_FacetName, MAX_MAPS_COUNT);
    ImGui::InputInt("X", &s_Draft.X);
    ImGui::InputInt("Y", &s_Draft.Y);
    ImGui::InputScalar("Item art ID", ImGuiDataType_U16, &s_Draft.Graphic, nullptr, nullptr,
                       "%04X", ImGuiInputTextFlags_CharsHexadecimal);
    if (ImGui::BeginCombo("Game art", "Choose a sign or item"))
    {
        for (const auto &layer : Atlas::Layers())
        {
            if (ImGui::Selectable(layer.Name, s_Draft.Graphic == layer.Graphic))
            {
                s_Draft.Graphic = layer.Graphic;
            }
        }
        if (ImGui::Selectable("Recall rune", s_Draft.Graphic == 0x1F14))
        {
            s_Draft.Graphic = 0x1F14;
        }
        ImGui::EndCombo();
    }
    ImVec4 color = ImGui::ColorConvertU32ToFloat4(s_Draft.Color);
    if (ImGui::ColorEdit4("Label color", &color.x, ImGuiColorEditFlags_NoInputs))
    {
        s_Draft.Color = ImGui::ColorConvertFloat4ToU32(color);
    }
    ImGui::SliderInt("Label size", &s_Draft.FontSize, 8, 32);
    ImGui::SliderInt("Hide beyond tiles per pixel", &s_Draft.MaxTilesPerPixel, 1, 64);
    if (ImGui::Button("Save place"))
    {
        s_Draft.Name = s_Name;
        s_Draft.Category = s_Category;
        s_Draft.Collection = s_Collection;
        if (Atlas::SavePlace(s_EditIndex, s_Draft))
        {
            s_EditPlace = false;
            s_Feedback = "Place saved.";
        }
        else
        {
            s_Feedback = "Could not save. Check the name and facet coordinates.";
        }
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel edit"))
    {
        s_EditPlace = false;
    }
}

struct PlaceResult
{
    int Facet;
    int X;
    int Y;
    astr_t Name;
    astr_t Category;
    astr_t Collection;
    size_t LocalIndex;
    int Distance;
};

void DrawPlaceSearch(const int facet, const int cx, const int cy)
{
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##search", "Search names, categories or collections", s_Search, sizeof(s_Search));
    static bool allFacets = false;
    ImGui::Checkbox("All facets", &allFacets);
    ImGui::SameLine();
    static bool nearest = true;
    ImGui::Checkbox("Nearest first", &nearest);
    ImGui::SameLine();
    if (ImGui::Button("Add at map center"))
    {
        AtlasTools_AddPlace(facet, cx, cy);
    }

    if (ImGui::CollapsingHeader("Go to coordinates"))
    {
        static int targetFacet = 0;
        static int target[2] = {};
        if (ImGui::Button("Use map center"))
        {
            targetFacet = facet;
            target[0] = cx;
            target[1] = cy;
        }
        ImGui::Combo("Facet", &targetFacet, g_FacetName, MAX_MAPS_COUNT);
        ImGui::InputInt2("X and Y", target);
        const bool valid = target[0] >= 0 && target[1] >= 0 &&
            target[0] < g_MapSize[targetFacet].Width && target[1] < g_MapSize[targetFacet].Height;
        ImGui::BeginDisabled(!valid);
        if (ImGui::Button("Center atlas"))
        {
            MapWindow_Locate(targetFacet, target[0], target[1]);
        }
        ImGui::SameLine();
        if (ImGui::Button("Set destination"))
        {
            AtlasTools_SetDestination(targetFacet, target[0], target[1], "Destination");
        }
        ImGui::EndDisabled();
    }
    std::vector<PlaceResult> results;
    const auto query = str_lower(astr_t(s_Search));
    const auto add = [&](int map, int x, int y, const astr_t &name, const astr_t &category,
                         const astr_t &collection, size_t index) {
        if ((!allFacets && map != facet) ||
            (!query.empty() && str_lower(name).find(query) == astr_t::npos &&
             str_lower(category).find(query) == astr_t::npos &&
             str_lower(collection).find(query) == astr_t::npos))
        {
            return;
        }
        const int distance = map == facet ? Atlas::Distance(cx, cy, x, y) : std::numeric_limits<int>::max();
        results.push_back({ map, x, y, name, category, collection, index, distance });
    };

    for (int map = 0; map < MAX_MAPS_COUNT; ++map)
    {
        if (!allFacets && map != facet)
        {
            continue;
        }
        for (const auto &marker : Atlas::ServerMarkers(map))
        {
            const auto &position = marker.first;
            if (LayerVisible(position.Layer))
            {
                add(map, position.X, position.Y, str_from(marker.second),
                    Atlas::Layers()[position.Layer].Name,
                    position.Layer == 7 || position.Layer == 8 ? "Discoveries" : "Shard places",
                    NewPlace);
            }
        }
    }
    const auto &places = Atlas::LocalPlaces();
    for (size_t i = 0; i < places.size(); ++i)
    {
        const auto &place = places[i];
        if (PlaceVisible(place))
        {
            add(place.Facet, place.X, place.Y, place.Name, place.Category, place.Collection, i);
        }
    }
    std::sort(results.begin(), results.end(), [](const PlaceResult &a, const PlaceResult &b) {
        if (nearest && a.Distance != b.Distance)
        {
            return a.Distance < b.Distance;
        }
        return a.Name < b.Name;
    });

    const float height = s_EditPlace ? 155.f : 290.f;
    if (ImGui::BeginTable("##places", 5, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg |
        ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_Resizable, ImVec2(0, height)))
    {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Place");
        ImGui::TableSetupColumn("Category / collection");
        ImGui::TableSetupColumn("Facet / coordinates");
        ImGui::TableSetupColumn("Tiles", ImGuiTableColumnFlags_WidthFixed, 45.f);
        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 122.f);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(std::min(results.size(), MaxSearchResults)));
        while (clipper.Step())
        {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
            {
                const auto &result = results[i];
                ImGui::PushID(i);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                if (ImGui::Selectable(result.Name.c_str()))
                {
                    MapWindow_Locate(result.Facet, result.X, result.Y);
                }
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(result.Category.c_str());
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("%s", result.Collection.c_str());
                }
                ImGui::TableNextColumn();
                const auto coordinates =
                    Atlas::FormatCoordinates(result.Facet, result.X, result.Y, Atlas::Settings().Sextant);
                ImGui::Text("%s  %s", g_FacetName[result.Facet], coordinates.c_str());
                ImGui::TableNextColumn();
                if (result.Distance != std::numeric_limits<int>::max())
                {
                    ImGui::Text("%d", result.Distance);
                }
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Guide"))
                {
                    AtlasTools_SetDestination(result.Facet, result.X, result.Y, result.Name);
                }
                if (result.LocalIndex < places.size())
                {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Edit"))
                    {
                        BeginEdit(result.LocalIndex, places[result.LocalIndex]);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Remove"))
                    {
                        ImGui::OpenPopup("Remove place?");
                    }
                    if (ImGui::BeginPopup("Remove place?"))
                    {
                        if (ImGui::MenuItem("Remove saved place"))
                        {
                            s_Feedback = Atlas::RemovePlace(result.LocalIndex)
                                ? "Place removed." : "Could not remove place.";
                            s_EditPlace = false;
                            ImGui::CloseCurrentPopup();
                            ImGui::EndPopup();
                            ImGui::PopID();
                            clipper.End();
                            ImGui::EndTable();
                            return;
                        }
                        ImGui::EndPopup();
                    }
                }
                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
    if (results.size() > MaxSearchResults)
    {
        ImGui::TextDisabled("Showing %zu of %zu results. Narrow the search to see others.",
            MaxSearchResults, results.size());
    }
    if (s_EditPlace)
    {
        DrawPlaceEditor();
    }
}

void DrawFiles()
{
    ImGui::InputTextWithHint("##file", "Path to a UOAM .MAP or exported Atlas file", s_FilePath, sizeof(s_FilePath));
    if (ImGui::Button("Import places") && s_FilePath[0] != 0)
    {
        const int count = Atlas::ImportPlaces(fs_path_from(s_FilePath));
        s_Feedback = count >= 0
            ? "Imported " + std::to_string(count) + " places." : "Could not import this file.";
    }
    ImGui::SameLine();
    if (ImGui::Button("Export to new file") && s_FilePath[0] != 0)
    {
        s_Feedback = Atlas::ExportPlaces(fs_path_from(s_FilePath), s_ExportCollection)
            ? "Places exported." : "Could not write a new file at that path.";
    }
    ImGui::InputTextWithHint("Export collection", "Leave blank for all collections",
        s_ExportCollection, sizeof(s_ExportCollection));
}

void DrawPlayers(int facet, int x, int y)
{
    if (ImGui::Button("Manage party"))
    {
        g_Game.OpenPartyManifest();
    }
    for (int i = 0; i < 10; ++i)
    {
        auto &member = g_Party.Member[i];
        if (member.Serial == 0 || member.Serial == g_PlayerSerial)
        {
            continue;
        }
        ImGui::PushID(i);
        const auto name = member.GetName(i);
        if (ImGui::Button("Follow"))
        {
            MapWindow_Follow(member.Serial);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted(name.c_str());
        ImGui::PopID();
    }
    if (g_Party.Leader != 0 && ModernProtocol::HasCap(ModernProtocol::Cap_AtlasFeatures))
    {
        ImGui::SeparatorText("Party navigation");
        ImGui::InputText("Rally label", s_RallyLabel, sizeof(s_RallyLabel));
        if (ImGui::Button("Share map center"))
        {
            s_Feedback = Atlas::ShareRally(facet, x, y, s_RallyLabel)
                ? "Rally point shared." : "Use a short rally label and a valid map location.";
        }
        if (Atlas::GetPartyRally().Active)
        {
            ImGui::SameLine();
            if (ImGui::Button("Clear rally point"))
            {
                Atlas::ClearRally();
            }
            ImGui::SameLine();
            if (ImGui::Button("Locate rally point"))
            {
                const auto &position = Atlas::GetPartyRally().Position;
                MapWindow_Locate(position.Facet, position.X, position.Y);
            }
        }

        const auto &distress = Atlas::PartyDistress();
        const bool active = std::any_of(distress.begin(), distress.end(), [](const Atlas::PartyPosition &point) {
            return point.Serial == g_PlayerSerial;
        });
        if (ImGui::Button(active ? "Clear distress signal" : "Signal distress"))
        {
            Atlas::SetDistress(!active);
        }
    }
    if (g_Party.Leader != 0)
    {
        ImGui::SeparatorText("Party chat");
        if (ImGui::BeginChild("##partyHistory", ImVec2(0, 150), ImGuiChildFlags_Borders))
        {
            for (const auto &message : Atlas::PartyChat())
            {
                ImGui::TextWrapped("%s", message.c_str());
            }
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY())
            {
                ImGui::SetScrollHereY(1.0f);
            }
        }
        ImGui::EndChild();
        if (ImGui::InputTextWithHint("##partyChat", "Send party chat", s_PartyChat,
            sizeof(s_PartyChat), ImGuiInputTextFlags_EnterReturnsTrue) && s_PartyChat[0])
        {
            const auto message = wstr_from(s_PartyChat);
            CPacketPartyMessage(message.c_str(), message.size()).Send();
            s_PartyChat[0] = 0;
        }
    }
}
} // namespace

ImVec2 AtlasViewport::Project(int x, int y) const
{
    const ImVec2 center(TopLeft.x + int(Size.x) / 2, TopLeft.y + int(Size.y) / 2);
    const float dx = float(x - View.CX);
    const float dy = float(y - View.CY);
    return View.Rotated
        ? ImVec2(center.x + (dx - dy) / View.Scale, center.y + (dx + dy) / View.Scale)
        : ImVec2(center.x + dx / View.Scale, center.y + dy / View.Scale);
}

CPoint2Di AtlasViewport::Unproject(const ImVec2 &screen) const
{
    const float dx = (screen.x - TopLeft.x - int(Size.x) / 2) * View.Scale;
    const float dy = (screen.y - TopLeft.y - int(Size.y) / 2) * View.Scale;
    const int x = View.CX + static_cast<int>(std::lround(View.Rotated ? (dx + dy) / 2 : dx));
    const int y = View.CY + static_cast<int>(std::lround(View.Rotated ? (dy - dx) / 2 : dy));
    return CPoint2Di(x, y);
}

bool AtlasViewport::Contains(const ImVec2 &screen) const
{
    return screen.x >= TopLeft.x && screen.x < TopLeft.x + Size.x &&
           screen.y >= TopLeft.y && screen.y < TopLeft.y + Size.y;
}

void AtlasTools_OpenPlaces()
{
    s_PlacesOpen = true;
}

void AtlasTools_AddPlace(int facet, int x, int y)
{
    Atlas::Place draft;
    draft.Facet = facet;
    draft.X = x;
    draft.Y = y;
    BeginEdit(NewPlace, draft);
    AtlasTools_OpenPlaces();
}

void AtlasTools_SetDestination(int facet, int x, int y, const astr_t &name)
{
    s_HasDestination = true;
    s_Destination.Facet = facet;
    s_Destination.X = x;
    s_Destination.Y = y;
    s_Destination.Name = name;
}

void AtlasTools_DrawLayers()
{
    const auto &layers = Atlas::Layers();
    for (size_t i = 0; i < layers.size(); ++i)
    {
        bool visible = LayerVisible(i);
        if (ImGui::Checkbox(layers[i].Name, &visible))
        {
            const auto bit = static_cast<uint16_t>(1u << i);
            g_ConfigManager.AtlasLayers = visible
                ? g_ConfigManager.AtlasLayers | bit : g_ConfigManager.AtlasLayers & ~bit;
            g_Game.RequestDesktopSave();
        }
        ImGui::SameLine();
        const auto texture = AssetGrid_AcquireThumb(AssetTextureKind::Static, layers[i].Graphic, 16);
        if (texture.GetTexID() != ImTextureID_Invalid)
        {
            ImGui::Image(texture, ImVec2(16, 16));
        }
    }
    std::set<astr_t> categories;
    std::set<astr_t> collections;
    for (const auto &place : Atlas::LocalPlaces())
    {
        categories.insert(place.Category);
        collections.insert(place.Collection);
    }
    if (!categories.empty())
    {
        ImGui::SeparatorText("Custom categories");
        ImGui::PushID("categories");
        for (const auto &category : categories)
        {
            bool visible = Atlas::IsCategoryVisible(category);
            if (ImGui::Checkbox(category.c_str(), &visible))
            {
                Atlas::SetCategoryVisible(category, visible);
            }
        }
        ImGui::PopID();
    }
    if (!collections.empty())
    {
        ImGui::SeparatorText("Collections");
        ImGui::PushID("collections");
        for (const auto &collection : collections)
        {
            bool visible = Atlas::IsCollectionVisible(collection);
            if (ImGui::Checkbox(collection.c_str(), &visible))
            {
                Atlas::SetCollectionVisible(collection, visible);
            }
        }
        ImGui::PopID();
    }
}

void AtlasTools_DrawDisplayOptions()
{
    auto &settings = Atlas::Settings();
    bool changed = ImGui::MenuItem("Place icons", nullptr, &settings.Icons);
    changed |= ImGui::MenuItem("Place labels", nullptr, &settings.Labels);
    changed |= ImGui::MenuItem("Compass", nullptr, &settings.Compass);
    changed |= ImGui::MenuItem("Map center crosshair", nullptr, &settings.Cursor);
    changed |= ImGui::MenuItem("Sextant coordinates", nullptr, &settings.Sextant);
    changed |= ImGui::MenuItem("Game view range", nullptr, &settings.GameExtent);
    changed |= ImGui::MenuItem("Nearby houses and boats", nullptr, &settings.Houses);
    changed |= ImGui::MenuItem("Remember houses I pass", nullptr, &settings.RememberHouses);
    if (changed)
    {
        Atlas::Save();
    }
    if (s_HasDestination && ImGui::MenuItem("Clear destination"))
    {
        s_HasDestination = false;
    }
}

void AtlasTools_DrawPlaces(int facet, int x, int y)
{
    if (!s_PlacesOpen)
    {
        return;
    }

    ImGui::SetNextWindowSize(ImVec2(720, 480), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Atlas places", &s_PlacesOpen))
    {
        if (ImGui::BeginTabBar("##atlasTools"))
        {
            if (ImGui::BeginTabItem("Places", nullptr, s_EditPlace ? ImGuiTabItemFlags_SetSelected : 0))
            {
                DrawPlaceSearch(facet, x, y);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Layers"))
            {
                AtlasTools_DrawLayers();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Files"))
            {
                DrawFiles();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Players"))
            {
                DrawPlayers(facet, x, y);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        if (!s_Feedback.empty())
        {
            ImGui::TextWrapped("%s", s_Feedback.c_str());
        }
    }
    ImGui::End();
}

void AtlasTools_DrawOverlay(const AtlasViewport &viewport, bool hovered)
{
    auto *draw = ImGui::GetWindowDrawList();
    const auto &view = viewport.View;
    const auto &settings = Atlas::Settings();
    if (s_PartyLeader != g_Party.Leader)
    {
        s_PartyLeader = g_Party.Leader;
        s_PartyPollAt = g_Ticks;
    }
    if (s_PartyLeader != 0 && static_cast<int32_t>(g_Ticks - s_PartyPollAt) >= 0)
    {
        Atlas::QueryParty();
        s_PartyPollAt = g_Ticks + 2000;
    }
    const auto mouse = ImGui::GetIO().MousePos;
    const ImVec2 top = viewport.TopLeft;
    const ImVec2 bottom(top.x + viewport.Size.x, top.y + viewport.Size.y);
    draw->PushClipRect(top, bottom, true);

    astr_t tooltip;
    float nearest = float(IconSize * IconSize) / 4;
    const auto placeAt = [&](int x, int y, uint16_t graphic, const astr_t &label,
                             ImU32 color, float labelSize) {
        const auto point = viewport.Project(x, y);
        if (!viewport.Contains(point))
        {
            return;
        }
        const bool drawn = settings.Icons && DrawGameArt(draw, point, graphic, IconSize);
        if (settings.Labels)
        {
            if (!drawn)
            {
                draw->AddCircleFilled(point, 2, color);
            }
            DrawText(draw, ImVec2(point.x + IconSize * .5f + 2, point.y - labelSize * .5f),
                label, color, labelSize);
        }
        if (hovered)
        {
            const float dx = point.x - mouse.x;
            const float dy = point.y - mouse.y;
            const float squared = dx * dx + dy * dy;
            if (squared < nearest)
            {
                nearest = squared;
                tooltip = label;
            }
            else if (squared == nearest && tooltip.find(label) == astr_t::npos && tooltip.size() < 120)
            {
                if (!tooltip.empty()) tooltip += " / ";
                tooltip += label;
            }
        }
    };

    const auto p1 = viewport.Unproject(top);
    const auto p2 = viewport.Unproject(ImVec2(bottom.x, top.y));
    const auto p3 = viewport.Unproject(bottom);
    const auto p4 = viewport.Unproject(ImVec2(top.x, bottom.y));
    const auto minX = std::max(0, std::min({ p1.X, p2.X, p3.X, p4.X }));
    const auto maxX = std::max({ p1.X, p2.X, p3.X, p4.X });
    const auto &markers = Atlas::ServerMarkers(view.Map);
    for (auto it = markers.lower_bound({ static_cast<uint16_t>(minX), 0, 0 });
         it != markers.end() && it->first.X <= maxX; ++it)
    {
        const auto &position = it->first;
        if (LayerVisible(position.Layer) &&
            viewport.Contains(viewport.Project(position.X, position.Y)))
        {
            placeAt(position.X, position.Y, Atlas::MarkerGraphic(position.Layer, it->second),
                str_from(it->second), IM_COL32_WHITE, ImGui::GetFontSize());
        }
    }
    for (const auto &place : Atlas::LocalPlaces())
    {
        if (place.Facet == view.Map && view.Scale <= place.MaxTilesPerPixel && PlaceVisible(place))
        {
            placeAt(place.X, place.Y, place.Graphic, place.Name, place.Color, float(place.FontSize));
        }
    }

    const auto center = viewport.Project(view.CX, view.CY);
    if (settings.Cursor)
    {
        draw->AddCircle(center, 7, IM_COL32(255, 255, 255, 140), 16);
    }
    if (settings.Compass)
    {
        const ImVec2 compass(bottom.x - 24, top.y + 32);
        const ImVec2 north(compass.x + (view.Rotated ? 12.f : 0.f), compass.y - 12.f);
        draw->AddLine(compass, north, IM_COL32_WHITE, 2.0f);
        DrawText(draw, ImVec2(north.x - 5, north.y - 15), "N", IM_COL32_WHITE);
    }
    if (settings.GameExtent && g_Player && g_CurrentMap == view.Map)
    {
        const int range = g_ConfigManager.GetEffectiveVisualViewRange();
        const int x = g_Player->GetX(), y = g_Player->GetY();
        const ImVec2 corners[] = { viewport.Project(x - range, y - range),
            viewport.Project(x + range, y - range), viewport.Project(x + range, y + range),
            viewport.Project(x - range, y + range) };
        draw->AddPolyline(corners, 4, IM_COL32(200, 220, 255, 180), 1.0f, ImDrawFlags_Closed);
    }
    if (settings.Houses && g_World && view.Map == g_CurrentMap)
    {
        for (auto *obj = static_cast<CGameObject *>(g_World->m_Items); obj;
             obj = static_cast<CGameObject *>(obj->m_Next))
        {
            if (!obj->NPC && obj->MapIndex == view.Map && static_cast<CGameItem *>(obj)->MultiBody)
            {
                // Boat multis occupy the first client multi IDs. Later IDs are houses and custom foundations.
                const bool boat = obj->Graphic < 0x0040;
                placeAt(obj->GetX(), obj->GetY(), boat ? 0x14F3 : 0x14F0,
                    boat ? "Boat" : "Player structure", IM_COL32_WHITE, ImGui::GetFontSize());
            }
        }
    }

    const auto &rally = Atlas::GetPartyRally();
    if (s_PartyLeader != 0 && rally.Active && rally.Position.Facet == view.Map)
    {
        const auto point = viewport.Project(rally.Position.X, rally.Position.Y);
        draw->AddLine(center, point, IM_COL32(118, 221, 255, 220), 1.5f);
        placeAt(rally.Position.X, rally.Position.Y, 0x1F14, rally.Label,
            IM_COL32(118, 221, 255, 255), ImGui::GetFontSize());
    }
    if (s_PartyLeader != 0)
    {
        for (const auto &signal : Atlas::PartyDistress())
        {
            if (signal.Facet != view.Map || !g_Party.Contains(signal.Serial))
            {
                continue;
            }
            const auto point = viewport.Project(signal.X, signal.Y);
            draw->AddLine(center, point, IM_COL32(255, 79, 79, 210), 1.5f);
            draw->AddCircle(point, 9 + (g_Ticks / 90u) % 7u, IM_COL32(255, 79, 79, 255), 24, 2);
            DrawText(draw, ImVec2(point.x + 13, point.y - 8), "Party distress", IM_COL32(255, 79, 79, 255));
        }
    }

    if (s_HasDestination && s_Destination.Facet == view.Map)
    {
        const auto player = g_Player && g_CurrentMap == view.Map
            ? viewport.Project(g_Player->GetX(), g_Player->GetY()) : center;
        const auto point = viewport.Project(s_Destination.X, s_Destination.Y);
        draw->AddLine(player, point, IM_COL32(255, 214, 101, 235), 1.5f);
        DrawGameArt(draw, point, 0x1F14, IconSize);
        const int x = g_Player && g_CurrentMap == view.Map ? g_Player->GetX() : view.CX;
        const int y = g_Player && g_CurrentMap == view.Map ? g_Player->GetY() : view.CY;
        const auto distance = std::to_string(Atlas::Distance(x, y, s_Destination.X, s_Destination.Y));
        DrawText(draw, ImVec2(top.x + 8, top.y + 8),
            s_Destination.Name + " · " + distance + " tiles", IM_COL32(255, 214, 101, 255));
    }

    if (hovered && g_MapSettings.DisplayCoordinates)
    {
        const auto coord = viewport.Unproject(mouse);
        if (coord.X >= 0 && coord.Y >= 0 && coord.X < g_MapSize[view.Map].Width &&
            coord.Y < g_MapSize[view.Map].Height)
        {
            DrawText(draw, ImVec2(top.x + 8, bottom.y - ImGui::GetTextLineHeight() - 8),
                Atlas::FormatCoordinates(view.Map, coord.X, coord.Y, settings.Sextant), IM_COL32_WHITE);
        }
    }
    draw->PopClipRect();
    if (!tooltip.empty())
    {
        ImGui::SetTooltip("%s", tooltip.c_str());
    }
}

void AtlasTools_ObserveStructures()
{
    if (!Atlas::Settings().RememberHouses || g_World == nullptr ||
        static_cast<int32_t>(g_Ticks - s_NextStructureSurvey) < 0)
    {
        return;
    }
    s_NextStructureSurvey = g_Ticks + 2000;
    std::vector<CPoint2Di> houses;
    for (auto *obj = static_cast<CGameObject *>(g_World->m_Items); obj;
         obj = static_cast<CGameObject *>(obj->m_Next))
    {
        if (!obj->NPC && obj->MapIndex == g_CurrentMap && obj->Graphic >= 0x0064 &&
            static_cast<CGameItem *>(obj)->MultiBody)
        {
            houses.emplace_back(obj->GetX(), obj->GetY());
        }
    }
    if (!houses.empty())
    {
        Atlas::RememberHouses(g_CurrentMap, houses);
    }
}

void AtlasTools_Reset()
{
    s_PlacesOpen = false;
    s_EditPlace = false;
    s_HasDestination = false;
    s_Feedback.clear();
    s_Search[0] = 0;
    s_FilePath[0] = 0;
    s_PartyChat[0] = 0;
    s_PartyLeader = 0;
    s_NextStructureSurvey = g_Ticks;
    Atlas::ClearParty();
}

} // namespace xuoassist
#endif
