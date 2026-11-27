// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#include "SoundManager.h"
#include "ConfigManager.h"
#include <cassert>
#include <cmath>
#include <xuocore/uodata.h>
#include <xuocore/vfs.h> // vfs_music_stream_bytes (music data lane)
#include <common/utils.h>
#include "../CrossUO.h"
#include "../Globals.h"
#include "../GameWindow.h"
#include "../GameObjects/GamePlayer.h"
#if defined(XUO_ASSISTANT)
#include "../Assistant/core/modernconfig.h"
#endif
#include "common/logging/logging.h"
#include <unordered_map>

#ifndef ASS_IMPLEMENTATION
#define ASS_IMPLEMENTATION
#define WITH_SDL2_STATIC
#if defined(XUO_EMSC)
// web: compile in soloud's null backend - it provides the whole mixer state
// machine WITHOUT a device and WITHOUT a mixing thread (see soloud_null.cpp:
// postinit only), so the game loop can drive the mix() output itself and
// pump it into the SharedArrayBuffer ring the page's ScriptProcessorNode
// pulls (CSoundManager::Update + shell.html). SDL2 audio can not run here:
// the AudioContext lives on the browser main thread (autoplay policy + the
// worker crash on Module.SDL2.audioContext)
#define WITH_NULL
#endif
#include <cstdint>
#include <cstring>
#include <vector>
#include <cstdio>
// math.h must be included (and its guard armed) before ass.h: the vendor
// header is designed to be dropped inside a namespace and includes math.h
// there, which breaks against modern libstdc++ headers
#include <math.h>
namespace ass
{
#include <external/ass.h>
};
#endif // ASS_IMPLEMENTATION

#if defined(XUO_EMSC)
#include <emscripten.h>
#endif

#if 0
#define SOUND_DEBUG_TRACE DEBUG_TRACE_FUNCTION
#else
#define SOUND_DEBUG_TRACE
#endif

using namespace ass::SoLoud;
// Declare parent filters BEFORE s_backend so reverse-order static teardown
// destroys s_backend (and its audio thread/filter instances) first.
static BiquadResonantFilter s_dungeonLowpass;
static EchoFilter s_dungeonEcho;
static Soloud s_backend;
static bool s_backendInitialized = false;
static bool s_dungeonDspAttached = false;
static bool s_dungeonDspFadingOut = false;
static float s_lastAcousticFactor = -1.0f;

static constexpr unsigned int kDungeonLowpassSlot = 0;
static constexpr unsigned int kDungeonEchoSlot = 1;

static void WorldToAudio3D(int x, int y, int z, float &outX, float &outY, float &outZ)
{
    static const float kInvSqrt2 = 0.70710678f;
    const float fx = static_cast<float>(x);
    const float fy = static_cast<float>(y);
    const float fz = static_cast<float>(z);
    // SoLoud's default right-handed 2-channel layout places speaker 0 (Left) at
    // (+2, 0, 1) and speaker 1 (Right) at (-2, 0, 1). With listener at=(0,0,1)
    // and up=(0,1,0), +X maps to Left and -X maps to Right.
    // In isometric UO, screen-right is (+x - y) and screen-up is (-x - y).
    outX = -(fx - fy) * kInvSqrt2;
    outY = fz * 0.1f;
    outZ = (-fx - fy) * kInvSqrt2;
}

static bool IsInFacetDungeonBounds(uint8_t mapIndex, int x, int y)
{
    switch (mapIndex)
    {
        case 0: // Felucca
        case 1: // Trammel
            return x >= 5120;
        case 2: // Ilshenar
            return (x >= 1760) || (x >= 48 && x <= 260 && y >= 720 && y <= 1050);
        case 3: // Malas
            return (x >= 250 && x <= 512 && y >= 0 && y <= 550) || (x <= 512 && y >= 1500);
        case 4: // Tokuno
            return (x <= 260 && y <= 680);
        case 5: // Ter Mur
            return (x >= 256 && x <= 1280 && y >= 0 && y <= 1280);
        default:
            return false;
    }
}

static float ComputeDungeonAcousticFactor(uint8_t mapIndex, int x, int y, uint8_t lightLevel)
{
    const bool inDungeon = IsInFacetDungeonBounds(mapIndex, x, y);
    if (inDungeon)
    {
        if (lightLevel >= 12)
        {
            const float boost = static_cast<float>(lightLevel - 12) / 16.0f;
            const float factor = 0.75f + (boost > 1.0f ? 0.25f : boost * 0.25f);
            return factor > 1.0f ? 1.0f : factor;
        }
        return 0.75f;
    }

    // Dark interiors / caves outside explicit dungeon boxes (g_LightLevel: 0=day, ~26-30=pitch dark)
    if (lightLevel >= 18)
    {
        const float t = static_cast<float>(lightLevel - 16) / 14.0f;
        const float clamped = t > 1.0f ? 1.0f : t;
        return clamped * 0.55f;
    }

    return 0.0f;
}

static void SyncListenerToPlayer()
{
    if (g_Player == nullptr)
    {
        return;
    }
    float lx = 0.0f;
    float ly = 0.0f;
    float lz = 0.0f;
    WorldToAudio3D(g_Player->GetX(), g_Player->GetY(), g_Player->GetZ(), lx, ly, lz);
    s_backend.set3dListenerParameters(lx, ly, lz, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f);
}

static void DetachDungeonDsp()
{
    if (!s_dungeonDspAttached)
    {
        return;
    }
    s_backend.setGlobalFilter(kDungeonLowpassSlot, nullptr);
    s_backend.setGlobalFilter(kDungeonEchoSlot, nullptr);
    s_dungeonDspAttached = false;
    s_dungeonDspFadingOut = false;
    s_lastAcousticFactor = 0.0f;
}

static void UpdateDungeonDsp(float acousticFactor)
{
    if (acousticFactor <= 0.01f)
    {
        if (!s_dungeonDspAttached)
        {
            return;
        }
        if (!s_dungeonDspFadingOut)
        {
            s_backend.fadeFilterParameter(
                0, kDungeonLowpassSlot, BiquadResonantFilter::WET, 0.0f, 0.35);
            s_backend.fadeFilterParameter(0, kDungeonEchoSlot, 0 /* WET */, 0.0f, 0.35);
            s_dungeonDspFadingOut = true;
            s_lastAcousticFactor = 0.0f;
        }
        const float lpWet =
            s_backend.getFilterParameter(0, kDungeonLowpassSlot, BiquadResonantFilter::WET);
        const float echoWet = s_backend.getFilterParameter(0, kDungeonEchoSlot, 0 /* WET */);
        if (lpWet <= 0.005f && echoWet <= 0.005f)
        {
            DetachDungeonDsp();
        }
        return;
    }

    const float lowpassWet = 0.25f * acousticFactor;
    const float echoWet = 0.22f * acousticFactor;

    if (!s_dungeonDspAttached)
    {
        float sampleRate = static_cast<float>(s_backend.getBackendSamplerate());
        if (sampleRate <= 0.0f)
        {
            sampleRate = 44100.0f;
        }
        s_dungeonLowpass.setParams(BiquadResonantFilter::LOWPASS, sampleRate, 3200.0f, 1.0f);
        s_dungeonEcho.setParams(0.14f, 0.28f, 0.55f);
        s_backend.setGlobalFilter(kDungeonLowpassSlot, &s_dungeonLowpass);
        s_backend.setGlobalFilter(kDungeonEchoSlot, &s_dungeonEcho);
        // Start dry (0.0f) and fade smoothly to target wet mix to avoid attach clicks.
        s_backend.setFilterParameter(0, kDungeonLowpassSlot, BiquadResonantFilter::WET, 0.0f);
        s_backend.setFilterParameter(0, kDungeonEchoSlot, 0 /* WET */, 0.0f);
        s_backend.fadeFilterParameter(
            0, kDungeonLowpassSlot, BiquadResonantFilter::WET, lowpassWet, 0.35);
        s_backend.fadeFilterParameter(0, kDungeonEchoSlot, 0 /* WET */, echoWet, 0.35);
        s_dungeonDspAttached = true;
        s_dungeonDspFadingOut = false;
        s_lastAcousticFactor = acousticFactor;
    }
    else if (s_dungeonDspFadingOut || std::fabs(acousticFactor - s_lastAcousticFactor) > 0.05f)
    {
        s_dungeonDspFadingOut = false;
        s_backend.fadeFilterParameter(
            0, kDungeonLowpassSlot, BiquadResonantFilter::WET, lowpassWet, 0.35);
        s_backend.fadeFilterParameter(0, kDungeonEchoSlot, 0 /* WET */, echoWet, 0.35);
        s_lastAcousticFactor = acousticFactor;
    }
}

//static SoundFont s_Sf2;
//static Midi s_MusicMidi[2];
static WavStream s_MusicStream[2];
//static AudioSource *s_MusicSource[] = { &s_MusicStream[0], &s_MusicStream[1] };
static handle s_Music[] = { 0, 0 };

#define GetErrorDescription() __FUNCTION__
#define MAX_SOUNDS 2048
#define VOLUME_FACTOR 1.0f

struct SoundInfo
{
    AudioSource *source = nullptr;
    void *data = nullptr;
    size_t len = 0;
    handle h = 0;
};

// FIXME: this is a temporary hack, we shoud use AudioSource directly as SoundStream
static std::unordered_map<void *, AudioSource *> s_audioSources;
static SoundInfo *getSound(void *data, size_t len)
{
    static bool init = false;
    if (!init)
    {
        s_audioSources.reserve(MAX_SOUNDS);
        init = false;
    }
    assert(s_audioSources.size() < MAX_SOUNDS);

    auto it = s_audioSources.find(data);
    auto *sfx = new SoundInfo;
    assert(sfx && "Could not allocate SoundInfo");
    if (it == s_audioSources.end())
    {
        Wav *w = new Wav;
        w->loadMem((unsigned char *)data, checked_cast<int>(len), false, false);
        sfx->source = w;
        sfx->data = data;
        sfx->len = len;
        s_audioSources.emplace(std::make_pair(data, w));
        return sfx;
    }

    AudioSource *w = s_audioSources[data];
    sfx->source = w;
    sfx->data = data;
    sfx->len = len;
    return sfx;
}

struct MidiInfoStruct
{
    const char *musicName;
    bool loop;
};

#pragma pack(push, 1)
struct WaveHeader
{
    char chunkId[4];
    uint32_t chunkSize;
    char format[4];
    char subChunkId[4];
    uint32_t subChunkSize;
    uint16_t audioFormat;
    uint16_t numChannels;
    uint32_t sampleRate;
    uint32_t bytesPerSecond;
    uint16_t blockAlign;
    uint16_t bitsPerSample;
    char dataChunkId[4];
    uint32_t dataSize;
    //data;
};
#pragma pack(pop)

static const int MIDI_MUSIC_COUNT = 57;
static const MidiInfoStruct s_MidiInfo[MIDI_MUSIC_COUNT] = {
    { "oldult01.mid", true },  { "create1.mid", false },  { "dragflit.mid", false },
    { "oldult02.mid", true },  { "oldult03.mid", true },  { "oldult04.mid", true },
    { "oldult05.mid", true },  { "oldult06.mid", true },  { "stones2.mid", true },
    { "britain1.mid", true },  { "britain2.mid", true },  { "bucsden.mid", true },
    { "jhelom.mid", false },   { "lbcastle.mid", false }, { "linelle.mid", false },
    { "magincia.mid", true },  { "minoc.mid", true },     { "ocllo.mid", true },
    { "samlethe.mid", false }, { "serpents.mid", true },  { "skarabra.mid", true },
    { "trinsic.mid", true },   { "vesper.mid", true },    { "wind.mid", true },
    { "yew.mid", true },       { "cave01.mid", false },   { "dungeon9.mid", false },
    { "forest_a.mid", false }, { "intown01.mid", false }, { "jungle_a.mid", false },
    { "mountn_a.mid", false }, { "plains_a.mid", false }, { "sailing.mid", false },
    { "swamp_a.mid", false },  { "tavern01.mid", false }, { "tavern02.mid", false },
    { "tavern03.mid", false }, { "tavern04.mid", false }, { "combat1.mid", false },
    { "combat2.mid", false },  { "combat3.mid", false },  { "approach.mid", false },
    { "death.mid", false },    { "victory.mid", false },  { "btcastle.mid", false },
    { "nujelm.mid", true },    { "dungeon2.mid", false }, { "cove.mid", true },
    { "moonglow.mid", true },  { "oldult02.mid", false }, { "serpents.mid", true },
    { "oldult04.mid", false }, { "dragflit.mid", false }, { "create1.mid", false },
    { "approach.mid", false }, { "combat3.mid", false },  { "jungle_a.mid", false }
};

CSoundManager g_SoundManager;

static uint8_t *CreateWaveFile(CIndexSound &is)
{
    SOUND_DEBUG_TRACE;
    // the block data comes through the core resolver (platform split lives
    // there): native keeps the raw mapped pointer (the mapping is the whole
    // file, the trap resolves ranges on fault); web fetches the real block
    // through the punctual layer like every other streamed reader
    std::vector<uint8_t> fetched;
    size_t blockSize = is.DataSize;
    const uint8_t *blockData = uo_sound_block_data(is, fetched, blockSize);
    if (blockData == nullptr)
    {
        Warning(Client, "sound block fetch failed: %u", is.DataSize);
        return nullptr;
    }
    size_t dataSize = blockSize - sizeof(SOUND_BLOCK);
    auto *waveSound = (uint8_t *)malloc(dataSize + sizeof(WaveHeader));
    auto *waveHeader = reinterpret_cast<WaveHeader *>(waveSound);

    strcpy(waveHeader->chunkId, "RIFF");
    strcpy(waveHeader->format, "WAVE");
    strcpy(waveHeader->subChunkId, "fmt ");
    strcpy(waveHeader->dataChunkId, "data");

    waveHeader->chunkSize = uint32_t(dataSize + sizeof(WaveHeader));
    waveHeader->subChunkSize = 16;
    waveHeader->audioFormat = 1;
    waveHeader->numChannels = 1;
    waveHeader->sampleRate = 22050;
    waveHeader->bitsPerSample = 16;
    waveHeader->bytesPerSecond = 88200;
    waveHeader->blockAlign = 4;
    waveHeader->dataSize = uint32_t(dataSize);

    is.Delay = uint32_t((dataSize - 16) / 88.2f);
    const auto *sndDataPtr = blockData + sizeof(SOUND_BLOCK);
    memcpy(waveSound + sizeof(WaveHeader), sndDataPtr + 16, dataSize - 16);

    return waveSound;
}

CSoundManager::CSoundManager()
= default;

CSoundManager::~CSoundManager()
{
    Free();
}

#if defined(XUO_EMSC)
// --- web output backend ----------------------------------------------------
// The browser owns the audio device: its AudioContext lives on the page
// (shell.html) and is created suspended - autoplay policy only allows the
// page's user gesture to resume it. SoLoud keeps running on the null driver
// (full mixer state machine, no device, no thread) and the game loop pumps
// its mix() output into a SharedArrayBuffer ring that the page's
// ScriptProcessorNode pulls (4096-frame quantum). Ring layout (words are
// int32, then interleaved stereo float32; monotonic frame counters keep the
// fill math wrap-safe - see shell.html for the JS side):
//   [0] writeIdx (this thread) [1] readIdx (page) [2] capacity
//   [3] sampleRate (page)      [4] unlocked (page) [5] context running (page)
//   [6] underrun callbacks     [7] magic 'XUA1'
#define XUO_WEB_RING_FRAMES 16384 // ~340ms at 48kHz: absorbs frame hitches
#define XUO_WEB_MIX_CHUNK 4096    // == soloud's scratch size (init buffer)

static float s_web_mixBuffer[XUO_WEB_MIX_CHUNK * 2];

static void web_audio_init()
{
    // the context exists (suspended) from page load, so the hardware rate is
    // known before any gesture exists: mix exactly at it, nothing resamples
    const unsigned int rate = MAIN_THREAD_EM_ASM_INT(
    {
        if (window.__xuoAudio && window.__xuoAudio.ctx)
            return window.__xuoAudio.ctx.sampleRate | 0;
        return 48000;
    });
    s_backend.init(Soloud::CLIP_ROUNDOFF, Soloud::NULLDRIVER, rate, XUO_WEB_MIX_CHUNK, 2);
    // create the ring here (the mixer writes from the wasm heap) and hand
    // the SharedArrayBuffer to the page. No cmd field: emscripten's pthread
    // message pump on the main thread ignores it, the shell's own listener
    // picks it up (shell.html hookPThread)
    EM_ASM(
    {
        if (globalThis.__xuoRing)
            return;
        const frames = $0;
        const sab = new SharedArrayBuffer(8 * 4 + frames * 2 * 4);
        const words = new Int32Array(sab, 0, 8);
        words[2] = frames;
        words[7] = 0x58554131; // 'XUA1'
        globalThis.__xuoRing = ({
            words: words,
            samples: new Float32Array(sab, 32, frames * 2),
            cap: frames
        });
        postMessage({ xuoAudioRing: sab });
    },
    XUO_WEB_RING_FRAMES);
    Info(Client, "web audio: soloud manual mix at %u Hz into a %d frame sab ring", rate, XUO_WEB_RING_FRAMES);
}
#endif // XUO_EMSC

bool CSoundManager::Init()
{
    SOUND_DEBUG_TRACE;
    Info(Client, "initializing sound system");
#if defined(XUO_EMSC)
    // web output backend: SoLoud stays on the null driver (no device, no
    // thread) and CSoundManager::Update pumps its mix() into the page's
    // AudioContext through a SharedArrayBuffer ring
    web_audio_init();
    s_backendInitialized = true;
#else
    s_backendInitialized = (s_backend.init() == SO_NO_ERROR);
#endif
    if (s_backendInitialized)
    {
        s_backend.setGlobalVolume(0.30f);
    }
    Info(Client, "sound init successfull");

    return true;
}

void CSoundManager::Free()
{
    SOUND_DEBUG_TRACE;
    StopMusic();
    if (s_backendInitialized)
    {
        DetachDungeonDsp();
        s_lastAcousticFactor = -1.0f;
        s_backend.deinit();
        s_backendInitialized = false;
    }
}

bool CSoundManager::IsSpatialAudioEnabled() const
{
#if defined(XUO_ASSISTANT)
    return xuoassist::g_ModernConfig.SpatialAudio;
#else
    return false;
#endif
}

void CSoundManager::Update()
{
    if (s_backendInitialized)
    {
        if (IsSpatialAudioEnabled() && g_GameState >= GS_GAME && g_Player != nullptr)
        {
            SyncListenerToPlayer();
            s_backend.update3dAudio();

            const float acousticFactor = ComputeDungeonAcousticFactor(
                g_CurrentMap, g_Player->GetX(), g_Player->GetY(), g_LightLevel);
            UpdateDungeonDsp(acousticFactor);
        }
        else
        {
            DetachDungeonDsp();
        }
    }

    // XUO_MUSIC_TEST: prove the music voice is producing output
    if (getenv("XUO_MUSIC_TEST") != nullptr && s_Music[0] != 0)
    {
        static uint32_t s_nextProbe = 0;
        if (g_Ticks > s_nextProbe)
        {
            s_nextProbe = g_Ticks + 1000;
            Info(
                Client,
                "music test: index=%u voice=%u volume=%.3f",
                CurrentMusicIndex,
                s_Music[0],
                s_backend.getOverallVolume(s_Music[0]));
        }
    }
#if defined(XUO_EMSC)
    // pump SoLoud's mixer into the web audio ring - only while the page has
    // unlocked the context AND it is running: before the unlock gesture the
    // ring could not drain, and mixing would burn every queued voice down
    // silently (a hidden tab stops rAF, the pump stops with it)
    if (!EM_ASM_INT(
    {
        const r = globalThis.__xuoRing;
        if (!r)
            return 0;
        return (Atomics.load(r.words, 4) === 1 && Atomics.load(r.words, 5) === 1) ? 1 : 0;
    }))
    {
        return;
    }
    // sample the free space once: the page only drains the ring, so it can
    // not shrink under us while we fill it (overruns are impossible)
    int due = EM_ASM_INT(
    {
        const r = globalThis.__xuoRing;
        return r.cap - ((Atomics.load(r.words, 0) - Atomics.load(r.words, 1)) | 0);
    });
    if (due <= 0)
    {
        return;
    }
    if (due > XUO_WEB_RING_FRAMES)
    {
        due = XUO_WEB_RING_FRAMES;
    }
    do
    {
        const int chunk = due < XUO_WEB_MIX_CHUNK ? due : XUO_WEB_MIX_CHUNK;
        s_backend.mix(s_web_mixBuffer, chunk);
        EM_ASM(
        {
            const r = globalThis.__xuoRing;
            const frames = $1;
            const src = HEAPF32.subarray($0 >> 2, ($0 >> 2) + frames * 2);
            const off = (Atomics.load(r.words, 0) % r.cap) * 2;
            const first = Math.min(frames * 2, r.cap * 2 - off);
            r.samples.set(src.subarray(0, first), off);
            if (frames * 2 > first)
            {
                r.samples.set(src.subarray(first), 0);
            }
            Atomics.add(r.words, 0, frames);
        },
        reinterpret_cast<intptr_t>(s_web_mixBuffer), chunk);
        due -= chunk;
    } while (due > 0);
#endif
}

void CSoundManager::PauseSound()
{
    SOUND_DEBUG_TRACE;
    s_backend.setPauseAll(true);
    g_Game.AdjustSoundEffects(g_Ticks + 100000);
}

void CSoundManager::ResumeSound()
{
    SOUND_DEBUG_TRACE;
    s_backend.setPauseAll(false);
}

bool CSoundManager::UpdateSoundEffect(SoundHandle stream, float volume)
{
    if (stream && volume > 0)
    {
        s_backend.setVolume(stream->h, VOLUME_FACTOR * volume);
        return true;
    }
    FreeSound(stream);
    return false;
}

float CSoundManager::GetVolumeValue(int distance, bool music)
{
    SOUND_DEBUG_TRACE;
    uint16_t clientConfigVolume =
        music ? g_ConfigManager.GetMusicVolume() : g_ConfigManager.GetSoundVolume();

    float volume = s_backend.getGlobalVolume();
    if (volume <= 0.001f || clientConfigVolume == 0)
    {
        return 0;
    }
    float clientsVolumeValue = (255.f / float(clientConfigVolume));
    volume /= clientsVolumeValue;
    if (distance > g_ConfigManager.UpdateRange || distance < 1)
    {
        return volume;
    }

    float soundValuePerDistance = volume / g_ConfigManager.UpdateRange;
    return volume - (soundValuePerDistance * distance);
}

SoundHandle CSoundManager::LoadSoundEffect(CIndexSound &is)
{
    SOUND_DEBUG_TRACE;

    if (is.m_WaveFile == nullptr)
    {
        is.m_WaveFile = CreateWaveFile(is);
    }
    size_t waveFileSize = is.DataSize - sizeof(SOUND_BLOCK) + sizeof(WaveHeader);
    auto *stream = getSound(is.m_WaveFile, waveFileSize - 16);
    if (stream == SOUND_NULL)
    {
        Warning(Client, "creating sound voice: %s", GetErrorDescription());
        free(is.m_WaveFile);
        is.m_WaveFile = nullptr;
    }

    return stream;
}

void CSoundManager::PlaySoundEffect(SoundHandle stream, float volume)
{
    SOUND_DEBUG_TRACE;
    if (stream == SOUND_NULL || (!g_GameWindow.IsActive() && !g_ConfigManager.BackgroundSound))
    {
        return;
    }

    if (stream->source)
    {
        stream->h = s_backend.play(*stream->source, VOLUME_FACTOR * volume);
    }
    else
    {
        Error(Client, "trying to play unallocated sound");
    }
}

void CSoundManager::PlaySoundEffect3D(SoundHandle stream, float volume, int x, int y, int z)
{
    SOUND_DEBUG_TRACE;
    if (stream == SOUND_NULL || (!g_GameWindow.IsActive() && !g_ConfigManager.BackgroundSound))
    {
        return;
    }

    if (!IsSpatialAudioEnabled() || g_GameState < GS_GAME || g_Player == nullptr)
    {
        PlaySoundEffect(stream, volume);
        return;
    }

    if (stream->source == nullptr)
    {
        Error(Client, "trying to play unallocated sound");
        return;
    }

    // Centered playback for global/UI (0,0) sounds or sounds directly on the player
    if ((x == 0 && y == 0) ||
        (x == g_Player->GetX() && y == g_Player->GetY() && z == g_Player->GetZ()))
    {
        stream->h = s_backend.play(*stream->source, VOLUME_FACTOR * volume);
        return;
    }

    float maxDist = static_cast<float>(g_ConfigManager.UpdateRange);
    if (maxDist < 8.0f)
    {
        maxDist = 18.0f;
    }

    stream->source->set3dMinMaxDistance(1.5f, maxDist);
    stream->source->set3dAttenuation(AudioSource::LINEAR_DISTANCE, 1.0f);
    stream->source->set3dDopplerFactor(1.0f);

    // Sync listener before play3d so login frame 0 / teleport frames use current player coords.
    SyncListenerToPlayer();

    float sx = 0.0f;
    float sy = 0.0f;
    float sz = 0.0f;
    WorldToAudio3D(x, y, z, sx, sy, sz);
    stream->h = s_backend.play3d(
        *stream->source, sx, sy, sz, 0.0f, 0.0f, 0.0f, VOLUME_FACTOR * volume);
}

void CSoundManager::FreeSound(SoundHandle stream)
{
    SOUND_DEBUG_TRACE;
    if (stream == SOUND_NULL)
    {
        return;
    }

    if (stream->source)
    {
        s_backend.stop(stream->h);
        delete stream;
    }
    else
    {
        Warning(Client, "trying to free unallocated sound");
    }
    stream = SOUND_NULL;
}

void CSoundManager::SetMusicVolume(float volume)
{
    SOUND_DEBUG_TRACE;
    float v = VOLUME_FACTOR * volume / 255.0f;
    s_backend.setVolume(s_Music[0], v);
    s_backend.setVolume(s_Music[1], v);
}

bool CSoundManager::IsPlayingNormalMusic()
{
    SOUND_DEBUG_TRACE;
    return s_backend.isValidVoiceHandle(s_Music[0]);
}

void CSoundManager::PlayMP3(const char *fileName, int index, bool loop, bool warmode)
{
    SOUND_DEBUG_TRACE;
    int cur = warmode ? 1 : 0;
    int old = warmode ? 0 : 1;
    // music DATA lane: complete the mp3 through the stream-file registry
    // (web; bounded, pool-driven) and hand the finished bytes to SoLoud as
    // memory - the lane materializes at the plan's case-exact install path
    // (MEMFS is case-sensitive) while the music index spells the config's
    // lowercase name, and streaming would re-open the file mid-mix. Native
    // has no lane (the helper reports no bytes) and keeps the file load.
    std::vector<uint8_t> musicBytes;
    const bool musicLoaded =
        fileName != nullptr && vfs_music_stream_bytes(fileName, musicBytes) &&
        s_MusicStream[cur].loadMem(musicBytes.data(), int(musicBytes.size()), true, false) == 0;
    if (s_Music[cur])
    {
        s_backend.stop(s_Music[cur]);
    }

    if (!musicLoaded)
    {
        if (s_MusicStream[cur].load(fileName) != 0)
        {
            Warning(Client, "music load failed: %s", fileName);
        }
    }
    s_MusicStream[cur].setLooping(loop);
    s_Music[cur] = s_backend.play(s_MusicStream[cur], 0, 0);
    Info(Client, "playing music: %s (handle %u)", fileName, s_Music[cur]);
    s_backend.fadeVolume(s_Music[cur], VOLUME_FACTOR, 2);
    s_backend.fadeVolume(s_Music[old], 0, 2);

    if (!warmode)
    {
        CurrentMusicIndex = index;
    }
}

void CSoundManager::StopWarMusic()
{
    SOUND_DEBUG_TRACE;
    s_backend.stop(s_Music[1]);
    if (s_Music[0] != 0 && !IsPlayingNormalMusic())
    {
        s_backend.fadeVolume(s_Music[0], VOLUME_FACTOR, 2);
    }
}

void CSoundManager::StopMusic()
{
    SOUND_DEBUG_TRACE;
    s_backend.stop(s_Music[0]);
    s_backend.stop(s_Music[1]);
    s_backend.stopAudioSource(s_MusicStream[0]);
    s_backend.stopAudioSource(s_MusicStream[1]);
    //s_backend.stopAudioSource(s_MusicMidi[0]);
    //s_backend.stopAudioSource(s_MusicMidi[1]);
    s_Music[0] = 0;
    s_Music[1] = 0;
}

void CSoundManager::PlayMidi(int index, bool warmode)
{
    SOUND_DEBUG_TRACE;
    if (index < 0 || index >= MIDI_MUSIC_COUNT)
    {
        Warning(Client, "music id is out of range: %i", index);
        return;
    }

    char musicPath[100] = { 0 };
    MidiInfoStruct midiInfo = s_MidiInfo[index];
    sprintf_s(musicPath, "music/%s", midiInfo.musicName);
    /*
    static bool tsfLoaded = false;
    if (!tsfLoaded)
    {
        tsfLoaded = true;
        auto path = str_from(FilePath("uo_4mb_2.sf2"));
        s_Sf2.load(path.c_str());
    }

    s_MusicSource[0] = &s_MusicMidi[0];
    s_MusicSource[1] = &s_MusicMidi[1];

    int cur = warmode ? 1 : 0;
    int old = warmode ? 0 : 1;
    if (s_Music[cur])
    {
        s_backend.stop(s_Music[cur]);
    }

    s_MusicMidi[cur].load(musicPath, s_Sf2);
    s_MusicMidi[cur].setLooping(midiInfo.loop);
    s_Music[cur] = s_backend.play(s_MusicMidi[cur], VOLUME_FACTOR, 0, 0);

    if (!warmode)
    {
        CurrentMusicIndex = index;
    }
    */
}
