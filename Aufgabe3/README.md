# RTEMS GPIO-Steuerung mit Threads

## Kurzbeschreibung

Dieses Projekt enthaelt die Loesung zur BHT-RTEMS-Uebungsaufgabe fuer den
Raspberry Pi 2 mit Breakout Board. Die Anwendung steuert drei GPIOs:

| GPIO | Funktion |
| --- | --- |
| GPIO4 | LED A, zyklisches Blinksignal |
| GPIO17 | Interrupt-Eingang fuer fallende Flanken |
| GPIO18 | LED B, Toggle bei erkannter fallender Flanke |

GPIO4 wird mit GPIO17 verbunden. Dadurch loest jede fallende Flanke des
Blinksignals einen Interrupt aus. Thread B reagiert auf dieses Ereignis und
toggelt GPIO18.

## Dateien

| Datei | Zweck |
| --- | --- |
| `gpio_blink.c` | Vollstaendiger RTEMS-C-Quellcode |
| `console_output.txt` | Konsolenlog fuer die Abgabe |
| `Makefile` | Build-Konfiguration fuer `gpio_blink.exe` und `kernel.img` |
| `kernel.img` | Fertig gebautes bootbares Raw-Image fuer den Raspberry Pi |
| `startQemuRaspi` | Hilfsskript fuer den QEMU-Test |
| `bcm2709-rpi-2-b.dtb` | Device Tree fuer den QEMU-Test |
| `.gitignore` | Ignoriert erzeugte Build-Artefakte |

Die Datei `gpio_blink.exe` wird nicht versioniert, sondern aus dem Quellcode
erzeugt. `kernel.img` liegt zusaetzlich fertig gebaut fuer die Abgabe bei.

## Umsetzung

Die Anwendung nutzt klassische RTEMS-Tasks:

| Task | Prioritaet | Aufgabe |
| --- | ---: | --- |
| Thread A | 10 | GPIO4 zyklisch ein- und ausschalten |
| Thread B | 15 | Auf GPIO17-Interrupt warten und GPIO18 toggeln |
| Thread SIM | 16 | Optional: GPIO4->GPIO17-Bruecke fuer QEMU simulieren |
| Thread C | 20 | Status jede Sekunde ausgeben |
| Thread UART | 25 | Blinkintervall ueber serielle Eingabe aendern |

Gemeinsame Daten wie Blinkintervall, GPIO4-Zustand und Toggle-Zaehler werden
ueber einen RTEMS-Mutex geschuetzt. Die Kommunikation zwischen GPIO17-ISR und
Thread B erfolgt ueber ein zaehlendes RTEMS-Semaphor.

## Build

Voraussetzung ist eine installierte RTEMS-7-Toolchain mit Raspberry-Pi-2-BSP.
Der Build kann ueber das Makefile gestartet werden:

```bash
make
```

Dieser Standard-Build erzeugt `gpio_blink.exe` und `kernel.img` ohne
QEMU-Brueckensimulation. Das ist der Build fuer den Raspberry Pi.

Fuer eine QEMU-Simulation mit nachgebildeter GPIO4->GPIO17-Drahtbruecke kann
ein separater Build erzeugt werden:

```bash
make qemu-sim
```

Dabei entstehen `gpio_blink_qemu_sim.exe` und `kernel_qemu_sim.img`. In diesem
Build ist `ENABLE_QEMU_BRIDGE_SIM=1` gesetzt. Ausserdem wird das
Standardintervall fuer die Simulation auf `750 ms` gesetzt. Dadurch trifft die
Statusausgabe im Sekundentakt nicht immer dieselbe GPIO4-Phase. Der normale
Pi-Build bleibt davon getrennt und nutzt weiterhin `500 ms`.

Alternativ kann der Build manuell ausgefuehrt werden:

```bash
export PATH=/Users/s91684/r/opt/rtems/7/bin:$PATH
export PKG_CONFIG_PATH=/Users/s91684/r/opt/rtems/7/lib/pkgconfig

arm-rtems7-gcc $(pkg-config --cflags arm-rtems7-raspberrypi2) \
  -O2 -g -Wall -Wextra \
  -o gpio_blink.exe \
  gpio_blink.c \
  $(pkg-config --libs arm-rtems7-raspberrypi2)
```

Das bootbare Image wird aus der ELF-Datei erzeugt:

```bash
arm-rtems7-objcopy -O binary --strip-all gpio_blink.exe kernel.img
```

## QEMU-Test

Der QEMU-Test kann mit dem Skript `startQemuRaspi` gestartet werden:

```bash
./startQemuRaspi gpio_blink.exe
```

QEMU prueft, ob RTEMS und die Anwendung starten, alle Threads angelegt werden
und die Konsolenausgabe erscheint. Die echte GPIO-Flankenerkennung kann QEMU
nicht vollstaendig pruefen, weil dort keine elektrische Verbindung zwischen
GPIO4 und GPIO17 existiert.

Fuer einen QEMU-Test mit simulierter Drahtbruecke:

```bash
make qemu-sim
./startQemuRaspi gpio_blink_qemu_sim.exe
```

Dann startet zusaetzlich `Thread SIM`. Dieser beobachtet den von Thread A
verwalteten GPIO4-Zustand und signalisiert bei einem Wechsel von AN nach AUS
dieselbe fallende Flanke an Thread B, die auf echter Hardware ueber GPIO17
ausgeloest wuerde. Dadurch steigt `Toggles GPIO18` auch in QEMU. Der
Simulationsbuild verwendet standardmaessig `750 ms`, damit die Ausgabe fuer
GPIO4 sichtbar zwischen `AN` und `AUS` wechselt.

## Raspberry-Pi-Test

Fuer den Hardwaretest wird `kernel.img` auf die Boot-Partition der SD-Karte
kopiert. Die verwendete `config.txt` enthaelt:

```text
dtoverlay=disable-bt
kernel_address=0x200000
kernel=kernel.img
```

Wichtig ist die Verbindung von GPIO4 nach GPIO17. Danach sollte folgendes
Verhalten sichtbar sein:

1. GPIO4 blinkt mit dem aktuellen Intervall.
2. GPIO17 erkennt die fallende Flanke von GPIO4.
3. GPIO18 toggelt bei jeder erkannten fallenden Flanke.
4. Der Zaehler `Toggles GPIO18` steigt in der Konsolenausgabe.

## UART-Bedienung

Das Blinkintervall kann zur Laufzeit ueber die serielle Konsole geaendert
werden:

| Eingabe | Wirkung |
| --- | --- |
| `250` + Enter | Intervall auf 250 ms setzen |
| `500` + Enter | Intervall auf 500 ms setzen |
| `750` + Enter | Intervall auf 750 ms setzen |
| `1000` + Enter | Intervall auf 1000 ms setzen |
| `+` | Intervall halbieren |
| `-` | Intervall verdoppeln |
| `h` oder `?` | Hilfe anzeigen |

Nach einer gueltigen Eingabe erscheint zum Beispiel:

```text
[UART] Eingabe gelesen: 500
[INFO] Blinkintervall geaendert: 500 ms
```

Die UART-Eingabe laeuft im Raw/No-Echo-Modus. Die Zeichen werden dadurch direkt
vom Programm gelesen, aber nicht einzeln auf die Konsole zurueckgeschrieben.
Erst nach Enter wird der vollstaendige Wert ausgegeben und verarbeitet. Dadurch
werden Zahlen wie `500` nicht mehr durch sekundenweise Statuszeilen getrennt.

## Erwartete Ausgabe

Die Anwendung gibt jede Sekunde eine Statuszeile aus:

```text
[T=  34s] GPIO4: AN  | Toggles GPIO18:   43 | Intervall:   500 ms
```

Bei kleinerem Intervall steigt der Toggle-Zaehler schneller. Bei `250 ms`
Intervall wird ungefaehr zweimal pro Sekunde getoggelt, bei `500 ms`
ungefaehr einmal pro Sekunde und bei `1000 ms` ungefaehr alle zwei Sekunden.

## Abgabe

Fuer die Abgabe sind in diesem Ordner die geforderten Dateien enthalten:

- `gpio_blink.c`
- `console_output.txt`
- `README.md`
- `Makefile` als Build-Konfiguration fuer das Git-Repository
- `kernel.img` als fertig gebautes bootbares Image

Die Datei `gpio_blink.exe` kann mit `make` lokal neu gebaut werden.
`kernel.img` liegt fertig gebaut bei und kann bei Bedarf ebenfalls mit `make`
neu erzeugt werden.
