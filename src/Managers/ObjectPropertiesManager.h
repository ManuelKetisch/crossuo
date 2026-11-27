// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2017 Hotride

#pragma once

#include <stdint.h>
#include <common/str.h>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

class CRenderObject;
class CGameCharacter;

class CObjectProperty
{
public:
    uint32_t Serial = 0;
    uint32_t Revision = 0;
    wstr_t Name = {};
    wstr_t Data = {};
    std::vector<std::pair<uint32_t, wstr_t>> Properties = {};

    CObjectProperty() = default;
    CObjectProperty(
        int serial,
        int revision,
        const wstr_t &name,
        const wstr_t &data,
        std::vector<std::pair<uint32_t, wstr_t>> properties = {});
    bool Empty() const;
    wstr_t CreateTextData(bool extended) const;
};

using ObjectPropertyMap = std::map<uint32_t, CObjectProperty>;

class CObjectPropertiesManager
{
    uint32_t Timer = 0;

private:
    ObjectPropertyMap m_Map;
    std::unordered_map<uint32_t, uint32_t> m_PendingCompareRequests;
    CRenderObject *m_Object = nullptr;

public:
    CObjectPropertiesManager() = default;
    virtual ~CObjectPropertiesManager();

    void Reset();
    void ClearAll();
    void Remove(uint32_t serial);
    bool RevisionCheck(int serial, int revision) const;
    const CObjectProperty *Find(uint32_t serial) const;
    static bool IsPrefetchableEquipmentLayer(int layer);
    bool PrefetchEquippedSerial(
        uint32_t serial,
        uint32_t expectedRevision = 0,
        bool hasExpectedRevision = false);
    int PrefetchEquippedPaperdoll(CGameCharacter *player);
    void OnItemClicked(int serial);
    void Display(int serial);
    astr_t GetData(const uint32_t &serial);
    void Add(int serial, const CObjectProperty &objectProperty);
};

extern CObjectPropertiesManager g_ObjectPropertiesManager;
