#pragma once

// ================================================================
// MAC Enhanced v12 (screens + sounds) — ESP32-C3 SuperMini
// Stable hardware pinout kept from the user's working project.
// ================================================================

// ---------- I2C: SH1106 + MPU6050 ----------
#define PIN_I2C_SDA           21
#define PIN_I2C_SCL           20
#define OLED_I2C_ADDR         0x3C
#define MPU6050_I2C_ADDR      0x68

// ---------- I2S: INMP441 + MAX9835/MAX98357A ----------
#define PIN_I2S_BCLK          5
#define PIN_I2S_WS            4
#define PIN_I2S_DIN           6
#define PIN_I2S_DOUT          7

// ---------- TTP223 ----------
#define PIN_TOUCH             10
#define TOUCH_ACTIVE_HIGH     1

// ---------- Battery sense ----------
#define PIN_BATTERY_ADC       0
#define BATTERY_DIVIDER_RATIO 2.0f
#define BATTERY_FULL_V        4.20f
#define BATTERY_EMPTY_V       3.30f
#define BATTERY_CALIBRATION   1.00f   // multiply the reading by this if the % is off (compare with a multimeter)

// ---------- Charging (v13) ----------
// CHARGE_DETECT_MODE: 0 = off, 1 = read the TP4056 status pins (exact), 2 = guess from the battery voltage jump (no extra wire).
// Mode 2 estimates charging from battery voltage. GPIO4 and GPIO5 are reserved for the user's I2S audio wiring; do not use them for charge-status signals.
#define CHARGE_DETECT_MODE    2
#define PIN_CHARGE_CHRG       4
#define PIN_CHARGE_STDBY      5
#define CHARGE_RISE_V         0.10f   // mode 2: voltage jump that means "charger connected"
#define CHARGE_DROP_V         0.07f   // mode 2: voltage drop that means "charger removed"
#define CHARGE_STYLE_DEFAULT  0       // 0..5 = a fixed charging animation, 255 = a random one every time (changeable at runtime)
#define CHARGE_SCREEN_STAYS   1       // 1 = the charging page stays on the OLED while charging (touch to go back to the face)

// ---------- Audio ----------
#define MIC_SAMPLE_RATE       16000
#define MIC_BITS_PER_SAMPLE   16
#define TTS_SAMPLE_RATE       24000
#define MAX_RECORD_SECONDS    12
#define MIC_GAIN_SHIFT        14      // microphone gain: 14 = normal, 13 = twice as loud, 12 = four times (if MAC can't hear you)
// Hands-free conversation (7 taps, or Serial 'V'): MAC waits for you to speak, stops when you stop, answers, and listens again.
#define MIC_VAD_MIN_RMS       320.0f  // quietest sound that counts as speech (raise it in a noisy room)
#define VAD_WAIT_FOR_SPEECH_MS 7000   // give up listening after this long without a word
#define VAD_END_SILENCE_MS    1100    // this much silence after you spoke = you are done

// ---------- Motion (MPU6050) ----------
// Shake and hit are detected from the sample-to-sample change ("jerk") of the raw
// accelerometer, like Nimo. Tilt is a slow-filtered gravity direction used to move
// the eyes. If reactions are too easy/hard to trigger, tune these numbers.
// Send 'M' in the Serial Monitor to print live jerk values while you tune.
#define MOTION_POLL_MS           30UL
#define MOTION_STARTUP_IGNORE_MS 4000UL   // keep MAC still at power-on: this is also the tilt calibration
#define SHAKE_JERK_G             0.45f    // one sample counts as "shaky" above this
#define SHAKE_MIN_HITS           6        // ...and this many of the last 20 samples = SHAKE
#define HIT_JERK_G               1.8f     // two strong samples in a row = HIT (slap)
#define TILT_FULL_G              0.60f    // gravity component that moves the eyes all the way
#define TILT_DEADZONE            0.10f
#define TILT_X_SIGN              1        // set to -1 if the eyes look the wrong way
#define TILT_Y_SIGN              1
#define REACTION_COOLDOWN_MS     2500UL
#define MOTION_BAD_READ_PAUSE_MS 2500UL

// ---------- Face animation ----------
#define FACE_FRAME_MS            40UL
#define IDLE_BLINK_MIN_MS        2800UL
#define IDLE_BLINK_MAX_MS        6500UL
// v13 idle timeline (counted from your last touch / shake / voice):
//   0 .. IDLE_MOOD_WINDOW_MS        random emotions (each with its own sound)
//   IDLE_ACTIVITY_START_MS ..       MAC plays games / sings on his own, one after another
//   DISPLAY_SLEEP_AFTER_MS          yawns and falls asleep (5 different sleeping animations)
#define IDLE_ACTIVITY_START_MS   90000UL    // wait 90 seconds of idle before starting a self-directed activity
#define IDLE_ACTIVITY_GAP_MIN_MS 20000UL
#define IDLE_ACTIVITY_GAP_MAX_MS 35000UL
#define DISPLAY_SLEEP_AFTER_MS   140000UL

// ---------- Touch behavior ----------
#define TOUCH_DEBOUNCE_MS        30UL
#define TAP_RELEASE_MS           320UL
#define TAP_GAP_MS               420UL   // wait this long after a tap to see if more taps follow (4-5 taps need a little room)
// Tap counts:  1 happy | 2 surprised | 3 angry | 4 = Info screen (time/weather/battery) | 5 = Wi-Fi screen
#define TAPS_FOR_INFO_SCREEN     4
#define TAPS_FOR_WIFI_SCREEN     5
#define TAPS_FOR_CHAT            7       // 7 taps = hands-free conversation (MAC listens, answers, listens again). 1 tap ends it.
#define TAPS_FOR_EMOTION_TOUR    6       // 6 taps = show the NEXT emotion (tour through all 20), no AI / Wi-Fi needed
#define LISTEN_START_DELAY_MS    350UL

// ---------- Wi-Fi / provisioning ----------
#define WIFI_CONNECT_TIMEOUT_MS  18000UL
#define WIFI_SECOND_TRY_MS       7000UL
#define WIFI_RETRY_MS            30000UL
#define WIFI_AP_CHANNEL          6
// ESP32-C3 SuperMini boards often fail to connect (AUTH_EXPIRE) or hide their hotspot at full
// transmit power. 8.5 dBm is the known-good fix. Try WIFI_POWER_11dBm or WIFI_POWER_5dBm if needed.
#define WIFI_TX_POWER            WIFI_POWER_8_5dBm
#define WIFI_AP_PORT             80
#define WIFI_AP_PREFIX           "MAC"
#define WIFI_AP_IP               192,168,4,1
#define WIFI_AP_MAX_CONNECTIONS  4

// ---------- AI ----------
#define HTTP_TIMEOUT_MS          30000
#define AI_MAX_REPLY_CHARS       560     // total spoken answer (v13: longer, MAC is smarter now)
#define AI_TTS_CHUNK_CHARS       190     // Groq's Orpheus TTS accepts max ~200 characters per call, so long answers are spoken in pieces
#define AI_MAX_CHUNKS            3
#define AI_CHAT_MODEL            "openai/gpt-oss-120b"   // the smart one
#define AI_CHAT_MODEL_FALLBACK   "openai/gpt-oss-20b"    // used if the big model is busy / unavailable
#define AI_REASONING_EFFORT      "medium"                // low = faster, medium = smarter, high = slowest
#define AI_MAX_TOKENS            1200                    // (reasoning tokens count too)
#define AI_HISTORY_TURNS         12                      // remembers the last 6 exchanges

// ---------- Idle emotions (v12) ----------
// While you are playing with MAC it now shows a random emotion every so often (with its sound),
// so every face can be seen without the AI. It stops after IDLE_MOOD_WINDOW_MS without any touch/motion so MAC can still fall asleep.
#define IDLE_RANDOM_EMOTIONS     0        // disabled: no unsolicited face changes while idle/sleeping
#define IDLE_MOOD_MIN_MS         15000UL
#define IDLE_MOOD_MAX_MS         25000UL
#define IDLE_MOOD_WINDOW_MS      45000UL

// ---------- Optional local HTTP control API ----------
#define ENABLE_LOCAL_API         1
#define LOCAL_API_PORT           8080

// ---------- Screens (Info / Wi-Fi) ----------
#define SCREEN_AUTO_EXIT_MS      30000UL  // go back to the face after this long without a tap
#define SCREEN_REFRESH_MS        500UL

// ---------- Clock + weather (Delhi, India) ----------
#define CLOCK_TZ                 "IST-5:30"        // India Standard Time, UTC+5:30, no daylight saving
#define CLOCK_NTP_1              "pool.ntp.org"
#define CLOCK_NTP_2              "time.google.com"
#define WEATHER_CITY             "Delhi"
#define WEATHER_LAT              "28.6139"
#define WEATHER_LON              "77.2090"
#define WEATHER_REFRESH_MS       (15UL * 60UL * 1000UL)   // update every 15 minutes
#define WEATHER_RETRY_MS         (60UL * 1000UL)          // after a failed update

// ---------- Sounds ----------
#define SOUND_ENABLED_DEFAULT    1        // 0 = start muted (serial 'S' toggles at runtime)
#define SOUND_VOLUME             30       // 0..30: reduced master volume for lower speaker power demand
#define SOUND_SNORE              1        // play a snore while MAC is asleep
#define SOUND_SAMPLE_RATE        16000
#define AUDIO_BOOT_TEST         1        // v14: 1 = a short 3-note speaker chirp + I2S report at power-on (serial 'P' = full test any time)

// ---------- Wi-Fi manager ----------
#define WIFI_MAX_SAVED_NETWORKS  6
#define WIFI_PORTAL_IDLE_STOP_MS 180000UL // hotspot opened from the Wi-Fi screen closes after 3 min with nobody on it (only while MAC is online)
#define WIFI_PORTAL_AFTER_CONNECT_MS 25000UL
