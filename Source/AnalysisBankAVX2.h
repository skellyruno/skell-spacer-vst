#pragma once
// Baseline-ISA dispatch; never invoke the AVX2 object before checking OS support.
#if defined(SKELL_WITH_AVX2_BANK)
#if defined(_MSC_VER)
#include <intrin.h>
#endif
namespace spacerbank {
inline bool available() noexcept {
#if defined(_MSC_VER)
  int regs[4]{};
  __cpuid(regs,0);
  if(regs[0]<7) return false;
  __cpuidex(regs,1,0);
  constexpr int required=(1<<27)|(1<<28);
  if((regs[2]&required)!=required||(_xgetbv(0)&6)!=6) return false;
  __cpuidex(regs,7,0);
  return (regs[1]&(1<<5))!=0;
#elif defined(__GNUC__) || defined(__clang__)
  __builtin_cpu_init();
  return __builtin_cpu_supports("avx2")!=0;
#else
  return false;
#endif
}
void analyseAVX2(float x,int count,float* s0,float* s1,float* s2,float* s3,
                 float* pw,const float* ca1,const float* ca2,const float* ca3,
                 const float* ck,const float* cp);
}
#endif
