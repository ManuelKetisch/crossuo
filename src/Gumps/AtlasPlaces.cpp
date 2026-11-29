// SPDX-License-Identifier: AGPL-3.0-or-later

#include "AtlasPlaces.h"
#include "AtlasMarkerArt.h"
#include "Gump.h"
#include "../Managers/GumpManager.h"
#include "../Network/ModernProtocol.h"
#include "../Party.h"
#include <xuocore/enumlist.h>
#include <xuocore/uodata.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iomanip>
#include <set>
#include <sstream>
#include <tuple>
#if defined(XUO_WINDOWS)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <unistd.h>
#endif

namespace Atlas
{

namespace
{
std::array<ServerMarkerMap, MAX_MAPS_COUNT> s_Markers;
std::vector<Place> s_Places;
std::set<astr_t> s_HiddenCategories;
std::set<astr_t> s_HiddenCollections;
std::vector<astr_t> s_Icons;
std::map<astr_t, astr_t> s_CategoryIcons;
DisplaySettings s_Settings;
PartyRally s_Rally;
std::vector<PartyPosition> s_Distress;
std::vector<astr_t> s_PartyChat;
fs_path s_Profile;
constexpr size_t MaxLines = 16000;
constexpr size_t MaxIcons = 64;
constexpr size_t MaxFileBytes = 4 * 1024 * 1024;

void InvalidateClassicAtlas()
{
    if (auto *gump = g_GumpManager.GetGump(0, 0, GT_WORLD_MAP))
    {
        gump->WantRedraw = true;
    }
}

const std::vector<Layer> LayerTable = {
    { "Banks", 0x0C0B },
    { "Weapons & armor", 0x0BBF },
    { "Magic shops", 0x0BAD },
    { "Healers", 0x0BAB },
    { "Inns", 0x0BB3 },
    { "Stables", 0x0BB7 },
    { "Other shops", 0x0E75 },
    { "Ore discoveries", 0x19B9 },
    { "Wood discoveries", 0x1BDD },
    { "Towns", 0x14F0 },
    { "Dungeons", 0x0ECA },
    { "Public moongates", 0x0F6C },
};

}

const std::vector<Layer> &Layers()
{
    return LayerTable;
}

uint16_t MarkerGraphic(size_t layer, const wstr_t &label)
{
    // Vendors with a dedicated sign or trade item use their own art within a shared layer.
    static const std::pair<const wchar_t *, uint16_t> signs[] = {
        { L"Alchemist", 0x0BC5 }, { L"Architect", 0x14F0 }, { L"Artist", 0x0BC9 },
        { L"Baker", 0x0BA3 }, { L"Bard", 0x0BBB }, { L"BardGuildmaster", 0x0BDB },
        { L"Barkeeper", 0x0BC3 }, { L"Beekeeper", 0x09EC }, { L"Blacksmith", 0x0BC7 },
        { L"BlacksmithGuildmaster", 0x0BD7 }, { L"Bowyer", 0x0BCD }, { L"Butcher", 0x0BA9 },
        { L"Carpenter", 0x0BAF }, { L"Cobbler", 0x170B }, { L"Cook", 0x0BC3 },
        { L"CustomHairstylist", 0x0BB9 }, { L"Farmer", 0x0C71 }, { L"Fisherman", 0x09CC },
        { L"FisherGuildmaster", 0x0BF3 }, { L"Furtrader", 0x1081 }, { L"HarborMaster", 0x0BB1 },
        { L"HealerGuildmaster", 0x0BE5 }, { L"Herbalist", 0x0BC5 }, { L"Jeweler", 0x0BC1 },
        { L"MageGuildmaster", 0x0BE7 }, { L"Mapmaker", 0x14EB }, { L"MerchantGuildmaster", 0x0C09 },
        { L"MinerGuildmaster", 0x0BED }, { L"Provisioner", 0x0BCB }, { L"RealEstateBroker", 0x14F0 },
        { L"RangerGuildmaster", 0x0BEF }, { L"Rancher", 0x0BB7 }, { L"Scribe", 0x0B95 },
        { L"Shipwright", 0x0BB5 }, { L"Tailor", 0x0BA5 }, { L"TailorGuildmaster", 0x0BF9 },
        { L"Tanner", 0x1081 }, { L"TavernKeeper", 0x0BC3 }, { L"ThiefGuildmaster", 0x0BFB },
        { L"Tinker", 0x0BA7 }, { L"TinkerGuildmaster", 0x0C01 }, { L"Veterinarian", 0x0BB7 },
        { L"Waiter", 0x0BC3 }, { L"WarriorGuildmaster", 0x0C03 }, { L"Weaver", 0x0BA5 },
    };
    if (layer == 1 || layer == 2 || layer == 6)
    {
        for (const auto &sign : signs)
        {
            if (label == sign.first)
            {
                return sign.second;
            }
        }
    }
    return LayerTable[layer].Graphic;
}

uint16_t MarkerHue(size_t layer, const wstr_t &label)
{
    const auto graphic = LayerTable[layer].Graphic;
    if (graphic == 0x19B9)
    {
        return ResourceMarkerHue(BankResource::Ore, label);
    }
    return graphic == 0x1BDD ? ResourceMarkerHue(BankResource::Wood, label) : 0;
}

bool MarkerPosition::operator<(const MarkerPosition &other) const
{
    return std::tie(X, Y, Layer) < std::tie(other.X, other.Y, other.Layer);
}

const ServerMarkerMap &ServerMarkers(int facet)
{
    return s_Markers[facet];
}

void ReceiveMarkers(uint8_t op, const uint8_t *payload, size_t size)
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
        if (layer >= LayerTable.size() || facet >= s_Markers.size() || labelSize == 0 ||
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
    InvalidateClassicAtlas();
}

void ClearServerMarkers()
{
    for (auto &facet : s_Markers)
    {
        facet.clear();
    }
    InvalidateClassicAtlas();
}

const PartyRally &GetPartyRally()
{
    return s_Rally;
}

const std::vector<PartyPosition> &PartyDistress()
{
    return s_Distress;
}

void ClearParty()
{
    s_Rally = {};
    s_Distress.clear();
    s_PartyChat.clear();
}

void AddPartyChat(const astr_t &name, const astr_t &message)
{
    constexpr size_t HistoryLimit = 64;
    if (s_PartyChat.size() == HistoryLimit)
    {
        s_PartyChat.erase(s_PartyChat.begin());
    }
    s_PartyChat.push_back(name + ": " + message);
}

const std::vector<astr_t> &PartyChat()
{
    return s_PartyChat;
}

void ReceiveParty(uint8_t op, const uint8_t *payload, size_t size)
{
    if (op != ModernProtocol::Op_AtlasParty ||
        !ModernProtocol::HasCap(ModernProtocol::Cap_AtlasFeatures) ||
        g_Party.Leader == 0 || size < 2 || payload[0] > 10 || size < size_t(2 + payload[0] * 9))
    {
        return;
    }

    const auto *end = payload + size;
    const uint8_t count = *payload++;
    std::vector<PartyPosition> distress;
    const auto positionAt = [](const uint8_t *body, uint32_t serial) {
        return PartyPosition{ serial, body[0], ModernProtocol::ReadU16BE(body + 1),
                              ModernProtocol::ReadU16BE(body + 3) };
    };
    for (uint8_t i = 0; i < count; ++i, payload += 9)
    {
        const uint32_t serial = ModernProtocol::ReadU32BE(payload);
        const auto point = positionAt(payload + 4, serial);
        if (g_Party.Contains(serial) && point.Facet < MAX_MAPS_COUNT)
        {
            distress.push_back(point);
        }
    }

    PartyRally rally;
    const uint8_t hasRally = *payload++;
    if (hasRally > 1)
    {
        return;
    }

    if (hasRally != 0)
    {
        if (end - payload < 6 || payload[0] >= MAX_MAPS_COUNT)
        {
            return;
        }
        const uint8_t length = payload[5];
        if (length == 0 || length > 63 || end - payload != 6 + length)
        {
            return;
        }
        const uint8_t *label = payload + 6;
        if (std::any_of(label, end, [](uint8_t c) { return c < 32 || c > 126; }))
        {
            return;
        }
        rally.Active = true;
        rally.Position = positionAt(payload, 0);
        rally.Label.assign(label, end);
        payload = end;
    }

    if (payload == end)
    {
        s_Distress = std::move(distress);
        s_Rally = std::move(rally);
    }
}

namespace
{
bool SendParty(const uint8_t *body, size_t size)
{
    return g_Party.Leader != 0 && ModernProtocol::HasCap(ModernProtocol::Cap_AtlasFeatures) &&
           ModernProtocol::SendFrame(ModernProtocol::Op_AtlasParty, body, size);
}
}

void QueryParty()
{
    constexpr uint8_t request = 0;
    SendParty(&request, 1);
}

bool ShareRally(int facet, int x, int y, const astr_t &label)
{
    if (facet < 0 || facet >= MAX_MAPS_COUNT || x < 0 || y < 0 || x >= g_MapSize[facet].Width ||
        y >= g_MapSize[facet].Height || label.empty() || label.size() > 63 ||
        std::any_of(label.begin(), label.end(), [](unsigned char c) { return c < 32 || c > 126; }))
    {
        return false;
    }

    uint8_t body[70] = { 1, static_cast<uint8_t>(facet) };
    ModernProtocol::WriteU16BE(body + 2, static_cast<uint16_t>(x));
    ModernProtocol::WriteU16BE(body + 4, static_cast<uint16_t>(y));
    body[6] = static_cast<uint8_t>(label.size());
    std::copy(label.begin(), label.end(), body + 7);
    return SendParty(body, 7 + label.size());
}

bool ClearRally()
{
    constexpr uint8_t request = 2;
    return SendParty(&request, 1);
}

bool SetDistress(bool active)
{
    const uint8_t request[] = { 3, static_cast<uint8_t>(active) };
    return SendParty(request, sizeof(request));
}

// Files contain quoted UTF-8 strings so spaces and punctuation round-trip.
namespace
{
astr_t Trim(const astr_t &value)
{
    const auto start = value.find_first_not_of(" \t\r");
    if (start == astr_t::npos)
    {
        return {};
    }
    return value.substr(start, value.find_last_not_of(" \t\r") - start + 1);
}

bool ValidText(const astr_t &text)
{
    return !text.empty() && text.size() <= 128 &&
           std::none_of(text.begin(), text.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

bool IconNameValid(const astr_t &name)
{
    if (name.size() < 5 || name.size() > 96 || !ValidText(name) || name.front() == '.' ||
        name.find_first_of(R"(/\:*?"<>|)") != astr_t::npos)
    {
        return false;
    }
    const auto suffix = str_lower(name.substr(name.size() - 4));
    return suffix == ".ico" || suffix == ".cur";
}

fs_path IconFolder()
{
    return fs_path_join(fs_directory(s_Profile), "atlas-icons");
}

bool Valid(const Place &place)
{
    return place.Facet >= 0 && place.Facet < MAX_MAPS_COUNT &&
           place.X >= 0 && place.Y >= 0 &&
           place.X < g_MapSize[place.Facet].Width && place.Y < g_MapSize[place.Facet].Height &&
           ValidText(place.Name) && ValidText(place.Category) && ValidText(place.Collection) &&
           place.FontSize >= 8 && place.FontSize <= 32 &&
           place.MaxTilesPerPixel >= 1 && place.MaxTilesPerPixel <= 64 &&
           (place.Icon.empty() || IconNameValid(place.Icon));
}

bool ReadFile(const fs_path &path, astr_t &contents)
{
    FILE *file = fs_open(path, FS_READ);
    if (file == nullptr)
    {
        return false;
    }
    if (fseek(file, 0, SEEK_END) != 0)
    {
        fs_close(file);
        return false;
    }
    const auto bytes = ftell(file);
    rewind(file);
    if (bytes < 0 || static_cast<size_t>(bytes) > MaxFileBytes)
    {
        fs_close(file);
        return false;
    }
    contents.resize(bytes);
    const auto count = bytes > 0 ? fread(&contents[0], 1, bytes, file) : 0;
    fs_close(file);
    return count == static_cast<size_t>(bytes);
}

bool WriteFile(const fs_path &path, const astr_t &contents, bool replace)
{
    if (contents.size() > MaxFileBytes || (!replace && fs_path_exists(path)))
    {
        return false;
    }
    const auto temporary = fs_path_from(fs_path_str(path) + ".tmp");
    FILE *file = fs_open(temporary, FS_WRITE);
    if (file == nullptr)
    {
        return false;
    }

    const auto count = fwrite(contents.data(), 1, contents.size(), file);
    const int flushed = fflush(file);
    const int closed = fclose(file);
    if (count != contents.size() || flushed != 0 || closed != 0)
    {
        fs_del(temporary);
        return false;
    }

#if defined(XUO_WINDOWS)
    const bool renamed = MoveFileExW(
        fs_path_wstr(temporary).c_str(), fs_path_wstr(path).c_str(),
        replace ? MOVEFILE_REPLACE_EXISTING : 0) != 0;
#else
    const bool renamed = replace
        ? std::rename(fs_path_str(temporary).c_str(), fs_path_str(path).c_str()) == 0
        : link(fs_path_str(temporary).c_str(), fs_path_str(path).c_str()) == 0;
    if (renamed && !replace)
    {
        fs_del(temporary);
    }
#endif
    if (!renamed)
    {
        fs_del(temporary);
    }
    return renamed;
}

void WritePlace(std::ostream &stream, const Place &place)
{
    stream << "place " << place.Facet << ' ' << place.X << ' ' << place.Y << ' '
           << place.Graphic << ' ' << place.Color << ' ' << place.FontSize << ' '
           << place.MaxTilesPerPixel << ' ' << std::quoted(place.Name) << ' '
           << std::quoted(place.Category) << ' ' << std::quoted(place.Collection);
    if (!place.Icon.empty())
    {
        stream << ' ' << std::quoted(place.Icon);
    }
    stream << '\n';
}

bool ReadPlace(std::istream &stream, Place &place)
{
    if (!(stream >> place.Facet >> place.X >> place.Y >> place.Graphic >> place.Color >>
          place.FontSize >> place.MaxTilesPerPixel >> std::quoted(place.Name) >>
          std::quoted(place.Category) >> std::quoted(place.Collection)))
    {
        return false;
    }
    stream >> std::ws;
    if (!stream.eof() && !(stream >> std::quoted(place.Icon)))
    {
        return false;
    }
    return Valid(place);
}

uint16_t CategoryGraphic(const astr_t &category)
{
    const auto type = str_lower(category);
    if (type.find("bank") != astr_t::npos) return 0x0C0B;
    if (type.find("gate") != astr_t::npos) return 0x0F6C;
    if (type.find("treasure") != astr_t::npos) return 0x14EB;
    if (type.find("dungeon") != astr_t::npos) return 0x0ECA;
    if (type.find("stable") != astr_t::npos) return 0x0BB7;
    if (type.find("healer") != astr_t::npos) return 0x0BAB;
    if (type.find("inn") != astr_t::npos) return 0x0BB3;
    if (type.find("mage") != astr_t::npos) return 0x0BAD;
    if (type.find("smith") != astr_t::npos) return 0x0BC7;
    if (type.find("weapon") != astr_t::npos) return 0x0BD9;
    if (type.find("armor") != astr_t::npos || type.find("armour") != astr_t::npos ||
        type == "arms") return 0x0BBF;
    static const std::pair<const char *, uint16_t> signs[] = {
        { "baker", 0x0BA3 }, { "magic", 0x0BAD }, { "stables", 0x0BB7 },
        { "provisions", 0x0BCB }, { "provisioner", 0x0BCB }, { "reagents", 0x0BC5 },
        { "tailor", 0x0BA5 }, { "tinker", 0x0BA7 }, { "butcher", 0x0BA9 },
        { "carpenter", 0x0BAF }, { "jeweler", 0x0BC1 }, { "tavern", 0x0BC3 },
        { "bowyer", 0x0BCD }, { "fletcher", 0x0BBD }, { "library", 0x0B95 },
        { "painter", 0x0BC9 }, { "barbershop", 0x0BB9 }, { "bard", 0x0BBB },
        { "customs", 0x0BB1 }, { "shipwright", 0x0BB5 },
    };
    for (const auto &sign : signs)
    {
        if (type == sign.first)
        {
            return sign.second;
        }
    }
    if (type.find("shop") != astr_t::npos) return 0x0BCB;
    return 0x1F14;
}

void ReadAutoMap(std::istream &stream, const astr_t &collection, std::vector<Place> &places)
{
    astr_t line;
    while (places.size() < MaxLines && std::getline(stream, line))
    {
        line = Trim(line);
        if (line.empty() || (line[0] != '+' && line[0] != '-'))
        {
            continue;
        }
        const auto delimiter = line.find(':');
        if (delimiter == astr_t::npos)
        {
            continue;
        }
        Place place;
        place.Collection = collection;
        place.Category = Trim(line.substr(1, delimiter - 1));
        place.Graphic = CategoryGraphic(place.Category);
        std::istringstream values(line.substr(delimiter + 1));
        int world = -1;
        if (!(values >> place.X >> place.Y >> world) || world < 0 || world > 6)
        {
            continue;
        }
        std::getline(values, place.Name);
        place.Name = Trim(place.Name);
        if (place.Name.empty())
        {
            place.Name = place.Category;
        }
        place.Facet = world == 0 ? 0 : world - 1;
        if (Valid(place))
        {
            places.push_back(place);
        }
        if (world == 0 && places.size() < MaxLines)
        {
            place.Facet = 1;
            if (Valid(place))
            {
                places.push_back(place);
            }
        }
    }
}
} // namespace

void BindProfile(const fs_path &desktopPath)
{
    s_Profile = fs_path_join(fs_directory(desktopPath), "atlas-places.txt");
    s_Places.clear();
    s_HiddenCategories.clear();
    s_HiddenCollections.clear();
    s_Icons.clear();
    s_CategoryIcons.clear();
    s_Settings = {};
    astr_t contents;
    if (!fs_path_is_file(s_Profile) || !ReadFile(s_Profile, contents))
    {
        return;
    }

    std::istringstream stream(contents);
    astr_t line;
    if (!std::getline(stream, line) || Trim(line) != "Atlas 1")
    {
        return;
    }
    while (std::getline(stream, line))
    {
        std::istringstream row(line);
        astr_t key;
        row >> key;
        if (key == "view")
        {
            row >> s_Settings.Icons >> s_Settings.Labels >> s_Settings.Compass >>
                s_Settings.Cursor >> s_Settings.Sextant >> s_Settings.GameExtent >> s_Settings.Houses >> s_Settings.RememberHouses >>
                s_Settings.Desktop >> s_Settings.Topmost >> s_Settings.Compact;
        }
        else if (key == "hide-category" || key == "hide-collection")
        {
            astr_t name;
            if (row >> std::quoted(name) && ValidText(name))
            {
                (key == "hide-category" ? s_HiddenCategories : s_HiddenCollections).insert(name);
            }
        }
        else if (key == "icon" && s_Icons.size() < MaxIcons)
        {
            astr_t name;
            if (row >> std::quoted(name) && IconNameValid(name) &&
                std::find(s_Icons.begin(), s_Icons.end(), name) == s_Icons.end())
            {
                s_Icons.push_back(name);
            }
        }
        else if (key == "category-icon")
        {
            astr_t category, name;
            if (row >> std::quoted(category) >> std::quoted(name) && ValidText(category) &&
                IconNameValid(name) && s_CategoryIcons.size() < MaxLines)
            {
                s_CategoryIcons.emplace(std::move(category), std::move(name));
            }
        }
        else if (key == "place" && s_Places.size() < MaxLines)
        {
            Place place;
            if (ReadPlace(row, place))
            {
                s_Places.push_back(std::move(place));
            }
        }
    }
}

const std::vector<Place> &LocalPlaces()
{
    return s_Places;
}

bool IsCategoryVisible(const astr_t &category)
{
    return s_HiddenCategories.count(category) == 0;
}

bool IsCollectionVisible(const astr_t &collection)
{
    return s_HiddenCollections.count(collection) == 0;
}

static bool SetVisible(std::set<astr_t> &hidden, const astr_t &name, bool visible)
{
    if (visible)
    {
        hidden.erase(name);
    }
    else
    {
        hidden.insert(name);
    }
    return Save();
}

bool SetCategoryVisible(const astr_t &category, bool visible)
{
    return SetVisible(s_HiddenCategories, category, visible);
}

bool SetCollectionVisible(const astr_t &collection, bool visible)
{
    return SetVisible(s_HiddenCollections, collection, visible);
}

bool SavePlace(size_t index, const Place &place)
{
    if (!Valid(place))
    {
        return false;
    }
    if (index < s_Places.size())
    {
        const Place previous = s_Places[index];
        s_Places[index] = place;
        if (Save())
        {
            return true;
        }
        s_Places[index] = previous;
        return false;
    }
    if (s_Places.size() >= MaxLines)
    {
        return false;
    }
    s_Places.push_back(place);
    if (Save())
    {
        return true;
    }
    s_Places.pop_back();
    return false;
}

bool RemovePlace(size_t index)
{
    if (index >= s_Places.size())
    {
        return false;
    }
    const auto previous = s_Places[index];
    s_Places.erase(s_Places.begin() + index);
    if (Save())
    {
        return true;
    }
    s_Places.insert(s_Places.begin() + index, previous);
    return false;
}

void RememberHouses(int facet, const std::vector<CPoint2Di> &houses)
{
    const auto originalSize = s_Places.size();
    for (const auto &point : houses)
    {
        if (s_Places.size() >= MaxLines)
        {
            break;
        }
        const auto found = std::any_of(s_Places.begin(), s_Places.end(), [&](const Place &place) {
            return place.Facet == facet && place.X == point.X && place.Y == point.Y &&
                   place.Collection == "Surveyed houses";
        });
        if (found)
        {
            continue;
        }

        Place place;
        place.Facet = facet;
        place.X = point.X;
        place.Y = point.Y;
        place.Name = "Player house";
        place.Category = "Housing";
        place.Collection = "Surveyed houses";
        place.Graphic = 0x14F0;
        if (Valid(place))
        {
            s_Places.push_back(std::move(place));
        }
    }
    if (s_Places.size() != originalSize && !Save())
    {
        s_Places.resize(originalSize);
    }
}

int ImportPlaces(const fs_path &path)
{
    astr_t contents;
    if (!ReadFile(path, contents))
    {
        return -1;
    }

    std::istringstream stream(contents);
    astr_t firstLine;
    std::getline(stream, firstLine);
    std::vector<Place> imported;
    if (Trim(firstLine) == "Atlas 1")
    {
        astr_t line;
        while (imported.size() < MaxLines && std::getline(stream, line))
        {
            std::istringstream row(line);
            astr_t key;
            row >> key;
            Place place;
            if (key == "place" && ReadPlace(row, place))
            {
                imported.push_back(std::move(place));
            }
        }
    }
    else
    {
        std::istringstream autoMap(contents);
        const auto full = fs_path_str(path);
        const auto separator = full.find_last_of("/\\");
        const auto collection = full.substr(separator == astr_t::npos ? 0 : separator + 1);
        ReadAutoMap(autoMap, collection, imported);
    }

    const auto originalSize = s_Places.size();
    std::set<std::tuple<int, int, int, astr_t, astr_t, astr_t>> known;
    for (const auto &place : s_Places)
    {
        known.emplace(place.Facet, place.X, place.Y, place.Name, place.Category, place.Collection);
    }
    for (auto &place : imported)
    {
        if (s_Places.size() >= MaxLines)
        {
            break;
        }
        if (known.emplace(place.Facet, place.X, place.Y, place.Name, place.Category, place.Collection).second)
        {
            s_Places.push_back(std::move(place));
        }
    }
    const auto added = s_Places.size() - originalSize;
    if (added > 0 && !Save())
    {
        s_Places.resize(originalSize);
        return -1;
    }
    return static_cast<int>(added);
}

bool ExportPlaces(const fs_path &path, const astr_t &collection)
{
    const auto fileName = str_lower(fs_path_str(path));
    const bool legacy = fileName.size() > 4 &&
        fileName.compare(fileName.size() - 4, 4, ".map") == 0;
    std::ostringstream stream;
    stream << (legacy ? "2\n" : "Atlas 1\n");
    for (const auto &place : s_Places)
    {
        if (!collection.empty() && place.Collection != collection)
        {
            continue;
        }
        if (legacy)
        {
            auto category = place.Category;
            std::replace(category.begin(), category.end(), ':', ' ');
            stream << '+' << category << ": " << place.X << ' ' << place.Y << ' '
                   << place.Facet + 1 << ' ' << place.Name << '\n';
        }
        else
        {
            WritePlace(stream, place);
        }
    }
    return WriteFile(path, stream.str(), false);
}

bool ImportIcon(const fs_path &path)
{
    const auto full = fs_path_str(path);
    const auto slash = full.find_last_of("/\\");
    const auto name = full.substr(slash == astr_t::npos ? 0 : slash + 1);
    if (fs_path_empty(s_Profile) || !IconNameValid(name) || s_Icons.size() >= MaxIcons ||
        std::find(s_Icons.begin(), s_Icons.end(), name) != s_Icons.end())
    {
        return false;
    }

    astr_t bytes;
    IconImage decoded;
    if (!ReadFile(path, bytes) ||
        !DecodeIcon(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), decoded))
    {
        return false;
    }

    const auto directory = IconFolder();
    const auto target = fs_path_join(directory, name);
    if (!fs_path_create(fs_directory(s_Profile)) || !fs_path_create(directory) ||
        !WriteFile(target, bytes, false))
    {
        return false;
    }
    s_Icons.push_back(name);
    if (Save())
    {
        return true;
    }
    s_Icons.pop_back();
    fs_del(target);
    return false;
}

bool LoadIcon(const astr_t &name, IconImage &image)
{
    astr_t bytes;
    return !fs_path_empty(s_Profile) && IconNameValid(name) &&
           std::find(s_Icons.begin(), s_Icons.end(), name) != s_Icons.end() &&
           ReadFile(fs_path_join(IconFolder(), name), bytes) &&
           DecodeIcon(reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size(), image);
}

const std::vector<astr_t> &ImportedIcons()
{
    return s_Icons;
}

const astr_t &CategoryIcon(const astr_t &category)
{
    static const astr_t Default;
    const auto found = s_CategoryIcons.find(category);
    return found != s_CategoryIcons.end() ? found->second : Default;
}

bool SetCategoryIcon(const astr_t &category, const astr_t &name)
{
    if (!ValidText(category) || (!name.empty() &&
        std::find(s_Icons.begin(), s_Icons.end(), name) == s_Icons.end()))
    {
        return false;
    }
    const auto previous = CategoryIcon(category);
    if (name.empty())
    {
        s_CategoryIcons.erase(category);
    }
    else
    {
        s_CategoryIcons[category] = name;
    }
    if (Save())
    {
        return true;
    }
    if (previous.empty())
    {
        s_CategoryIcons.erase(category);
    }
    else
    {
        s_CategoryIcons[category] = previous;
    }
    return false;
}

DisplaySettings &Settings()
{
    return s_Settings;
}

bool Save()
{
    if (fs_path_empty(s_Profile) || !fs_path_create(fs_directory(s_Profile)))
    {
        return false;
    }
    std::ostringstream stream;
    stream << "Atlas 1\nview " << s_Settings.Icons << ' ' << s_Settings.Labels << ' '
           << s_Settings.Compass << ' ' << s_Settings.Cursor << ' ' << s_Settings.Sextant << ' '
           << s_Settings.GameExtent << ' ' << s_Settings.Houses << ' '
           << s_Settings.RememberHouses << ' ' << s_Settings.Desktop << ' '
           << s_Settings.Topmost << ' ' << s_Settings.Compact << '\n';
    for (const auto &name : s_HiddenCategories)
    {
        stream << "hide-category " << std::quoted(name) << '\n';
    }
    for (const auto &name : s_HiddenCollections)
    {
        stream << "hide-collection " << std::quoted(name) << '\n';
    }
    for (const auto &name : s_Icons)
    {
        stream << "icon " << std::quoted(name) << '\n';
    }
    for (const auto &category : s_CategoryIcons)
    {
        stream << "category-icon " << std::quoted(category.first) << ' '
               << std::quoted(category.second) << '\n';
    }
    for (const auto &place : s_Places)
    {
        WritePlace(stream, place);
    }
    return WriteFile(s_Profile, stream.str(), true);
}

int Distance(int x1, int y1, int x2, int y2)
{
    return std::max(std::abs(x1 - x2), std::abs(y1 - y2));
}

astr_t FormatCoordinates(int facet, int x, int y, bool sextant)
{
    const auto tile = std::to_string(x) + ", " + std::to_string(y);
    if (!sextant || facet < 0 || facet >= MAX_MAPS_COUNT || x < 0 || y < 0 ||
        x >= g_MapSize[facet].Width || y >= g_MapSize[facet].Height)
    {
        return tile;
    }

    const bool lostLands = facet <= 1 && x >= 5120 && x < 6144 && y >= 2304 && y < 4096;
    if (facet <= 1 && x >= 5120 && !lostLands)
    {
        return tile;
    }
    // ModernUO's sextant uses these spans on every facet.
    constexpr int width = 5120;
    constexpr int height = 4096;
    const auto axis = [](int delta, int extent, char positive, char negative) {
        auto degrees = delta * 360.0 / extent;
        if (degrees > 180.0)
        {
            degrees = -180.0 + std::fmod(degrees, 180.0);
        }
        const bool positiveSide = degrees >= 0;
        const auto absolute = std::abs(degrees);
        const int minutes = static_cast<int>(std::fmod(absolute, 1.0) * 60);
        return std::to_string(static_cast<int>(absolute)) + "° " + std::to_string(minutes) +
               "'" + (positiveSide ? positive : negative);
    };
    return axis(y - (lostLands ? 3112 : 1624), height, 'S', 'N') + "  " +
           axis(x - (lostLands ? 5936 : 1323), width, 'E', 'W') +
           (lostLands ? " (LL)" : facet <= 1 ? " (B)" : "");
}

} // namespace Atlas
