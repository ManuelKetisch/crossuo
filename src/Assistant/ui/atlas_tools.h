// SPDX-License-Identifier: AGPL-3.0-or-later

#pragma once

#if defined(XUO_ASSISTANT)
#include "../managers/assmap.h"
#include "../managers/atlas_legacy.h"

namespace xuoassist
{

struct AtlasViewport
{
    XA_MAP_VIEW View;
    ImVec2 TopLeft;
    ImVec2 Size;

    ImVec2 Project(int x, int y) const;
    CPoint2Di Unproject(const ImVec2 &screen) const;
    bool Contains(const ImVec2 &screen) const;
};

enum class AtlasTab { Places, Layers, Files, Players, Link };
void AtlasTools_OpenPlaces(AtlasTab tab = AtlasTab::Places);
void AtlasTools_AddPlace(int facet, int x, int y);
void AtlasTools_SetDestination(int facet, int x, int y, const astr_t &name);
void AtlasTools_DrawLayers();
void AtlasTools_DrawDisplayOptions();
void AtlasTools_DrawPlaces(int facet, int x, int y);
void AtlasTools_DrawOverlay(const AtlasViewport &viewport, bool hovered);
void AtlasTools_ObserveStructures();
void AtlasTools_UpdateLegacyLink();
const Uoam::LinkView &AtlasTools_LegacyLink();
void AtlasTools_Reset();

} // namespace xuoassist
#endif
