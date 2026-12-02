#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace skellnative::spatial {
// Dual mid/side filter-bank power detector. Coefficients supplied by the
// existing filter-bank engine. No FFT, lookahead, allocation, or polarity switch.
// Select the stronger of mid/side independently in each band; this preserves
// the legacy mid energy for correlated signals while recovering antiphase bands.
template<std::size_t Bands> class PhaseBandKey {
public:
    static_assert(Bands>0&&Bands<=256,"bounded filter bank");
    void reset() noexcept {mid_={};side_={};stereo_=false;sideActive_=false;}
    void process(float l,float r,bool stereo,std::size_t count,const float* a1,const float* a2,
                 const float* a3,const float* k,const float* coeff) noexcept {
        count=std::min(count,Bands);
        if(!a1||!a2||!a3||!k||!coeff)return;
        l=std::isfinite(l)?l:0.f;r=std::isfinite(r)?r:0.f;
        if(stereo!=stereo_){side_={};stereo_=stereo;sideActive_=false;}
        analyse(mid_,stereo?.5f*(l+r):l,count,a1,a2,a3,k,coeff);
        if(stereo){
            const float difference=.5f*(l-r);
            // A never-excited side bank has only the numerical denormal floor.
            // Once excited, keep processing its full tail until reset or mono.
            sideActive_=sideActive_||difference!=0.f;
            if(sideActive_)analyse(side_,difference,count,a1,a2,a3,k,coeff);
        }
    }
    void copyPower(float* destination,std::size_t count) const noexcept {
        if(!destination)return;
        count=std::min(count,Bands);
        if(stereo_&&sideActive_){
            for(std::size_t i=0;i<count;++i)destination[i]=std::max(mid_.power[i],side_.power[i]);
        }else std::copy_n(mid_.power.data(),count,destination);
    }
    float power(std::size_t i) const noexcept {
        if(i>=Bands)return 0.f;
        return std::max(mid_.power[i],stereo_?side_.power[i]:0.f);
    }
private:
    struct Bank {std::array<float,Bands> s0{},s1{},s2{},s3{},power{};};
    static void analyse(Bank& b,float x,std::size_t count,const float* a1,const float* a2,
                        const float* a3,const float* k,const float* coef) noexcept {
        x+=1e-25f;
        float* __restrict s0=b.s0.data();float* __restrict s1=b.s1.data();
        float* __restrict s2=b.s2.data();float* __restrict s3=b.s3.data();
        float* __restrict pw=b.power.data();
        for(std::size_t i=0;i<count;++i){
            float v3=x-s1[i];float v1=a1[i]*s0[i]+a2[i]*v3;
            float v2=s1[i]+a2[i]*s0[i]+a3[i]*v3;
            s0[i]=2.f*v1-s0[i];s1[i]=2.f*v2-s1[i];
            const float y=v1*k[i];v3=y-s3[i];
            v1=a1[i]*s2[i]+a2[i]*v3;v2=s3[i]+a2[i]*s2[i]+a3[i]*v3;
            s2[i]=2.f*v1-s2[i];s3[i]=2.f*v2-s3[i];
            const float z=v1*k[i];pw[i]+=(z*z-pw[i])*coef[i]+1e-30f;
        }
    }
    Bank mid_{},side_{};bool stereo_=false,sideActive_=false;
};
} // namespace skellnative::spatial
