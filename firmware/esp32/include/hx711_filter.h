#pragma once

#include <Arduino.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include "HX711.h"

// ==========================================
// PARÂMETROS DE FILTRAGEM E TARA ROBUSTA DO HX711
// ==========================================
constexpr long HX711_SATURATION_LIMIT = 8380000L;      // Limite útil do ADC 24 bits (±8.388.608)
constexpr int HX711_MEDIAN_WINDOW = 5;                 // Mediana deslizante (rejeita até 2 picos seguidos)
constexpr float KALMAN_R = 0.25f;                      // Variância estimada do ruído de medição (kg²)
constexpr float KALMAN_Q_STEADY = 0.02f;               // Variância de processo em repouso/regime permanente
constexpr float KALMAN_Q_DYNAMIC = 1.50f;              // Variância de processo em rampa rápida (rastreio de pico)
constexpr float KALMAN_DYNAMIC_THRESHOLD_KG = 1.20f;   // Inovação pós-mediana (kg) que ativa modo dinâmico
constexpr float KALMAN_INITIAL_P = 0.10f;              // Covariância inicial do erro após reset
constexpr float FORCE_DEADZONE_KG = 0.25f;             // Zona morta em repouso (kg)
constexpr int TARE_DISCARD_SAMPLES = 2;                // Descarte inicial para expurgar registrador "stale"
constexpr int TARE_BOOT_SAMPLES = 15;                  // Amostras para tara inicial no boot
constexpr int TARE_MEASURE_SAMPLES = 11;               // Amostras para tara no início de cada medição
constexpr unsigned long HX711_READY_TIMEOUT_MS = 1500UL;

// Rejeita leituras corrompidas típicas de falha de barramento (-1 / 0xFFFFFF) ou saturação (±8.38M)
inline bool isValidHx711Raw(long raw) {
  if (raw == -1L) {
    return false;
  }
  if (labs(raw) >= HX711_SATURATION_LIMIT) {
    return false;
  }
  return true;
}

inline void sortLongArray(long* arr, int n) {
  for (int i = 1; i < n; ++i) {
    long key = arr[i];
    int j = i - 1;
    while (j >= 0 && arr[j] > key) {
      arr[j + 1] = arr[j];
      --j;
    }
    arr[j + 1] = key;
  }
}

inline long computeMedianLong(const long* samples, int count) {
  if (count <= 0) {
    return 0L;
  }
  constexpr int MAX_BUF = 64;
  if (count > MAX_BUF) {
    count = MAX_BUF;
  }
  long sorted[MAX_BUF];
  for (int i = 0; i < count; ++i) {
    sorted[i] = samples[i];
  }
  sortLongArray(sorted, count);

  int mid = count / 2;
  if ((count % 2) == 1) {
    return sorted[mid];
  }
  int64_t avgMid = (static_cast<int64_t>(sorted[mid - 1]) + static_cast<int64_t>(sorted[mid])) / 2;
  return static_cast<long>(avgMid);
}

// Média aparada (descarta extremos inferiores e superiores após ordenação)
inline double computeTrimmedMean(const long* samples, int count, int trimEachSide) {
  if (count <= 0) {
    return 0.0;
  }
  constexpr int MAX_BUF = 64;
  if (count > MAX_BUF) {
    count = MAX_BUF;
  }
  long sorted[MAX_BUF];
  for (int i = 0; i < count; ++i) {
    sorted[i] = samples[i];
  }
  sortLongArray(sorted, count);

  if (trimEachSide < 0) {
    trimEachSide = 0;
  }
  while (trimEachSide * 2 >= count && trimEachSide > 0) {
    --trimEachSide;
  }

  int startIdx = trimEachSide;
  int endIdx = count - trimEachSide; // exclusivo
  int64_t sum = 0;
  for (int i = startIdx; i < endIdx; ++i) {
    sum += sorted[i];
  }
  return static_cast<double>(sum) / static_cast<double>(endIdx - startIdx);
}

// Tara robusta sem travamento:
// 1) Expurga TARE_DISCARD_SAMPLES leituras iniciais (remove eventual valor "stale" retido no HX711).
// 2) Coleta amostras válidas com timeout e calcula média aparada (imune a picos).
inline bool robustTareHx711(
    HX711& scale,
    int targetSamples = TARE_MEASURE_SAMPLES,
    unsigned long timeoutMs = HX711_READY_TIMEOUT_MS,
    long* outOffset = nullptr) {
  constexpr int MAX_BUF = 64;
  if (targetSamples < 1) targetSamples = 1;
  if (targetSamples > MAX_BUF) targetSamples = MAX_BUF;

  // Descarta leituras iniciais para esvaziar o registrador interno do HX711 e acomodar o ADC
  for (int d = 0; d < TARE_DISCARD_SAMPLES; ++d) {
    if (!scale.wait_ready_timeout(timeoutMs, 5)) {
      return false;
    }
    (void)scale.read();
  }

  long samples[MAX_BUF];
  int validCount = 0;
  const int maxAttempts = targetSamples + 6;

  for (int attempt = 0; attempt < maxAttempts && validCount < targetSamples; ++attempt) {
    if (!scale.wait_ready_timeout(timeoutMs, 5)) {
      break;
    }
    long raw = scale.read();
    if (isValidHx711Raw(raw)) {
      samples[validCount++] = raw;
    }
  }

  const int minRequired = (targetSamples >= 3) ? 3 : targetSamples;
  if (validCount < minRequired) {
    return false;
  }

  // Detecta pino DT preso em 0 fixo (todas as leituras exatamente 0)
  bool allZero = true;
  for (int i = 0; i < validCount; ++i) {
    if (samples[i] != 0L) {
      allZero = false;
      break;
    }
  }
  if (allZero) {
    return false;
  }

  int trim = validCount / 4; // descarta 25% menores e 25% maiores
  double trimmed = computeTrimmedMean(samples, validCount, trim);
  long offset = static_cast<long>(llround(trimmed));
  scale.set_offset(offset);
  if (outOffset != nullptr) {
    *outOffset = offset;
  }
  return true;
}

// Pipeline em tempo real:
//   leitura bruta -> rejeição de falhas -> mediana deslizante (5) -> Kalman 1D adaptativo -> corte >= 0 / zona morta
class Hx711ForceFilter {
 public:
  Hx711ForceFilter() {
    reset(0L);
  }

  // Pré-preenche a janela da mediana com a linha de base da tara para bloquear picos nas primeiras amostras
  void reset(long baselineRaw) {
    for (int i = 0; i < HX711_MEDIAN_WINDOW; ++i) {
      rawRing_[i] = baselineRaw;
    }
    ringCount_ = HX711_MEDIAN_WINDOW;
    ringIndex_ = 0;
    kalmanKg_ = 0.0f;
    kalmanP_ = KALMAN_INITIAL_P;
    lastMedianKg_ = 0.0f;
    lastSignedKg_ = 0.0f;
    lastOutputKg_ = 0.0f;
    validCount_ = 0;
    rejectedCount_ = 0;
  }

  bool pushRaw(long raw, long offset, float scaleFactor, float& outForceKg) {
    if (!isValidHx711Raw(raw) || scaleFactor == 0.0f || !isfinite(scaleFactor)) {
      ++rejectedCount_;
      return false;
    }

    rawRing_[ringIndex_] = raw;
    ringIndex_ = (ringIndex_ + 1) % HX711_MEDIAN_WINDOW;
    if (ringCount_ < HX711_MEDIAN_WINDOW) {
      ++ringCount_;
    }
    ++validCount_;

    long medianRaw = computeMedianLong(rawRing_, ringCount_);
    float medianKg = static_cast<float>(
        static_cast<double>(medianRaw - offset) / static_cast<double>(scaleFactor));
    lastMedianKg_ = medianKg;

    // Filtro de Kalman 1D adaptativo pós-mediana:
    // - Inovação pequena (parado/pico estável): Q baixo -> forte suavização do ruído residual
    // - Inovação grande já confirmada pela mediana (rampa real de preensão): Q alto -> rastreio rápido
    float innovation = fabsf(medianKg - kalmanKg_);
    float q = (innovation > KALMAN_DYNAMIC_THRESHOLD_KG) ? KALMAN_Q_DYNAMIC : KALMAN_Q_STEADY;
    kalmanP_ += q;
    float k = kalmanP_ / (kalmanP_ + KALMAN_R);
    kalmanKg_ += k * (medianKg - kalmanKg_);
    kalmanP_ *= (1.0f - k);

    lastSignedKg_ = kalmanKg_;

    // Sem fabs(): como CALIBRATION_FACTOR preserva o sinal da célula, desvios/rebotes negativos são cortados em 0
    float force = (kalmanKg_ > 0.0f) ? kalmanKg_ : 0.0f;
    if (force < FORCE_DEADZONE_KG) {
      force = 0.0f;
    }

    lastOutputKg_ = force;
    outForceKg = force;
    return true;
  }

  float lastMedianKg() const { return lastMedianKg_; }
  float lastSignedKg() const { return lastSignedKg_; }
  float lastOutputKg() const { return lastOutputKg_; }
  uint32_t validCount() const { return validCount_; }
  uint32_t rejectedCount() const { return rejectedCount_; }

 private:
  long rawRing_[HX711_MEDIAN_WINDOW];
  int ringCount_ = 0;
  int ringIndex_ = 0;
  float kalmanKg_ = 0.0f;
  float kalmanP_ = KALMAN_INITIAL_P;
  float lastMedianKg_ = 0.0f;
  float lastSignedKg_ = 0.0f;
  float lastOutputKg_ = 0.0f;
  uint32_t validCount_ = 0;
  uint32_t rejectedCount_ = 0;
};
