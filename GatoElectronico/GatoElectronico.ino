// ============================================================================
// GATO ELECTRONICO - Tic-Tac-Toe para ESP32
// Por Tostatronic | www.tostatronic.com
// Plataforma: ESP32 DevKit V1 + OLED SSD1306 0.96" + Joystick analogico
//
// Modos:
//   1) 1 Jugador vs IA (Minimax con poda alpha-beta)
//   2) 2 Jugadores Local (un joystick, turnos alternos)
//   3) 2 ESP32 Online (ESP-NOW, sin router)
//
// Controles:
//   - Joystick: mover cursor / navegar menus
//   - Click corto: seleccionar / colocar pieza
//   - Click largo (>=1.5s): volver al menu principal
//
// Librerias necesarias:
//   - Adafruit GFX Library
//   - Adafruit SSD1306
//   - (Incluidas en ESP32 core): WiFi, esp_now, Preferences
// ============================================================================

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>

// ========================== CONFIGURACION HARDWARE ==========================

// OLED SSD1306
#define SCREEN_W      128
#define SCREEN_H      64
#define OLED_ADDR     0x3C
#define OLED_SDA      21
#define OLED_SCL      22

// Joystick
#define JOY_VRX       34
#define JOY_VRY       35
#define JOY_SW        32

// ========================== CONSTANTES DEL JUEGO ============================

// Tablero
#define CELL_EMPTY    0
#define CELL_X        1
#define CELL_O        2

// Resultado
#define RESULT_NONE   0
#define RESULT_X      1
#define RESULT_O      2
#define RESULT_DRAW   3

// Tiempos (ms)
#define SPLASH_TIME       2000
#define LONG_PRESS_MS     1500
#define DEBOUNCE_MS       50
#define AI_DELAY_MS       400
#define CURSOR_BLINK_MS   300
#define CONN_TIMEOUT_MS   15000

// ESP-NOW
#define MSG_HELLO         0x01
#define MSG_HELLO_ACK     0x02
#define MSG_MOVE          0x10
#define MSG_ACK           0x11
#define MSG_RESET         0x20
#define MSG_RESET_ACK     0x21
#define MAX_RETRIES       5
#define RETRY_INTERVAL_MS 300

// ========================== ESTADOS =========================================

enum AppState {
  STATE_SPLASH,
  STATE_MENU,
  STATE_SETTINGS,
  STATE_ABOUT,
  STATE_GAME_AI,
  STATE_GAME_LOCAL,
  STATE_ONLINE_MENU,
  STATE_ONLINE_CONNECT,
  STATE_ONLINE_GAME,
  STATE_RESULT
};

// ========================== ESTRUCTURAS =====================================

// Configuracion de joystick (persistente en NVS)
struct JoyConfig {
  int16_t deadzone;       // 0-2048
  bool invertX;
  bool invertY;
  uint16_t cooldownMs;    // ms entre movimientos
};

// Mensaje ESP-NOW (32 bytes max recomendado)
#pragma pack(push, 1)
struct EspNowMsg {
  uint8_t tipo;
  uint8_t x;
  uint8_t y;
  uint8_t player;
  uint16_t seq;
  uint8_t mac[6];   // usado en HELLO/HELLO_ACK
  uint8_t ok;       // usado en ACK
  uint8_t padding;  // alinear a 16 bytes
};
#pragma pack(pop)

// ========================== OBJETOS GLOBALES ================================

Adafruit_SSD1306 oled(SCREEN_W, SCREEN_H, &Wire, -1);
Preferences prefs;

// ========================== VARIABLES DE ESTADO =============================

AppState appState = STATE_SPLASH;
AppState prevState = STATE_SPLASH;    // estado anterior (para detectar transiciones)
AppState prevGameState = STATE_GAME_LOCAL; // modo de juego para volver desde RESULT
bool stateJustEntered = true;         // flag de entrada a estado nuevo

// Tablero de juego
int8_t board[3][3];       // CELL_EMPTY, CELL_X, CELL_O
int8_t cursorX = 0;       // columna cursor (0-2)
int8_t cursorY = 0;       // fila cursor (0-2)
int8_t currentPlayer = CELL_X;  // quien juega ahora
int8_t gameResult = RESULT_NONE;

// Temporizadores
unsigned long splashStart = 0;
unsigned long lastBlinkTime = 0;
bool cursorVisible = true;
unsigned long aiThinkStart = 0;
bool aiThinking = false;

// Joystick
JoyConfig joyCfg = { 500, false, false, 200 };
int joyCenterX = 2048;  // se calibra en setup()
int joyCenterY = 2048;  // se calibra en setup()
unsigned long lastJoyMove = 0;
bool joyWasCentered = true; // para modo "un paso por deflexion"
bool btnPressed = false;
bool btnLongDetected = false;
unsigned long btnDownTime = 0;
bool lastBtnState = HIGH;
unsigned long lastDebounceTime = 0;

// Menu principal
int8_t menuIndex = 0;
#define MENU_ITEMS 5
const char* menuLabels[MENU_ITEMS] = {
  "1) Vs IA",
  "2) 2P Local",
  "3) Online",
  "Ajustes",
  "Acerca de"
};

// Settings submenu
int8_t settIndex = 0;
#define SETT_ITEMS 6
const char* settLabels[SETT_ITEMS] = {
  "Zona muerta",
  "Invertir X",
  "Invertir Y",
  "Velocidad",
  "Restaurar",
  "< Volver"
};
bool settEditing = false;

// Online submenu
int8_t onlineMenuIndex = 0;
#define ONLINE_MENU_ITEMS 5
const char* onlineMenuLabels[ONLINE_MENU_ITEMS] = {
  "Host (X)",
  "Cliente (O)",
  "Ver MAC",
  "Emparejar auto",
  "< Volver"
};
bool showingMac = false;

// ========================== ESP-NOW =========================================

bool isHost = false;
bool espNowReady = false;
bool peerConnected = false;
bool waitingAck = false;
uint16_t localSeq = 0;
uint16_t lastRecvSeq = 0xFFFF;
unsigned long lastSendTime = 0;
uint8_t retryCount = 0;
EspNowMsg pendingMsg;

// --- MAC del peer (CONFIGURA AQUI la MAC del otro ESP32) ---
// Ejemplo: {0x24, 0x6F, 0x28, 0xAA, 0xBB, 0xCC}
uint8_t peerMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
bool peerMacSet = false;

// MAC propia
uint8_t myMac[6];

// Banderas de recepcion (volatil por callback)
volatile bool msgReceived = false;
EspNowMsg incomingMsg;

// Bandera de envio
volatile bool sendOk = false;

// Estado de conexion online
bool onlineConnecting = false;
unsigned long connectStartTime = 0;

// Para broadcast de emparejamiento
bool broadcastPeerAdded = false;

// Mensaje de estado del juego (usado por los loops de juego)
const char* gameStatusMsg = "";

// ========================== UTILIDADES ======================================

void macToStr(const uint8_t* mac, char* buf) {
  sprintf(buf, "%02X:%02X:%02X:%02X:%02X:%02X",
          mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

// Transicion segura de estado: marca stateJustEntered
void changeState(AppState newState) {
  prevState = appState;
  appState = newState;
  stateJustEntered = true;
}

// ========================== JOYSTICK ========================================

// Lee joystick y devuelve dx, dy (-1, 0, +1) con deadzone.
// singleStep=false: modo menu (cooldown, permite repetir mientras se mantiene)
// singleStep=true:  modo juego (un movimiento por deflexion, debe soltar al centro)
void joyRead(int &dx, int &dy, bool singleStep = false) {
  dx = 0;
  dy = 0;

  int rawX = analogRead(JOY_VRX);
  int rawY = analogRead(JOY_VRY);

  // Restar centro calibrado (leido en setup)
  int cx = rawX - joyCenterX;
  int cy = rawY - joyCenterY;

  if (joyCfg.invertX) cx = -cx;
  if (joyCfg.invertY) cy = -cy;

  // Determinar si esta fuera de la deadzone
  int rawDx = 0, rawDy = 0;
  if (cx > joyCfg.deadzone)       rawDx = 1;
  else if (cx < -joyCfg.deadzone) rawDx = -1;

  if (cy > joyCfg.deadzone)       rawDy = 1;
  else if (cy < -joyCfg.deadzone) rawDy = -1;

  bool centered = (rawDx == 0 && rawDy == 0);

  if (singleStep) {
    // Modo juego: solo registrar movimiento si antes estaba en el centro
    if (centered) {
      joyWasCentered = true;
    } else if (joyWasCentered) {
      dx = rawDx;
      dy = rawDy;
      joyWasCentered = false;
    }
  } else {
    // Modo menu: cooldown permite repetir
    if (millis() - lastJoyMove < joyCfg.cooldownMs) return;
    dx = rawDx;
    dy = rawDy;
    if (dx != 0 || dy != 0) {
      lastJoyMove = millis();
    }
  }
}

// ========================== BOTON ===========================================

void updateButton() {
  bool reading = digitalRead(JOY_SW);

  // Reset de flags en cada ciclo
  btnPressed = false;
  btnLongDetected = false;

  // Debounce
  if (reading != lastBtnState) {
    lastDebounceTime = millis();
  }

  if ((millis() - lastDebounceTime) > DEBOUNCE_MS) {
    static bool stableState = HIGH;
    static bool longFired = false;

    if (reading != stableState) {
      stableState = reading;

      if (stableState == LOW) {
        // Boton recien presionado
        btnDownTime = millis();
        longFired = false;
      } else {
        // Boton soltado
        if (!longFired) {
          btnPressed = true; // click corto
        }
      }
    }

    // Deteccion de long-press mientras esta presionado
    if (stableState == LOW && !longFired) {
      if ((millis() - btnDownTime) >= LONG_PRESS_MS) {
        btnLongDetected = true;
        longFired = true;
      }
    }
  }

  lastBtnState = reading;
}

bool btnClick() {
  return btnPressed;
}

bool btnLongPress() {
  return btnLongDetected;
}

// Consume el click para evitar doble procesamiento en el mismo ciclo
void consumeClick() {
  btnPressed = false;
}

// ========================== LOGICA DE JUEGO =================================

void resetBoard() {
  for (int i = 0; i < 3; i++)
    for (int j = 0; j < 3; j++)
      board[i][j] = CELL_EMPTY;
  cursorX = 1;
  cursorY = 1;
  currentPlayer = CELL_X;
  gameResult = RESULT_NONE;
  aiThinking = false;
  gameStatusMsg = "";
}

void placeMove(int8_t x, int8_t y, int8_t player) {
  board[y][x] = player;
}

// Devuelve CELL_X, CELL_O si hay ganador, CELL_EMPTY si no
int8_t checkWinner() {
  // Filas
  for (int r = 0; r < 3; r++) {
    if (board[r][0] != CELL_EMPTY &&
        board[r][0] == board[r][1] && board[r][1] == board[r][2])
      return board[r][0];
  }
  // Columnas
  for (int c = 0; c < 3; c++) {
    if (board[0][c] != CELL_EMPTY &&
        board[0][c] == board[1][c] && board[1][c] == board[2][c])
      return board[0][c];
  }
  // Diagonales
  if (board[0][0] != CELL_EMPTY &&
      board[0][0] == board[1][1] && board[1][1] == board[2][2])
    return board[0][0];
  if (board[0][2] != CELL_EMPTY &&
      board[0][2] == board[1][1] && board[1][1] == board[2][0])
    return board[0][2];

  return CELL_EMPTY;
}

bool boardFull() {
  for (int r = 0; r < 3; r++)
    for (int c = 0; c < 3; c++)
      if (board[r][c] == CELL_EMPTY) return false;
  return true;
}

// Verifica fin de partida y establece gameResult
bool checkEndGame() {
  int8_t w = checkWinner();
  if (w == CELL_X) { gameResult = RESULT_X; return true; }
  if (w == CELL_O) { gameResult = RESULT_O; return true; }
  if (boardFull()) { gameResult = RESULT_DRAW; return true; }
  return false;
}

// ========================== IA - MINIMAX CON ALPHA-BETA =====================

int evaluateBoard(int8_t b[3][3]) {
  // Filas
  for (int r = 0; r < 3; r++) {
    if (b[r][0] != CELL_EMPTY && b[r][0] == b[r][1] && b[r][1] == b[r][2])
      return (b[r][0] == CELL_O) ? 10 : -10;
  }
  // Columnas
  for (int c = 0; c < 3; c++) {
    if (b[0][c] != CELL_EMPTY && b[0][c] == b[1][c] && b[1][c] == b[2][c])
      return (b[0][c] == CELL_O) ? 10 : -10;
  }
  // Diagonales
  if (b[0][0] != CELL_EMPTY && b[0][0] == b[1][1] && b[1][1] == b[2][2])
    return (b[0][0] == CELL_O) ? 10 : -10;
  if (b[0][2] != CELL_EMPTY && b[0][2] == b[1][1] && b[1][1] == b[2][0])
    return (b[0][2] == CELL_O) ? 10 : -10;

  return 0;
}

bool boardFullCheck(int8_t b[3][3]) {
  for (int r = 0; r < 3; r++)
    for (int c = 0; c < 3; c++)
      if (b[r][c] == CELL_EMPTY) return false;
  return true;
}

// Minimax con poda alpha-beta
// isMax = true -> turno de O (IA, maximiza)
// isMax = false -> turno de X (humano, minimiza)
int minimax(int8_t b[3][3], int depth, bool isMax, int alpha, int beta) {
  int score = evaluateBoard(b);

  if (score == 10)  return score - depth;   // IA gana (prefiere ganar rapido)
  if (score == -10) return score + depth;   // Humano gana
  if (boardFullCheck(b)) return 0;          // Empate

  if (isMax) {
    int best = -1000;
    for (int r = 0; r < 3; r++) {
      for (int c = 0; c < 3; c++) {
        if (b[r][c] == CELL_EMPTY) {
          b[r][c] = CELL_O;
          int val = minimax(b, depth + 1, false, alpha, beta);
          b[r][c] = CELL_EMPTY;
          if (val > best) best = val;
          if (best > alpha) alpha = best;
          if (beta <= alpha) return best; // poda
        }
      }
    }
    return best;
  } else {
    int best = 1000;
    for (int r = 0; r < 3; r++) {
      for (int c = 0; c < 3; c++) {
        if (b[r][c] == CELL_EMPTY) {
          b[r][c] = CELL_X;
          int val = minimax(b, depth + 1, true, alpha, beta);
          b[r][c] = CELL_EMPTY;
          if (val < best) best = val;
          if (best < beta) beta = best;
          if (beta <= alpha) return best; // poda
        }
      }
    }
    return best;
  }
}

// Ejecuta la jugada de la IA
void aiMove() {
  int bestVal = -1000;
  int bestR = -1, bestC = -1;

  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 3; c++) {
      if (board[r][c] == CELL_EMPTY) {
        board[r][c] = CELL_O;
        int val = minimax(board, 0, false, -1000, 1000);
        board[r][c] = CELL_EMPTY;
        if (val > bestVal) {
          bestVal = val;
          bestR = r;
          bestC = c;
        }
      }
    }
  }

  if (bestR >= 0 && bestC >= 0) {
    placeMove(bestC, bestR, CELL_O);
    Serial.printf("IA juega: (%d,%d)\n", bestC, bestR);
  }
}

// ========================== NVS / PREFERENCES ===============================

void loadSettings() {
  prefs.begin("gato_cfg", true); // solo lectura
  joyCfg.deadzone   = prefs.getShort("deadzone", 500);
  joyCfg.invertX    = prefs.getBool("invertX", false);
  joyCfg.invertY    = prefs.getBool("invertY", false);
  joyCfg.cooldownMs = prefs.getUShort("cooldown", 200);

  // Cargar MAC del peer si existe
  size_t macLen = prefs.getBytes("peerMac", peerMac, 6);
  if (macLen == 6) {
    bool allFF = true;
    for (int i = 0; i < 6; i++) {
      if (peerMac[i] != 0xFF) { allFF = false; break; }
    }
    peerMacSet = !allFF;
  }

  prefs.end();
  Serial.printf("Config cargada: dz=%d invX=%d invY=%d cd=%d\n",
                joyCfg.deadzone, joyCfg.invertX, joyCfg.invertY, joyCfg.cooldownMs);
}

void saveSettings() {
  prefs.begin("gato_cfg", false);
  prefs.putShort("deadzone", joyCfg.deadzone);
  prefs.putBool("invertX", joyCfg.invertX);
  prefs.putBool("invertY", joyCfg.invertY);
  prefs.putUShort("cooldown", joyCfg.cooldownMs);
  prefs.end();
  Serial.println(F("Config guardada en NVS"));
}

void savePeerMac() {
  prefs.begin("gato_cfg", false);
  prefs.putBytes("peerMac", peerMac, 6);
  prefs.end();
  Serial.println(F("MAC del peer guardada en NVS"));
}

void resetSettings() {
  joyCfg.deadzone = 500;
  joyCfg.invertX = false;
  joyCfg.invertY = false;
  joyCfg.cooldownMs = 200;
  saveSettings();
}

// ========================== ESP-NOW COMUNICACION ============================

// Callbacks ESP-NOW: la firma cambio entre ESP-IDF 4.x y 5.x
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)

// ESP-IDF 5.x: send usa esp_now_send_info_t, recv usa esp_now_recv_info_t
void onDataSent(const esp_now_send_info_t *info, esp_now_send_status_t status) {
  (void)info;
  sendOk = (status == ESP_NOW_SEND_SUCCESS);
}

void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {

#else

// ESP-IDF 4.x: ambos usan const uint8_t* mac
void onDataSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
  (void)mac_addr;
  sendOk = (status == ESP_NOW_SEND_SUCCESS);
}

void onDataRecv(const uint8_t *mac, const uint8_t *data, int len) {

#endif
  if (len >= (int)sizeof(EspNowMsg)) {
    memcpy((void*)&incomingMsg, data, sizeof(EspNowMsg));
    msgReceived = true;
  }
}

void espNowInit() {
  WiFi.mode(WIFI_STA);
  // Fijar canal 1 para ESP-NOW
  esp_wifi_set_channel(1, WIFI_SECOND_CHAN_NONE);

  if (esp_now_init() != ESP_OK) {
    Serial.println(F("ERROR: esp_now_init fallo"));
    return;
  }
  esp_now_register_send_cb(onDataSent);
  esp_now_register_recv_cb(onDataRecv);
  espNowReady = true;
  broadcastPeerAdded = false;
  Serial.println(F("ESP-NOW inicializado"));
}

void espNowDeinit() {
  if (espNowReady) {
    esp_now_deinit();
    espNowReady = false;
    peerConnected = false;
    broadcastPeerAdded = false;
    waitingAck = false;
    Serial.println(F("ESP-NOW desactivado"));
  }
}

void addPeer(const uint8_t* mac) {
  esp_now_del_peer(mac); // eliminar si ya existe

  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, mac, 6);
  peerInfo.channel = 1;
  peerInfo.encrypt = false;

  if (esp_now_add_peer(&peerInfo) == ESP_OK) {
    char macStr[18];
    macToStr(mac, macStr);
    Serial.printf("Peer agregado: %s\n", macStr);
  } else {
    Serial.println(F("ERROR: No se pudo agregar peer"));
  }
}

void addBroadcastPeer() {
  if (broadcastPeerAdded) return;
  uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  addPeer(bcast);
  broadcastPeerAdded = true;
}

void espNowSendRaw(const uint8_t* dest, const EspNowMsg* msg) {
  esp_now_send(dest, (const uint8_t*)msg, sizeof(EspNowMsg));
}

void espNowSendHello() {
  EspNowMsg msg = {};
  msg.tipo = MSG_HELLO;
  memcpy(msg.mac, myMac, 6);
  msg.seq = localSeq++;

  uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  addBroadcastPeer();
  espNowSendRaw(bcast, &msg);
  Serial.println(F("HELLO enviado (broadcast)"));
}

void espNowSendHelloAck(const uint8_t* destMac) {
  EspNowMsg msg = {};
  msg.tipo = MSG_HELLO_ACK;
  memcpy(msg.mac, myMac, 6);
  msg.seq = localSeq++;
  espNowSendRaw(destMac, &msg);
  Serial.println(F("HELLO_ACK enviado"));
}

void espNowSendMove(uint8_t x, uint8_t y, uint8_t player) {
  EspNowMsg msg = {};
  msg.tipo = MSG_MOVE;
  msg.x = x;
  msg.y = y;
  msg.player = player;
  msg.seq = localSeq++;

  memcpy(&pendingMsg, &msg, sizeof(EspNowMsg));
  waitingAck = true;
  retryCount = 0;
  lastSendTime = millis();

  espNowSendRaw(peerMac, &msg);
  Serial.printf("MOVE enviado: (%d,%d) p=%d seq=%d\n", x, y, player, msg.seq);
}

void espNowSendAck(uint16_t seq, bool ok) {
  EspNowMsg msg = {};
  msg.tipo = MSG_ACK;
  msg.seq = seq;
  msg.ok = ok ? 1 : 0;
  espNowSendRaw(peerMac, &msg);
}

void espNowSendReset() {
  EspNowMsg msg = {};
  msg.tipo = MSG_RESET;
  msg.seq = localSeq++;

  memcpy(&pendingMsg, &msg, sizeof(EspNowMsg));
  waitingAck = true;
  retryCount = 0;
  lastSendTime = millis();

  espNowSendRaw(peerMac, &msg);
  Serial.println(F("RESET enviado"));
}

void espNowSendResetAck(uint16_t seq) {
  EspNowMsg msg = {};
  msg.tipo = MSG_RESET_ACK;
  msg.seq = seq;
  espNowSendRaw(peerMac, &msg);
}

// Reintentos de mensajes sin ACK
void espNowRetryCheck() {
  if (!waitingAck) return;

  if (millis() - lastSendTime >= RETRY_INTERVAL_MS) {
    retryCount++;
    if (retryCount > MAX_RETRIES) {
      waitingAck = false;
      peerConnected = false;
      Serial.println(F("Conexion perdida (sin ACK)"));
      return;
    }
    lastSendTime = millis();
    espNowSendRaw(peerMac, &pendingMsg);
    Serial.printf("Reintento %d/%d\n", retryCount, MAX_RETRIES);
  }
}

// Procesa mensajes recibidos
void espNowProcessIncoming() {
  if (!msgReceived) return;
  msgReceived = false;

  EspNowMsg msg;
  memcpy(&msg, (void*)&incomingMsg, sizeof(EspNowMsg));

  switch (msg.tipo) {
    case MSG_HELLO:
      // Solo el cliente responde a HELLO
      if (!isHost && appState == STATE_ONLINE_CONNECT) {
        memcpy(peerMac, msg.mac, 6);
        peerMacSet = true;
        addPeer(peerMac);
        savePeerMac();
        espNowSendHelloAck(peerMac);
        peerConnected = true;
        char macStr[18];
        macToStr(peerMac, macStr);
        Serial.printf("Host encontrado: %s\n", macStr);
      }
      break;

    case MSG_HELLO_ACK:
      // Solo el host recibe HELLO_ACK
      if (isHost && appState == STATE_ONLINE_CONNECT) {
        memcpy(peerMac, msg.mac, 6);
        peerMacSet = true;
        addPeer(peerMac);
        savePeerMac();
        peerConnected = true;
        char macStr2[18];
        macToStr(peerMac, macStr2);
        Serial.printf("Cliente encontrado: %s\n", macStr2);
      }
      break;

    case MSG_MOVE:
      // Proteccion contra duplicados
      if (msg.seq == lastRecvSeq) {
        espNowSendAck(msg.seq, true); // re-ACK
        break;
      }
      // Validar turno y casilla
      if (msg.player == currentPlayer && board[msg.y][msg.x] == CELL_EMPTY) {
        placeMove(msg.x, msg.y, msg.player);
        lastRecvSeq = msg.seq;
        espNowSendAck(msg.seq, true);
        currentPlayer = (currentPlayer == CELL_X) ? CELL_O : CELL_X;
        Serial.printf("MOVE recibido: (%d,%d) p=%d\n", msg.x, msg.y, msg.player);
      } else {
        espNowSendAck(msg.seq, false);
        Serial.println(F("MOVE rechazado (turno/casilla invalido)"));
      }
      break;

    case MSG_ACK:
      if (waitingAck && msg.seq == pendingMsg.seq) {
        waitingAck = false;
        if (msg.ok && pendingMsg.tipo == MSG_MOVE) {
          currentPlayer = (currentPlayer == CELL_X) ? CELL_O : CELL_X;
        }
        Serial.printf("ACK recibido seq=%d ok=%d\n", msg.seq, msg.ok);
      }
      break;

    case MSG_RESET:
      resetBoard();
      espNowSendResetAck(msg.seq);
      lastRecvSeq = 0xFFFF;
      // Si estabamos en RESULT, volver al juego online
      if (appState == STATE_RESULT) {
        changeState(STATE_ONLINE_GAME);
      }
      Serial.println(F("RESET recibido"));
      break;

    case MSG_RESET_ACK:
      if (waitingAck && msg.seq == pendingMsg.seq) {
        waitingAck = false;
        resetBoard();
        lastRecvSeq = 0xFFFF;
        Serial.println(F("RESET_ACK recibido"));
      }
      break;
  }
}

// ========================== FUNCIONES DE DIBUJO =============================

void drawSplash() {
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);
  int16_t x1, y1;
  uint16_t w, h;

  // "TOSTA" + "TRONIC" en dos lineas size 2 (caben bien)
  oled.setTextSize(2);
  oled.getTextBounds("TOSTA", 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_W - w) / 2, 0);
  oled.print(F("TOSTA"));

  oled.getTextBounds("TRONIC", 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_W - w) / 2, 17);
  oled.print(F("TRONIC"));

  // Subtitulo
  oled.setTextSize(1);
  oled.getTextBounds("GATO Electronico - ESP32", 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_W - w) / 2, 36);
  oled.print(F("GATO Electronico - ESP32"));

  // URL
  oled.getTextBounds("www.tostatronic.com", 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_W - w) / 2, 48);
  oled.print(F("www.tostatronic.com"));

  // Pie
  oled.getTextBounds("Listo para jugar!", 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_W - w) / 2, 57);
  oled.print(F("Listo para jugar!"));

  oled.display();
}

void drawMenu() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  // Titulo
  oled.setCursor(20, 0);
  oled.print(F("GATO - Tostatronic"));
  oled.drawLine(0, 9, 127, 9, SSD1306_WHITE);

  // Items del menu
  for (int i = 0; i < MENU_ITEMS; i++) {
    int y = 13 + i * 10;
    if (i == menuIndex) {
      oled.fillRect(0, y - 1, SCREEN_W, 10, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
    } else {
      oled.setTextColor(SSD1306_WHITE);
    }
    oled.setCursor(4, y);
    oled.print(menuLabels[i]);
  }

  oled.setTextColor(SSD1306_WHITE);
  oled.display();
}

void drawSettings() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  oled.setCursor(30, 0);
  oled.print(F("AJUSTES  [TT]"));
  oled.drawLine(0, 9, 127, 9, SSD1306_WHITE);

  for (int i = 0; i < SETT_ITEMS; i++) {
    int y = 13 + i * 9;
    bool selected = (i == settIndex);

    if (selected) {
      oled.fillRect(0, y - 1, SCREEN_W, 9, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
    } else {
      oled.setTextColor(SSD1306_WHITE);
    }

    oled.setCursor(2, y);
    oled.print(settLabels[i]);

    // Mostrar valor actual
    char valBuf[16];
    switch (i) {
      case 0: sprintf(valBuf, ": %d", joyCfg.deadzone); break;
      case 1: sprintf(valBuf, ": %s", joyCfg.invertX ? "Si" : "No"); break;
      case 2: sprintf(valBuf, ": %s", joyCfg.invertY ? "Si" : "No"); break;
      case 3: sprintf(valBuf, ": %dms", joyCfg.cooldownMs); break;
      default: valBuf[0] = '\0'; break;
    }
    if (settEditing && selected && i < 4) {
      oled.print(valBuf);
      oled.print(F(" <"));
    } else {
      oled.print(valBuf);
    }
  }

  oled.setTextColor(SSD1306_WHITE);
  oled.display();
}

void drawAbout() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  oled.setCursor(30, 0);
  oled.print(F("ACERCA DE"));
  oled.drawLine(0, 9, 127, 9, SSD1306_WHITE);

  oled.setCursor(4, 14);
  oled.print(F("Hecho por Tostatronic"));
  oled.setCursor(4, 26);
  oled.print(F("Componentes+tutoriales"));
  oled.setCursor(4, 38);
  oled.print(F("www.tostatronic.com"));
  oled.setCursor(4, 50);
  oled.print(F("TikTok Shop:Tostatronic"));

  oled.display();
}

void drawOnlineMenu() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  oled.setCursor(20, 0);
  oled.print(F("ONLINE - ESP-NOW"));
  oled.drawLine(0, 9, 127, 9, SSD1306_WHITE);

  for (int i = 0; i < ONLINE_MENU_ITEMS; i++) {
    int y = 13 + i * 10;
    if (i == onlineMenuIndex) {
      oled.fillRect(0, y - 1, SCREEN_W, 10, SSD1306_WHITE);
      oled.setTextColor(SSD1306_BLACK);
    } else {
      oled.setTextColor(SSD1306_WHITE);
    }
    oled.setCursor(4, y);
    oled.print(onlineMenuLabels[i]);
  }

  oled.setTextColor(SSD1306_WHITE);
  oled.display();
}

void drawConnecting() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  oled.setCursor(10, 0);
  oled.print(isHost ? F("HOST (X) - Esperando") : F("CLIENTE (O) - Buscando"));
  oled.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  // Animacion de puntos
  int dots = (millis() / 500) % 4;
  oled.setCursor(20, 24);
  oled.print(F("Conectando"));
  for (int i = 0; i < dots; i++) oled.print('.');

  // Mostrar MAC propia
  char macStr[18];
  macToStr(myMac, macStr);
  oled.setCursor(4, 40);
  oled.print(F("Mi MAC:"));
  oled.setCursor(4, 50);
  oled.print(macStr);

  // Tiempo restante
  unsigned long elapsed = millis() - connectStartTime;
  if (elapsed < CONN_TIMEOUT_MS) {
    int secsLeft = (CONN_TIMEOUT_MS - elapsed) / 1000;
    oled.setCursor(100, 0);
    char buf[6];
    sprintf(buf, "%ds", secsLeft);
    oled.print(buf);
  }

  oled.display();
}

void drawShowMac() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  oled.setCursor(15, 0);
  oled.print(F("MI DIRECCION MAC"));
  oled.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  char macStr[18];
  macToStr(myMac, macStr);

  oled.setCursor(10, 20);
  oled.print(F("WiFi STA MAC:"));

  oled.setCursor(4, 34);
  oled.print(macStr);

  oled.setCursor(4, 50);
  oled.print(F("(Ver Serial tambien)"));

  oled.setCursor(70, 56);
  oled.print(F("Click:OK"));

  oled.display();
}

// Dibuja tablero 3x3 con piezas y cursor parpadeante
void drawBoardGfx(int offsetX, int offsetY, int cellSize) {
  // Lineas de la cuadricula
  for (int i = 1; i < 3; i++) {
    int pos = offsetX + i * cellSize;
    oled.drawLine(pos, offsetY, pos, offsetY + 3 * cellSize, SSD1306_WHITE);
  }
  for (int i = 1; i < 3; i++) {
    int pos = offsetY + i * cellSize;
    oled.drawLine(offsetX, pos, offsetX + 3 * cellSize, pos, SSD1306_WHITE);
  }

  // Piezas y cursor
  int margin = 3;
  for (int r = 0; r < 3; r++) {
    for (int c = 0; c < 3; c++) {
      int cx = offsetX + c * cellSize + cellSize / 2;
      int cy = offsetY + r * cellSize + cellSize / 2;

      // Cursor parpadeante
      if (c == cursorX && r == cursorY && cursorVisible) {
        oled.drawRect(offsetX + c * cellSize + 1,
                      offsetY + r * cellSize + 1,
                      cellSize - 2, cellSize - 2, SSD1306_WHITE);
      }

      // Pieza
      if (board[r][c] == CELL_X) {
        int x1 = offsetX + c * cellSize + margin;
        int y1 = offsetY + r * cellSize + margin;
        int x2 = offsetX + (c + 1) * cellSize - margin;
        int y2 = offsetY + (r + 1) * cellSize - margin;
        oled.drawLine(x1, y1, x2, y2, SSD1306_WHITE);
        oled.drawLine(x2, y1, x1, y2, SSD1306_WHITE);
      } else if (board[r][c] == CELL_O) {
        int radius = cellSize / 2 - margin;
        oled.drawCircle(cx, cy, radius, SSD1306_WHITE);
      }
    }
  }
}

// HUD lateral (a la derecha del tablero)
void drawHUD(const char* modo, const char* estado) {
  int hudX = 70;

  oled.setTextSize(1);
  oled.setTextColor(SSD1306_WHITE);

  // Modo
  oled.setCursor(hudX, 0);
  oled.print(modo);

  // Separador
  oled.drawLine(hudX, 9, 127, 9, SSD1306_WHITE);

  // Turno
  oled.setCursor(hudX, 12);
  oled.print(F("Turno: "));
  oled.print(currentPlayer == CELL_X ? "X" : "O");

  // Estado
  oled.setCursor(hudX, 24);
  oled.print(estado);

  // Branding discreto
  oled.setCursor(hudX + 20, 56);
  oled.print(F("TT"));
}

void drawGameScreen(const char* modo, const char* estado) {
  oled.clearDisplay();

  // Parpadeo del cursor
  if (millis() - lastBlinkTime >= CURSOR_BLINK_MS) {
    cursorVisible = !cursorVisible;
    lastBlinkTime = millis();
  }

  // Tablero: 3x3 celdas de 18px = 54px total, posicion (4, 5)
  drawBoardGfx(4, 5, 18);

  // HUD lateral
  drawHUD(modo, estado);

  oled.display();
}

void drawResult() {
  oled.clearDisplay();
  oled.setTextColor(SSD1306_WHITE);

  // Resultado grande
  oled.setTextSize(2);
  int16_t x1, y1;
  uint16_t w, h;
  const char* msg;

  switch (gameResult) {
    case RESULT_X:    msg = "Gana X!"; break;
    case RESULT_O:    msg = "Gana O!"; break;
    case RESULT_DRAW: msg = "Empate!"; break;
    default:          msg = "???"; break;
  }

  oled.getTextBounds(msg, 0, 0, &x1, &y1, &w, &h);
  oled.setCursor((SCREEN_W - w) / 2, 8);
  oled.print(msg);

  // Instrucciones
  oled.setTextSize(1);
  oled.setCursor(10, 36);
  oled.print(F("Click: Reiniciar"));
  oled.setCursor(10, 48);
  oled.print(F("Mantener: Menu"));

  // Branding
  oled.setCursor(80, 56);
  oled.print(F("TT"));

  oled.display();
}

// ========================== LOOPS DE ESTADO =================================

// --- SPLASH ---
void loopSplash() {
  if (stateJustEntered) {
    drawSplash();
    splashStart = millis();
    stateJustEntered = false;
  }
  if (millis() - splashStart >= SPLASH_TIME) {
    changeState(STATE_MENU);
    menuIndex = 0;
  }
}

// --- MENU PRINCIPAL ---
void loopMenu() {
  bool needDraw = stateJustEntered;
  if (stateJustEntered) stateJustEntered = false;

  int dx, dy;
  joyRead(dx, dy);

  if (dy != 0) {
    menuIndex += dy;
    if (menuIndex < 0) menuIndex = MENU_ITEMS - 1;
    if (menuIndex >= MENU_ITEMS) menuIndex = 0;
    needDraw = true;
  }

  if (btnClick()) {
    consumeClick();
    switch (menuIndex) {
      case 0: // Vs IA
        resetBoard();
        prevGameState = STATE_GAME_AI;
        changeState(STATE_GAME_AI);
        return;
      case 1: // 2P Local
        resetBoard();
        prevGameState = STATE_GAME_LOCAL;
        changeState(STATE_GAME_LOCAL);
        return;
      case 2: // Online
        onlineMenuIndex = 0;
        showingMac = false;
        changeState(STATE_ONLINE_MENU);
        return;
      case 3: // Ajustes
        settIndex = 0;
        settEditing = false;
        changeState(STATE_SETTINGS);
        return;
      case 4: // Acerca de
        changeState(STATE_ABOUT);
        return;
    }
  }

  if (needDraw) {
    drawMenu();
  }
}

// --- AJUSTES ---
void loopSettings() {
  bool needDraw = stateJustEntered;
  if (stateJustEntered) stateJustEntered = false;

  int dx, dy;
  joyRead(dx, dy);

  if (settEditing) {
    // Modificar valor con izq/der
    if (dx != 0) {
      switch (settIndex) {
        case 0: // Deadzone
          joyCfg.deadzone += dx * 50;
          joyCfg.deadzone = constrain(joyCfg.deadzone, 100, 1500);
          break;
        case 1: // Invertir X
          joyCfg.invertX = !joyCfg.invertX;
          break;
        case 2: // Invertir Y
          joyCfg.invertY = !joyCfg.invertY;
          break;
        case 3: // Cooldown
          joyCfg.cooldownMs += dx * 25;
          joyCfg.cooldownMs = constrain(joyCfg.cooldownMs, 50, 500);
          break;
      }
      needDraw = true;
    }
    if (btnClick()) {
      consumeClick();
      settEditing = false;
      saveSettings();
      needDraw = true;
    }
  } else {
    if (dy != 0) {
      settIndex += dy;
      if (settIndex < 0) settIndex = SETT_ITEMS - 1;
      if (settIndex >= SETT_ITEMS) settIndex = 0;
      needDraw = true;
    }
    if (btnClick()) {
      consumeClick();
      if (settIndex == 4) {
        // Restaurar
        resetSettings();
        needDraw = true;
      } else if (settIndex == 5) {
        // Volver
        changeState(STATE_MENU);
        return;
      } else {
        settEditing = true;
        needDraw = true;
      }
    }
  }

  if (btnLongPress()) {
    changeState(STATE_MENU);
    return;
  }

  if (needDraw) {
    drawSettings();
  }
}

// --- ACERCA DE ---
void loopAbout() {
  if (stateJustEntered) {
    drawAbout();
    stateJustEntered = false;
  }
  if (btnClick() || btnLongPress()) {
    changeState(STATE_MENU);
  }
}

// --- JUEGO VS IA ---
void loopGameAI() {
  bool needDraw = stateJustEntered;
  if (stateJustEntered) {
    gameStatusMsg = "";
    stateJustEntered = false;
  }

  // Long press -> menu
  if (btnLongPress()) {
    changeState(STATE_MENU);
    return;
  }

  // Fin de juego
  if (gameResult != RESULT_NONE) {
    changeState(STATE_RESULT);
    return;
  }

  if (currentPlayer == CELL_X) {
    // Turno del humano
    int dx, dy;
    joyRead(dx, dy, true);

    if (dx != 0 || dy != 0) {
      cursorX = (cursorX + dx + 3) % 3;
      cursorY = (cursorY + dy + 3) % 3;
      needDraw = true;
      gameStatusMsg = "";
    }

    if (btnClick()) {
      consumeClick();
      if (board[cursorY][cursorX] == CELL_EMPTY) {
        placeMove(cursorX, cursorY, CELL_X);
        gameStatusMsg = "";

        if (checkEndGame()) {
          changeState(STATE_RESULT);
          return;
        }

        // Turno de la IA
        currentPlayer = CELL_O;
        aiThinking = true;
        aiThinkStart = millis();
        gameStatusMsg = "IA piensa..";
      } else {
        gameStatusMsg = "Ocupada!";
      }
      needDraw = true;
    }
  } else {
    // Turno de la IA
    if (aiThinking && (millis() - aiThinkStart >= AI_DELAY_MS)) {
      aiMove();
      aiThinking = false;
      gameStatusMsg = "";

      if (checkEndGame()) {
        changeState(STATE_RESULT);
        return;
      }

      currentPlayer = CELL_X;
      needDraw = true;
    }
  }

  // Redibujar por parpadeo de cursor
  if (millis() - lastBlinkTime >= CURSOR_BLINK_MS) {
    needDraw = true;
  }

  if (needDraw) {
    drawGameScreen("IA", gameStatusMsg);
  }
}

// --- JUEGO 2P LOCAL ---
void loopGameLocal() {
  bool needDraw = stateJustEntered;
  if (stateJustEntered) {
    gameStatusMsg = "";
    stateJustEntered = false;
  }

  // Long press -> menu
  if (btnLongPress()) {
    changeState(STATE_MENU);
    return;
  }

  if (gameResult != RESULT_NONE) {
    changeState(STATE_RESULT);
    return;
  }

  int dx, dy;
  joyRead(dx, dy, true);

  if (dx != 0 || dy != 0) {
    cursorX = (cursorX + dx + 3) % 3;
    cursorY = (cursorY + dy + 3) % 3;
    needDraw = true;
    gameStatusMsg = "";
  }

  if (btnClick()) {
    consumeClick();
    if (board[cursorY][cursorX] == CELL_EMPTY) {
      placeMove(cursorX, cursorY, currentPlayer);
      gameStatusMsg = "";

      if (checkEndGame()) {
        changeState(STATE_RESULT);
        return;
      }

      currentPlayer = (currentPlayer == CELL_X) ? CELL_O : CELL_X;
    } else {
      gameStatusMsg = "Ocupada!";
    }
    needDraw = true;
  }

  if (millis() - lastBlinkTime >= CURSOR_BLINK_MS) {
    needDraw = true;
  }

  if (needDraw) {
    drawGameScreen("Local", gameStatusMsg);
  }
}

// --- MENU ONLINE ---
void loopOnlineMenu() {
  bool needDraw = stateJustEntered;
  if (stateJustEntered) {
    showingMac = false;
    stateJustEntered = false;
  }

  // Long press -> menu principal
  if (btnLongPress()) {
    showingMac = false;
    changeState(STATE_MENU);
    return;
  }

  // Si estamos mostrando MAC, esperar click para volver
  if (showingMac) {
    if (btnClick()) {
      consumeClick();
      showingMac = false;
      needDraw = true;
    }
    if (needDraw) {
      drawShowMac();
    }
    return;
  }

  int dx, dy;
  joyRead(dx, dy);

  if (dy != 0) {
    onlineMenuIndex += dy;
    if (onlineMenuIndex < 0) onlineMenuIndex = ONLINE_MENU_ITEMS - 1;
    if (onlineMenuIndex >= ONLINE_MENU_ITEMS) onlineMenuIndex = 0;
    needDraw = true;
  }

  if (btnClick()) {
    consumeClick();
    switch (onlineMenuIndex) {
      case 0: // Host (X)
        isHost = true;
        if (!espNowReady) espNowInit();
        resetBoard();
        peerConnected = false;
        waitingAck = false;
        localSeq = 0;
        lastRecvSeq = 0xFFFF;
        connectStartTime = millis();
        onlineConnecting = true;
        prevGameState = STATE_ONLINE_GAME;
        changeState(STATE_ONLINE_CONNECT);
        return;

      case 1: // Cliente (O)
        isHost = false;
        if (!espNowReady) espNowInit();
        resetBoard();
        peerConnected = false;
        waitingAck = false;
        localSeq = 0;
        lastRecvSeq = 0xFFFF;
        connectStartTime = millis();
        onlineConnecting = true;
        prevGameState = STATE_ONLINE_GAME;
        changeState(STATE_ONLINE_CONNECT);
        return;

      case 2: // Ver MAC
        showingMac = true;
        // Imprimir MAC por Serial tambien
        {
          char macStr[18];
          macToStr(myMac, macStr);
          Serial.print(F("Mi MAC: "));
          Serial.println(macStr);
        }
        needDraw = true;
        break;

      case 3: // Emparejar automatico (como host)
        isHost = true;
        if (!espNowReady) espNowInit();
        resetBoard();
        peerConnected = false;
        waitingAck = false;
        localSeq = 0;
        lastRecvSeq = 0xFFFF;
        connectStartTime = millis();
        onlineConnecting = true;
        prevGameState = STATE_ONLINE_GAME;
        changeState(STATE_ONLINE_CONNECT);
        return;

      case 4: // Volver
        changeState(STATE_MENU);
        return;
    }
  }

  if (needDraw) {
    drawOnlineMenu();
  }
}

// --- CONEXION ONLINE ---
void loopOnlineConnect() {
  static unsigned long lastHelloTime = 0;

  if (stateJustEntered) {
    lastHelloTime = 0;
    stateJustEntered = false;
  }

  // Long press -> cancelar y volver
  if (btnLongPress()) {
    onlineConnecting = false;
    espNowDeinit();
    changeState(STATE_ONLINE_MENU);
    return;
  }

  // Procesar mensajes entrantes
  espNowProcessIncoming();

  // Host: enviar HELLO periodicamente por broadcast
  if (isHost && !peerConnected) {
    if (millis() - lastHelloTime >= 1000) {
      espNowSendHello();
      lastHelloTime = millis();
    }
  }

  // Si se conecto, pasar al juego
  if (peerConnected) {
    Serial.println(F("Emparejamiento exitoso!"));
    resetBoard();
    changeState(STATE_ONLINE_GAME);
    return;
  }

  // Timeout
  if (millis() - connectStartTime >= CONN_TIMEOUT_MS) {
    onlineConnecting = false;
    // Pantalla de timeout
    oled.clearDisplay();
    oled.setTextSize(1);
    oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(10, 15);
    oled.print(F("Tiempo agotado"));
    oled.setCursor(10, 32);
    oled.print(F("Click: Reintentar"));
    oled.setCursor(10, 46);
    oled.print(F("Mantener: Menu"));
    oled.display();

    if (btnClick()) {
      consumeClick();
      connectStartTime = millis();
      onlineConnecting = true;
    }
    return;
  }

  // Redibujar (animacion de puntos)
  drawConnecting();
}

// --- JUEGO ONLINE ---
void loopOnlineGame() {
  bool needDraw = stateJustEntered;
  if (stateJustEntered) {
    gameStatusMsg = "Conectado";
    stateJustEntered = false;
  }

  // Long press -> menu (desconectar)
  if (btnLongPress()) {
    espNowDeinit();
    changeState(STATE_MENU);
    return;
  }

  // Procesar mensajes entrantes
  espNowProcessIncoming();
  espNowRetryCheck();

  // Verificar conexion perdida
  if (!peerConnected) {
    oled.clearDisplay();
    oled.setTextSize(1);
    oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(10, 10);
    oled.print(F("Conexion perdida"));
    oled.setCursor(10, 30);
    oled.print(F("Click: Reintentar"));
    oled.setCursor(10, 44);
    oled.print(F("Mantener: Menu"));
    oled.display();

    if (btnClick()) {
      consumeClick();
      peerConnected = true;
      waitingAck = false;
      needDraw = true;
    }
    return;
  }

  // Verificar fin de juego
  if (checkEndGame()) {
    changeState(STATE_RESULT);
    return;
  }

  // Determinar si es nuestro turno
  bool myTurn = (isHost && currentPlayer == CELL_X) ||
                (!isHost && currentPlayer == CELL_O);

  if (myTurn && !waitingAck) {
    int dx, dy;
    joyRead(dx, dy, true);

    if (dx != 0 || dy != 0) {
      cursorX = (cursorX + dx + 3) % 3;
      cursorY = (cursorY + dy + 3) % 3;
      needDraw = true;
      gameStatusMsg = "Tu turno";
    }

    if (btnClick()) {
      consumeClick();
      if (board[cursorY][cursorX] == CELL_EMPTY) {
        placeMove(cursorX, cursorY, currentPlayer);
        espNowSendMove(cursorX, cursorY, currentPlayer);
        gameStatusMsg = "Enviando..";
      } else {
        gameStatusMsg = "Ocupada!";
      }
      needDraw = true;
    }

    // Mensaje por defecto si no hay otro
    if (gameStatusMsg[0] == '\0' ||
        strcmp(gameStatusMsg, "Esperando..") == 0 ||
        strcmp(gameStatusMsg, "Conectado") == 0) {
      gameStatusMsg = "Tu turno";
    }
  } else if (waitingAck) {
    gameStatusMsg = "Enviando..";
  } else {
    gameStatusMsg = "Esperando..";
  }

  if (millis() - lastBlinkTime >= CURSOR_BLINK_MS) {
    needDraw = true;
  }

  if (needDraw) {
    const char* modoLabel = isHost ? "Host(X)" : "Cli(O)";
    drawGameScreen(modoLabel, gameStatusMsg);
  }
}

// --- PANTALLA DE RESULTADO ---
void loopResult() {
  if (stateJustEntered) {
    drawResult();
    stateJustEntered = false;
  }

  // Procesar mensajes ESP-NOW si estamos en modo online
  if (prevGameState == STATE_ONLINE_GAME && espNowReady) {
    espNowProcessIncoming();
  }

  if (btnClick()) {
    consumeClick();
    resetBoard();

    // Si era online, notificar al otro
    if (prevGameState == STATE_ONLINE_GAME && peerConnected) {
      espNowSendReset();
    }

    changeState(prevGameState);
    return;
  }

  if (btnLongPress()) {
    if (prevGameState == STATE_ONLINE_GAME) {
      espNowDeinit();
    }
    changeState(STATE_MENU);
  }
}

// ============================================================================
//                              SETUP
// ============================================================================

void setup() {
  Serial.begin(115200);
  Serial.println(F("=== GATO ELECTRONICO - Tostatronic ==="));

  // Resolucion ADC 12 bits
  analogReadResolution(12);

  // Joystick SW con pullup
  pinMode(JOY_SW, INPUT_PULLUP);

  // Auto-calibrar centro del joystick (promedio de 16 lecturas en reposo)
  long sumX = 0, sumY = 0;
  for (int i = 0; i < 16; i++) {
    sumX += analogRead(JOY_VRX);
    sumY += analogRead(JOY_VRY);
    delay(2);
  }
  joyCenterX = sumX / 16;
  joyCenterY = sumY / 16;
  Serial.printf("Joystick centro: X=%d Y=%d\n", joyCenterX, joyCenterY);

  // Inicializar I2C y OLED
  Wire.begin(OLED_SDA, OLED_SCL);
  if (!oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println(F("ERROR: No se encontro OLED SSD1306"));
    while (true) { delay(1000); }
  }
  oled.clearDisplay();
  oled.display();

  // Cargar configuracion desde NVS
  loadSettings();

  // Obtener MAC propia (desde eFuse, no requiere WiFi activo)
  WiFi.mode(WIFI_STA);
  esp_read_mac(myMac, ESP_MAC_WIFI_STA);
  char macStr[18];
  macToStr(myMac, macStr);
  Serial.print(F("Mi MAC: "));
  Serial.println(macStr);

  // Estado inicial
  appState = STATE_SPLASH;
  stateJustEntered = true;
  splashStart = millis();
}

// ============================================================================
//                              LOOP PRINCIPAL
// ============================================================================

void loop() {
  updateButton();

  switch (appState) {
    case STATE_SPLASH:         loopSplash();         break;
    case STATE_MENU:           loopMenu();            break;
    case STATE_SETTINGS:       loopSettings();        break;
    case STATE_ABOUT:          loopAbout();           break;
    case STATE_GAME_AI:        loopGameAI();          break;
    case STATE_GAME_LOCAL:     loopGameLocal();       break;
    case STATE_ONLINE_MENU:    loopOnlineMenu();      break;
    case STATE_ONLINE_CONNECT: loopOnlineConnect();   break;
    case STATE_ONLINE_GAME:    loopOnlineGame();      break;
    case STATE_RESULT:         loopResult();          break;
  }
}
