#pragma once
// Zero-latency "Live" engine for Skell Spacer (no FFT in the audio path, no lookahead).
//
//   sidechain --> 84-band filter bank --> level per band --> cut depth per band (per channel)
//   track     --> chain of up to 84 minimum-phase bell filters (one cut per band) --> out
//
// Bells whose cut is zero are skipped, so an idle engine returns the input bit-exactly.
// Spectrum FFT and response visualizations are UI-thread-only; audio publishes atomic snapshots.
#include <cstdint>
#include "SpacerDSP.h"
#include "LevelSensitivity.h"
#include "DetectorResponse.h"
#include "SpectralIntelligence.h"
#include "MixIntelligence.h"
#include "KeyIntelligence.h"
#if defined(SKELL_WITH_AVX2_BANK)
#include "AnalysisBankAVX2.h"
#endif

namespace skell {

class ZeroLatencyEngine {
public:
  static constexpr int kBandsPerOct = 8;     // 1/8-octave bands, 20 Hz .. 20 kHz
  static constexpr int kBands = 10 * kBandsPerOct + 4;   // 20 Hz up to ~30 kHz (bands above 0.45 fs are dropped); the extra bands keep the top of the audible range covered
  static constexpr int kDisp = 256;          // points in the display curves (20 Hz .. 20 kHz, log spaced)
  static constexpr int kMaxCh = 2;
  static constexpr int kDispN = 4096;        // display FFT only
  static constexpr int kSpan = kBandsPerOct / 2 + 1;
  static constexpr int kReach = 6;           // bells further than this many bands away are ignored when solving for the cuts
  static constexpr float kMaxCutDb = 24.f;
  static constexpr float kBellQ = 11.54f;    // 1/8-octave bells: 1 / (2^(1/16) - 2^(-1/16)); the Q actually used is bellQ[i] (below)
  static constexpr float kAnaQ = 8.0f;       // per stage; two stages per analysis band (anaK[i] = 1 / its Q)
  static constexpr float kFullDb = 6.f;      // full cut this far below the sidechain's peak band
  static constexpr float kNoneDb = 30.f;     // no cut this far below it

  ZeroLatencyEngine() { prepare(48000.0); }

  int latencySamples() const { return 0; }
  bool usesVectorBank() const noexcept {
#if defined(SKELL_WITH_AVX2_BANK)
    return bankKernel == &spacerbank::analyseAVX2;
#else
    return false;
#endif
  }

  // Diagnostic snapshots: measured power before/after processing (not monitor),
  // derivative-energy retention during detected onsets, and model-based overlap
  // and target protection. Not a perceptual quality score.
  struct SmartSnapshot {
    float overlap[kBands] = {}, protection[kBands] = {};
    float inputPower = 0.f, outputPower = 0.f, onsetInput = 0.f, onsetOutput = 0.f;
    // Relative modeled overlap, not a listener score or vocal-isolation metric.
    float modeledConflictBefore = 0.f, modeledConflictAfter = 0.f;
  };
  SmartSnapshot getSmartSnapshot() const {
    SmartSnapshot r;
    for (int i = 0; i < kBands; ++i) {
      r.overlap[i] = diagOverlap[i].load(std::memory_order_relaxed);
      r.protection[i] = diagProtection[i].load(std::memory_order_relaxed);
    }
    r.inputPower = diagInput.load(std::memory_order_relaxed);
    r.outputPower = diagOutput.load(std::memory_order_relaxed);
    r.onsetInput = diagOnsetIn.load(std::memory_order_relaxed);
    r.onsetOutput = diagOnsetOut.load(std::memory_order_relaxed);
    r.modeledConflictBefore = diagConflictBefore.load(std::memory_order_relaxed);
    r.modeledConflictAfter = diagConflictAfter.load(std::memory_order_relaxed);
    return r;
  }

  // Never call concurrently with process().
  void prepare(double sampleRate, bool allowVectorBank = true) {
#if defined(SKELL_WITH_AVX2_BANK)
    bankKernel = allowVectorBank && spacerbank::available() ? &spacerbank::analyseAVX2 : &analyseBankPortable;
#else
    (void) allowVectorBank;
#endif
    fs = std::isfinite(sampleRate) && sampleRate >= 1000.0 ? std::min(sampleRate, 384000.0) : 44100.0;
    mixStep = (float)(1.0 / (0.010 * fs));
    guardDecay = (float)std::exp(-1.0 / (0.010 * fs));
    guardRelease = (float)(1.0 - std::exp(-1.0 / (0.005 * fs)));
    phaseRecover = (float)(1.0 - std::exp(-1.0 / (0.00010 * fs)));
    // Detect strong stereo anti-phase energy, then smoothly adapt the mono key.
    // Normal correlated L/R sidechains stay numerically unchanged.
    phaseEnergyCoef = (float)(1.0 - std::exp(-1.0 / (0.020 * fs)));
    phaseBlendCoef = (float)(1.0 - std::exp(-1.0 / (0.050 * fs)));
    step = fs <= 50000.0 ? 16 : (fs <= 100000.0 ? 32 : 64);
    stepSec = (float)(step / fs);
    smartStep = std::min(1.f, stepSec / 0.050f);
    trendCoef = (float)(1.0-std::exp(-stepSec/.080f));
    cleanPeakDecay=std::exp(-stepSec/1.2f);
    cleanHistoryCoef=1.f-std::exp(-stepSec/.045f);
    cleanHoldDecay=std::exp(-stepSec/.180f);
    componentCoef=1.f-std::exp(-stepSec/.080f);
    onsetFastCoef = (float)(1.0 - std::exp(-1.0 / (0.003 * fs)));
    onsetSlowCoef = (float)(1.0 - std::exp(-1.0 / (0.060 * fs)));
    meterCoef = (float)(1.0 - std::exp(-1.0 / (0.250 * fs)));
    sensitivity.prepare(stepSec);
    updateTimeConstants();
    updateSpread();

    nb = 0;
    for (int i = 0; i < kBands; ++i) {
      fc[i] = 20.f * std::exp2(((float)i + 0.5f) / (float)kBandsPerOct);
      if (fc[i] < 0.45f * (float)fs) nb = i + 1;
    }
    for (int i = 0; i < nb; ++i) {
      const float g = (float)std::tan(kPi * fc[i] / fs);
      // The bilinear transform squeezes the top of the spectrum: a filter of fixed Q gets narrower (in Hz) towards
      // Nyquist. Keep every band 1/8 octave wide in Hz by lowering Q as the centre approaches Nyquist.
      const float widthHz = fc[i] * (std::exp2(0.5f / (float)kBandsPerOct) - std::exp2(-0.5f / (float)kBandsPerOct));
      bellQ[i] = std::min(kBellQ, g / ((float)kPi / (float)fs * (1.0f + g * g) * widthHz));
      const float k = kBellQ / (kAnaQ * bellQ[i]);       // = 1 / analysis Q
      anaK[i] = k;
      anaA1[i] = 1.0f / (1.0f + g * (g + k));
      anaA2[i] = g * anaA1[i];
      anaA3[i] = g * anaA2[i];
      bellG[i] = g;
      const float tau = std::max(0.004f, 2.5f / fc[i]);
      anaPowCoef[i] = 1.0f - std::exp(-1.0f / ((float)fs * tau));
      fastPowCoef[i] = DetectorResponse::fastCoefficient(fs, fc[i]);
      // Frequency-only geometry is invariant until prepare(). Keep the
      // original float expressions and ordering for sample parity.
      lowProtect[i]=1.f-smoothstep((fc[i]-55.f)/125.f);
      perceptualWeight[i]=SpectralIntelligence::perceptual(fc[i]);
      vocalHigh[i]=SpectralIntelligence::ramp((fc[i]-3500.f)/4500.f);
      density[i] = 1000.0f / fc[i];                 // 1 / bandwidth: every band is 1/8 octave wide in Hz
    }
    cacheSpreadSums();
    // Auditory geometry depends only on the prepared band centers. Reuse
    // the exact coefficients and normalization sum on the control thread.
    for (int i=0;i<nb;++i) {
      float sum=0.f, inSum=0.f, outSum=0.f;
      earLo[i]=std::max(0,i-8); earHi[i]=std::min(nb-1,i+8);
      for (int j=earLo[i];j<=earHi[i];++j) {
        const float w=j==i?0.f:MixIntelligence::auditoryWeight(fc[i],fc[j]);
        const float in=j==i?0.f:MixIntelligence::maskingWeight(fc[j],fc[i]);
        const float out=j==i?0.f:MixIntelligence::maskingWeight(fc[i],fc[j]);
        maskIn[i][j-i+8]=in; maskOut[i][j-i+8]=out;
        inSum+=in; outSum+=out;
        earWeight[i][j-i+8]=w;
        sum+=w;
      }
      earSum[i]=std::max(sum,1e-18f);
      maskInSum[i]=std::max(inSum,1e-18f); maskOutSum[i]=std::max(outSum,1e-18f);
    }
    // Neighbouring bells overlap and their cuts add in dB. The cuts are solved for (updateControl) so that the summed
    // response hits the requested depth at every band centre AND halfway between bands: kernC[i][k] / kernM[i][k] say how
    // much of a unit cut on band i+k lands on the centre of band i / on the point between bands i and i+1 (real,
    // bilinear-warped bell shapes). That removes the ripple a plain "scale everything down" would leave.
    for (int i = 0; i < nb; ++i) {
      const float fMid = std::sqrt(fc[i] * fc[std::min(i + 1, nb - 1)]);
      for (int k = -kReach; k <= kReach; ++k) {
        const int j = i + k;
        const bool ok = j >= 0 && j < nb;
        kernC[i][k + kReach] = ok ? bellDb(warp(fc[i]) / bellG[j], -8.f, bellQ[j]) / -8.f : 0.f;
        kernM[i][k + kReach] = ok ? bellDb(warp(fMid) / bellG[j], -8.f, bellQ[j]) / -8.f : 0.f;
      }
    }
    // Cache the same coefficients in SIMD-friendly order at prepare time.
    // The transposed gradient rows retain ascending source-row accumulation.
    for (int k=0;k<2*kReach+1;++k) for(int i=0;i<nb;++i) {
      forwardC[k][i]=kernC[i][k]; forwardM[k][i]=kernM[i][k];
      const int source=i+kReach-k;
      gradientC[k][i]=source>=0&&source<nb?kernC[source][k]:0.f;
      gradientM[k][i]=source>=0&&source<nb?kernM[source][k]:0.f;
    }
    // safe gradient step: 1 / (largest row sum x largest column sum) bounds the largest eigenvalue of M^T M
    float maxRow = 1.f, maxCol = 1.f; float col[kBands] = {};
    for (int i = 0; i < nb; ++i) {
      float rc = 0.f, rm = 0.f;
      for (int k = -kReach; k <= kReach; ++k) {
        const int j = i + k; if (j < 0 || j >= nb) continue;
        rc += std::fabs(kernC[i][k + kReach]); col[j] += std::fabs(kernC[i][k + kReach]);
        if (i < nb - 1) { rm += std::fabs(kernM[i][k + kReach]); col[j] += std::fabs(kernM[i][k + kReach]); }
      }
      maxRow = std::max(maxRow, std::max(rc, rm));
    }
    for (int j = 0; j < nb; ++j) maxCol = std::max(maxCol, col[j]);
    lsStep = 0.9f / (maxRow * maxCol);

    // Display FFT resources initialize lazily on the GUI thread, never in audio.
    displayRate.store(fs, std::memory_order_release);
    bandDirty = true;
    updateScFilter();
    reset();
  }

  void reset() {
    clearAnalysis();
    sensitivity.reset();
    clearSmart();
    smartBlend = deltaMix = 0.f;
    std::fill(focusBlend, focusBlend + 9, 0.f);
    std::fill(researchBlend,researchBlend+3,0.f); phaseMix=0.f; phaseWetLimit=1.f;
    brushBlend.fill(0.f); tempoBlend=0.f; tempoCurrent=releaseCoef;
    diagConflictBefore.store(0.f); diagConflictAfter.store(0.f);
    diagInput.store(0.f); diagOutput.store(0.f);
    diagOnsetIn.store(0.f); diagOnsetOut.store(0.f);
    for (int i = 0; i < kBands; ++i) {
      diagOverlap[i].store(0.f); diagProtection[i].store(0.f);
    }
    detectorBlend = 0.f;
    std::copy(anaPowCoef, anaPowCoef + nb, activePowCoef);
    std::memset(env, 0, sizeof env);
    std::memset(applied, 0, sizeof applied);
    std::memset(solved, 0, sizeof solved);
    for (auto& c : bell) for (auto& b : c) b = Bell();
    peak = 0.f;
    for (auto& count : activeCount) count = 0;
    stepCount = 0; mix = 0.f; anyActive = false; guardPk = 0.f; guardGain = 1.f;
    phaseMidEnergy = phaseSideEnergy = phaseSideBlend = 0.f;
    // A reset is a fresh stream, not a continuation of its old bus/domain.
    lastMainChannels=lastKeyChannels=0; hadSc=false; msApplied=false;
    for (int i = 0; i < kDispN; ++i) {
      dispTrack[i].store(0.f, std::memory_order_relaxed);
      dispSc[i].store(0.f, std::memory_order_relaxed);
    }
    for (int c = 0; c < kMaxCh; ++c)
      for (int i = 0; i < kBands; ++i)
        dispApplied[c][i].store(0.f, std::memory_order_relaxed);
    dispPos = 0; dispCount = 0;
    displayPublishedPos.store(0, std::memory_order_release);
  }

  // Safe to call from the audio thread.
  void setParams(SpacerParams p) {
    auto fin = [](float v, float lo, float hi, float def) { return std::isfinite(v) ? std::min(hi, std::max(lo, v)) : def; };
    p.amount = fin(p.amount, 0.f, 1.f, 0.f);
    p.smooth = fin(p.smooth, 0.f, 1.f, 0.f);
    p.levelSensitivity = fin(p.levelSensitivity, 0.f, 1.f, 0.f);
    p.smart = fin(p.smart, 0.f, 1.f, 0.f);
    p.punchProtect = fin(p.punchProtect, 0.f, 1.f, 0.f);
    p.bassProtect = fin(p.bassProtect, 0.f, 1.f, 0.f);
    p.adaptiveRelease = fin(p.adaptiveRelease, 0.f, 1.f, 0.f);
    p.spectralFocus = fin(p.spectralFocus, 0.f, 1.f, 0.f);
    p.vocalFocus = fin(p.vocalFocus, 0.f, 1.f, 0.f);
    p.perceptualFocus = fin(p.perceptualFocus, 0.f, 1.f, 0.f);
    p.harmonicProtect = fin(p.harmonicProtect, 0.f, 1.f, 0.f);
    p.depthBudget = fin(p.depthBudget, 0.f, 1.f, 0.f);
    p.sonicTerritory = fin(p.sonicTerritory, 0.f, 1.f, 0.f);
    p.humanEar = fin(p.humanEar, 0.f, 1.f, 0.f);
    p.componentProtect = fin(p.componentProtect, 0.f, 1.f, 0.f);
    p.foresight = fin(p.foresight, 0.f, 1.f, 0.f);
    p.cleanKey=fin(p.cleanKey,0.f,1.f,0.f);
    p.phaseProtect=fin(p.phaseProtect,0.f,1.f,0.f);
    p.stereoDetail=fin(p.stereoDetail,0.f,1.f,0.f);
    p.tempoRecovery=fin(p.tempoRecovery,0.f,1.f,0.f);
    p.hostBpm=std::isfinite(p.hostBpm)&&p.hostBpm>=20.f&&p.hostBpm<=400.f?p.hostBpm:0.f;
    for(auto& v:p.protect) v=ProtectionCurve::safe(v);
    p.pan = fin(p.pan, -1.f, 1.f, 0.f);
    p.attackMs = fin(p.attackMs, 1.f, 200.f, 10.f);
    p.releaseMs = fin(p.releaseMs, 5.f, 2000.f, 150.f);
    p.lowHz = fin(p.lowHz, 20.f, 20000.f, 20.f);
    p.highHz = fin(p.highHz, 20.f, 20000.f, 20000.f);
    if (p.highHz < p.lowHz * 1.25f) {
      p.highHz = p.lowHz * 1.25f;
      if (p.highHz > 20000.f) { p.highHz = 20000.f; p.lowHz = 16000.f; }
    }
    p.scLowHz = fin(p.scLowHz, 20.f, 20000.f, 20.f);
    p.scHighHz = fin(p.scHighHz, 20.f, 20000.f, 20000.f);
    if (p.scHighHz < p.scLowHz * 1.25f) {          // keep a pass-band open: the filters never collapse into silence
      p.scHighHz = p.scLowHz * 1.25f;
      if (p.scHighHz > 20000.f) { p.scHighHz = 20000.f; p.scLowHz = 16000.f; }
    }
    if (p.lowHz != params.lowHz || p.highHz != params.highHz) bandDirty = true;
    const bool scChanged = p.scLowHz != params.scLowHz || p.scHighHz != params.scHighHz;
    const bool timeChanged = p.attackMs != params.attackMs || p.releaseMs != params.releaseMs || p.hostBpm != params.hostBpm;
    const bool spreadChanged = p.smooth != params.smooth;
    params = p;
    if (timeChanged) updateTimeConstants();
    if (spreadChanged) updateSpread();
    if (scChanged) updateScFilter();
  }

  // In-place on `main` (1 or 2 channels). `sc` may be null / nSc == 0.
  // `scOut` (optional, kMaxCh channels of nSamples) receives the sidechain exactly as the detector hears it (after the
  // sidechain filters), for monitoring.
  void process(float* const* main, const float* const* sc, int nCh, int nSc, int nSamples, float* const* scOut = nullptr) {
    if (!main || nCh < 1 || nSamples <= 0) return;
    nCh = std::min(nCh, kMaxCh);
    for (int c = 0; c < nCh; ++c) if (!main[c]) return;
    if (lastMainChannels != nCh) {
      // Avoid stale right-channel detector state across negotiated layout changes.
      std::memset(mainAnaS[1], 0, sizeof mainAnaS[1]);
      std::memset(mainAnaPow[1], 0, sizeof mainAnaPow[1]);
      // If a prior mono history exists, the newly negotiated right channel
      // must start from silence, exactly as in the independent-bank path.
      if(lastMainChannels!=0) mainLinked=false;
      prevIn[1] = prevOut[1] = 0.f;
      // Removed audio channels must never resurrect old IIR states or active
      // indices before the first control tick of a newly negotiated layout.
      if (params.smart>0.f || smartBlend>0.f) {
        for(auto& b:bell[1]) b=Bell();
        std::fill(applied[1],applied[1]+kBands,0.f);
        activeCount[1]=0;
      }
      lastMainChannels = nCh;
    }
    nSc = sc ? std::clamp(nSc, 0, kMaxCh) : 0;
    for (int c = 0; c < nSc; ++c) if (!sc[c]) { nSc = 0; break; }

    const bool wantMs = params.ms && nCh == 2;
    if (mix == 0.f && wantMs != msApplied) { msApplied = wantMs; resetBells(); }   // domain flips only while fully dry (after a 10 ms fade)
    const float target = (params.power && params.amount > 1e-4f && wantMs == msApplied) ? 1.f : 0.f;
    const bool ms = msApplied;
    if (nSc == 0 && hadSc) {
      clearAnalysis(); hadSc = false;
      phaseMidEnergy = phaseSideEnergy = phaseSideBlend = 0.f;
    }
    if (nSc > 0) hadSc = true;
    if (lastKeyChannels != nSc && (params.smart>0.f || smartBlend>0.f)) {
      // A newly connected right key channel begins from silence. Left history
      // remains continuous; the existing envelope releases naturally.
      for(auto& f:scHp[1]) f.ic1=f.ic2=0.f;
      for(auto& f:scLp[1]) f.ic1=f.ic2=0.f;
    }
    if (lastKeyChannels != nSc ||
        (params.sonicTerritory==0.f && focusBlend[5]==0.f)) {
      keyEnergy[0] = keyEnergy[1] = 0.f;
      lastKeyChannels = nSc;
    }

    const bool detailedKey=nSc==2&&nCh==2&&!ms&&
        (params.smart>0.f||smartBlend>0.f)&&(params.stereoDetail>0.f||researchBlend[2]>0.f);
    if (detailedKey!=detailActive) {
      clearDetail(); detailActive=detailedKey;
    }
    for (int i = 0; i < nSamples; ++i) {
      if (mix < target) mix = std::min(target, mix + mixStep);
      else if (mix > target) mix = std::max(target, mix - mixStep);

      const float x0 = clean(main[0][i]), x1 = nCh > 1 ? clean(main[1][i]) : 0.f;
      float d = 0.f;      // the sidechain, filtered, then summed to mono
      if (nSc > 0) {
        float s0 = scFilter(0, DetectorResponse::safeKey(sc[0][i])), s1 = 0.f;
        if (nSc >= 2) s1 = scFilter(1, DetectorResponse::safeKey(sc[1][i]));
        d = s0;
        if (nSc >= 2) {
          if (detailActive) {
            // Until filtered key channels diverge, both bank histories are
            // identical. Defer materializing the right bank until needed.
            if(detailLinked&&s0!=s1) {
              std::memcpy(detailS[1],detailS[0],sizeof detailS[0]);
              std::memcpy(detailPow[1],detailPow[0],sizeof detailPow[0]);
              detailLinked=false;
            }
            analyseDetail(detailS[0],detailPow[0],s0);
            if(!detailLinked) analyseDetail(detailS[1],detailPow[1],s1);
          }
          if ((params.smart > 0.f || smartBlend > 0.f) &&
              (params.sonicTerritory > 0.f || focusBlend[5] > 0.f)) {
            keyEnergy[0] += phaseEnergyCoef*(s0*s0-keyEnergy[0]);
            keyEnergy[1] += phaseEnergyCoef*(s1*s1-keyEnergy[1]);
            if (keyEnergy[0]<1e-20f) keyEnergy[0]=0.f;
            if (keyEnergy[1]<1e-20f) keyEnergy[1]=0.f;
          }
          // The usual mono key is the mid channel. When stereo key channels
          // nearly cancel, blend toward the side component over 50 ms.
          // This avoids sample-by-sample polarity switches and adds no delay.
          const float mid = 0.5f * (s0 + s1), side = 0.5f * (s0 - s1);
          phaseMidEnergy += phaseEnergyCoef * (mid * mid - phaseMidEnergy);
          phaseSideEnergy += phaseEnergyCoef * (side * side - phaseSideEnergy);
          if (phaseMidEnergy < 1e-20f) phaseMidEnergy = 0.f;
          if (phaseSideEnergy < 1e-20f) phaseSideEnergy = 0.f;
          const float desired = phaseSideEnergy > 2.f * phaseMidEnergy && phaseSideEnergy > 1e-12f ? 1.f : 0.f;
          phaseSideBlend += phaseBlendCoef * (desired - phaseSideBlend);
          if (std::fabs(phaseSideBlend) < 1e-12f) phaseSideBlend = 0.f;
          d = mid + (side - mid) * phaseSideBlend;
        } else {
          phaseMidEnergy = phaseSideEnergy = phaseSideBlend = 0.f;
        }
        analyse(d);
      }
      // Always initialize the optional monitor, including disconnected keys.
      if (scOut) {
        if (scOut[0]) scOut[0][i] = d;
        if (scOut[1]) scOut[1][i] = d;
      }
      const bool smartActive = params.smart > 0.f || smartBlend > 0.f;
      if (smartActive) {
        const float u0 = DetectorResponse::safeKey(x0), u1 = DetectorResponse::safeKey(x1);
        if(nCh>1&&mainLinked&&u0!=u1) {
          std::memcpy(mainAnaS[1],mainAnaS[0],sizeof mainAnaS[0]);
          std::memcpy(mainAnaPow[1],mainAnaPow[0],sizeof mainAnaPow[0]);
          mainLinked=false;
        }
        analyseMain(0,u0);
        if(nCh>1&&!mainLinked) analyseMain(1,u1);
        const float pwr = std::max(u0*u0, u1*u1);
        onsetFast += (pwr - onsetFast) * onsetFastCoef;
        onsetSlow += (pwr - onsetSlow) * onsetSlowCoef;
        onsetFast = onsetFast < 1e-20f ? 0.f : onsetFast;
        onsetSlow = onsetSlow < 1e-20f ? 0.f : onsetSlow;
      }
      feedDisplay(nCh > 1 ? 0.5f * (x0 + x1) : x0, d);

      float y0 = x0, y1 = x1;
      const bool wetPath = mix > 0.f && anyActive;
      if (wetPath) {
        float a = x0, b = x1;
        if (ms) { a = (x0 + x1) * 0.5f; b = (x0 - x1) * 0.5f; }
        if (nCh > 1) runStereoChain(a, b);
        else a = runChain(0, a);
        if (ms) { y0 = a + b; y1 = a - b; } else { y0 = a; y1 = b; }
        if (!std::isfinite(y0) || !std::isfinite(y1)) { resetBells(); y0 = x0; y1 = x1; }
        else if (mix < 1.f) { y0 = x0 + (y0 - x0) * mix; y1 = x1 + (y1 - x1) * mix; }
      }
      // Overshoot guard: ducking only removes energy, but filtering shifts phase and can push a peak a little
      // above the input's. Hold the output to the input's recent (10 ms) peak: instant attack, 5 ms release,
      // so it costs no delay and does nothing at all (bit-exact) unless an overshoot really happens.
      guardPk = std::max(std::max(std::fabs(x0), std::fabs(x1)), guardPk * guardDecay);
      if (guardPk < 1.0e-20f) guardPk = 0.f;        // below -400 dBFS: silence (and keeps the follower out of denormals)
      if (!wetPath && (smartActive || guardPk == 0.f)) {
        // Smart bypass is exact. Preserve Classic guard recovery at normal
        // levels for historical parity, but never mute dry sub-floor samples.
        guardGain = 1.f;
        phaseWetLimit = 1.f;
      } else {
      if (phaseMix>0.f) {
        const float allowed=std::min(KeyIntelligence::safeWet(x0,y0,guardPk),KeyIntelligence::safeWet(x1,y1,guardPk));
        // Immediate reduction for the ceiling, but restore the wet path
        // over a sub-millisecond recovery instead of a one-sample jump.
        phaseWetLimit=std::min(allowed,phaseWetLimit+(1.f-phaseWetLimit)*phaseRecover);
        if(allowed==1.f&&phaseWetLimit>.99999f)phaseWetLimit=1.f;
        if(phaseWetLimit<1.f) {
          const float wet=1.f-phaseMix*(1.f-phaseWetLimit);
          y0=x0*(1.f-wet)+y0*wet; y1=x1*(1.f-wet)+y1*wet;
        }
      }
      const float outPk = std::max(std::fabs(y0), std::fabs(y1));
      if (guardGain < 1.f) { guardGain += (1.f - guardGain) * guardRelease; if (guardGain > 0.99999f) guardGain = 1.f; }
      if (outPk * guardGain > guardPk) guardGain = guardPk / outPk;
      if (guardGain < 1.f) { y0 *= guardGain; y1 *= guardGain; }
      }
      if (smartActive) updateMeters(x0, x1, y0, y1);
      // Delta is the exact dry minus the normal processed signal, after the
      // overshoot guard. No gain boost or extra buffering. Fade monitor changes.
      if (deltaMix != 0.f || params.deltaListen) {
        deltaMix = params.deltaListen ? std::min(1.f, deltaMix + mixStep)
                                      : std::max(0.f, deltaMix - mixStep);
        const float diff0 = x0 - y0, diff1 = x1 - y1;
        if (deltaMix == 1.f) { y0 = diff0; y1 = diff1; }
        else { y0 += (diff0 - y0) * deltaMix; y1 += (diff1 - y1) * deltaMix; }
      }
      main[0][i] = y0;
      if (nCh > 1) main[1][i] = y1;

      if (++stepCount >= step) { stepCount = 0; updateControl(nCh); }
    }
  }

  // Invoked by the 30 Hz UI timer, not by the realtime audio callback.
  // Each caller owns its FFT scratch space, so multiple editors never lock.
  void getDisplay(float* mainDb, float* scDb, float* cutOut) const {
    if (!mainDb || !scDb || !cutOut) return;
    static thread_local DisplayWorkspace work;
    const double rate = displayRate.load(std::memory_order_acquire);
    if (work.fs != rate) work.prepare(rate); // UI-thread-only memory allocation
    const int pos = displayPublishedPos.load(std::memory_order_acquire);
    for (int n = 0; n < kDispN; ++n) {
      const int idx = (pos + n) & (kDispN - 1);
      work.re[(size_t)n] = dispTrack[(size_t)idx].load(std::memory_order_relaxed) * work.win[(size_t)n];
      work.im[(size_t)n] = dispSc[(size_t)idx].load(std::memory_order_relaxed) * work.win[(size_t)n];
    }
    work.fft.forward(work.re.data(), work.im.data());
    const float norm = 4.0f / (float)kDispN;
    for (int i = 0; i < kDisp; ++i) {
      float m = 0.f, sc = 0.f;
      for (int k = work.lo[i]; k <= work.hi[i]; ++k) {
        const int j = (kDispN - k) & (kDispN - 1);
        const float xr = 0.5f * (work.re[(size_t)k] + work.re[(size_t)j]);
        const float xi = 0.5f * (work.im[(size_t)k] - work.im[(size_t)j]);
        const float sr = 0.5f * (work.im[(size_t)k] + work.im[(size_t)j]);
        const float si = -0.5f * (work.re[(size_t)k] - work.re[(size_t)j]);
        m = std::max(m, (xr*xr + xi*xi) * norm*norm);
        sc = std::max(sc, (sr*sr + si*si) * norm*norm);
      }
      mainDb[i] = 10.f * std::log10(std::max(m, 1e-12f));
      scDb[i] = 10.f * std::log10(std::max(sc, 1e-12f));
    }
    float cut[kMaxCh][kBands];
    for (int c = 0; c < kMaxCh; ++c)
      for (int j = 0; j < kBands; ++j)
        cut[c][j] = dispApplied[c][j].load(std::memory_order_relaxed);
    for (int i = 0; i < kDisp; ++i) {
      float deepest = 0.f;
      for (int c = 0; c < kMaxCh; ++c) {
        float sum = 0.f;
        for (int j = work.firstBand[i]; j < work.endBand[i]; ++j)
          if (cut[c][j] > 0.f)
            sum += bellDb(work.warpedRatio[i][j], -cut[c][j], work.q[j]);
        deepest = std::max(deepest, -sum);
      }
      cutOut[i] = deepest;
    }
  }

private:
  // 2nd-order TPT state-variable filter; two in series with Butterworth Qs give a 24 dB/oct sidechain filter
  struct Svf {
    float a1 = 0, a2 = 0, a3 = 0, k = 1, ic1 = 0, ic2 = 0;
    void set(float g, float q) { k = 1.f / q; a1 = 1.f / (1.f + g * (g + k)); a2 = g * a1; a3 = g * a2; }
    float step(float x, float& lp) {
      const float v3 = x - ic2, v1 = a1 * ic1 + a2 * v3, v2 = ic2 + a2 * ic1 + a3 * v3;
      ic1 = 2.f * v1 - ic1; ic2 = 2.f * v2 - ic2;
      lp = v2; return x - k * v1 - v2;      // returns the high-pass output
    }
    void flush() { if (std::fabs(ic1) < 1.0e-20f) ic1 = 0.f; if (std::fabs(ic2) < 1.0e-20f) ic2 = 0.f; }
  };
  struct Bell { float a1 = 0, a2 = 0, a3 = 0, m1 = 0, gx = 1, ic1 = 0, ic2 = 0; bool on = false; };

  static float clean(float v) { return std::isfinite(v) ? v : 0.f; }
  // log2 / exp2 to ~1e-4 relative accuracy (0.001 dB), for the per-step level and coefficient maths
  static float fastLog2(float x) {
    uint32_t u; std::memcpy(&u, &x, 4);
    const float e = (float)((int)(u >> 23) - 127);
    u = (u & 0x007fffffu) | 0x3f800000u;
    float m; std::memcpy(&m, &u, 4);
    const float t = (m - 1.f) / (m + 1.f), t2 = t * t;
    return e + 2.88539008f * t * (1.f + t2 * (0.333333333f + t2 * 0.2f));
  }
  static float fastExp2(float x) {                 // x in about [-100, 100]
    const float fl = std::floor(x), f = x - fl;
    const float p = 1.f + f * (0.693147181f + f * (0.240226507f + f * (0.0555041087f + f * 0.00961812911f)));
    uint32_t u = (uint32_t)((int)fl + 127) << 23; float sc; std::memcpy(&sc, &u, 4);
    return p * sc;
  }
  static float clamp01(float v) { return std::min(1.f, std::max(0.f, v)); }
  static float smoothstep(float t) { t = clamp01(t); return t * t * (3.f - 2.f * t); }

  // frequency -> the bilinear-transform's warped axis; a bell centred on band j sees ratio warp(f) / bellG[j]
  float warp(float f) const { return (float)std::tan(kPi * (double)std::min(f, 0.499f * (float)fs) / fs); }

  // magnitude (dB) of a bell with gain gainDb at warped-frequency ratio w
  static float bellDb(float w, float gainDb, float q) {
    const float A = std::pow(10.f, gainDb / 40.f), k = 1.f / (q * A);
    const float d = 1.f - w * w;
    return 10.f * std::log10(((d * d) + (k * A * A * w) * (k * A * A * w)) / ((d * d) + (k * w) * (k * w)));
  }

  float scFilter(int c, float x) {
    float lp = 0.f;
    if (scHpOn) { x = scHp[c][0].step(x, lp); x = scHp[c][1].step(x, lp); }
    if (scLpOn) { scLp[c][0].step(x, lp); const float l1 = lp; scLp[c][1].step(l1, lp); x = lp; }
    return x;
  }
  void updateScFilter() {
    scHpOn = params.scLowHz > 20.5f;
    scLpOn = params.scHighHz < 19500.f;
    const float nyq = 0.45f * (float)fs;
    const float gh = (float)std::tan(kPi * std::min(params.scLowHz, nyq) / fs);
    const float gl = (float)std::tan(kPi * std::min(params.scHighHz, nyq) / fs);
    for (int c = 0; c < kMaxCh; ++c) {      // 4th-order Butterworth: Q = 0.5412, 1.3066
      scHp[c][0].set(gh, 0.54119610f); scHp[c][1].set(gh, 1.30656296f);
      scLp[c][0].set(gl, 0.54119610f); scLp[c][1].set(gl, 1.30656296f);
      if (!scHpOn) scHp[c][0].ic1 = scHp[c][0].ic2 = scHp[c][1].ic1 = scHp[c][1].ic2 = 0.f;
      if (!scLpOn) scLp[c][0].ic1 = scLp[c][0].ic2 = scLp[c][1].ic1 = scLp[c][1].ic2 = 0.f;
    }
  }

  void clearAnalysis() {
    for (auto& c : scHp) for (auto& f : c) f.ic1 = f.ic2 = 0.f;
    for (auto& c : scLp) for (auto& f : c) f.ic1 = f.ic2 = 0.f;
    std::memset(anaS, 0, sizeof anaS);
    std::memset(anaPow, 0, sizeof anaPow);
    clearClean();
    clearDetail(); detailActive=false;
  }
  void clearClean() {
    std::fill(cleanPeak,cleanPeak+kBands,0.f);
    std::fill(cleanHistory,cleanHistory+kBands,0.f);
    std::fill(cleanHold,cleanHold+kBands,0.f);
  }
  void clearDetail() {
    std::memset(detailS,0,sizeof detailS); std::memset(detailPow,0,sizeof detailPow); detailLinked=true;
  }
  void clearSmart() {
    clearClean();
    clearDetail(); detailActive=false;
    std::fill(keyHistory, keyHistory+kBands, 0.f);
    std::fill(componentHistory,componentHistory+kBands,0.f); componentPrimed=false;
    keyEnergy[0] = keyEnergy[1] = 0.f;
    std::memset(mainAnaS, 0, sizeof mainAnaS);
    std::memset(mainAnaPow, 0, sizeof mainAnaPow);
    mainLinked=true;
    onsetFast = onsetSlow = meterIn = meterOut = meterOnsetIn = meterOnsetOut = 0.f;
    prevIn[0] = prevIn[1] = prevOut[0] = prevOut[1] = 0.f;
  }
  // Each state field and coefficient table is a disjoint engine-owned array.
  // Express that contract to the optimizer instead of runtime alias checks
  // on every sample of the independent stereo analysis banks.
  static void analyseBankPortable(float x, int count,
                          float* __restrict s0, float* __restrict s1,
                          float* __restrict s2, float* __restrict s3,
                          float* __restrict pw, const float* __restrict ca1,
                          const float* __restrict ca2, const float* __restrict ca3,
                          const float* __restrict ck, const float* __restrict cp) {
    x += 1e-25f;
    for (int i = 0; i < count; ++i) {
      const float a1 = ca1[i], a2 = ca2[i], a3 = ca3[i];
      float v3 = x - s1[i], v1 = a1 * s0[i] + a2 * v3;
      float v2 = s1[i] + a2 * s0[i] + a3 * v3;
      s0[i] = 2.f * v1 - s0[i]; s1[i] = 2.f * v2 - s1[i];
      v3 = v1 * ck[i] - s3[i];
      v1 = a1 * s2[i] + a2 * v3;
      v2 = s3[i] + a2 * s2[i] + a3 * v3;
      s2[i] = 2.f * v1 - s2[i]; s3[i] = 2.f * v2 - s3[i];
      const float z = v1 * ck[i];
      pw[i] += (z*z - pw[i]) * cp[i] + 1e-30f;
    }
  }
#if defined(SKELL_WITH_AVX2_BANK)
  decltype(&analyseBankPortable) bankKernel = &analyseBankPortable;
#endif
  void analyseBank(float x,int count,float* s0,float* s1,float* s2,float* s3,
                   float* pw,const float* ca1,const float* ca2,const float* ca3,
                   const float* ck,const float* cp) {
#if defined(SKELL_WITH_AVX2_BANK)
    bankKernel(x,count,s0,s1,s2,s3,pw,ca1,ca2,ca3,ck,cp);
#else
    analyseBankPortable(x,count,s0,s1,s2,s3,pw,ca1,ca2,ca3,ck,cp);
#endif
  }
  void analyseMain(int ch, float x) {
    auto& s = mainAnaS[ch];
    analyseBank(x, nb, s[0], s[1], s[2], s[3], mainAnaPow[ch],
                anaA1, anaA2, anaA3, anaK, anaPowCoef);
  }
  void analyseDetail(float (&states)[4][kBands],float (&power)[kBands],float x) {
    analyseBank(x, nb, states[0], states[1], states[2], states[3], power,
                anaA1, anaA2, anaA3, anaK, activePowCoef);
  }
  float onsetStrength() const {
    return smoothstep((onsetFast - onsetSlow * 1.5f) / std::max(onsetFast, 1e-10f));
  }
  void updateMeters(float x0, float x1, float y0, float y1) {
    const float x[2] = {DetectorResponse::safeKey(x0), DetectorResponse::safeKey(x1)};
    const float y[2] = {DetectorResponse::safeKey(y0), DetectorResponse::safeKey(y1)};
    float pi = 0.f, po = 0.f, di = 0.f, dout = 0.f;
    for (int c = 0; c < 2; ++c) {
      pi += x[c]*x[c]; po += y[c]*y[c];
      const float dx = x[c] - prevIn[c], dy = y[c] - prevOut[c];
      di += dx*dx; dout += dy*dy;
      prevIn[c] = x[c]; prevOut[c] = y[c];
    }
    const float onset = onsetStrength();
    meterIn += (pi - meterIn) * meterCoef;
    meterOut += (po - meterOut) * meterCoef;
    meterOnsetIn += (di * onset - meterOnsetIn) * meterCoef;
    meterOnsetOut += (dout * onset - meterOnsetOut) * meterCoef;
  }
  void resetBells() { for (auto& c : bell) for (auto& b : c) { b.ic1 = b.ic2 = 0.f; } }

  void buildBand() {
    for (int i = 0; i < nb; ++i) {
      float wl = 1.f, wh = 1.f;
      if (params.lowHz > 20.01f)    wl = smoothstep((std::log2(fc[i] / params.lowHz) + 1.f / 6.f) * 3.f);
      if (params.highHz < 19999.f)  wh = 1.f - smoothstep((std::log2(fc[i] / params.highHz) + 1.f / 6.f) * 3.f);
      bandWeight[i] = wl * wh;
    }
    bandDirty = false;
  }

  // detector d: sidechain -> two cascaded unity-peak band-passes per band -> smoothed power
  void analyse(float x) {
    analyseBank(x, nb, anaS[0], anaS[1], anaS[2], anaS[3], anaPow,
                anaA1, anaA2, anaA3, anaK, activePowCoef);
  }

  static float stepBell(Bell& b, float x) {
    const float v3 = x - b.ic2;
    const float v1 = b.a2 * x + (b.a1 * b.ic1 - b.a2 * b.ic2);
    const float v2 = b.ic2 + b.a2 * b.ic1 + b.a3 * v3;
    const float nx = b.gx * x + b.m1 * (b.a1 * b.ic1 - b.a2 * b.ic2);
    b.ic1 = 2.f * v1 - b.ic1;
    b.ic2 = 2.f * v2 - b.ic2;
    return nx;
  }
  float runChain(int c, float x) {
    for (int j = 0; j < activeCount[c]; ++j)
      x = stepBell(bell[c][activeIndex[c][j]], x);
    return x;
  }
  // Interleave independent stereo chains without changing order within a channel.
  // The CPU can overlap the serial dependency chains even with unequal cuts.
  void runStereoChain(float& a, float& b) {
    const int paired = std::min(activeCount[0], activeCount[1]);
    int j = 0;
    for (; j < paired; ++j) {
      a = stepBell(bell[0][activeIndex[0][j]], a);
      b = stepBell(bell[1][activeIndex[1][j]], b);
    }
    for (int k = j; k < activeCount[0]; ++k)
      a = stepBell(bell[0][activeIndex[0][k]], a);
    for (int k = j; k < activeCount[1]; ++k)
      b = stepBell(bell[1][activeIndex[1][k]], b);
  }

  void updateTimeConstants() {
    attackCoef = std::exp(-stepSec / std::max(0.001f, params.attackMs * 0.001f));
    releaseCoef = std::exp(-stepSec / std::max(0.005f, params.releaseMs * 0.001f));
    const float synced=ProtectionCurve::syncedMs(params.releaseMs,params.hostBpm);
    tempoTarget=std::exp(-stepSec/std::max(.005f,synced*.001f));
    peakDecayCoef = std::exp(-stepSec / 2.0f);
  }
  void updateSpread() {
    const float h = params.smooth * 0.5f * (float)kBandsPerOct;
    spreadRadius = 0;
    for (int j = -kSpan; j <= kSpan; ++j) {
      const float w = clamp01(h - (float)std::abs(j) + 1.f);
      spreadWeight[j + kSpan] = w;
      if (w > 0.f) spreadRadius = std::max(spreadRadius, std::abs(j));
    }
    cacheSpreadSums();
  }

  void cacheSpreadSums() {
    for(int i=0;i<nb;++i) {
      float sum=0.f;
      spreadLo[i]=std::max(-spreadRadius,-i); spreadHi[i]=std::min(spreadRadius,nb-1-i);
      for(int j=spreadLo[i];j<=spreadHi[i];++j) sum+=spreadWeight[j+kSpan];
      spreadSum[i]=sum;
    }
  }

  // every `step` samples: levels -> depth -> envelope -> pan -> bell coefficients
  void updateControl(int nCh) {
    if (bandDirty) buildBand();
    for (auto& c : scHp) for (auto& f : c) f.flush();
    for (auto& c : scLp) for (auto& f : c) f.flush();
    const float aCoef = attackCoef, rCoef = releaseCoef, peakDecay = peakDecayCoef;
    const float oldSmart = smartBlend;
    smartBlend = params.smart > smartBlend ? std::min(params.smart, smartBlend + smartStep)
                                           : std::max(params.smart, smartBlend - smartStep);
    if (oldSmart > 0.f && smartBlend == 0.f) {
      clearSmart();
      for (int i = 0; i < kBands; ++i) {
        diagOverlap[i].store(0.f, std::memory_order_relaxed);
        diagProtection[i].store(0.f, std::memory_order_relaxed);
      }
    }
    // Smooth automation at the control cadence; Classic never uses these.
    const float tempoGoal=params.hostBpm>0.f?params.tempoRecovery:0.f;
    tempoBlend=tempoGoal>tempoBlend?std::min(tempoGoal,tempoBlend+smartStep):std::max(tempoGoal,tempoBlend-smartStep);
    tempoCurrent+=smartStep*(tempoTarget-tempoCurrent);
    bool brushActive=false;
    for(int j=0;j<ProtectionCurve::count;++j) {
      auto& b=brushBlend[static_cast<size_t>(j)];
      const float goal=params.protect[static_cast<size_t>(j)];
      b=goal>b?std::min(goal,b+smartStep):std::max(goal,b-smartStep);
      brushActive|=b>0.f;
    }
    const float oldClean=researchBlend[0];
    const float researchTarget[]={params.cleanKey,params.phaseProtect,params.stereoDetail};
    if(params.cleanKey>0.f||params.phaseProtect>0.f||params.stereoDetail>0.f||researchBlend[0]>0.f||researchBlend[1]>0.f||researchBlend[2]>0.f) for(int j=0;j<3;++j) {
      float& v=researchBlend[j]; const float g=researchTarget[j];
      v=g>v?std::min(g,v+smartStep):std::max(g,v-smartStep);
    }
    if(oldClean>0.f&&researchBlend[0]==0.f) clearClean();
    const float detailMix=detailActive?smartBlend*researchBlend[2]:0.f;
    phaseMix=smartBlend*researchBlend[1];
    if(phaseMix==0.f) phaseWetLimit=1.f;
    float detailedPower[kBands]; const float* powers=anaPow;
    const float* rightDetail=detailPow[detailLinked?0:1];
    if(detailMix>0.f) {
      for(int i=0;i<nb;++i) detailedPower[i]=anaPow[i]+detailMix*(.5f*(detailPow[0][i]+rightDetail[i])-anaPow[i]);
      powers=detailedPower;
    }
    const float* mainRight=mainAnaPow[mainLinked?0:1];
    float mainPeak = 0.f;
    if (smartBlend > 0.f) {
      for (int i = 0; i < nb; ++i) {
        const float m = mainAnaPow[0][i] + (nCh > 1 ? mainRight[i] : mainAnaPow[0][i]);
        mainPeak = std::max(mainPeak, m * density[i]);
      }
    }
    const float onset = smartBlend > 0.f ? onsetStrength() : 0.f;
    const float focusTarget[9] = {params.spectralFocus, params.vocalFocus, params.perceptualFocus, params.harmonicProtect, params.depthBudget, params.sonicTerritory, params.humanEar, params.componentProtect, params.foresight};
    bool advanced = false;
    for (int j = 0; j < 9; ++j) {
      float& f = focusBlend[j];
      f = focusTarget[j] > f ? std::min(focusTarget[j], f + smartStep)
                             : std::max(focusTarget[j], f - smartStep);
      advanced |= f > 0.f;
    }
    advanced = advanced && smartBlend > 0.f;
    // No per-band history work when component protection is disabled.
    const bool componentActive=params.refinedPerception&&smartBlend>0.f&&focusBlend[7]>0.f;
    if(!componentActive) componentPrimed=false;
    if(componentActive&&!componentPrimed) {
      for(int i=0;i<nb;++i) componentHistory[i]=mainAnaPow[0][i]+(nCh>1?mainRight[i]:mainAnaPow[0][i]);
      componentPrimed=true;
    }
    float highFraction = 0.f;
    if (advanced && focusBlend[1] > 0.f) {
      float highEnergy = 0.f, midEnergy = 0.f;
      for (int i = 0; i < nb; ++i) {
        if (fc[i] >= 4500.f) highEnergy += powers[i];
        else if (fc[i] >= 250.f) midEnergy += powers[i];
      }
      highFraction = highEnergy / std::max(highEnergy + midEnergy, 1e-18f);
    }
    const float vocalEnergyWeight=SpectralIntelligence::ramp((highFraction-.25f)/.55f);
    const float punch=params.punchProtect*onset*0.80f;
    const float timing=smartBlend*params.adaptiveRelease;
    float manualProtect[kBands] = {};
    if(brushActive&&smartBlend>0.f)
      for(int i=0;i<nb;++i)
        manualProtect[i]=smartBlend*ProtectionCurve::at(brushBlend,(static_cast<float>(i)+.5f)/static_cast<float>(kBandsPerOct));
    {
      float ps[kBands], curPeak = 0.f;
      for (int i = 0; i < nb; ++i) {
        float sum = 0.f;
        // Skip zero weights, retaining nonzero summation order.
        for (int j = spreadLo[i]; j <= spreadHi[i]; ++j) {
          const int q = i + j;
          const float w = spreadWeight[j + kSpan];
          sum += w * powers[q];
        }
        ps[i] = 2.f * sum / spreadSum[i];                 // unity-peak band-pass: sine power A^2/2 -> A^2
        curPeak = std::max(curPeak, ps[i] * density[i]);
      }
      peak = std::max(curPeak, peak * peakDecay);
      const float peakDb = 3.01029996f * fastLog2(std::max(peak, 1e-20f));
      const float blend = sensitivity.advance(params.levelSensitivity);
      // Faster power analysis is opt-in via Level Sensitivity and the existing
      // short attack range. Coefficients change only at the control cadence;
      // the per-sample bank keeps the same arithmetic and layout.
      const float nextBlend = DetectorResponse::fastBlend(blend, params.attackMs);
      if (nextBlend != detectorBlend) {
        detectorBlend = nextBlend;
        for (int i = 0; i < nb; ++i)
          activePowCoef[i] = DetectorResponse::coefficient(anaPowCoef[i], fastPowCoef[i], detectorBlend);
      }

      for (int i = 0; i < nb; ++i) {
        // Compare bands by power per Hz (the bands are constant-Q, so wide ones collect more of a broadband
        // signal): a flat key then asks for the same cut everywhere, like a per-bin FFT would.
        float legacy=0.f;
        // Safely far below the original -85 dB gate. Avoid two logarithms
        // when their product is guaranteed zero (no change at the knee).
        if(ps[i]>1e-12f) {
          const float dbDens = 3.01029996f * fastLog2(std::max(ps[i] * density[i], 1e-20f));
          const float db = 3.01029996f * fastLog2(std::max(ps[i], 1e-20f));
          const float rel = clamp01((dbDens - peakDb + kNoneDb) / (kNoneDb - kFullDb));
          const float gate = clamp01((db + 85.f) / 10.f);
          legacy = rel * gate;
        }
        // Keep the disabled path exactly the previous expression. Apply the new
        // independent knee before the existing attack/release and overlap solver.
        float t = blend > 0.f ? legacy * LevelSensitivity::scale(ps[i], blend) : legacy;
        float ac = aCoef, rc = rCoef;
        if (smartBlend > 0.f) {
          const float m = mainAnaPow[0][i] + (nCh > 1 ? mainRight[i] : mainAnaPow[0][i]);
          // Relative main occupancy plus absolute floor: absent material should
          // not trigger unnecessary cuts; a broadband bed remains eligible.
          const float occupancy = smoothstep((m * density[i]) / std::max(0.025f * mainPeak, 1e-10f));
          const float conflict = occupancy * legacy;
          const float low = lowProtect[i];
          const float bass = params.bassProtect * low * (1.f - 0.75f * conflict);
          const float keep = (1.f - punch) * (1.f - bass);
          float extra = 1.f;
          if (advanced) {
            using SI = SpectralIntelligence;
            const auto mainPower = [&](int b) {
              return mainAnaPow[0][b] + (nCh > 1 ? mainRight[b] : mainAnaPow[0][b]);
            };
            const float rawKey = 2.f*powers[i];
            if (focusBlend[0] > 0.f) extra *= SI::blend(focusBlend[0], SI::narrow(rawKey, ps[i]));
            if (focusBlend[1] > 0.f) extra *= SI::blend(focusBlend[1], 1.f-.65f*vocalHigh[i]*vocalEnergyWeight);
            if (focusBlend[2] > 0.f) extra *= SI::blend(focusBlend[2], perceptualWeight[i]);
            if (focusBlend[3] > 0.f) {
              const float neighborPower=.5f*(mainPower(std::max(0,i-2))+mainPower(std::min(nb-1,i+2)));
              extra *= SI::blend(focusBlend[3], SI::harmonic(m, neighborPower, conflict));
            }
            if (focusBlend[4] > 0.f) extra *= SI::blend(focusBlend[4], SI::budget(m, rawKey));
          }
          if (focusBlend[6] > 0.f) {
            // Local auditory excitation neighborhood. Cap the radius to
            // bound work at every sample rate; no FFT or additional delay.
            if (params.refinedPerception) {
              float neighborKey=0.f,neighborMain=0.f;
              for (int j=earLo[i];j<=earHi[i];++j) {
                const int index=j-i+8;
                neighborKey += maskOut[i][index]*2.f*powers[j];
                neighborMain += maskIn[i][index]*(mainAnaPow[0][j]+(nCh>1?mainRight[j]:mainAnaPow[0][j]));
              }
              extra *= SpectralIntelligence::blend(focusBlend[6],MixIntelligence::maskingNeed(m,2.f*powers[i],neighborMain/maskInSum[i],neighborKey/maskOutSum[i]));
            } else {
              float neighbors=0.f;
              for (int j=earLo[i];j<=earHi[i];++j) {
                const float wEar=earWeight[i][j-i+8];
                if(wEar>0.f) neighbors += wEar*2.f*powers[j];
              }
              const float rawKey=2.f*powers[i];
              extra *= SpectralIntelligence::blend(focusBlend[6],MixIntelligence::auditoryNeed(m,rawKey,neighbors/earSum[i]));
            }
          }
          if (componentActive) {
            const int lo=std::max(0,i-4),hi=std::min(nb-1,i+4);
            const float neighbor=.5f*(mainAnaPow[0][lo]+(nCh>1?mainRight[lo]:mainAnaPow[0][lo])+mainAnaPow[0][hi]+(nCh>1?mainRight[hi]:mainAnaPow[0][hi]));
            const float localRise=MixIntelligence::rising(m,componentHistory[i]);
            componentHistory[i]+=componentCoef*(m-componentHistory[i]);
            if(componentHistory[i]<1e-20f) componentHistory[i]=0.f;
            const float prominence=MixIntelligence::ramp((m/std::max(neighbor,1e-18f)-1.2f)/3.8f);
            const float localHit=onset*localRise*occupancy;
            extra *= SpectralIntelligence::blend(focusBlend[7],MixIntelligence::componentNeed(fc[i],localHit,prominence,conflict));
          } else if (focusBlend[7]>0.f)
            extra *= SpectralIntelligence::blend(focusBlend[7],MixIntelligence::component(fc[i],onset,conflict));
          if (focusBlend[8] > 0.f) {
            const float current=2.f*powers[i];
            const float trend=MixIntelligence::rising(current,keyHistory[i]);
            ac=MixIntelligence::attack(ac,trend,smartBlend*focusBlend[8]);
          }
          // Always track while Smart is active to avoid a cold history on automation.
          keyHistory[i] += trendCoef*(2.f*powers[i]-keyHistory[i]);
          if (keyHistory[i]<1e-20f) keyHistory[i]=0.f;
          // Suppress quiet tails only; no unused peak tracking in the legacy path.
          if(researchBlend[0]>0.f) {
            cleanPeak[i]=std::max(ps[i],cleanPeak[i]*cleanPeakDecay);
            if(cleanPeak[i]<1e-20f)cleanPeak[i]=0.f;
            // Compare the same spread-power domain against its own causal
            // history, not a mono raw band from a different detector.
            const float trend=MixIntelligence::rising(ps[i],cleanHistory[i]);
            cleanHold[i]=KeyIntelligence::phraseHold(cleanHold[i],ps[i],cleanHistory[i],cleanPeak[i],trend,cleanHoldDecay);
            cleanHistory[i]+=cleanHistoryCoef*(ps[i]-cleanHistory[i]);
            if(cleanHistory[i]<1e-20f) cleanHistory[i]=0.f;
            extra*=SpectralIntelligence::blend(researchBlend[0],KeyIntelligence::confidence(ps[i],cleanPeak[i],std::max(trend,cleanHold[i])));
          }
          const float factor = occupancy * keep * extra;
          t *= 1.f + smartBlend * (factor - 1.f);
          // More rapid recovery when the key fades or an instrumental onset
          // needs protection; bass recovers less aggressively than upper bands.
          if (tempoBlend>0.f) rc+=(tempoCurrent-rc)*tempoBlend*smartBlend;
          const float recovery = timing * (1.f - legacy) * (0.35f + 0.65f * (1.f - low));
          rc += (rc*rc*rc - rc) * std::max(recovery, smartBlend * punch);
          ac += (1.f - ac) * timing * low * 0.35f;
          diagOverlap[i].store(conflict, std::memory_order_relaxed);
          const float automaticProtection=smartBlend*(1.f-keep*extra);
          const float manualProtection=manualProtect[i];
          diagProtection[i].store(manualProtection>0.f?1.f-(1.f-automaticProtection)*(1.f-manualProtection):automaticProtection,std::memory_order_relaxed);
        }
        if (!params.freeze) {
          float& e = env[i];
          const float cf = t > e ? ac : rc;
          e = t + (e - t) * cf;
          if (e < 1.0e-4f && t < 1.0e-4f) e = 0.f;
        }
      }
    }

    // pan: 0 = both sides, towards an edge = only that side (L/R or M/S)
    float w[2] = { params.pan > 0.f ? 1.f - params.pan : 1.f, params.pan < 0.f ? 1.f + params.pan : 1.f };
    if (nCh == 1) w[0] = 1.f;
    anyActive = false;
    for (int c = 0; c < nCh; ++c) activeCount[c] = 0;
    for (int c = nCh; c < kMaxCh; ++c) std::fill(applied[c], applied[c] + kBands, 0.f);
    // solve for the per-band cuts whose overlapped sum gives the requested depth: a few damped gradient steps on the
    // least-squares error at band centres and mid-points, never boosting
    // padded by kReach zeros each side so the kernel loops have fixed trip counts and no bounds tests
    float req[kBands + 1] = {}, pad[kBands + 2 * kReach] = {};
    float* const cut0 = pad + kReach;
    bool needsSolve = false;
    for (int i = 0; i < nb; ++i) {
      req[i] = params.amount * kMaxCutDb * env[i] * bandWeight[i];
      // Manual protection is independent of the dynamic release envelope.
      // The brush's own 50ms ramp protects painted bands even with a long release.
      if(brushActive&&smartBlend>0.f)
        req[i]*=1.f-manualProtect[i];
      // A nonzero warm start must decay through the original solver.
      needsSolve |= req[i] != 0.f || solved[i] != 0.f;
    }
    req[nb] = req[nb - 1];                          // the last band has no mid-point above it: mid-point target = its own
    std::copy(solved, solved + nb, cut0);           // warm start: the previous control step's solution
    for (int it = 0; needsSolve && it < 2; ++it) {
      float totalC[kBands]={},totalM[kBands]={};
      for(int k=0;k<2*kReach+1;++k) {
        const float* cp=pad+k;
        for(int i=0;i<nb;++i) {
          totalC[i]+=forwardC[k][i]*cp[i];
          totalM[i]+=forwardM[k][i]*cp[i];
        }
      }
      float errorCPad[kBands+2*kReach]={},errorMPad[kBands+2*kReach]={};
      float* ec=errorCPad+kReach;float* em=errorMPad+kReach;
      for(int i=0;i<nb;++i) {
        ec[i]=req[i]-totalC[i];
        em[i]=i<nb-1?0.5f*(req[i]+req[i+1])-totalM[i]:0.f;
      }
      float acc[kBands]={};
      for(int k=2*kReach;k>=0;--k) {
        const float* epc=errorCPad+2*kReach-k;
        const float* epm=errorMPad+2*kReach-k;
        for(int i=0;i<nb;++i)
          acc[i]+=gradientC[k][i]*epc[i]+gradientM[k][i]*epm[i];
      }
      for(int j=0;j<nb;++j) cut0[j]=std::min(2.f*kMaxCutDb,std::max(0.f,cut0[j]+lsStep*acc[j]));
    }
    std::copy(cut0, cut0 + nb, solved);
    for (int i = 0; i < nb; ++i) {
      for (int c = 0; c < nCh; ++c) {
        Bell& b = bell[c][i];
        if (std::fabs(b.ic1) < 1.0e-20f) b.ic1 = 0.f;          // flush decaying state before it goes denormal
        if (std::fabs(b.ic2) < 1.0e-20f) b.ic2 = 0.f;
        float cut = cut0[i] * w[c];
        if (nCh==2 && !msApplied && smartBlend>0.f && focusBlend[5]>0.f &&
            lastKeyChannels==2 && keyEnergy[0]+keyEnergy[1]>1e-10f) {
          const float local=MixIntelligence::territory(mainAnaPow[0][i],mainRight[i],keyEnergy[0],keyEnergy[1],c);
          cut *= SpectralIntelligence::blend(smartBlend*focusBlend[5],local);
        }
        if(detailMix>0.f&&detailPow[0][i]+rightDetail[i]>1e-10f) {
          // Detailed key positions replace broadband evidence progressively.
          const float local=MixIntelligence::territory(mainAnaPow[0][i],mainRight[i],detailPow[0][i],rightDetail[i],c);
          // Existing broad territory above is bypassed proportionally, so the
          // two spatial reductions are not multiplied at full detail.
          cut=cut+(cut0[i]*w[c]*local-cut)*detailMix;
        }
        const bool sameCut=b.on&&cut==applied[c][i];
        applied[c][i] = cut < 0.003f ? 0.f : cut;
        if (cut < 0.003f) { if (b.on) { b.on = false; b.ic1 = b.ic2 = 0.f; } continue; }
        if (sameCut) {
          // Coefficients depend only on the prepared geometry and this cut.
          // Freeze and settled bands need no redundant recalculation.
        } else if (c == 1 && cut == applied[0][i]) {
          // Copy identical coefficients, never the independent filter state.
          const Bell& left = bell[0][i];
          b.a1 = left.a1; b.a2 = left.a2; b.a3 = left.a3;
          b.m1 = left.m1; b.gx = left.gx;
        } else {
          const float A = fastExp2(-cut * 0.08304820f);          // 10^(-cut/40)
          const float k = 1.f / (bellQ[i] * A), g = bellG[i];
          b.a1 = 1.f / (1.f + g * (g + k));
          b.a2 = g * b.a1; b.a3 = g * b.a2;
          b.m1 = k * (A * A - 1.f);
          b.gx = 1.f + b.m1 * b.a2;
        }
        b.on = true; anyActive = true;
        activeIndex[c][activeCount[c]++] = i;
      }
    }
  }

  // Audio-thread work is bounded: two lock-free sample stores and one position
  // publication per sample; the cut gain snapshot is copied every 2048 samples.
  void feedDisplay(float track, float side) {
    dispTrack[(size_t)dispPos].store(track, std::memory_order_relaxed);
    dispSc[(size_t)dispPos].store(side, std::memory_order_relaxed);
    dispPos = (dispPos + 1) & (kDispN - 1);
    if (++dispCount >= kDispN / 2) {
      dispCount = 0;
      diagInput.store(meterIn, std::memory_order_relaxed);
      diagOutput.store(meterOut, std::memory_order_relaxed);
      diagOnsetIn.store(meterOnsetIn, std::memory_order_relaxed);
      diagOnsetOut.store(meterOnsetOut, std::memory_order_relaxed);
      // Estimate the residual conflict at band centers from the existing
      // response kernel and actual applied cuts. Equal weighting per log band.
      // Do this only at the display cadence; no FFT or allocations in audio.
      float conflictBefore = 0.f, conflictAfter = 0.f;
      if (smartBlend > 0.f) {
        for (int i = 0; i < nb; ++i) {
          const float overlap = diagOverlap[i].load(std::memory_order_relaxed);
          float cutL = 0.f, cutR = 0.f;
          for (int k = -kReach; k <= kReach; ++k) {
            const int j = i+k;
            if (j < 0 || j >= nb) continue;
            cutL += kernC[i][k+kReach]*applied[0][j];
            cutR += kernC[i][k+kReach]*applied[1][j];
          }
          const float gainL = fastExp2(-std::max(0.f,cutL)*.33219281f);
          const float gainR = fastExp2(-std::max(0.f,cutR)*.33219281f);
          // In mono use the first channel; in stereo average the two
          // power gains. Respect the actual power fade.
          const float gain = lastMainChannels == 1 ? gainL : .5f*(gainL+gainR);
          conflictBefore += overlap;
          conflictAfter += overlap*(1.f-mix*(1.f-gain));
        }
      }
      diagConflictBefore.store(conflictBefore, std::memory_order_relaxed);
      diagConflictAfter.store(conflictAfter, std::memory_order_relaxed);
      for (int c = 0; c < kMaxCh; ++c)
        for (int j = 0; j < kBands; ++j)
          dispApplied[c][j].store(applied[c][j], std::memory_order_relaxed);
    }
    displayPublishedPos.store(dispPos, std::memory_order_release);
  }

  // Per-thread scratch, allocated/refreshed by GUI caller; never the DSP path.
  struct DisplayWorkspace {
    double fs = 0.0;
    FFT fft;
    std::vector<float> win, re, im;
    float fc[kBands] = {}, g[kBands] = {}, q[kBands] = {};
    int lo[kDisp] = {}, hi[kDisp] = {}, nb = 0;
    int firstBand[kDisp] = {}, endBand[kDisp] = {};
    float warpedRatio[kDisp][kBands] = {};
    void prepare(double rate) {
      fft.init(kDispN);
      win.resize(kDispN); re.assign(kDispN, 0.f); im.assign(kDispN, 0.f);
      for (int n = 0; n < kDispN; ++n)
        win[(size_t)n] = 0.5f - 0.5f * (float)std::cos(2.0 * kPi * n / kDispN);
      nb = 0;
      for (int i = 0; i < kBands; ++i) {
        fc[i] = 20.f * std::exp2(((float)i + 0.5f) / (float)kBandsPerOct);
        if (fc[i] >= 0.45f * (float)rate) continue;
        nb = i + 1;
        g[i] = (float)std::tan(kPi * fc[i] / rate);
        const float width = fc[i] * (std::exp2(0.5f / (float)kBandsPerOct)
                                            - std::exp2(-0.5f / (float)kBandsPerOct));
        q[i] = std::min(kBellQ, g[i] / ((float)kPi / (float)rate * (1.f + g[i]*g[i]) * width));
      }
      const double binHz = rate / kDispN;
      for (int i = 0; i < kDisp; ++i) {
        const double t = (double)i / (kDisp - 1), dt = 1.0 / (kDisp - 1);
        const auto freq = [](double x) { return 20.0 * std::pow(1000.0, x); };
        int bottom = (int)std::floor(freq(t - .5 * dt) / binHz);
        int top = (int)std::ceil(freq(t + .5 * dt) / binHz);
        lo[i] = std::min(std::max(bottom, 1), kDispN / 2);
        hi[i] = std::min(std::max(top, lo[i]), kDispN / 2);
        // Same display response geometry, calculated only on sample-rate change.
        const float f = 20.f * std::pow(1000.f, (float)i / (float)(kDisp - 1));
        const float wf = (float)std::tan(kPi * (double)std::min(f, 0.499f * (float)rate) / rate);
        firstBand[i] = nb; endBand[i] = nb;
        for (int j = 0; j < nb; ++j) {
          if (std::fabs(std::log2(f / fc[j])) >= 1.5f) continue;
          firstBand[i] = std::min(firstBand[i], j);
          endBand[i] = j + 1;
          warpedRatio[i][j] = wf / g[j];
        }
      }
      fs = rate;
    }
  };

  double fs = 48000.0;
  SpacerParams params;
  LevelSensitivity sensitivity;
  float smartBlend = 0.f, smartStep = 0.f, deltaMix = 0.f;
  float focusBlend[9] = {}, keyHistory[kBands] = {}, keyEnergy[2] = {}, trendCoef=0.f;
  float researchBlend[3]={},cleanPeak[kBands]={},cleanPeakDecay=0.f,phaseMix=0.f;
  float cleanHistory[kBands]={},cleanHold[kBands]={},cleanHistoryCoef=0.f,cleanHoldDecay=0.f;
  bool detailActive=false,detailLinked=true,mainLinked=true;
  float detailS[2][4][kBands]={}, detailPow[2][kBands]={};
  ProtectionCurve::Nodes brushBlend{};
  float tempoBlend=0.f, tempoCurrent=0.f, tempoTarget=0.f;
  int lastKeyChannels=0;
  int lastMainChannels = 0;
  std::atomic<float> diagConflictBefore{0.f}, diagConflictAfter{0.f};
  float onsetFastCoef = 0.f, onsetSlowCoef = 0.f, meterCoef = 0.f;
  float onsetFast = 0.f, onsetSlow = 0.f;
  float mainAnaS[kMaxCh][4][kBands] = {}, mainAnaPow[kMaxCh][kBands] = {};
  float meterIn = 0.f, meterOut = 0.f, meterOnsetIn = 0.f, meterOnsetOut = 0.f;
  float prevIn[2] = {}, prevOut[2] = {};
  std::atomic<float> diagOverlap[kBands], diagProtection[kBands];
  std::atomic<float> diagInput{0.f}, diagOutput{0.f}, diagOnsetIn{0.f}, diagOnsetOut{0.f};
  int nb = kBands, step = 16, stepCount = 0;
  float stepSec = 0.f, mix = 0.f, mixStep = 0.002f, peak = 0.f;
  float guardPk = 0.f, guardGain = 1.f, guardDecay = 0.99f, guardRelease = 0.01f;
  float phaseWetLimit=1.f,phaseRecover=0.f;
  float phaseMidEnergy = 0.f, phaseSideEnergy = 0.f, phaseSideBlend = 0.f;
  float phaseEnergyCoef = 0.001f, phaseBlendCoef = 0.001f;
  bool msApplied = false, bandDirty = true, anyActive = false, hadSc = false;
  float fc[kBands] = {}, bandWeight[kBands] = {}, bellG[kBands] = {};
  float lowProtect[kBands]={},perceptualWeight[kBands]={},vocalHigh[kBands]={};
  float componentHistory[kBands]={},componentCoef=0.f;
  bool componentPrimed=false;
  float earWeight[kBands][17] = {}, earSum[kBands] = {};
  float maskIn[kBands][17]={}, maskOut[kBands][17]={}, maskInSum[kBands]={},maskOutSum[kBands]={};
  int earLo[kBands] = {}, earHi[kBands] = {};
  float forwardC[2*kReach+1][kBands]={}, forwardM[2*kReach+1][kBands]={};
  float gradientC[2*kReach+1][kBands]={}, gradientM[2*kReach+1][kBands]={};
  float kernC[kBands][2 * kReach + 1] = {}, kernM[kBands][2 * kReach + 1] = {}, solved[kBands] = {}, lsStep = 0.f;
  float density[kBands] = {}, bellQ[kBands] = {}, anaK[kBands] = {}, anaA1[kBands] = {}, anaA2[kBands] = {}, anaA3[kBands] = {}, anaPowCoef[kBands] = {};
  float fastPowCoef[kBands] = {}, activePowCoef[kBands] = {}, detectorBlend = 0.f;
  float anaS[4][kBands] = {}, anaPow[kBands] = {};
  float env[kBands] = {}, applied[kMaxCh][kBands] = {};   // applied: the cut (dB) each bell really makes
  Bell bell[kMaxCh][kBands];
  int activeIndex[kMaxCh][kBands] = {}, activeCount[kMaxCh] = {};
  float attackCoef = 0.f, releaseCoef = 0.f, peakDecayCoef = 0.f;
  float spreadWeight[2 * kSpan + 1] = {}, spreadSum[kBands]={};
  int spreadRadius = 0, spreadLo[kBands]={}, spreadHi[kBands]={};
  Svf scHp[kMaxCh][2], scLp[kMaxCh][2];
  bool scHpOn = false, scLpOn = false;

  std::atomic<float> dispTrack[kDispN], dispSc[kDispN];
  std::atomic<float> dispApplied[kMaxCh][kBands];
  std::atomic<int> displayPublishedPos { 0 };
  std::atomic<double> displayRate { 48000.0 };
  int dispPos = 0, dispCount = 0;
};

} // namespace skell
