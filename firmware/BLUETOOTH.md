# Funcionamento da Conexão Bluetooth (BLE) — Placa (ESP32) + Software (App DynaTech)

Este documento explica **do zero** como funciona toda a comunicação Bluetooth do projeto **DynaTech**, cobrindo o hardware/firmware na placa **ESP32**, o contrato de comunicação compartilhado, a camada nativa **Android/Capacitor** e o **front-end React** do aplicativo mobile.

---

## 1. Conceitos Fundamentais (Do Zero)

### 1.1. Bluetooth Low Energy (BLE) vs. Bluetooth Clássico

O DynaTech **não** utiliza Bluetooth Clássico (SPP/Serial/RFCOMM). Ele utiliza **Bluetooth Low Energy (BLE)**, operando sobre o perfil **GATT** (*Generic Attribute Profile*).

Diferenças práticas importantes no projeto:
- **Não exige pareamento manual nas configurações do Android (sem PIN):** o aplicativo se conecta diretamente ao ESP32 usando o protocolo GATT.
- **Comunicação orientada a atributos (Serviços e Características):** em vez de um fluxo contínuo de bytes como uma porta serial, os dados são organizados em "gavetas" identificadas por **UUIDs** de 128 bits.
- **Baixo consumo e baixa latência:** ideal para enviar pacotes pequenos de telemetria (como a força em `kgf` a cada `100 ms`).

### 1.2. Papéis na Arquitetura GATT

Na comunicação BLE do DynaTech existem dois papéis fixos:

| Lado | Papel BLE | Tecnologia | Responsabilidade |
| :--- | :--- | :--- | :--- |
| **Placa (ESP32)** | **Periférico / Servidor GATT** (`BLEServer`) | C++ / Arduino Framework (`BLEDevice`, `BLEServer`, `BLEUtils`, `BLE2902`) via PlatformIO | Anuncia sua presença (*Advertising*), hospeda o Serviço e as Características GATT, recebe comandos de escrita e envia notificações com as leituras da célula de carga (HX711). |
| **App Mobile** | **Central / Cliente GATT** (`BleClient`) | React 18 + TypeScript + Capacitor 8 + `@capacitor-community/bluetooth-le` | Escaneia dispositivos próximos filtrando pelo UUID do serviço, conecta-se ao ESP32 escolhido, assina as notificações e envia o comando para iniciar a medição. |

### 1.3. Glossário Rápido de BLE Usado no Código

- **UUID (128 bits):** identificador único global (ex.: `4fafc201-1fb5-459e-8fcc-c5c9c331914b`) usado para que o app e o ESP32 saibam exatamente qual serviço e qual característica estão acessando. **Precisam ser idênticos nos dois lados.**
- **Advertising (Anúncio):** pacotes de rádio transmitidos periodicamente pelo ESP32 enquanto está desconectado para anunciar que está disponível e qual serviço oferece.
- **Scan Response:** pacote auxiliar enviado pelo ESP32 quando o celular pede mais informações durante o scan (usado para enviar o nome `"Dynamometer_ESP32"`, já que um UUID de 128 bits consome grande parte dos 31 bytes do pacote de anúncio principal).
- **RSSI:** intensidade do sinal de rádio recebido, em `dBm` (valores negativos; quanto mais próximo de `0`, mais forte o sinal — ex.: `-55 dBm` é forte, `-90 dBm` é fraco).
- **Service (Serviço):** agrupador lógico de características relacionadas (no DynaTech existe 1 serviço principal).
- **Characteristic (Característica):** canal individual de dados dentro do serviço. Cada característica possui propriedades:
  - `WRITE`: o app escreve um valor na placa.
  - `READ`: o app pode ler sob demanda o último valor armazenado na placa.
  - `NOTIFY`: a placa envia (*push*) o novo valor automaticamente para o app sempre que ele mudar, sem o app precisar ficar perguntando (*polling*).
- **Descritor `BLE2902` (CCCD — *Client Characteristic Configuration Descriptor*, UUID `0x2902`):** metadado obrigatório em toda característica com `NOTIFY`. É nele que o app escreve internamente ao chamar `startNotifications(...)` para avisar a placa: *"pode começar a me enviar notificações desta característica"*.

### 1.4. Arquitetura Geral

```mermaid
flowchart LR
    subgraph Hardware["Placa Dinamômetro (ESP32)"]
        HX["Célula de Carga + HX711<br/>(DT=15, SCK=16)"] --> LOOP["loop() Arduino"]
        BTN["Botão Físico<br/>(GPIO 17)"] --> LOOP
        LOOP --> OLED["Display OLED SH1106<br/>(I2C SDA=21, SCL=22)"]
        LOOP --> LEDS["LED1 (GPIO 18: BLE)<br/>LED2 (GPIO 19: Medição)"]
        LOOP <-->|"Flags volatile"| BLE_SRV["Servidor GATT BLE<br/>(BLEServer / FreeRTOS)"]
    end

    BLE_SRV <==>|"Rádio BLE 2.4 GHz<br/>1 Service · 4 Characteristics"| CAP["@capacitor-community/bluetooth-le<br/>(Bridge Nativa Android)"]

    subgraph Software["Aplicativo Mobile (React + Capacitor)"]
        CAP <--> SVC["BleService.ts<br/>(Singleton Estático)"]
        CFG["@dynatech/shared<br/>BleConfig.ts (UUIDs)"] -.-> SVC
        SVC <--> PAIR["PairingScreen.tsx<br/>(Scan e Conexão)"]
        SVC <--> MEAS["MeasurementScreen.tsx<br/>(Medição em Tempo Real)"]
        SVC <--> HOME["ProfessionalHomeScreen.tsx<br/>(Badge e Alertas)"]
        SVC <--> SET["GeneralSettingsScreen.tsx<br/>(Status e Permissões)"]
        MEAS --> API["api.ts -> Backend Java/MySQL"]
    end
```

---

## 2. Onde Cada Parte Está no Repositório

| Camada | Arquivo | Papel na Comunicação Bluetooth |
| :--- | :--- | :--- |
| **Firmware (ESP32)** | `firmware/esp32/src/main.cpp` | Implementa o servidor BLE GATT, advertising, callbacks de conexão/escrita, leitura do HX711, notificações de status/live/resultado e feedback em LEDs e OLED. |
| **Build Firmware** | `firmware/esp32/platformio.ini` | Configura o ambiente `esp32dev` (`platform = espressif32`, `framework = arduino`), que já inclui nativamente a pilha BLE do ESP32 Arduino Core. |
| **Contrato Compartilhado** | `shared/src/ble/BleConfig.ts` (exportado em `shared/src/index.ts`) | Centraliza `DEVICE_NAME` e os 5 UUIDs (serviço + 4 características) consumidos pelo front-end via pacote `@dynatech/shared`. |
| **Serviço BLE (Front-end)** | `apps/mobile/src/services/ble/BleService.ts` | Classe estática que encapsula o plugin `@capacitor-community/bluetooth-le`, gerencia scan, conexão, envio de comando, recebimento de notificações, conversão `DataView ↔ string` e disparo de callbacks. |
| **Tela de Pareamento** | `apps/mobile/src/screens/PairingScreen.tsx` | Verifica se o Bluetooth está ligado, inicia/para o scan, lista dispositivos com força de sinal (RSSI) e executa a conexão ao dispositivo selecionado. |
| **Tela de Medição** | `apps/mobile/src/screens/MeasurementScreen.tsx` | Bloqueia acesso se desconectado, escuta `live`, `status`, `result` e `disconnect`, envia o comando de início (`"1"`), exibe gráfico circular em tempo real e salva o pico final na API. |
| **Tela Inicial (Profissional)** | `apps/mobile/src/screens/ProfessionalHomeScreen.tsx` | Exibe o selo de status (`Conectado` / `Desconectado · Toque para parear`), abre o pareamento e gera notificações no app caso a conexão caia ou o Bluetooth seja desativado. |
| **Configurações Gerais** | `apps/mobile/src/screens/GeneralSettingsScreen.tsx` | Mostra se o dinamômetro está conectado/desconectado, oferece atalho para pareamento e verifica/solicita permissão de Bluetooth diretamente via `BleClient`. |
| **Navegação Principal** | `apps/mobile/src/App.tsx` | Roteia para `PairingScreen` (após o tutorial inicial ou como subtela a partir da Home/Configurações) e para `MeasurementScreen` (a partir da tela de Pacientes). |
| **Manifesto Android** | `apps/mobile/android/app/src/main/AndroidManifest.xml` | Declara as permissões nativas de Bluetooth e localização exigidas pelo sistema operacional Android para scan e conexão BLE. |
| **Dependências Mobile** | `apps/mobile/package.json` | Declara `@capacitor-community/bluetooth-le` (`^8.1.3`) e `@dynatech/shared`. |

---

## 3. Contrato GATT: Onde o App se Conecta e Protocolo de Dados

### 3.1. Identificação do Dispositivo

- **Nome anunciado (Advertising / Scan Response):** `Dynamometer_ESP32`
- **UUID do Serviço Principal (`SERVICE_UUID`):** `4fafc201-1fb5-459e-8fcc-c5c9c331914b`

> **Como o app encontra a placa correta?**  
> O scan no front-end (`BleClient.requestLEScan({ services: [BLE_CONFIG.SERVICE_UUID] })`) **filtra pelo `SERVICE_UUID`**, e não pelo nome. Isso garante que apenas dispositivos que anunciam exatamente o serviço do DynaTech apareçam na lista da tela de pareamento, evitando listar fones, relógios ou TVs próximas.  
> **Atenção:** no Capacitor BLE (`shared/src/ble/BleConfig.ts`), todos os UUIDs devem ficar em **letras minúsculas**.

### 3.2. Mapa Completo do Serviço e das 4 Características

Todas as características pertencem ao mesmo serviço `4fafc201-1fb5-459e-8fcc-c5c9c331914b`:

| Nome Lógico | UUID | Direção | Propriedades GATT | Descritor `BLE2902` | Formato do Payload (ASCII / UTF-8) | Quando é Usada |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **START** (`CHAR_START_UUID`) | `beb5483e-36e1-4688-b7f5-ea07361b26a8` | App → ESP32 | `WRITE` | Não | `"1"` (`0x31`) | Enviado pelo app ao iniciar uma nova medição. Qualquer valor diferente de `'1'` no primeiro byte é ignorado. |
| **STATUS** (`CHAR_STATUS_UUID`) | `f24b2f29-2d3b-4ab2-8e3d-71b315264b97` | ESP32 → App | `READ` \| `NOTIFY` | Sim | `"0"` (Idle / Parado) ou `"1"` (Medindo) | Inicializa em `"0"`. Muda para `"1"` no início da medição (após a tara) e retorna para `"0"` ao fim dos 5 segundos. |
| **LIVE** (`CHAR_LIVE_UUID`) | `b2a1a8c3-f6d2-43d9-93b5-3d5f1d48ab11` | ESP32 → App | `NOTIFY` | Sim | Número decimal com 2 casas em texto, ex.: `"18.45"` (`kgf`) | Enviado continuamente a cada **100 ms** (~10 Hz) enquanto `isMeasuring == true`, atualizando o mostrador em tempo real no app. |
| **RESULT** (`CHAR_RESULT_UUID`) | `8a21136d-14a9-4672-886b-56832db7d519` | ESP32 → App | `READ` \| `NOTIFY` | Sim | Número decimal com 2 casas em texto, ex.: `"45.20"` (`kgf`) | Enviado **uma única vez** ao término dos 5 segundos, contendo o maior valor (`maxForceDetected`) registrado durante toda a janela de medição. |

### 3.3. Serialização e Tamanho de Pacote (MTU)

- **No ESP32:** valores `float` são convertidos para string ASCII com `dtostrf(valor, 1, 2, buffer)` (1 caractere mínimo de largura, 2 casas decimais) e gravados via `pChar->setValue(buffer)` seguido de `pChar->notify()`.
- **No App:**
  - Envio (`App → ESP32`): `textToDataView('1')` transforma a string em um `DataView` de bytes UTF-8 para `BleClient.write(...)`.
  - Recebimento (`ESP32 → App`): `dataViewToText(value)` converte o `DataView` recebido em string; em `RESULT` e `LIVE` aplica-se `parseFloat(...)` e em `STATUS` compara-se `statusStr === '1'`.
- **MTU:** todos os payloads têm entre **1 e 6 bytes** (ex.: `"1"`, `"45.20"`), cabendo com folga no payload útil padrão do BLE (**20 bytes** para MTU padrão de 23 bytes), sem necessidade de fragmentação nem negociação de MTU estendida.

---

## 4. Fluxo Completo Passo a Passo (Da Ligação da Placa ao Resultado)

### 4.1. Diagrama de Sequência

```mermaid
sequenceDiagram
    autonumber
    participant User as Usuário
    participant App as App Mobile (React + BleService)
    participant Cap as Capacitor BLE (Android)
    participant ESP as ESP32 (Firmware BLE + HX711)

    Note over ESP: Boot: setup() inicializa OLED, HX711,<br/>cria BLEServer/Service/4 Chars e inicia Advertising<br/>LED1 piscando (1s ON / 1s OFF) · OLED: "BLE: Aguardando"

    User->>App: Abre PairingScreen
    App->>Cap: BleClient.initialize({ androidNeverForLocation: true })
    App->>Cap: BleClient.isEnabled()
    Cap-->>App: true
    App->>Cap: BleClient.requestLEScan({ services: [SERVICE_UUID] })
    ESP-->>Cap: Pacote Advertising (SERVICE_UUID) + Scan Response ("Dynamometer_ESP32")
    Cap-->>App: Callback onDeviceFound(device, rssi)
    App-->>User: Exibe card "Dynamometer_ESP32" + sinal (RSSI)

    User->>App: Toca em "Conectar"
    App->>Cap: BleClient.stopLEScan()
    App->>Cap: BleClient.connect(device.deviceId, onDisconnect)
    Cap->>ESP: Conexão GATT estabelecida
    ESP->>ESP: MyServerCallbacks::onConnect()<br/>deviceConnected = true; idleRefreshRequested = true
    Note over ESP: loop(): LED1 fica aceso fixo · OLED: "BLE: Conectado"
    Cap-->>App: Conectado (dispara onConnectionStateChange(true))

    App->>Cap: startNotifications(CHAR_RESULT_UUID) [habilita BLE2902]
    App->>Cap: startNotifications(CHAR_STATUS_UUID) [habilita BLE2902]
    App->>Cap: startNotifications(CHAR_LIVE_UUID)   [habilita BLE2902]
    App-->>User: Feedback sonoro + vibração e navega para o app

    User->>App: Seleciona paciente -> Nova medição -> Escolhe mão (E/D)
    App->>Cap: BleClient.write(CHAR_START_UUID, textToDataView("1"))
    Cap->>ESP: GATT Write "1" em CHAR_START_UUID
    ESP->>ESP: StartMeasurementCallbacks::onWrite()<br/>bleStartRequested = true

    Note over ESP: loop() detecta bleStartRequested:<br/>chama startMeasurement() -> scale.tare(), LED2 ON
    ESP-->>Cap: Notify CHAR_STATUS_UUID = "1"
    Cap-->>App: onStatus(true) -> inicia contagem regressiva 5s

    loop A cada 100 ms durante 5000 ms (5s)
        ESP->>ESP: Lê HX711 (scale.get_units(1)), fabs(), deadzone < 0.2 kg, atualiza maxForceDetected
        ESP-->>Cap: Notify CHAR_LIVE_UUID = "XX.XX"
        Cap-->>App: onLiveUpdate(currentKg) -> atualiza medidor circular
    end

    Note over ESP: Passaram 5000 ms: isMeasuring = false
    ESP-->>Cap: Notify CHAR_RESULT_UUID = "maxForceDetected"
    ESP-->>Cap: Notify CHAR_STATUS_UUID = "0"
    Note over ESP: OLED exibe "PICO MAX" por 10s · LED2 OFF
    Cap-->>App: onResult(finalPeak) -> muda para ResultStep + som/vibração
    Cap-->>App: onStatus(false) -> para timer

    opt Se o dispositivo desconectar (fora de alcance, desligado ou BT off)
        ESP->>ESP: MyServerCallbacks::onDisconnect()<br/>deviceConnected = false; BLEDevice::startAdvertising()
        Cap-->>App: handleDisconnect(deviceId)<br/>device = null; dispara onConnectionStateChange(false) e onDisconnect()
    end
```

### 4.2. Detalhamento de Cada Fase

#### Fase 1 — Boot e Advertising na Placa (`firmware/esp32/src/main.cpp`, função `setup()`)
1. Inicializa a porta serial (`115200` bps), os GPIOs do botão (`BUTTON_PIN = 17` com autodetecção de polaridade pull-down/pull-up) e dos LEDs (`LED1_PIN = 18`, `LED2_PIN = 19`).
2. Inicializa o display OLED SH1106 (I2C: `SDA = 21`, `SCL = 22`, endereço `0x3C`) e desenha a tela inicial com `"BLE: Aguardando"`.
3. Inicializa o conversor da célula de carga `HX711` (`DOUT = 15`, `SCK = 16`, `GAIN = 128`), aplica `CALIBRATION_FACTOR` e executa `scale.tare()`.
4. Inicializa a pilha BLE chamando `BLEDevice::init("Dynamometer_ESP32")`.
5. Cria o servidor GATT (`pServer = BLEDevice::createServer()`) e associa `MyServerCallbacks` para reagir a eventos de conexão e desconexão.
6. Cria o serviço principal (`pService = pServer->createService(SERVICE_UUID)`).
7. Cria as 4 características GATT dentro do serviço:
   - `pCharStart` (`PROPERTY_WRITE`) com `StartMeasurementCallbacks`.
   - `pCharResult` (`PROPERTY_READ | PROPERTY_NOTIFY`) + `new BLE2902()`.
   - `pCharStatus` (`PROPERTY_READ | PROPERTY_NOTIFY`) + `new BLE2902()` + valor inicial `"0"`.
   - `pCharLive` (`PROPERTY_NOTIFY`) + `new BLE2902()`.
8. Inicia o serviço com `pService->start()`.
9. Configura o anúncio (`BLEAdvertising *pAdvertising = BLEDevice::getAdvertising()`):
   - `addServiceUUID(SERVICE_UUID)`: inclui o UUID do serviço no pacote de advertising para que o filtro do app o encontre.
   - `setScanResponse(true)`: habilita o pacote de resposta de scan (onde vai o nome do dispositivo).
   - `setMinPreferred(0x06)` e `setMinPreferred(0x12)`: sugere parâmetros de intervalo de conexão BLE compatíveis inclusive com iOS (Nota: na biblioteca ESP32 BLE, a segunda chamada sobrescreve o valor mínimo preferido com `0x12` = `22.5 ms`).
10. Chama `BLEDevice::startAdvertising()`. A partir daqui o ESP32 está visível no ar e `LED1` pisca a cada `1000 ms`.

#### Fase 2 — Inicialização e Verificação do Adaptador no App
- Quando o usuário entra em `PairingScreen.tsx`, o `useEffect` executa `BleService.isBluetoothEnabled()`.
- Esse método chama `BleClient.initialize({ androidNeverForLocation: true })` (informa ao plugin Capacitor no Android 12+ que o scan BLE não será usado para derivar localização física, alinhado à flag `neverForLocation` do `AndroidManifest.xml`) e depois `BleClient.isEnabled()`.
- Se o Bluetooth do celular estiver desligado, a tela exibe o aviso de erro e o botão **"Já ativei (Tentar novamente)"** para repetir o fluxo.
- Na tela `GeneralSettingsScreen.tsx`, `checkPerms()` e `handleRequestBt()` também invocam `BleClient.initialize()` e `BleClient.isEnabled()` para checar/solicitar permissões e exibir o estado (`"Ligado / Permitido"`, `"Desligado"` ou `"Negado ou Sem Suporte"`).

#### Fase 3 — Descoberta (Scan) no App
- Com o Bluetooth ligado, `PairingScreen.tsx` chama `BleService.startScan(callback)`.
- Internamente, `BleService` chama `BleClient.requestLEScan({ services: [BLE_CONFIG.SERVICE_UUID] }, ...)`.
- Toda vez que o rádio do celular recebe um pacote de advertising compatível com `SERVICE_UUID`, o callback recebe:
  - `result.device` (`BleDevice`, contendo `deviceId` — endereço MAC BLE no Android — e `name` — `"Dynamometer_ESP32"`).
  - `result.rssi` (ou `-100` como fallback).
- A tela mantém o array `devices` sem duplicatas (atualizando apenas o `rssi` se o mesmo `deviceId` já foi detectado) e classifica visualmente o sinal:
  - `rssi > -60 dBm`: **Forte**
  - `-80 < rssi <= -60 dBm`: **Médio**
  - `rssi <= -80 dBm`: **Fraco**
- Quando o usuário sai da `PairingScreen`, o cleanup do `useEffect` chama `BleService.stopScan()` para economizar bateria.

#### Fase 4 — Conexão GATT e Assinatura das Notificações
Quando o usuário toca em **"Conectar"** em um card da `PairingScreen`:
1. `PairingScreen` para o scan (`BleService.stopScan()`) para evitar conflito de rádio durante a conexão.
2. Chama `BleService.connectToDevice(device)`:
   - Executa `BleClient.connect(device.deviceId, (dId) => this.handleDisconnect(dId))`, estabelecendo o link GATT e registrando o handler de queda de conexão.
   - Armazena a referência em `BleService.device = device`.
   - Notifica todas as telas inscritas em `onConnectionStateChange` com `true`.
   - Assina as 3 características de notificação via `BleClient.startNotifications(...)` (o que escreve automaticamente no descritor `BLE2902` de cada uma no ESP32):
     1. `CHAR_RESULT_UUID` → decodifica `DataView` com `dataViewToText`, converte com `parseFloat` e chama `onResultCallback(resultKg)`.
     2. `CHAR_STATUS_UUID` → decodifica `DataView`, avalia `statusStr === '1'` e chama `onStatusCallback(isMeasuring)`.
     3. `CHAR_LIVE_UUID` → decodifica `DataView`, converte com `parseFloat` e chama `onLiveUpdateCallback(currentKg)`.
3. No lado do ESP32, `MyServerCallbacks::onConnect()` é executado imediatamente:
   - Define `deviceConnected = true` e `idleRefreshRequested = true`.
   - Na próxima iteração do `loop()`, o OLED é redesenhado mostrando `"BLE: Conectado"` e o `LED1` passa a ficar aceso fixo.
4. No app, `playPairingFeedback(sound, vibration)` dispara vibração dupla (`@capacitor/haptics`) e som ascendente via Web Audio API, adiciona uma notificação interna ("Dispositivo conectado") e avança a navegação.

#### Fase 5 — Ciclo de Medição (5 segundos)
Uma medição pode ser iniciada de **duas formas**, ambas executando a mesma função `startMeasurement()` no ESP32:
1. **Via App (remoto):** em `MeasurementScreen.tsx`, ao escolher a mão (`left` ou `right`), o app avança para `step = "live"` e chama `startRun()` após um pequeno atraso (`350 ms + 400 ms`), ou quando o usuário toca no botão **"Iniciar"**. `startRun()` zera os estados locais e chama `BleService.startMeasurement()`, que executa `BleClient.write(deviceId, SERVICE_UUID, CHAR_START_UUID, textToDataView('1'))`. No ESP32, `StartMeasurementCallbacks::onWrite()` valida `rxValue.length() > 0 && rxValue[0] == '1' && !isMeasuring` e seta `bleStartRequested = true`.
2. **Via Botão Físico na Placa:** pressionar o botão no pino `BUTTON_PIN` (`GPIO 17`) enquanto `!isMeasuring` dispara diretamente `startMeasurement()` no `loop()`. Se o app estiver conectado na `MeasurementScreen`, ele receberá normalmente as notificações de status, live e resultado.

O que acontece dentro da medição:
1. **Início (`startMeasurement()` no ESP32):**
   - Seta `isMeasuring = true`, `maxForceDetected = 0.0`, `showPeak = false`, acende `LED2` e mostra `"FORCA 0.0 kgf"` no OLED.
   - Executa `scale.tare()` para zerar o peso da mão/suporte.
   - Marca `measurementStartTime = millis()` e `lastLiveUpdate = measurementStartTime`.
   - Se `deviceConnected && pCharStatus`, envia `CHAR_STATUS_UUID = "1"` via `notify()`.
   - No app, `onStatus(true)` seta `running = true` e inicia um `setInterval` de 1 segundo decrementando `secondsLeft` de `5` até `0`.
2. **Coleta e Stream em Tempo Real (durante `MEASUREMENT_DURATION_MS = 5000` ms):**
   - A cada iteração do `loop()` (com `delay(10)` no final), se `scale.is_ready()`:
     - Lê `currentForce = fabs(scale.get_units(1))` (o `fabs` compensa eventual inversão de fios/montagem da célula de carga).
     - Aplica zona morta: se `currentForce < 0.2`, força `0.0` para suprimir ruído em repouso.
     - Atualiza `maxForceDetected` se `currentForce > maxForceDetected`.
     - A cada **100 ms** (`currentTime - lastLiveUpdate >= 100`):
       - Atualiza o display OLED com a força atual.
       - Se conectado, formata `currentForce` com `dtostrf(currentForce, 1, 2, liveStr)` e envia via `pCharLive->notify()`.
       - No app, `onLiveUpdate(currentKg)` atualiza `reading` (anel SVG de 0 a `60 kgf`) e `peak` (`Math.max(p, currentKg)`).
3. **Finalização (após 5000 ms):**
   - `isMeasuring = false`.
   - Se `deviceConnected`:
     - Formata `maxForceDetected` com `dtostrf(maxForceDetected, 1, 2, resultStr)` e notifica `CHAR_RESULT_UUID`.
     - Atualiza e notifica `CHAR_STATUS_UUID = "0"`.
   - Na placa, `LED2` apaga e o OLED entra em modo `showPeak = true`, exibindo `"PICO MAX"` por `10000 ms` (`PEAK_DISPLAY_DURATION_MS`), retornando depois à tela de espera (`showIdleDisplay()`).
   - No app:
     - `onResult(finalPeak)` fixa `peak = finalPeak`, define `running = false`, limpa o `intervalRef`, muda a tela para `step = "result"` e toca o feedback sonoro/háptico de sucesso.
     - `onStatus(false)` garante que o timer seja encerrado.
     - Na etapa `ResultStep`, o profissional pode salvar a medição no back-end Java/MySQL (`api.createResult(payload)`).

#### Fase 6 — Desconexão e Reconexão
- **Na placa:** se o app desconectar, sair do alcance ou desligar o Bluetooth, o stack BLE chama `MyServerCallbacks::onDisconnect()`:
  - Define `deviceConnected = false` e `idleRefreshRequested = true`.
  - Chama imediatamente **`BLEDevice::startAdvertising()`** para que a placa volte a ser descoberta sem precisar reiniciar o ESP32.
  - No `loop()`, o OLED volta a exibir `"BLE: Aguardando"` e o `LED1` volta a piscar lento.
- **No app:** o callback de desconexão registrado em `BleClient.connect` chama `BleService.handleDisconnect(deviceId)`:
  - Limpa `this.device = null`.
  - Dispara `onConnectionStateChange(false)` para todas as telas inscritas (a `MeasurementScreen` troca imediatamente para a tela de bloqueio *"Hardware Desconectado"*; a `ProfessionalHomeScreen` atualiza o selo para vermelho e cria uma notificação *"Conexão perdida"*).
  - Dispara `onDisconnectCallback()` (na `MeasurementScreen`, interrompe o timer e exibe `alert("Conexão com o dinamômetro foi perdida!")`).

---

## 5. Concorrência no ESP32 (FreeRTOS e Flags `volatile`)

Um detalhe crítico de engenharia implementado em `firmware/esp32/src/main.cpp`:

No ESP32, o stack Bluetooth (Bluedroid) executa os callbacks `MyServerCallbacks::onConnect`, `MyServerCallbacks::onDisconnect` e `StartMeasurementCallbacks::onWrite` em uma **task separada do FreeRTOS**, diferente da task onde roda o `loop()` do Arduino.

Se um callback BLE tentasse desenhar diretamente no OLED (barramento I2C) ou ler o HX711 enquanto o `loop()` também estivesse usando esses periféricos, ocorreria **condição de corrida** (*race condition*), podendo corromper a imagem do display ou travar o barramento I2C.

Por isso o firmware adota o padrão de **sinalização por flags `volatile`**:
1. Os callbacks BLE **nunca** tocam no OLED nem no HX711 — eles apenas atualizam flags `volatile`:
   - `deviceConnected`
   - `bleStartRequested`
   - `idleRefreshRequested`
2. O qualificador `volatile` impede que o compilador otimize/cacheie essas variáveis em registradores, garantindo que o `loop()` enxergue imediatamente as alterações feitas pela task do BLE.
3. O `loop()` verifica essas flags em cada ciclo e executa com segurança `startMeasurement()` e `showIdleDisplay()`.
4. O `delay(10)` ao final do `loop()` libera a CPU periodicamente para o escalonador do FreeRTOS manter as tasks de rádio BLE responsivas.

---

## 6. Feedback Físico na Placa (LEDs e Display OLED)

| Estado BLE / Medição | `LED1` (GPIO 18 — Status BLE) | `LED2` (GPIO 19 — Medição) | Display OLED (SH1106 128x64) |
| :--- | :--- | :--- | :--- |
| Ligado, aguardando conexão | Pisca lento (`1 s` aceso / `1 s` apagado) | Apagado | Tela inicial com `"BLE: Aguardando"` |
| App conectado, em espera | Aceso fixo | Apagado | Tela inicial com `"BLE: Conectado"` |
| Medindo (via app ou botão) | Conforme conexão (fixo se conectado / piscando se offline) | Aceso fixo | `"FORCA"` + valor em tempo real (`kgf`, atualizado a cada 100 ms) |
| Pós-medição (10 segundos) | Conforme conexão | Apagado | `"PICO MAX"` + maior força detectada (`kgf`) |

---

## 7. Referência Completa de Todas as Variáveis, Constantes, Classes e Métodos

### 7.1. Firmware ESP32 (`firmware/esp32/src/main.cpp`)

#### Constantes e Macros BLE

| Identificador | Tipo / Definição | Valor | Função |
| :--- | :--- | :--- | :--- |
| `SERVICE_UUID` | `#define` (string) | `"4fafc201-1fb5-459e-8fcc-c5c9c331914b"` | UUID do serviço GATT principal anunciado pela placa. |
| `CHAR_START_UUID` | `#define` (string) | `"beb5483e-36e1-4688-b7f5-ea07361b26a8"` | UUID da característica de escrita (`WRITE`) que recebe `"1"` do app para iniciar a medição. |
| `CHAR_RESULT_UUID` | `#define` (string) | `"8a21136d-14a9-4672-886b-56832db7d519"` | UUID da característica (`READ \| NOTIFY`) que envia o pico máximo ao final dos 5 segundos. |
| `CHAR_STATUS_UUID` | `#define` (string) | `"f24b2f29-2d3b-4ab2-8e3d-71b315264b97"` | UUID da característica (`READ \| NOTIFY`) que informa o estado (`"0"` = Idle, `"1"` = Medindo). |
| `CHAR_LIVE_UUID` | `#define` (string) | `"b2a1a8c3-f6d2-43d9-93b5-3d5f1d48ab11"` | UUID da característica (`NOTIFY`) que envia a leitura em tempo real a cada 100 ms. |

#### Objetos e Ponteiros BLE

| Variável | Tipo | Escopo | Função |
| :--- | :--- | :--- | :--- |
| `pServer` | `BLEServer*` | Global | Referência ao servidor GATT criado por `BLEDevice::createServer()`. |
| `pCharResult` | `BLECharacteristic*` | Global | Ponteiro para a característica `RESULT`, usado no `loop()` para chamar `setValue()` e `notify()`. |
| `pCharStatus` | `BLECharacteristic*` | Global | Ponteiro para a característica `STATUS`, usado em `setup()`, `startMeasurement()` e no fim da medição no `loop()`. |
| `pCharLive` | `BLECharacteristic*` | Global | Ponteiro para a característica `LIVE`, usado no `loop()` a cada 100 ms para enviar leituras ao vivo. |
| `pService` | `BLEService*` | Local (`setup`) | Serviço GATT principal criado no servidor para registrar as 4 características. |
| `pCharStart` | `BLECharacteristic*` | Local (`setup`) | Característica `START` onde é anexado o callback `StartMeasurementCallbacks`. |
| `pAdvertising` | `BLEAdvertising*` | Local (`setup`) | Objeto de configuração do pacote de anúncio BLE (`addServiceUUID`, `setScanResponse`, `setMinPreferred`). |

#### Variáveis de Estado BLE, Concorrência e Medição

| Variável | Tipo | Valor Inicial | Função |
| :--- | :--- | :--- | :--- |
| `deviceConnected` | `volatile bool` | `false` | Indica se há um cliente (app) conectado via GATT. Alterada pelos callbacks BLE e lida pelo `loop()`, `updateLeds()` e `showIdleDisplay()`. |
| `bleStartRequested` | `volatile bool` | `false` | Flag levantada por `StartMeasurementCallbacks::onWrite()` ao receber `"1"`, consumida pelo `loop()` para chamar `startMeasurement()`. |
| `idleRefreshRequested` | `volatile bool` | `false` | Flag levantada em `onConnect()` e `onDisconnect()` para que o `loop()` redesenhe a tela de espera no OLED de forma segura. |
| `isMeasuring` | `volatile bool` | `false` | Controla se uma medição de 5 segundos está ativa. Evita que novos comandos BLE ou apertos de botão interrompam uma medição em andamento. |
| `measurementStartTime` | `unsigned long` | `0` | Timestamp (`millis()`) capturado logo após `scale.tare()` para cronometrar os 5 segundos. |
| `lastLiveUpdate` | `unsigned long` | `0` | Timestamp (`millis()`) do último pacote enviado em `CHAR_LIVE_UUID` e da última atualização do OLED (intervalo de `100 ms`). |
| `MEASUREMENT_DURATION_MS` | `const unsigned long` | `5000` | Duração total da janela de medição em milissegundos (5 segundos). |
| `maxForceDetected` | `float` | `0.0` | Maior força (em `kgf`) detectada na medição atual; enviada ao final via `CHAR_RESULT_UUID`. |
| `currentTime` | `unsigned long` | Local (`loop`) | Leitura atual de `millis()` durante a medição. |
| `currentForce` | `float` | Local (`loop`) | Leitura instantânea do HX711 em `kgf` após `fabs()` e filtro de zona morta (`< 0.2`). |
| `liveStr` | `char[10]` | Local (`loop`) | Buffer ASCII formatado via `dtostrf(currentForce, 1, 2, liveStr)` para envio no `CHAR_LIVE_UUID`. |
| `resultStr` | `char[10]` | Local (`loop`) | Buffer ASCII formatado via `dtostrf(maxForceDetected, 1, 2, resultStr)` para envio no `CHAR_RESULT_UUID`. |
| `rxValue` | `auto` (`std::string` ou `String`) | Local (`onWrite`) | Conteúdo recebido do app na característica `CHAR_START_UUID`. Usa `auto` para compatibilidade entre ESP32 Arduino Core 2.x e 3.x. |

#### Variáveis de Hardware Ligadas ao Feedback do Bluetooth e Aquisição

| Variável / Macro | Valor | Função |
| :--- | :--- | :--- |
| `LED1_PIN` | `18` | Pino do LED indicador de status Bluetooth (piscando = aguardando; fixo = conectado). |
| `LED2_PIN` | `19` | Pino do LED indicador de medição ativa. |
| `LED1_BLINK_INTERVAL_MS` | `1000` | Meio período do pisca do LED1 em ms (1 s aceso / 1 s apagado). |
| `led1LastToggle` / `led1BlinkState` | `0` / `false` | Controle não bloqueante do pisca do LED1 dentro de `updateLeds()`. |
| `BUTTON_PIN` | `17` | Botão físico alternativo para iniciar a medição (com `idleButtonState`, `activeButtonState`, `lastButtonState` para autodetecção de polaridade e detecção de borda). |
| `HX711_DOUT` / `HX711_SCK` / `HX711_GAIN` | `15` / `16` / `128` | Definidos em `firmware/esp32/include/hx711_config.h` (com fallback em `main.cpp`). Pinos e ganho da célula de carga. |
| `scale` / `CALIBRATION_FACTOR` | `HX711` / `10000.0` | Instância do sensor e fator de escala (contagens por kg) que converte o ADC em `kgf`. |
| `display`, `OLED_SDA`, `OLED_SCL`, `SCREEN_ADDRESS` | `SH1106G`, `21`, `22`, `0x3C` | Display OLED 128x64 que exibe o status BLE na tela de espera e os valores de força. |
| `showPeak`, `peakDisplayStartTime`, `PEAK_DISPLAY_DURATION_MS` | `false`, `0`, `10000` | Mantém o pico exibido no OLED por 10 s após a medição antes de voltar à tela `"BLE: Conectado/Aguardando"`. |

#### Classes de Callback BLE no Firmware

- **`MyServerCallbacks : public BLEServerCallbacks`**
  - `onConnect(BLEServer* pServer)`: marca `deviceConnected = true`, imprime no Serial e seta `idleRefreshRequested = true`.
  - `onDisconnect(BLEServer* pServer)`: marca `deviceConnected = false`, imprime no Serial, seta `idleRefreshRequested = true` e chama `BLEDevice::startAdvertising()`.
- **`StartMeasurementCallbacks : public BLECharacteristicCallbacks`**
  - `onWrite(BLECharacteristic *pCharacteristic)`: lê `pCharacteristic->getValue()`; se o primeiro caractere for `'1'` e `!isMeasuring`, seta `bleStartRequested = true`.

---

### 7.2. Pacote Compartilhado (`shared/src/ble/BleConfig.ts`)

Exporta o objeto constante `BLE_CONFIG` (consumido como `import { BLE_CONFIG } from '@dynatech/shared'`):

| Propriedade | Valor | Correspondência no Firmware |
| :--- | :--- | :--- |
| `BLE_CONFIG.DEVICE_NAME` | `'Dynamometer_ESP32'` | String passada em `BLEDevice::init("Dynamometer_ESP32")` |
| `BLE_CONFIG.SERVICE_UUID` | `'4fafc201-1fb5-459e-8fcc-c5c9c331914b'` | `SERVICE_UUID` |
| `BLE_CONFIG.CHAR_START_UUID` | `'beb5483e-36e1-4688-b7f5-ea07361b26a8'` | `CHAR_START_UUID` |
| `BLE_CONFIG.CHAR_RESULT_UUID` | `'8a21136d-14a9-4672-886b-56832db7d519'` | `CHAR_RESULT_UUID` |
| `BLE_CONFIG.CHAR_STATUS_UUID` | `'f24b2f29-2d3b-4ab2-8e3d-71b315264b97'` | `CHAR_STATUS_UUID` |
| `BLE_CONFIG.CHAR_LIVE_UUID` | `'b2a1a8c3-f6d2-43d9-93b5-3d5f1d48ab11'` | `CHAR_LIVE_UUID` |

---

### 7.3. Serviço BLE no Front-end (`apps/mobile/src/services/ble/BleService.ts`)

Importa `BleClient`, `textToDataView`, `dataViewToText` e `BleDevice` de `@capacitor-community/bluetooth-le`, além de `BLE_CONFIG` de `@dynatech/shared`.

#### Atributos Estáticos Privados da Classe `BleService`

| Atributo | Tipo | Valor Inicial | Função |
| :--- | :--- | :--- | :--- |
| `device` | `BleDevice \| null` | `null` | Guarda o dispositivo atualmente conectado (`deviceId` e `name`). Quando `null`, o app considera o hardware desconectado. |
| `onResultCallback` | `((resultKg: number) => void) \| null` | `null` | Callback único acionado quando chega uma notificação em `CHAR_RESULT_UUID`. |
| `onStatusCallback` | `((isMeasuring: boolean) => void) \| null` | `null` | Callback único acionado quando chega uma notificação em `CHAR_STATUS_UUID` (`"1"` → `true`, `"0"` → `false`). |
| `onLiveUpdateCallback` | `((currentKg: number) => void) \| null` | `null` | Callback único acionado a cada ~100 ms quando chega uma notificação em `CHAR_LIVE_UUID`. |
| `onDisconnectCallback` | `(() => void) \| null` | `null` | Callback único acionado em `handleDisconnect()` quando a conexão cai. |
| `onConnectionStateChangeCallbacks` | `Set<(connected: boolean) => void>` | `new Set()` | Conjunto de múltiplos listeners notificados sempre que o estado de conexão muda (`true`/`false`). |
| `onEnabledChangeCallbacks` | `Set<(enabled: boolean) => void>` | `new Set()` | Conjunto de múltiplos listeners notificados quando o adaptador Bluetooth do celular é ligado/desligado (via `startEnabledNotifications`). |

#### Métodos da Classe `BleService`

| Método | Visibilidade | O que Faz |
| :--- | :--- | :--- |
| `isConnected()` | `public static` | Retorna `this.device !== null`. |
| `isBluetoothEnabled()` | `public static async` | Chama `BleClient.initialize({ androidNeverForLocation: true })` e retorna `BleClient.isEnabled()` (ou `false` em caso de exceção). |
| `initialize()` | `public static async` | Inicializa o `BleClient` com `androidNeverForLocation: true` e registra `BleClient.startEnabledNotifications(...)` para detectar quando o adaptador Bluetooth do celular é desligado e forçar `handleDisconnect()`. |
| `startScan(onDeviceFound)` | `public static async` | Executa `BleClient.requestLEScan({ services: [BLE_CONFIG.SERVICE_UUID] }, ...)` repassando `(result.device, result.rssi \|\| -100)` ao callback. |
| `stopScan()` | `public static async` | Encerra o escaneamento com `BleClient.stopLEScan()`. |
| `connectToDevice(device)` | `public static async` | Conecta via `BleClient.connect(deviceId, dId => handleDisconnect(dId))`, salva `this.device`, dispara `onConnectionStateChange(true)` e assina as 3 características (`CHAR_RESULT_UUID`, `CHAR_STATUS_UUID`, `CHAR_LIVE_UUID`) via `BleClient.startNotifications(...)`. |
| `startMeasurement()` | `public static async` | Valida se `this.device` existe e envia `textToDataView('1')` via `BleClient.write(...)` na característica `CHAR_START_UUID`. |
| `disconnect()` | `public static async` | Desconecta explicitamente via `BleClient.disconnect(this.device.deviceId)`, zera `this.device` e dispara `onConnectionStateChange(false)`. |
| `handleDisconnect(deviceId)` | `private static` | Limpa `this.device = null`, dispara `onConnectionStateChange(false)` e invoca `onDisconnectCallback`. |
| `onResult(cb)` / `onStatus(cb)` / `onLiveUpdate(cb)` / `onDisconnect(cb)` | `public static` | Registram os callbacks únicos de eventos da medição/queda. |
| `onConnectionStateChange(cb)` / `onEnabledChange(cb)` | `public static` | Adicionam callbacks aos respectivos `Set`s e retornam uma função de limpeza (*unsubscribe*) para o `useEffect` do React. |

---

### 7.4. Estados e Variáveis nas Telas React que Usam o Bluetooth

#### `apps/mobile/src/screens/PairingScreen.tsx`
- `devices` (`{ device: BleDevice; rssi: number }[]`): lista de placas descobertas no scan, atualizada em tempo real com o `rssi` mais recente.
- `connectingTo` (`string | null`): armazena o `deviceId` da placa em processo de conexão (desabilita botões concorrentes e mostra spinner).
- `error` (`string | null`): mensagens de erro (Bluetooth desligado, falha no scan ou falha na conexão).
- `isBluetoothOn` (`boolean`): controla o estado visual do indicador e reexecuta o `useEffect` de scan ao clicar em "Tentar novamente".
- `isScanning` (variável local do `useEffect`): garante que `BleService.stopScan()` seja chamado no desmonte da tela se o scan foi iniciado.
- `strength`: classificação textual do sinal (`"Forte"`, `"Médio"` ou `"Fraco"`) derivada de `d.rssi`.

#### `apps/mobile/src/screens/MeasurementScreen.tsx`
- `isConnected` (`boolean`): inicializado com `BleService.isConnected()`; quando `false`, bloqueia a medição exibindo a tela *"Hardware Desconectado"*.
- `step` (`"side" | "live" | "result"`): etapa atual da medição.
- `side` (`"left" | "right" | null`): mão selecionada antes de disparar `startRun()`.
- `reading` (`number`): força instantânea atual recebida de `BleService.onLiveUpdate(currentKg)`.
- `peak` (`number`): pico local acompanhado em tempo real (`Math.max`) e consolidado com o valor oficial recebido de `BleService.onResult(finalPeak)`.
- `running` (`boolean`): espelha `isMeasuring` vindo de `BleService.onStatus(isMeasuring)` (e é resetado em `onResult` / `onDisconnect`).
- `secondsLeft` (`number`): contador regressivo visual de `5` até `0` gerenciado por `intervalRef` (`useRef<number | null>`).
- `max` (`60`): fundo de escala do medidor circular SVG (`60 kgf`).
- `unsubConn` / `unsubEn`: funções de cancelamento de inscrição retornadas por `BleService.onConnectionStateChange` e `BleService.onEnabledChange`.

#### `apps/mobile/src/screens/ProfessionalHomeScreen.tsx`
- `connected` (`boolean`): estado do badge de Bluetooth no cabeçalho (verde quando conectado, vermelho clicável para abrir `PairingScreen` quando desconectado).
- `unsubConn` / `unsubEnabled`: listeners que criam notificações internas no app caso a placa desconecte ou o Bluetooth do celular seja desligado.

#### `apps/mobile/src/screens/GeneralSettingsScreen.tsx`
- `bleConnected` (`boolean`): exibe `"Conectado"` ou `"Desconectado"` na linha *"Parear dinamômetro"*.
- `btPerm` (`string`): exibe o resultado da checagem via `BleClient.initialize()` + `BleClient.isEnabled()` (`"Verificando..."`, `"Ligado / Permitido"`, `"Desligado"` ou `"Negado ou Sem Suporte"`).

---

## 8. Permissões Nativas no Android (`AndroidManifest.xml`)

Em `apps/mobile/android/app/src/main/AndroidManifest.xml`, o aplicativo declara todas as permissões exigidas para compatibilidade tanto com **Android ≤ 11 (API ≤ 30)** quanto com **Android 12+ (API ≥ 31)**:

| Permissão | Versão Android | Motivo |
| :--- | :--- | :--- |
| `android.permission.BLUETOOTH` (`maxSdkVersion="30"`) | Android ≤ 11 | Uso básico do adaptador Bluetooth em versões legadas. |
| `android.permission.BLUETOOTH_ADMIN` (`maxSdkVersion="30"`) | Android ≤ 11 | Iniciar/parar descoberta de dispositivos BLE em versões legadas. |
| `android.permission.ACCESS_FINE_LOCATION` e `ACCESS_COARSE_LOCATION` | Android ≤ 11 | No Android 6–11, o sistema exige permissão de localização para permitir scan BLE. |
| `android.permission.BLUETOOTH_SCAN` (`usesPermissionFlags="neverForLocation"`) | Android 12+ | Permite escanear o `Dynamometer_ESP32` sem exigir permissão de GPS/localização do usuário (combinado com `androidNeverForLocation: true` no JS). |
| `android.permission.BLUETOOTH_CONNECT` | Android 12+ | Permite conectar ao servidor GATT, ler/escrever características e receber notificações. |

> **Importante:** o Bluetooth BLE **não funciona em emuladores do Android Studio**. Os testes precisam ser feitos em um smartphone físico conectado via USB/Wi-Fi ou com APK instalado.

---

## 9. Observações Técnicas e Pontos de Atenção no Código Atual

Durante a análise do código-fonte real, vale registrar alguns detalhes importantes para manutenção e evolução futura:

1. **Chamada de `BleService.initialize()`:** o método `BleService.initialize()` (que ativa `BleClient.startEnabledNotifications` para monitorar desligamento do Bluetooth do celular em tempo real) está implementado em `BleService.ts`, mas hoje as telas chamam `BleService.isBluetoothEnabled()` (`PairingScreen.tsx`) ou `BleClient.initialize()` (`GeneralSettingsScreen.tsx`). Para que os listeners de `BleService.onEnabledChange(...)` em `ProfessionalHomeScreen` e `MeasurementScreen` disparem ao desligar o Bluetooth na barra do Android, recomenda-se chamar `BleService.initialize()` uma vez na inicialização do app (ex.: em `App.tsx`) ou dentro de `isBluetoothEnabled()`.
2. **Cleanup de listener em `GeneralSettingsScreen.tsx`:** na linha 54, `BleService.onConnectionStateChange((state) => setBleConnected(state))` é registrado no `useEffect`, mas a função de *unsubscribe* retornada não é executada no cleanup do `useEffect`. Guardar e retornar o `unsubscribe` evita manter callbacks antigos no `Set` após fechar a tela.
3. **Callbacks únicos vs. múltiplos inscritos em `BleService`:** `onResult`, `onStatus`, `onLiveUpdate` e `onDisconnect` armazenam um único callback estático (uma nova atribuição substitui a anterior — hoje usados exclusivamente pela `MeasurementScreen`). Já `onConnectionStateChange` e `onEnabledChange` utilizam `Set`, suportando várias telas simultaneamente.
4. **Sincronização obrigatória de UUIDs:** se qualquer UUID em `firmware/esp32/src/main.cpp` for alterado, ele **deve** ser atualizado de forma idêntica (em minúsculas) em `shared/src/ble/BleConfig.ts` e o app Android precisa ser recompilado (`npm run build:android`).
5. **Depuração independente do app:** para validar o firmware da placa isoladamente antes de testar no app DynaTech, é possível usar o aplicativo **nRF Connect** (Android/iOS), conectar-se a `Dynamometer_ESP32`, habilitar notificações (`CCCD` / ícone de setas) em `STATUS`, `LIVE` e `RESULT`, e escrever `1` (UTF-8 / Text) em `START`.
