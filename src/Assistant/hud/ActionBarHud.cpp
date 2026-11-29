// SPDX-License-Identifier: AGPL-3.0-or-later

#include "ActionBarHud.h"

#if defined(XUO_ASSISTANT)

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>

#include <external/gfx/imgui/imgui.h>

#include "GridInventoryHud.h"
#include "HudTheme.h"
#include "../AssistantWindow.h"
#include "../core/global.h"
#include "../core/itemcounters.h"
#include "../core/itemcounters_rules.h"
#include "../core/playerinventory.h"
#include "../core/world.h"
#include "../script/scriptstate.h"
#include "CrossUO.h"
#include "Gumps/GumpAbility.h"
#include "Network/ModernProtocol.h"
#include "Spells.h"

namespace xuoassist {
namespace hud {

namespace {

ActionBarState s_ActionBarState;
int s_ContextSlotIndex = -1;

ModernProtocol::HandlerId s_CastBarHandlerId = 0u;
ModernProtocol::HandlerId s_CooldownHandlerId = 0u;
ModernProtocol::HandlerId s_WelcomeHandlerId = 0u;
ModernProtocol::HandlerId s_CapsChangedHandlerId = 0u;
bool s_WasNegotiated = false;
SuppliesSnapshot s_CachedSupplies;
uint64_t s_CachedSuppliesRev = 0u;
uint64_t s_CachedInventoryRev = 0u;
bool s_HasCachedSupplies = false;

void CopyStr(char *dst, size_t dstSize, const char *src)
{
    if (dst == nullptr || dstSize == 0)
    {
        return;
    }
    if (src == nullptr)
    {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dstSize, "%s", src);
}

void ResolveSpellNameForClientId(
    const ActionBarState &state,
    uint16_t clientSpellId,
    char *outBuf,
    size_t outSize)
{
    if (outBuf == nullptr || outSize == 0u)
    {
        return;
    }
    if (clientSpellId == 0u)
    {
        CopyStr(outBuf, outSize, "Casting");
        return;
    }
    for (int i = 0; i < kActionBarSlotCount; ++i)
    {
        if (state.Slots[i].Kind == ActionSlotKind::Spell &&
            state.Slots[i].ActionId == static_cast<int>(clientSpellId) &&
            state.Slots[i].Label[0] != '\0')
        {
            CopyStr(outBuf, outSize, state.Slots[i].Label);
            return;
        }
    }

    const Spell *spell = GetSpellById(clientSpellId);
    if (spell != nullptr && spell->Name != nullptr && spell->Name[0] != '\0')
    {
        CopyStr(outBuf, outSize, spell->Name);
        return;
    }

    snprintf(outBuf, outSize, "Spell #%u", static_cast<unsigned>(clientSpellId));
}

void SetSlotCooldownWithRemaining(
    ActionBarState &state,
    int slotIndex,
    uint32_t remainingMs,
    uint32_t totalDurationMs,
    uint32_t nowTicks)
{
    if (slotIndex < 0 || slotIndex >= kActionBarSlotCount)
    {
        return;
    }
    if (remainingMs == 0u)
    {
        state.Cooldowns[slotIndex] = SlotCooldown();
        return;
    }
    const uint32_t totalMs = (totalDurationMs >= remainingMs) ? totalDurationMs : remainingMs;
    const uint32_t elapsedMs = totalMs - remainingMs;
    state.Cooldowns[slotIndex].StartTicks = nowTicks - elapsedMs;
    state.Cooldowns[slotIndex].DurationMs = totalMs;
}

void HandleWireCastBar(uint8_t /*op*/, const uint8_t *payload, size_t payloadLen)
{
    WireCastBarPacket packet;
    if (!ActionBar_DecodeCastBarPayload(payload, payloadLen, packet))
    {
        return;
    }
    if (g_PlayerSerial == 0u || packet.CasterSerial != g_PlayerSerial)
    {
        return;
    }

    ActionBarState &state = ActionBarHud_State();
    const uint16_t clientSpellId =
        (packet.SpellId == kUnknownWireSpellId) ? 0u : static_cast<uint16_t>(packet.SpellId + 1u);
    char spellName[48] = {};
    ResolveSpellNameForClientId(state, clientSpellId, spellName, sizeof(spellName));
    ActionBar_ApplyCastBarPacket(state, g_PlayerSerial, packet, spellName, g_Ticks);
}

void HandleWireCooldown(uint8_t /*op*/, const uint8_t *payload, size_t payloadLen)
{
    if (g_PlayerSerial == 0u)
    {
        return;
    }
    WireCooldownPacket packet;
    if (!ActionBar_DecodeCooldownPayload(payload, payloadLen, packet))
    {
        return;
    }
    ActionBar_ApplyCooldownPacket(ActionBarHud_State(), packet, g_Ticks);
}

void HandleProtocolWelcome(const ModernProtocol::WelcomeInfo & /*info*/)
{
    ActionBarState &state = ActionBarHud_State();
    if (state.Castbar.Authoritative)
    {
        ActionBar_ClearCast(state);
    }
    ActionBar_ClearAllCooldowns(state);
}

void HandleProtocolCapsChanged(const ModernProtocol::CapsChangeInfo &info)
{
    ActionBarState &state = ActionBarHud_State();
    if ((info.RevokedCapFlags & ModernProtocol::Cap_CastBar) != 0ULL && state.Castbar.Authoritative)
    {
        ActionBar_ClearCast(state);
    }
    if ((info.RevokedCapFlags & ModernProtocol::Cap_Cooldown) != 0ULL)
    {
        ActionBar_ClearAllCooldowns(state);
    }
}

struct ActionBarProtocolRegistrar
{
    ActionBarProtocolRegistrar()
    {
        ActionBarHud_RegisterProtocol();
    }
};

// Registers handlers at startup so packets arriving before the first HUD draw frame are handled.
ActionBarProtocolRegistrar s_ActionBarProtocolRegistrar;

struct QuickBindPreset
{
    ActionSlotKind Kind;
    int ActionId;
    uint16_t ItemHue;
    const char *Label;
    const char *Category;
};

const QuickBindPreset kQuickBindPresets[] = {
    { ActionSlotKind::Spell, 4, 0xFFFF, "Heal", "Magery" },
    { ActionSlotKind::Spell, 11, 0xFFFF, "Cure", "Magery" },
    { ActionSlotKind::Spell, 18, 0xFFFF, "Fireball", "Magery" },
    { ActionSlotKind::Spell, 29, 0xFFFF, "G. Heal", "Magery" },
    { ActionSlotKind::Spell, 30, 0xFFFF, "Lightning", "Magery" },
    { ActionSlotKind::Spell, 32, 0xFFFF, "Recall", "Magery" },
    { ActionSlotKind::Spell, 42, 0xFFFF, "E. Bolt", "Magery" },
    { ActionSlotKind::Spell, 51, 0xFFFF, "F. Strike", "Magery" },
    { ActionSlotKind::Spell, 201, 0xFFFF, "Cleanse", "Chivalry" },
    { ActionSlotKind::Spell, 202, 0xFFFF, "Close Wnd", "Chivalry" },
    { ActionSlotKind::Spell, 203, 0xFFFF, "Consecr.", "Chivalry" },
    { ActionSlotKind::Spell, 205, 0xFFFF, "Div. Fury", "Chivalry" },
    { ActionSlotKind::WeaponAbility, 0, 0xFFFF, "Primary", "Combat" },
    { ActionSlotKind::WeaponAbility, 1, 0xFFFF, "Secondary", "Combat" },
    { ActionSlotKind::SupplyItem, 0x0E21, 0xFFFF, "Bandage", "Supplies" },
    { ActionSlotKind::SupplyItem, 0x0F0C, 0xFFFF, "Heal Pot", "Supplies" },
    { ActionSlotKind::SupplyItem, 0x0F07, 0xFFFF, "Cure Pot", "Supplies" },
    { ActionSlotKind::SupplyItem, 0x0F0B, 0xFFFF, "Refr. Pot", "Supplies" },
    { ActionSlotKind::Skill, 46, 0xFFFF, "Meditate", "Skills" },
    { ActionSlotKind::Skill, 21, 0xFFFF, "Hiding", "Skills" },
    { ActionSlotKind::Skill, 32, 0xFFFF, "Spirit Spk", "Skills" },
    { ActionSlotKind::Skill, 38, 0xFFFF, "Tracking", "Skills" },
};

int CountItemInPlayerInventory(uint16_t graphic, uint16_t hue)
{
    int total = 0;
    PlayerInventory_ForEachItem(
        [&](const CGameItem *item, uint8_t) -> bool {
            if (item->Graphic == graphic && !item->Dragged &&
                ItemCounters_HueMatches(hue, item->Color))
            {
                total += (item->Count > 0u) ? static_cast<int>(item->Count) : 1;
            }
            return true;
        },
        /*recurseProtected=*/false);
    return total;
}

CGameItem *FindUsableItemInPlayerInventory(uint16_t graphic, uint16_t hue)
{
    CGameItem *best = nullptr;
    uint16_t bestColor = 0xFFFFu;
    PlayerInventory_ForEachItem(
        [&](const CGameItem *item, uint8_t) -> bool {
            if (item->Graphic != graphic || item->Count == 0u || item->Dragged)
            {
                return true;
            }
            if (!ItemCounters_HueMatches(hue, item->Color))
            {
                return true;
            }
            if (hue == 0xFFFFu)
            {
                if (best == nullptr || item->Color < bestColor)
                {
                    best = const_cast<CGameItem *>(item);
                    bestColor = item->Color;
                }
                return true;
            }
            best = const_cast<CGameItem *>(item);
            return false;
        },
        /*recurseProtected=*/false);
    return best;
}

int QuerySupplyCount(uint16_t graphic, uint16_t hue, const SuppliesSnapshot *cachedSupplies)
{
    if (cachedSupplies != nullptr)
    {
        for (size_t i = 0; i < cachedSupplies->Entries.size(); ++i)
        {
            const SupplyCounter &entry = cachedSupplies->Entries[i];
            const bool hueMatches = (hue == 0xFFFFu)
                ? (entry.Hue == 0xFFFFu)
                : (entry.Hue != 0xFFFFu && ItemCounters_HueMatches(hue, entry.Hue));
            if (entry.Graphic == graphic && hueMatches && entry.Count >= 0)
            {
                return entry.Count;
            }
        }
    }
    if (g_Player == nullptr || g_World == nullptr)
    {
        return 0;
    }
    return CountItemInPlayerInventory(graphic, hue);
}

void ExecuteActionSlot(ActionBarState &state, int slotIndex)
{
    if (slotIndex < 0 || slotIndex >= kActionBarSlotCount)
    {
        return;
    }
    const ActionSlot &slot = state.Slots[slotIndex];
    if (slot.Kind == ActionSlotKind::Empty || g_Player == nullptr || g_World == nullptr)
    {
        return;
    }

    switch (slot.Kind)
    {
        case ActionSlotKind::Spell:
        {
            g_Game.CastSpell(slot.ActionId);
            // Fall back to local heuristic castbar only on stock servers without Cap_CastBar.
            if (!ModernProtocol::HasCap(ModernProtocol::Cap_CastBar))
            {
                const uint32_t durMs =
                    (slot.CastDurationMs > 0u)
                        ? slot.CastDurationMs
                        : ActionBar_EstimateSpellCastMs(slot.ActionId);
                ActionBar_StartLocalCast(
                    state,
                    static_cast<uint16_t>(slot.ActionId),
                    slot.Label,
                    durMs,
                    g_Ticks);
            }
            break;
        }
        case ActionSlotKind::WeaponAbility:
        {
            CGumpAbility::OnAbilityUse(slot.ActionId == 1 ? 1 : 0);
            break;
        }
        case ActionSlotKind::SupplyItem:
        {
            const uint16_t graphic = static_cast<uint16_t>(slot.ActionId);
            CGameItem *found = FindUsableItemInPlayerInventory(graphic, slot.ItemHue);
            if (found != nullptr)
            {
                g_Game.DoubleClick(found->Serial);
                break;
            }
            if (AssistantWindow_IsAssistantInitialized())
            {
                ItemCounters_UseCounter(graphic, slot.ItemHue);
            }
            break;
        }
        case ActionSlotKind::Skill:
        {
            g_Game.UseSkill(slot.ActionId);
            break;
        }
        case ActionSlotKind::Empty:
        default:
            break;
    }
}

void DrawBuffStrip(const ImGuiViewport *viewport, float anchorBottomY)
{
    const vector<ScriptBuffEntry> buffs = ScriptBuffs_Snapshot();
    if (buffs.empty())
    {
        return;
    }

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f, anchorBottomY - 6.0f),
        ImGuiCond_Always,
        ImVec2(0.5f, 1.0f));

    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
                                   ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_NoBackground;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4.0f, 2.0f));
    if (ImGui::Begin("##ModernHudBuffStrip", nullptr, flags))
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const int maxVisible = 10;
        const int count = static_cast<int>(buffs.size()) < maxVisible
                              ? static_cast<int>(buffs.size())
                              : maxVisible;

        for (int i = 0; i < count; ++i)
        {
            if (i > 0)
            {
                ImGui::SameLine(0.0f, 4.0f);
            }
            const ScriptBuffEntry &buff = buffs[static_cast<size_t>(i)];
            const uint32_t remMs = ScriptBuffs_RemainingMs(buff, g_Ticks);
            const astr_t remText = ScriptBuffs_FormatRemaining(remMs);

            char chipLabel[48] = {};
            const char *rawName = buff.Name.empty() ? "Buff" : buff.Name.c_str();
            if (!remText.empty())
            {
                snprintf(chipLabel, sizeof(chipLabel), "%.12s %s", rawName, remText.c_str());
            }
            else
            {
                snprintf(chipLabel, sizeof(chipLabel), "%.14s", rawName);
            }

            const ImVec2 textSize = ImGui::CalcTextSize(chipLabel);
            const ImVec2 chipSize(textSize.x + 20.0f, textSize.y + 9.0f);
            const ImVec2 pMin = ImGui::GetCursorScreenPos();
            const ImVec2 pMax(pMin.x + chipSize.x, pMin.y + chipSize.y);

            ImGui::PushID(i);
            ImGui::InvisibleButton("##buffChip", chipSize);
            const bool hovered = ImGui::IsItemHovered();
            ImGui::PopID();

            const ImU32 chipAccent = hovered ? ThemePalette::HighlightGild : ThemePalette::BurnishedBrass;
            DrawDropShadow(dl, pMin, pMax, 3.0f, 5.0f, 0.7f);
            DrawBeveledFrame(dl, pMin, pMax, ThemePalette::ObsidianPanel, chipAccent, 3.0f, hovered ? 1.5f : 1.15f);

            // Subtle gilded diamond pip on left edge of buff pill
            const float cy = (pMin.y + pMax.y) * 0.5f;
            const float cx = pMin.x + 7.5f;
            dl->AddQuadFilled(
                ImVec2(cx, cy - 2.8f),
                ImVec2(cx + 2.8f, cy),
                ImVec2(cx, cy + 2.8f),
                ImVec2(cx - 2.8f, cy),
                hovered ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold);

            const ImVec2 txtPos(std::floor(pMin.x + 14.0f), std::floor(pMin.y + (chipSize.y - textSize.y) * 0.5f));
            dl->AddText(ImVec2(txtPos.x + 1.0f, txtPos.y + 1.0f), ThemePalette::TextShadow, chipLabel);
            dl->AddText(txtPos, ThemePalette::IvoryTitle, chipLabel);

            if (hovered)
            {
                ImGui::BeginTooltip();
                DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::FiligreeGold);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::IvoryTitle),
                    "%s",
                    rawName);
                OrnateSeparator(ThemePalette::AgedBronzeDim, 3.0f);
                if (!remText.empty())
                {
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(ThemePalette::StatValueGold),
                        "Remaining: %s",
                        remText.c_str());
                }
                else
                {
                    ImGui::TextDisabled("Active Effect");
                }
                ImGui::EndTooltip();
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleVar();
}

float DrawCastbar(const ImGuiViewport *viewport, ActionBarState &state, float anchorBottomY)
{
    const float progress = ActionBar_GetCastProgress(state.Castbar, g_Ticks);
    if (progress < 0.0f)
    {
        if (state.Castbar.Active)
        {
            ActionBar_ClearCast(state);
        }
        return anchorBottomY;
    }

    const bool interrupted = ActionBar_IsCastInterruptFlashing(state.Castbar, g_Ticks);

    const float barW = 304.0f;
    const float barH = 22.0f;
    const float padX = 10.0f;
    const float padY = 6.0f;
    const float windowW = barW + padX * 2.0f;
    const float windowH = barH + padY * 2.0f;

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x * 0.5f, anchorBottomY - 6.0f),
        ImGuiCond_Always,
        ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(windowW, windowH), ImGuiCond_Always);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_NoBackground;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(padX, padY));
    if (ImGui::Begin("##ModernHudCastbar", nullptr, flags))
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winMax(winPos.x + windowW, winPos.y + windowH);

        char castLabel[80] = {};
        const char *spellName =
            state.Castbar.Label[0] != '\0' ? state.Castbar.Label : "Casting";
        if (interrupted)
        {
            snprintf(castLabel, sizeof(castLabel), "%s  Interrupted", spellName);
        }
        else
        {
            const uint32_t remMs = ActionBar_GetCastRemainingMs(state.Castbar, g_Ticks);
            snprintf(
                castLabel,
                sizeof(castLabel),
                "%s  %.1fs",
                spellName,
                static_cast<double>(remMs) / 1000.0);
        }

        const ImU32 fillBottom = interrupted ? ThemePalette::HealthBottom : ThemePalette::CastBottom;
        const ImU32 fillTop = interrupted ? ThemePalette::HealthTop : ThemePalette::CastTop;
        const ImU32 borderCol =
            interrupted
                ? ThemePalette::CrimsonAccent
                : (state.Castbar.Authoritative ? ThemePalette::HighlightGild : ThemePalette::FiligreeGold);

        DrawOrnatePanel(dl, winPos, winMax, borderCol, 5.0f, true, true, false);

        const ImVec2 pMin(winPos.x + padX, winPos.y + padY);
        const ImVec2 pMax(pMin.x + barW, pMin.y + barH);
        DrawOrnateBar(dl, pMin, pMax, progress, fillBottom, fillTop, borderCol, castLabel, true, true);
        ImGui::Dummy(ImVec2(barW, barH));
    }
    ImGui::End();
    ImGui::PopStyleVar(2);

    return anchorBottomY - windowH - 6.0f;
}

} // namespace

uint32_t ActionBar_EstimateSpellCastMs(int spellId)
{
    // Standard UO Magery 1..64 circle-based heuristic (0.5s .. 2.25s).
    if (spellId >= 1 && spellId <= 64)
    {
        const int circle = (spellId - 1) / 8; // 0..7
        return static_cast<uint32_t>(500 + circle * 250);
    }
    // Necromancy (101..117) / Chivalry (201..210) / Bushido / Ninjitsu / Spellweaving
    if (spellId >= 101 && spellId <= 700)
    {
        return 1250u;
    }
    return 1000u;
}

void ActionBar_InitDefaults(ActionBarState &state)
{
    static const char *const kDefaultKeys[kActionBarSlotCount] = {
        "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "="
    };

    for (int i = 0; i < kActionBarSlotCount; ++i)
    {
        state.Slots[i] = ActionSlot();
        CopyStr(state.Slots[i].Keybind, sizeof(state.Slots[i].Keybind), kDefaultKeys[i]);
        state.Cooldowns[i] = SlotCooldown();
    }

    ActionBar_BindSlot(state, 0, ActionSlotKind::Spell, 4, "Heal");
    ActionBar_BindSlot(state, 1, ActionSlotKind::Spell, 11, "Cure");
    ActionBar_BindSlot(state, 2, ActionSlotKind::Spell, 29, "G. Heal");
    ActionBar_BindSlot(state, 3, ActionSlotKind::Spell, 18, "Fireball");
    ActionBar_BindSlot(state, 4, ActionSlotKind::Spell, 30, "Lightning");
    ActionBar_BindSlot(state, 5, ActionSlotKind::Spell, 42, "E. Bolt");
    ActionBar_BindSlot(state, 6, ActionSlotKind::Spell, 51, "F. Strike");
    ActionBar_BindSlot(state, 7, ActionSlotKind::Spell, 32, "Recall");
    ActionBar_BindSlot(state, 8, ActionSlotKind::WeaponAbility, 0, "Primary");
    ActionBar_BindSlot(state, 9, ActionSlotKind::WeaponAbility, 1, "Secondary");
    ActionBar_BindSlot(state, 10, ActionSlotKind::SupplyItem, 0x0E21, "Bandage");
    ActionBar_BindSlot(state, 11, ActionSlotKind::SupplyItem, 0x0F0C, "Heal Pot");

    ActionBar_ClearCast(state);
    state.Initialized = true;
}

void ActionBar_BindSlot(
    ActionBarState &state,
    int slotIndex,
    ActionSlotKind kind,
    int actionId,
    const char *label,
    uint16_t itemHue,
    uint32_t castDurationMs)
{
    if (slotIndex < 0 || slotIndex >= kActionBarSlotCount)
    {
        return;
    }
    ActionSlot &slot = state.Slots[slotIndex];
    slot.Kind = kind;
    slot.ActionId = actionId;
    slot.ItemHue = itemHue;
    CopyStr(slot.Label, sizeof(slot.Label), label);
    if (kind == ActionSlotKind::Spell)
    {
        slot.CastDurationMs =
            (castDurationMs > 0u) ? castDurationMs : ActionBar_EstimateSpellCastMs(actionId);
    }
    else
    {
        slot.CastDurationMs = castDurationMs;
    }
}

void ActionBar_StartLocalCast(
    ActionBarState &state,
    uint16_t spellId,
    const char *label,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    if (durationMs == 0u)
    {
        return;
    }
    // Authoritative server cast takes priority while still active (unless only flashing interrupt).
    if (state.Castbar.Active && state.Castbar.Authoritative && !state.Castbar.Interrupted &&
        ActionBar_GetCastProgress(state.Castbar, nowTicks) >= 0.0f)
    {
        return;
    }
    state.Castbar = CastbarState();
    state.Castbar.Active = true;
    state.Castbar.Authoritative = false;
    state.Castbar.SpellId = spellId;
    state.Castbar.StartTicks = nowTicks;
    state.Castbar.DurationMs = durationMs;
    CopyStr(state.Castbar.Label, sizeof(state.Castbar.Label), label);
}

void ActionBar_SetAuthoritativeCast(
    ActionBarState &state,
    uint16_t spellId,
    const char *label,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    if (durationMs == 0u)
    {
        ActionBar_ClearCast(state);
        return;
    }
    state.Castbar = CastbarState();
    state.Castbar.Active = true;
    state.Castbar.Authoritative = true;
    state.Castbar.SpellId = spellId;
    state.Castbar.StartTicks = nowTicks;
    state.Castbar.DurationMs = durationMs;
    CopyStr(state.Castbar.Label, sizeof(state.Castbar.Label), label);
}

void ActionBar_ClearCast(ActionBarState &state)
{
    state.Castbar = CastbarState();
}

bool ActionBar_IsCastInterruptFlashing(const CastbarState &castbar, uint32_t nowTicks)
{
    if (!castbar.Active || !castbar.Interrupted)
    {
        return false;
    }
    return static_cast<int32_t>(castbar.FlashEndTicks - nowTicks) > 0;
}

float ActionBar_GetCastProgress(const CastbarState &castbar, uint32_t nowTicks)
{
    if (!castbar.Active)
    {
        return -1.0f;
    }
    if (castbar.Interrupted)
    {
        return ActionBar_IsCastInterruptFlashing(castbar, nowTicks)
                   ? ClampFraction(castbar.InterruptedProgress)
                   : -1.0f;
    }
    if (castbar.DurationMs == 0u)
    {
        return -1.0f;
    }
    const int32_t elapsed = static_cast<int32_t>(nowTicks - castbar.StartTicks);
    if (elapsed < 0)
    {
        return 0.0f;
    }
    if (static_cast<uint32_t>(elapsed) >= castbar.DurationMs)
    {
        return -1.0f;
    }
    return static_cast<float>(elapsed) / static_cast<float>(castbar.DurationMs);
}

uint32_t ActionBar_GetCastRemainingMs(const CastbarState &castbar, uint32_t nowTicks)
{
    if (!castbar.Active || castbar.Interrupted || castbar.DurationMs == 0u)
    {
        return 0u;
    }
    const int32_t elapsed = static_cast<int32_t>(nowTicks - castbar.StartTicks);
    if (elapsed < 0)
    {
        return castbar.DurationMs;
    }
    if (static_cast<uint32_t>(elapsed) >= castbar.DurationMs)
    {
        return 0u;
    }
    return castbar.DurationMs - static_cast<uint32_t>(elapsed);
}

void ActionBar_SetSlotCooldown(
    ActionBarState &state,
    int slotIndex,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    if (slotIndex < 0 || slotIndex >= kActionBarSlotCount)
    {
        return;
    }
    state.Cooldowns[slotIndex].StartTicks = nowTicks;
    state.Cooldowns[slotIndex].DurationMs = durationMs;
}

void ActionBar_SetSpellCooldown(
    ActionBarState &state,
    uint16_t spellId,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    for (int i = 0; i < kActionBarSlotCount; ++i)
    {
        if (state.Slots[i].Kind == ActionSlotKind::Spell &&
            state.Slots[i].ActionId == static_cast<int>(spellId))
        {
            ActionBar_SetSlotCooldown(state, i, durationMs, nowTicks);
        }
    }
}

uint32_t ActionBar_GetSlotCooldownRemainingMs(
    const ActionBarState &state,
    int slotIndex,
    uint32_t nowTicks)
{
    if (slotIndex < 0 || slotIndex >= kActionBarSlotCount)
    {
        return 0u;
    }
    const SlotCooldown &cd = state.Cooldowns[slotIndex];
    if (cd.DurationMs == 0u)
    {
        return 0u;
    }
    const int32_t elapsed = static_cast<int32_t>(nowTicks - cd.StartTicks);
    if (elapsed < 0)
    {
        return cd.DurationMs;
    }
    if (static_cast<uint32_t>(elapsed) >= cd.DurationMs)
    {
        return 0u;
    }
    return cd.DurationMs - static_cast<uint32_t>(elapsed);
}

float ActionBar_GetSlotCooldownFraction(
    const ActionBarState &state,
    int slotIndex,
    uint32_t nowTicks)
{
    if (slotIndex < 0 || slotIndex >= kActionBarSlotCount)
    {
        return 0.0f;
    }
    const SlotCooldown &cd = state.Cooldowns[slotIndex];
    if (cd.DurationMs == 0u)
    {
        return 0.0f;
    }
    const uint32_t rem = ActionBar_GetSlotCooldownRemainingMs(state, slotIndex, nowTicks);
    return rem > 0u ? (static_cast<float>(rem) / static_cast<float>(cd.DurationMs)) : 0.0f;
}

bool ActionBar_DecodeCastBarPayload(
    const uint8_t *payload,
    size_t payloadLen,
    WireCastBarPacket &outPacket)
{
    if (payload == nullptr || payloadLen != kCastBarPayloadBytes)
    {
        return false;
    }
    const uint8_t rawState = payload[4];
    if (rawState > static_cast<uint8_t>(WireCastBarState::Interrupt))
    {
        return false;
    }

    outPacket.CasterSerial = ModernProtocol::ReadU32BE(payload + 0);
    outPacket.State = rawState;
    outPacket.SpellId = ModernProtocol::ReadU16BE(payload + 5);
    outPacket.RemainingMs = ModernProtocol::ReadU32BE(payload + 7);
    outPacket.TotalDurationMs = ModernProtocol::ReadU32BE(payload + 11);
    outPacket.Flags = payload[15];
    return true;
}

bool ActionBar_DecodeCooldownPayload(
    const uint8_t *payload,
    size_t payloadLen,
    WireCooldownPacket &outPacket)
{
    if (payload == nullptr || payloadLen != kCooldownPayloadBytes)
    {
        return false;
    }
    const uint8_t rawCategory = payload[0];
    if (rawCategory > static_cast<uint8_t>(WireCooldownCategory::Ability))
    {
        return false;
    }

    outPacket.Category = rawCategory;
    outPacket.ActionId = ModernProtocol::ReadU16BE(payload + 1);
    outPacket.RemainingMs = ModernProtocol::ReadU32BE(payload + 3);
    outPacket.TotalDurationMs = ModernProtocol::ReadU32BE(payload + 7);
    return true;
}

uint16_t ActionBar_PotionEffectToGraphic(uint16_t potionActionId)
{
    // Maps ModernUO PotionEffect enum values (BasePotion.cs) to UO potion bottle graphics.
    switch (potionActionId)
    {
        case 0: // Nightsight
            return 0x0F06u;
        case 1: // CureLesser
        case 2: // Cure
        case 3: // CureGreater
            return 0x0F07u;
        case 4: // Agility
        case 5: // AgilityGreater
            return 0x0F08u;
        case 6: // Strength
        case 7: // StrengthGreater
            return 0x0F09u;
        case 8:  // PoisonLesser
        case 9:  // Poison
        case 10: // PoisonGreater
        case 11: // PoisonDeadly
            return 0x0F0Au;
        case 12: // Refresh
        case 13: // RefreshTotal
            return 0x0F0Bu;
        case 14: // HealLesser
        case 15: // Heal
        case 16: // HealGreater
            return 0x0F0Cu;
        case 17: // ExplosionLesser
        case 18: // Explosion
        case 19: // ExplosionGreater
            return 0x0F0Du;
        default:
            return potionActionId;
    }
}

void ActionBar_ApplyCastBarPacket(
    ActionBarState &state,
    uint32_t playerSerial,
    const WireCastBarPacket &packet,
    const char *resolvedSpellName,
    uint32_t nowTicks)
{
    if (playerSerial == 0u || packet.CasterSerial != playerSerial)
    {
        return;
    }

    const uint16_t clientSpellId =
        (packet.SpellId == kUnknownWireSpellId) ? 0u : static_cast<uint16_t>(packet.SpellId + 1u);
    const WireCastBarState wireState = static_cast<WireCastBarState>(packet.State);

    switch (wireState)
    {
        case WireCastBarState::Start:
        case WireCastBarState::Update:
        {
            const uint32_t totalMs =
                (packet.TotalDurationMs > 0u) ? packet.TotalDurationMs : packet.RemainingMs;
            if (totalMs == 0u || packet.RemainingMs == 0u)
            {
                ActionBar_ClearCast(state);
                return;
            }
            const uint32_t remMs = (packet.RemainingMs <= totalMs) ? packet.RemainingMs : totalMs;
            const uint32_t elapsedMs = totalMs - remMs;

            state.Castbar = CastbarState();
            state.Castbar.Active = true;
            state.Castbar.Authoritative = true;
            state.Castbar.Interrupted = false;
            state.Castbar.Flags = static_cast<uint8_t>(
                packet.Flags & (kCastBarFlagInterruptible | kCastBarFlagChanneled));
            state.Castbar.SpellId = clientSpellId;
            state.Castbar.StartTicks = nowTicks - elapsedMs;
            state.Castbar.DurationMs = totalMs;
            CopyStr(
                state.Castbar.Label,
                sizeof(state.Castbar.Label),
                (resolvedSpellName != nullptr && resolvedSpellName[0] != '\0')
                    ? resolvedSpellName
                    : "Casting");
            break;
        }
        case WireCastBarState::Finish:
        {
            ActionBar_ClearCast(state);
            break;
        }
        case WireCastBarState::Interrupt:
        {
            float frozenProgress = 1.0f;
            if (state.Castbar.Active && !state.Castbar.Interrupted)
            {
                const float cur = ActionBar_GetCastProgress(state.Castbar, nowTicks);
                if (cur >= 0.0f)
                {
                    frozenProgress = cur;
                }
            }
            char savedLabel[48] = {};
            if (resolvedSpellName != nullptr && resolvedSpellName[0] != '\0')
            {
                CopyStr(savedLabel, sizeof(savedLabel), resolvedSpellName);
            }
            else if (state.Castbar.Label[0] != '\0')
            {
                CopyStr(savedLabel, sizeof(savedLabel), state.Castbar.Label);
            }
            else
            {
                CopyStr(savedLabel, sizeof(savedLabel), "Casting");
            }

            state.Castbar = CastbarState();
            state.Castbar.Active = true;
            state.Castbar.Authoritative = true;
            state.Castbar.Interrupted = true;
            state.Castbar.Flags = static_cast<uint8_t>(
                packet.Flags & (kCastBarFlagInterruptible | kCastBarFlagChanneled));
            state.Castbar.SpellId = clientSpellId;
            state.Castbar.DurationMs = packet.TotalDurationMs;
            state.Castbar.FlashEndTicks = nowTicks + kCastInterruptFlashMs;
            state.Castbar.InterruptedProgress = (frozenProgress > 0.12f) ? frozenProgress : 1.0f;
            CopyStr(state.Castbar.Label, sizeof(state.Castbar.Label), savedLabel);
            break;
        }
        default:
            break;
    }
}

void ActionBar_ApplyCooldownPacket(
    ActionBarState &state,
    const WireCooldownPacket &packet,
    uint32_t nowTicks)
{
    const WireCooldownCategory category = static_cast<WireCooldownCategory>(packet.Category);
    switch (category)
    {
        case WireCooldownCategory::Spell:
        {
            const bool applyAll = (packet.ActionId == kUnknownWireSpellId);
            const int clientSpellId =
                applyAll ? 0 : static_cast<int>(packet.ActionId + 1u);
            for (int i = 0; i < kActionBarSlotCount; ++i)
            {
                if (state.Slots[i].Kind == ActionSlotKind::Spell &&
                    (applyAll || state.Slots[i].ActionId == clientSpellId))
                {
                    SetSlotCooldownWithRemaining(
                        state, i, packet.RemainingMs, packet.TotalDurationMs, nowTicks);
                }
            }
            break;
        }
        case WireCooldownCategory::Potion:
        {
            const uint16_t mappedGraphic = ActionBar_PotionEffectToGraphic(packet.ActionId);
            for (int i = 0; i < kActionBarSlotCount; ++i)
            {
                if (state.Slots[i].Kind == ActionSlotKind::SupplyItem &&
                    (state.Slots[i].ActionId == static_cast<int>(mappedGraphic) ||
                     state.Slots[i].ActionId == static_cast<int>(packet.ActionId)))
                {
                    SetSlotCooldownWithRemaining(
                        state, i, packet.RemainingMs, packet.TotalDurationMs, nowTicks);
                }
            }
            break;
        }
        case WireCooldownCategory::Bandage:
        {
            for (int i = 0; i < kActionBarSlotCount; ++i)
            {
                if (state.Slots[i].Kind == ActionSlotKind::SupplyItem &&
                    state.Slots[i].ActionId == 0x0E21)
                {
                    SetSlotCooldownWithRemaining(
                        state, i, packet.RemainingMs, packet.TotalDurationMs, nowTicks);
                }
            }
            break;
        }
        case WireCooldownCategory::Skill:
        {
            for (int i = 0; i < kActionBarSlotCount; ++i)
            {
                if (state.Slots[i].Kind == ActionSlotKind::Skill &&
                    state.Slots[i].ActionId == static_cast<int>(packet.ActionId))
                {
                    SetSlotCooldownWithRemaining(
                        state, i, packet.RemainingMs, packet.TotalDurationMs, nowTicks);
                }
            }
            break;
        }
        case WireCooldownCategory::Ability:
        {
            if (packet.ActionId >= 400u)
            {
                // Bushido/Ninjitsu SpecialMove SpellRegistry IDs map to 1-based spell slots.
                const int clientMoveId = static_cast<int>(packet.ActionId + 1u);
                for (int i = 0; i < kActionBarSlotCount; ++i)
                {
                    if (state.Slots[i].Kind == ActionSlotKind::Spell &&
                        state.Slots[i].ActionId == clientMoveId)
                    {
                        SetSlotCooldownWithRemaining(
                            state, i, packet.RemainingMs, packet.TotalDurationMs, nowTicks);
                    }
                }
            }
            else
            {
                // WeaponAbility cooldown is per-mobile (shared across primary & secondary slots).
                for (int i = 0; i < kActionBarSlotCount; ++i)
                {
                    if (state.Slots[i].Kind == ActionSlotKind::WeaponAbility)
                    {
                        SetSlotCooldownWithRemaining(
                            state, i, packet.RemainingMs, packet.TotalDurationMs, nowTicks);
                    }
                }
            }
            break;
        }
        default:
            break;
    }
}

void ActionBar_ClearAllCooldowns(ActionBarState &state)
{
    for (int i = 0; i < kActionBarSlotCount; ++i)
    {
        state.Cooldowns[i] = SlotCooldown();
    }
}

ActionBarState &ActionBarHud_State()
{
    if (!s_ActionBarState.Initialized)
    {
        ActionBar_InitDefaults(s_ActionBarState);
    }
    return s_ActionBarState;
}

void ActionBarHud_SetAuthoritativeCast(
    uint16_t spellId,
    const char *label,
    uint32_t durationMs,
    uint32_t nowTicks)
{
    ActionBar_SetAuthoritativeCast(ActionBarHud_State(), spellId, label, durationMs, nowTicks);
}

void ActionBarHud_ClearCast()
{
    ActionBar_ClearCast(ActionBarHud_State());
}

void ActionBarHud_SetCooldown(int slotIndex, uint32_t durationMs, uint32_t nowTicks)
{
    ActionBar_SetSlotCooldown(ActionBarHud_State(), slotIndex, durationMs, nowTicks);
}

void ActionBarHud_SetSpellCooldown(uint16_t spellId, uint32_t durationMs, uint32_t nowTicks)
{
    ActionBar_SetSpellCooldown(ActionBarHud_State(), spellId, durationMs, nowTicks);
}

void ActionBarHud_RegisterProtocol()
{
    if (s_CastBarHandlerId == 0u)
    {
        s_CastBarHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_CastBar, HandleWireCastBar);
    }
    if (s_CooldownHandlerId == 0u)
    {
        s_CooldownHandlerId = ModernProtocol::RegisterHandler(
            ModernProtocol::Op_Cooldown, HandleWireCooldown);
    }
    if (s_WelcomeHandlerId == 0u)
    {
        s_WelcomeHandlerId = ModernProtocol::RegisterWelcomeHandler(HandleProtocolWelcome);
    }
    if (s_CapsChangedHandlerId == 0u)
    {
        s_CapsChangedHandlerId = ModernProtocol::RegisterCapsChangedHandler(
            HandleProtocolCapsChanged);
    }
}

void ActionBarHud_UnregisterProtocol()
{
    if (s_CastBarHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(ModernProtocol::Op_CastBar, s_CastBarHandlerId);
        s_CastBarHandlerId = 0u;
    }
    if (s_CooldownHandlerId != 0u)
    {
        ModernProtocol::UnregisterHandler(ModernProtocol::Op_Cooldown, s_CooldownHandlerId);
        s_CooldownHandlerId = 0u;
    }
    if (s_WelcomeHandlerId != 0u)
    {
        ModernProtocol::UnregisterWelcomeHandler(s_WelcomeHandlerId);
        s_WelcomeHandlerId = 0u;
    }
    if (s_CapsChangedHandlerId != 0u)
    {
        ModernProtocol::UnregisterCapsChangedHandler(s_CapsChangedHandlerId);
        s_CapsChangedHandlerId = 0u;
    }
}

void ActionBarHud_Reset()
{
    // Preserve ModernProtocol subscriptions across logout/reconnect and HUD toggles.
    ActionBar_ClearCast(s_ActionBarState);
    ActionBar_ClearAllCooldowns(s_ActionBarState);
    s_ContextSlotIndex = -1;
    s_WasNegotiated = false;
    s_CachedSupplies = SuppliesSnapshot();
    s_CachedSuppliesRev = 0u;
    s_CachedInventoryRev = 0u;
    s_HasCachedSupplies = false;
}

void ActionBarHud_Draw(bool *settingsDrawerOpen, bool &craftingMenuOpen)
{
    if (ImGui::GetCurrentContext() == nullptr)
    {
        return;
    }
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    if (viewport == nullptr)
    {
        return;
    }

    ActionBarHud_RegisterProtocol();
    ActionBarState &state = ActionBarHud_State();

    // Clear authoritative state if the session disconnected or dropped ModernProtocol.
    const bool negotiated = ModernProtocol::IsNegotiated();
    if (s_WasNegotiated && !negotiated)
    {
        if (state.Castbar.Authoritative)
        {
            ActionBar_ClearCast(state);
        }
        ActionBar_ClearAllCooldowns(state);
    }
    s_WasNegotiated = negotiated;

    // Refresh cached supplies immediately whenever ItemCounters or PlayerInventory revisions advance.
    const SuppliesSnapshot *suppliesPtr = nullptr;
    if (AssistantWindow_IsAssistantInitialized() && g_Player != nullptr && g_World != nullptr)
    {
        const uint64_t counterRev = ItemCounters_Revision();
        const uint64_t invRev = PlayerInventory_GetRevision();
        if (!s_HasCachedSupplies || counterRev != s_CachedSuppliesRev || invRev != s_CachedInventoryRev)
        {
            s_CachedSupplies = ItemCounters_GetSupplies();
            s_CachedSuppliesRev = ItemCounters_Revision();
            s_CachedInventoryRev = PlayerInventory_GetRevision();
            s_HasCachedSupplies = true;
        }
        suppliesPtr = &s_CachedSupplies;
    }
    else
    {
        s_HasCachedSupplies = false;
    }

    const float slotSize = 48.0f;
    const float slotGap = 5.0f;
    const float orbRadius = 31.0f;
    const ImVec2 controlSpacing(6.0f, 4.0f);
    const float controlH = 18.0f;
    const float buttonWidth = std::max({
        56.0f,
        ImGui::CalcTextSize("Inventory").x + 8.0f,
        ImGui::CalcTextSize("Settings").x + 8.0f,
        ImGui::CalcTextSize("Crafting").x + 8.0f,
    });
    const float rightColW = buttonWidth * 2.0f + controlSpacing.x;
    const float barPadX = 14.0f;
    const float barPadY = 10.0f;
    const float barInnerW =
        (orbRadius * 2.0f + 12.0f) +
        (static_cast<float>(kActionBarSlotCount) * slotSize +
         static_cast<float>(kActionBarSlotCount - 1) * slotGap) +
        12.0f +
        (orbRadius * 2.0f + 10.0f) +
        rightColW;
    const float barH = orbRadius * 2.0f + barPadY * 2.0f;
    const float bottomMargin = 14.0f;

    const float actionBarTopY =
        viewport->WorkPos.y + viewport->WorkSize.y - bottomMargin - barH;

    // Draw castbar and buff strip anchored cleanly above the Action Bar.
    const float buffAnchorY = DrawCastbar(viewport, state, actionBarTopY);
    DrawBuffStrip(viewport, buffAnchorY);

    ImGui::SetNextWindowViewport(viewport->ID);
    ImGui::SetNextWindowPos(
        ImVec2(
            viewport->WorkPos.x + viewport->WorkSize.x * 0.5f,
            viewport->WorkPos.y + viewport->WorkSize.y - bottomMargin),
        ImGuiCond_Always,
        ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(barInnerW + barPadX * 2.0f, barH), ImGuiCond_Always);

    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoFocusOnAppearing |
                                   ImGuiWindowFlags_NoDocking |
                                   ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoTitleBar |
                                   ImGuiWindowFlags_NoBackground;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(barPadX, barPadY));
    if (ImGui::Begin("##ModernHudActionBar", nullptr, flags))
    {
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const ImVec2 winMax(winPos.x + winSize.x, winPos.y + winSize.y);

        // Read player vitals safely (null-safe on login / debug screen).
        const uint16_t hits = (g_Player != nullptr) ? g_Player->Hits : 0;
        const uint16_t maxHits = (g_Player != nullptr) ? g_Player->MaxHits : 0;
        const uint16_t mana = (g_Player != nullptr) ? g_Player->Mana : 0;
        const uint16_t maxMana = (g_Player != nullptr) ? g_Player->MaxMana : 0;
        const uint16_t stam = (g_Player != nullptr) ? g_Player->Stam : 0;
        const uint16_t maxStam = (g_Player != nullptr) ? g_Player->MaxStam : 0;
        const bool poisoned = (g_Player != nullptr) && g_Player->IsPoisoned();
        const bool mortal = (g_Player != nullptr) && g_Player->YellowHits();
        const bool warmode = (g_Player != nullptr) && g_Player->Warmode;

        const ImU32 barAccent = warmode ? ThemePalette::CrimsonAccent : ThemePalette::BurnishedBrass;
        DrawOrnatePanel(dl, winPos, winMax, barAccent, 6.0f, true, true, true);

        const float hpFrac = (maxHits > 0u) ? (static_cast<float>(hits) / static_cast<float>(maxHits)) : 0.0f;
        const float mpFrac = (maxMana > 0u) ? (static_cast<float>(mana) / static_cast<float>(maxMana)) : 0.0f;
        const float stFrac = (maxStam > 0u) ? (static_cast<float>(stam) / static_cast<float>(maxStam)) : 0.0f;

        // 1) Left: Alchemical Hit Points Orb
        {
            const ImVec2 orbStart = ImGui::GetCursorScreenPos();
            const ImVec2 orbCenter(orbStart.x + orbRadius, orbStart.y + orbRadius);
            ImU32 hpBottom = ThemePalette::HealthBottom;
            ImU32 hpTop = ThemePalette::HealthTop;
            if (poisoned)
            {
                hpBottom = ThemePalette::PoisonBottom;
                hpTop = ThemePalette::PoisonTop;
            }
            else if (mortal)
            {
                hpBottom = ThemePalette::MortalBottom;
                hpTop = ThemePalette::MortalTop;
            }
            char hpText[24] = {};
            snprintf(hpText, sizeof(hpText), "%u", static_cast<unsigned>(hits));
            DrawVitalOrb(
                dl,
                orbCenter,
                orbRadius,
                hpFrac,
                hpBottom,
                hpTop,
                warmode ? ThemePalette::WarModeActive : ThemePalette::BurnishedBrass,
                hpText,
                "HP");
            ImGui::InvisibleButton("##hpOrb", ImVec2(orbRadius * 2.0f, orbRadius * 2.0f));
            if (ImGui::IsItemHovered())
            {
                ImGui::BeginTooltip();
                DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::CrimsonAccent);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::IvoryTitle),
                    "Hit Points: %u / %u",
                    static_cast<unsigned>(hits),
                    static_cast<unsigned>(maxHits));
                if (poisoned)
                {
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemePalette::EmeraldAccent), "Poisoned");
                }
                if (mortal)
                {
                    ImGui::TextColored(ImGui::ColorConvertU32ToFloat4(ThemePalette::WarmAmberAccent), "Mortal Strike");
                }
                ImGui::EndTooltip();
            }
        }

        ImGui::SameLine(0.0f, 12.0f);

        // 2) Center: 12 Carved Action Slot Wells
        ImGui::BeginGroup();
        const float slotsTopPad = (orbRadius * 2.0f - slotSize) * 0.5f;
        if (slotsTopPad > 0.0f)
        {
            ImGui::Dummy(ImVec2(0.0f, slotsTopPad));
        }

        ImFont *slotFont = ImGui::GetFont();
        const float keyFontSize = ImGui::GetFontSize() * 0.82f;

        for (int i = 0; i < kActionBarSlotCount; ++i)
        {
            if (i > 0)
            {
                ImGui::SameLine(0.0f, slotGap);
            }

            const ActionSlot &slot = state.Slots[i];
            const ImVec2 pMin = ImGui::GetCursorScreenPos();
            const ImVec2 pMax(pMin.x + slotSize, pMin.y + slotSize);

            char btnId[24] = {};
            snprintf(btnId, sizeof(btnId), "##slot_%d", i);
            const bool clicked = ImGui::InvisibleButton(btnId, ImVec2(slotSize, slotSize));
            const bool hovered = ImGui::IsItemHovered();
            const bool active = ImGui::IsItemActive();

            if (clicked)
            {
                ExecuteActionSlot(state, i);
            }
            if (hovered && ImGui::IsMouseReleased(ImGuiMouseButton_Right))
            {
                s_ContextSlotIndex = i;
                ImGui::OpenPopup("##SlotQuickBind");
            }

            bool abilityActive = false;
            if (slot.Kind == ActionSlotKind::WeaponAbility)
            {
                const int abIdx = (slot.ActionId == 1) ? 1 : 0;
                abilityActive = ((g_Ability[abIdx] & 0x80) != 0);
            }

            ImU32 slotAccent = 0u;
            if (abilityActive)
            {
                slotAccent = ThemePalette::HighlightGild;
            }
            else if (slot.Kind == ActionSlotKind::Spell)
            {
                slotAccent = WithAlpha(ThemePalette::ArcaneAzure, 175);
            }
            else if (slot.Kind == ActionSlotKind::WeaponAbility)
            {
                slotAccent = WithAlpha(ThemePalette::WarmAmberAccent, 185);
            }
            else if (slot.Kind == ActionSlotKind::SupplyItem)
            {
                slotAccent = WithAlpha(ThemePalette::EmeraldAccent, 165);
            }
            else if (slot.Kind == ActionSlotKind::Skill)
            {
                slotAccent = WithAlpha(ThemePalette::RelicViolet, 165);
            }

            DrawOrnateSlotWell(dl, pMin, pMax, slotAccent, hovered, active, abilityActive, 4.0f);

            // Keybind badge (top-left, crisp scaled antique gold)
            if (slot.Keybind[0] != '\0')
            {
                const ImVec2 kbPos(std::floor(pMin.x + 4.0f), std::floor(pMin.y + 2.0f));
                const ImU32 kbCol = hovered ? ThemePalette::HighlightGild : ThemePalette::MutedAshText;
                if (slotFont != nullptr && keyFontSize > 0.0f)
                {
                    dl->AddText(slotFont, keyFontSize, ImVec2(kbPos.x + 1.0f, kbPos.y + 1.0f), ThemePalette::TextShadow, slot.Keybind);
                    dl->AddText(slotFont, keyFontSize, kbPos, kbCol, slot.Keybind);
                }
                else
                {
                    dl->AddText(kbPos, kbCol, slot.Keybind);
                }
            }

            // Short label (centered with shadow)
            if (slot.Kind != ActionSlotKind::Empty && slot.Label[0] != '\0')
            {
                const ImVec2 lblSize = ImGui::CalcTextSize(slot.Label);
                const float lx = std::floor(pMin.x + (slotSize - lblSize.x) * 0.5f);
                const float ly = std::floor(pMin.y + (slotSize - lblSize.y) * 0.5f + 2.0f);
                dl->PushClipRect(
                    ImVec2(pMin.x + 3.0f, pMin.y + 3.0f),
                    ImVec2(pMax.x - 3.0f, pMax.y - 3.0f),
                    true);
                dl->AddText(ImVec2(lx + 1.0f, ly + 1.0f), ThemePalette::TextShadow, slot.Label);
                dl->AddText(
                    ImVec2(lx, ly),
                    abilityActive ? ThemePalette::HighlightGild : ThemePalette::IvoryTitle,
                    slot.Label);
                dl->PopClipRect();
            }

            // Supply count dark-stone pill (bottom-right)
            if (slot.Kind == ActionSlotKind::SupplyItem)
            {
                const int count = QuerySupplyCount(
                    static_cast<uint16_t>(slot.ActionId), slot.ItemHue, suppliesPtr);
                char cntBuf[16] = {};
                snprintf(cntBuf, sizeof(cntBuf), "%d", count);
                DrawOrnateQuantityPill(
                    dl,
                    pMax,
                    cntBuf,
                    count > 0 ? ThemePalette::BrightGold : ThemePalette::StatNegative);
            }

            // Radial cooldown sweep overlay (driven by 0x04 Cooldown)
            const float cdFrac = ActionBar_GetSlotCooldownFraction(state, i, g_Ticks);
            if (cdFrac > 0.001f)
            {
                DrawRadialCooldownSweep(dl, pMin, pMax, cdFrac);
                const uint32_t cdRemMs = ActionBar_GetSlotCooldownRemainingMs(state, i, g_Ticks);
                char cdBuf[16] = {};
                snprintf(cdBuf, sizeof(cdBuf), "%.1f", static_cast<double>(cdRemMs) / 1000.0);
                const ImVec2 cdSize = ImGui::CalcTextSize(cdBuf);
                const ImVec2 cdPos(
                    std::floor(pMin.x + (slotSize - cdSize.x) * 0.5f),
                    std::floor(pMin.y + (slotSize - cdSize.y) * 0.5f));
                dl->AddText(ImVec2(cdPos.x + 1.0f, cdPos.y + 1.0f), ThemePalette::TextShadow, cdBuf);
                dl->AddText(cdPos, ThemePalette::HighlightGild, cdBuf);
            }

            if (hovered)
            {
                ImGui::BeginTooltip();
                DrawOrnateTooltipPopupChrome(
                    ImGui::GetWindowDrawList(),
                    slotAccent != 0u ? slotAccent : ThemePalette::BurnishedBrass);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::IvoryTitle),
                    "[%s] %s",
                    slot.Keybind,
                    slot.Kind == ActionSlotKind::Empty ? "Empty Slot" : slot.Label);
                if (abilityActive)
                {
                    ImGui::TextColored(
                        ImGui::ColorConvertU32ToFloat4(ThemePalette::HighlightGild),
                        "Weapon Ability Active");
                }
                OrnateSeparator(ThemePalette::AgedBronzeDim, 3.0f);
                ImGui::TextDisabled("Left-click: Use  |  Right-click: Rebind");
                ImGui::EndTooltip();
            }
        }

        // Right-click quick-bind popup
        if (ImGui::BeginPopup("##SlotQuickBind"))
        {
            DrawOrnateWindowChrome(
                ImGui::GetWindowDrawList(),
                ImGui::GetWindowPos(),
                ImGui::GetWindowSize(),
                ThemePalette::FiligreeGold,
                true,
                false,
                true);
            ImGui::TextColored(
                ImGui::ColorConvertU32ToFloat4(ThemePalette::HighlightGild),
                "Bind Action Slot %d",
                s_ContextSlotIndex + 1);
            OrnateSeparator(ThemePalette::BurnishedBrass, 4.0f);
            const size_t presetCount = sizeof(kQuickBindPresets) / sizeof(kQuickBindPresets[0]);
            for (size_t p = 0; p < presetCount; ++p)
            {
                const QuickBindPreset &preset = kQuickBindPresets[p];
                char itemLabel[64] = {};
                snprintf(itemLabel, sizeof(itemLabel), "[%s] %s", preset.Category, preset.Label);
                if (ImGui::MenuItem(itemLabel))
                {
                    ActionBar_BindSlot(
                        state,
                        s_ContextSlotIndex,
                        preset.Kind,
                        preset.ActionId,
                        preset.Label,
                        preset.ItemHue);
                }
            }
            OrnateSeparator(ThemePalette::AgedBronzeDim, 3.0f);
            if (ImGui::MenuItem("Clear Slot"))
            {
                ActionBar_BindSlot(state, s_ContextSlotIndex, ActionSlotKind::Empty, 0, "");
            }
            ImGui::EndPopup();
        }
        ImGui::EndGroup();

        ImGui::SameLine(0.0f, 12.0f);

        // 3) Right: Alchemical Mana Orb
        {
            const ImVec2 orbStart = ImGui::GetCursorScreenPos();
            const ImVec2 orbCenter(orbStart.x + orbRadius, orbStart.y + orbRadius);
            char mpText[24] = {};
            snprintf(mpText, sizeof(mpText), "%u", static_cast<unsigned>(mana));
            DrawVitalOrb(
                dl,
                orbCenter,
                orbRadius,
                mpFrac,
                ThemePalette::ManaBottom,
                ThemePalette::ManaTop,
                ThemePalette::BurnishedBrass,
                mpText,
                "MP");
            ImGui::InvisibleButton("##mpOrb", ImVec2(orbRadius * 2.0f, orbRadius * 2.0f));
            if (ImGui::IsItemHovered())
            {
                ImGui::BeginTooltip();
                DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::ArcaneAzure);
                ImGui::TextColored(
                    ImGui::ColorConvertU32ToFloat4(ThemePalette::IvoryTitle),
                    "Mana: %u / %u",
                    static_cast<unsigned>(mana),
                    static_cast<unsigned>(maxMana));
                ImGui::EndTooltip();
            }
        }

        ImGui::SameLine(0.0f, 10.0f);

        // 4) Far right: stamina and HUD controls
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, controlSpacing);
        ImGui::BeginGroup();
        {
            const ImVec2 stMin = ImGui::GetCursorScreenPos();
            const ImVec2 stMax(stMin.x + rightColW, stMin.y + controlH);
            char stText[24] = {};
            snprintf(stText, sizeof(stText), "ST %u/%u", static_cast<unsigned>(stam), static_cast<unsigned>(maxStam));
            DrawOrnateBar(
                dl,
                stMin,
                stMax,
                stFrac,
                ThemePalette::StaminaBottom,
                ThemePalette::StaminaTop,
                ThemePalette::AgedBronze,
                stText,
                true,
                false);
            ImGui::Dummy(ImVec2(rightColW, controlH));

            // Sculpted War / Peace toggle button
            {
                const ImVec2 btnMin = ImGui::GetCursorScreenPos();
                const float modeWidth = g_Player != nullptr ? buttonWidth : rightColW;
                const ImVec2 btnMax(btnMin.x + modeWidth, btnMin.y + controlH);
                const bool clicked =
                    ImGui::InvisibleButton("##warPeaceBtn", ImVec2(modeWidth, controlH));
                const bool hovered = ImGui::IsItemHovered();
                const ImU32 modeAccent = warmode ? ThemePalette::CrimsonAccent : ThemePalette::ArcaneAzure;
                DrawOrnateTab(dl, btnMin, btnMax, warmode ? "WAR" : "PEACE", warmode, hovered, modeAccent);
                if (clicked && g_Player != nullptr)
                {
                    g_Game.ChangeWarmode();
                }
            }

            if (g_Player != nullptr)
            {
                ImGui::SameLine();
                const ImVec2 btnMin = ImGui::GetCursorScreenPos();
                const ImVec2 btnMax(btnMin.x + buttonWidth, btnMin.y + controlH);
                if (ImGui::InvisibleButton("##inventoryBtn", ImVec2(buttonWidth, controlH)))
                {
                    GridInventoryHud_Toggle();
                }
                const bool hovered = ImGui::IsItemHovered();
                DrawOrnateTab(
                    dl,
                    btnMin,
                    btnMax,
                    "Inventory",
                    GridInventoryHud_IsOpen(),
                    hovered,
                    ThemePalette::FiligreeGold);
                if (hovered)
                {
                    ImGui::SetTooltip("Toggle Grid Inventory (Alt+B)");
                }
            }

            // Sculpted Modern Settings Drawer toggle button
            {
                const bool drawerOpen = (settingsDrawerOpen != nullptr) && *settingsDrawerOpen;
                const ImVec2 btnMin = ImGui::GetCursorScreenPos();
                const ImVec2 btnMax(btnMin.x + buttonWidth, btnMin.y + controlH);
                const bool clicked =
                    ImGui::InvisibleButton("##settingsDrawerBtn", ImVec2(buttonWidth, controlH));
                const bool hovered = ImGui::IsItemHovered();
                DrawOrnateTab(
                    dl,
                    btnMin,
                    btnMax,
                    "Settings",
                    drawerOpen,
                    hovered,
                    ThemePalette::FiligreeGold);
                if (clicked && settingsDrawerOpen != nullptr)
                {
                    *settingsDrawerOpen = !*settingsDrawerOpen;
                }
                if (hovered)
                {
                    ImGui::BeginTooltip();
                    DrawOrnateTooltipPopupChrome(ImGui::GetWindowDrawList(), ThemePalette::FiligreeGold);
                    ImGui::TextUnformatted("Modern Settings (Ctrl+Shift+M)");
                    ImGui::EndTooltip();
                }

                ImGui::SameLine();
                const ImVec2 craftingMin = ImGui::GetCursorScreenPos();
                const ImVec2 craftingMax(craftingMin.x + buttonWidth, craftingMin.y + controlH);
                const bool craftingClicked =
                    ImGui::InvisibleButton("##craftingMenuBtn", ImVec2(buttonWidth, controlH));
                DrawOrnateTab(dl, craftingMin, craftingMax, "Crafting", craftingMenuOpen,
                    ImGui::IsItemHovered(), ThemePalette::FiligreeGold);
                if (craftingClicked)
                {
                    craftingMenuOpen = !craftingMenuOpen;
                }
            }
        }
        ImGui::EndGroup();
        ImGui::PopStyleVar();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
}

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
