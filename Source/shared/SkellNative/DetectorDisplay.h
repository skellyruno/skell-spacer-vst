#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
namespace skellnative::spatial {
// Display power from the same control-rate band values used by the detector.
// Interpolate in dB on the existing logarithmic band grid. UI-thread only.
inline float detectorDisplayDb(const float* power,std::size_t count,double hz) noexcept {
    if(!power||!count||!std::isfinite(hz)||hz<=0)return -120.f;
    const double bin=8.*std::log2(hz/20.)-.5;
    if(bin>static_cast<double>(count)-.5)return -120.f;
    const double pos=std::clamp(bin,0.,static_cast<double>(count-1));
    const auto lo=static_cast<std::size_t>(pos),hi=std::min(lo+1,count-1);
    const auto db=[](float p){return 10.f*std::log10(std::isfinite(p)?std::max(p,1e-12f):1e-12f);};
    const float a=db(power[lo]),b=db(power[hi]);
    return a+static_cast<float>(pos-static_cast<double>(lo))*(b-a);
}
// Listen is the filtered input, not a synthesized waveform from power values.
// Mono output uses the phase-safe existing fold-down supplied by the caller.
inline float detectorAudition(float left,float right,float mono,int channel,int outputs) noexcept {
    return outputs>1?(channel==0?left:right):mono;
}
} // namespace skellnative::spatial
