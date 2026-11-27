// SPDX-License-Identifier: MIT
// SPDX-FileCopyrightText: 2016 Hotride

#pragma once

struct CIndexSound;

struct SoundInfo;
typedef SoundInfo *SoundHandle;
#define SOUND_NULL nullptr

class CSoundManager
{
public:
    int CurrentMusicIndex = -1;

    CSoundManager();
    ~CSoundManager();

    bool Init();
    void Free();
    // Per-frame 3D spatial listener/DSP update (when SpatialAudio is enabled)
    // and web-only manual SoLoud mix() pump into the page's AudioContext.
    void Update();
    void ResumeSound();
    void PauseSound();
    void FreeSound(SoundHandle stream);
    bool IsPlayingNormalMusic();
    bool IsSpatialAudioEnabled() const;
    float GetVolumeValue(int distance = -1, bool music = false);

    SoundHandle LoadSoundEffect(CIndexSound &is);
    bool UpdateSoundEffect(SoundHandle stream, float volume);
    void PlaySoundEffect(SoundHandle stream, float volume);
    void PlaySoundEffect3D(SoundHandle stream, float volume, int x, int y, int z);
    void PlayMidi(int index, bool warmode);
    void PlayMP3(const char *fileName, int index, bool loop, bool warmode = false);
    void StopMusic();
    void StopWarMusic();
    void SetMusicVolume(float volume);
};

extern CSoundManager g_SoundManager;
