#include <Arduino.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "HX711.h"

// Declarações antecipadas para o gerador automático de protótipos da Arduino IDE (.ino)
struct SampleStats;
struct CalibrationResult;

#if __has_include("hx711_config.h")
#include "hx711_config.h"
#else
// Mesmos pinos e ganho definidos em firmware/esp32/include/hx711_config.h e src/main.cpp
constexpr int HX711_DOUT = 15;
constexpr int HX711_SCK = 16;
constexpr uint8_t HX711_GAIN = 128;
#endif

#if __has_include("hx711_filter.h")
#include "hx711_filter.h"
#else
// Fallback autônomo idêntico a firmware/esp32/include/hx711_filter.h (para uso direto na Arduino IDE)
constexpr long HX711_SATURATION_LIMIT = 8380000L;
constexpr int HX711_MEDIAN_WINDOW = 5;
constexpr float KALMAN_R = 0.25f;
constexpr float KALMAN_Q_STEADY = 0.02f;
constexpr float KALMAN_Q_DYNAMIC = 1.50f;
constexpr float KALMAN_DYNAMIC_THRESHOLD_KG = 1.20f;
constexpr float KALMAN_INITIAL_P = 0.10f;
constexpr float FORCE_DEADZONE_KG = 0.25f;
constexpr int TARE_DISCARD_SAMPLES = 2;
constexpr int TARE_BOOT_SAMPLES = 15;
constexpr int TARE_MEASURE_SAMPLES = 11;
constexpr unsigned long HX711_READY_TIMEOUT_MS = 1500UL;

inline bool isValidHx711Raw(long raw) {
  if (raw == -1L) return false;
  if (labs(raw) >= HX711_SATURATION_LIMIT) return false;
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
  if (count <= 0) return 0L;
  constexpr int MAX_BUF = 64;
  if (count > MAX_BUF) count = MAX_BUF;
  long sorted[MAX_BUF];
  for (int i = 0; i < count; ++i) sorted[i] = samples[i];
  sortLongArray(sorted, count);
  int mid = count / 2;
  if ((count % 2) == 1) return sorted[mid];
  return static_cast<long>(
      (static_cast<int64_t>(sorted[mid - 1]) + static_cast<int64_t>(sorted[mid])) / 2);
}

inline double computeTrimmedMean(const long* samples, int count, int trimEachSide) {
  if (count <= 0) return 0.0;
  constexpr int MAX_BUF = 64;
  if (count > MAX_BUF) count = MAX_BUF;
  long sorted[MAX_BUF];
  for (int i = 0; i < count; ++i) sorted[i] = samples[i];
  sortLongArray(sorted, count);
  if (trimEachSide < 0) trimEachSide = 0;
  while (trimEachSide * 2 >= count && trimEachSide > 0) --trimEachSide;
  int64_t sum = 0;
  for (int i = trimEachSide; i < count - trimEachSide; ++i) sum += sorted[i];
  return static_cast<double>(sum) / static_cast<double>(count - 2 * trimEachSide);
}

inline bool robustTareHx711(
    HX711& scale,
    int targetSamples = TARE_MEASURE_SAMPLES,
    unsigned long timeoutMs = HX711_READY_TIMEOUT_MS,
    long* outOffset = nullptr) {
  constexpr int MAX_BUF = 64;
  if (targetSamples < 1) targetSamples = 1;
  if (targetSamples > MAX_BUF) targetSamples = MAX_BUF;
  for (int d = 0; d < TARE_DISCARD_SAMPLES; ++d) {
    if (!scale.wait_ready_timeout(timeoutMs, 5)) return false;
    (void)scale.read();
  }
  long samples[MAX_BUF];
  int validCount = 0;
  for (int attempt = 0; attempt < targetSamples + 6 && validCount < targetSamples; ++attempt) {
    if (!scale.wait_ready_timeout(timeoutMs, 5)) break;
    long raw = scale.read();
    if (isValidHx711Raw(raw)) samples[validCount++] = raw;
  }
  const int minRequired = (targetSamples >= 3) ? 3 : targetSamples;
  if (validCount < minRequired) return false;
  bool allZero = true;
  for (int i = 0; i < validCount; ++i) {
    if (samples[i] != 0L) { allZero = false; break; }
  }
  if (allZero) return false;
  long offset = static_cast<long>(llround(computeTrimmedMean(samples, validCount, validCount / 4)));
  scale.set_offset(offset);
  if (outOffset != nullptr) *outOffset = offset;
  return true;
}

class Hx711ForceFilter {
 public:
  Hx711ForceFilter() { reset(0L); }
  void reset(long baselineRaw) {
    for (int i = 0; i < HX711_MEDIAN_WINDOW; ++i) rawRing_[i] = baselineRaw;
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
    if (ringCount_ < HX711_MEDIAN_WINDOW) ++ringCount_;
    ++validCount_;
    long medianRaw = computeMedianLong(rawRing_, ringCount_);
    float medianKg = static_cast<float>(
        static_cast<double>(medianRaw - offset) / static_cast<double>(scaleFactor));
    lastMedianKg_ = medianKg;
    float innovation = fabsf(medianKg - kalmanKg_);
    float q = (innovation > KALMAN_DYNAMIC_THRESHOLD_KG) ? KALMAN_Q_DYNAMIC : KALMAN_Q_STEADY;
    kalmanP_ += q;
    float k = kalmanP_ / (kalmanP_ + KALMAN_R);
    kalmanKg_ += k * (medianKg - kalmanKg_);
    kalmanP_ *= (1.0f - k);
    lastSignedKg_ = kalmanKg_;
    float force = (kalmanKg_ > 0.0f) ? kalmanKg_ : 0.0f;
    if (force < FORCE_DEADZONE_KG) force = 0.0f;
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
#endif

// ==========================================
// PARÂMETROS DA ROTINA DE CALIBRAÇÃO
// ==========================================
constexpr unsigned long SERIAL_BAUD = 115200;
constexpr int WARMUP_SAMPLES = 5;
constexpr int ZERO_SAMPLES = 30;
constexpr int LOAD_SAMPLES = 30;
constexpr int VERIFY_SAMPLES = 10;

// Critérios de estabilidade e validade do sinal
constexpr long ZERO_STABLE_MAX_SPREAD = 4000L;
constexpr double ZERO_STABLE_MAX_STDDEV = 1200.0;
constexpr double MIN_DELTA_RAW = 1000.0;
constexpr double MIN_SIGNAL_TO_STDDEV_RATIO = 5.0;

// Janela de pico e atualização no modo de verificação
constexpr unsigned long PEAK_WINDOW_MS = 5000UL;
constexpr unsigned long LIVE_PRINT_INTERVAL_MS = 500UL;

HX711 scale;
Hx711ForceFilter gLiveFilter;
long gLastLiveRaw = 0;
unsigned long gLastLiveReadyMs = 0;
bool gLiveTimeoutReported = false;

struct SampleStats {
  bool ok = false;
  bool saturated = false;
  int count = 0;
  int rejectedCount = 0;
  float sampleRateHz = 0.0f;
  double rawMean = 0.0;
  double trimmedMean = 0.0; // média aparada (descarta 20% menores e 20% maiores)
  long median = 0;
  long minVal = 0;
  long maxVal = 0;
  long spread = 0;
  double stdDev = 0.0;
};

struct CalibrationResult {
  bool valid = false;
  double rawZero = 0.0;
  double rawLoaded = 0.0;
  double deltaRaw = 0.0;
  double referenceMassKg = 0.0;
  float factor = 1.0f;
  double verifiedKg = 0.0;
};

CalibrationResult gCalibration;

// ==========================================
// UTILITÁRIOS DE SERIAL
// ==========================================
void printDivider(char ch = '=', int width = 62) {
  for (int i = 0; i < width; ++i) {
    Serial.print(ch);
  }
  Serial.println();
}

void formatFactorString(float factor, char* outBuf, size_t outSize) {
  if (fabsf(factor) < 10.0f) {
    snprintf(outBuf, outSize, "%.6f", factor);
  } else {
    snprintf(outBuf, outSize, "%.4f", factor);
  }
}

void drainSerialInput() {
  delay(20);
  while (Serial.available() > 0) {
    Serial.read();
  }
}

// Lê uma linha completa da Serial tratando LF, CR e CRLF sem gerar Enter duplicado.
String readSerialLine(unsigned long reminderIntervalMs = 0, const char* reminderMsg = nullptr) {
  String line;
  unsigned long lastReminder = millis();

  while (true) {
    while (Serial.available() > 0) {
      int ch = Serial.read();
      if (ch < 0) {
        break;
      }
      if (ch == '\r') {
        delay(20);
        if (Serial.available() > 0 && Serial.peek() == '\n') {
          Serial.read();
        }
        line.trim();
        return line;
      }
      if (ch == '\n') {
        line.trim();
        return line;
      }
      if (ch == '\b' || ch == 127) {
        if (line.length() > 0) {
          line.remove(line.length() - 1);
        }
        continue;
      }
      if (ch >= 32 && ch <= 126) {
        line += static_cast<char>(ch);
      }
    }

    if (reminderIntervalMs > 0 && reminderMsg != nullptr &&
        millis() - lastReminder >= reminderIntervalMs) {
      lastReminder = millis();
      Serial.println(reminderMsg);
    }

    delay(10); // Alimenta o watchdog do ESP32
  }
}

// Leitura não bloqueante de linha para comandos durante o modo de verificação ao vivo.
bool pollSerialLine(String& buffer, String& completedLine) {
  while (Serial.available() > 0) {
    int ch = Serial.read();
    if (ch < 0) {
      break;
    }
    if (ch == '\r') {
      delay(20);
      if (Serial.available() > 0 && Serial.peek() == '\n') {
        Serial.read();
      }
      completedLine = buffer;
      completedLine.trim();
      buffer = "";
      return true;
    }
    if (ch == '\n') {
      completedLine = buffer;
      completedLine.trim();
      buffer = "";
      return true;
    }
    if (ch == '\b' || ch == 127) {
      if (buffer.length() > 0) {
        buffer.remove(buffer.length() - 1);
      }
      continue;
    }
    if (ch >= 32 && ch <= 126) {
      buffer += static_cast<char>(ch);
    }
  }
  return false;
}

bool askYesNo(const char* question) {
  while (true) {
    Serial.print(question);
    Serial.print(" (S/N): ");
    String ans = readSerialLine();
    ans.toUpperCase();
    if (ans == "S" || ans == "SIM") {
      return true;
    }
    if (ans == "N" || ans == "NAO" || ans == "NÃO") {
      return false;
    }
    Serial.println("Resposta inválida. Digite S para sim ou N para não.");
  }
}

bool parseDoubleStrict(const String& rawInput, double& outValue) {
  String cleaned = rawInput;
  cleaned.trim();
  if (cleaned.length() == 0) {
    return false;
  }
  cleaned.replace(',', '.');

  char buf[48];
  if (cleaned.length() >= sizeof(buf)) {
    return false;
  }
  cleaned.toCharArray(buf, sizeof(buf));

  char* endPtr = nullptr;
  double val = strtod(buf, &endPtr);
  if (endPtr == buf || *endPtr != '\0') {
    return false;
  }
  if (isnan(val) || isinf(val)) {
    return false;
  }
  outValue = val;
  return true;
}

// ==========================================
// LEITURA SEGURA DO HX711 (COM TIMEOUT E REJEIÇÃO DE OUTLIERS)
// ==========================================
bool readRawSafe(long& outValue, unsigned long timeoutMs = HX711_READY_TIMEOUT_MS) {
  if (!scale.wait_ready_timeout(timeoutMs, 10)) {
    return false;
  }
  outValue = scale.read();
  return true;
}

void printHx711NoResponseHelp() {
  Serial.println();
  Serial.println("[ERRO] O módulo HX711 não respondeu dentro do tempo limite!");
  Serial.println("Confira antes de tentar novamente:");
  Serial.printf("  1. Pino DT (DOUT) do HX711 ligado ao GPIO %d do ESP32.\n", HX711_DOUT);
  Serial.printf("  2. Pino SCK do HX711 ligado ao GPIO %d do ESP32.\n", HX711_SCK);
  Serial.println("  3. Alimentação VCC (3.3V ou 5V conforme seu módulo) e GND em comum com o ESP32.");
  Serial.println("  4. Jumpers/soldas sem mau contato e módulo HX711 energizado.");
  Serial.println();
}

void printHx711SaturationHelp(const SampleStats& s) {
  Serial.println();
  Serial.println("[ERRO] Leitura do HX711 saturada ou travada em valor fixo!");
  Serial.printf("  Mediana: %ld | Mín: %ld | Máx: %ld | Descartadas: %d\n",
                s.median, s.minVal, s.maxVal, s.rejectedCount);
  Serial.println("Confira antes de tentar novamente:");
  Serial.println("  1. Ligações da célula de carga no HX711: E+, E-, A+ e A- (nenhum fio solto/invertido).");
  Serial.printf("  2. Se o pino GPIO %d (DT) não está em curto com GND ou VCC.\n", HX711_DOUT);
  Serial.println("  3. Se não há pré-carga excessiva ou travamento mecânico na célula de carga.");
  Serial.println();
}

bool captureSamples(int targetCount, SampleStats& stats) {
  stats = SampleStats{};
  if (targetCount <= 0) {
    return false;
  }

  constexpr int MAX_SAMPLES = 64;
  if (targetCount > MAX_SAMPLES) {
    targetCount = MAX_SAMPLES;
  }

  long samples[MAX_SAMPLES];
  int validCount = 0;
  int rejectedCount = 0;
  unsigned long firstSampleMs = 0;
  unsigned long lastSampleMs = 0;
  const int maxAttempts = targetCount + 8;

  // Expurga 1 leitura inicial para evitar valor antigo ("stale") preso no registrador do HX711
  long flushRaw = 0;
  if (!readRawSafe(flushRaw)) {
    stats.ok = false;
    return false;
  }

  for (int attempt = 0; attempt < maxAttempts && validCount < targetCount; ++attempt) {
    long raw = 0;
    if (!readRawSafe(raw)) {
      stats.ok = false;
      return false;
    }
    if (!isValidHx711Raw(raw)) {
      ++rejectedCount;
      continue;
    }
    unsigned long nowMs = millis();
    if (validCount == 0) {
      firstSampleMs = nowMs;
    }
    lastSampleMs = nowMs;
    samples[validCount++] = raw;
    if (validCount % 10 == 0) {
      Serial.print(".");
    }
  }
  Serial.println();

  stats.rejectedCount = rejectedCount;
  if (validCount > 1 && lastSampleMs > firstSampleMs) {
    stats.sampleRateHz = (1000.0f * static_cast<float>(validCount - 1)) /
                         static_cast<float>(lastSampleMs - firstSampleMs);
  }
  if (validCount < targetCount / 2 || validCount < 3) {
    stats.ok = true;
    stats.saturated = true;
    return true;
  }

  int64_t sum = 0;
  long minVal = samples[0];
  long maxVal = samples[0];
  for (int i = 0; i < validCount; ++i) {
    sum += samples[i];
    if (samples[i] < minVal) minVal = samples[i];
    if (samples[i] > maxVal) maxVal = samples[i];
  }

  double rawMean = static_cast<double>(sum) / static_cast<double>(validCount);
  int trim = validCount / 5; // descarta 20% menores e 20% maiores (imune a picos)
  double trimmedMean = computeTrimmedMean(samples, validCount, trim);
  long medianVal = computeMedianLong(samples, validCount);

  double sqDiffSum = 0.0;
  for (int i = 0; i < validCount; ++i) {
    double diff = static_cast<double>(samples[i]) - trimmedMean;
    sqDiffSum += diff * diff;
  }
  double stdDev = sqrt(sqDiffSum / static_cast<double>(validCount));

  stats.ok = true;
  stats.count = validCount;
  stats.rawMean = rawMean;
  stats.trimmedMean = trimmedMean;
  stats.median = medianVal;
  stats.minVal = minVal;
  stats.maxVal = maxVal;
  stats.spread = maxVal - minVal;
  stats.stdDev = stdDev;

  bool stuckConstant = (minVal == maxVal) &&
                       (minVal == 0L || minVal == -1L || labs(minVal) >= HX711_SATURATION_LIMIT);
  bool nearRail = fabs(trimmedMean) >= static_cast<double>(HX711_SATURATION_LIMIT);
  stats.saturated = stuckConstant || nearRail;

  return true;
}

void printSampleStats(const char* label, const SampleStats& s) {
  Serial.printf("  %s (%d amostras válidas, %d descartadas):\n", label, s.count, s.rejectedCount);
  if (s.sampleRateHz > 0.0f) {
    Serial.printf("    Taxa medida   : %.1f Hz\n", s.sampleRateHz);
  }
  Serial.printf("    Média aparada : %.1f (usada no cálculo)\n", s.trimmedMean);
  Serial.printf("    Mediana       : %ld\n", s.median);
  Serial.printf("    Mín / Máx     : %ld / %ld\n", s.minVal, s.maxVal);
  Serial.printf("    Amplitude     : %ld contagens\n", s.spread);
  Serial.printf("    Desvio pad.   : %.1f contagens\n", s.stdDev);
}

bool isStatsStable(const SampleStats& s) {
  return (s.spread <= ZERO_STABLE_MAX_SPREAD) && (s.stdDev <= ZERO_STABLE_MAX_STDDEV);
}

bool checkSensorReadyWithRetry() {
  while (true) {
    Serial.printf("Testando comunicação com o HX711 (DT=GPIO %d, SCK=GPIO %d, ganho=%u)...\n",
                  HX711_DOUT, HX711_SCK, HX711_GAIN);

    bool ok = true;
    long dummy = 0;
    for (int i = 0; i < WARMUP_SAMPLES; ++i) {
      if (!readRawSafe(dummy)) {
        ok = false;
        break;
      }
    }

    if (ok) {
      Serial.println("[OK] HX711 respondeu corretamente!\n");
      return true;
    }

    printHx711NoResponseHelp();
    Serial.println("Pressione ENTER após conferir as ligações para tentar novamente...");
    readSerialLine();
  }
}

void printBanner() {
  Serial.println();
  printDivider('=');
  Serial.println("  DYNATECH - CALIBRAÇÃO INTERATIVA DA CÉLULA DE CARGA (HX711)");
  printDivider('=');
  Serial.printf("  Hardware   : ESP32 | HX711 DT=GPIO %d | SCK=GPIO %d | Ganho %u (Canal A)\n",
                HX711_DOUT, HX711_SCK, HX711_GAIN);
  Serial.println("  Biblioteca : bogde/HX711 (get_units = (read - OFFSET) / SCALE)");
  Serial.printf("  Filtro     : Mediana (%d) + Kalman 1D adaptativo + Zona morta (%.2f kg)\n",
                HX711_MEDIAN_WINDOW, FORCE_DEADZONE_KG);
  Serial.printf("  Serial     : %lu baud (use fim de linha 'Nova linha' ou 'Ambos NL e CR')\n",
                SERIAL_BAUD);
  printDivider('=');
  Serial.println();
}

void waitForStartHandshake() {
  printBanner();
  Serial.println("Pressione ENTER no Monitor Serial para iniciar a calibração...");
  readSerialLine(5000, "[Aguardando] Pressione ENTER no Monitor Serial para iniciar a calibração...");
}

void printCalibrationSummary(const CalibrationResult& cal) {
  char factorBuf[32];
  formatFactorString(cal.factor, factorBuf, sizeof(factorBuf));

  Serial.println();
  printDivider('=');
  Serial.println("  RESULTADO DA CALIBRAÇÃO");
  printDivider('=');
  Serial.printf("  Leitura de zero (OFFSET) : %.1f (média aparada)\n", cal.rawZero);
  Serial.printf("  Leitura com carga        : %.1f (média aparada)\n", cal.rawLoaded);
  Serial.printf("  Variação bruta (delta)   : %.1f contagens\n", cal.deltaRaw);
  Serial.printf("  Massa de referência      : %.3f kg\n", cal.referenceMassKg);
  Serial.printf("  Leitura verificada agora : %+.3f kg (via scale.get_units)\n", cal.verifiedKg);
  printDivider('-');
  Serial.printf("  CALIBRATION_FACTOR       : %s\n", factorBuf);
  printDivider('-');
  if (cal.factor < 0.0f) {
    Serial.println("  [IMPORTANTE] O fator é NEGATIVO porque o sinal bruto diminuiu sob carga.");
    Serial.println("  MANTENHA o sinal '-' ao copiar! Assim scale.get_units() gera valor POSITIVO");
    Serial.println("  no sentido da preensão (sem depender de fabs).");
    Serial.println();
  } else {
    Serial.println("  [OK] Com esse fator, a força de preensão gera leitura POSITIVA em scale.get_units().");
    Serial.println();
  }
  Serial.println("  Onde aplicar no firmware principal (não há NVS/EEPROM no projeto atual):");
  Serial.println("    Arquivo : firmware/esp32/src/main.cpp (linha 61)");
  Serial.printf("    Linha   : float CALIBRATION_FACTOR = %s;\n", factorBuf);
  printDivider('=');
  Serial.println();
}

void printVerificationMenu() {
  Serial.println("MODO DE VERIFICAÇÃO PRÁTICA (com o mesmo filtro mediana + Kalman 1D do firmware):");
  Serial.println("  1) Retire a carga e confira se a leitura filtrada retorna para 0.00 kg.");
  Serial.printf("  2) Reaplique a referência (%.3f kg) e confira se lê positivo e próximo do esperado.\n",
                gCalibration.referenceMassKg);
  Serial.println("  3) Se disponível, teste com uma segunda massa conhecida para conferir a linearidade.");
  Serial.println();
  Serial.println("Comandos disponíveis (digite a letra e pressione ENTER):");
  Serial.println("  [T] Refazer tara robusta (zero) mantendo o fator atual");
  Serial.println("  [P] Simular janela de pico de 5 segundos (exatamente como o firmware/app)");
  Serial.println("  [F] Mostrar novamente o CALIBRATION_FACTOR e onde aplicá-lo");
  Serial.println("  [R] Reiniciar calibração completa do início");
  printDivider('-');
}

// ==========================================
// ASSISTENTE DE CALIBRAÇÃO (ETAPAS 1 A 5)
// ==========================================
void runCalibrationWizard() {
  checkSensorReadyWithRetry();

  SampleStats zeroStats;
  SampleStats loadStats;
  double referenceMassKg = 0.0;

  while (true) {
    // ------------------------------------------
    // ETAPA 1: COLETA DO ZERO (SEM FORÇA)
    // ------------------------------------------
    bool zeroDone = false;
    while (!zeroDone) {
      printDivider('-');
      Serial.println("ETAPA 1/4 - ESTABELECER O ZERO (TARA)");
      printDivider('-');
      Serial.println("Deixe o dinamômetro montado, apoiado e SEM nenhuma força ou peso aplicado.");
      Serial.println("Evite encostar ou vibrar o aparelho durante a coleta.");
      Serial.println("Pressione ENTER para iniciar a leitura de zero...");
      drainSerialInput();
      readSerialLine();

      Serial.printf("Coletando %d amostras sem carga", ZERO_SAMPLES);
      if (!captureSamples(ZERO_SAMPLES, zeroStats)) {
        printHx711NoResponseHelp();
        continue;
      }
      if (zeroStats.saturated) {
        printHx711SaturationHelp(zeroStats);
        continue;
      }

      printSampleStats("Zero (sem carga)", zeroStats);

      if (isStatsStable(zeroStats)) {
        Serial.println("[OK] Leitura de zero ESTÁVEL.\n");
        zeroDone = true;
      } else {
        Serial.println("[AVISO] Leitura de zero INSTÁVEL (oscilação acima do ideal).");
        Serial.println("  A média aparada já descartou extremos, mas vale conferir estabilidade mecânica.");
        Serial.println("Digite 'R' e ENTER para repetir o zero (recomendado), ou apenas ENTER para continuar:");
        String choice = readSerialLine();
        choice.toUpperCase();
        if (choice != "R") {
          zeroDone = true;
        }
      }
    }

    long zeroOffset = static_cast<long>(llround(zeroStats.trimmedMean));
    scale.set_offset(zeroOffset);

    // ------------------------------------------
    // ETAPA 2: INFORMAR MASSA DE REFERÊNCIA (kg)
    // ------------------------------------------
    bool restartFromZero = false;
    bool calibrationCompleted = false;

    while (!calibrationCompleted && !restartFromZero) {
      bool massValid = false;
      while (!massValid) {
        printDivider('-');
        Serial.println("ETAPA 2/4 - MASSA DE REFERÊNCIA (EM KG)");
        printDivider('-');
        Serial.println("Informe a massa conhecida que será aplicada, em quilogramas (kg).");
        Serial.println("Exemplos: 1.0, 2.5, 5 ou 10.0 (pode usar ponto ou vírgula).");
        Serial.println("Dica: prefira uma massa conhecida >= 1 kg (e dentro do limite da célula),");
        Serial.printf("pois o firmware principal zera leituras abaixo de %.2f kg como ruído.\n",
                      FORCE_DEADZONE_KG);
        Serial.print("Massa de referência (kg): ");

        String massStr = readSerialLine();
        double parsedMass = 0.0;
        if (!parseDoubleStrict(massStr, parsedMass)) {
          Serial.println("[ERRO] Entrada inválida. Digite apenas um número em kg (ex.: 2.0 ou 5,5).\n");
          continue;
        }
        if (parsedMass <= 0.0) {
          Serial.println("[ERRO] A massa informada deve ser MAIOR que zero (kg).");
          Serial.println("Valores iguais a zero ou negativos invalidam o cálculo do fator.\n");
          continue;
        }

        if (parsedMass < static_cast<double>(FORCE_DEADZONE_KG)) {
          Serial.printf("[AVISO] %.3f kg é menor que a zona morta de %.2f kg do firmware principal.\n",
                        parsedMass, FORCE_DEADZONE_KG);
          Serial.println("Com uma massa tão pequena, o erro de calibração será alto e o app exibirá 0.0 kg.");
          if (!askYesNo("Deseja realmente usar essa massa pequena?")) {
            Serial.println();
            continue;
          }
        } else if (parsedMass > 100.0) {
          Serial.printf("[AVISO] Você informou %.2f kg. Confirme se não digitou em GRAMAS por engano\n",
                        parsedMass);
          Serial.println("(por exemplo, 500 g deve ser digitado como 0.5).");
          if (!askYesNo("Confirmar esse valor em QUILOGRAMAS?")) {
            Serial.println();
            continue;
          }
        }

        referenceMassKg = parsedMass;
        Serial.printf("[OK] Massa de referência registrada: %.3f kg.\n\n", referenceMassKg);
        massValid = true;
      }

      // ------------------------------------------
      // ETAPA 3 E 4: APLICAR CARGA, COLETAR E CALCULAR
      // ------------------------------------------
      bool changeMass = false;
      while (!calibrationCompleted && !restartFromZero && !changeMass) {
        printDivider('-');
        Serial.println("ETAPA 3/4 - APLICAR A MASSA DE REFERÊNCIA");
        printDivider('-');
        Serial.printf("Aplique a massa de referência de %.3f kg no dinamômetro:\n", referenceMassKg);
        Serial.println("  - No MESMO sentido e pelo MESMO caminho mecânico da força de preensão palmar.");
        Serial.println("  - Sem apoiar o peso sobre fios, carcaça ou batentes que desviem a força.");
        Serial.println("  - Aguarde a carga estabilizar (sem balançar) antes de confirmar.");
        Serial.println();
        Serial.println("Com a carga aplicada e firme:");
        Serial.println("  - Pressione ENTER para coletar as amostras");
        Serial.println("  - Ou digite 'M' + ENTER para trocar a massa de referência");
        Serial.println("  - Ou digite 'Z' + ENTER para refazer o zero (Etapa 1)");
        drainSerialInput();
        String cmd = readSerialLine();
        cmd.toUpperCase();

        if (cmd == "M") {
          changeMass = true;
          break;
        }
        if (cmd == "Z") {
          restartFromZero = true;
          break;
        }

        Serial.printf("\nETAPA 4/4 - Coletando %d amostras com %.3f kg", LOAD_SAMPLES, referenceMassKg);
        if (!captureSamples(LOAD_SAMPLES, loadStats)) {
          printHx711NoResponseHelp();
          continue;
        }
        if (loadStats.saturated) {
          printHx711SaturationHelp(loadStats);
          continue;
        }

        printSampleStats("Com carga", loadStats);

        if (!isStatsStable(loadStats)) {
          Serial.println("[AVISO] A leitura com carga oscilou acima do ideal (peso balançando ou instável).");
          if (askYesNo("Deseja repetir a coleta com a carga mais firme?")) {
            continue;
          }
        }

        double deltaRaw = loadStats.trimmedMean - zeroStats.trimmedMean;
        double maxStdDev = fmax(zeroStats.stdDev, loadStats.stdDev);
        double minRequiredDelta = fmax(MIN_DELTA_RAW, MIN_SIGNAL_TO_STDDEV_RATIO * maxStdDev);

        if (fabs(deltaRaw) < minRequiredDelta) {
          Serial.println();
          Serial.println("[ERRO] Variação insuficiente entre a leitura sem carga e com carga!");
          Serial.printf("  Zero: %.1f | Com carga: %.1f | Variação (delta): %.1f contagens\n",
                        zeroStats.trimmedMean, loadStats.trimmedMean, deltaRaw);
          Serial.printf("  Mínimo esperado para calibração confiável: %.1f contagens.\n", minRequiredDelta);
          Serial.println("Confira antes de repetir:");
          Serial.println("  1. A massa de referência está realmente atuando sobre a célula de carga?");
          Serial.println("  2. Algum parafuso, suporte ou batente está travando a deformação da célula?");
          Serial.println("  3. Os fios E+, E-, A+ e A- da célula de carga estão firmes no HX711?");
          Serial.println("  4. A massa usada não é leve demais para a capacidade da célula de carga?");
          Serial.println("Repita a Etapa 3 ou escolha 'M' (outra massa) / 'Z' (refazer zero).\n");
          continue;
        }

        // Fórmula exata da biblioteca bogde/HX711:
        //   get_units() = (read_average() - OFFSET) / SCALE
        // Mantendo o sinal de deltaRaw, o aperto na direção calibrada gera leitura POSITIVA.
        double factorDouble = deltaRaw / referenceMassKg;
        float factor = static_cast<float>(factorDouble);
        if (!isfinite(factor) || factor == 0.0f) {
          Serial.println("[ERRO] Fator calculado inválido. Repita a medição com carga.\n");
          continue;
        }

        scale.set_offset(zeroOffset);
        scale.set_scale(factor);

        // Verificação imediata com média aparada via scale.get_units(1) SEM fabs()
        Serial.print("Verificando leitura com o fator calculado (via scale.get_units)");
        long verifyRaw[VERIFY_SAMPLES];
        int verifyCount = 0;
        bool verifyOk = true;
        for (int attempt = 0; attempt < VERIFY_SAMPLES + 4 && verifyCount < VERIFY_SAMPLES; ++attempt) {
          if (!scale.wait_ready_timeout(HX711_READY_TIMEOUT_MS, 10)) {
            verifyOk = false;
            break;
          }
          // Lê via get_units(1) após validar que não há falha de barramento
          long raw = scale.read();
          if (!isValidHx711Raw(raw)) {
            continue;
          }
          verifyRaw[verifyCount++] = raw;
          if (verifyCount % 5 == 0) {
            Serial.print(".");
          }
        }
        Serial.println();

        if (!verifyOk || verifyCount < 3) {
          printHx711NoResponseHelp();
          continue;
        }

        double verifyTrimmedRaw = computeTrimmedMean(verifyRaw, verifyCount, verifyCount / 4);
        double verifiedKg = (verifyTrimmedRaw - static_cast<double>(scale.get_offset())) /
                            static_cast<double>(scale.get_scale());

        // Conferência adicional chamando diretamente scale.get_units(1)
        if (scale.wait_ready_timeout(HX711_READY_TIMEOUT_MS, 10)) {
          float directUnits = scale.get_units(1);
          Serial.printf("  Amostra direta scale.get_units(1): %+.3f kg\n", directUnits);
        }

        double absErrKg = fabs(verifiedKg - referenceMassKg);
        double pctErr = (absErrKg / referenceMassKg) * 100.0;

        Serial.printf("  Leitura verificada (média aparada, sem fabs): %+.3f kg (esperado: +%.3f kg | erro: %.2f%%)\n",
                      verifiedKg, referenceMassKg, pctErr);

        if (verifiedKg <= 0.0) {
          Serial.println("[ERRO] A leitura verificada não ficou positiva. Verifique se a carga foi");
          Serial.println("retirada antes do término da verificação e repita a Etapa 3.\n");
          continue;
        }

        if (verifiedKg < static_cast<double>(FORCE_DEADZONE_KG)) {
          Serial.printf("[AVISO] O valor verificado (%.3f kg) está abaixo da zona morta (%.2f kg)\n",
                        verifiedKg, FORCE_DEADZONE_KG);
          Serial.println("do firmware principal e seria zerado na medição de pico.");
        } else {
          Serial.printf("[OK] Valor positivo e acima da zona morta (%.2f kg): entra corretamente no cálculo do pico!\n",
                        FORCE_DEADZONE_KG);
        }

        gCalibration.valid = true;
        gCalibration.rawZero = zeroStats.trimmedMean;
        gCalibration.rawLoaded = loadStats.trimmedMean;
        gCalibration.deltaRaw = deltaRaw;
        gCalibration.referenceMassKg = referenceMassKg;
        gCalibration.factor = factor;
        gCalibration.verifiedKg = verifiedKg;

        // Inicializa o filtro ao vivo com a carga atual para transição suave
        gLiveFilter.reset(static_cast<long>(llround(loadStats.trimmedMean)));
        gLastLiveRaw = static_cast<long>(llround(loadStats.trimmedMean));
        gLastLiveReadyMs = millis();
        gLiveTimeoutReported = false;

        printCalibrationSummary(gCalibration);
        printVerificationMenu();
        calibrationCompleted = true;
      }
    }

    if (calibrationCompleted) {
      return;
    }
  }
}

// ==========================================
// COMANDOS DO MODO DE VERIFICAÇÃO
// ==========================================
void performSafeTareOnly() {
  Serial.println("\nDeixe o dinamômetro SEM carga aplicada e pressione ENTER para tarar...");
  readSerialLine();

  long freshOffset = scale.get_offset();
  Serial.printf("Executando tara robusta (%d amostras, média aparada)...\n", TARE_BOOT_SAMPLES);
  if (!robustTareHx711(scale, TARE_BOOT_SAMPLES, HX711_READY_TIMEOUT_MS, &freshOffset)) {
    printHx711NoResponseHelp();
    return;
  }

  gCalibration.rawZero = static_cast<double>(freshOffset);
  gLiveFilter.reset(freshOffset);
  gLastLiveRaw = freshOffset;
  gLastLiveReadyMs = millis();
  gLiveTimeoutReported = false;
  Serial.printf("[OK] Tara atualizada (OFFSET=%ld) mantendo CALIBRATION_FACTOR.\n\n", freshOffset);
}

void runFiveSecondPeakSimulation() {
  Serial.println();
  printDivider('-');
  Serial.println("SIMULAÇÃO DA JANELA DE PICO DE 5 SEGUNDOS (IGUAL AO FIRMWARE PRINCIPAL)");
  printDivider('-');
  Serial.println("IMPORTANTE: assim como no uso normal, a tara robusta ocorre NO INÍCIO da medição.");
  Serial.println("Deixe o dinamômetro SEM carga agora e pressione ENTER para começar...");
  readSerialLine();

  long freshOffset = scale.get_offset();
  Serial.printf("Executando tara robusta (%d amostras sem carga)...\n", TARE_MEASURE_SAMPLES);
  if (!robustTareHx711(scale, TARE_MEASURE_SAMPLES, HX711_READY_TIMEOUT_MS, &freshOffset)) {
    printHx711NoResponseHelp();
    return;
  }

  Hx711ForceFilter peakFilter;
  peakFilter.reset(freshOffset);

  Serial.printf("Tara OK (OFFSET=%ld). VALENDO! Aplique a força / massa agora (5 segundos)...\n",
                freshOffset);

  unsigned long startMs = millis();
  unsigned long lastReportMs = startMs;
  float maxFirmwarePeak = 0.0f;

  while (millis() - startMs <= PEAK_WINDOW_MS) {
    if (scale.is_ready()) {
      long raw = scale.read();
      float filteredForce = 0.0f;
      if (peakFilter.pushRaw(raw, freshOffset, gCalibration.factor, filteredForce)) {
        if (filteredForce > maxFirmwarePeak) {
          maxFirmwarePeak = filteredForce;
        }

        unsigned long now = millis();
        if (now - lastReportMs >= 500) {
          lastReportMs = now;
          float elapsedSec = static_cast<float>(now - startMs) / 1000.0f;
          Serial.printf("  t=%.1fs | filtrada: %5.2f kg | mediana c/ sinal: %+6.2f kg | pico: %5.2f kg\n",
                        elapsedSec, filteredForce, peakFilter.lastSignedKg(), maxFirmwarePeak);
        }
      }
    }
    delay(2);
  }

  printDivider('-');
  if (peakFilter.validCount() == 0) {
    printHx711NoResponseHelp();
  } else {
    Serial.printf("Fim dos 5s (amostras válidas: %lu, descartadas: %lu).\n",
                  (unsigned long)peakFilter.validCount(),
                  (unsigned long)peakFilter.rejectedCount());
    Serial.printf("  Pico que será enviado pelo firmware BLE: %.2f kg\n", maxFirmwarePeak);
  }
  printDivider('-');
  Serial.println();

  // Re-sincroniza o filtro ao vivo com o novo offset da tara
  gCalibration.rawZero = static_cast<double>(freshOffset);
  gLiveFilter.reset(freshOffset);
  gLastLiveReadyMs = millis();
  gLiveTimeoutReported = false;
}

// ==========================================
// SETUP & LOOP PRINCIPAL
// ==========================================
void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(800);

  // Inicializa o HX711 com os mesmos pinos e ganho do firmware principal
  scale.begin(HX711_DOUT, HX711_SCK, HX711_GAIN);

  waitForStartHandshake();
  runCalibrationWizard();
}

void loop() {
  static String inputBuffer;
  static unsigned long lastLivePrint = 0;

  String cmd;
  if (pollSerialLine(inputBuffer, cmd)) {
    cmd.toUpperCase();
    if (cmd == "T") {
      performSafeTareOnly();
    } else if (cmd == "P") {
      runFiveSecondPeakSimulation();
    } else if (cmd == "F") {
      printCalibrationSummary(gCalibration);
    } else if (cmd == "R") {
      runCalibrationWizard();
    } else if (cmd.length() > 0) {
      Serial.println("Comando desconhecido. Use: T (tara), P (pico 5s), F (fator) ou R (recalibrar).");
    }
  }

  if (gCalibration.valid) {
    if (scale.is_ready()) {
      long raw = scale.read();
      float filteredForce = 0.0f;
      if (gLiveFilter.pushRaw(raw, scale.get_offset(), gCalibration.factor, filteredForce)) {
        gLastLiveRaw = raw;
      }
      gLastLiveReadyMs = millis();
      gLiveTimeoutReported = false;
    } else if (!gLiveTimeoutReported && (millis() - gLastLiveReadyMs > HX711_READY_TIMEOUT_MS)) {
      gLiveTimeoutReported = true;
      printHx711NoResponseHelp();
    }

    if (!gLiveTimeoutReported && (millis() - lastLivePrint >= LIVE_PRINT_INTERVAL_MS)) {
      lastLivePrint = millis();
      Serial.printf("Filtrada (firmware): %5.2f kg  |  Mediana c/ sinal: %+6.2f kg  |  Bruto: %10ld  |  Descartadas: %lu\n",
                    gLiveFilter.lastOutputKg(),
                    gLiveFilter.lastSignedKg(),
                    gLastLiveRaw,
                    (unsigned long)gLiveFilter.rejectedCount());
    }
  }

  delay(2);
}
