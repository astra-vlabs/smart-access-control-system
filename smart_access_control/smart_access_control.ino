/*
 * ============================================================================
 *  Smart Access Control System for Telecom Base Stations
 *  ESP32 DevKit V1 + RC522 RFID + SG90 Servo + SIM800L GSM + Status LEDs
 * ============================================================================
 *
 *  On every card presentation the system:
 *    1. Reads the RFID UID and checks it against the on-board allowlist.
 *    2. Drives the door servo and the status LEDs accordingly.
 *    3. Places a ~15 s voice call to the site operator, then hangs up.
 *    4. Sends an SMS describing the event.
 *    5. Logs every step (including raw AT traffic) to the serial monitor.
 *
 *  DESIGN NOTE — timing
 *  The long waits (door relock, call duration, GSM response timeouts) are all
 *  driven from millis(); delay() is never used. Any routine that has to wait
 *  on the modem calls serviceBackgroundTasks() while it waits, so the door
 *  still relocks on schedule and the red LED keeps blinking even in the middle
 *  of an SMS transmission.
 *
 *  LIBRARIES (Arduino Library Manager)
 *    - MFRC522   by GithubCommunity
 *    - ESP32Servo by Kevin Harrington / John K. Bennett
 *
 *  BOARD: "ESP32 Dev Module"        SERIAL MONITOR: 115200 baud
 *
 *  POWER — read before wiring:
 *    - RC522   -> ESP32 3.3V (NOT 5V, it is a 3.3V part)
 *    - Servo   -> external 5V supply
 *    - SIM800L -> external ~4.0V supply able to source 2 A bursts.
 *                 Never feed it from the ESP32 3.3V pin; it will brown out
 *                 and reset the board every time it transmits.
 *    - All grounds (ESP32, servo supply, SIM800L supply) must be tied together.
 * ============================================================================
 */

#include <SPI.h>
#include <MFRC522.h>
#include <ESP32Servo.h>

/* ===========================================================================
 * 1. HARDWARE CONFIGURATION
 * ===========================================================================*/

// --- RC522 RFID reader (VSPI: SCK 18, MOSI 23, MISO 19) ---
#define PIN_RFID_SS        5
#define PIN_RFID_RST      22

// --- Door lock servo ---
#define PIN_SERVO         13
#define SERVO_ANGLE_LOCKED    0
#define SERVO_ANGLE_UNLOCKED 90

// --- Status LEDs (each via a 220R resistor to GND) ---
#define PIN_LED_GREEN     26
#define PIN_LED_RED       27

// --- Audible alarm buzzer (silkscreen "D4" on the DevKit V1) ---
#define PIN_BUZZER         4
/*
 * Set to 1 for a PASSIVE buzzer (a bare piezo disc, needs a driving frequency),
 * or leave at 0 for an ACTIVE buzzer (the common black cylinder with a sticker,
 * which sounds on its own as soon as it is powered). Most starter kits ship the
 * active type, so that is the default. If the buzzer stays silent but you can
 * feel it click, it is passive - change this to 1.
 */
#define BUZZER_IS_PASSIVE  0
#define BUZZER_TONE_HZ  2700   // passive buzzers are loudest near their resonant point

// --- SIM800L on hardware UART2 ---
#define PIN_SIM800_RX     16   // ESP32 RX2  <- SIM800L TXD
#define PIN_SIM800_TX     17   // ESP32 TX2  -> SIM800L RXD
#define SIM800_BAUD     9600

#define SIM800 Serial2         // readable alias for the modem UART

/* ===========================================================================
 * 2. SITE / OPERATOR CONFIGURATION
 * ===========================================================================*/

static const char SITE_NAME[]        = "Harare BTS-01";
static const char OPERATOR_NUMBER[]  = "+263778033683";   // full international format

/* ===========================================================================
 * 3. TIMING CONFIGURATION (milliseconds)
 * ===========================================================================*/

static const uint32_t DOOR_UNLOCK_MS     = 5000;   // how long the door stays open
static const uint32_t CALL_DURATION_MS   = 15000;  // ring the operator for ~15 s
static const uint32_t SCAN_COOLDOWN_MS   = 3000;   // ignore re-reads of the same card
static const uint16_t RED_BLINK_MS       = 250;    // red LED flash half-period

// GSM response timeouts
static const uint32_t AT_TIMEOUT_SHORT   = 3000;
static const uint32_t AT_TIMEOUT_LONG    = 10000;
static const uint32_t SMS_PROMPT_TIMEOUT = 10000;  // wait for the '>' prompt
static const uint32_t SMS_SEND_TIMEOUT   = 30000;  // wait for +CMGS after Ctrl+Z

/* ===========================================================================
 * 4. AUTHORIZED CARD ALLOWLIST
 * ---------------------------------------------------------------------------
 *  Kept in flash for now. The structure is deliberately table-driven so the
 *  list can later be moved into NVS/EEPROM and edited at runtime without
 *  touching the authorization logic.
 *
 *  Reference: cards.md
 *    ACCEPT  81 6C CF 16   (Mathew's card)
 *    REJECT  13 7D 35 07   (known-bad test card) and every other UID
 * ===========================================================================*/

struct AuthorizedCard {
  uint8_t     uid[4];
  const char *holder;
};

static const AuthorizedCard AUTHORIZED_CARDS[] = {
  { { 0x81, 0x6C, 0xCF, 0x16 }, "Mathew" },
  // Add further technicians here, then update cards.md to match.
};
static const uint8_t AUTHORIZED_CARD_COUNT =
    sizeof(AUTHORIZED_CARDS) / sizeof(AUTHORIZED_CARDS[0]);

/* ===========================================================================
 * 5. GLOBAL OBJECTS AND STATE
 * ===========================================================================*/

MFRC522 rfid(PIN_RFID_SS, PIN_RFID_RST);
Servo   doorServo;

// --- Door state (managed non-blockingly by updateDoor()) ---
static bool     doorUnlocked   = false;
static uint32_t doorUnlockedAt = 0;

/* --- Buzzer patterns -------------------------------------------------------
 * Each pattern is a list of durations in milliseconds that alternate
 * ON, OFF, ON, OFF... starting with ON. Repeating patterns loop back to the
 * first step; one-shot patterns fall silent after the last step.
 */
static const uint16_t BUZZ_PATTERN_BOOT[]    = { 120 };            // one short chirp
static const uint16_t BUZZ_PATTERN_GRANTED[] = { 100, 100, 100 };  // two short beeps
static const uint16_t BUZZ_PATTERN_DENIED[]  = { 250, 200 };       // continuous alarm

struct BuzzerPattern {
  const uint16_t *steps;
  uint8_t         stepCount;
  bool            repeat;
};

static const BuzzerPattern BUZZ_BOOT    = { BUZZ_PATTERN_BOOT,    1, false };
static const BuzzerPattern BUZZ_GRANTED = { BUZZ_PATTERN_GRANTED, 3, false };
static const BuzzerPattern BUZZ_DENIED  = { BUZZ_PATTERN_DENIED,  2, true  };

static const BuzzerPattern *buzzerPattern   = nullptr;   // nullptr = silent
static uint8_t              buzzerStep      = 0;
static uint32_t             buzzerStepStart = 0;

// --- LED indicator state (managed by updateIndicators()) ---
enum IndicatorMode { IND_OFF, IND_GREEN_SOLID, IND_RED_BLINK };
static IndicatorMode indicatorMode   = IND_OFF;
static uint32_t      indicatorTimer  = 0;
static bool          redLedPhase     = false;

// --- Alert pipeline: call the operator, hang up, then send the SMS ---
enum AlertState {
  ALERT_IDLE,
  ALERT_DIALING,
  ALERT_IN_CALL,
  ALERT_HANGING_UP,
  ALERT_SENDING_SMS
};
static AlertState alertState    = ALERT_IDLE;
static uint32_t   callStartedAt = 0;
static char       pendingSms[161];       // text-mode SMS limit is 160 characters
static bool       pendingAuthorized = false;

// --- Card scanning ---
static uint32_t lastScanAt = 0;

// --- GSM bookkeeping ---
static String gsmLastResponse;           // raw text of the most recent response
static bool   gsmReady        = false;   // modem answered AT and is registered
static int    gsmSignalRssi   = 99;      // 0..31, 99 = unknown

/* ===========================================================================
 * 6. FORWARD DECLARATIONS
 * ---------------------------------------------------------------------------
 *  Declared explicitly rather than relying on the Arduino IDE's automatic
 *  prototype generation, which mis-handles the default arguments on
 *  gsmSendAT() and cannot see the mutual calls between the wait loops and the
 *  door/LED updaters.
 * ===========================================================================*/

void updateDoor();
void updateIndicators();
void updateBuzzer();
void serviceBackgroundTasks();
void waitMs(uint32_t duration);
void logEvent(const char *tag, const char *message);
bool gsmAwait(const char *expected, uint32_t timeoutMs);
bool gsmSendAT(const char *command,
               const char *expected  = "OK",
               uint32_t    timeoutMs = AT_TIMEOUT_SHORT);

/* ===========================================================================
 * 7. SMALL UTILITIES
 * ===========================================================================*/

// Uptime-stamped log line, e.g. "[  12.480 s] [RFID] Card detected".
void logEvent(const char *tag, const char *message) {
  char stamp[16];
  uint32_t ms = millis();
  snprintf(stamp, sizeof(stamp), "%4lu.%03lu",
           (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
  Serial.print('[');
  Serial.print(stamp);
  Serial.print(F(" s] ["));
  Serial.print(tag);
  Serial.print(F("] "));
  Serial.println(message);
}

void logSeparator() {
  Serial.println(F("--------------------------------------------------"));
}

// Everything that must keep running while another routine is waiting.
// Called from inside every GSM wait loop so nothing stalls.
void serviceBackgroundTasks() {
  updateDoor();
  updateIndicators();
  updateBuzzer();
  yield();   // keep the ESP32 RTOS / watchdog happy
}

// Non-blocking replacement for delay(); still services background work.
void waitMs(uint32_t duration) {
  uint32_t start = millis();
  while (millis() - start < duration) {
    serviceBackgroundTasks();
  }
}

// Format a UID as "81 6C CF 16".
void formatUid(const uint8_t *uid, uint8_t length, char *out, size_t outSize) {
  out[0] = '\0';
  for (uint8_t i = 0; i < length; i++) {
    char pair[4];
    snprintf(pair, sizeof(pair), (i == 0) ? "%02X" : " %02X", uid[i]);
    strncat(out, pair, outSize - strlen(out) - 1);
  }
}

/* ===========================================================================
 * 8. DOOR AND INDICATOR CONTROL
 * ===========================================================================*/

void lockDoor() {
  doorServo.write(SERVO_ANGLE_LOCKED);
  doorUnlocked = false;
  logEvent("DOOR", "Servo -> LOCKED (0 deg)");
}

void unlockDoor() {
  doorServo.write(SERVO_ANGLE_UNLOCKED);
  doorUnlocked   = true;
  doorUnlockedAt = millis();
  logEvent("DOOR", "Servo -> UNLOCKED (90 deg)");
}

// Auto-relock once DOOR_UNLOCK_MS has elapsed. Runs independently of the
// GSM pipeline, so the door never stays open waiting on the network.
void updateDoor() {
  if (doorUnlocked && (millis() - doorUnlockedAt >= DOOR_UNLOCK_MS)) {
    doorServo.write(SERVO_ANGLE_LOCKED);
    doorUnlocked = false;
    logEvent("DOOR", "Auto-relock: servo -> LOCKED (0 deg)");
  }
}

void setIndicator(IndicatorMode mode) {
  indicatorMode  = mode;
  indicatorTimer = millis();
  redLedPhase    = false;

  switch (mode) {
    case IND_GREEN_SOLID:
      digitalWrite(PIN_LED_GREEN, HIGH);
      digitalWrite(PIN_LED_RED,   LOW);
      break;
    case IND_RED_BLINK:
      digitalWrite(PIN_LED_GREEN, LOW);
      break;
    case IND_OFF:
    default:
      digitalWrite(PIN_LED_GREEN, LOW);
      digitalWrite(PIN_LED_RED,   LOW);
      break;
  }
}

void updateIndicators() {
  if (indicatorMode != IND_RED_BLINK) return;

  if (millis() - indicatorTimer >= RED_BLINK_MS) {
    indicatorTimer = millis();
    redLedPhase    = !redLedPhase;
    digitalWrite(PIN_LED_RED, redLedPhase ? HIGH : LOW);
  }
}

/* --- Buzzer ---------------------------------------------------------------
 * Driven by the same non-blocking pattern approach as the LEDs: startBuzzer()
 * only arms a pattern, and updateBuzzer() advances it one step at a time from
 * serviceBackgroundTasks(). That is what lets the intruder alarm keep sounding
 * right through the 15 s voice call and the SMS transmission.
 */

// Raw output control - the only place that knows which buzzer type is fitted.
void setBuzzerOutput(bool on) {
#if BUZZER_IS_PASSIVE
  if (on) tone(PIN_BUZZER, BUZZER_TONE_HZ);
  else    noTone(PIN_BUZZER);
#else
  digitalWrite(PIN_BUZZER, on ? HIGH : LOW);
#endif
}

void stopBuzzer() {
  buzzerPattern = nullptr;
  setBuzzerOutput(false);
}

void startBuzzer(const BuzzerPattern &pattern) {
  buzzerPattern   = &pattern;
  buzzerStep      = 0;
  buzzerStepStart = millis();
  setBuzzerOutput(true);        // step 0 is always an ON step
}

void updateBuzzer() {
  if (buzzerPattern == nullptr) return;

  if (millis() - buzzerStepStart < buzzerPattern->steps[buzzerStep]) return;

  buzzerStep++;
  if (buzzerStep >= buzzerPattern->stepCount) {
    if (!buzzerPattern->repeat) {
      stopBuzzer();
      return;
    }
    buzzerStep = 0;
  }

  buzzerStepStart = millis();
  setBuzzerOutput(buzzerStep % 2 == 0);   // even steps sound, odd steps are silent
}

/* ===========================================================================
 * 9. GSM / SIM800L LAYER
 * ---------------------------------------------------------------------------
 *  Every byte sent to and received from the modem is echoed to the serial
 *  monitor ("[GSM >]" outgoing, "[GSM <]" incoming) so the whole AT dialogue
 *  can be followed live while debugging.
 * ===========================================================================*/

// Echo the buffered modem response line by line, skipping blank lines.
void gsmEchoResponse() {
  int start = 0;
  while (start < (int)gsmLastResponse.length()) {
    int end = gsmLastResponse.indexOf('\n', start);
    if (end < 0) end = gsmLastResponse.length();

    String line = gsmLastResponse.substring(start, end);
    line.trim();
    if (line.length() > 0) {
      Serial.print(F("[GSM <] "));
      Serial.println(line);
    }
    start = end + 1;
  }
}

void gsmFlushInput() {
  while (SIM800.available()) SIM800.read();
}

// Collect modem output until `expected` appears, ERROR arrives, or we time out.
bool gsmAwait(const char *expected, uint32_t timeoutMs) {
  gsmLastResponse = "";
  uint32_t start  = millis();

  while (millis() - start < timeoutMs) {
    while (SIM800.available()) {
      gsmLastResponse += (char)SIM800.read();
      // Cap the buffer so a chatty modem cannot exhaust the heap.
      if (gsmLastResponse.length() > 640) {
        gsmLastResponse.remove(0, 320);
      }
    }

    if (gsmLastResponse.indexOf(expected) >= 0) {
      gsmEchoResponse();
      return true;
    }
    if (gsmLastResponse.indexOf("ERROR") >= 0) {
      gsmEchoResponse();
      logEvent("GSM", "Modem replied ERROR");
      return false;
    }

    serviceBackgroundTasks();
  }

  gsmEchoResponse();
  Serial.print(F("[GSM <] *** TIMEOUT waiting for \""));
  Serial.print(expected);
  Serial.println(F("\" ***"));
  return false;
}

// Send one AT command and wait for the expected reply.
// (Default arguments live on the forward declaration in section 6.)
bool gsmSendAT(const char *command, const char *expected, uint32_t timeoutMs) {
  gsmFlushInput();
  Serial.print(F("[GSM >] "));
  Serial.println(command);
  SIM800.println(command);
  return gsmAwait(expected, timeoutMs);
}

// --- Human-readable decoders for the diagnostic commands -------------------

void gsmReportSignalQuality() {
  gsmSignalRssi = 99;

  if (!gsmSendAT("AT+CSQ", "+CSQ:", AT_TIMEOUT_SHORT)) {
    logEvent("GSM", "Signal strength unavailable");
    return;
  }

  int idx = gsmLastResponse.indexOf("+CSQ:");
  gsmSignalRssi = gsmLastResponse.substring(idx + 5).toInt();

  char msg[80];
  if (gsmSignalRssi == 99) {
    snprintf(msg, sizeof(msg), "Signal: unknown / not detectable");
  } else {
    int dbm = -113 + (2 * gsmSignalRssi);
    const char *quality = (gsmSignalRssi >= 20) ? "excellent"
                        : (gsmSignalRssi >= 15) ? "good"
                        : (gsmSignalRssi >= 10) ? "fair"
                                                : "marginal - check antenna";
    snprintf(msg, sizeof(msg), "Signal: %d/31 (%d dBm) - %s",
             gsmSignalRssi, dbm, quality);
  }
  logEvent("GSM", msg);
}

bool gsmReportRegistration() {
  if (!gsmSendAT("AT+CREG?", "+CREG:", AT_TIMEOUT_SHORT)) {
    logEvent("GSM", "Registration status unavailable");
    return false;
  }

  // Response format: +CREG: <n>,<stat>
  int idx   = gsmLastResponse.indexOf("+CREG:");
  int comma = gsmLastResponse.indexOf(',', idx);
  int stat  = (comma >= 0) ? gsmLastResponse.substring(comma + 1).toInt() : -1;

  const char *text;
  bool registered = false;
  switch (stat) {
    case 0:  text = "not registered, not searching"; break;
    case 1:  text = "registered (home network)";     registered = true; break;
    case 2:  text = "not registered, searching...";  break;
    case 3:  text = "registration DENIED - check SIM/account"; break;
    case 5:  text = "registered (roaming)";          registered = true; break;
    case 4:
    default: text = "unknown";                       break;
  }

  char msg[80];
  snprintf(msg, sizeof(msg), "Network registration: %d (%s)", stat, text);
  logEvent("GSM", msg);
  return registered;
}

bool gsmCheckSim() {
  if (!gsmSendAT("AT+CPIN?", "+CPIN:", AT_TIMEOUT_LONG)) {
    logEvent("GSM", "SIM check failed - card absent, PIN-locked or not seated");
    return false;
  }
  if (gsmLastResponse.indexOf("READY") >= 0) {
    logEvent("GSM", "SIM status: READY");
    return true;
  }
  logEvent("GSM", "SIM status: NOT ready (PIN or PUK required)");
  return false;
}

/*
 * Ask the modem for network time (AT+CCLK?). The SIM800L only has this if the
 * operator sends NITZ and AT+CLTS=1 is enabled; on power-up it reports a dummy
 * date such as 80/01/06. When the value is not trustworthy we fall back to an
 * uptime stamp and say so, which is the cue to fit a DS3231 RTC later.
 */
void getTimestamp(char *out, size_t outSize) {
  // Skip the query entirely when the modem is not up, otherwise every card
  // scan would stall for the full AT timeout waiting on a dead UART.
  if (gsmReady && gsmSendAT("AT+CCLK?", "+CCLK:", AT_TIMEOUT_SHORT)) {
    int q1 = gsmLastResponse.indexOf('"');
    int q2 = gsmLastResponse.indexOf('"', q1 + 1);

    if (q1 >= 0 && q2 > q1) {
      String stamp = gsmLastResponse.substring(q1 + 1, q2);  // yy/MM/dd,hh:mm:ss+zz

      // Strip the timezone suffix and the seconds field to keep the SMS short.
      int tz = stamp.indexOf('+');
      if (tz < 0) tz = stamp.lastIndexOf('-');
      if (tz > 0) stamp = stamp.substring(0, tz);
      if (stamp.length() >= 17) stamp = stamp.substring(0, 14);  // yy/MM/dd,hh:mm
      stamp.replace(",", " ");

      // 80/01/06 and 04/01/01 are the SIM800L's un-synced defaults.
      if (!stamp.startsWith("80/") && !stamp.startsWith("04/")) {
        snprintf(out, outSize, "%s", stamp.c_str());
        return;
      }
      logEvent("GSM", "Network time not synced (NITZ unavailable)");
    }
  }
  snprintf(out, outSize, "T+%lus (no RTC)", (unsigned long)(millis() / 1000));
}

/*
 * Full modem bring-up. Non-fatal on failure: the access control system must
 * keep locking and unlocking the door even when the GSM network is down.
 */
bool gsmInitialize() {
  logSeparator();
  logEvent("GSM", "Initializing SIM800L...");

  SIM800.begin(SIM800_BAUD, SERIAL_8N1, PIN_SIM800_RX, PIN_SIM800_TX);
  waitMs(3000);   // the module needs a moment after power-up before it answers

  // 1. Basic communication - retry, the modem is often still booting.
  bool alive = false;
  for (uint8_t attempt = 1; attempt <= 5 && !alive; attempt++) {
    char msg[48];
    snprintf(msg, sizeof(msg), "Handshake attempt %u of 5", attempt);
    logEvent("GSM", msg);
    alive = gsmSendAT("AT", "OK", 2000);
    if (!alive) waitMs(1000);
  }

  if (!alive) {
    logEvent("GSM", "FAILED: no response to AT.");
    logEvent("GSM", "Check the 4.0V supply, TX/RX crossover and common ground.");
    logSeparator();
    gsmReady = false;
    return false;
  }
  logEvent("GSM", "Modem responding to AT commands");

  // 2. Quieten the echo so the logs stay readable, then identify the module.
  gsmSendAT("ATE0");
  gsmSendAT("AT+CGMM", "OK", AT_TIMEOUT_SHORT);

  // 3. SIM, signal and network registration.
  bool simOk = gsmCheckSim();
  gsmReportSignalQuality();

  bool registered = false;
  for (uint8_t attempt = 1; attempt <= 10 && !registered; attempt++) {
    registered = gsmReportRegistration();
    if (!registered) {
      logEvent("GSM", "Waiting for network registration...");
      waitMs(2000);
    }
  }

  // 4. SMS configuration: text mode, GSM character set, no unsolicited dumps.
  bool smsReady = gsmSendAT("AT+CMGF=1");            // text mode
  gsmSendAT("AT+CSCS=\"GSM\"");                      // character set
  gsmSendAT("AT+CNMI=2,0,0,0,0");                    // do not push incoming SMS at us
  gsmSendAT("AT+CLIP=1");                            // caller ID on, useful in the call log
  gsmSendAT("AT+CLTS=1");                            // enable network time sync (needs a reboot to persist)

  logEvent("GSM", smsReady ? "SMS text mode ready" : "SMS text mode NOT ready");

  gsmReady = simOk && registered && smsReady;
  logEvent("GSM", gsmReady ? "SIM800L initialization COMPLETE"
                           : "SIM800L initialization INCOMPLETE - alerts may fail");
  logSeparator();
  return gsmReady;
}

/*
 * Send one SMS. Bounded by timeouts and services background tasks throughout,
 * so the door still relocks on schedule while the message is in flight.
 */
bool gsmSendSms(const char *number, const char *body) {
  char msg[64];
  snprintf(msg, sizeof(msg), "Sending SMS to %s ...", number);
  logEvent("SMS", msg);
  Serial.println(F("[SMS ] ---- message body ----"));
  Serial.println(body);
  Serial.println(F("[SMS ] ----------------------"));

  // Re-assert text mode in case the modem was reset since initialization.
  if (!gsmSendAT("AT+CMGF=1")) {
    logEvent("SMS", "FAILED: could not enter text mode");
    return false;
  }

  // Address the message and wait for the '>' prompt.
  char command[48];
  snprintf(command, sizeof(command), "AT+CMGS=\"%s\"", number);
  gsmFlushInput();
  Serial.print(F("[GSM >] "));
  Serial.println(command);
  SIM800.println(command);

  if (!gsmAwait(">", SMS_PROMPT_TIMEOUT)) {
    logEvent("SMS", "FAILED: no '>' prompt from modem");
    SIM800.write(27);   // ESC - abort the half-open command
    return false;
  }

  // Body, then Ctrl+Z to transmit.
  Serial.println(F("[GSM >] <message body>"));
  SIM800.print(body);
  SIM800.write(26);
  Serial.println(F("[GSM >] <Ctrl+Z>"));

  if (gsmAwait("+CMGS:", SMS_SEND_TIMEOUT)) {
    logEvent("SMS", "SENT successfully");
    return true;
  }

  logEvent("SMS", "FAILED: modem did not confirm delivery (+CMGS not received)");
  return false;
}

/* ===========================================================================
 * 10. ALERT PIPELINE (non-blocking state machine)
 * ---------------------------------------------------------------------------
 *  Dial the operator -> hold the call ~15 s -> hang up -> send the SMS.
 *  The call and the SMS cannot overlap: the SIM800L will not accept AT+CMGS
 *  while a voice call is up, which is exactly why the SMS is queued until
 *  after ATH.
 * ===========================================================================*/

void startAlert(bool authorized, const char *smsBody) {
  strncpy(pendingSms, smsBody, sizeof(pendingSms) - 1);
  pendingSms[sizeof(pendingSms) - 1] = '\0';
  pendingAuthorized = authorized;

  if (!gsmReady) {
    logEvent("ALERT", "GSM not ready - skipping call, attempting SMS anyway");
    alertState = ALERT_SENDING_SMS;
    return;
  }
  alertState = ALERT_DIALING;
}

void updateAlertPipeline() {
  switch (alertState) {

    case ALERT_IDLE:
      break;

    case ALERT_DIALING: {
      char command[32];
      // The trailing ';' makes this a VOICE call rather than a data call.
      snprintf(command, sizeof(command), "ATD%s;", OPERATOR_NUMBER);
      char msg[64];
      snprintf(msg, sizeof(msg), "Placing voice call to %s", OPERATOR_NUMBER);
      logEvent("CALL", msg);

      if (gsmSendAT(command, "OK", AT_TIMEOUT_LONG)) {
        callStartedAt   = millis();
        alertState      = ALERT_IN_CALL;
        gsmLastResponse = "";   // start clean so stale text cannot look like a URC
        logEvent("CALL", "Dialing - holding the call for 15 s");
      } else {
        logEvent("CALL", "FAILED to dial - proceeding straight to SMS");
        alertState = ALERT_SENDING_SMS;
      }
      break;
    }

    case ALERT_IN_CALL: {
      // Echo call-progress URCs (RING, NO CARRIER, BUSY, NO ANSWER...) as they
      // arrive, and end the call early if the far end drops it.
      while (SIM800.available()) {
        gsmLastResponse += (char)SIM800.read();
        if (gsmLastResponse.length() > 640) gsmLastResponse.remove(0, 320);
      }

      if (gsmLastResponse.indexOf("NO CARRIER") >= 0 ||
          gsmLastResponse.indexOf("BUSY")       >= 0 ||
          gsmLastResponse.indexOf("NO ANSWER")  >= 0 ||
          gsmLastResponse.indexOf("NO DIALTONE")>= 0) {
        gsmEchoResponse();
        logEvent("CALL", "Call ended by network / callee");
        gsmLastResponse = "";
        alertState = ALERT_HANGING_UP;
        break;
      }

      if (millis() - callStartedAt >= CALL_DURATION_MS) {
        gsmEchoResponse();
        gsmLastResponse = "";
        logEvent("CALL", "15 s elapsed - hanging up");
        alertState = ALERT_HANGING_UP;
      }
      break;
    }

    case ALERT_HANGING_UP:
      gsmSendAT("ATH", "OK", AT_TIMEOUT_SHORT);
      logEvent("CALL", "Call terminated");
      alertState = ALERT_SENDING_SMS;
      break;

    case ALERT_SENDING_SMS:
      gsmSendSms(OPERATOR_NUMBER, pendingSms);
      logEvent("ALERT", "Alert sequence complete - ready for next card");
      logSeparator();
      alertState = ALERT_IDLE;
      break;
  }
}

bool alertBusy() {
  return alertState != ALERT_IDLE;
}

/* ===========================================================================
 * 11. SMS COMPOSITION
 * ---------------------------------------------------------------------------
 *  Bodies are kept under 160 characters: SIM800L text mode rejects anything
 *  longer unless multipart SMS is configured.
 * ===========================================================================*/

/*
 * snprintf() returns the length the message WOULD have had. Comparing that
 * against the buffer tells us whether the body was silently cut short - which
 * is what happens if SITE_NAME or a holder name is made much longer.
 */
void warnIfTruncated(int wouldBeLength, size_t bufferSize) {
  if (wouldBeLength >= (int)bufferSize) {
    char msg[96];
    snprintf(msg, sizeof(msg),
             "WARNING: message is %d chars, truncated to %u (160-char SMS limit)",
             wouldBeLength, (unsigned)(bufferSize - 1));
    logEvent("SMS", msg);
  }
}

int buildAuthorizedSms(char *out, size_t outSize,
                       const char *uidText, const char *holder,
                       const char *timestamp) {
  return snprintf(out, outSize,
           "BTS ACCESS GRANTED\n"
           "Site: %s\n"
           "UID: %s (%s)\n"
           "Time: %s\n"
           "Door unlocked, auto-relock %us.\n"
           "Action: Verify personnel.",
           SITE_NAME, uidText, holder, timestamp,
           (unsigned)(DOOR_UNLOCK_MS / 1000));
}

int buildUnauthorizedSms(char *out, size_t outSize,
                         const char *uidText, const char *timestamp) {
  return snprintf(out, outSize,
           "ALERT! BTS ACCESS DENIED\n"
           "Site: %s\n"
           "Unknown UID: %s\n"
           "Time: %s\n"
           "Door remains LOCKED.\n"
           "Possible intrusion - investigate now.",
           SITE_NAME, uidText, timestamp);
}

/* ===========================================================================
 * 12. RFID HANDLING
 * ===========================================================================*/

// Returns the matching entry, or nullptr when the card is not on the allowlist.
const AuthorizedCard *findAuthorizedCard(const uint8_t *uid, uint8_t length) {
  if (length != 4) return nullptr;   // the allowlist holds 4-byte UIDs only

  for (uint8_t i = 0; i < AUTHORIZED_CARD_COUNT; i++) {
    if (memcmp(uid, AUTHORIZED_CARDS[i].uid, 4) == 0) {
      return &AUTHORIZED_CARDS[i];
    }
  }
  return nullptr;
}

void handleAuthorizedCard(const char *uidText, const AuthorizedCard *card) {
  char msg[96];
  snprintf(msg, sizeof(msg), "ACCESS GRANTED - %s", card->holder);
  logEvent("AUTH", msg);

  setIndicator(IND_GREEN_SOLID);
  startBuzzer(BUZZ_GRANTED);   // two short beeps = access confirmed
  unlockDoor();

  char timestamp[32];
  getTimestamp(timestamp, sizeof(timestamp));

  char body[161];
  warnIfTruncated(
      buildAuthorizedSms(body, sizeof(body), uidText, card->holder, timestamp),
      sizeof(body));
  startAlert(true, body);
}

void handleUnauthorizedCard(const char *uidText) {
  logEvent("AUTH", "ACCESS DENIED - card is not on the allowlist");
  logEvent("DOOR", "Servo remains LOCKED (0 deg)");

  setIndicator(IND_RED_BLINK);
  startBuzzer(BUZZ_DENIED);   // repeating alarm, silenced once the alert finishes
  logEvent("ALARM", "Audible intruder alarm ON");

  char timestamp[32];
  getTimestamp(timestamp, sizeof(timestamp));

  char body[161];
  warnIfTruncated(
      buildUnauthorizedSms(body, sizeof(body), uidText, timestamp),
      sizeof(body));
  startAlert(false, body);
}

// Poll the reader; returns immediately when no card is present.
void pollRfid() {
  if (!rfid.PICC_IsNewCardPresent()) return;
  if (!rfid.PICC_ReadCardSerial())   return;

  lastScanAt = millis();

  char uidText[32];
  formatUid(rfid.uid.uidByte, rfid.uid.size, uidText, sizeof(uidText));

  logSeparator();
  char msg[64];
  snprintf(msg, sizeof(msg), "Card detected - UID: %s", uidText);
  logEvent("RFID", msg);

  // Printed directly rather than via snprintf: PICC_GetTypeName() returns a
  // const char* in older MFRC522 releases and a __FlashStringHelper* in newer
  // ones, and Serial.println() is overloaded for both.
  Serial.print(F("[RFID] Card type: "));
  Serial.println(rfid.PICC_GetTypeName(rfid.PICC_GetType(rfid.uid.sak)));

  const AuthorizedCard *card = findAuthorizedCard(rfid.uid.uidByte, rfid.uid.size);
  if (card != nullptr) {
    handleAuthorizedCard(uidText, card);
  } else {
    handleUnauthorizedCard(uidText);
  }

  // Release the card so the reader is ready for the next presentation.
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

/* ===========================================================================
 * 13. SETUP
 * ===========================================================================*/

void setup() {
  Serial.begin(115200);
  waitMs(300);

  Serial.println();
  logSeparator();
  Serial.println(F("  SMART ACCESS CONTROL SYSTEM - TELECOM BASE STATION"));
  Serial.print  (F("  Site: "));
  Serial.println(SITE_NAME);
  Serial.print  (F("  Operator on call: "));
  Serial.println(OPERATOR_NUMBER);
  logSeparator();

  // --- LEDs ---
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_LED_RED,   OUTPUT);
  digitalWrite(PIN_LED_GREEN, LOW);
  digitalWrite(PIN_LED_RED,   LOW);
  logEvent("INIT", "Status LEDs ready");

  // --- Buzzer: start silent ---
  pinMode(PIN_BUZZER, OUTPUT);
  setBuzzerOutput(false);
  logEvent("INIT", BUZZER_IS_PASSIVE ? "Buzzer ready on GPIO4 (passive/tone mode)"
                                     : "Buzzer ready on GPIO4 (active/on-off mode)");

  // --- Door servo: start locked ---
  ESP32PWM::allocateTimer(0);
  doorServo.setPeriodHertz(50);              // standard 50 Hz hobby servo
  doorServo.attach(PIN_SERVO, 500, 2400);    // SG90 pulse range in microseconds
  doorServo.write(SERVO_ANGLE_LOCKED);
  doorUnlocked = false;
  logEvent("INIT", "Door servo attached - door LOCKED");

  // --- RFID reader ---
  SPI.begin();
  rfid.PCD_Init();
  waitMs(50);
  byte version = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  char msg[72];
  if (version == 0x00 || version == 0xFF) {
    snprintf(msg, sizeof(msg),
             "RC522 NOT DETECTED (ver 0x%02X) - check 3.3V and SPI wiring", version);
    logEvent("INIT", msg);
  } else {
    snprintf(msg, sizeof(msg), "RC522 detected (firmware 0x%02X)", version);
    logEvent("INIT", msg);
  }

  snprintf(msg, sizeof(msg), "%u authorized card(s) loaded", AUTHORIZED_CARD_COUNT);
  logEvent("INIT", msg);

  // --- Power-on indication: one green blink and one chirp ---
  digitalWrite(PIN_LED_GREEN, HIGH);
  startBuzzer(BUZZ_BOOT);
  waitMs(400);                     // waitMs() services the buzzer, so it self-stops
  digitalWrite(PIN_LED_GREEN, LOW);

  // --- GSM last: it is the slowest subsystem to come up ---
  gsmInitialize();

  logEvent("SYS", "System started - waiting for card...");
  logSeparator();
}

/* ===========================================================================
 * 14. MAIN LOOP
 * ===========================================================================*/

void loop() {
  // Always-on housekeeping: door auto-relock, LED blinking, buzzer patterns.
  updateDoor();
  updateIndicators();
  updateBuzzer();

  // Drive the call/SMS sequence forward one step per iteration.
  updateAlertPipeline();

  // Clear the indicators and silence the alarm once the door is shut and the
  // alert has finished. This is what ends the repeating BUZZ_DENIED pattern.
  if (!alertBusy() && !doorUnlocked && indicatorMode != IND_OFF) {
    setIndicator(IND_OFF);
    stopBuzzer();
    logEvent("SYS", "Idle - waiting for card...");
  }

  // Ignore the reader while an alert is running (the modem is busy) and for a
  // short cooldown afterwards, so one presentation cannot queue several calls.
  if (alertBusy()) return;
  if (millis() - lastScanAt < SCAN_COOLDOWN_MS) return;

  pollRfid();
}
