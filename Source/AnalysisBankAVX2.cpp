#include "AnalysisBankAVX2.h"
#include <immintrin.h>
namespace spacerbank {
// This TU alone is compiled for AVX2, with contraction disabled. No FMA,
// horizontal reductions, approximations, allocation or extra audio buffering.
void analyseAVX2(float x,int count,float* s0,float* s1,float* s2,float* s3,
                 float* pw,const float* ca1,const float* ca2,const float* ca3,
                 const float* ck,const float* cp) {
  x+=1e-25f;
  const auto input=_mm256_set1_ps(x), two=_mm256_set1_ps(2.f), floor=_mm256_set1_ps(1e-30f);
  int i=0;
  for(;i+8<=count;i+=8) {
    const auto a1=_mm256_loadu_ps(ca1+i),a2=_mm256_loadu_ps(ca2+i),a3=_mm256_loadu_ps(ca3+i);
    const auto k=_mm256_loadu_ps(ck+i), p=_mm256_loadu_ps(cp+i);
    const auto t0=_mm256_loadu_ps(s0+i),t1=_mm256_loadu_ps(s1+i),t2=_mm256_loadu_ps(s2+i),t3=_mm256_loadu_ps(s3+i);
    auto v3=_mm256_sub_ps(input,t1);
    auto v1=_mm256_add_ps(_mm256_mul_ps(a1,t0),_mm256_mul_ps(a2,v3));
    auto v2=_mm256_add_ps(_mm256_add_ps(t1,_mm256_mul_ps(a2,t0)),_mm256_mul_ps(a3,v3));
    _mm256_storeu_ps(s0+i,_mm256_sub_ps(_mm256_mul_ps(two,v1),t0));
    _mm256_storeu_ps(s1+i,_mm256_sub_ps(_mm256_mul_ps(two,v2),t1));
    v3=_mm256_sub_ps(_mm256_mul_ps(v1,k),t3);
    v1=_mm256_add_ps(_mm256_mul_ps(a1,t2),_mm256_mul_ps(a2,v3));
    v2=_mm256_add_ps(_mm256_add_ps(t3,_mm256_mul_ps(a2,t2)),_mm256_mul_ps(a3,v3));
    _mm256_storeu_ps(s2+i,_mm256_sub_ps(_mm256_mul_ps(two,v1),t2));
    _mm256_storeu_ps(s3+i,_mm256_sub_ps(_mm256_mul_ps(two,v2),t3));
    const auto z=_mm256_mul_ps(v1,k), old=_mm256_loadu_ps(pw+i);
    _mm256_storeu_ps(pw+i,_mm256_add_ps(old,_mm256_add_ps(_mm256_mul_ps(_mm256_sub_ps(_mm256_mul_ps(z,z),old),p),floor)));
  }
  // The full 84-band bank ends in four lanes. Keep that tail vectorized
  // without touching inactive bands or changing arithmetic order.
  if(i+4<=count) {
    const auto input=_mm_set1_ps(x), two=_mm_set1_ps(2.f), floor=_mm_set1_ps(1e-30f);
    const auto a1=_mm_loadu_ps(ca1+i),a2=_mm_loadu_ps(ca2+i),a3=_mm_loadu_ps(ca3+i);
    const auto k=_mm_loadu_ps(ck+i), p=_mm_loadu_ps(cp+i);
    const auto t0=_mm_loadu_ps(s0+i),t1=_mm_loadu_ps(s1+i),t2=_mm_loadu_ps(s2+i),t3=_mm_loadu_ps(s3+i);
    auto v3=_mm_sub_ps(input,t1);
    auto v1=_mm_add_ps(_mm_mul_ps(a1,t0),_mm_mul_ps(a2,v3));
    auto v2=_mm_add_ps(_mm_add_ps(t1,_mm_mul_ps(a2,t0)),_mm_mul_ps(a3,v3));
    _mm_storeu_ps(s0+i,_mm_sub_ps(_mm_mul_ps(two,v1),t0));
    _mm_storeu_ps(s1+i,_mm_sub_ps(_mm_mul_ps(two,v2),t1));
    v3=_mm_sub_ps(_mm_mul_ps(v1,k),t3);
    v1=_mm_add_ps(_mm_mul_ps(a1,t2),_mm_mul_ps(a2,v3));
    v2=_mm_add_ps(_mm_add_ps(t3,_mm_mul_ps(a2,t2)),_mm_mul_ps(a3,v3));
    _mm_storeu_ps(s2+i,_mm_sub_ps(_mm_mul_ps(two,v1),t2));
    _mm_storeu_ps(s3+i,_mm_sub_ps(_mm_mul_ps(two,v2),t3));
    const auto z=_mm_mul_ps(v1,k), old=_mm_loadu_ps(pw+i);
    _mm_storeu_ps(pw+i,_mm_add_ps(old,_mm_add_ps(_mm_mul_ps(_mm_sub_ps(_mm_mul_ps(z,z),old),p),floor)));
    i+=4;
  }
  for(;i<count;++i) {
    const float a1=ca1[i],a2=ca2[i],a3=ca3[i];
    float v3=x-s1[i],v1=a1*s0[i]+a2*v3;
    float v2=s1[i]+a2*s0[i]+a3*v3;
    s0[i]=2.f*v1-s0[i];s1[i]=2.f*v2-s1[i];
    v3=v1*ck[i]-s3[i];v1=a1*s2[i]+a2*v3;v2=s3[i]+a2*s2[i]+a3*v3;
    s2[i]=2.f*v1-s2[i];s3[i]=2.f*v2-s3[i];
    const float z=v1*ck[i];pw[i]+=(z*z-pw[i])*cp[i]+1e-30f;
  }
}
}
