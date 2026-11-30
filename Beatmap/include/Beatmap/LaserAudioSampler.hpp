#pragma once
#include "Beatmap.hpp"
#include <algorithm>
#include <cstdlib>

// Immutable chart-position index. Judgment gating remains a current-time input.
class LaserAudioSampler
{
    struct Segment { double start, end, tailStart; float a, b; }; // [tailStart, end) gets no effect (legacy KSH tail)
    std::vector<Segment> m_lanes[2];
public:
    void Build(const Beatmap& map)
    {
        for(auto& lane:m_lanes) lane.clear();
        for(const auto& object:map.GetObjectStates()) {
            if(object->type!=ObjectType::Laser) continue;
            const auto* laser=reinterpret_cast<const LaserObjectState*>(object.get());
            const auto time=map.GetVisualTimes(object.get());
            if(laser->index>1 || time.second<=time.first) continue;
            float a=laser->points[0],b=laser->points[1];
            if(laser->flags & LaserObjectState::flag_Extended) { a=(a+.5f)*.5f; b=(b+.5f)*.5f; }
            // KSM treats a slam as an instant jump to its end value. USC keeps the slam's real length (up to 1/32 note),
            // which would sweep the filter through every value in between and can add a few dB on the way.
            if(laser->flags & LaserObjectState::flag_Instant) a=b;
            double tailStart=time.second;
            // KSM (v1 charts only): the last segment of a section gets no audio effect when it is <= 1/32 note and
            // no slam is involved (a slam at the end, or one starting the segment, exempts the section).
            if(map.GetMapSettings().legacyLaserTail && !laser->next && !(laser->flags & LaserObjectState::flag_Instant) &&
               !(laser->prev && (laser->prev->flags & LaserObjectState::flag_Instant))) {
                const double wholeNote=map.GetTimingPoint(object->time)->GetWholeNoteLength();
                if(time.second-time.first<=wholeNote/32.0+0.5) tailStart=time.first;
            }
            // KSON semantics (KSM v2): a slam is one graph point holding two values (v, vf) at a single pulse, so it has no
            // duration. A slam that ends a section, including a lone slam, therefore leaves no time for the effect to run.
            // The live path already treats single/end slams this way (Scoring::GetLaserOutputRaw skips them and
            // IsLaserHeld is false). Slams inside a section are unchanged: the value jumps at the slam and the next
            // segment starts from it. USC_LEGACY_END_SLAM_FILTER=1 restores the old behaviour (the effect runs for the
            // slam's 1/32 note at its end value).
            static const bool legacyEndSlam = []{ const char* v = std::getenv("USC_LEGACY_END_SLAM_FILTER"); return v && v[0] && v[0] != '0'; }();
            if(!legacyEndSlam && (laser->flags & LaserObjectState::flag_Instant) && !laser->next) tailStart=time.first;
            m_lanes[laser->index].push_back({time.first,time.second,tailStart,a,b});
        }
        for(auto& lane:m_lanes) std::stable_sort(lane.begin(),lane.end(),[](const Segment&a,const Segment&b){return a.start<b.start;});
    }
    bool Sample(double time, unsigned eligibleLanes, float& value) const
    {
        value=0; bool active=false;
        for(unsigned i=0;i<2;++i) {
            if(!(eligibleLanes & (1u<<i))) continue;
            const auto& lane=m_lanes[i];
            auto it=std::upper_bound(lane.begin(),lane.end(),time,[](double t,const Segment&s){return t<s.start;});
            if(it==lane.begin()) continue;
            --it;
            if(time>=it->tailStart) continue;
            float v=it->a+(it->b-it->a)*float((time-it->start)/(it->end-it->start));
            if(i==1) v=1-v;
            value=std::max(value,v); active=true;
        }
        return active;
    }
    // True when the only laser activity at <time> on the eligible lanes is a legacy tail (KSM drops the effect there).
    bool InLegacyTail(double time, unsigned eligibleLanes) const
    {
        bool tail=false;
        for(unsigned i=0;i<2;++i) {
            if(!(eligibleLanes & (1u<<i))) continue;
            const auto& lane=m_lanes[i];
            auto it=std::upper_bound(lane.begin(),lane.end(),time,[](double t,const Segment&s){return t<s.start;});
            if(it==lane.begin()) continue;
            --it;
            if(time>=it->end) continue;
            if(time>=it->tailStart) tail=true; else return false;
        }
        return tail;
    }
    // End (map ms) of the contiguous run of segments that has effect at <time> on the eligible lanes, honouring the
    // tail/end-slam cuts; -1 when nothing is active. Used to stamp the authored end on the laser DSP.
    double ActiveRunEnd(double time, unsigned eligibleLanes) const
    {
        double best=-1;
        for(unsigned i=0;i<2;++i) {
            if(!(eligibleLanes & (1u<<i))) continue;
            const auto& lane=m_lanes[i];
            auto it=std::upper_bound(lane.begin(),lane.end(),time,[](double t,const Segment&s){return t<s.start;});
            if(it==lane.begin()) continue;
            --it;
            if(time>=it->tailStart) continue;
            auto j=it;
            double runEnd=j->tailStart;
            while(j->tailStart>=j->end && (j+1)!=lane.end() && (j+1)->start<=j->end+1.0) { ++j; runEnd=j->tailStart; }
            best=std::max(best,runEnd);
        }
        return best;
    }
};
