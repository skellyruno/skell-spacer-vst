#include "DetectorDisplay.h"
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace skellnative::spatial;
void check(bool ok,const char* msg){if(!ok){std::cerr<<msg<<'\n';std::exit(1);}}
int main(){
    std::array<float,84> p{};p.fill(1e-12f);
    p[10]=.01f;p[11]=.0001f;
    auto hz=[](double k){return 20.*std::exp2((k+.5)/8.);};
    check(std::abs(detectorDisplayDb(p.data(),p.size(),hz(10))+20)<1e-5,"band center");
    check(std::abs(detectorDisplayDb(p.data(),p.size(),hz(10.5))+30)<1e-5,"dB interpolation");
    check(detectorDisplayDb(p.data(),12,hz(12))==-120.f,"above active bands");
    check(detectorDisplayDb(nullptr,0,1000)==-120.f,"empty snapshot");
    p[10]=std::numeric_limits<float>::quiet_NaN();
    check(std::isfinite(detectorDisplayDb(p.data(),p.size(),hz(10))),"finite display");
    check(detectorAudition(.25f,-.25f,0.f,0,2)==.25f,"antiphase left");
    check(detectorAudition(.25f,-.25f,0.f,1,2)==-.25f,"antiphase right");
    check(detectorAudition(.25f,-.25f,.25f,0,1)==.25f,"mono safe audition");
    std::cout<<"detector display and audition tests passed\n";
}
