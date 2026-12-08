// Test runtime-selected and explicitly portable engines in the same binary.
// Exact comparisons, including monitors/diagnostics and awkward band counts.
#include "ZeroLatencyEngine.h"
#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#if defined(SKELL_WITH_AVX2_BANK)
// Exercise every remainder and check untouched guards on both sides of each
// state array. The production engine uses at most 84 bands, with no padding.
static bool allBankLengths() {
  if(!spacerbank::available()) return true;
  constexpr int capacity=skell::ZeroLatencyEngine::kBands;
  using Row=std::array<float,capacity+2>;
  for(int count=0;count<=capacity;++count) {
    std::array<Row,5> scalar{},vector{};
    Row a1{},a2{},a3{},k{},coef{};
    for(int j=0;j<capacity+2;++j) {
      const float g=.001f+.008f*static_cast<float>(j);
      k[j]=.125f;a1[j]=1.f/(1.f+g*(g+k[j]));a2[j]=g*a1[j];a3[j]=g*a2[j];coef[j]=.003f;
      for(int row=0;row<5;++row) scalar[row][j]=vector[row][j]=.0001f*static_cast<float>(j+row+1);
    }
    for(int n=0;n<257;++n) {
      const float input=.2f*static_cast<float>(std::sin(.071*n));
      const float x=input+1e-25f;
      for(int j=1;j<=count;++j) {
        float v3=x-scalar[1][j],v1=a1[j]*scalar[0][j]+a2[j]*v3;
        float v2=scalar[1][j]+a2[j]*scalar[0][j]+a3[j]*v3;
        scalar[0][j]=2.f*v1-scalar[0][j];scalar[1][j]=2.f*v2-scalar[1][j];
        v3=v1*k[j]-scalar[3][j];v1=a1[j]*scalar[2][j]+a2[j]*v3;
        v2=scalar[3][j]+a2[j]*scalar[2][j]+a3[j]*v3;
        scalar[2][j]=2.f*v1-scalar[2][j];scalar[3][j]=2.f*v2-scalar[3][j];
        const float z=v1*k[j];scalar[4][j]+=(z*z-scalar[4][j])*coef[j]+1e-30f;
      }
      spacerbank::analyseAVX2(input,count,vector[0].data()+1,vector[1].data()+1,
        vector[2].data()+1,vector[3].data()+1,vector[4].data()+1,a1.data()+1,
        a2.data()+1,a3.data()+1,k.data()+1,coef.data()+1);
      if(scalar!=vector) { std::printf("Bank tail parity/guard failed at %d bands, sample %d\n",count,n);return false; }
    }
  }
  std::printf("All %d band counts: exact state/power parity and intact guards\n",capacity+1);
  return true;
}
#endif
int main() {
  bool ok=true;
#if defined(SKELL_WITH_AVX2_BANK)
  ok=allBankLengths();
#endif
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
