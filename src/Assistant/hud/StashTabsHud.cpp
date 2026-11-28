// SPDX-License-Identifier: AGPL-3.0-or-later

#include "StashTabsHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "Network/ModernProtocol.h"

#if !defined(XUO_HUD_UNIT_TEST)
#include <external/gfx/imgui/imgui.h>

#include "GridInventoryHud.h"
#include "HudTheme.h"
#include "AssetViewer/AssetGrid.h"
#include "AssetViewer/AssetTextureCache.h"
#include "CrossUO.h"
#include "GameObjects/GameItem.h"
#include "GameObjects/GameObject.h"
#include "GameObjects/GamePlayer.h"
#include "GameObjects/GameWorld.h"
#include "GameObjects/ObjectOnCursor.h"
#include "Globals.h"
#include "Managers/GumpManager.h"
#include "Managers/ObjectPropertiesManager.h"
#include "Target.h"
#endif

namespace xuoassist {
namespace hud {

std::string StashTabs_SanitizeTabName(const std::string &raw)
{
    std::string filtered;
    filtered.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i)
    {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch < 0x20u || ch == 0x7Fu)
        {
            continue;
        }
        filtered.push_back(static_cast<char>(ch));
    }

    size_t start = 0;
    while (start < filtered.size() && filtered[start] == ' ')
    {
        ++start;
    }
    size_t end = filtered.size();
    while (end > start && filtered[end - 1] == ' ')
    {
        --end;
    }

    std::string trimmed = filtered.substr(start, end - start);
    if (trimmed.size() > kStashMaxNameBytes)
    {
        size_t cut = kStashMaxNameBytes;
        // Never slice mid-codepoint on a UTF-8 continuation byte (10xxxxxx).
        while (cut > 0u && (static_cast<unsigned char>(trimmed[cut]) & 0xC0u) == 0x80u)
        {
            --cut;
        }
        trimmed.resize(cut);
        while (!trimmed.empty() && trimmed.back() == ' ')
        {
            trimmed.pop_back();
        }
    }
    return trimmed;
}

bool StashTabs_DecodeSnapshot(
    const uint8_t *payload,
    size_t payloadLen,
    StashTabSnapshot &outSnapshot)
{
    outSnapshot = StashTabSnapshot();
    if (payload == nullptr || payloadLen < 6u)
    {
        return false;
    }
    if (payload[0] != kStashSubOpSnapshot)
    {
        return false;
    }

    const uint32_t bankSerial = ModernProtocol::ReadU32BE(payload + 1);
    const uint8_t tabCount = payload[5];
    if (tabCount > kStashMaxTabs)
    {
        return false;
    }

    size_t offset = 6u;
    std::vector<StashTabInfo> tabs;
    tabs.reserve(tabCount);

    for (uint8_t i = 0u; i < tabCount; ++i)
    {
        if (offset + 10u > payloadLen)
        {
            return false;
        }

        StashTabInfo tab;
        tab.TabIndex = payload[offset];
        tab.ContainerSerial = ModernProtocol::ReadU32BE(payload + offset + 1);
        tab.IconId = ModernProtocol::ReadU16BE(payload + offset + 5);
        tab.Hue = static_cast<uint16_t>(ModernProtocol::ReadU16BE(payload + offset + 7) & 0x3FFFu);
        const uint8_t nameLen = payload[offset + 9];
        offset += 10u;

        if (nameLen > kStashMaxNameBytes || offset + nameLen > payloadLen)
        {
            return false;
        }

        std::string rawName(
            reinterpret_cast<const char *>(payload + offset),
            static_cast<size_t>(nameLen));
        offset += nameLen;

        tab.Name = StashTabs_SanitizeTabName(rawName);
        if (tab.Name.empty())
        {
            char fallback[16] = {};
            std::snprintf(fallback, sizeof(fallback), "Tab %u", static_cast<unsigned>(i + 1u));
            tab.Name = fallback;
        }
        if (tab.IconId == 0u)
        {
            tab.IconId = kStashDefaultIconGraphic;
        }

        tabs.push_back(std::move(tab));
    }

    if (offset != payloadLen)
    {
        return false;
    }

    outSnapshot.BankBoxSerial = bankSerial;
    outSnapshot.Tabs = std::move(tabs);
    return true;
}

bool StashTabs_EncodeRequestSnapshot(std::vector<uint8_t> &outPayload)
{
    outPayload.clear();
    outPayload.push_back(kStashSubOpRequestSnapshot);
    return true;
}

bool StashTabs_EncodeCreateTab(
    uint16_t iconId,
    uint16_t hue,
    const std::string &name,
    std::vector<uint8_t> &outPayload)
{
    outPayload.clear();
    const std::string clean = StashTabs_SanitizeTabName(name);
    if (clean.empty() || clean.size() > kStashMaxNameBytes)
    {
        return false;
    }

    const uint16_t cleanIcon = iconId == 0u ? kStashDefaultIconGraphic : iconId;
    const uint16_t cleanHue = static_cast<uint16_t>(hue & 0x3FFFu);

    outPayload.resize(6u + clean.size());
    outPayload[0] = kStashSubOpCreateTab;
    ModernProtocol::WriteU16BE(&outPayload[1], cleanIcon);
    ModernProtocol::WriteU16BE(&outPayload[3], cleanHue);
    outPayload[5] = static_cast<uint8_t>(clean.size());
    std::memcpy(&outPayload[6], clean.data(), clean.size());
    return true;
}

bool StashTabs_EncodeUpdateTab(
    uint8_t tabIndex,
    uint16_t iconId,
    uint16_t hue,
    const std::string &name,
    std::vector<uint8_t> &outPayload)
{
    outPayload.clear();
    if (tabIndex >= kStashMaxTabs)
    {
        return false;
    }

    const std::string clean = StashTabs_SanitizeTabName(name);
    if (clean.empty() || clean.size() > kStashMaxNameBytes)
    {
        return false;
    }

    const uint16_t cleanIcon = iconId == 0u ? kStashDefaultIconGraphic : iconId;
    const uint16_t cleanHue = static_cast<uint16_t>(hue & 0x3FFFu);

    outPayload.resize(7u + clean.size());
    outPayload[0] = kStashSubOpUpdateTab;
    outPayload[1] = tabIndex;
    ModernProtocol::WriteU16BE(&outPayload[2], cleanIcon);
    ModernProtocol::WriteU16BE(&outPayload[4], cleanHue);
    outPayload[6] = static_cast<uint8_t>(clean.size());
    std::memcpy(&outPayload[7], clean.data(), clean.size());
    return true;
}

bool StashTabs_EncodeDeleteTab(uint8_t tabIndex, std::vector<uint8_t> &outPayload)
{
    outPayload.clear();
    if (tabIndex >= kStashMaxTabs)
    {
        return false;
    }

    outPayload.resize(2u);
    outPayload[0] = kStashSubOpDeleteTab;
    outPayload[1] = tabIndex;
    return true;
}

void StashTabs_ApplySnapshot(StashTabsState &state, const StashTabSnapshot &snapshot)
{
    uint32_t prevSerial = 0u;
    if (state.SelectedTabIndex >= 0 &&
        static_cast<size_t>(state.SelectedTabIndex) < state.Tabs.size())
    {
        prevSerial = state.Tabs[static_cast<size_t>(state.SelectedTabIndex)].ContainerSerial;
    }

    state.BankBoxSerial = snapshot.BankBoxSerial;
    state.Tabs = snapshot.Tabs;
    state.SnapshotReceived = true;

    if (state.Tabs.empty())
    {
        state.SelectedTabIndex = 0;
        return;
    }

    if (prevSerial != 0u)
    {
        for (size_t i = 0; i < state.Tabs.size(); ++i)
        {
            if (state.Tabs[i].ContainerSerial == prevSerial)
            {
                state.SelectedTabIndex = static_cast<int>(i);
                return;
            }
        }
    }

    if (state.SelectedTabIndex < 0)
    {
        state.SelectedTabIndex = 0;
    }
    else if (static_cast<size_t>(state.SelectedTabIndex) >= state.Tabs.size())
    {
        state.SelectedTabIndex = static_cast<int>(state.Tabs.size() - 1u);
    }
}

void StashTabs_ClearState(StashTabsState &state)
{
    state.BankBoxSerial = 0u;
    state.Tabs.clear();
    state.SelectedTabIndex = 0;
    state.SnapshotReceived = false;
    state.LastRequestTicks = 0u;
    state.HasSentRequest = false;
}

const StashTabInfo *StashTabs_GetSelectedTab(const StashTabsState &state)
{
    if (state.SelectedTabIndex < 0 ||
        static_cast<size_t>(state.SelectedTabIndex) >= state.Tabs.size())
    {
        return nullptr;
    }
    return &state.Tabs[static_cast<size_t>(state.SelectedTabIndex)];
}

#if !defined(XUO_HUD_UNIT_TEST)

namespace {

constexpr uint32_t kStashRequestCooldownMs = 400u;

StashTabsState s_StashState;
uint32_t s_HoveredSerial = 0u;
bool s_WasNegotiated = false;
bool s_WasBankOpen = false;
bool s_CreatePopupOpen = false;
bool s_RenameActive = false;
char s_CreateNameBuf[40] = {};
int s_CreateHueInput = 0;
char s_RenameBuf[40] = {};
int s_RenameHueInput = 0;
uint32_t s_LastOpenedBagSerial = 0u;

ModernProtocol::HandlerId s_StashSyncHandlerId = 0u;
ModernProtocol::HandlerId s_StashWelcomeHandlerId = 0u;
ModernProtocol::HandlerId s_StashCapsChangedHandlerId = 0u;

void ClearTransientUiState()
{
    StashTabs_ClearState(s_StashState);
    s_HoveredSerial = 0u;
    s_WasBankOpen = false;
    s_CreatePopupOpen = false;
    s_RenameActive = false;
    s_CreateNameBuf[0] = '\0';
    s_CreateHueInput = 0;
    s_RenameBuf[0] = '\0';
    s_RenameHueInput = 0;
    s_LastOpenedBagSerial = 0u;
}

void HandleWireStashSync(uint8_t op, const uint8_t *payload, size_t payloadLen)
{
    if (op != ModernProtocol::Op_StashTabSync)
    {
        return;
    }
    if (g_PlayerSerial == 0u || !ModernProtocol::HasCap(ModernProtocol::Cap_StashTabs))
    {
        return;
    }

    StashTabSnapshot snapshot;
    if (!StashTabs_DecodeSnapshot(payload, payloadLen, snapshot))
    {
        return;
    }

    StashTabs_ApplySnapshot(s_StashState, snapshot);
}

void HandleProtocolWelcome(const ModernProtocol::WelcomeInfo &info)
{
    if ((info.EnabledCapFlags & ModernProtocol::Cap_StashTabs) == 0ULL)
    {
        ClearTransientUiState();
    }
}

void HandleProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    if ((info.RevokedCapFlags & ModernProtocol::Cap_StashTabs) != 0ULL ||
        (info.EnabledCapFlags & ModernProtocol::Cap_StashTabs) == 0ULL)
    {
        ClearTransientUiState();
    }
}

struct StashTabsProtocolRegistrar
{
    StashTabsProtocolRegistrar()
    {
        StashTabsHud_RegisterProtocol();
    }
};

// Registers handlers at startup so packets arriving before the first HUD draw frame are handled.
StashTabsProtocolRegistrar s_StashTabsProtocolRegistrar;

bool IsInsideContainerHierarchy(uint32_t serial, uint32_t rootSerial)
{
    if (g_World == nullptr || serial == 0u || rootSerial == 0u)
    {
        return false;
    }
    if (serial == rootSerial)
    {
        return true;
    }
    CGameItem *cur = g_World->FindWorldItem(serial);
    for (int depth = 0; cur != nullptr && depth < 16; ++depth)
    {
        if (cur->Container == rootSerial)
        {
            return true;
        }
        cur = g_World->FindWorldItem(cur->Container);
    }
    return false;
}

bool TrySendStashFrame(const std::vector<uint8_t> &payload, uint32_t nowTicks)
{
    if (!ModernProtocol::HasCap(ModernProtocol::Cap_StashTabs) || payload.empty())
    {
        return false;
    }
    if (s_StashState.HasSentRequest &&
        static_cast<uint32_t>(nowTicks - s_StashState.LastRequestTicks) < kStashRequestCooldownMs)
    {
        return false;
    }

    if (ModernProtocol::SendFrame(ModernProtocol::Op_StashTabSync, payload.data(), payload.size()))
    {
        s_StashState.HasSentRequest = true;
        s_StashState.LastRequestTicks = nowTicks;
        return true;
    }
    return false;
}

std::string ResolveTiledataName(const CGameItem *item)
{
    if (item == nullptr)
    {
        return "Item";
    }
    const MulStaticTile2 *td = const_cast<CGameItem *>(item)->GetStaticData();
    if (td != nullptr && td->Name[0] != '\0')
    {
        size_t len = 0;
        while (len < sizeof(td->Name) && td->Name[len] != '\0')
        {
            ++len;
        }
        if (len > 0)
        {
            return std::string(td->Name, len);
        }
    }
    char hexBuf[24] = {};
    std::snprintf(hexBuf, sizeof(hexBuf), "Item 0x%04X", static_cast<unsigned>(item->Graphic));
    return std::string(hexBuf);
}

std::string ResolveItemDisplayName(const CGameItem *item)
{
    if (item == nullptr)
    {
        return "Item";
    }
    const CObjectProperty *prop = g_ObjectPropertiesManager.Find(item->Serial);
    if (prop != nullptr && !prop->Empty() && !prop->Name.empty())
    {
        return wstr_to_utf8(prop->Name);
    }
    const astr_t rawName = const_cast<CGameItem *>(item)->GetName();
    if (!rawName.empty())
    {
        return rawName;
    }
    return ResolveTiledataName(item);
}

struct StashGridItem
{
    uint32_t Serial = 0u;
    uint16_t Graphic = 0u;
    uint16_t Hue = 0u;
    uint32_t Count = 1u;
    bool IsContainer = false;
    bool PartialHue = false;
    std::string Name;
};

void CollectBagItems(CGameItem *container, std::vector<StashGridItem> &outItems)
{
    outItems.clear();
    if (container == nullptr)
    {
        return;
    }
    for (CBaseQueueItem *node = container->m_Items; node != nullptr; node = node->m_Next)
    {
        CGameObject *obj = static_cast<CGameObject *>(node);
        if (obj == nullptr || obj->NPC || obj->Serial == 0u)
        {
            continue;
        }
        CGameItem *item = static_cast<CGameItem *>(obj);
        StashGridItem entry;
        entry.Serial = item->Serial;
        entry.Graphic = item->Graphic;
        entry.Hue = GridInventory_MaskHue(item->Color);
        entry.Count = (item->Count > 0u) ? item->Count : 1u;

        const uint64_t flags = g_Game.GetStaticFlags(item->Graphic);
        entry.PartialHue = GridInventory_ResolvePartialHue(
            item->Color, IsPartialHue(static_cast<int64_t>(flags)));
        entry.IsContainer = ::IsContainer(static_cast<int64_t>(flags));
        entry.Name = ResolveItemDisplayName(item);

        outItems.push_back(std::move(entry));
    }
}

CursorDragState CaptureCursorState()
{
    CursorDragState state;
    state.Enabled = g_ObjectInHand.Enabled;
    state.Serial = g_ObjectInHand.Serial;
    state.Graphic = g_ObjectInHand.Graphic;
    state.Hue = g_ObjectInHand.Color;
    state.Count = g_ObjectInHand.Count;
    return state;
}

} // namespace

void StashTabsHud_RegisterProtocol()
{
    if (s_StashSyncHandlerId == 0u)
    {
        s_StashSyncHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_StashTabSync, HandleWireStashSync);
    }
    if (s_StashWelcomeHandlerId == 0u)
    {
        s_StashWelcomeHandlerId = ModernProtocol::RegisterWelcomeHandler(HandleProtocolWelcome);
    }
    if (s_StashCapsChangedHandlerId == 0u)
    {
        s_StashCapsChangedHandlerId = ModernProtocol::RegisterCapsChangedHandler(
            HandleProtocolCapsChanged);
    }
}

void StashTabsHud_UnregisterProtocol()
{
    if (s_StashSyncHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(ModernProtocol::Op_StashTabSync, s_StashSyncHandlerId);
        s_StashSyncHandlerId = 0u;
    }
    if (s_StashWelcomeHandlerId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_StashWelcomeHandlerId);
        s_StashWelcomeHandlerId = 0u;
    }
    if (s_StashCapsChangedHandlerId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_StashCapsChangedHandlerId);
        s_StashCapsChangedHandlerId = 0u;
    }
}

uint32_t StashTabsHud_GetHoveredSerial()
{
    return s_HoveredSerial;
}

void StashTabsHud_Reset()
{
    // Preserve ModernProtocol subscriptions across logout/reconnect and HUD toggles.
    ClearTransientUiState();
    s_WasNegotiated = false;
}

void StashTabsHud_Draw()
{
    s_HoveredSerial = 0u;

    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }

    StashTabsHud_RegisterProtocol();

    const bool negotiated = ModernProtocol::IsNegotiated();
    if (s_WasNegotiated && !negotiated)
    {
        ClearTransientUiState();
    }
    s_WasNegotiated = negotiated;

    if (!ModernProtocol::HasCap(ModernProtocol::Cap_StashTabs) ||
        g_Player == nullptr || g_World == nullptr)
    {
        s_WasBankOpen = false;
        return;
    }

    CGameItem *bankBox = g_Player->FindLayer(OL_BANK);
    const bool bankOpen =
        (bankBox != nullptr && g_GumpManager.GetGump(bankBox->Serial, 0, GT_CONTAINER) != nullptr);

    if (!bankOpen)
    {
        if (s_WasBankOpen)
        {
            s_WasBankOpen = false;
            s_RenameActive = false;
            s_CreatePopupOpen = false;
            s_LastOpenedBagSerial = 0u;
        }
        return;
    }

    // Request fresh authoritative snapshot when opening bank or switching characters.
    if (!s_WasBankOpen || !s_StashState.SnapshotReceived ||
        s_StashState.BankBoxSerial != bankBox->Serial)
    {
        s_WasBankOpen = true;
        std::vector<uint8_t> reqPayload;
        if (StashTabs_EncodeRequestSnapshot(reqPayload))
        {
            TrySendStashFrame(reqPayload, g_Ticks);
        }
    }

    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + 16.0f, viewport->WorkPos.y + 84.0f),
        ImGuiCond_FirstUseEver,
        ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(448.0f, 460.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(340.0f, 280.0f), ImVec2(760.0f, 820.0f));

    const ImGuiWindowFlags winFlags = ImGuiWindowFlags_NoDocking |
                                      ImGuiWindowFlags_NoFocusOnAppearing |
                                      ImGuiWindowFlags_NoNav;

    const CursorDragState cursorState = CaptureCursorState();

    if (ImGui::Begin("Bank Stash##ModernStashTabs", nullptr, winFlags))
    {
        ImDrawList *winDl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        DrawOrnateWindowChrome(winDl, winPos, winSize, ThemePalette::FiligreeGold, true, true, true);
        DrawOrnateResizeCue(winDl, winPos, winSize, false);

        // 1) Action bar: Create / Rename / Delete / Sync
        const bool canCreate = s_StashState.Tabs.size() < kStashMaxTabs;
        if (!canCreate)
        {
            ImGui::BeginDisabled();
        }
        if (ImGui::SmallButton("+ New Tab"))
        {
            s_CreatePopupOpen = !s_CreatePopupOpen;
            s_RenameActive = false;
            if (s_CreatePopupOpen)
            {
                std::snprintf(
                    s_CreateNameBuf,
                    sizeof(s_CreateNameBuf),
                    "Tab %u",
                    static_cast<unsigned>(s_StashState.Tabs.size() + 1u));
                s_CreateHueInput = 0;
            }
        }
        if (!canCreate)
        {
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            {
                ImGui::SetTooltip("Maximum of 16 bank stash tabs reached.");
            }
        }

        const StashTabInfo *selectedTab = StashTabs_GetSelectedTab(s_StashState);
        CGameItem *activeBag =
            selectedTab != nullptr ? g_World->FindWorldItem(selectedTab->ContainerSerial) : nullptr;
        const bool activeBagHasItems = (activeBag != nullptr && activeBag->m_Items != nullptr);
        const bool activeBagContentsKnown =
            (activeBag != nullptr && (activeBag->Opened || activeBagHasItems));

        ImGui::SameLine(0.0f, 6.0f);
        if (selectedTab == nullptr)
        {
            ImGui::BeginDisabled();
        }
        if (ImGui::SmallButton("Rename"))
        {
            s_RenameActive = !s_RenameActive;
            s_CreatePopupOpen = false;
            if (s_RenameActive && selectedTab != nullptr)
            {
                std::snprintf(s_RenameBuf, sizeof(s_RenameBuf), "%s", selectedTab->Name.c_str());
                s_RenameHueInput = static_cast<int>(selectedTab->Hue);
            }
        }
        if (selectedTab == nullptr)
        {
            ImGui::EndDisabled();
        }

        ImGui::SameLine(0.0f, 6.0f);
        const bool canDelete =
            (selectedTab != nullptr && activeBagContentsKnown && !activeBagHasItems);
        if (!canDelete)
        {
            ImGui::BeginDisabled();
        }
        if (ImGui::SmallButton("Delete"))
        {
            if (selectedTab != nullptr)
            {
                std::vector<uint8_t> delPayload;
                if (StashTabs_EncodeDeleteTab(selectedTab->TabIndex, delPayload))
                {
                    TrySendStashFrame(delPayload, g_Ticks);
                    s_RenameActive = false;
                }
            }
        }
        if (!canDelete)
        {
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            {
                const char *reason =
                    selectedTab == nullptr
                        ? "Select a stash tab to delete."
                        : (!activeBagContentsKnown
                               ? "Waiting for stash tab contents to load..."
                               : "Empty this stash tab before deleting it.");
                ImGui::SetTooltip("%s", reason);
            }
        }

        ImGui::SameLine(0.0f, 6.0f);
        if (ImGui::SmallButton("Sync"))
        {
            std::vector<uint8_t> reqPayload;
            if (StashTabs_EncodeRequestSnapshot(reqPayload))
            {
                TrySendStashFrame(reqPayload, g_Ticks);
            }
        }

        // Inline Create Tab strip
        if (s_CreatePopupOpen)
        {
            OrnateSeparator(ThemePalette::AgedBronzeDim, 4.0f);
            ImGui::SetNextItemWidth(170.0f);
            const bool enterPressed = ImGui::InputTextWithHint(
                "##NewStashTabName",
                "Tab name...",
                s_CreateNameBuf,
                sizeof(s_CreateNameBuf),
                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::SetNextItemWidth(76.0f);
            ImGui::InputInt("Hue##NewTabHue", &s_CreateHueInput, 0, 0);
            if (s_CreateHueInput < 0) s_CreateHueInput = 0;
            if (s_CreateHueInput > 0x3FFF) s_CreateHueInput = 0x3FFF;
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("Create") || enterPressed)
            {
                std::vector<uint8_t> payload;
                if (StashTabs_EncodeCreateTab(
                        kStashDefaultIconGraphic,
                        static_cast<uint16_t>(s_CreateHueInput),
                        s_CreateNameBuf,
                        payload))
                {
                    TrySendStashFrame(payload, g_Ticks);
                    s_CreatePopupOpen = false;
                }
            }
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::SmallButton("Cancel##NewTab"))
            {
                s_CreatePopupOpen = false;
            }
        }

        // Inline Rename Tab strip
        if (s_RenameActive && selectedTab != nullptr)
        {
            OrnateSeparator(ThemePalette::AgedBronzeDim, 4.0f);
            ImGui::SetNextItemWidth(170.0f);
            const bool enterPressed = ImGui::InputTextWithHint(
                "##RenameStashTabName",
                "New tab name...",
                s_RenameBuf,
                sizeof(s_RenameBuf),
                ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine(0.0f, 6.0f);
            ImGui::SetNextItemWidth(76.0f);
            ImGui::InputInt("Hue##RenameTabHue", &s_RenameHueInput, 0, 0);
            if (s_RenameHueInput < 0) s_RenameHueInput = 0;
            if (s_RenameHueInput > 0x3FFF) s_RenameHueInput = 0x3FFF;
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("Save##Rename") || enterPressed)
            {
                std::vector<uint8_t> payload;
                if (StashTabs_EncodeUpdateTab(
                        selectedTab->TabIndex,
                        selectedTab->IconId,
                        static_cast<uint16_t>(s_RenameHueInput),
                        s_RenameBuf,
                        payload))
                {
                    TrySendStashFrame(payload, g_Ticks);
                    s_RenameActive = false;
                }
            }
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::SmallButton("Cancel##Rename"))
            {
                s_RenameActive = false;
            }
        }

        OrnateSeparator(ThemePalette::BurnishedBrass, 4.5f);

        // 2) Beveled Britannia Stash Tab Bar (supports drag-drop directly onto tab headers!)
        if (s_StashState.Tabs.empty())
        {
            ImGui::TextDisabled("No bank stash tabs yet. Click '+ New Tab' to organize your bank.");
        }
        else
        {
            const float availW = ImGui::GetContentRegionAvail().x;
            const float tabH = 24.0f;
            float rowX = 0.0f;
            for (size_t i = 0; i < s_StashState.Tabs.size(); ++i)
            {
                const StashTabInfo &tab = s_StashState.Tabs[i];
                const bool isSelected = (static_cast<int>(i) == s_StashState.SelectedTabIndex);
                const ImVec2 labelSize = ImGui::CalcTextSize(tab.Name.c_str());
                const float btnW = std::max(54.0f, labelSize.x + 22.0f);

                if (i > 0u && rowX + btnW + 6.0f <= availW)
                {
                    ImGui::SameLine(0.0f, 5.0f);
                }
                else
                {
                    rowX = 0.0f;
                }
                rowX += btnW + 5.0f;

                ImGui::PushID(static_cast<int>(tab.ContainerSerial));
                const ImVec2 tMin = ImGui::GetCursorScreenPos();
                const ImVec2 tMax(tMin.x + btnW, tMin.y + tabH);
                const bool tabClicked = ImGui::InvisibleButton("##stashTabBtn", ImVec2(btnW, tabH));
                const bool tabHovered = ImGui::IsItemHovered(
                    cursorState.Enabled ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem
                                        : ImGuiHoveredFlags_None);

                DrawOrnateTab(
                    winDl,
                    tMin,
                    tMax,
                    tab.Name.c_str(),
                    isSelected,
                    tabHovered,
                    ThemePalette::FiligreeGold);

                if (tabClicked)
                {
                    s_StashState.SelectedTabIndex = static_cast<int>(i);
                    s_RenameActive = false;
                }

                // Allow dropping a held cursor item straight onto any tab header via stock 0x08 DropItem!
                if (cursorState.Enabled && tabHovered &&
                    (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                     ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
                {
                    if (GridInventory_CanDropIntoContainer(cursorState, tab.ContainerSerial) &&
                        !IsInsideContainerHierarchy(tab.ContainerSerial, cursorState.Serial))
                    {
                        g_Game.DropItem(static_cast<int>(tab.ContainerSerial), 0xFFFF, 0xFFFF, 0);
                    }
                }

                ImGui::PopID();
            }
        }

        // Refresh selectedTab & activeBag after any tab click above
        selectedTab = StashTabs_GetSelectedTab(s_StashState);
        activeBag =
            selectedTab != nullptr ? g_World->FindWorldItem(selectedTab->ContainerSerial) : nullptr;

        // Open the active BankTabBag container via stock DoubleClick once so the server streams 0x3C contents.
        if (selectedTab != nullptr && activeBag != nullptr &&
            activeBag->m_Items == nullptr &&
            s_LastOpenedBagSerial != selectedTab->ContainerSerial)
        {
            s_LastOpenedBagSerial = selectedTab->ContainerSerial;
            g_Game.DoubleClick(selectedTab->ContainerSerial);
        }

        OrnateSeparator(ThemePalette::BurnishedBrass, 4.5f);

        // 3) Scrollable Hued Item Grid for active BankTabBag
        const float footerHeight = ImGui::GetFrameHeightWithSpacing() + 14.0f;
        const float gridHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y - footerHeight);

        std::vector<StashGridItem> bagItems;
        CollectBagItems(activeBag, bagItems);

        if (ImGui::BeginChild("##StashTabGridCells", ImVec2(0.0f, gridHeight), false))
        {
            if (selectedTab == nullptr)
            {
                ImGui::TextDisabled("Create or select a stash tab to view stored items.");
            }
            else if (activeBag == nullptr)
            {
                ImGui::TextDisabled("Synchronizing bank tab contents...");
            }
            else
            {
                const float slotSize = 52.0f;
                const float slotPad = 5.0f;
                const float regionW = ImGui::GetContentRegionAvail().x;
                const int cols = std::max(1, static_cast<int>((regionW + slotPad) / (slotSize + slotPad)));
                ImDrawList *dl = ImGui::GetWindowDrawList();
                bool clickedAnyCell = false;

                if (bagItems.empty())
                {
                    ImGui::TextDisabled("This stash tab is empty. Drag items here to store them.");
                }
                else
                {
                    for (size_t idx = 0; idx < bagItems.size(); ++idx)
                    {
                        const StashGridItem &entry = bagItems[idx];
                        const int col = static_cast<int>(idx % static_cast<size_t>(cols));
                        if (col > 0)
                        {
                            ImGui::SameLine(0.0f, slotPad);
                        }

                        ImGui::PushID(static_cast<int>(entry.Serial));
                        const ImVec2 pMin = ImGui::GetCursorScreenPos();
                        const ImVec2 pMax(pMin.x + slotSize, pMin.y + slotSize);

                        ImGui::InvisibleButton("##stashSlot", ImVec2(slotSize, slotSize));
                        const ImGuiHoveredFlags hoverFlags =
                            cursorState.Enabled ? ImGuiHoveredFlags_AllowWhenBlockedByActiveItem
                                                : ImGuiHoveredFlags_None;
                        const bool hovered = ImGui::IsItemHovered(hoverFlags);
                        const bool active = ImGui::IsItemActive();

                        if (hovered)
                        {
                            s_HoveredSerial = entry.Serial;
                        }

                        const ImU32 slotAccent = entry.IsContainer ? ThemePalette::FiligreeGold : 0u;
                        DrawOrnateSlotWell(dl, pMin, pMax, slotAccent, hovered, active, false, 3.5f);

                        const ImTextureRef thumb = AssetGrid_AcquireThumbHued(
                            AssetTextureKind::Static,
                            entry.Graphic,
                            entry.Hue,
                            entry.PartialHue,
                            40);
                        if (AssetTextureCache_IsReady(thumb))
                        {
                            dl->AddImage(
                                thumb,
                                ImVec2(pMin.x + 6.0f, pMin.y + 6.0f),
                                ImVec2(pMax.x - 6.0f, pMax.y - 6.0f));
                        }

                        if (entry.IsContainer)
                        {
                            // Subtle gilded corner diamond indicator for nested bag containers
                            const float dx = pMin.x + 7.0f;
                            const float dy = pMin.y + 7.0f;
                            dl->AddQuadFilled(
                                ImVec2(dx, dy - 3.0f),
                                ImVec2(dx + 3.0f, dy),
                                ImVec2(dx, dy + 3.0f),
                                ImVec2(dx - 3.0f, dy),
                                ThemePalette::HighlightGild);
                        }

                        if (entry.Count > 1u)
                        {
                            char cntBuf[16] = {};
                            GridInventory_FormatStackCount(entry.Count, cntBuf, sizeof(cntBuf));
                            DrawOrnateQuantityPill(dl, pMax, cntBuf, ThemePalette::BrightGold);
                        }

                        // Canonical stock 0x07/0x08 drag-drop & targeting ONLY (zero custom item-move RPCs!)
                        const bool targeting = g_Target.IsTargeting();
                        if (hovered && cursorState.Enabled &&
                            (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                             ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
                        {
                            clickedAnyCell = true;
                            const uint32_t dropTarget =
                                entry.IsContainer ? entry.Serial : activeBag->Serial;
                            if (GridInventory_CanDropIntoContainer(cursorState, dropTarget) &&
                                !IsInsideContainerHierarchy(dropTarget, cursorState.Serial))
                            {
                                g_Game.DropItem(static_cast<int>(dropTarget), 0xFFFF, 0xFFFF, 0);
                            }
                        }
                        else if (hovered && !cursorState.Enabled && targeting &&
                                 ImGui::IsMouseClicked(ImGuiMouseButton_Left))
                        {
                            clickedAnyCell = true;
                            g_Target.SendTargetObject(static_cast<int>(entry.Serial));
                        }

                        if (hovered && !cursorState.Enabled && !targeting &&
                            ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                        {
                            clickedAnyCell = true;
                            g_Game.DoubleClick(entry.Serial);
                        }

                        if (active && !cursorState.Enabled && !targeting &&
                            ImGui::IsMouseDragging(ImGuiMouseButton_Left, 4.0f))
                        {
                            CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                            if (worldItem != nullptr)
                            {
                                g_Game.PickupItem(worldItem, 0, false);
                            }
                        }

                        if (ImGui::BeginPopupContextItem("##stashCellCtx"))
                        {
                            DrawOrnateWindowChrome(
                                ImGui::GetWindowDrawList(),
                                ImGui::GetWindowPos(),
                                ImGui::GetWindowSize(),
                                ThemePalette::BurnishedBrass,
                                true,
                                false,
                                true);
                            if (ImGui::MenuItem(entry.IsContainer ? "Open Container" : "Use Item"))
                            {
                                g_Game.DoubleClick(entry.Serial);
                            }
                            if (ImGui::MenuItem("Pick Up", nullptr, false, !cursorState.Enabled))
                            {
                                CGameItem *worldItem = g_World->FindWorldItem(entry.Serial);
                                if (worldItem != nullptr)
                                {
                                    g_Game.PickupItem(worldItem, 0, false);
                                }
                            }
                            ImGui::EndPopup();
                        }

                        ImGui::PopID();
                    }
                }

                // Drop held cursor item onto empty tab grid background -> canonical stock 0x08 DropItem
                if (cursorState.Enabled && !clickedAnyCell &&
                    ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) &&
                    (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                     ImGui::IsMouseReleased(ImGuiMouseButton_Left)))
                {
                    if (GridInventory_CanDropIntoContainer(cursorState, activeBag->Serial) &&
                        !IsInsideContainerHierarchy(activeBag->Serial, cursorState.Serial))
                    {
                        g_Game.DropItem(static_cast<int>(activeBag->Serial), 0xFFFF, 0xFFFF, 0);
                    }
                }
            }
        }
        ImGui::EndChild();

        OrnateSeparator(ThemePalette::AgedBronzeDim, 4.0f);

        // 4) Ornate Footer
        if (selectedTab != nullptr)
        {
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ThemePalette::IvoryTitle),
                "%s",
                selectedTab->Name.c_str());
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ThemePalette::StatValueGold),
                "%u items",
                static_cast<unsigned>(bagItems.size()));
            ImGui::SameLine(0.0f, 12.0f);
        }
        char tabCapBuf[24] = {};
        std::snprintf(
            tabCapBuf,
            sizeof(tabCapBuf),
            "%u / %u TABS",
            static_cast<unsigned>(s_StashState.Tabs.size()),
            static_cast<unsigned>(kStashMaxTabs));
        const ImVec2 badgePos = ImGui::GetCursorScreenPos();
        const ImVec2 badgeSz = DrawOrnateBadge(
            winDl, badgePos, tabCapBuf, ThemePalette::BurnishedBrass, ThemePalette::WarmParchment, 6.0f, 1.5f);
        ImGui::Dummy(badgeSz);
    }
    ImGui::End();
}

#endif // !XUO_HUD_UNIT_TEST

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
