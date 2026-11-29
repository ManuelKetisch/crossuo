// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#include "../Point.h"
#include "AtlasIconFile.h"
#include <common/fs.h>
#include <common/str.h>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace Atlas
{

struct Layer
{
    const char *Name;
    uint16_t Graphic;
};

const std::vector<Layer> &Layers();
uint16_t MarkerGraphic(size_t layer, const wstr_t &label);
uint16_t MarkerHue(size_t layer, const wstr_t &label);

struct MarkerPosition
{
    uint16_t X;
    uint16_t Y;
    uint8_t Layer;
    bool operator<(const MarkerPosition &other) const;
};

using ServerMarkerMap = std::map<MarkerPosition, wstr_t>;
const ServerMarkerMap &ServerMarkers(int facet);
void ReceiveMarkers(uint8_t op, const uint8_t *payload, size_t size);
void ClearServerMarkers();

struct PartyPosition
{
    uint32_t Serial = 0;
    int Facet = 0;
    int X = 0;
    int Y = 0;
};

struct PartyRally
{
    bool Active = false;
    PartyPosition Position;
    astr_t Label;
};

const PartyRally &GetPartyRally();
const std::vector<PartyPosition> &PartyDistress();
void ReceiveParty(uint8_t op, const uint8_t *payload, size_t size);
void ClearParty();
void QueryParty();
bool ShareRally(int facet, int x, int y, const astr_t &label);
bool ClearRally();
bool SetDistress(bool active);
void AddPartyChat(const astr_t &name, const astr_t &message);
const std::vector<astr_t> &PartyChat();

struct Place
{
    int Facet = 0;
    int X = 0;
    int Y = 0;
    astr_t Name;
    astr_t Category = "Personal";
    astr_t Collection = "My places";
    uint16_t Graphic = 0x1F14;
    uint32_t Color = 0xFFFFFFFF;
    int FontSize = 14;
    int MaxTilesPerPixel = 16;
    astr_t Icon;
};

struct DisplaySettings
{
    bool Icons = true;
    bool Labels = false;
    bool Compass = true;
    bool Cursor = true;
    bool Sextant = false;
    bool GameExtent = false;
    bool Houses = true;
    bool RememberHouses = false;
    bool Desktop = false;
    bool Topmost = false;
    bool Compact = false;
};

void BindProfile(const fs_path &desktopPath);
const std::vector<Place> &LocalPlaces();
bool IsCategoryVisible(const astr_t &category);
bool IsCollectionVisible(const astr_t &collection);
bool SetCategoryVisible(const astr_t &category, bool visible);
bool SetCollectionVisible(const astr_t &collection, bool visible);
bool SavePlace(size_t index, const Place &place);
bool RemovePlace(size_t index);
void RememberHouses(int facet, const std::vector<CPoint2Di> &houses);
int ImportPlaces(const fs_path &path);
bool ExportPlaces(const fs_path &path, const astr_t &collection);
bool ImportIcon(const fs_path &path);
bool LoadIcon(const astr_t &name, IconImage &image);
const std::vector<astr_t> &ImportedIcons();
const astr_t &CategoryIcon(const astr_t &category);
bool SetCategoryIcon(const astr_t &category, const astr_t &name);
DisplaySettings &Settings();
bool Save();

astr_t FormatCoordinates(int facet, int x, int y, bool sextant);
int Distance(int x1, int y1, int x2, int y2);

} // namespace Atlas
