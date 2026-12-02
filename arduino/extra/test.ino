/**
 * @file    test.ino
 * @brief   Same-board loopback test for the ELEC290 free-space optical link.
 *          Point this board's IR LED (D1) at its own BPW40 (D0), then test.
 *
 * Board  : Arduino UNO WiFi Rev2 (Tools > Board > Arduino megaAVR Boards).
 * Wiring : TX  D1 -> R4 820R -> 2N3904 base (R5 100k to GND)
 *              2N3904 collector -> R1 200R -> IR LED -> 5V
 *          RX  D0 <- BPW40 emitter (collector to 5V), R6 12k to GND
 * Use    : Serial Monitor at 250000 baud, any line ending. Send one letter:
 *            t   full test: light levels, edge speed, UART loopback 1200-19200 baud
 *            m   30 s monitor: LED blinks 1 s on / 1 s off, shows what D0 sees
 *                (for aiming: watch the LED through a phone camera)
 *
 * The UART loopback uses the same frames as the final firmware (fso_link):
 * Serial1 8N1 on the wire, 7 data bits + an even-parity bit in bit 7.
 * Keep the room light low or shade the BPW40 for the first run.
 */

/* ------------------------------------------------------------------------- */
/* Pins and parameters                                                       */
/* ------------------------------------------------------------------------- */

const uint8_t  TX_PIN          = 1;      // D1: Serial1 TX, drives the IR LED (HIGH = on)
const uint8_t  RX_PIN          = 0;      // D0: Serial1 RX, BPW40 emitter / R6 node

const uint16_t STATIC_SAMPLES  = 2000;
const uint32_t SETTLE_US       = 5000;   // BPW40 edges are ~10 us here; 5 ms is ample margin
const uint16_t EDGE_CYCLES     = 200;
const uint32_t EDGE_TIMEOUT_US = 20000;

const uint16_t LOOP_BYTES      = 256;    // per baud rate, in blocks of 32 (see pattern())
const uint32_t TEST_BAUDS[]    = { 1200, 2400, 4800, 9600, 19200 };
const uint8_t  BAUD_CASES      = sizeof TEST_BAUDS / sizeof TEST_BAUDS[0];
const uint32_t FIRMWARE_MAX    = 9600;   // highest rate fso_link allows

/* Structs go before any function: the Arduino builder inserts function
 * prototypes above the first function, and those use these types. */
struct EdgeStats
{
    uint32_t minUs = 0xFFFFFFFFUL;
    uint32_t maxUs = 0;
    uint32_t sumUs = 0;
    uint16_t count = 0;
    uint16_t misses = 0;
};

struct LoopStats
{
    uint16_t lost = 0;      // nothing came back
    uint16_t parity = 0;    // came back with a parity error
    uint16_t wrong = 0;     // parity passed but the value differs (multi-bit error)
    uint16_t noise = 0;     // unexpected extra bytes
};

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

/** @brief  7-bit char -> 8-bit frame with even parity in bit 7. */
static uint8_t withParity(uint8_t c)
{
    uint8_t ones = 0;
    c &= 0x7F;
    for (uint8_t v = c; v; v >>= 1) {
        ones ^= v & 1;
    }
    return c | (uint8_t)(ones << 7);
}

/** @brief  True if all 8 bits have even parity. */
static bool parityOk(uint8_t frame)
{
    uint8_t ones = 0;
    for (uint8_t v = frame; v; v >>= 1) {
        ones ^= v & 1;
    }
    return ones == 0;
}

/** @brief  D1 as a plain output (Serial1 off) so the LED can be held on/off. */
static void gpioMode()
{
    Serial1.end();
    pinMode(TX_PIN, OUTPUT);
    digitalWrite(TX_PIN, LOW);
    pinMode(RX_PIN, INPUT);              // no pull-up: it would fight R6
}

static inline void led(bool on) { digitalWrite(TX_PIN, on ? HIGH : LOW); }
static inline bool rxHigh() { return digitalRead(RX_PIN) == HIGH; }

/* ------------------------------------------------------------------------- */
/* Test 1: light levels                                                      */
/* ------------------------------------------------------------------------- */

static uint16_t countHigh(bool ledOn)
{
    uint16_t highs = 0;
    led(ledOn);
    delayMicroseconds(SETTLE_US);
    for (uint16_t i = 0; i < STATIC_SAMPLES; i++) {
        highs += rxHigh() ? 1 : 0;
        delayMicroseconds(10);
    }
    return highs;
}

static bool testLevels()
{
    Serial.println(F("\n[1] Light levels (D0 with the LED held off, then on)"));
    const uint16_t off = countHigh(false);
    const uint16_t on  = countHigh(true);
    led(false);

    Serial.print(F("    LED off: D0 high "));
    Serial.print(off);
    Serial.print('/');
    Serial.print(STATIC_SAMPLES);
    Serial.println(off == 0 ? F("  PASS")
                            : F("  FAIL - D0 not LOW in the dark: room light, short to 5V, or R6 not connected"));
    Serial.print(F("    LED on : D0 high "));
    Serial.print(on);
    Serial.print('/');
    Serial.print(STATIC_SAMPLES);
    Serial.println(on == STATIC_SAMPLES ? F("  PASS")
                                        : F("  FAIL - beam too weak: aim, distance, or LED/BPW40 orientation"));
    return off == 0 && on == STATIC_SAMPLES;
}

/* ------------------------------------------------------------------------- */
/* Test 2: edge speed                                                        */
/* ------------------------------------------------------------------------- */

static void timeEdge(bool on, EdgeStats &st)
{
    led(!on);
    delayMicroseconds(3000);
    if (rxHigh() == on) {                // already there: not a clean edge
        st.misses++;
        return;
    }
    led(on);
    const uint32_t t0 = micros();
    while (rxHigh() != on) {
        if (micros() - t0 > EDGE_TIMEOUT_US) {
            st.misses++;
            return;
        }
    }
    const uint32_t us = micros() - t0;
    st.minUs = min(st.minUs, us);
    st.maxUs = max(st.maxUs, us);
    st.sumUs += us;
    st.count++;
}

static void printEdge(const __FlashStringHelper *label, const EdgeStats &st)
{
    Serial.print(label);
    if (st.count == 0) {
        Serial.print(F("no clean edges ("));
        Serial.print(st.misses);
        Serial.println(F(" misses)"));
        return;
    }
    Serial.print(F("min "));
    Serial.print(st.minUs);
    Serial.print(F(" us  avg "));
    Serial.print(st.sumUs / st.count);
    Serial.print(F(" us  max "));
    Serial.print(st.maxUs);
    Serial.print(F(" us  (misses "));
    Serial.print(st.misses);
    Serial.println(')');
}

static void testEdges()
{
    EdgeStats rise, fall;
    Serial.println(F("\n[2] Edge speed: LED switch -> D0 follows (micros() resolution ~4 us)"));
    for (uint16_t i = 0; i < EDGE_CYCLES; i++) {
        timeEdge(true, rise);
        timeEdge(false, fall);
    }
    led(false);
    printEdge(F("    LED on  -> D0 HIGH: "), rise);
    printEdge(F("    LED off -> D0 LOW : "), fall);
}

/* ------------------------------------------------------------------------- */
/* Test 3: Serial1 loopback with the firmware's 7-bit + parity frames        */
/* ------------------------------------------------------------------------- */

/** @brief  Test byte i: blocks of 32 x 0x55, 0x2A, 0x00, 0x7F, then pseudo-random. */
static uint8_t pattern(uint16_t i, uint16_t &lfsr)
{
    switch (i / 32) {
    case 0: return 0x55;                 // alternating bits: shortest pulses
    case 1: return 0x2A;                 // the opposite phase
    case 2: return 0x00;                 // long LOW: tests the LED-off recovery
    case 3: return 0x7F;                 // long HIGH: only the start bit is low
    default:
        lfsr = (lfsr >> 1) ^ ((lfsr & 1) ? 0xB400 : 0);
        return (uint8_t)(lfsr & 0x7F);
    }
}

static LoopStats loopbackAt(uint32_t baud)
{
    LoopStats st;
    uint16_t lfsr = 0xACE1;
    const uint32_t timeoutUs = 3UL * (10000000UL / baud) + 5000UL;   // 3 frame times + 5 ms

    Serial1.begin(baud, SERIAL_8N1);
    pinMode(RX_PIN, INPUT);              // begin() turns on the RX pull-up; it fights R6
    delay(20);                           // line idles HIGH (LED on); let the receiver settle
    while (Serial1.available()) {
        Serial1.read();
    }

    for (uint16_t i = 0; i < LOOP_BYTES; i++) {
        const uint8_t c = pattern(i, lfsr);
        while (Serial1.available()) {    // anything here was not sent by us
            Serial1.read();
            st.noise++;
        }
        Serial1.write(withParity(c));
        const uint32_t t0 = micros();
        while (!Serial1.available() && micros() - t0 < timeoutUs) {
        }
        if (!Serial1.available()) {
            st.lost++;
            continue;
        }
        const uint8_t f = (uint8_t)Serial1.read();
        if (!parityOk(f)) {
            st.parity++;
        } else if ((f & 0x7F) != c) {
            st.wrong++;
        }
    }
    Serial1.flush();
    return st;
}

static void testLoopback()
{
    uint32_t best = 0;
    bool continuous = true;

    Serial.print(F("\n[3] Serial1 loopback, 7 data bits + even parity, "));
    Serial.print(LOOP_BYTES);
    Serial.println(F(" bytes per rate"));
    Serial.println(F("     baud   lost  parity  wrong  noise"));
    for (uint8_t r = 0; r < BAUD_CASES; r++) {
        const uint32_t baud = TEST_BAUDS[r];
        const LoopStats st = loopbackAt(baud);
        const bool clean = st.lost == 0 && st.parity == 0 && st.wrong == 0 && st.noise == 0;
        char line[64];
        snprintf(line, sizeof line, "    %5lu  %5u  %6u  %5u  %5u  %s", (unsigned long)baud,
                 st.lost, st.parity, st.wrong, st.noise, clean ? "ok" : "ERRORS");
        Serial.print(line);
        Serial.println(baud > FIRMWARE_MAX ? F("  (above fso_link's limit)") : F(""));
        if (clean && continuous) {
            best = baud;
        } else {
            continuous = false;
        }
    }
    gpioMode();

    if (best == 0) {
        Serial.println(F("    No rate was error-free. Fix test [1] first if it failed."));
        return;
    }
    Serial.print(F("    Error-free up to "));
    Serial.print(best);
    Serial.print(F(" baud. In fso_link use: baud "));
    Serial.println(min(best, FIRMWARE_MAX));
    Serial.println(F("    (parity > 0 with wrong = 0 means parity caught every corrupted byte)"));
}

/* ------------------------------------------------------------------------- */
/* Monitor                                                                   */
/* ------------------------------------------------------------------------- */

static void monitor()
{
    Serial.println(F("\n=== Monitor, 30 s: LED 1 s on / 1 s off; D0 should follow ==="));
    Serial.println(F("  time    LED  D0 high"));
    for (uint8_t w = 0; w < 120; w++) {               // 120 x 250 ms
        const bool on = ((w / 4) % 2) == 0;
        uint16_t highs = 0;
        led(on);
        for (uint8_t s = 0; s < 250; s++) {
            highs += rxHigh() ? 1 : 0;
            delay(1);
        }
        char line[40];
        snprintf(line, sizeof line, "  %2u.%02us  %s  %3u%%", w / 4, (w % 4) * 25, on ? "ON " : "off",
                 (unsigned)(highs * 100u / 250u));
        Serial.println(line);
    }
    led(false);
}

/* ------------------------------------------------------------------------- */
/* Arduino entry points                                                      */
/* ------------------------------------------------------------------------- */

static void prompt()
{
    Serial.println(F("\nSend t (full test) or m (30 s monitor)."));
}

void setup()
{
    Serial.begin(250000); // 115200 garbles on some boards: the USB bridge makes 111111
    gpioMode();
    Serial.println(F("\n= FSO loopback test (IR LED on D1 aimed at the BPW40 on D0) ="));
    prompt();
}

void loop()
{
    if (!Serial.available()) {
        return;
    }
    const char c = (char)Serial.read();
    if (c == 't' || c == 'T') {
        const bool levelsOk = testLevels();
        testEdges();
        testLoopback();
        if (!levelsOk) {
            Serial.println(F("\nNote: test [1] failed, so [2] and [3] are not meaningful until it passes."));
        }
        prompt();
    } else if (c == 'm' || c == 'M') {
        monitor();
        prompt();
    }
}
