# MAC Enhanced v8 — ESP32-C3

This build keeps the user's previously working GPIO assignments and fixes the main behavior problems:

- Wi-Fi starts a MAC provisioning hotspot BEFORE/WHILE trying the router.
- Hotspot URL: http://192.168.4.1
- Saved Wi-Fi credentials use NVS.
- Router credentials can be configured at `http://192.168.4.1`; this shared source copy intentionally contains no router password.
- Wi-Fi connection attempts print real ESP32 disconnect reason codes.
- The setup hotspot stays available after a failed router connection.
- TTP223 uses debouncing and single/double/triple tap gestures.
- MPU6050 motion has startup lockout, multiple-sample filtering, cooldowns, and I2C bus recovery.
- Sleep face starts after 90 seconds of inactivity.
- Long touch = record/listen; release = transcribe/chat/TTS when Wi-Fi/API are available.
- Groq chat uses `openai/gpt-oss-20b`.
- Groq TTS uses `canopylabs/orpheus-v1-english`.
- Automatic random emotions and autonomous games/songs are disabled; use Serial `G` to start an activity manually.

## Arduino libraries
Install these libraries if Arduino IDE asks for them:
- U8g2
- Adafruit MPU6050
- Adafruit Unified Sensor
- ArduinoJson

ESP32 board support must be installed/selected as an ESP32-C3 board.

## Upload
Open `pocket_ai_robot.ino` from this folder. Keep all `.h` and `.cpp` files beside it.

After upload, Serial Monitor = 115200 baud.

**Required:** open `secrets.h` and paste your keys into `GROQ_API_KEY_1` through `GROQ_API_KEY_4`. Unused slots can stay as placeholders. Save and upload the firmware again. If MAC has no saved Wi-Fi network, connect to its `MAC-XXXXXX` hotspot and open `http://192.168.4.1`.

Useful serial commands:
- `W` = print Wi-Fi/device status
- `A` = start/reopen Wi-Fi setup AP
- `C` = erase MAC's saved Wi-Fi credentials (then reboot)

## Wi-Fi behavior
1. MAC starts `MAC-XXXXXX` as an open setup hotspot.
2. MAC tries saved Wi-Fi credentials, or the defaults in `secrets.h` on first boot.
3. If router connection succeeds, the AP shuts down and the normal LAN IP is printed.
4. If it fails, the setup hotspot remains active.
5. Connect to the hotspot and open `http://192.168.4.1`.
6. Enter the router SSID/password and press Save & Connect.

The ESP32-C3 Wi-Fi radio is 2.4 GHz only, so the router must expose a 2.4 GHz network. A dual-band router with separate 2.4 GHz SSID is the safest setup.


## Cute robot voice and phone volume (v15)
- MAC's system prompt now describes him as a tiny, cute, playful robot and asks for warm, expressive, conversational speech with occasional light robot catchphrases. The available cloud TTS model controls the actual voice; the prompt can guide wording but cannot guarantee a specific synthesized voice timbre.
- Volume commands recognized locally include “set volume to 100 percent”, “full volume”, “mute”, “volume up”, and “volume down”. Volume applies to TTS speech and synthesized animation sounds and is saved in ESP32 NVS.
- Phone control: keep the phone and MAC on the same Wi-Fi, find MAC's IP in Serial Monitor, then open `http://MAC-IP:8080/`. Use the slider/buttons to adjust volume. The web page is a simple local control panel, not an Internet-accessible service.
- Disconnecting the USB cable removes the ESP32's power if USB was its only power source. Firmware and saved settings do not disappear when power is removed: uploaded firmware remains in flash, and volume/Wi-Fi settings are stored in nonvolatile memory. To run untethered, power the board safely from a suitable regulated supply/battery; do not connect a raw 3.7 V LiPo directly to a 5V pin or assume the board's 5V pin is a battery input.


## MAC v16 updates
- Kept the existing GPIO wiring unchanged.
- Restored automatic game/song animations after 45 seconds idle; explicit voice requests can start a game or melody.
- Updated the robot personality prompt for playful spicy humour and language selection (English, Hindi, Hinglish, or another requested language).
- Voice requests such as “play a game”, “khelo”, “sing a song”, “gaana”, or “play music” start the built-in game or melody animation.

**Language/singing limitation:** the current Groq Orpheus TTS model is English-only, so the chat model can produce Hindi/Hinglish/other-language text, but the speaker may pronounce those languages poorly. The built-in singing feature plays synthesized melodies with the singing animation; it does not generate sung vocal audio. Full multilingual speech or sung vocals require a suitable additional TTS/music service.


## Four-key failover and MAC's spicy personality
- `secrets.h` contains four private Groq key slots. Add keys locally on your MacBook; never send them in chat or commit this file publicly.
- Speech-to-text, chat, and text-to-speech try the current configured key first, then move to the next configured key after an authentication error, HTTP 429 rate/quota limit, or server error. A successful key becomes the preferred key for the next request.
- Four keys in the same Groq organization may share organization-level quotas, so rotation cannot guarantee four times the usage.
- MAC speaks as Aditya's tiny robot friend, follows explicit Hindi/Hinglish/English requests, and can use playful spicy Hindi profanity when invited. The prompt asks MAC to keep roasting consensual and switch to a caring tone for serious moments.


## Low-volume firmware update (30% master volume)
- Default master volume is now 30%.
- Previously saved volume preferences above 30% are capped to 30% on boot and saved.
- New volume settings are capped at 30%.
- Both TTS WAV playback and built-in sound effects use this master volume.
- The speaker self-test tone is also reduced to the same master-volume level.
- This reduces audio signal amplitude; it does not regulate the amplifier supply voltage or guarantee operation from an unsuitable 3.3V rail.
