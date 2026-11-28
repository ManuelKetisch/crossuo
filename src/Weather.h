// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

#include <stdint.h>
#include <deque>
#include "WeatherEffect.h"

class CWeather
{
public:
    uint8_t Type = 0;
    uint8_t Count = 0;
    uint16_t CurrentCount = 0;
    uint8_t Temperature = 0;
    uint32_t Timer = 0;
    int8_t Wind = 0;
    uint32_t WindTimer = 0;
    uint32_t EarthquakeTimer = 0;
    uint32_t LastTick = 0;
    uint32_t LastAmbientTick = 0;
    float DustSpawnAccum = 0.0f;
    float EmberSpawnAccum = 0.0f;
    float MothSpawnAccum = 0.0f;
    float SmokeSpawnAccum = 0.0f;
    float CandleSpawnAccum = 0.0f;
    float ArcaneSpawnAccum = 0.0f;
    bool HasLastCamOrigin = false;
    float LastCamOriginX = 0.0f;
    float LastCamOriginY = 0.0f;
    uint32_t FixtureEmitSeq = 0u;
    float SimulationRatio = 37.0f;

    CWeather();
    ~CWeather() { m_Effects.clear(); }

    std::deque<CWeatherEffect> m_Effects;

    void Reset();
    void Generate();
    void Draw(int x, int y);
    void DrawHD2D(int x, int y);
    void Earthquake(int duration, int magnitude);
};

extern CWeather g_Weather;
