#include <SkellNative/PhaseBandKey.h>
#include "PhaseBandKeyReference.h"
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace skellnative::spatial;
constexpr std::size_t bands=84;
struct Coeff {
 std::array<float,bands> a1{},a2{},a3{},k{},c{};std::size_t count{};
 explicit Coeff(double rate){for(std::size_t i=0;i<bands;++i){double f=20*std::exp2((static_cast<double>(i)+.5)/8);if(f>=.45*rate)break;double g=std::tan(3.14159265358979323846*f/rate);k[i]=.125f;a1[i]=static_cast<float>(1/(1+g*(g+k[i])));a2[i]=static_cast<float>(g*a1[i]);a3[i]=static_cast<float>(g*a2[i]);c[i]=static_cast<float>(1-std::exp(-1/(rate*std::max(.004,2.5/f))));++count;}}
 template<class T> void feed(T& e,float l,float r,bool stereo)const{e.process(l,r,stereo,count,a1.data(),a2.data(),a3.data(),k.data(),c.data());}
};
void check(bool v,const char* s){if(!v){std::cerr<<s<<'\n';std::exit(1);}}
int main(int argc,char**){
 for(double rate:{44100.,48000.,96000.,192000.}){
  Coeff c(rate);PhaseBandKeyReference<bands> a;PhaseBandKey<bands> b;unsigned rng=19;double maxDelta=0;std::array<float,bands> snapshot{};
  for(int i=0;i<96000;++i){rng=1664525u*rng+1013904223u;float l=static_cast<float>(rng>>8)/8388608.f-1.f;rng=1664525u*rng+1013904223u;float r=static_cast<float>(rng>>8)/8388608.f-1.f;
   if(i<20000||(i>=40000&&i<60000))r=l;
   if(i>=20000&&i<30000)r=-l;
   bool stereo=i<60000||i>=70000;if(i==80000){a.reset();b.reset();}if(i>=80000)r=l;
   if(i==45000){l=std::numeric_limits<float>::quiet_NaN();r=0;}
   c.feed(a,l,r,stereo);c.feed(b,l,r,stereo);if(i%16==0){b.copyPower(snapshot.data(),c.count);for(std::size_t k=0;k<c.count;++k){const float x=a.power(k),y=b.power(k);maxDelta=std::max(maxDelta,std::abs(static_cast<double>(x)-y));check(std::isfinite(y)&&y==snapshot[k],"snapshot parity");check(std::abs(x-y)<=1e-10f,"legacy detector parity");}}
  }
  std::cout<<rate<<" max power delta "<<maxDelta<<'\n';
 }
 if(argc==1)return 0;
 Coeff c(48000.);constexpr int samples=480000;std::array<float,1024> l{},r{};unsigned rng=13;
 for(std::size_t i=0;i<l.size();++i){rng=1664525u*rng+1013904223u;l[i]=static_cast<float>(rng>>8)/8388608.f-1.f;rng=1664525u*rng+1013904223u;r[i]=static_cast<float>(rng>>8)/8388608.f-1.f;}
 auto bench=[&](auto& e,bool mono){e.reset();double checksum=0;const auto start=std::chrono::steady_clock::now();for(int i=0;i<samples;++i){const auto j=static_cast<std::size_t>(i)&1023u;c.feed(e,l[j],mono?l[j]:r[j],true);if(i%16==0)for(std::size_t k=0;k<c.count;++k)checksum+=e.power(k);}return std::pair<double,double>{std::chrono::duration<double>(std::chrono::steady_clock::now()-start).count(),checksum};};
 for(bool mono:{true,false}){PhaseBandKeyReference<bands> a;PhaseBandKey<bands> b;for(int rep=0;rep<3;++rep){auto x=bench(a,mono),y=bench(b,mono);std::cout<<(mono?"correlated":"independent")<<" old "<<x.first<<" new "<<y.first<<" ratio "<<y.first/x.first<<" checksum delta "<<x.second-y.second<<'\n';check(std::abs(x.second-y.second)<1e-4,"bench parity");}}
}
