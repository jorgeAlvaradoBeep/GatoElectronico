# GATO ELECTRONICO - Guia Rapida
## Por Tostatronic | www.tostatronic.com

---

## 1. Librerias a instalar (Arduino IDE)

Desde **Sketch > Incluir Libreria > Administrar Bibliotecas**:

| Libreria | Autor | Notas |
|---|---|---|
| **Adafruit SSD1306** | Adafruit | Driver OLED |
| **Adafruit GFX Library** | Adafruit | Graficos base (se instala como dependencia) |

**Board Manager**: Instalar **esp32 by Espressif Systems** (version 2.x o 3.x).

Las librerias `WiFi`, `esp_now`, `Preferences` y `esp_wifi.h` vienen incluidas con el core ESP32.

> **NOTA sobre compatibilidad**: El codigo incluye deteccion automatica de version
> del ESP-IDF para el callback de ESP-NOW. Si usas ESP32 Arduino Core 2.x (ESP-IDF 4.x),
> el `#if` selecciona la firma antigua automaticamente. Con Core 3.x (ESP-IDF 5.x), usa la nueva.

---

## 2. Cableado

### ESP32 DevKit V1 -> OLED SSD1306 I2C (0.96")

| OLED | ESP32 |
|------|-------|
| VCC  | 3.3V  |
| GND  | GND   |
| SDA  | GPIO 21 |
| SCL  | GPIO 22 |

### ESP32 DevKit V1 -> Joystick Analogico

| Joystick | ESP32 |
|----------|-------|
| VCC (5V) | 3.3V (o 5V si el modulo lo soporta) |
| GND      | GND   |
| VRx      | GPIO 34 |
| VRy      | GPIO 35 |
| SW       | GPIO 32 |

> **Nota**: GPIO 34 y 35 son solo entrada (sin pullup interno).
> GPIO 32 se configura con INPUT_PULLUP en software.
> Si el boton SW no tiene pullup externo, el pullup interno de GPIO 32 es suficiente.

### Diagrama visual

```
                ESP32 DevKit V1
                +-----------+
          3.3V -|           |- GND
               -|           |-
    OLED SDA - -| GPIO 21   |- GPIO 34 - Joystick VRx
    OLED SCL - -| GPIO 22   |- GPIO 35 - Joystick VRy
               -|           |- GPIO 32 - Joystick SW
               -|           |-
                +-----------+
```

---

## 3. Controles (Joystick)

| Accion | Gesto |
|--------|-------|
| Mover cursor / Navegar menu | Inclinar joystick (arriba/abajo/izq/der) |
| Seleccionar / Colocar pieza | **Click corto** (presionar y soltar rapido) |
| Volver al menu principal | **Mantener presionado >= 1.5 segundos** |
| Editar valor en Ajustes | Seleccionar con click, luego **izq/der** para cambiar, **click** para guardar |

---

## 4. Como cambiar entre modos

1. Al encender, se muestra el splash de **TOSTATRONIC** (2 segundos).
2. Aparece el **menu principal**:
   - `1) Vs IA` - Jugar contra la inteligencia artificial (Minimax)
   - `2) 2P Local` - Dos jugadores en la misma ESP32 (turnos X/O)
   - `3) Online` - Submenu para juego entre dos ESP32 (ESP-NOW)
   - `Ajustes` - Calibracion del joystick (deadzone, invertir ejes, velocidad)
   - `Acerca de` - Informacion de Tostatronic
3. Navegar con joystick **arriba/abajo** y **click** para entrar.
4. Desde cualquier pantalla de juego: **mantener presionado** para volver al menu.

---

## 5. Pasos para emparejar Online (Host/Cliente)

### Metodo 1: Emparejamiento automatico por broadcast (recomendado)

**ESP32 #1 (Host):**
1. Menu > `3) Online` > `Host (X)` (o `Emparejar auto`)
2. Espera mostrando "Conectando..." y su MAC

**ESP32 #2 (Cliente):**
1. Menu > `3) Online` > `Cliente (O)`
2. Espera y escucha broadcast del Host

**Resultado:** Se emparejan automaticamente. Las MACs se guardan en NVS para futuras sesiones.

### Metodo 2: MAC manual (si el broadcast no funciona)

1. En cada ESP32, ve a `3) Online` > `Ver MAC`
2. Anota la MAC que aparece en pantalla (o abre Serial Monitor a 115200 baud)
3. En el codigo fuente, busca la linea:
   ```cpp
   uint8_t peerMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
   ```
4. Reemplaza con la MAC del **otro** ESP32. Ejemplo:
   ```cpp
   uint8_t peerMac[6] = {0x24, 0x6F, 0x28, 0xAA, 0xBB, 0xCC};
   ```
5. Sube el codigo a cada ESP32 con la MAC del otro configurada.
6. Inicia como Host en uno y Cliente en el otro.

### Notas importantes del modo Online:
- Ambas ESP32 deben estar en el **mismo canal WiFi** (canal 1 por defecto).
- El **Host siempre juega con X** y empieza primero.
- El **Cliente siempre juega con O**.
- Si se pierde la conexion, aparece pantalla con opciones de reintentar o volver al menu.
- El protocolo incluye reintentos automaticos (5 intentos) y proteccion contra mensajes duplicados.

---

## 6. Como ver y copiar la MAC

### En pantalla OLED:
- Menu > `3) Online` > `Ver MAC`
- Muestra la direccion MAC WiFi STA del ESP32

### Por Serial Monitor:
- Abrir Serial Monitor a **115200 baud**
- Al encender, imprime: `Mi MAC: XX:XX:XX:XX:XX:XX`
- Tambien al seleccionar "Ver MAC" desde el menu Online

---

## 7. Menu Ajustes

| Parametro | Rango | Default | Descripcion |
|-----------|-------|---------|-------------|
| Zona muerta | 100-1500 | 500 | Deadzone del joystick (mayor = menos sensible) |
| Invertir X | Si/No | No | Invierte eje horizontal |
| Invertir Y | Si/No | No | Invierte eje vertical |
| Velocidad | 50-500ms | 200ms | Cooldown entre movimientos (menor = mas rapido) |
| Restaurar | - | - | Vuelve a los valores por defecto |

Los ajustes se guardan automaticamente en **NVS** (memoria no volatil) al confirmar con click.
Persisten entre reinicios.

---

## 8. Arquitectura del proyecto

### Maquina de estados:
```
SPLASH -> MENU -> GAME_AI      (Modo 1: vs IA Minimax)
               -> GAME_LOCAL   (Modo 2: 2P local)
               -> ONLINE_MENU -> ONLINE_CONNECT -> ONLINE_GAME (Modo 3)
               -> SETTINGS     (Calibracion joystick)
               -> ABOUT        (Info Tostatronic)

Cualquier GAME -> RESULT -> (reiniciar mismo modo o MENU)
```

### Modulos logicos:
- **Joystick**: Lectura analogica con deadzone, cooldown, debounce, deteccion click/long-press
- **Display**: Dibujo OLED (splash, menus, tablero 3x3 con HUD, resultados)
- **Game Logic**: Tablero, validacion, deteccion de ganador/empate
- **IA Minimax**: Alpha-beta pruning, evaluacion con preferencia por victoria rapida
- **ESP-NOW**: Protocolo con handshake, seq/ACK/retry, proteccion duplicados
- **NVS**: Persistencia de configuracion y MAC del peer con Preferences

### Protocolo ESP-NOW:
```
HELLO       -> (broadcast) Host anuncia presencia
HELLO_ACK   -> Cliente responde con su MAC
MOVE        -> {x, y, player, seq} Jugada
ACK         -> {seq, ok} Confirmacion
RESET       -> Reiniciar partida
RESET_ACK   -> Confirmacion de reinicio
```
