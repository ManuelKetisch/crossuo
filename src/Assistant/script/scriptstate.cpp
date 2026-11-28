// SPDX-License-Identifier: AGPL-3.0-or-later
// SPDX-FileCopyrightText: 2020 Danny Angelo Carminati Grein

// See scriptstate.h. The original sources are managers/commandmanager.cpp
// (OnCommandSetGlobal/GetGlobal/ClearGlobals, the Timer family
// over m_Timers/m_Time) and OnCommandBuffExists (over
// g_BuffManager).

#include "scriptstate.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <map>
#include <set>

namespace xuoassist {

namespace {

std::map<astr_t, astr_t> s_Globals;
std::map<astr_t, uint32_t> s_Timers; // stored stamp: g_Ticks - value
struct ActiveBuff
{
    uint16_t Graphic = 0;
    uint32_t DurationSeconds = 0;
    uint32_t StartTicks = 0;
    uint32_t ExpireTicks = 0;
    astr_t Name;
    astr_t Key;
};
std::map<uint16_t, ActiveBuff> s_Buffs;
uint32_t s_BuffOwnerSerial = 0;

void SyncBuffOwner()
{
    if (g_PlayerSerial != 0u && s_BuffOwnerSerial != 0u && g_PlayerSerial != s_BuffOwnerSerial)
    {
        s_Buffs.clear();
        s_BuffOwnerSerial = g_PlayerSerial;
    }
}

// The original BuffExists body trimmed + lowered the script argument (the port
// lowers at store time, so only the lookup needs it here).
astr_t buff_key(const astr_t& name)
{
    // leading/trailing space trim
    size_t begin = name.find_first_not_of(" \t\r\n");
    if (begin == astr_t::npos)
    {
        return "";
    }
    size_t end = name.find_last_not_of(" \t\r\n");
    return str_lower(name.substr(begin, end - begin + 1));
}

} // namespace

// --- globals ---------------------------------------------------------------

void ScriptGlobal_Set(const astr_t &name, const astr_t &value)
{
    if (name.empty())
    {
        return;
    }
    s_Globals[name] = value;
}

astr_t ScriptGlobal_Get(const astr_t &name)
{
    std::map<astr_t, astr_t>::const_iterator it = s_Globals.find(name);
    return it != s_Globals.end() ? it->second : astr_t();
}

void ScriptGlobal_Clear()
{
    s_Globals.clear();
}

// --- timers ----------------------------------------------------------------

void ScriptTimer_Set(const astr_t &name, int value)
{
    s_Timers[name] = g_Ticks - (uint32_t)value;
}

int ScriptTimer_Get(const astr_t &name)
{
    std::map<astr_t, uint32_t>::const_iterator it = s_Timers.find(name);
    return it != s_Timers.end() ? (int)(g_Ticks - it->second) : -1;
}

bool ScriptTimer_Exists(const astr_t &name)
{
    return s_Timers.find(name) != s_Timers.end();
}

void ScriptTimer_Remove(const astr_t &name)
{
    s_Timers.erase(name);
}

void ScriptTimer_Clear()
{
    s_Timers.clear();
}

// --- buffs -----------------------------------------------------------------

void ScriptBuffs_AddAt(
    uint16_t graphic,
    uint32_t timerSeconds,
    const astr_t &name,
    uint32_t nowTicks)
{
    SyncBuffOwner();
    if (g_PlayerSerial != 0u)
    {
        s_BuffOwnerSerial = g_PlayerSerial;
    }
    ActiveBuff entry;
    entry.Graphic = graphic;
    entry.DurationSeconds = timerSeconds;
    entry.StartTicks = nowTicks;
    if (timerSeconds > 0u)
    {
        const uint64_t durationMs = static_cast<uint64_t>(timerSeconds) * 1000ull;
        const uint64_t cappedMs = durationMs > 0x7FFFFFFFull ? 0x7FFFFFFFull : durationMs;
        entry.ExpireTicks = nowTicks + static_cast<uint32_t>(cappedMs);
    }
    else
    {
        entry.ExpireTicks = 0u;
    }
    entry.Name = name;
    entry.Key = buff_key(name);
    s_Buffs[graphic] = entry;
}

void ScriptBuffs_Add(uint16_t graphic, uint32_t timer, const astr_t &name)
{
    ScriptBuffs_AddAt(graphic, timer, name, g_Ticks);
}

void ScriptBuffs_Remove(uint16_t graphic)
{
    s_Buffs.erase(graphic);
}

const astr_t &ScriptBuffs_GetName(uint16_t graphic)
{
    static const astr_t empty;
    const auto entry = s_Buffs.find(graphic);
    return entry != s_Buffs.end() ? entry->second.Name : empty;
}

astr_t ScriptBuffs_List()
{
    astr_t result;
    for (const auto &entry : s_Buffs)
    {
        if (entry.second.Name.empty())
        {
            continue;
        }
        if (!result.empty())
        {
            result += ", ";
        }
        result += entry.second.Name;
    }
    return result;
}

vector<ScriptBuffEntry> ScriptBuffs_Snapshot()
{
    SyncBuffOwner();
    vector<ScriptBuffEntry> result;
    result.reserve(s_Buffs.size());
    for (const auto &kv : s_Buffs)
    {
        ScriptBuffEntry out;
        out.Graphic = kv.second.Graphic;
        out.DurationSeconds = kv.second.DurationSeconds;
        out.StartTicks = kv.second.StartTicks;
        out.ExpireTicks = kv.second.ExpireTicks;
        out.Name = kv.second.Name;
        result.push_back(out);
    }
    return result;
}

uint32_t ScriptBuffs_RemainingMs(const ScriptBuffEntry &entry, uint32_t nowTicks)
{
    if (entry.DurationSeconds == 0u)
    {
        return 0u;
    }
    const int32_t delta = static_cast<int32_t>(entry.ExpireTicks - nowTicks);
    return delta > 0 ? static_cast<uint32_t>(delta) : 0u;
}

astr_t ScriptBuffs_FormatRemaining(uint32_t remainingMs)
{
    if (remainingMs == 0u)
    {
        return astr_t();
    }
    const uint32_t totalSec = (remainingMs + 999u) / 1000u;
    char buf[24] = {};
    if (totalSec >= 60u)
    {
        const uint32_t minutes = totalSec / 60u;
        const uint32_t seconds = totalSec % 60u;
        snprintf(buf, sizeof(buf), "%u:%02u", minutes, seconds);
    }
    else
    {
        snprintf(buf, sizeof(buf), "%us", totalSec);
    }
    return astr_t(buf);
}

void ScriptBuffs_Clear()
{
    s_Buffs.clear();
    s_BuffOwnerSerial = 0;
}

bool ScriptBuffs_Exists(const astr_t &name)
{
    const astr_t key = buff_key(name);
    if (key.empty())
    {
        return false;
    }
    if (std::any_of(s_Buffs.begin(), s_Buffs.end(), [&](const auto &entry) {
        return entry.second.Key == key;
    }))
    {
        return true;
    }
    // the script may pass the icon id as text ("0x754C")
    char *end = nullptr;
    const auto graphic = strtoul(key.c_str(), &end, 16);
    return *end == '\0' && graphic <= UINT16_MAX && s_Buffs.count(static_cast<uint16_t>(graphic)) != 0;
}

// --- Razor Enhanced countdown timers ---------------------------------------

namespace {

using SteadyClock = std::chrono::steady_clock;

std::map<astr_t, SteadyClock::time_point> s_CountdownTimers;
std::map<astr_t, astr_t> s_SharedValues;
std::set<uint32_t> s_IgnoredSerials;
astr_t s_AgentLists[XA_AGENT_SLOT_COUNT];

bool s_PromptActive = false;
bool s_PromptDelivered = false;
bool s_PromptCapturesSelection = false;
ScriptTargetSelection s_PromptSelection;

astr_t timer_key(const astr_t &name)
{
    return str_lower(name);
}

} // namespace

void ScriptCountdownTimer_Create(const astr_t &name, int delayMs)
{
    const astr_t key = timer_key(name);
    if (key.empty())
    {
        return;
    }
    const int clamped = delayMs > 0 ? delayMs : 0;
    s_CountdownTimers[key] = SteadyClock::now() + std::chrono::milliseconds(clamped);
}

bool ScriptCountdownTimer_Check(const astr_t &name)
{
    return ScriptCountdownTimer_Remaining(name) > 0;
}

int ScriptCountdownTimer_Remaining(const astr_t &name)
{
    const astr_t key = timer_key(name);
    auto it = s_CountdownTimers.find(key);
    if (it == s_CountdownTimers.end())
    {
        return 0;
    }
    const auto now = SteadyClock::now();
    if (it->second <= now)
    {
        return 0;
    }
    const auto diff =
        std::chrono::duration_cast<std::chrono::milliseconds>(it->second - now).count();
    return diff > 0 ? static_cast<int>(diff) : 0;
}

bool ScriptCountdownTimer_Remove(const astr_t &name)
{
    const astr_t key = timer_key(name);
    return s_CountdownTimers.erase(key) > 0;
}

void ScriptCountdownTimer_Clear()
{
    s_CountdownTimers.clear();
}

// --- Razor Enhanced shared values ------------------------------------------

void ScriptSharedValue_Set(const astr_t &name, const astr_t &jsonValue)
{
    if (name.empty())
    {
        return;
    }
    s_SharedValues[name] = jsonValue;
}

bool ScriptSharedValue_Get(const astr_t &name, astr_t &outJsonValue)
{
    auto it = s_SharedValues.find(name);
    if (it == s_SharedValues.end())
    {
        outJsonValue.clear();
        return false;
    }
    outJsonValue = it->second;
    return true;
}

bool ScriptSharedValue_Exists(const astr_t &name)
{
    return s_SharedValues.find(name) != s_SharedValues.end();
}

bool ScriptSharedValue_Remove(const astr_t &name)
{
    return s_SharedValues.erase(name) > 0;
}

vector<astr_t> ScriptSharedValue_Keys()
{
    vector<astr_t> keys;
    keys.reserve(s_SharedValues.size());
    for (const auto &entry : s_SharedValues)
    {
        keys.push_back(entry.first);
    }
    return keys;
}

void ScriptSharedValue_Clear()
{
    s_SharedValues.clear();
}

// --- Razor Enhanced ignore set ---------------------------------------------

void ScriptIgnore_Add(uint32_t serial)
{
    if (serial != 0)
    {
        s_IgnoredSerials.insert(serial);
    }
}

void ScriptIgnore_Remove(uint32_t serial)
{
    s_IgnoredSerials.erase(serial);
}

bool ScriptIgnore_Contains(uint32_t serial)
{
    return serial != 0 && s_IgnoredSerials.count(serial) != 0;
}

void ScriptIgnore_Clear()
{
    s_IgnoredSerials.clear();
}

// --- Razor Enhanced active agent preset memory -----------------------------

void ScriptAgentList_Set(int slot, const astr_t &name)
{
    if (slot >= 0 && slot < XA_AGENT_SLOT_COUNT)
    {
        s_AgentLists[slot] = name;
    }
}

astr_t ScriptAgentList_Get(int slot)
{
    if (slot >= 0 && slot < XA_AGENT_SLOT_COUNT)
    {
        return s_AgentLists[slot];
    }
    return astr_t();
}

void ScriptAgentList_Clear()
{
    for (int i = 0; i < XA_AGENT_SLOT_COUNT; i++)
    {
        s_AgentLists[i].clear();
    }
}

// --- PromptTarget handshake ------------------------------------------------

void ScriptPromptTarget_Begin(bool captureSelection)
{
    s_PromptActive = true;
    s_PromptDelivered = false;
    s_PromptCapturesSelection = captureSelection;
    s_PromptSelection = {};
}

void ScriptPromptTarget_Deliver(const ScriptTargetSelection &selection)
{
    s_PromptSelection = selection;
    s_PromptDelivered = true;
    s_PromptActive = false;
}

bool ScriptPromptTarget_Consume(ScriptTargetSelection &selection)
{
    if (!s_PromptDelivered)
    {
        return false;
    }
    selection = s_PromptSelection;
    s_PromptDelivered = false;
    s_PromptActive = false;
    return true;
}

void ScriptPromptTarget_Cancel()
{
    s_PromptActive = false;
    s_PromptDelivered = false;
    s_PromptSelection = {};
}

bool ScriptPromptTarget_Active()
{
    return s_PromptActive;
}

bool ScriptPromptTarget_Pending()
{
    return s_PromptActive || s_PromptDelivered;
}

bool ScriptPromptTarget_CapturesSelection()
{
    return ScriptPromptTarget_Pending() && s_PromptCapturesSelection;
}

} // namespace xuoassist
