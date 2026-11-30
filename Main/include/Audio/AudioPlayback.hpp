#pragma once
#include <Beatmap/LaserAudioSampler.hpp>
#include <Beatmap/Beatmap.hpp>
#include <Beatmap/AudioEffects.hpp>
#include <Audio/AudioStream.hpp>
#include <map>
#include <vector>

/*
	Audio effect with customized parameters
*/
class AudioPlayback;
struct GameAudioEffect : public AudioEffect
{
public:
	GameAudioEffect() = default;
	GameAudioEffect(const AudioEffect &other);

	// Creates a DSP matching this effect
	DSP *CreateDSP(const TimingPoint &tp, float filterInput, uint32 sampleRate, float playbackSpeed);
    // Update coefficients/parameters without replacing the playing DSP.
    bool UpdateDSP(DSP* dsp, const TimingPoint& tp, float filterInput, uint32 sampleRate, float playbackSpeed);
	// Applies the given parameters overriding some settings for this effect (depending on the effect)
	void SetParams(DSP *dsp, AudioPlayback &playback, HoldObjectState *object);
};

struct SwitchableAudio
{
	bool m_enabled;
	Ref<AudioStream> m_audio;
};

/* 
	Handles playback of map audio
	keeps track of the state of sound effects
*/
class AudioPlayback : Unique
{
public:
	AudioPlayback();
	~AudioPlayback();
	// Loads audio for beatmap
	//	specify the root path for the map in order to let this class find the audio files
	bool Init(class BeatmapPlayback &playback, Ref<class ChartSource> chartSource, bool preRender);

	// Updates effects
	void Tick(float deltaTime);

	// Play from start or continue
	void Play();
	void Advance(MapTime ms);
	MapTime GetPosition() const;
	void SetPosition(MapTime time);

	// Pause the playback
	void TogglePause();
	void Pause();

	bool IsPaused() const { return m_paused; }
	bool HasEnded() const;

	// Sets either button effect 0 or 1
	void SetEffect(uint32 index, HoldObjectState *object, class BeatmapPlayback &playback);
	// Sets the hearability of the currently active button effect on 'index'
	void SetEffectEnabled(uint32 index, bool enabled);
	void ClearEffect(uint32 index, HoldObjectState *object);

	// Sets the effect to be used for lasers
	void SetLaserEffect(EffectType type);

	// The input which controls the laser filter amount
	void SetLaserFilterInput(float input, bool active = false, unsigned eligibleLanes = 3);
	float GetLaserFilterInput() const;

	// Set the mix value of the effect on lasers
	void SetLaserEffectMix(float mix);
	float GetLaserEffectMix() const;
	// Independent named laser filter automation (not the normal laser filter).
	void SetNamedLaserFilterMix(EffectType type, float mix, MapTime at = -1);
	void RefreshNamedLaserFilter(EffectType type);
	// KSM `trigger` switch of a named filter: bit0 = off value, bit1 = on(min), bit2 = on(max). Default off>on.
	void SetNamedLaserFilterTrigger(EffectType type, uint8 bits);

	// Toggle FX track or normal track
	// this is just to support maps that do actually have an FX track
	void SetFXTrackEnabled(bool enabled);
    void SetFXTrackState(bool fxActive, bool laserActive);

	// Switch audio track
	void SetSwitchableTrackEnabled(size_t index, bool enabled);
	void ResetSwitchableTracks();

	BeatmapPlayback &GetBeatmapPlayback();
	const Beatmap &GetBeatmap() const;
	const String &GetBeatmapRootPath() const;
	void SetPlaybackSpeed(float speed);
	float GetPlaybackSpeed() const;
	void SetVolume(float volume);

	Ref<AudioStream> GetMusic() const { return m_music; }

private:
    AudioEffect m_ResolveEffect(EffectType type, bool filter) const;
    AudioEffect m_ResolveInactiveEffect(EffectType type) const;
    void m_UpdateAutomation(MapTime time);
    void m_ConfigureGateClock(class DSP* dsp, const AudioEffect& effect);
    // Measure lines in map time for KSH v1, rebuilt from the timing map and cached
    // for the life of the chart. KSON uses Beatmap::GetKSONBarTimes instead.
    const std::vector<double>& m_GetKshMeasureTimes();
    std::vector<double> m_kshMeasureTimes;
    bool m_kshMeasureTimesBuilt = false;
    MapTime m_automationTimingTime = std::numeric_limits<MapTime>::min();
    void m_UpdateIndependentFXMix();
    std::map<EffectType, AudioEffect> m_fxOverrides, m_filterOverrides, m_inactiveOverrides;
    std::map<EffectType, MapTime> m_filterCaptureTimes;
    MapTime m_lastCaptureTime = std::numeric_limits<MapTime>::min();
    // USC_AUDIO_PROBE_PATCH_20261110: event-log throttle, not used unless enabled.
    MapTime m_audioProbeLastLaserTime = std::numeric_limits<MapTime>::min();
    size_t m_automationCursor = 0;
    size_t m_namedMixCursor = 0;
    void m_ApplyNamedFilterEvents(MapTime time, bool resync);
    void m_StartUntriggeredNamedRetriggers(MapTime now);
    std::vector<uint16> m_untriggeredRetriggerIds;
    bool m_untriggeredRetriggersBuilt = false;
    // Periodic retrigger FX: DSPs started at the period boundary before their hold (see apply_0008.py).
    struct FXPreroll { class DSP* dsp = nullptr; MapTime time = 0; };
    std::map<const void*, FXPreroll> m_fxPreroll;
    MapTime m_fxPrerollTime = std::numeric_limits<MapTime>::min();
    size_t m_fxPrerollCursor = 0;
    void m_PrerollPeriodicRetriggers(MapTime now);
    MapTime m_automationTime = std::numeric_limits<MapTime>::min();
	// Returns the track that should have effects applied to them
	Ref<AudioStream> m_GetDSPTrack();
	void m_CleanupDSP(class DSP *&ptr);
	void m_SetLaserEffectParameter(float input, class DSP* dsp);
    void m_MirrorLaserDSP(class DSP* original, GameAudioEffect effect, float input, bool ordinary);
    std::map<class DSP*, class DSP*> m_legacyDryDSPs;
    bool m_singleF = false;
	void m_PreRenderDSPTrack();

	// Map player
	class BeatmapPlayback *m_playback;
	const class Beatmap *m_beatmap;
	// Root path of where the map was loaded from
	String m_beatmapRootPath;
	Ref<class ChartSource> m_chartSource;

	Ref<AudioStream> m_music;
	Ref<AudioStream> m_fxtrack;
    Ref<AudioStream> m_legacyP, m_legacyFP;
    bool m_legacyFXActive=false, m_legacyLaserActive=false;
	Vector<SwitchableAudio> m_switchables;
	Vector<int32> m_enabledSwitchables;
	int32 m_laserSwitchable = -1;

	float m_musicVolume = 1.0f;

	bool m_paused = false;
	bool m_fxtrackEnabled = true;

	EffectType m_laserEffectType = EffectType::None;
	GameAudioEffect m_laserEffect;
	class DSP *m_laserDSP = nullptr;
	float m_laserEffectMix = 1.0f;
	float m_laserInput = 0.0f;
    LaserAudioSampler m_laserAudioSampler;
	struct NamedLaserFilterState
	{
		GameAudioEffect effect;
		class DSP *dsp = nullptr;
		float mix = 0.0f;
	};
	std::map<uint16, NamedLaserFilterState> m_namedLaserFilters;
	std::map<uint16, uint8> m_namedFilterTriggers; // survives m_namedLaserFilters.clear(); absent = off>on
	bool m_namedTriggerLaserActive = false;
	float m_namedTriggerLaserInput = 0.0f;
	void m_ApplyNamedFilterTriggers();
	void m_ApplyButtonTrigger(uint32 lane);

	GameAudioEffect m_buttonEffects[2];
	class DSP *m_buttonDSPs[2] = {nullptr};
	HoldObjectState *m_currentHoldEffects[2] = {nullptr};
	float m_effectMix[2] = {0.0f};
    bool m_effectEnabled[2] = {false,false};
    uint32 m_lastEnabledFXLane = 0;

	bool m_SkipEffectIfInputIsZero();
};
