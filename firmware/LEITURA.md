# Leitura da Célula de Carga no DynaTech — Do Hardware ao Valor Final

Este documento explica **ponta a ponta** como o projeto **DynaTech** lê, filtra, calibra, converte e entrega o valor de força de preensão palmar: desde a deformação mecânica na célula de carga e a conversão analógico-digital no **HX711**, passando pelo **ESP32**, pela filtragem digital, pela transmissão **BLE** e pela exibição/persistência no **aplicativo mobile** e no **back-end**. Ao final, também reúne a pesquisa comparativa com projetos e bibliotecas semelhantes.

---

## 1. Visão Geral Ponta a Ponta

```mermaid
flowchart LR
    subgraph HW["1. Hardware (Sensor + ADC)"]
        LC["Célula de Carga<br/>Ponte de Wheatstone (mV/V)"] -->|"A+ / A- (diferencial)"| HX["Módulo HX711<br/>ADC 24 bits · Ganho 128"]
    end

    subgraph ESP["2. Firmware ESP32 (Arduino / FreeRTOS)"]
        HX -->|"DOUT=15 · SCK=16<br/>25 pulsos (bogde/HX711)"| RAW["Leitura Bruta (long 24->32 bits)<br/>+ Expurgo de leitura stale em idle"]
        RAW --> VAL["Validação de Barramento<br/>isValidHx711Raw (-1 / saturação)"]
        VAL --> MED["Mediana Deslizante<br/>Janela de 5 amostras"]
        MED --> CONV["Conversão para kg<br/>(mediana - OFFSET) / CALIBRATION_FACTOR"]
        CONV --> KAL["Kalman 1D Adaptativo<br/>Q_steady=0.02 / Q_dynamic=1.50"]
        KAL --> CLAMP["Corte em Zero (sem fabs)<br/>+ Zona Morta (0.25 kg)"]
        CLAMP --> PEAK["Janela de 5s<br/>Atualiza maxForceDetected"]
        PEAK --> OLED["OLED SH1106 (I2C)<br/>Máx. a cada 200 ms"]
        PEAK --> BLE["Servidor BLE GATT<br/>LIVE (100 ms) · RESULT (pico final)"]
    end

    subgraph APP["3. App Mobile e Back-end"]
        BLE -->|"ASCII 'XX.XX' kg"| BSVC["BleService.ts<br/>dataViewToText + parseFloat"]
        BSVC --> SCR["MeasurementScreen.tsx<br/>LiveStep e ResultStep (kgf)"]
        SCR -->|"Botão 'Salvar medição'<br/>HTTP POST /api/result/create"| API["Backend Spring Boot + MySQL<br/>palmMaxD / palmMaxE"]
    end
```

> **Ponto-chave da arquitetura:** toda a calibração, tara, filtragem e conversão para `kg` (`kgf`) acontece **exclusivamente no ESP32**. O aplicativo mobile recebe o valor já convertido em texto ASCII (ex.: `"28.45"`), e o back-end atua apenas na persistência e histórico quando o usuário salva o resultado.

---

## 2. Onde Cada Parte Está no Repositório

| Camada | Arquivo | Responsabilidade na Leitura |
| :--- | :--- | :--- |
| **Configuração de Pinos** | `firmware/esp32/include/hx711_config.h` | Fonte única dos pinos `HX711_DOUT = 15`, `HX711_SCK = 16` e `HX711_GAIN = 128`. |
| **Filtragem e Tara Robusta** | `firmware/esp32/include/hx711_filter.h` | Validação de leituras corrompidas, tara por média aparada com timeout e expurgo *stale*, mediana deslizante (5) e Kalman 1D adaptativo. |
| **Firmware Principal** | `firmware/esp32/src/main.cpp` | Inicialização do HX711, `CALIBRATION_FACTOR` (linha 61), descarte *stale* em idle, janela de medição de 5 s, pico, OLED e envio BLE. |
| **Calibração Interativa** | `firmware/esp32/calibration/hx711_calibration/hx711_calibration.ino` | Assistente Serial em português para coletar zero/carga por média aparada, medir taxa em Hz, calcular o fator com sinal e testar o filtro. |
| **Entrada PlatformIO (Calibração)** | `firmware/esp32/src/calibration/main.cpp` | Inclui `hx711_calibration.ino` para compilar via ambiente `[env:calibrate]`. |
| **Build e Dependências** | `firmware/esp32/platformio.ini` | Define os ambientes `esp32dev` (padrão) e `calibrate`, ambos usando `bogde/HX711 @ ^0.7.5` a `115200` baud. |
| **Driver HX711** | `firmware/esp32/.pio/libdeps/esp32dev/HX711/src/HX711.cpp` | Biblioteca `bogde/HX711` v0.7.5: comunicação serial síncrona de 2 fios, `shiftInSlow` e seção crítica FreeRTOS. |
| **Contrato BLE** | `shared/src/ble/BleConfig.ts` | UUIDs de serviço e características compartilhados entre firmware e app. |
| **Cliente BLE Mobile** | `apps/mobile/src/services/ble/BleService.ts` | Converte notificações `DataView` em número (`parseFloat`) para `LIVE` e `RESULT`. |
| **Tela de Medição** | `apps/mobile/src/screens/MeasurementScreen.tsx` | Dispara a medição (`"1"` em `START`), exibe força em tempo real e pico final (`toFixed(1)` kgf). |
| **Persistência HTTP / BD** | `apps/mobile/src/services/api.ts`, `ResultController.java`, `ResultService.java` | Salva `palmMaxD` / `palmMaxE` no MySQL via `POST /api/result/create` apenas quando o usuário confirma salvar. |

---

## 3. Camada 1 — Hardware: Célula de Carga, HX711 e ESP32

### 3.1. Princípio Físico (Ponte de Wheatstone)
A célula de carga possui extensômetros (*strain gauges*) arranjados em **ponte de Wheatstone**:
- **Excitação (`E+` e `E-`):** alimenta a ponte com tensão regulada fornecida pelo módulo HX711.
- **Sinal diferencial (`A+` e `A-`):** quando o usuário aplica força de preensão na estrutura mecânica, a deformação microscópica altera a resistência elétrica dos extensômetros e gera uma tensão diferencial proporcional da ordem de poucos **milivolts** (tipicamente `1 mV/V` a `2 mV/V` na carga nominal).

### 3.2. Conversor HX711 (ADC 24 bits)
Como o sinal da célula é pequeno demais para o ADC interno do ESP32, o módulo **HX711** realiza duas funções:
1. **Amplificação PGA (*Programmable Gain Amplifier*):** no DynaTech usa-se o **Canal A com ganho `128`** (`HX711_GAIN = 128`), que oferece maior sensibilidade (±20 mV de fundo de escala diferencial a 5 V de excitação).
2. **Conversão Sigma-Delta de 24 bits:** produz um inteiro com sinal em **complemento de 2**, variando de **`-8.388.608`** (`-0x800000`) a **`+8.388.607`** (`+0x7FFFFF`).
3. **Taxa de amostragem (pino `RATE` do chip HX711):**
   - `RATE = LOW` (padrão da maioria dos módulos): **10 amostras/s (`10 Hz`, período de ~100 ms)** — maior rejeição interna a ruído de rede elétrica (50/60 Hz).
   - `RATE = HIGH`: **80 amostras/s (`80 Hz`, período de ~12,5 ms)** — menor latência, porém maior ruído por amostra.
   - A rotina [hx711_calibration.ino](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/calibration/hx711_calibration/hx711_calibration.ino) mede e imprime automaticamente a taxa real (`Taxa medida : XX.X Hz`) durante a calibração.

### 3.3. Mapa de Pinos do ESP32 (`esp32dev`)

| Periférico | Sinal | GPIO ESP32 | Observação |
| :--- | :--- | :---: | :--- |
| **HX711** | `DOUT` (`DT`) | **15** | Configurado como `INPUT` pela `bogde/HX711` no ESP32. |
| **HX711** | `PD_SCK` (`SCK`) | **16** | Configurado como `OUTPUT` (clock síncrono). |
| **Botão Físico** | `BUTTON_PIN` | **17** | `INPUT_PULLDOWN` com autodetecção de polaridade no `setup()`. |
| **LED Status BLE** | `LED1_PIN` | **18** | Pisca lento (1 s) aguardando BLE; fixo quando conectado. |
| **LED Medição** | `LED2_PIN` | **19** | Aceso fixo durante a janela de 5 segundos. |
| **OLED SH1106** | `SDA` / `SCL` | **21 / 22** | I2C endereço `0x3C` (128×64 px). |

---

## 4. Camada 2 — Protocolo de Baixo Nível e `bogde/HX711` (v0.7.5)

### 4.1. Sequência Síncrona de 2 Fios
O HX711 não usa I2C nem SPI padrão; usa um protocolo serial síncrono proprietário de 2 fios implementado em [HX711.cpp](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/.pio/libdeps/esp32dev/HX711/src/HX711.cpp#L107-L190):

1. **Sinalização de dado pronto (`is_ready()`):** enquanto converte, o HX711 mantém `DOUT = HIGH`. Assim que termina uma conversão, puxa **`DOUT = LOW`**.
2. **Leitura dos 24 bits (MSB → LSB):** o ESP32 gera **24 pulsos de clock** em `PD_SCK` (`HIGH` → espera `1 µs` → lê `DOUT` → `LOW` → espera `1 µs`) via `shiftInSlow()` (específica para CPUs rápidas como o ESP32, garantindo largura mínima de pulso > `0,2 µs`).
3. **Seleção de canal e ganho para a próxima conversão:** após os 24 bits, o ESP32 envia **pulsos extras** de clock:
   - `1` pulso extra (`25` no total) → **Canal A, ganho 128** *(usado no DynaTech)*.
   - `2` pulsos extras (`26` no total) → Canal B, ganho 32.
   - `3` pulsos extras (`27` no total) → Canal A, ganho 64.
4. **Extensão de sinal (24 → 32 bits):** se o bit 23 (`data[2] & 0x80`) for `1`, o byte mais significativo do `long` de 32 bits é preenchido com `0xFF` (número negativo); caso contrário, com `0x00`.

### 4.2. A Regra Crítica dos 60 µs e Seção Crítica no ESP32
Segundo o datasheet do HX711, se `PD_SCK` ficar em **`HIGH` por 60 µs ou mais**, o chip interpreta como comando de ***power-down*** (desligamento), abortando a transferência atual e fazendo os bits restantes virem todos em `1` (`0xFFFFFF` = `-1`) ou corrompidos.

Para evitar que uma interrupção do FreeRTOS estique um pulso `HIGH` além de 60 µs:
- `bogde/HX711` envolve toda a sequência de 25 pulsos (~`50 µs` no total) em `portENTER_CRITICAL(&mux)` / `portEXIT_CRITICAL(&mux)` no núcleo onde `loop()` executa (**Core 1**).
- No ESP32 Arduino Core, o rádio/stack **BLE (Bluedroid)** executa prioritariamente no **Core 0**, mantendo o `loop()` da balança isolado no **Core 1**.

### 4.3. O Problema do Registrador Interno *Stale* (Leitura Velha)
Quando o firmware está ocioso (`!isMeasuring`) e para de ler o HX711, o conversor finaliza uma última amostra (que pode ter ocorrido **no fim da medição anterior, ainda sob força**), puxa `DOUT = LOW` e **congela essa conversão antiga** no registrador de deslocamento até alguém gerar 25 pulsos de clock.

Se a próxima tara lesse diretamente esse registrador sem descarte, a primeira amostra contaminaria o zero em vários quilos. O DynaTech elimina esse problema em **duas camadas**:
1. Em [main.cpp](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/src/main.cpp#L439-L443), enquanto `!isMeasuring && scale.is_ready()`, o `loop()` executa `(void)scale.read()` (não bloqueante), mantendo o registrador do HX711 sempre atualizado.
2. Em [hx711_filter.h](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/include/hx711_filter.h#L100-L106), `robustTareHx711()` sempre descarta as **`TARE_DISCARD_SAMPLES = 2`** primeiras leituras antes de iniciar a coleta da tara.

---

## 5. Camada 3 — Calibração e Conversão Matemática (Bruto → kg)

### 5.1. Equações da `bogde/HX711`
Na biblioteca ([HX711.cpp](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/.pio/libdeps/esp32dev/HX711/src/HX711.cpp#L242-L257)), a conversão linear segue:

$$\text{delta} = \text{raw} - \text{OFFSET}$$

$$\text{força (kg)} = \frac{\text{raw} - \text{OFFSET}}{\text{CALIBRATION\_FACTOR}}$$

Portanto, aplicando uma massa conhecida $m_{\text{ref}}$ (em kg) no mesmo sentido e caminho mecânico da preensão:

$$\text{CALIBRATION\_FACTOR} = \frac{\overline{\text{raw}}_{\text{carga}} - \overline{\text{raw}}_{\text{zero}}}{m_{\text{ref}}}$$

### 5.2. Exemplo Real do Hardware Atual e Convenção de Sinal
Na calibração executada no sensor físico do projeto (`m_ref = 3,472 kg`, com folga inferior livre na célula de carga):
- $\overline{\text{raw}}_{\text{zero}} = -479112{,}6$
- $\overline{\text{raw}}_{\text{carga}} = -824275{,}7$
- $\Delta\text{raw} = -345163{,}1\text{ contagens}$
- $\text{CALIBRATION\_FACTOR} = \frac{-345163{,}1}{3{,}472} = -99413{,}3203\text{ contagens/kg}$

**Convenção de sinal:** o sinal de $\Delta\text{raw}$ é sempre preservado em `CALIBRATION_FACTOR`. Como no dinamômetro montado o aperto reduz o valor bruto ($\Delta\text{raw} < 0$), o `CALIBRATION_FACTOR` é negativo — e, na divisão $\frac{\text{negativo}}{\text{negativo}}$, a força de preensão resulta diretamente em valor **positivo** sem depender de `fabs()`.

### 5.3. Como a Rotina de Calibração Garante um Fator Confiável
Em [hx711_calibration.ino](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/calibration/hx711_calibration/hx711_calibration.ino):
- Descarta `1` amostra inicial (*flush stale*) antes de coletar `30` amostras válidas sem carga e `30` com carga.
- Usa **média aparada** (descarta os 20% menores e 20% maiores valores) em vez de média simples, blindando o fator contra picos durante a calibração.
- Valida timeout do HX711, saturação (`±8.380.000` ou valor travado), estabilidade (amplitude e desvio padrão), massa `> 0` e variação mínima (`>= 1000` contagens e `>= 5×` o desvio padrão).
- Verifica imediatamente o fator via `scale.get_units(1)` **sem `fabs()`** e permite simular a janela de pico de 5 s (`P`) antes de gravar o firmware principal.
- O fator final é gravado manualmente em [firmware/esp32/src/main.cpp](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/src/main.cpp#L61) (`float CALIBRATION_FACTOR = -99413.3203;`), pois o projeto ainda não usa persistência em NVS/EEPROM.

---

## 6. Camada 4 — Pipeline de Filtragem Digital e Tara Robusta (`hx711_filter.h`)

A leitura crua de 1 amostra (`scale.get_units(1)`) com `fabs()` é vulnerável a três falhas clássicas em dinamômetros ESP32 + BLE:
1. **Picos isolados** (interferência RF do BLE, acoplamento de alimentação ou pulso interrompido) ficam travados como pico máximo de 5 s.
2. **Rebotes ou derivas negativas** (ex.: `-0.49 kg` ao soltar a força) viravam valores positivos falsos com `fabs()`.
3. **Picos durante a tara** deslocavam o `OFFSET` por toda a medição quando `scale.tare()` usava média aritmética simples.

Para resolver os três pontos em software, [hx711_filter.h](file:///c:/Users/Viktor/Área%20de%20Trabalho/DynaTech/firmware/esp32/include/hx711_filter.h) implementa o pipeline abaixo:

```mermaid
flowchart TD
    A["Amostra bruta scale.read()"] --> B{"isValidHx711Raw(raw)<br/>raw != -1 e |raw| < 8.380.000?"}
    B -->|"Não"| R["Descarta amostra<br/>(++rejectedCount)"]
    B -->|"Sim"| C["Buffer Circular (5 amostras)<br/>Pré-preenchido com OFFSET na tara"]
    C --> D["Mediana Deslizante de 5 Amostras<br/>Elimina 100% de 1 ou 2 picos seguidos"]
    D --> E["Conversão Linear com Sinal<br/>medianKg = (medianRaw - OFFSET) / SCALE"]
    E --> F{"Inovação |medianKg - kalmanKg|<br/>> 1.20 kg?"}
    F -->|"Não (repouso / pico estável)"| G1["Kalman 1D: Q = 0.02, R = 0.25<br/>Forte suavização (K ~ 0.25)"]
    F -->|"Sim (rampa real pós-mediana)"| G2["Kalman 1D: Q = 1.50, R = 0.25<br/>Rastreio rápido (K >= 0.86)"]
    G1 --> H["Atualiza kalmanKg e covariância P"]
    G2 --> H
    H --> I["Corte em Zero (sem fabs)<br/>kalmanKg < 0 -> 0.0 kg"]
    I --> J["Zona Morta<br/>force < 0.25 kg -> 0.0 kg"]
    J --> K["Saída Final currentForce (kg)"]
```

### 6.1. Por Que Mediana de 5 + Kalman 1D Adaptativo?
- **Etapa 1 — Tara Robusta (`robustTareHx711`):** descarta `2` amostras iniciais, coleta amostras válidas com `wait_ready_timeout(1500 ms)` (`15` no boot, `11` no início de cada medição), rejeita leituras inválidas ou tudo-zero, ordena, descarta os **25% menores e 25% maiores** e calcula a média do núcleo central.
- **Etapa 2 — Validação de Barramento (`isValidHx711Raw`):** impede que falhas elétricas de clock (`-1` / `0xFFFFFF`) ou saturação do ADC (`±8.380.000`) entrem no filtro.
- **Etapa 3 — Mediana Deslizante de 5 Amostras (`HX711_MEDIAN_WINDOW = 5`):** uma mediana de 5 elementos rejeita **até 2 picos consecutivos de qualquer amplitude** (mesmo +100 kg), sem distorcer degraus reais de força. Como a janela é pré-preenchida com `lastTareOffset` em `forceFilter.reset()`, mesmo um pico na amostra nº 1 da medição é bloqueado.
- **Etapa 4 — Filtro de Kalman 1D Adaptativo:**
  $$P_k^- = P_{k-1} + Q, \qquad K_k = \frac{P_k^-}{P_k^- + R}, \qquad \hat{x}_k = \hat{x}_{k-1} + K_k(z_k - \hat{x}_{k-1}), \qquad P_k = (1 - K_k)P_k^-$$
  - Quando o sensor está parado ou mantendo o pico (`|z_k - \hat{x}_{k-1}| \le 1{,}20\text{ kg}`), usa $Q = 0{,}02$ e $R = 0{,}25$ (ganho estacionário $K \approx 0{,}25$), amortecendo fortemente oscilações lentas de repouso.
  - Quando ocorre um aperto real rápido (já validado pela mediana de 5, logo não é pico espúrio), a inovação ultrapassa `1,20 kg` e $Q$ sobe para `1,50` ($K \ge 0{,}86$), atingindo **>99,5% do pico real em ~3 amostras** (~0,3 s em 10 Hz ou ~37 ms em 80 Hz).
- **Etapa 5 — Corte em Zero e Zona Morta (`0.25 kg`):** valores negativos são zerados (sem `fabs()`), eliminando picos falsos de rebote ao soltar o dinamômetro; valores positivos abaixo de `0.25 kg` são suprimidos para manter o mostrador estável em `0.0 kg`.

### 6.2. Referência de Constantes e Símbolos de Leitura

| Arquivo | Símbolo | Valor | Papel |
| :--- | :--- | :---: | :--- |
| `hx711_config.h` | `HX711_DOUT` / `HX711_SCK` / `HX711_GAIN` | `15` / `16` / `128` | Pinos do HX711 e ganho do Canal A. |
| `hx711_filter.h` | `HX711_SATURATION_LIMIT` | `8380000L` | Limite acima do qual a amostra 24 bits é considerada saturada. |
| `hx711_filter.h` | `HX711_MEDIAN_WINDOW` | `5` | Tamanho da janela circular de mediana deslizante. |
| `hx711_filter.h` | `KALMAN_R` | `0.25f` | Variância do ruído de medição (kg²). |
| `hx711_filter.h` | `KALMAN_Q_STEADY` / `KALMAN_Q_DYNAMIC` | `0.02f` / `1.50f` | Variância de processo em repouso vs. rampa dinâmica. |
| `hx711_filter.h` | `KALMAN_DYNAMIC_THRESHOLD_KG` | `1.20f` | Limiar de inovação pós-mediana que ativa rastreamento rápido. |
| `hx711_filter.h` | `FORCE_DEADZONE_KG` | `0.25f` | Zona morta abaixo da qual a força é zerada. |
| `hx711_filter.h` | `TARE_DISCARD_SAMPLES` | `2` | Leituras expurgadas antes de coletar a tara. |
| `hx711_filter.h` | `TARE_BOOT_SAMPLES` / `TARE_MEASURE_SAMPLES` | `15` / `11` | Quantidade de amostras válidas da média aparada na tara. |
| `hx711_filter.h` | `HX711_READY_TIMEOUT_MS` | `1500UL` | Tempo máximo de espera pelo HX711 (evita travamento infinito). |
| `main.cpp` | `CALIBRATION_FACTOR` (linha 61) | `-99413.3203` | Fator de escala em contagens/kg calibrado no hardware. |
| `main.cpp` | `MEASUREMENT_DURATION_MS` | `5000` | Janela de captura do pico (5 segundos). |
| `main.cpp` | `DISPLAY_UPDATE_INTERVAL_MS` | `200` | Intervalo mínimo de redesenho do OLED durante a medição (evita travar I2C). |

---

## 7. Camada 5 — Janela de 5 Segundos, Pico, OLED e BLE (`main.cpp`)

1. **Início da medição (`startMeasurement()`):** disparado pelo botão físico (`GPIO 17`) ou pelo comando BLE `"1"` em `CHAR_START_UUID` (sinalizado pela flag `volatile bleStartRequested` para evitar concorrência com o I2C/HX711 no `loop()`).
2. **Tara e reset do filtro:** acende `LED2`, exibe `"FORCA 0.0 kgf"`, executa `robustTareHx711(scale, 11)` e chama `forceFilter.reset(lastTareOffset)`. **O dinamômetro precisa estar sem força aplicada durante esse instante.**
3. **Início do cronômetro:** só após o fim da tara o firmware salva `measurementStartTime = millis()` e notifica `CHAR_STATUS_UUID = "1"`.
4. **Loop de aquisição (`5000 ms`, com `delay(2)`):**
   - Sempre que `scale.is_ready()`, lê `scale.read()` e passa por `forceFilter.pushRaw(raw, lastTareOffset, CALIBRATION_FACTOR, currentForce)`.
   - Se a amostra for válida, atualiza `maxForceDetected = max(maxForceDetected, currentForce)`.
   - **BLE ao vivo (`100 ms`):** formata `currentForce` com `dtostrf(currentForce, 1, 2, liveStr)` e notifica `CHAR_LIVE_UUID`.
   - **Display OLED (`200 ms` e variação `>= 0.05 kg`):** limita escritas I2C para não desperdiçar ciclos de leitura do HX711.
5. **Encerramento:** após `5000 ms`, imprime no Serial o pico e o total de amostras válidas/descartadas, envia `maxForceDetected` em `CHAR_RESULT_UUID`, envia `"0"` em `CHAR_STATUS_UUID` e exibe `"PICO MAX"` no OLED por `10 s`.

---

## 8. Camada 6 — Do BLE à Tela do App e ao Banco de Dados

1. **`BleService.ts` (`apps/mobile/src/services/ble/BleService.ts`):** recebe notificações das três características (`CHAR_STATUS_UUID`, `CHAR_LIVE_UUID`, `CHAR_RESULT_UUID`), decodifica o `DataView` com `dataViewToText()` e converte `LIVE`/`RESULT` com `parseFloat()`.
2. **`MeasurementScreen.tsx` (`apps/mobile/src/screens/MeasurementScreen.tsx`):**
   - Ao escolher a mão (`Esquerda` ou `Direita`), transita para `LiveStep` após `350 ms` e chama `BleService.startMeasurement()` automaticamente `400 ms` depois (~`750 ms` no total).
   - Exibe a força em tempo real (`reading.toFixed(1)` kgf) no medidor circular (escala `0–60 kgf`) e, ao chegar `CHAR_RESULT_UUID`, transita para `ResultStep` exibindo `peak.toFixed(1)` kgf com som e vibração.
   - *(Observação: os cartões auxiliares "Média" e "Mínimo" em `ResultStep` são estimativas visuais calculadas como `peak * 0.82` e `peak * 0.4`, não estatísticas brutas do sensor.)*
3. **Back-end Spring Boot + MySQL (`api.ts`, `ResultController.java`, `ResultService.java`):** acionado apenas quando o usuário toca em **"Salvar medição"**, enviando `POST /api/result/create` com `palmMaxD` ou `palmMaxE` (`Number(peak.toFixed(1))`).

---

## 9. Pesquisa Comparativa: Abordagens Mais Robustas e Projetos Semelhantes

A tabela abaixo resume as técnicas encontradas em bibliotecas maduras de HX711 e projetos open-source semelhantes de dinamômetros BLE com ESP32:

| Projeto / Biblioteca | Abordagem Principal | Pontos Fortes | Limitações / Observações no ESP32 |
| :--- | :--- | :--- | :--- |
| **`bogde/HX711` v0.7.5** *(usada no DynaTech)* | Bit-banging com `shiftInSlow` + `portENTER_CRITICAL` | Simples, estável nos Cores 2.x e 3.x, compatível com pinos atuais (`15`/`16`) | Sem filtros nativos; `tare()`/`read_average()` bloqueantes se chamados diretamente (contornados por `hx711_filter.h`) |
| **`olkal/HX711_ADC`** | Buffer circular com `IGN_HIGH_SAMPLE` / `IGN_LOW_SAMPLE` (média aparada) + `attachInterrupt` opcional em `DOUT` | Ótima rejeição de extremos e leitura não bloqueante contínua | Chamar leitura/bit-banging dentro de ISR no ESP32 pode disparar Watchdog; além disso, os 24 bits deslocados em `DOUT` geram bordas `FALLING` espúrias se a interrupção não for desabilitada durante a leitura |
| **`RobTillaart/HX711`** | `read_median()`, `read_medavg()` (média aparada) e flag `fastProcessor` | Excelente coleção de modos estatísticos embutidos | Ainda usa bit-banging GPIO; recursos estatísticos equivalentes já foram trazidos para `hx711_filter.h` sem trocar a dependência do projeto |
| **`flrs/HampelFilter`** | Filtro de Hampel (detecção adaptativa de outliers via MAD — *Median Absolute Deviation*) | Preserva degraus reais enquanto substitui picos isolados pela mediana | Em janela de 5 amostras, a mediana deslizante + Kalman adaptativo já entrega rejeição equivalente de 1–2 picos com menor custo computacional |
| **`szbeni/forcegauge`** *(GitHub)* | Dinamômetro de escalada ESP32-C3 + HX711 + BLE (Tindeq/Climbro) + WebApp | Referência direta de dinamômetro BLE portátil; enfatiza taxa de amostragem (`80 Hz` vs `10 Hz`) e filtragem para gráficos de força | Exige atenção especial ao compartilhamento de CPU entre Wi-Fi/BLE e polling do HX711 |
| **`FilMarini/bigbanger`** *(GitHub)* | Dinamômetro ESP32 + HX711 compatível com API Tindeq Progressor (MicroPython/Rust) | Calibração em dois pontos gerenciada no próprio dispositivo | Arquitetura em Rust/MicroPython diferente do stack Arduino/PlatformIO do DynaTech |
| **`kesyog/hangman` & `Crimpdeq`** *(GitHub)* | Dinamômetros BLE de escalada com HX711 / ADS1230 / **ADS1220** | Migração para ADC SPI ratiométrico (`ADS1220`) elimina bit-banging e aumenta precisão/taxa de amostragem | Exige troca do hardware (substituição do módulo HX711 por placa ADS1220) |
| **Drivers via SPI / RMT** *(ex.: `crjeder/hx711_spi`, periférico RMT do ESP32)* | Gera os 25 pulsos de `PD_SCK` em hardware (SPI/RMT) sem desabilitar interrupções da CPU | Elimina 100% do `portENTER_CRITICAL` e do risco do limite de 60 µs sob carga intensa de BLE/Wi-Fi | Código específico de versão do ESP-IDF (API RMT mudou entre Core 2.x e 3.x) ou restrição de pinos SPI |

### O Que Foi Aproveitado Agora no DynaTech
- **Expurgo de leitura *stale* do registrador interno do HX711** (descarte contínuo em modo ocioso + 2 descartes no início de cada tara).
- **Tara robusta por média aparada** com timeout (`robustTareHx711`, conceito equivalente ao `IGN_HIGH`/`IGN_LOW` do `HX711_ADC` e `medavg` do `RobTillaart/HX711`).
- **Filtro híbrido Mediana Deslizante (5) + Kalman 1D Adaptativo** (padrão usado em dinamômetros digitais ESP32 + BLE para combinar imunidade a picos com resposta rápida na preensão máxima).
- **Remoção de `fabs()`**, substituído por corte em `0.0 kg` + zona morta `0.25 kg`.
- **Desacoplamento da taxa do OLED I2C (`200 ms`)** e polling mais ágil (`delay(2)`) durante a medição, mais **medição da taxa real em Hz** na rotina de calibração.

### Evoluções Futuras Opcionais (Caso o Projeto Cresça)
1. **Persistência do fator em NVS (`Preferences.h` do ESP32):** salvar `CALIBRATION_FACTOR` na flash interna, permitindo calibrar via Serial ou comando BLE sem precisar recompilar `main.cpp`.
2. **Driver por periférico RMT/SPI ou Task FreeRTOS dedicada:** útil caso o HX711 seja migrado para **80 Hz** junto com alta taxa de notificações BLE/Wi-Fi simultâneas.
3. **Calibração multiponto (regressão linear / tabela por trechos):** útil se, em testes com múltiplas massas (ex.: 5 kg, 20 kg, 50 kg), a estrutura mecânica apresentar não-linearidade.
4. **Revisão de hardware com ADC SPI dedicado (ex.: `ADS1220` ou `ADS1232`):** alternativa profissional usada em projetos como o *Crimpdeq* quando se busca maior imunidade a ruído e taxas acima de 80 Hz sem bit-banging.
