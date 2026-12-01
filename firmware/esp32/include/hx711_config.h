#pragma once

#include <stdint.h>

// Pinos e ganho do módulo HX711 compartilhados entre o firmware principal
// e a rotina interativa de calibração.
constexpr int HX711_DOUT = 15;       // Pino de dados (DT) do HX711
constexpr int HX711_SCK = 16;        // Pino de clock (SCK) do HX711
constexpr uint8_t HX711_GAIN = 128;  // Canal A, ganho 128 (padrão da bogde/HX711)

