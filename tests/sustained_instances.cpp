// Local release QA: multi-instance serial audio callback workload, synthetic
// stereo program/key, periodic UI reads. Measures processing deadlines, not
// scheduler wake-up latency or physical DAW underruns. Timing is non-gating.
#include "ZeroLatencyEngine.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
using Clock=std::chrono::steady_clock;
struct Stereo { std::vector<float> l,r; explicit Stereo(int n):l(n),r(n){} };
static double quantile(const std::vector<double>& a,double q){return a[static_cast<size_t>(q*static_cast<double>(a.size()-1))];}
int main(int argc,char** argv){
  const int seconds=argc>1?std::atoi(argv[1]):10;
  if(seconds<2||seconds>300)return 2;
  const bool portable=argc>2&&std::strcmp(argv[2],"--portable")==0;
  bool ok=true;
  std::puts("rate,frames,instances,smart,kernel,seconds_processed,blocks,p50_us,p99_us,max_us,budget_us,misses,ui_reads,finite");
  for(double rate:{48000.,192000.}) for(int count:{4,8}) for(bool smart:{false,true}){
    const int n=128,blocks=static_cast<int>(seconds*rate/n),warm=static_cast<int>(rate/n/2);
    const int stimulusFrames=static_cast<int>(rate);
    Stereo input(stimulusFrames),key(stimulusFrames),audio(n),sc(n);
    for(int i=0;i<stimulusFrames;++i){
      const double t=i/rate;const auto sine=[&](double f){return static_cast<float>(std::sin(2*skell::kPi*f*t));};
      input.l[i]=.15f*sine(103)+.12f*sine(527)+.08f*sine(2077);input.r[i]=.14f*sine(109)+.11f*sine(731)+.08f*sine(3137);
      const float pulse=i<stimulusFrames/2?1.f:.03f;
      key.l[i]=pulse*(.25f*sine(527)+.12f*sine(3137));key.r[i]=pulse*(.25f*sine(527)-.12f*sine(3137));
    }
    std::vector<std::unique_ptr<skell::ZeroLatencyEngine>> engines;
    skell::SpacerParams p;p.amount=.75f;p.smart=smart?1.f:0.f;p.stereoDetail=smart?1.f:0.f;p.cleanKey=smart?.65f:0.f;p.phaseProtect=smart?.65f:0.f;p.attackMs=5.f;p.releaseMs=100.f;
    for(int j=0;j<count;++j){auto e=std::make_unique<skell::ZeroLatencyEngine>();e->prepare(rate,!portable);e->setParams(p);engines.push_back(std::move(e));}
    std::atomic<bool> running{true},uiFinite{true};std::atomic<int> reads{0};
    std::thread ui([&]{std::array<float,skell::ZeroLatencyEngine::kDisp> a{},b{},c{};
      while(running.load(std::memory_order_acquire)){
        for(auto& e:engines){e->getDisplay(a.data(),b.data(),c.data());for(float v:c)if(!std::isfinite(v))uiFinite.store(false);++reads;}
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
      }
    });
    std::vector<double> times;times.reserve(static_cast<size_t>(blocks));int misses=0;bool finite=true;
    const double budget=1e6*n/rate;
    for(int k=0;k<blocks+warm;++k){
      for(int i=0;i<n;++i){const int q=(k*n+i)%stimulusFrames;sc.l[i]=key.l[q];sc.r[i]=key.r[q];}
      const float* side[]={sc.l.data(),sc.r.data()};
      const auto start=Clock::now();
      for(auto& e:engines){
        for(int i=0;i<n;++i){const int q=(k*n+i)%stimulusFrames;audio.l[i]=input.l[q];audio.r[i]=input.r[q];}
        float* channels[]={audio.l.data(),audio.r.data()};e->process(channels,side,2,2,n);
        for(int i=0;i<n;++i)finite=finite&&std::isfinite(audio.l[i])&&std::isfinite(audio.r[i]);
      }
      const auto end=Clock::now();const double us=std::chrono::duration<double,std::micro>(end-start).count();
      if(k>=warm){times.push_back(us);misses+=us>budget;}
    }
    running.store(false,std::memory_order_release);ui.join();
    for(auto& e:engines)finite=finite&&e->latencySamples()==0;
    finite=finite&&uiFinite.load();ok=ok&&finite;
    std::sort(times.begin(),times.end());
    std::printf("%.0f,%d,%d,%d,%s,%d,%d,%.2f,%.2f,%.2f,%.2f,%d,%d,%s\n",rate,n,count,int(smart),engines[0]->usesVectorBank()?"avx2":"portable",seconds,blocks,quantile(times,.5),quantile(times,.99),times.back(),budget,misses,reads.load(),finite?"yes":"no");std::fflush(stdout);
  }
  return ok?0:1;
}
