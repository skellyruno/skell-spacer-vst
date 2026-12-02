#include <SkellNative/PhaseBandKey.h>
#include <cstdlib>
#include <iostream>
using namespace skellnative::spatial;
void check(bool v,const char* s){if(!v){std::cerr<<s<<'\n';std::exit(1);}}
int main(){
 constexpr double pi=3.14159265358979323846;
 for(double rate:{44100.,48000.,96000.,192000.}){
  std::array<float,2>a1{},a2{},a3{},k{},coef{};std::array<double,2>fc{{500,3000}};
  for(std::size_t j=0;j<2;++j){const double g=std::tan(pi*fc[j]/rate);k[j]=.125f;a1[j]=static_cast<float>(1/(1+g*(g+k[j])));a2[j]=static_cast<float>(g*a1[j]);a3[j]=static_cast<float>(g*a2[j]);coef[j]=static_cast<float>(1-std::exp(-1/(rate*.02)));}
  PhaseBandKey<2> dual,mono;
  for(int i=0;i<static_cast<int>(rate);++i){const float a=static_cast<float>(.35*std::sin(2*pi*500*i/rate)),b=static_cast<float>(.15*std::sin(2*pi*3000*i/rate));dual.process(a+b,a-b,true,2,a1.data(),a2.data(),a3.data(),k.data(),coef.data());mono.process(a,0,false,2,a1.data(),a2.data(),a3.data(),k.data(),coef.data());}
  const float oldPower=mono.power(1),newPower=dual.power(1);
  std::cout<<rate<<" mid band ratio "<<dual.power(0)/mono.power(0)<<" antiphase band gain dB "<<10*std::log10(newPower/oldPower)<<'\n';
  check(std::abs(dual.power(0)-mono.power(0))<1e-6f&&newPower>1000*oldPower,"mixed-polarity bands");
  dual.reset();mono.reset();
  for(int i=0;i<4096;++i){const float a=static_cast<float>(.2*std::sin(2*pi*500*i/rate));dual.process(a,a,true,2,a1.data(),a2.data(),a3.data(),k.data(),coef.data());mono.process(a,0,false,2,a1.data(),a2.data(),a3.data(),k.data(),coef.data());}
  check(dual.power(0)==mono.power(0)&&dual.power(1)==mono.power(1),"correlated stereo parity");
  dual.reset();check(dual.power(0)==0&&dual.power(2)==0,"reset/bounds");
 }
}
