// Test runtime-selected and explicitly portable engines in the same binary.
// Exact comparisons, including monitors/diagnostics and awkward band counts.
#include "ZeroLatencyEngine.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
int main() {
  bool ok=true;
  for(double rate:{8000.,44100.,48000.,96000.,192000.,384000.}) {
    auto a=std::make_unique<skell::ZeroLatencyEngine>();
    auto b=std::make_unique<skell::ZeroLatencyEngine>();
    a->prepare(rate,true); b->prepare(rate,false);
    if(b->usesVectorBank()) return 1;
#if defined(SKELL_WITH_AVX2_BANK)
    if(a->usesVectorBank()!=spacerbank::available()) return 1;
#endif
    float error=0.f,diag=0.f;
    constexpr int n=127;
    for(int block=0;block<480;++block) {
      skell::SpacerParams p;
      p.smart=block<400?1.f:0.f;p.stereoDetail=1.f;p.cleanKey=.65f;p.phaseProtect=.75f;
      p.humanEar=.5f;p.refinedPerception=true;p.componentProtect=.5f;p.foresight=.6f;p.levelSensitivity=.7f;
      p.amount=.75f;p.ms=block>=300&&block<360;p.deltaListen=block>=420;p.freeze=block>=250&&block<265;
      p.scLowHz=block<200?20.f:160.f;p.scHighHz=block<200?20000.f:5000.f;
      a->setParams(p);b->setParams(p);
      const int ch=block>=200&&block<230?1:2,key=block>=175&&block<190?0:(block>=230&&block<250?1:2);
      std::array<float,n> l{},r{},u{},v{},k{},q{},al{},ar{},bl{},br{};
      for(int i=0;i<n;++i) {
        const double t=(block*n+i)/rate;
        l[i]=.2f*static_cast<float>(std::sin(2*skell::kPi*503*t));
        r[i]=block<60?l[i]:.15f*static_cast<float>(std::sin(2*skell::kPi*701*t));
        k[i]=.3f*static_cast<float>(std::sin(2*skell::kPi*503*t));
        q[i]=block<90?k[i]:-.25f*static_cast<float>(std::sin(2*skell::kPi*701*t));
        if(block==135&&i==10) k[i]=std::numeric_limits<float>::infinity();
        if(block==165&&i==11) l[i]=std::numeric_limits<float>::quiet_NaN();
        u[i]=l[i];v[i]=r[i];
      }
      float* A[]={l.data(),r.data()};float* B[]={u.data(),v.data()};const float* K[]={k.data(),q.data()};
      float* AM[]={al.data(),ar.data()};float* BM[]={bl.data(),br.data()};
      a->process(A,K,ch,key,n,AM);b->process(B,K,ch,key,n,BM);
      for(int i=0;i<n;++i) {
        error=std::max(error,std::abs(l[i]-u[i]));if(ch==2)error=std::max(error,std::abs(r[i]-v[i]));
        ok=ok&&std::isfinite(l[i])&&l[i]==u[i]&&(ch==1||(std::isfinite(r[i])&&r[i]==v[i]))&&al[i]==bl[i]&&ar[i]==br[i];
      }
      if(block%8==0) {
        auto x=a->getSmartSnapshot(),y=b->getSmartSnapshot();
        for(int i=0;i<skell::ZeroLatencyEngine::kBands;++i) {
          diag=std::max(diag,std::max(std::abs(x.overlap[i]-y.overlap[i]),std::abs(x.protection[i]-y.protection[i])));
          ok=ok&&x.overlap[i]==y.overlap[i]&&x.protection[i]==y.protection[i];
        }
        ok=ok&&x.inputPower==y.inputPower&&x.outputPower==y.outputPower&&x.onsetInput==y.onsetInput&&x.onsetOutput==y.onsetOutput;
      }
      if(block==270){a->reset();b->reset();}
    }
    ok=ok&&a->latencySamples()==0&&b->latencySamples()==0;
    std::printf("%.0f Hz %s vs portable: audio error %.9g diagnostic error %.9g\n",rate,a->usesVectorBank()?"AVX2":"portable fallback",static_cast<double>(error),static_cast<double>(diag));
  }
  return ok?0:1;
}
