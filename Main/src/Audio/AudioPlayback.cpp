#include "stdafx.h"
#include "AudioPlayback.hpp"
#include <set>
#include <Beatmap/BeatmapPlayback.hpp>
#include <Beatmap/Beatmap.hpp>
#include <Shared/ChartSource.hpp>
#include <Audio/Audio.hpp>
#include <Audio/DSP.hpp>
#include <Audio/KsmEchoDSP.hpp>
#include <Beatmap/KSHFilter.hpp>
#include <cstdlib>  // opt-in audio comparison environment switches
#include <Shared/Profiling.hpp>
#include <Audio/MeasureClock.hpp>
// USC_AUDIO_PROBE_PATCH_20261110: default game audio is unchanged.
// Set USC_AUDIO_PROBE=1 for structured event/gain logs.
// Diagnostic-only: this probe does not alter DSP mixing or FX state.
namespace {
    bool USC_AudioEnvironmentSwitch(const char* name) {
        const char* value = std::getenv(name);
        return value && value[0] != '\0' && value[0] != '0';
    }
    bool USC_AudioProbe() {
        static const bool enabled = USC_AudioEnvironmentSwitch("USC_AUDIO_PROBE");
        return enabled;
    }
    // KSM ends a hold's effect when the hold ends. AudioBase::ProcessDSPs renders a DSP
    // only inside [startTime, endTime), so the authored end is stamped on the DSP the
    // moment it exists. ClearEffect only arrives on the next game tick, which is where
    // the extra frames of effect after the chart end were coming from.
    // hold windows are file time (map time + audioOffset), the domain DSP startTime/endTime are compared in.
    void ApplyHoldEndTime(DSP* dsp, const HoldObjectState* hold, MapTime audioOffset = 0) {
        if (!dsp || !hold || hold->duration <= 0) return;
        const MapTime end = hold->time + hold->duration + audioOffset;
        // A capture or refresh time can predate the hold; the window still ends with it.
        if (end <= 0 || end <= MapTime(dsp->startTime)) return;
        const uint32 previous = dsp->endTime;
        dsp->endTime = uint32(end);
        if (USC_AudioProbe() && previous != dsp->endTime)
            Logf("[AUDIO-PROBE] FX_WINDOW dsp=%s start=%u end=%u", Logger::Severity::Warning,
                 dsp->GetName(), dsp->startTime, dsp->endTime);
    }
    // No authored end: the DSP stays in the chain until it is removed. Used where a
    // capture bus must keep recording after the hold that borrowed it has ended.
    void ClearHoldEndTime(DSP* dsp) {
        if (!dsp || !dsp->endTime) return;
        if (USC_AudioProbe())
            Logf("[AUDIO-PROBE] FX_WINDOW dsp=%s end=0 (unbounded)", Logger::Severity::Warning,
                 dsp->GetName());
        dsp->endTime = 0;
    }
}

AudioPlayback::AudioPlayback()
{
}
AudioPlayback::~AudioPlayback()
{
	for (auto &it : m_namedLaserFilters) m_CleanupDSP(it.second.dsp);
	m_namedLaserFilters.clear();
	m_CleanupDSP(m_buttonDSPs[0]);
	m_CleanupDSP(m_buttonDSPs[1]);
	m_CleanupDSP(m_laserDSP);
}
bool AudioPlayback::Init(class BeatmapPlayback &playback, Ref<ChartSource> chartSource, bool preRender)
{
	// Cleanup exising DSP's
	for (auto &it : m_namedLaserFilters) m_CleanupDSP(it.second.dsp);
	m_namedLaserFilters.clear();
    m_fxOverrides.clear(); m_filterOverrides.clear(); m_inactiveOverrides.clear(); m_filterCaptureTimes.clear();
    m_automationCursor = 0;
    m_automationTimingTime = std::numeric_limits<MapTime>::min();
    m_lastCaptureTime = std::numeric_limits<MapTime>::min();
    m_audioProbeLastLaserTime = std::numeric_limits<MapTime>::min();
    m_effectEnabled[0] = m_effectEnabled[1] = false;
    m_lastEnabledFXLane = 0;
    m_effectMix[0] = m_effectMix[1] = 0.0f;
    m_automationTime = std::numeric_limits<MapTime>::min();
	m_currentHoldEffects[0] = nullptr;
	m_currentHoldEffects[1] = nullptr;
	m_CleanupDSP(m_buttonDSPs[0]);
	m_CleanupDSP(m_buttonDSPs[1]);
	m_CleanupDSP(m_laserDSP);

    m_fxtrack.reset(); m_legacyP.reset(); m_legacyFP.reset();
    m_singleF=false; m_fxtrackEnabled=true;
    m_legacyFXActive=m_legacyLaserActive=false;
	m_playback = &playback;
	m_beatmap = &playback.GetBeatmap();
    // Timing points are fixed per chart; a new chart invalidates the measure lines
    // rebuilt from them.
    m_kshMeasureTimes.clear();
    m_kshMeasureTimesBuilt = false;
    m_laserAudioSampler.Build(*m_beatmap);
	m_beatmapRootPath = "";
	m_chartSource = std::move(chartSource);
	assert(m_beatmap != nullptr);

	// Set default effect type
	SetLaserEffect(EffectType::PeakingFilter);

	const BeatmapSettings &mapSettings = m_beatmap->GetMapSettings();
	String audioName = mapSettings.audioNoFX;
	audioName.TrimBack(' ');
	Resource audio = m_chartSource->ResolvePath(audioName);
	if (!audio.IsValid())
	{
		Logf("Audio file for beatmap does not exist: \"%s\"", Logger::Severity::Error, audioName);
		return false;
	}
	m_music = g_audio->CreateStream(audio, true);
	if (!m_music)
	{
		Logf("Failed to load any audio for beatmap \"%s\"", Logger::Severity::Error, audioName);
		return false;
	}

	m_musicVolume = mapSettings.musicVolume;
	m_music->SetVolume(m_musicVolume);

	// Load FX track
	audioName = mapSettings.audioFX;
	audioName.TrimBack(' ');
	if (!audioName.empty())
	{
		audio = m_chartSource->ResolvePath(audioName);
		if (!audio.IsValid() || (audio.IsPath() && Path::IsDirectory(audio.GetPath())))
		{
			Logf("FX audio for beatmap does not exist: \"%s\" Using real-time effects instead.", Logger::Severity::Warning, audioName);
		}
		else
		{
			m_fxtrack = g_audio->CreateStream(audio, true);
			if (m_fxtrack)
			{
				// Initially mute normal track if fx is enabled
				m_music->SetVolume(0.0f);
			}
		}
	}

    if (m_fxtrack && !mapSettings.audioLaserFX.empty() && !mapSettings.audioCombinedFX.empty()) {
        auto loadStem=[&](String name) -> Ref<AudioStream> {
            name.TrimBack(' ');
            const auto resource=m_chartSource->ResolvePath(name);
            if (!resource.IsValid() || (resource.IsPath() && Path::IsDirectory(resource.GetPath()))) return {};
            auto stream=g_audio->CreateStream(resource,true);
            if (stream) stream->SetVolume(0.f);
            return stream;
        };
        m_legacyP=loadStem(mapSettings.audioLaserFX);
        m_legacyFP=loadStem(mapSettings.audioCombinedFX);
        if (!m_legacyP || !m_legacyFP) {
            Logf("Incomplete legacy P/FP stems; using the existing single FX-track fallback.",Logger::Severity::Warning);
            m_legacyP.reset();m_legacyFP.reset();
        } else SetFXTrackState(false,false);
    }
	if (m_fxtrack)
	{
		m_singleF = !m_legacyP || !m_legacyFP;
        SetFXTrackState(false,false);
        if (USC_AudioProbe())
            Logf("[AUDIO-PROBE] ROUTE external_fxtrack=1 pfp=%d single_f=%d prerender_requested=%d",
                Logger::Severity::Warning, int(bool(m_legacyP && m_legacyFP)),
                int(m_singleF), int(preRender));
        // Prevent loading switchables if fx track is in use.
		return true;
	}

	const bool hasNamedFilters = std::any_of(m_beatmap->GetObjectStates().begin(), m_beatmap->GetObjectStates().end(), [](const auto& o) {
        if (o->type != ObjectType::Event) return false;
        auto key = reinterpret_cast<const EventObjectState*>(o.get())->key;
        return key == EventKey::NamedLaserFilterMix || key == EventKey::NamedLaserFilterRefresh;
    });
    if (preRender && !hasNamedFilters && m_beatmap->GetAudioEffectChanges().empty())
	{
		m_fxtrack = AudioStream::Clone(g_audio, m_music);
		assert(m_fxtrack);
        if (USC_AudioProbe())
            Logf("[AUDIO-PROBE] ROUTE prerender_fx=1; real-time FX hold events bypassed",
                Logger::Severity::Warning);
		m_PreRenderDSPTrack();
		return true;
	}


	auto switchablePaths = m_beatmap->GetSwitchablePaths();

	// Load switchable audio tracks
	for (auto it = switchablePaths.begin(); it != switchablePaths.end(); ++it)
	{
		audioName = *it;
		audioName.TrimBack(' ');

		SwitchableAudio switchable;
		switchable.m_enabled = false;
		if (!audioName.empty())
		{
			audio = m_chartSource->ResolvePath(audioName);
			if (!audio.IsValid())
			{
				Logf("Audio for a SwitchAudio effect does not exist: \"%s\"", Logger::Severity::Warning, audioName);
			}
			else
			{
				switchable.m_audio = g_audio->CreateStream(audio, true);
				if (switchable.m_audio)
				{
					// Mute all switchable audio by default
					switchable.m_audio->SetVolume(0.0f);
				}
			}
		}
		m_switchables.Add(switchable);
	}


    if (USC_AudioProbe())
        Logf("[AUDIO-PROBE] ROUTE realtime_fx=1 prerender_requested=%d named_filters=%d automation=%d",
            Logger::Severity::Warning, int(preRender), int(hasNamedFilters),
            int(!m_beatmap->GetAudioEffectChanges().empty()));
	return true;
}
namespace {
    // ksm-v2 runs the FX bus before the laser bus. USC orders the chain by effect type only, which puts every Retrigger (priority 0)
    // in front of FX-bus Flangers/filters (priority 99). A laser-bus Retrigger is therefore moved behind them; nothing else moves.
    void PlaceRetriggerAfterFX(DSP* dsp, EffectType type) {
        static const bool legacy = []{ const char* v = std::getenv("USC_LEGACY_DSP_ORDER"); return v && v[0] && v[0] != '0'; }();
        if (legacy || !dsp || type != EffectType::Retrigger || dsp->priority >= 1000) return;
        dsp->priority += 1000;
    }
}
void AudioPlayback::Tick(float deltaTime)
{
    bool namedMixResync = false;
    if (m_playback && m_beatmap) {
        const auto time = m_playback->GetLastTime();
        if (time < m_lastCaptureTime) {
            namedMixResync = true;
            m_filterCaptureTimes.clear();
            std::map<EffectType, float> mixes;
            std::map<uint16, uint8> triggers;
            for (const auto& o : m_beatmap->GetObjectStates()) {
                if (o->time > time) break;
                if (o->type != ObjectType::Event) continue;
                const auto* e = reinterpret_cast<const EventObjectState*>(o.get());
                if (e->key == EventKey::NamedLaserFilterRefresh && e->data.uintVal)
                    m_filterCaptureTimes[EffectType(uint16(e->data.uintVal))] = e->time;
                if (e->key == EventKey::NamedLaserFilterMix)
                    mixes[EffectType(uint16(e->data.uintVal >> 16))] = (e->data.uintVal & 0xffff) / 1000.f;
                if (e->key == EventKey::NamedLaserFilterTrigger)
                    triggers[uint16(e->data.uintVal >> 16)] = uint8(e->data.uintVal & 7);
            }
            m_namedFilterTriggers = triggers;
            m_CleanupDSP(m_laserDSP);
            for (auto& entry : m_namedLaserFilters) m_CleanupDSP(entry.second.dsp);
            m_namedLaserFilters.clear();
            for (const auto& entry : mixes) SetNamedLaserFilterMix(entry.first, entry.second);
            for (const auto& entry : m_filterCaptureTimes)
                if (!mixes.count(entry.first) && m_ResolveInactiveEffect(entry.first).type == EffectType::Retrigger)
                    SetNamedLaserFilterMix(entry.first, 0.f);
        }
        m_lastCaptureTime = time;
    }
    if (m_playback && m_beatmap && (!m_fxtrack || m_singleF)) {
        m_UpdateAutomation(m_playback->GetLastTime());
        m_ApplyNamedFilterEvents(m_playback->GetLastTime(), namedMixResync);
        m_StartUntriggeredNamedRetriggers(m_playback->GetLastTime());
        m_PrerollPeriodicRetriggers(m_playback->GetLastTime());
    }
}
// Named-filter mix/trigger/refresh events used to arrive through BeatmapPlayback::OnEventChanged, which
// dispatches an event only when it leaves the hit window (authored time + hitWindow.good,
// about 150 ms late). Automation (m_UpdateAutomation) runs on the playback clock, so the
// two drifted apart: waveLength changed on time while the mix followed ~150 ms later.
// Apply the mix events here, on the same clock and at their authored time.
void AudioPlayback::m_StartUntriggeredNamedRetriggers(MapTime now)
{
    static const bool disabled = []{ const char* v = std::getenv("USC_NO_RETRIGGER_PRESTART"); return v && v[0] && v[0] != '0'; }();
    if (disabled || !m_beatmap || !m_playback || !m_music || (m_fxtrack && !m_singleF)) return;
    if (!m_untriggeredRetriggersBuilt) {
        m_untriggeredRetriggersBuilt = true;
        std::set<uint16> mixed, triggered;
        for (const auto& o : m_beatmap->GetObjectStates()) {
            if (o->type != ObjectType::Event) continue;
            const auto* e = reinterpret_cast<const EventObjectState*>(o.get());
            if (e->key == EventKey::NamedLaserFilterMix) mixed.insert(uint16(e->data.uintVal >> 16));
            else if (e->key == EventKey::NamedLaserFilterTrigger) triggered.insert(uint16(e->data.uintVal >> 16));
            else if (e->key == EventKey::NamedLaserFilterRefresh && e->data.uintVal) triggered.insert(uint16(e->data.uintVal));
        }
        for (uint16 id : mixed) if (!triggered.count(id)) m_untriggeredRetriggerIds.push_back(id);
    }
    for (uint16 id : m_untriggeredRetriggerIds) {
        const EffectType type = EffectType(id);
        const auto state = m_namedLaserFilters.find(id);
        if (state != m_namedLaserFilters.end() && state->second.dsp) continue;
        if (m_filterCaptureTimes.count(type)) continue;
        const auto inactive = m_ResolveInactiveEffect(type);
        if (inactive.type != EffectType::Retrigger || inactive.persistentFXCapture) continue;
        // Record from now (song start, or the seek target) like the always-in-chain effect; the mix events only raise the mix.
        m_filterCaptureTimes[type] = std::max<MapTime>(0, now + m_playback->audioOffset);
        SetNamedLaserFilterMix(type, state != m_namedLaserFilters.end() ? state->second.mix : 0.f, -1);
        if (USC_AudioProbe())
            Logf("[AUDIO-PROBE] NAMED_PRESTART id=%u now=%d capture=%d", Logger::Severity::Warning,
                unsigned(id), int(now), int(m_filterCaptureTimes[type]));
    }
}
void AudioPlayback::m_ApplyNamedFilterEvents(MapTime time, bool resync)
{
    if (!m_beatmap) return;
    const auto& objects = m_beatmap->GetObjectStates();
    if (resync) {
        // Tick's seek path has just replayed every event up to `time`.
        m_namedMixCursor = 0;
        while (m_namedMixCursor < objects.size() && objects[m_namedMixCursor]->time <= time) ++m_namedMixCursor;
        return;
    }
    while (m_namedMixCursor < objects.size() && objects[m_namedMixCursor]->time <= time) {
        const auto& o = objects[m_namedMixCursor++];
        if (o->type != ObjectType::Event) continue;
        const auto* e = reinterpret_cast<const EventObjectState*>(o.get());
        if (e->key == EventKey::NamedLaserFilterMix)
            SetNamedLaserFilterMix(EffectType(uint16(e->data.uintVal >> 16)),
                float(e->data.uintVal & 0xffff) / 1000.0f, e->time);
        else if (e->key == EventKey::NamedLaserFilterTrigger)
            SetNamedLaserFilterTrigger(EffectType(uint16(e->data.uintVal >> 16)), uint8(e->data.uintVal & 7));
        else if (e->key == EventKey::NamedLaserFilterRefresh && e->data.uintVal)
            // A retrigger records from its trigger onwards; refreshing ~150 ms late made it loop
            // audio from after the authored trigger.
            RefreshNamedLaserFilter(EffectType(uint16(e->data.uintVal)));
    }
}
AudioEffect AudioPlayback::m_ResolveEffect(EffectType type, bool filter) const
{
    const auto& overrides = filter ? m_filterOverrides : m_fxOverrides;
    const auto it = overrides.find(type);
    AudioEffect effect = it != overrides.end() ? it->second : (filter ? m_beatmap->GetFilter(type) : m_beatmap->GetEffect(type));
    if (m_beatmap->GetMapSettings().kshBehaviorVersion >= 0 && effect.type == EffectType::PitchShift && effect.pitchChunk.Sample() == 0)
        effect.pitchChunk = 700;
    return effect;
}
AudioEffect AudioPlayback::m_ResolveInactiveEffect(EffectType type) const {
    auto it=m_inactiveOverrides.find(type);
    if(it!=m_inactiveOverrides.end())return it->second;
    if(auto* effect=m_beatmap->GetInactiveFilter(type))return *effect;
    return m_ResolveEffect(type,true);
}
const std::vector<double>& AudioPlayback::m_GetKshMeasureTimes() {
    if (m_kshMeasureTimesBuilt) return m_kshMeasureTimes;
    m_kshMeasureTimesBuilt = true;
    m_kshMeasureTimes.clear();
    if (!m_beatmap) return m_kshMeasureTimes;

    // KSH v1 stores no bar list, only timing points, so the measure lines are
    // rebuilt from the timing map. Timing points are fixed for the life of a
    // chart, so this runs once per song rather than once per gate.
    m_kshMeasureTimes = MeasureClock::BuildMeasureTimes(
        m_beatmap->GetTimingPoints(),
        double(m_beatmap->GetLastObjectTimeIncludingEvents()));
    return m_kshMeasureTimes;
}
void AudioPlayback::m_ConfigureGateClock(DSP* dsp, const AudioEffect& effect) {
    if (!dsp || effect.type != EffectType::Gate) return;
    if (!m_beatmap || !m_playback) return;

    // A gate free-runs from whatever frame constructed its object unless it is given
    // the chart's measure grid, which is what puts its open window on the pulse the
    // chart asked for. KSON ships the bar list; KSH v1 needs it rebuilt from the
    // timing map, because a KSH timing point carries only the bar duration.
    const bool kson = m_beatmap->GetKSONScroll() != nullptr;
    const std::vector<double>& times = kson
        ? m_beatmap->GetKSONBarTimes()
        : m_GetKshMeasureTimes();
    static_cast<GateDSP*>(dsp)->SetMeasureTimes(times);
    if (USC_AudioProbe())
        Logf("[AUDIO-PROBE] GATE_CLOCK dsp=%s src=%s measures=%u offset=%d",
            Logger::Severity::Warning, dsp->GetName(), kson ? "kson_bars" : "timing_map",
            unsigned(times.size()), int(m_playback->audioOffset));
}
void AudioPlayback::m_UpdateAutomation(MapTime time)
{
    const auto& changes = m_beatmap->GetAudioEffectChanges();
    if (changes.empty()) return;
    bool changed = time < m_automationTime;
    const auto timingTime = m_playback->GetCurrentTimingPoint().time;
    const bool timingChanged = timingTime != m_automationTimingTime;
    m_automationTimingTime = timingTime;
    if (changed) { m_automationCursor = 0; m_fxOverrides.clear(); m_filterOverrides.clear(); m_inactiveOverrides.clear(); }
    m_automationTime = time;
    while (m_automationCursor < changes.size() && changes[m_automationCursor].time <= time) {
        const auto& change = changes[m_automationCursor++];
        (change.inactive ? m_inactiveOverrides : change.filter ? m_filterOverrides : m_fxOverrides)[change.type] = change.effect;
        changed = true;
    }
    if (!changed && !timingChanged) return;
    const auto& tp = m_playback->GetCurrentTimingPoint();
    const auto rate = m_GetDSPTrack()->GetAudioSampleRate();
    const auto speed = GetPlaybackSpeed();
    for (int lane = 0; lane < 2; ++lane) {
        auto* hold = m_currentHoldEffects[lane];
        if (!hold) continue;
        const bool enabled = m_effectEnabled[lane];
        m_buttonEffects[lane] = m_ResolveEffect(hold->effectType, false);
        m_buttonEffects[lane].UpdateDSP(m_buttonDSPs[lane], tp, 0.0f, rate, speed);
        if (m_buttonDSPs[lane]) {
            auto params = *hold;
            if (m_fxOverrides.count(hold->effectType)) {
                if (!(hold->effectParamMask & 1)) params.effectParams[0] = -1;
                if (!(hold->effectParamMask & 2)) params.effectParams[1] = -1;
                params.effectType = EffectType::UserDefined0; // -1 means no explicit override
            }
            m_buttonEffects[lane].SetParams(m_buttonDSPs[lane], *this, &params);
            m_ApplyButtonTrigger(lane);
            // Automation re-resolves the effect while the hold is still up; keep the
            // DSP's window tied to the hold it belongs to.
            ApplyHoldEndTime(m_buttonDSPs[lane], hold, m_playback ? m_playback->audioOffset : 0);
        }
        SetEffectEnabled(lane, enabled);
    }
    m_laserEffect = m_ResolveEffect(m_laserEffectType, true);
    m_laserEffect.UpdateDSP(m_laserDSP, tp, GetLaserFilterInput(), rate, speed);
    if (m_laserDSP) m_SetLaserEffectParameter(GetLaserFilterInput(), m_laserDSP);
    m_MirrorLaserDSP(m_laserDSP,m_laserEffect,GetLaserFilterInput(),true);
    for (auto& entry : m_namedLaserFilters) {
        auto& state = entry.second;
        state.effect = m_ResolveInactiveEffect(EffectType(entry.first));
        state.effect.UpdateDSP(state.dsp, tp, 0.0f, rate, speed);
        if (state.dsp) state.dsp->mix = state.mix;
        m_MirrorLaserDSP(state.dsp,state.effect,0.f,false);
    }
    m_UpdateIndependentFXMix();
}
void AudioPlayback::m_UpdateIndependentFXMix() {
    for (const auto& entry:m_namedLaserFilters) {
        if(!entry.second.dsp)continue;
        // Triggered KSH FX holds use the persistent capture DSP itself. Never
        // replace it with a fresh per-hold DSP that has no pre-hold recording.
        bool persistent = false;
        int activeLane = -1;
        for (int lane=0; lane<2; ++lane)
            if (m_buttonEffects[lane].persistentFXCapture && m_buttonEffects[lane].independentFXBus==entry.first) {
                persistent = true;
                if (m_currentHoldEffects[lane] && m_effectEnabled[lane] && (activeLane < 0 || uint32(lane)==m_lastEnabledFXLane)) activeLane=lane;
            }
        if (persistent) {
            auto* dsp = entry.second.dsp;
            if (activeLane >= 0) {
                auto effect=m_buttonEffects[activeLane];
                effect.UpdateDSP(dsp, m_playback->GetCurrentTimingPoint(), 0.f,
                    m_GetDSPTrack()->GetAudioSampleRate(), GetPlaybackSpeed());
                auto params=*m_currentHoldEffects[activeLane];
                if (m_fxOverrides.count(params.effectType)) {
                    if (!(params.effectParamMask & 1)) params.effectParams[0]=-1;
                    if (!(params.effectParamMask & 2)) params.effectParams[1]=-1;
                    params.effectType=EffectType::UserDefined0;
                }
                effect.SetParams(dsp,*this,&params);
                dsp->mix=m_effectMix[activeLane];
                // This DSP is the persistent capture bus the active hold drives.
                ApplyHoldEndTime(dsp, m_currentHoldEffects[activeLane], m_playback ? m_playback->audioOffset : 0);
            } else {
                GameAudioEffect effect=m_ResolveInactiveEffect(EffectType(entry.first));
                effect.UpdateDSP(dsp,m_playback->GetCurrentTimingPoint(),0.f,
                    m_GetDSPTrack()->GetAudioSampleRate(),GetPlaybackSpeed());
                dsp->mix=entry.second.mix;
                // The hold that borrowed this capture bus is gone; the bus keeps
                // recording (and stays audible if its own mix says so) with no end.
                ClearHoldEndTime(dsp);
            }
            continue;
        }
        bool used=false, held=false;
        for(int lane=0;lane<2;++lane)if(m_buttonEffects[lane].independentFXBus==entry.first) {
            used=true;
            held|=m_currentHoldEffects[lane] && m_effectEnabled[lane];
        }
        if(used)entry.second.dsp->mix=held?0.f:entry.second.mix;
    }
}
void AudioPlayback::Play()
{
	m_music->Play();
	if (m_fxtrack)
		m_fxtrack->Play();
    if (m_legacyP) m_legacyP->Play();
    if (m_legacyFP) m_legacyFP->Play();
	for (auto it = m_switchables.begin(); it != m_switchables.end(); ++it)
		if (it->m_audio)
			it->m_audio->Play();

	m_paused = false;
}
void AudioPlayback::Advance(MapTime ms)
{
	SetPosition(GetPosition() + ms);
}
MapTime AudioPlayback::GetPosition() const
{
	return m_music->GetPosition();
}
void AudioPlayback::SetPosition(MapTime time)
{
	m_music->SetPosition(time);
	if (m_fxtrack)
		m_fxtrack->SetPosition(time);
    if (m_legacyP) m_legacyP->SetPosition(time);
    if (m_legacyFP) m_legacyFP->SetPosition(time);
	for (auto it = m_switchables.begin(); it != m_switchables.end(); ++it)
		if (it->m_audio)
			it->m_audio->SetPosition(time);
}
void AudioPlayback::TogglePause()
{
	if (m_paused)
		Play();
	else
		Pause();
}
void AudioPlayback::Pause()
{
	if (m_paused)
		return;

	m_music->Pause();
	if (m_fxtrack)
		m_fxtrack->Pause();
    if (m_legacyP) m_legacyP->Pause();
    if (m_legacyFP) m_legacyFP->Pause();
	for (auto it = m_switchables.begin(); it != m_switchables.end(); ++it)
		if (it->m_audio)
			it->m_audio->Pause();

	m_paused = true;
}
bool AudioPlayback::HasEnded() const
{
	return m_music->HasEnded();
}
void AudioPlayback::SetEffect(uint32 index, HoldObjectState *object, class BeatmapPlayback &playback)
{
	// Don't use effects when using an FX track
	if (m_fxtrack)
		return;

	assert(index <= 1);
	m_CleanupDSP(m_buttonDSPs[index]);
	m_currentHoldEffects[index] = object;

	// For Time based effects
	const TimingPoint *timingPoint = playback.GetTimingPointAt(object->time);
	// Duration of a single bar
	double barDelay = timingPoint->numerator * timingPoint->beatDuration;

	DSP *&dsp = m_buttonDSPs[index];

	m_buttonEffects[index] = m_ResolveEffect(object->effectType, false);
    if (USC_AudioProbe()) {
        Logf("[AUDIO-PROBE] FX_BEGIN t=%d lane=%u id=%u kind=%u dur=%d persistent=%d",
            Logger::Severity::Warning, int(object->time), unsigned(index),
            unsigned(uint16(object->effectType)), unsigned(uint16(m_buttonEffects[index].type)),
            int(object->duration), int(m_buttonEffects[index].persistentFXCapture));
    }

    if (m_buttonEffects[index].persistentFXCapture) {
        const auto bus=EffectType(m_buttonEffects[index].independentFXBus);
        if (!m_filterCaptureTimes.count(bus)) m_filterCaptureTimes[bus]=object->time;
        SetNamedLaserFilterMix(bus,0.f);
        m_UpdateIndependentFXMix();
        return;
    }

	// Do not create DSP for SwitchAudio effect
	if (m_buttonEffects[index].type == EffectType::SwitchAudio)
		return;

	DSP* prerolled = nullptr;
	{
		auto pre = m_fxPreroll.find(object);
		if (pre != m_fxPreroll.end()) { prerolled = pre->second.dsp; m_fxPreroll.erase(pre); }
	}

	Ref<AudioStream> audioTrack = m_GetDSPTrack();

	dsp = prerolled ? prerolled : m_buttonEffects[index].CreateDSP(m_playback->GetCurrentTimingPoint(),
										   0.0f,
										   audioTrack->GetAudioSampleRate(),
										   GetPlaybackSpeed());
	if (!dsp)
		return;

	Logf("Set effect: %s", Logger::Severity::Debug, dsp->GetName());

	auto params = *object;
	if (m_fxOverrides.count(object->effectType)) {
		if (!(object->effectParamMask & 1)) params.effectParams[0] = -1;
		if (!(object->effectParamMask & 2)) params.effectParams[1] = -1;
		params.effectType = EffectType::UserDefined0;
	}
	m_buttonEffects[index].SetParams(dsp, *this, &params);
	m_ApplyButtonTrigger(index);

	// Initialize mix value to previous value
	dsp->mix = m_effectMix[index];
    const auto* captureDefinition=m_beatmap->GetInactiveFilter(object->effectType);
    const bool reservedFXBus=captureDefinition && captureDefinition->persistentFXCapture;
    if (!prerolled)
        dsp->startTime = !reservedFXBus && m_filterCaptureTimes.count(object->effectType)
        ? m_filterCaptureTimes.at(object->effectType) : object->time + playback.audioOffset;
	dsp->lastTimingPoint = playback.GetCurrentTimingPoint().time +
		(m_buttonEffects[index].type == EffectType::Retrigger ? playback.audioOffset : MapTime(0));
	// The hold this DSP belongs to owns its end, including when startTime was pulled
	// back to a filter capture time.
	ApplyHoldEndTime(dsp, object, playback.audioOffset);

	// Add the DSP to the track
    m_ConfigureGateClock(dsp, m_buttonEffects[index]);
	if (!prerolled) audioTrack->AddDSP(dsp);
}
void AudioPlayback::m_PrerollPeriodicRetriggers(MapTime now)
{
    static const bool disabled = []{ const char* v = std::getenv("USC_NO_FX_PREROLL"); return v && v[0] && v[0] != '0'; }();
    if (disabled || !m_beatmap || !m_playback || m_fxtrack) return;
    if (now < m_fxPrerollTime) { // seek / restart: nothing recorded before the jump is valid
        for (auto& e : m_fxPreroll) m_CleanupDSP(e.second.dsp);
        m_fxPreroll.clear();
        m_fxPrerollCursor = 0;
    }
    m_fxPrerollTime = now;
    for (auto it = m_fxPreroll.begin(); it != m_fxPreroll.end();) {
        if (it->second.time < now - 500) { m_CleanupDSP(it->second.dsp); it = m_fxPreroll.erase(it); }
        else ++it;
    }
    const auto& objects = m_beatmap->GetObjectStates();
    while (m_fxPrerollCursor < objects.size() && objects[m_fxPrerollCursor]->time <= now) ++m_fxPrerollCursor;
    for (size_t i = m_fxPrerollCursor; i < objects.size() && objects[i]->time <= now + 4000; ++i) {
        ObjectState* o = objects[i].get();
        if (o->type != ObjectType::Hold) continue;
        HoldObjectState* hold = reinterpret_cast<HoldObjectState*>(o);
        if (hold->index < 4 || hold->index > 5 || m_fxPreroll.count(hold)) continue;
        if (m_currentHoldEffects[hold->index - 4] == hold) continue; // already begun: FX_BEGIN runs ahead of the playback clock
        // Only chart-defined (#define_fx) retriggers: built-in ones keep their hold-start capture.
        if (uint16(hold->effectType) < uint16(EffectType::UserDefined0)) continue;
        GameAudioEffect effect = m_ResolveEffect(hold->effectType, false);
        if (effect.type != EffectType::Retrigger || effect.persistentFXCapture) continue;
        const TimingPoint* tp = m_playback->GetTimingPointAt(hold->time);
        if (!tp) continue;
        const double period = double(effect.retrigger.reset.Sample(0.f).Absolute(tp->GetWholeNoteLength()));
        if (period <= 0) continue;
        const double boundary = double(tp->time) + std::floor(double(hold->time - tp->time) / period) * period;
        if (boundary > double(now) || double(hold->time) - boundary < 30.0) continue;
        Ref<AudioStream> track = m_GetDSPTrack();
        DSP* dsp = effect.CreateDSP(m_playback->GetCurrentTimingPoint(), 0.0f, track->GetAudioSampleRate(), GetPlaybackSpeed());
        if (!dsp) continue;
        auto params = *hold;
        if (m_fxOverrides.count(hold->effectType)) {
            if (!(hold->effectParamMask & 1)) params.effectParams[0] = -1;
            if (!(hold->effectParamMask & 2)) params.effectParams[1] = -1;
            params.effectType = EffectType::UserDefined0;
        }
        effect.SetParams(dsp, *this, &params);
        dsp->mix = 0.f; // records, inaudible until the hold adopts it
        dsp->startTime = MapTime(boundary) + m_playback->audioOffset;
        dsp->lastTimingPoint = tp->time + m_playback->audioOffset;
        track->AddDSP(dsp);
        m_fxPreroll[hold] = FXPreroll{ dsp, hold->time };
        if (USC_AudioProbe())
            Logf("[AUDIO-PROBE] FX_PREROLL now=%d hold=%d boundary=%d period=%d lane=%u", Logger::Severity::Warning,
                int(now), int(hold->time), int(boundary), int(period), unsigned(hold->index - 4));
    }
}
void AudioPlayback::SetEffectEnabled(uint32 index, bool enabled)
{
		assert(index <= 1);
    const bool changed = enabled != m_effectEnabled[index];
    if (enabled && !m_effectEnabled[index]) m_lastEnabledFXLane=index;
	m_effectEnabled[index] = enabled;
	m_effectMix[index] = enabled ? m_buttonEffects[index].mix.Sample() : 0.0f;
    if (USC_AudioProbe() && changed) {
        Logf("[AUDIO-PROBE] FX_STATE t=%d lane=%u on=%d id=%u kind=%u mix=%.3f",
            Logger::Severity::Warning, m_playback ? int(m_playback->GetLastTime()) : -1,
            unsigned(index), int(enabled),
            m_currentHoldEffects[index] ? unsigned(uint16(m_currentHoldEffects[index]->effectType)) : 0u,
            unsigned(uint16(m_buttonEffects[index].type)), double(m_effectMix[index]));
    }
	if (m_buttonEffects[index].type == EffectType::SwitchAudio)
	{
		SetSwitchableTrackEnabled(m_buttonEffects[index].switchaudio.index.Sample(), enabled);
		return;
	}
	if (m_buttonDSPs[index])
	{
		m_buttonDSPs[index]->mix = m_effectMix[index];
	}
    // ksmaudio's FX bus keeps one instance per *named* effect ID, not one per lane.
    // This is only an experiment for the case where both lanes invoke the SAME ID.
    const bool twoFlangers = m_effectEnabled[0] && m_effectEnabled[1] &&
        m_currentHoldEffects[0] && m_currentHoldEffects[1] &&
        m_buttonEffects[0].type == EffectType::Flanger &&
        m_buttonEffects[1].type == EffectType::Flanger;
    const bool sameId = twoFlangers &&
        m_currentHoldEffects[0]->effectType == m_currentHoldEffects[1]->effectType;
    if (USC_AudioProbe() && changed && twoFlangers) {
        Logf("[AUDIO-PROBE] OVERLAP_FLANGER t=%d idL=%u idR=%u same_id=%d",
            Logger::Severity::Warning, m_playback ? int(m_playback->GetLastTime()) : -1,
            unsigned(uint16(m_currentHoldEffects[0]->effectType)),
            unsigned(uint16(m_currentHoldEffects[1]->effectType)), int(sameId));
    }
    m_UpdateIndependentFXMix();
}
void AudioPlayback::ClearEffect(uint32 index, HoldObjectState *object)
{
	assert(index <= 1);
	if (m_currentHoldEffects[index] == object)
	{
		m_CleanupDSP(m_buttonDSPs[index]);
		m_currentHoldEffects[index] = nullptr;
        if (USC_AudioProbe())
            Logf("[AUDIO-PROBE] FX_END lane=%u", Logger::Severity::Warning, unsigned(index));
        m_UpdateIndependentFXMix();
	}
}
void AudioPlayback::SetLaserEffect(EffectType type)
{
	if (type != m_laserEffectType)
	{
        auto old=m_namedLaserFilters.find(uint16(m_laserEffectType));
        if(old!=m_namedLaserFilters.end() && old->second.dsp) {
            old->second.effect=m_ResolveInactiveEffect(m_laserEffectType);
            old->second.effect.UpdateDSP(old->second.dsp,m_playback->GetCurrentTimingPoint(),0.f,m_GetDSPTrack()->GetAudioSampleRate(),GetPlaybackSpeed());
            old->second.dsp->mix=old->second.mix;
            m_MirrorLaserDSP(old->second.dsp,old->second.effect,0.f,false);
        }
		m_CleanupDSP(m_laserDSP);
		m_laserEffectType = type;
		m_laserEffect = m_ResolveEffect(type, true);
	}
}
bool AudioPlayback::m_SkipEffectIfInputIsZero()
{
    // Native parameters decide the endpoint response. A reversed v range can
    // be strongest at zero; constant/custom filters may also be audible there.
    if (m_beatmap && m_beatmap->GetKSONScroll()) return false;
	return m_laserEffect.type == EffectType::PeakingFilter || m_laserEffect.type == EffectType::HighPassFilter
		|| m_laserEffect.type == EffectType::LowPassFilter || m_laserEffect.type == EffectType::PitchShift
		|| m_laserEffect.type == EffectType::Bitcrush;
}
void AudioPlayback::SetLaserFilterInput(float input, bool active, unsigned eligibleLanes)
{
    const bool probeLiveActive = active; // what the player/scoring reported, before chart-driven gating
    if (USC_AudioProbe() && m_playback) {
        const MapTime now = m_playback->GetLastTime();
        if (m_audioProbeLastLaserTime == std::numeric_limits<MapTime>::min() ||
            now < m_audioProbeLastLaserTime || now - m_audioProbeLastLaserTime >= 1000) {
            m_audioProbeLastLaserTime = now;
            Logf("[AUDIO-PROBE] LASER t=%d id=%u kind=%u input=%.3f active=%d eligible=%u gain=%.3f fxstem=%d",
                Logger::Severity::Warning, int(now), unsigned(uint16(m_laserEffectType)),
                unsigned(uint16(m_laserEffect.type)), double(input), int(active), eligibleLanes,
                double(m_laserEffectMix), int(bool(m_fxtrack)));
        }
    }
    // P/FP already contain laser effects. Applying a live DSP would double them.
    if (m_legacyP && m_legacyFP) { m_laserInput=input; return; }
    m_namedTriggerLaserActive = active;
    m_namedTriggerLaserInput = input;
    m_ApplyNamedFilterTriggers();
    const char* probePath = "live";
    // KSM v2 decides laser effect activity and value from the chart (LaserValueForAudioEffectAt) plus the cursor-on-or-none flag
    // for EVERY laser effect type; only the peaking filter additionally reads the chart pfilterdelay seconds behind. The live
    // hold-object state (Scoring::IsLaserHeld) is not equivalent: during a slam's 1/32 note it keeps the pre-slam value, and it
    // releases on judgement bookkeeping rather than at the chart's section end. USC_LIVE_LASER_FILTER=1 restores that path
    // for non-peaking filters (A/B testing).
    static const bool liveLaserFilter = []{ const char* v = std::getenv("USC_LIVE_LASER_FILTER"); return v && v[0] && v[0] != '0'; }();
    const bool laserIsPeaking = m_laserEffect.type==EffectType::PeakingFilter;
    const bool laserChartDriven = m_beatmap && m_playback && (!m_fxtrack || m_singleF) &&
        (laserIsPeaking ? (m_beatmap->GetMapSettings().peakingFilterDelay>0 || m_beatmap->GetMapSettings().peakingFilterChartDriven)
                        : !liveLaserFilter);
    double laserChartEnd = -1; // map ms at which the chart's laser effect run ends (valid while chart-driven and active)
    if(laserChartDriven) {
        probePath = "chart";
        const double laserSampleDelay = laserIsPeaking ? double(m_beatmap->GetMapSettings().peakingFilterDelay) : 0.0;
        active=m_laserAudioSampler.Sample(double(m_playback->GetLastTime())-laserSampleDelay,eligibleLanes,input);
        if(active) {
            const double runEnd=m_laserAudioSampler.ActiveRunEnd(double(m_playback->GetLastTime())-laserSampleDelay,eligibleLanes);
            if(runEnd>0) laserChartEnd=runEnd+laserSampleDelay;
        }
    } else if(active && m_beatmap && m_playback && m_beatmap->GetMapSettings().legacyLaserTail &&
              m_laserAudioSampler.InLegacyTail(double(m_playback->GetLastTime()),eligibleLanes)) {
        active=false; // KSM v1: no laser effect on a section's short final segment (all laser effects, not only the peaking filter)
        probePath = "legacytail";
    }
    if (USC_AudioProbe() && m_playback) {
        // Transition log: the 1 Hz LASER line above is too coarse to see when the filter turns on/off.
        static int s_lastState = -1;
        static float s_lastInput = 0.0f;
        const int now = int(m_playback->GetLastTime());
        if (int(active) != s_lastState) {
            Logf("[AUDIO-PROBE] LASER_EDGE t=%d active=%d->%d live=%d input=%.3f path=%s delay=%d chartdriven=%d eligible=%u dsp=%d",
                Logger::Severity::Warning, now, s_lastState, int(active), int(probeLiveActive), double(input), probePath,
                m_beatmap ? m_beatmap->GetMapSettings().peakingFilterDelay : -1,
                m_beatmap ? int(m_beatmap->GetMapSettings().peakingFilterChartDriven) : -1,
                eligibleLanes, int(m_laserDSP != nullptr));
            s_lastState = int(active);
        }
        // A big jump in the laser value between calls is a slam.
        if ((input > s_lastInput ? input - s_lastInput : s_lastInput - input) > 0.2f)
            Logf("[AUDIO-PROBE] LASER_JUMP t=%d %.3f->%.3f live=%d active=%d path=%s", Logger::Severity::Warning,
                now, double(s_lastInput), double(input), int(probeLiveActive), int(active), probePath);
        s_lastInput = input;
    }
    auto independent=m_namedLaserFilters.find(uint16(m_laserEffectType));
    if(independent!=m_namedLaserFilters.end() && independent->second.dsp && (independent->second.mix>0 || independent->second.effect.type==EffectType::Retrigger)) {
        m_CleanupDSP(m_laserDSP);
        GameAudioEffect effect=active?m_ResolveEffect(m_laserEffectType,true):m_ResolveInactiveEffect(m_laserEffectType);
        effect.UpdateDSP(independent->second.dsp,m_playback->GetCurrentTimingPoint(),active?input:0.f,m_GetDSPTrack()->GetAudioSampleRate(),GetPlaybackSpeed());
        independent->second.dsp->mix=active?effect.mix.Sample(input):independent->second.mix;
        m_MirrorLaserDSP(independent->second.dsp,effect,active?input:0.f,false);
        m_ApplyNamedFilterTriggers();
        m_laserInput=input; return;
    }
	if (m_laserEffect.type != EffectType::None && (active && (input != 0.0f || !m_SkipEffectIfInputIsZero())))
	{
		if (m_laserEffect.type == EffectType::SwitchAudio)
		{
			m_laserSwitchable = m_laserEffect.switchaudio.index.Sample();
			SetSwitchableTrackEnabled(m_laserSwitchable, true);
			return;
		}

		// SwitchAudio transition into other filters
		if (m_laserSwitchable >= 0)
		{
			SetSwitchableTrackEnabled(m_laserSwitchable, false);
			m_laserSwitchable = -1;
		}

		// Create DSP
		if (!m_laserDSP)
		{
			// Don't use Bitcrush effects over FX track
			if (m_fxtrack && !m_singleF && m_laserEffectType == EffectType::Bitcrush)
				return;

			Ref<AudioStream> audioTrack = m_GetDSPTrack();

			m_laserDSP = m_laserEffect.CreateDSP(m_playback->GetCurrentTimingPoint(),
												 GetLaserFilterInput(),
												 audioTrack->GetAudioSampleRate(),
												 GetPlaybackSpeed());
			if (!m_laserDSP)
			{
				Logf("Failed to create laser DSP with type %d", Logger::Severity::Warning, m_laserEffect.type);
				return;
			}

			m_laserDSP->startTime = m_filterCaptureTimes.count(m_laserEffectType) ? m_filterCaptureTimes.at(m_laserEffectType) : m_playback->GetLastTime() + m_playback->audioOffset;
            // No endTime here on purpose: a laser filter ends when the laser input drops
            // (SetLaserFilterInput(0) cleans the DSP up), not at an authored hold end.
            m_laserDSP->lastTimingPoint = m_playback->GetCurrentTimingPoint().time;
            m_ConfigureGateClock(m_laserDSP, m_laserEffect);
			PlaceRetriggerAfterFX(m_laserDSP, m_laserEffect.type);
			audioTrack->AddDSP(m_laserDSP);
		}

		// Set params
		m_SetLaserEffectParameter(input, m_laserDSP);
		m_laserDSP->mix = Math::Clamp(m_laserDSP->mix, 0.f, 1.f);
        m_MirrorLaserDSP(m_laserDSP,m_laserEffect,input,true);
        m_ApplyNamedFilterTriggers();
		m_laserInput = input;
		// Authored end, in file time (laser startTime above is file time too, hence + audioOffset). Refreshed every tick so a
		// section that continues keeps moving it. The audio thread then stops the effect on the end frame instead of
		// whenever the game tick notices (output latency later).
		static const bool noLaserEndStamp = []{ const char* v = std::getenv("USC_NO_LASER_END_STAMP"); return v && v[0] && v[0] != '0'; }();
		if(!noLaserEndStamp && laserChartEnd>0 && m_laserDSP) {
			const double fileEnd=laserChartEnd+double(m_playback->audioOffset);
			if(fileEnd>0) m_laserDSP->endTime=uint32(fileEnd+0.5);
		}
	}
	else
	{
		if (m_laserSwitchable >= 0)
			SetSwitchableTrackEnabled(m_laserSwitchable, false);

		m_laserSwitchable = -1;
		m_CleanupDSP(m_laserDSP);
		m_laserInput = 0.0f;
	}
}
float AudioPlayback::GetLaserFilterInput() const
{
	return m_laserInput;
}
void AudioPlayback::SetLaserEffectMix(float mix)
{
    if (USC_AudioProbe() && (mix != m_laserEffectMix))
        Logf("[AUDIO-PROBE] LASER_GAIN t=%d old=%.3f new=%.3f",
            Logger::Severity::Warning, m_playback ? int(m_playback->GetLastTime()) : -1,
            double(m_laserEffectMix), double(mix));
	m_laserEffectMix = mix;
}
float AudioPlayback::GetLaserEffectMix() const
{
	return m_laserEffectMix;
}
// Independent named filters are chained alongside the ordinary laser DSP.
// Explicit mix controls audibility. Triggered retriggers retain their capture at zero mix.
void AudioPlayback::SetNamedLaserFilterMix(EffectType type, float mix, MapTime at)
{
	// Pre-rendered or external FX tracks must not be modified in this path.
	if ((m_fxtrack && !m_singleF) || !m_music || !m_beatmap || !m_playback) return;
	mix = Math::Clamp(mix, 0.0f, 1.0f);
	const uint16 key = (uint16)type;
	auto &state = m_namedLaserFilters[key];
    if (USC_AudioProbe() && (mix != state.mix))
        Logf("[AUDIO-PROBE] NAMED_FILTER t=%d id=%u old=%.3f new=%.3f",
            Logger::Severity::Warning, int(at >= 0 ? at : m_playback->GetLastTime()), unsigned(key),
            double(state.mix), double(mix));
	state.mix = mix;
    const auto inactiveEffect = m_ResolveInactiveEffect(type);
    if (m_singleF && inactiveEffect.persistentFXCapture) return;
    const bool retainCapture = inactiveEffect.type == EffectType::Retrigger && m_filterCaptureTimes.count(type);
	if (mix <= 0.0f && !retainCapture)
	{
		m_CleanupDSP(state.dsp);
		return;
	}
	if (state.dsp) { state.dsp->mix = mix; m_MirrorLaserDSP(state.dsp,state.effect,0.f,false); m_UpdateIndependentFXMix(); return; }
	state.effect = inactiveEffect;
    if (state.effect.type == EffectType::None || state.effect.type == EffectType::SwitchAudio) return;
	Ref<AudioStream> track = m_GetDSPTrack();
	state.dsp = state.effect.CreateDSP(m_playback->GetCurrentTimingPoint(),
		1.0f, track->GetAudioSampleRate(), GetPlaybackSpeed());
	if (!state.dsp) return;
	state.dsp->startTime = m_filterCaptureTimes.count(type) ? m_filterCaptureTimes.at(type) : (at >= 0 ? at : m_playback->GetLastTime() + m_playback->audioOffset);
	// Named filters are held by mix and trigger state, not by a chart duration, so they
	// carry no endTime; SetNamedLaserFilterMix(0) removes them.
	state.dsp->lastTimingPoint = m_playback->GetCurrentTimingPoint().time;
	state.dsp->mix = mix;
	m_ConfigureGateClock(state.dsp, state.effect);
	if (!state.effect.persistentFXCapture) PlaceRetriggerAfterFX(state.dsp, state.effect.type); // FX capture bus stays an FX-bus effect
	track->AddDSP(state.dsp);
    m_MirrorLaserDSP(state.dsp,state.effect,1.f,false);
    m_ApplyNamedFilterTriggers();
    m_UpdateIndependentFXMix();
}
void AudioPlayback::SetNamedLaserFilterTrigger(EffectType type, uint8 bits)
{
    m_namedFilterTriggers[uint16(type)] = bits & 7;
    m_ApplyNamedFilterTriggers();
}
// KSM evaluates a filter's `trigger` switch as Off>OnMin-OnMax: the off value while the filter is not
// the held laser filter, otherwise a lerp between the on values by laser position.
void AudioPlayback::m_ApplyNamedFilterTriggers()
{
    const auto bitsFor = [&](uint16 type, const AudioEffect& effect) {
        const auto it = m_namedFilterTriggers.find(type); // `filter:X:trigger` automation wins over the definition
        return it != m_namedFilterTriggers.end() ? it->second : effect.triggerBits;
    };
    const auto set = [&](DSP* dsp, bool value) {
        dsp->trigger = value;
        const auto mirror = m_legacyDryDSPs.find(dsp);
        if (mirror != m_legacyDryDSPs.end()) mirror->second->trigger = value;
    };
    for (auto& entry : m_namedLaserFilters) {
        auto& state = entry.second;
        if (!state.dsp || state.effect.type != EffectType::TapeStop) continue;
        const bool isOn = entry.first == uint16(m_laserEffectType) && m_namedTriggerLaserActive;
        set(state.dsp, EvaluateSwitchBits(bitsFor(entry.first, state.effect), isOn, m_namedTriggerLaserInput));
    }
    // A plain laser filter DSP only exists while its laser is held.
    if (m_laserDSP && m_laserEffect.type == EffectType::TapeStop)
        set(m_laserDSP, EvaluateSwitchBits(bitsFor(uint16(m_laserEffectType), m_laserEffect), true, m_namedTriggerLaserInput));
}
// FX hold: KSM evaluates the switch with the lane held and a laser value of 0.
void AudioPlayback::m_ApplyButtonTrigger(uint32 lane)
{
    if (!m_buttonDSPs[lane] || m_buttonEffects[lane].type != EffectType::TapeStop) return;
    m_buttonDSPs[lane]->trigger = EvaluateSwitchBits(m_buttonEffects[lane].triggerBits, true, 0.0f);
}
void AudioPlayback::RefreshNamedLaserFilter(EffectType type)
{
    if (!m_playback) return;
    // GetLastTime() is chart time; capture times are stream time like authored e->time.
    m_filterCaptureTimes[type] = m_playback->GetLastTime() + m_playback->audioOffset;
    // Use the authored timestamp, not the frame on which its callback arrived.
    for (const auto& o : m_beatmap->GetObjectStates()) {
        if (o->time > m_playback->GetLastTime() + m_playback->audioOffset) break;
        if (o->type != ObjectType::Event) continue;
        const auto* e = reinterpret_cast<const EventObjectState*>(o.get());
        if (e->key == EventKey::NamedLaserFilterRefresh && e->data.uintVal == uint32(uint16(type)))
            m_filterCaptureTimes[type] = e->time;
    }
    // KSH FX/filter IDs are separate namespaces. A reserved capture bus can
    // numerically equal an unrelated ordinary FX ID; do not refresh that DSP.
    const auto* captureDefinition=m_beatmap->GetInactiveFilter(type);
    const bool persistentFXBus=captureDefinition && captureDefinition->persistentFXCapture;
    for (int lane=0;lane<2;++lane)
        if(!persistentFXBus && m_currentHoldEffects[lane] && m_currentHoldEffects[lane]->effectType==type && m_buttonDSPs[lane] && m_buttonEffects[lane].type==EffectType::Retrigger)
            m_buttonDSPs[lane]->startTime=m_filterCaptureTimes[type];
    if (type == m_laserEffectType && m_laserEffect.type == EffectType::Retrigger && m_laserDSP)
        m_laserDSP->startTime = m_filterCaptureTimes[type];
    // A trigger can precede the laser invocation by many measures. Start
    // recording now even when the named filter is inaudible.
    const uint16 key = (uint16)type;
    if (m_ResolveInactiveEffect(type).type == EffectType::Retrigger) {
        const auto existing = m_namedLaserFilters.find(key);
        SetNamedLaserFilterMix(type, existing == m_namedLaserFilters.end() ? 0.f : existing->second.mix);
    }
	auto it = m_namedLaserFilters.find(key);
	if (it == m_namedLaserFilters.end() || !it->second.dsp) return;
	if (it->second.effect.type != EffectType::Retrigger) return;
	it->second.dsp->startTime = m_filterCaptureTimes[type];
    m_MirrorLaserDSP(it->second.dsp,it->second.effect,0.f,false);
}
Ref<AudioStream> AudioPlayback::m_GetDSPTrack()
{
	if (m_fxtrack)
		return m_fxtrack;
	return m_music;
}
void AudioPlayback::SetFXTrackState(bool fxActive, bool laserActive)
{
    m_legacyFXActive=fxActive;m_legacyLaserActive=laserActive;
    if (!m_legacyP || !m_legacyFP) { SetFXTrackEnabled(m_singleF ? fxActive : fxActive || laserActive); return; }
    m_music->SetVolume(!fxActive && !laserActive ? m_musicVolume : 0.f);
    m_fxtrack->SetVolume(fxActive && !laserActive ? m_musicVolume : 0.f);
    m_legacyP->SetVolume(!fxActive && laserActive ? m_musicVolume : 0.f);
    m_legacyFP->SetVolume(fxActive && laserActive ? m_musicVolume : 0.f);
}
void AudioPlayback::SetFXTrackEnabled(bool enabled)
{
    if (!m_fxtrack) return;
    // Reapply gains even when the state is unchanged (e.g. SetVolume).
    m_fxtrack->SetVolume(enabled ? m_musicVolume : 0.f);
    m_music->SetVolume(enabled ? 0.f : m_musicVolume);
    m_fxtrackEnabled = enabled;
}
void AudioPlayback::SetSwitchableTrackEnabled(size_t index, bool enabled)
{
	if (m_fxtrack)
		return;

	assert(index < m_switchables.size());

	int32 disableTrack = -1;
	int32 enableTrack = -1;

	if (!enabled)
	{
		disableTrack = index;
		m_enabledSwitchables.Remove(index);
		enableTrack = m_enabledSwitchables.size() ? m_enabledSwitchables.back() : -2;
	}
	else
	{
		disableTrack = m_enabledSwitchables.size() ? m_enabledSwitchables.back() : -2;
		m_enabledSwitchables.AddUnique(index);
		enableTrack = m_enabledSwitchables.size() ? m_enabledSwitchables.back() : -2;
	}

	if (disableTrack != -1)
	{
		if (disableTrack == -2)
			m_music->SetVolume(0.0f);
		else if (m_switchables[disableTrack].m_audio)
			m_switchables[disableTrack].m_audio->SetVolume(0.0f);
	}

	if (enableTrack != -1)
	{
		if (enableTrack == -2)
			m_music->SetVolume(m_musicVolume);
		else if (m_switchables[enableTrack].m_audio)
			m_switchables[enableTrack].m_audio->SetVolume(m_musicVolume);
	}
}

void AudioPlayback::ResetSwitchableTracks()
{
	for (size_t i = 0; i < m_switchables.size(); ++i)
	{
		if (m_switchables[i].m_audio)
			m_switchables[i].m_audio->SetVolume(0.0f);
	}
	m_music->SetVolume(m_musicVolume);
}

BeatmapPlayback &AudioPlayback::GetBeatmapPlayback()
{
	return *m_playback;
}
const Beatmap &AudioPlayback::GetBeatmap() const
{
	return *m_beatmap;
}
const String &AudioPlayback::GetBeatmapRootPath() const
{
	return m_beatmapRootPath;
}
void AudioPlayback::SetPlaybackSpeed(float speed)
{
	m_music->PlaybackSpeed = speed;
	if (m_fxtrack)
		m_fxtrack->PlaybackSpeed = speed;
    if (m_legacyP) m_legacyP->PlaybackSpeed=speed;
    if (m_legacyFP) m_legacyFP->PlaybackSpeed=speed;
	for (auto it = m_switchables.begin(); it != m_switchables.end(); ++it)
		if (it->m_audio)
			it->m_audio->PlaybackSpeed = speed;
}
float AudioPlayback::GetPlaybackSpeed() const
{
	return m_music->PlaybackSpeed;
}
void AudioPlayback::SetVolume(float volume)
{
    m_musicVolume = volume;
    if (m_fxtrack) {
        SetFXTrackState(m_legacyFXActive, m_legacyLaserActive);
        return;
    }

    // Preserve the currently selected SwitchAudio stream when the global volume
    // changes. Muted streams must remain muted or their audio will stack.
    const int32 activeSwitchable = m_enabledSwitchables.size()
        ? m_enabledSwitchables.back() : -1;
    m_music->SetVolume(activeSwitchable < 0 ? volume : 0.0f);
    for (size_t i = 0; i < m_switchables.size(); ++i) {
        if (m_switchables[i].m_audio)
            m_switchables[i].m_audio->SetVolume(int32(i) == activeSwitchable ? volume : 0.0f);
    }
}
void AudioPlayback::m_CleanupDSP(DSP *&ptr)
{
	if (ptr)
	{
		auto mirror=m_legacyDryDSPs.find(ptr);
        if(mirror!=m_legacyDryDSPs.end()) {
            m_music->RemoveDSP(mirror->second);
            delete mirror->second;
            m_legacyDryDSPs.erase(mirror);
        }
        m_GetDSPTrack()->RemoveDSP(ptr);
		delete ptr;
		ptr = nullptr;
	}
}
// F-only stems contain button effects, not laser effects. Run independent
// laser DSP state on both synchronized streams, including the muted stream.
void AudioPlayback::m_MirrorLaserDSP(DSP* original, GameAudioEffect effect, float input, bool ordinary)
{
    if (!m_singleF || !original) return;
    auto& mirror=m_legacyDryDSPs[original];
    if (!mirror) {
        mirror=effect.CreateDSP(m_playback->GetCurrentTimingPoint(),input,m_music->GetAudioSampleRate(),GetPlaybackSpeed());
        if (!mirror) { m_legacyDryDSPs.erase(original); return; }
        m_ConfigureGateClock(mirror,effect);
        m_music->AddDSP(mirror);
    }
    mirror->startTime=original->startTime;
    mirror->endTime=original->endTime;
    mirror->lastTimingPoint=original->lastTimingPoint;
    if (ordinary) m_SetLaserEffectParameter(input,mirror);
    else effect.UpdateDSP(mirror,m_playback->GetCurrentTimingPoint(),input,m_music->GetAudioSampleRate(),GetPlaybackSpeed());
    mirror->mix=original->mix;
    mirror->trigger=original->trigger.load();
}
void AudioPlayback::m_SetLaserEffectParameter(float input, DSP* dsp)
{
	assert(input >= 0.0f && input <= 1.0f);
    if (m_laserEffectType >= EffectType::UserDefined0) {
        GameAudioEffect effect=m_laserEffect;
        if(effect.nativeLegacyGain) {
            effect.filterGain=m_laserEffectMix;
            if(effect.type==EffectType::HighPassFilter)effect.hpf.q=2+6*m_laserEffectMix;
            if(effect.type==EffectType::LowPassFilter)effect.lpf.q=2+3.2f*m_laserEffectMix;
        }
        effect.UpdateDSP(dsp, m_playback->GetCurrentTimingPoint(), input,
            m_GetDSPTrack()->GetAudioSampleRate(), GetPlaybackSpeed());
        return;
    }

    if (m_beatmap->GetMapSettings().kshBehaviorVersion >= 0) {
        const float gain=std::max(0.f,m_laserEffectMix);
        const float rate=m_GetDSPTrack()->GetAudioSampleRate();
        if (m_laserEffectType == EffectType::PeakingFilter) {
            auto p=KSHFilter::Peak(input,gain,rate);
            static_cast<BQFDSP*>(dsp)->SetPeaking(p.q,p.frequency,p.gain);
            dsp->mix=1; return;
        }
        if (m_laserEffectType == EffectType::HighPassFilter) {
            static_cast<BQFDSP*>(dsp)->SetHighPass(2+6*gain,KSHFilter::HighFrequency(input));
            dsp->mix=1; return;
        }
        if (m_laserEffectType == EffectType::LowPassFilter) {
            static_cast<BQFDSP*>(dsp)->SetLowPass(2+3.2f*gain,KSHFilter::LowFrequency(input));
            dsp->mix=1; return;
        }
    }
	// Mix float biquad filters, these are applied manualy by changing the filter parameters (gain,q,freq,etc.)
	float mix = m_laserEffectMix;
	double noteDuration = m_playback->GetCurrentTimingPoint().GetWholeNoteLength();
    if (GetPlaybackSpeed() > 0) noteDuration /= GetPlaybackSpeed();
	uint32 actualLength = m_laserEffect.duration.Sample(input).Absolute(noteDuration);

	if (input < 0.1f)
		mix *= input / 0.1f;

	switch (m_laserEffect.type)
	{
	case EffectType::Bitcrush:
	{
		dsp->mix = m_laserEffect.mix.Sample(input);
		auto *bcDSP = (BitCrusherDSP *)dsp;
		bcDSP->SetPeriod((float)m_laserEffect.bitcrusher.reduction.Sample(input));
		break;
	}
	case EffectType::Echo:
	{
		dsp->mix = m_laserEffect.mix.Sample(input);
		auto *echoDSP = (KsmEchoDSP *)dsp;
		echoDSP->feedback = m_laserEffect.echo.feedback.Sample(input);
		break;
	}
	case EffectType::PeakingFilter:
	{
		if (input > 0.8f)
			mix *= 1.0f - (input - 0.8f) / 0.2f;

		// Apply the chart gain at full strength and let BQFDSP crossfade with
		// the dry signal. Folding mix into the gain as well applied it twice and
		// left the filter fully in circuit at mix 0.
		dsp->mix = Math::Clamp(mix, 0.0f, 1.0f);
		auto *bqfDSP = (BQFDSP *)dsp;
		bqfDSP->SetPeaking(m_laserEffect.peaking.q.Sample(input), m_laserEffect.peaking.freq.Sample(input), m_laserEffect.peaking.gain.Sample(input));
		break;
	}
	case EffectType::LowPassFilter:
	{
		// mix is the crossfade, not a Q offset: the old 0.1 Q fudge made a
		// partial mix sound like a weak full filter instead of a blend.
		dsp->mix = Math::Clamp(mix, 0.0f, 1.0f);
		auto *bqfDSP = (BQFDSP *)dsp;
		bqfDSP->SetLowPass(m_laserEffect.lpf.q.Sample(input), m_laserEffect.lpf.freq.Sample(input));
		break;
	}
	case EffectType::HighPassFilter:
	{
		// Same law as the low-pass case above.
		dsp->mix = Math::Clamp(mix, 0.0f, 1.0f);
		auto *bqfDSP = (BQFDSP *)dsp;
		bqfDSP->SetHighPass(m_laserEffect.hpf.q.Sample(input), m_laserEffect.hpf.freq.Sample(input));
		break;
	}
	case EffectType::PitchShift:
	{
		dsp->mix = m_laserEffect.mix.Sample(input);
		auto *ps = (PitchShiftDSP *)dsp;
		ps->amount = m_laserEffect.pitchshift.amount.Sample(input);
		break;
	}
	case EffectType::Gate:
	{
		dsp->mix = m_laserEffect.mix.Sample(input);
		break;
	}
	case EffectType::Retrigger:
	{
		dsp->mix = m_laserEffect.mix.Sample(input);
		auto *rt = (RetriggerDSP *)dsp;
		rt->SetLength(m_laserEffect.duration.Sample(input).AbsolutePrecise(noteDuration));
		break;
	}
	default:
		break;
	}
}

void AudioPlayback::m_PreRenderDSPTrack()
{
	ProfilerScope $("Pre-rendering FX effects");
	Vector<DSP *> DSPs;
	for (const auto& chartObj : m_playback->GetBeatmap().GetObjectStates())
	{
		if (chartObj->type == ObjectType::Hold)
		{
			HoldObjectState *holdObj = (HoldObjectState *) chartObj.get();
			if (holdObj->effectType != EffectType::None)
			{
				//Add DSP
				GameAudioEffect effect = m_beatmap->GetEffect(holdObj->effectType);
				DSP *dsp = effect.CreateDSP(*m_playback->GetTimingPointAt(chartObj->time),
											1.0f,
											m_fxtrack->GetSampleRate(),
											1.0f);
				if (dsp != nullptr)
				{
					effect.SetParams(dsp, *this, holdObj);
					dsp->startTime = chartObj->time;
					dsp->endTime = dsp->startTime + holdObj->duration;
					dsp->SetAudioBase(m_fxtrack.get());
					// The pre-rendered track runs the same gate over a different stream, so
					// it needs the same chart clock; without it the gate free-runs from the
					// offline render's first frame and lands off the grid there too.
					m_ConfigureGateClock(dsp, effect);
					dsp->priority = GameAudioEffect::GetDefaultEffectPriority(effect.type);
					Logf("Added %s at %dms", Logger::Severity::Debug, dsp->GetName(), dsp->startTime);
					DSPs.Add(dsp);
				}
			}
		}
	}
	DSPs.Sort(DSP::Sorter);
	m_fxtrack->PreRenderDSPs(DSPs);
}

GameAudioEffect::GameAudioEffect(const AudioEffect &other)
{
	*((AudioEffect *)this) = other;
}
