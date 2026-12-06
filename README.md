# MAC Robot Firmware — v18

ESP32-C3 Super Mini firmware for MAC, a compact AI robot companion with expressive OLED faces, touch-to-talk interaction, Wi-Fi setup portal, audio playback, motion reactions, battery monitoring and phone-control features.

## Hardware

The project is designed around an ESP32-C3, SH1106 1.3-inch I2C OLED, MPU6050 motion sensor, TTP223 touch sensor, I2S microphone and I2S speaker amplifier.

## Setup

1. Open `pocket_ai_robot/pocket_ai_robot.ino` in Arduino IDE.
2. Install the libraries required by the sketch and select your ESP32-C3 board.
3. Open `pocket_ai_robot/secrets.h` and add your own Groq API key(s), if using the cloud AI features. Do not commit real API keys or Wi-Fi passwords.
4. Upload the sketch to your ESP32-C3.
5. On first boot, connect to the MAC setup hotspot and open `http://192.168.4.1` to configure 2.4 GHz Wi-Fi.

See `pocket_ai_robot/README.md`, `WIRING.txt`, `AI_INFO.txt`, and `AUDIO_TROUBLESHOOTING.txt` for project-specific instructions.

## Security

`secrets.h` in this repository is a safe template. Replace placeholders locally with your own credentials and keep that edited file out of version control.
