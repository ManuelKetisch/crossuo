// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xuoassist {
namespace hud {

// Canonical 0x07 StashTabSync constants (ADR-002 §3.3)
static constexpr uint8_t kStashSubOpRequestSnapshot = 0x01u;
static constexpr uint8_t kStashSubOpSnapshot = 0x02u;
static constexpr uint8_t kStashSubOpCreateTab = 0x03u;
static constexpr uint8_t kStashSubOpUpdateTab = 0x04u;
static constexpr uint8_t kStashSubOpDeleteTab = 0x05u;

static constexpr size_t kStashMaxTabs = 16u;
static constexpr size_t kStashMaxNameBytes = 32u;
static constexpr uint16_t kStashDefaultIconGraphic = 0x0E76u;

struct StashTabInfo
{
    uint8_t TabIndex = 0u;
    uint32_t ContainerSerial = 0u;
    uint16_t IconId = kStashDefaultIconGraphic;
    uint16_t Hue = 0u;
    std::string Name;
};

struct StashTabSnapshot
{
    uint32_t BankBoxSerial = 0u;
    std::vector<StashTabInfo> Tabs;
};

struct StashTabsState
{
    uint32_t BankBoxSerial = 0u;
    std::vector<StashTabInfo> Tabs;
    int SelectedTabIndex = 0;
    bool SnapshotReceived = false;
    uint32_t LastRequestTicks = 0u;
    bool HasSentRequest = false;
};

// Pure codec & state helpers (no ImGui/GL/world globals; safe for standalone C++14 L1 tests).
std::string StashTabs_SanitizeTabName(const std::string &raw);

bool StashTabs_DecodeSnapshot(
    const uint8_t *payload,
    size_t payloadLen,
    StashTabSnapshot &outSnapshot);

bool StashTabs_EncodeRequestSnapshot(std::vector<uint8_t> &outPayload);

bool StashTabs_EncodeCreateTab(
    uint16_t iconId,
    uint16_t hue,
    const std::string &name,
    std::vector<uint8_t> &outPayload);

bool StashTabs_EncodeUpdateTab(
    uint8_t tabIndex,
    uint16_t iconId,
    uint16_t hue,
    const std::string &name,
    std::vector<uint8_t> &outPayload);

bool StashTabs_EncodeDeleteTab(
    uint8_t tabIndex,
    std::vector<uint8_t> &outPayload);

void StashTabs_ApplySnapshot(StashTabsState &state, const StashTabSnapshot &snapshot);
void StashTabs_ClearState(StashTabsState &state);

const StashTabInfo *StashTabs_GetSelectedTab(const StashTabsState &state);

// Runtime HUD API (call inside ThemeGuard with valid ImGui context).
void StashTabsHud_RegisterProtocol();
void StashTabsHud_UnregisterProtocol();
uint32_t StashTabsHud_GetHoveredSerial();
void StashTabsHud_Draw();
void StashTabsHud_Reset();

} // namespace hud
} // namespace xuoassist

#endif // XUO_ASSISTANT
