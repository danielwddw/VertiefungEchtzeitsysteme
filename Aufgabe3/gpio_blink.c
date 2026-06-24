/**
 * @file    gpio_blink.c
 * @brief   RTEMS GPIO-Steuerung: LED-Blinken mit Thread-Synchronisation
 *
 * BHT Berlin - Masterstudiengang Embedded Systems
 * Modul: Vertiefung Echtzeitsysteme
 *
 * Hardware:
 *   - Raspberry Pi mit Freenove Breakout Board
 *   - GPIO4  -> LED A (Blinken, konfigurierbares Intervall)
 *   - GPIO18 -> LED B (Toggle bei GPIO4 High->Low)
 *   - GPIO17 -> Drahtbrücke von GPIO4 (Flankenerkennung, fallende Flanke)
 *
 * Threads:
 *   - Thread A (Prio 10): GPIO4 Ein/Aus schalten
 *   - Thread B (Prio 15): auf GPIO17-Interrupt warten, GPIO18 togglen
 *   - Thread C (Prio 20): Sekundentakt, Konsolenausgabe
 *   - Thread UART (Prio 25): Blinkintervall ueber serielle Eingabe setzen
 *   - Thread SIM (optional): simuliert in QEMU die Drahtbruecke GPIO4 -> GPIO17
 *
 * Build:
 *   Siehe README.md. Die Anwendung wird fuer den BSP arm/raspberrypi2
 *   mit arm-rtems7-gcc gebaut und per objcopy zu kernel.img konvertiert.
 */

#include <rtems.h>
#include <rtems/bspIo.h>        /* printk() */
#include <bsp/gpio.h>           /* rtems_gpio_* */
#include <errno.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

/* =========================================================================
 * Prototype definition
 * ========================================================================= */
rtems_task Init(rtems_task_argument arg);

/* =========================================================================
 * Konstanten und Konfiguration
 * ========================================================================= */

#define GPIO_LED_A          4       /**< GPIO-Pin für LED A (Blinken) */
#define GPIO_LED_B          18      /**< GPIO-Pin für LED B (Toggle) */
#define GPIO_IRQ_IN         17      /**< GPIO-Pin für Flankenerkennung (Drahtbrücke von GPIO4) */

#ifndef BLINK_INTERVAL_DEFAULT_MS
#define BLINK_INTERVAL_DEFAULT_MS   500     /**< Standard-Blinkintervall in ms */
#endif
#define BLINK_INTERVAL_MIN_MS       1       /**< Minimales Blinkintervall */
#define BLINK_INTERVAL_MAX_MS       10000   /**< Maximales Blinkintervall */
#define UART_INPUT_MAX_LEN          16      /**< Maximale Laenge fuer Zahlen-Eingabe */

#ifndef ENABLE_QEMU_BRIDGE_SIM
#define ENABLE_QEMU_BRIDGE_SIM      0       /**< 1: GPIO4->GPIO17-Bruecke in QEMU simulieren */
#endif

#define QEMU_BRIDGE_SIM_POLL_MS     1       /**< Abtastintervall fuer die QEMU-Brueckensimulation */

/** Stack-Größe für alle Threads (Bytes) */
#define THREAD_STACK_SIZE   (16 * 1024)

/** Task-Prioritäten (kleinerer Wert = höhere Priorität in RTEMS) */
#define PRIO_THREAD_A       10
#define PRIO_THREAD_B       15
#define PRIO_THREAD_SIM     16
#define PRIO_THREAD_C       20
#define PRIO_THREAD_UART    25

/* =========================================================================
 * Globale Zustandsvariablen (Thread-geschützt durch mutex_state)
 * ========================================================================= */

/** Aktuelles Blinkintervall für GPIO4 (ms) — von Thread A gelesen */
static volatile uint32_t blink_interval_ms = BLINK_INTERVAL_DEFAULT_MS;

/** Aktueller Zustand der LED A: true = AN, false = AUS */
static volatile bool led_a_state = false;

/** Zähler: Anzahl der High->Low-Übergänge an GPIO4 */
static volatile uint32_t toggle_count = 0;

/** Laufzeit in Sekunden (für Konsolenausgabe) */
static volatile uint32_t uptime_sec = 0;

/* =========================================================================
 * RTEMS-Objekte
 * ========================================================================= */

/** Mutex zum Schutz der gemeinsamen Zustandsvariablen */
static rtems_id mutex_state = RTEMS_ID_NONE;

/** Semaphor: wird vom GPIO17-Interrupt freigegeben und von Thread B abgewartet */
static rtems_id sem_gpio17_irq = RTEMS_ID_NONE;

/** Task-IDs */
static rtems_id task_id_a = RTEMS_ID_NONE;
static rtems_id task_id_b = RTEMS_ID_NONE;
static rtems_id task_id_c = RTEMS_ID_NONE;
static rtems_id task_id_uart = RTEMS_ID_NONE;
#if ENABLE_QEMU_BRIDGE_SIM
static rtems_id task_id_sim = RTEMS_ID_NONE;
#endif

/* =========================================================================
 * Hilfsmakro: RTEMS-Returncodes prüfen
 * ========================================================================= */

/**
 * Prüft einen RTEMS-Statuscode. Bei Fehler: Fehlermeldung ausgeben und
 * Applikation anhalten (rtems_fatal_error_occurred).
 */
#define CHECK_SC(sc, msg) \
    do { \
        if ((sc) != RTEMS_SUCCESSFUL) { \
            printk("[FEHLER] %s: %s (Code %d)\n", __func__, (msg), (sc)); \
            rtems_fatal_error_occurred((uint32_t)(sc)); \
        } \
    } while (0)

/* =========================================================================
 * Öffentliche API zur Laufzeitänderung des Blinkintervalls
 * ========================================================================= */

/**
 * @brief  Setzt das Blinkintervall von GPIO4 thread-sicher.
 * @param  ms  Neues Intervall in Millisekunden [1 .. 10000]
 * @return true bei Erfolg, false bei ungültigem Wert
 */
static bool set_blink_interval(uint32_t ms)
{
    if (ms < BLINK_INTERVAL_MIN_MS || ms > BLINK_INTERVAL_MAX_MS) {
        printk("[WARN] set_blink_interval: Wert %u ms außerhalb [%u, %u]\n",
               ms, BLINK_INTERVAL_MIN_MS, BLINK_INTERVAL_MAX_MS);
        return false;
    }

    rtems_status_code sc = rtems_semaphore_obtain(mutex_state,
                                                   RTEMS_WAIT,
                                                   RTEMS_NO_TIMEOUT);
    CHECK_SC(sc, "mutex_state obtain in set_blink_interval");

    blink_interval_ms = ms;

    sc = rtems_semaphore_release(mutex_state);
    CHECK_SC(sc, "mutex_state release in set_blink_interval");

    printk("[INFO] Blinkintervall geaendert: %u ms\n", ms);
    return true;
}

/**
 * @brief  Liest das aktuelle Blinkintervall thread-sicher.
 */
static uint32_t get_blink_interval(void)
{
    uint32_t ms;
    rtems_status_code sc = rtems_semaphore_obtain(mutex_state,
                                                   RTEMS_WAIT,
                                                   RTEMS_NO_TIMEOUT);
    CHECK_SC(sc, "mutex_state obtain in get_blink_interval");

    ms = blink_interval_ms;

    sc = rtems_semaphore_release(mutex_state);
    CHECK_SC(sc, "mutex_state release in get_blink_interval");

    return ms;
}

/**
 * @brief  Gibt eine kurze Bedienhilfe auf der seriellen Konsole aus.
 */
static void uart_print_help(void)
{
    printk("\n[UART] Eingabe:\n");
    printk("  Zahl + Enter : Blinkintervall in ms setzen, z.B. 200\n");
    printk("  +            : Intervall halbieren\n");
    printk("  -            : Intervall verdoppeln\n");
    printk("  h oder ?     : Hilfe anzeigen\n\n");
}

/**
 * @brief  Schaltet die serielle Eingabe auf Raw/No-Echo.
 *
 * Ohne Raw-Mode puffert Termios die Eingabe im kanonischen Line-Mode. Dann
 * kommen Zeichen erst nach Enter bei der Anwendung an und Terminal-Echo kann
 * sich mit der sekündlichen Statusausgabe vermischen. Im Raw-Mode liest der
 * UART-Thread jedes Zeichen direkt und entscheidet selbst, wann etwas auf der
 * Konsole ausgegeben wird.
 */
static void uart_enable_raw_input(void)
{
    struct termios tio;

    if (tcgetattr(STDIN_FILENO, &tio) != 0) {
        printk("[WARN] UART Raw-Mode nicht aktivierbar: tcgetattr errno=%d\n", errno);
        return;
    }

    tio.c_iflag &= ~(ICRNL | INLCR | IXON);
    tio.c_lflag &= ~(ICANON | ECHO | ECHOE | IEXTEN | ISIG);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;

    if (tcsetattr(STDIN_FILENO, TCSANOW, &tio) != 0) {
        printk("[WARN] UART Raw-Mode nicht aktivierbar: tcsetattr errno=%d\n", errno);
        return;
    }

    setvbuf(stdin, NULL, _IONBF, 0);
    printk("[UART] Raw-Mode aktiv: Zeichen werden direkt gelesen, Echo erfolgt kontrolliert\n");
}

/**
 * @brief  Liest genau ein Zeichen aus der seriellen Konsole.
 */
static int uart_read_char(void)
{
    return getchar();
}

/**
 * @brief  Wert aus einer UART-Zeile auswerten.
 */
static void uart_handle_line(const char *line)
{
    char *end = NULL;
    unsigned long value = strtoul(line, &end, 10);

    if (line[0] == '\0') {
        return;
    }

    if (end == line || *end != '\0') {
        printk("[UART] Ungueltige Eingabe: %s\n", line);
        uart_print_help();
        return;
    }

    set_blink_interval((uint32_t)value);
}

/* =========================================================================
 * Thread A: GPIO4 Blinken
 * ========================================================================= */

/**
 * @brief  Thread A — schaltet GPIO4 zyklisch ein und aus.
 *
 * Liest das aktuelle Intervall zu Beginn jeder Ein- bzw. Aus-Phase
 * neu aus der gemeinsamen Variable (Mutex-geschützt), sodass Änderungen
 * zur Laufzeit sofort wirksam werden.
 */
static rtems_task thread_a(rtems_task_argument arg)
{
    (void)arg;

    printk("[Thread A] gestartet\n");

    while (true) {
        rtems_status_code sc;
        uint32_t interval_ms;

        /* --- AN-Phase --- */
        sc = rtems_semaphore_obtain(mutex_state, RTEMS_WAIT, RTEMS_NO_TIMEOUT);
        CHECK_SC(sc, "Thread A: mutex obtain (AN)");
        led_a_state = true;
        interval_ms = blink_interval_ms;
        sc = rtems_semaphore_release(mutex_state);
        CHECK_SC(sc, "Thread A: mutex release (AN)");

        sc = rtems_gpio_set(GPIO_LED_A);
        CHECK_SC(sc, "Thread A: GPIO4 setzen");

        rtems_task_wake_after(RTEMS_MILLISECONDS_TO_TICKS(interval_ms));

        /* --- AUS-Phase --- */
        sc = rtems_semaphore_obtain(mutex_state, RTEMS_WAIT, RTEMS_NO_TIMEOUT);
        CHECK_SC(sc, "Thread A: mutex obtain (AUS)");
        led_a_state = false;
        interval_ms = blink_interval_ms;
        sc = rtems_semaphore_release(mutex_state);
        CHECK_SC(sc, "Thread A: mutex release (AUS)");

        sc = rtems_gpio_clear(GPIO_LED_A);
        CHECK_SC(sc, "Thread A: GPIO4 loeschen");

        rtems_task_wake_after(RTEMS_MILLISECONDS_TO_TICKS(interval_ms));
    }

    /* Wird nie erreicht */
    rtems_task_delete(RTEMS_SELF);
}

/* =========================================================================
 * GPIO17-Interrupt und Thread B
 * ========================================================================= */

/**
 * @brief  Meldet eine erkannte fallende Flanke an Thread B.
 *
 * Diese Funktion wird sowohl vom echten GPIO17-Interrupt als auch optional von
 * der QEMU-Brueckensimulation verwendet. Thread B bleibt dadurch unveraendert.
 */
static rtems_status_code signal_gpio17_falling_edge(void)
{
    return rtems_semaphore_release(sem_gpio17_irq);
}

/**
 * @brief  GPIO17-ISR fuer fallende Flanken.
 *
 * Die ISR macht bewusst nur das Minimum: Sie signalisiert Thread B per
 * Semaphor. GPIO18, Zaehler und Ausgabe werden im Thread-Kontext behandelt.
 */
static rtems_gpio_irq_state gpio17_isr(void *arg)
{
    (void)arg;

    (void)signal_gpio17_falling_edge();

    return IRQ_HANDLED;
}

/**
 * @brief  Thread B - wartet auf GPIO17-Interrupt, togglet GPIO18,
 *         erhoeht den Zaehler.
 */
static rtems_task thread_b(rtems_task_argument arg)
{
    (void)arg;

    /* Lokaler Zustand von LED B */
    bool led_b_state = false;

    printk("[Thread B] gestartet, warte auf GPIO17-Interrupts...\n");

    while (true) {
        rtems_status_code sc;

        sc = rtems_semaphore_obtain(sem_gpio17_irq, RTEMS_WAIT, RTEMS_NO_TIMEOUT);
        CHECK_SC(sc, "Thread B: sem_gpio17_irq obtain");

        /* GPIO18 togglen */
        led_b_state = !led_b_state;
        if (led_b_state) {
            sc = rtems_gpio_set(GPIO_LED_B);
            CHECK_SC(sc, "Thread B: GPIO18 setzen");
        } else {
            sc = rtems_gpio_clear(GPIO_LED_B);
            CHECK_SC(sc, "Thread B: GPIO18 loeschen");
        }

        /* Zähler thread-sicher erhöhen */
        sc = rtems_semaphore_obtain(mutex_state, RTEMS_WAIT, RTEMS_NO_TIMEOUT);
        CHECK_SC(sc, "Thread B: mutex obtain");
        toggle_count++;
        sc = rtems_semaphore_release(mutex_state);
        CHECK_SC(sc, "Thread B: mutex release");
    }

    rtems_task_delete(RTEMS_SELF);
}

#if ENABLE_QEMU_BRIDGE_SIM
/* =========================================================================
 * Thread SIM: QEMU-Brueckensimulation GPIO4 -> GPIO17
 * ========================================================================= */

/**
 * @brief  Simuliert fuer QEMU die Drahtbruecke von GPIO4 nach GPIO17.
 *
 * QEMU bildet die elektrische Verbindung zwischen zwei GPIO-Pins nicht nach.
 * Dieser optionale Thread beobachtet deshalb den von Thread A verwalteten
 * GPIO4-Zustand und signalisiert bei einem Wechsel von AN nach AUS dieselbe
 * fallende Flanke, die auf echter Hardware ueber GPIO17 eintreffen wuerde.
 */
static rtems_task thread_bridge_sim(rtems_task_argument arg)
{
    (void)arg;

    bool previous_led_a = false;

    printk("[Thread SIM] gestartet, simuliere GPIO4 -> GPIO17 fuer QEMU\n");

    while (true) {
        rtems_status_code sc;
        bool current_led_a;

        sc = rtems_semaphore_obtain(mutex_state, RTEMS_WAIT, RTEMS_NO_TIMEOUT);
        CHECK_SC(sc, "Thread SIM: mutex obtain");
        current_led_a = led_a_state;
        sc = rtems_semaphore_release(mutex_state);
        CHECK_SC(sc, "Thread SIM: mutex release");

        if (previous_led_a && !current_led_a) {
            sc = signal_gpio17_falling_edge();
            CHECK_SC(sc, "Thread SIM: fallende Flanke signalisieren");
        }

        previous_led_a = current_led_a;

        rtems_task_wake_after(RTEMS_MILLISECONDS_TO_TICKS(QEMU_BRIDGE_SIM_POLL_MS));
    }

    rtems_task_delete(RTEMS_SELF);
}
#endif

/* =========================================================================
 * Thread C: Konsolenausgabe (Sekundentakt)
 * ========================================================================= */

/**
 * @brief  Thread C — gibt jede Sekunde den aktuellen Systemzustand aus.
 *
 * Liest alle gemeinsamen Variablen unter Mutex-Schutz.
 */
static rtems_task thread_c(rtems_task_argument arg)
{
    (void)arg;

    printk("[Thread C] gestartet\n");

    while (true) {
        rtems_status_code sc;
        bool    snap_led_a;
        uint32_t snap_count;
        uint32_t snap_interval;
        uint32_t snap_uptime;

        /* Warte genau 1 Sekunde */
        rtems_task_wake_after(RTEMS_MILLISECONDS_TO_TICKS(1000));

        /* Zustandsschnappschuss unter Mutex */
        sc = rtems_semaphore_obtain(mutex_state, RTEMS_WAIT, RTEMS_NO_TIMEOUT);
        CHECK_SC(sc, "Thread C: mutex obtain");
        snap_led_a   = led_a_state;
        snap_count   = toggle_count;
        snap_interval = blink_interval_ms;
        uptime_sec++;
        snap_uptime  = uptime_sec;
        sc = rtems_semaphore_release(mutex_state);
        CHECK_SC(sc, "Thread C: mutex release");

        /* Ausgabe */
        printk("[T=%4us] GPIO4: %-3s | Toggles GPIO18: %4u | Intervall: %5u ms\n",
               snap_uptime,
               snap_led_a ? "AN" : "AUS",
               snap_count,
               snap_interval);
    }

    rtems_task_delete(RTEMS_SELF);
}

/* =========================================================================
 * Thread UART: Blinkintervall per serieller Eingabe aendern
 * ========================================================================= */

/**
 * @brief  Liest Zeichen von UART/Console und setzt das Blinkintervall.
 *
 * Beispiele:
 *   200<Enter> setzt 200 ms
 *   500<Enter> setzt 500 ms
 *   + halbiert das aktuelle Intervall
 *   - verdoppelt das aktuelle Intervall
 */
static rtems_task thread_uart(rtems_task_argument arg)
{
    (void)arg;

    char line[UART_INPUT_MAX_LEN];
    size_t len = 0;

    printk("[Thread UART] gestartet\n");
    uart_enable_raw_input();
    uart_print_help();

    while (true) {
        int c = uart_read_char();

        if (c == EOF) {
            rtems_task_wake_after(RTEMS_MILLISECONDS_TO_TICKS(10));
            continue;
        }

        if (c == '\r' || c == '\n') {
            line[len] = '\0';
            if (len > 0) {
                printk("\n[UART] Eingabe gelesen: %s\n", line);
            }
            uart_handle_line(line);
            len = 0;
            continue;
        }

        if (c == '\b' || c == 127) {
            if (len > 0) {
                len--;
            }
            continue;
        }

        if (c == 'h' || c == 'H' || c == '?') {
            uart_print_help();
            len = 0;
            continue;
        }

        if (c == '+') {
            uint32_t ms = get_blink_interval();
            if (ms > BLINK_INTERVAL_MIN_MS) {
                ms = ms / 2;
                if (ms < BLINK_INTERVAL_MIN_MS) {
                    ms = BLINK_INTERVAL_MIN_MS;
                }
            }
            printk("+\n");
            set_blink_interval(ms);
            len = 0;
            continue;
        }

        if (c == '-') {
            uint32_t ms = get_blink_interval();
            if (ms < BLINK_INTERVAL_MAX_MS / 2) {
                ms = ms * 2;
            } else {
                ms = BLINK_INTERVAL_MAX_MS;
            }
            printk("-\n");
            set_blink_interval(ms);
            len = 0;
            continue;
        }

        if (c >= '0' && c <= '9') {
            if (len + 1 < sizeof(line)) {
                line[len++] = (char)c;
            } else {
                printk("\n[UART] Eingabe zu lang\n");
                len = 0;
            }
            continue;
        }

        printk("\n[UART] Ignoriere Zeichen: 0x%02x\n", (unsigned)c);
        uart_print_help();
        len = 0;
    }

    rtems_task_delete(RTEMS_SELF);
}

/* =========================================================================
 * GPIO-Initialisierung
 * ========================================================================= */

/**
 * @brief  Initialisiert alle GPIO-Pins.
 */
static void gpio_init(void)
{
    rtems_status_code sc;

    /* RTEMS GPIO-Subsystem initialisieren */
    sc = rtems_gpio_initialize();
    CHECK_SC(sc, "rtems_gpio_initialize");

    /* GPIO4: Ausgang für LED A */
    sc = rtems_gpio_request_pin(GPIO_LED_A, DIGITAL_OUTPUT, false, false, NULL);
    CHECK_SC(sc, "GPIO4 als Ausgang konfigurieren");
    sc = rtems_gpio_clear(GPIO_LED_A);   /* Startzustand: AUS */
    CHECK_SC(sc, "GPIO4 Startzustand AUS");

    /* GPIO18: Ausgang für LED B */
    sc = rtems_gpio_request_pin(GPIO_LED_B, DIGITAL_OUTPUT, false, false, NULL);
    CHECK_SC(sc, "GPIO18 als Ausgang konfigurieren");
    sc = rtems_gpio_clear(GPIO_LED_B);   /* Startzustand: AUS */
    CHECK_SC(sc, "GPIO18 Startzustand AUS");

    /* GPIO17: Eingang für Flankenerkennung (Drahtbrücke von GPIO4 erforderlich!) */
    sc = rtems_gpio_request_pin(GPIO_IRQ_IN, DIGITAL_INPUT, false, false, NULL);
    CHECK_SC(sc, "GPIO17 als Eingang konfigurieren");

    sc = rtems_gpio_enable_interrupt(
            GPIO_IRQ_IN,
            FALLING_EDGE,
            UNIQUE_HANDLER,
            false,
            gpio17_isr,
            NULL);
    CHECK_SC(sc, "GPIO17 Interrupt aktivieren");

    printk("[Init] GPIO konfiguriert: LED_A=%d, LED_B=%d, IRQ=%d (fallende Flanke)\n",
           GPIO_LED_A, GPIO_LED_B, GPIO_IRQ_IN);
}

/* =========================================================================
 * RTEMS-Objekte anlegen (Mutex, Semaphor, Tasks)
 * ========================================================================= */

/**
 * @brief  Erstellt Mutex.
 */
static void create_sync_objects(void)
{
    rtems_status_code sc;

    /* Mutex für shared state — binäres Semaphor, Priority Inheritance */
    sc = rtems_semaphore_create(
            rtems_build_name('M', 'T', 'X', 'S'),  /* Name */
            1,                                       /* Startwert: freigegeben */
            RTEMS_BINARY_SEMAPHORE | RTEMS_PRIORITY | RTEMS_INHERIT_PRIORITY,
            0,
            &mutex_state);
    CHECK_SC(sc, "mutex_state erstellen");

    /*
     * Zaehler-Semaphor fuer GPIO17-Flanken.
     * Startwert 0: Thread B blockiert, bis die ISR ein Ereignis meldet.
     */
    sc = rtems_semaphore_create(
            rtems_build_name('I', 'R', 'Q', '7'),
            0,
            RTEMS_COUNTING_SEMAPHORE | RTEMS_FIFO,
            0,
            &sem_gpio17_irq);
    CHECK_SC(sc, "sem_gpio17_irq erstellen");

    printk("[Init] Synchronisationsobjekte angelegt\n");
}

/**
 * @brief  Erstellt und startet alle Threads.
 */
static void create_tasks(void)
{
    rtems_status_code sc;

    /* Thread A */
    sc = rtems_task_create(
            rtems_build_name('T', 'H', 'R', 'A'),
            PRIO_THREAD_A,
            THREAD_STACK_SIZE,
            RTEMS_DEFAULT_MODES,
            RTEMS_DEFAULT_ATTRIBUTES,
            &task_id_a);
    CHECK_SC(sc, "Thread A erstellen");
    sc = rtems_task_start(task_id_a, thread_a, 0);
    CHECK_SC(sc, "Thread A starten");

    /* Thread B */
    sc = rtems_task_create(
            rtems_build_name('T', 'H', 'R', 'B'),
            PRIO_THREAD_B,
            THREAD_STACK_SIZE,
            RTEMS_DEFAULT_MODES,
            RTEMS_DEFAULT_ATTRIBUTES,
            &task_id_b);
    CHECK_SC(sc, "Thread B erstellen");
    sc = rtems_task_start(task_id_b, thread_b, 0);
    CHECK_SC(sc, "Thread B starten");

#if ENABLE_QEMU_BRIDGE_SIM
    /* Optionaler QEMU-Simulations-Thread fuer GPIO4 -> GPIO17 */
    sc = rtems_task_create(
            rtems_build_name('S', 'I', 'M', 'B'),
            PRIO_THREAD_SIM,
            THREAD_STACK_SIZE,
            RTEMS_DEFAULT_MODES,
            RTEMS_DEFAULT_ATTRIBUTES,
            &task_id_sim);
    CHECK_SC(sc, "Thread SIM erstellen");
    sc = rtems_task_start(task_id_sim, thread_bridge_sim, 0);
    CHECK_SC(sc, "Thread SIM starten");
#endif

    /* Thread C */
    sc = rtems_task_create(
            rtems_build_name('T', 'H', 'R', 'C'),
            PRIO_THREAD_C,
            THREAD_STACK_SIZE,
            RTEMS_DEFAULT_MODES,
            RTEMS_DEFAULT_ATTRIBUTES,
            &task_id_c);
    CHECK_SC(sc, "Thread C erstellen");
    sc = rtems_task_start(task_id_c, thread_c, 0);
    CHECK_SC(sc, "Thread C starten");

    /* Thread UART */
    sc = rtems_task_create(
            rtems_build_name('U', 'A', 'R', 'T'),
            PRIO_THREAD_UART,
            THREAD_STACK_SIZE,
            RTEMS_DEFAULT_MODES,
            RTEMS_DEFAULT_ATTRIBUTES,
            &task_id_uart);
    CHECK_SC(sc, "Thread UART erstellen");
    sc = rtems_task_start(task_id_uart, thread_uart, 0);
    CHECK_SC(sc, "Thread UART starten");

    printk("[Init] Alle Threads gestartet\n");
}

/* =========================================================================
 * Applikationseinstiegspunkt
 * ========================================================================= */

/**
 * @brief  RTEMS-Hauptfunktion (Init-Task).
 *
 * Reihenfolge:
 *   1. Synchronisationsobjekte anlegen
 *   2. GPIO initialisieren
 *   3. Threads erstellen und starten
 *   4. Init-Task beendet sich selbst
 *
 * Das Blinkintervall wird zur Laufzeit ueber UART gesetzt.
 */

rtems_task Init(rtems_task_argument arg)
{
    (void)arg;

    printk("\n=== BHT RTEMS GPIO Blink Demo ===\n");
    printk("GPIO4  -> LED A (Blinken, Standard: %u ms)\n", BLINK_INTERVAL_DEFAULT_MS);
    printk("GPIO18 -> LED B (Toggle bei GPIO4 High->Low)\n");
    printk("GPIO17 -> Eingang fuer Flankenerkennung (Drahtbruecke von GPIO4!)\n\n");
#if ENABLE_QEMU_BRIDGE_SIM
    printk("[Init] QEMU-Brueckensimulation GPIO4 -> GPIO17 ist AKTIV\n");
#endif

    create_sync_objects();
    gpio_init();
    create_tasks();

    /* Init-Task gibt sich selbst auf — andere Threads laufen weiter */
    rtems_task_delete(RTEMS_SELF);
}

/* =========================================================================
 * RTEMS-Konfiguration
 * ========================================================================= */

/*
 * Diese Konfigurationsmakros werden vom RTEMS-Linker ausgewertet und
 * erzeugen die notwendigen Datenstrukturen für den Kernel.
 */
#define CONFIGURE_APPLICATION_NEEDS_CLOCK_DRIVER
#define CONFIGURE_APPLICATION_NEEDS_CONSOLE_DRIVER
#define CONFIGURE_MICROSECONDS_PER_TICK     1000    /* 1 ms Tick */
#define CONFIGURE_MAXIMUM_TASKS             20       /* Init + 4 Threads + Reserve */
#define CONFIGURE_MAXIMUM_SEMAPHORES        20       /* Mutex + Reserve */
#define CONFIGURE_MAXIMUM_TIMERS            2
#define CONFIGURE_EXTRA_TASK_STACKS         (6 * THREAD_STACK_SIZE)
#define CONFIGURE_INIT_TASK_STACK_SIZE      (8 * 1024)
#define CONFIGURE_RTEMS_INIT_TASKS_TABLE
#define CONFIGURE_INIT_TASK_ATTRIBUTES      RTEMS_DEFAULT_ATTRIBUTES
#define CONFIGURE_INIT_TASK_INITIAL_MODES   RTEMS_DEFAULT_MODES
#define CONFIGURE_MAXIMUM_PROCESSORS        1
#define CONFIGURE_VERBOSE_SYSTEM_INITIALIZATION

/*
 * Falls Priority Inheritance für Mutexe verwendet wird, muss
 * CONFIGURE_SCHEDULER_PRIORITY_INHERITANCE aktiviert sein.
 * Für einfache BSPs ggf. auskommentieren:
 */
/* #define CONFIGURE_SCHEDULER_PRIORITY_INHERITANCE */

#define CONFIGURE_INIT
#include <rtems/confdefs.h>
