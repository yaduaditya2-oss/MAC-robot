#include "sounds.h"
#include "audio.h"
#include "config.h"
#include <math.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

// ---------------------------------------------------------------
// Tiny synthesizer: a sound = a list of notes (glides, vibrato, tremolo, noise).
// freq 0 = rest.  vol is 0..100 (relative), SOUND_VOLUME in config.h is the master.
// ---------------------------------------------------------------
enum Wave : uint8_t { W_SINE, W_TRI, W_SQUARE, W_SAW, W_NOISE };

struct Seg {
  uint16_t f0, f1;     // start / end frequency in Hz (glide)
  uint16_t ms;         // length
  uint8_t  wave;
  uint8_t  vol;        // 0..100
  uint8_t  vibHz;      // vibrato rate (0 = none)
  uint8_t  vibPct;     // vibrato depth in % of the frequency
  uint8_t  tremHz;     // tremolo rate (0 = none)  -> growl / tremble
};

#define REST(ms)                          {0, 0, ms, W_SINE, 0, 0, 0, 0}
#define NOTE(a, b, ms, w, v)              {a, b, ms, w, v, 0, 0, 0}
#define NOTEV(a, b, ms, w, v, vh, vp)     {a, b, ms, w, v, vh, vp, 0}
#define NOTET(a, b, ms, w, v, vh, vp, th) {a, b, ms, w, v, vh, vp, th}
#define NOISE(ms, v)                      {1, 1, ms, W_NOISE, v, 0, 0, 0}

// =====================================================================
//  EXPRESSION SOUNDS - 5 per category, matching the 5 animation variants
// =====================================================================

// ---- HAPPY: classic | jump-for-joy | swaying la-la | cat-smile mew | confetti pop ----
static const Seg HAP0[] = { NOTE(784,784,70,W_TRI,80), REST(15), NOTE(988,988,70,W_TRI,80), REST(15), NOTE(1319,1319,150,W_TRI,85) };
static const Seg HAP1[] = { NOTE(300,760,100,W_SINE,80), REST(20), NOTE(350,850,100,W_SINE,80), REST(20), NOTEV(900,1500,200,W_TRI,85,10,3) };
static const Seg HAP2[] = { NOTE(523,523,90,W_TRI,75), NOTE(659,659,90,W_TRI,75), NOTE(784,784,90,W_TRI,75), NOTE(659,659,90,W_TRI,75), NOTEV(1047,1047,260,W_TRI,85,6,2) };
static const Seg HAP3[] = { NOTE(900,1350,120,W_SINE,70), REST(25), NOTEV(1350,800,220,W_SINE,70,8,3) };
static const Seg HAP4[] = { NOISE(40,70), REST(10), NOTE(1568,1568,50,W_TRI,65), NOTE(1760,1760,50,W_TRI,65), NOTE(2093,2093,50,W_TRI,65), NOTEV(2637,2637,220,W_SINE,50,12,2) };

// ---- EXCITED: arpeggio | vibrating | double hooray | spin whee | firework ----
static const Seg EXC0[] = { NOTE(523,523,55,W_TRI,80), NOTE(659,659,55,W_TRI,80), NOTE(784,784,55,W_TRI,80), NOTE(1047,1047,55,W_TRI,85), NOTE(1319,1319,55,W_TRI,85), NOTEV(1568,1568,260,W_SINE,85,18,5) };
static const Seg EXC1[] = { NOTET(900,1250,800,W_SQUARE,55,14,4,24) };
static const Seg EXC2[] = { NOTE(700,1200,110,W_TRI,85), REST(40), NOTE(900,1500,110,W_TRI,85), REST(40), NOTEV(1500,1500,320,W_TRI,85,16,4) };
static const Seg EXC3[] = { NOTEV(400,1900,650,W_SINE,75,12,4), NOTEV(1900,500,500,W_SINE,70,12,4) };
static const Seg EXC4[] = { NOTE(500,2000,420,W_SINE,50), NOISE(260,90), REST(90), NOISE(30,60), REST(60), NOISE(30,60), REST(40), NOISE(30,55), NOTE(1800,2600,160,W_TRI,45) };

// ---- LOVE: aww | heartbeat | kiss | swoon | music-box rose ----
static const Seg LOV0[] = { NOTEV(600,900,350,W_SINE,70,6,3), NOTEV(900,780,480,W_SINE,60,6,3) };
static const Seg LOV1[] = { NOTE(110,60,110,W_SINE,95), REST(70), NOTE(110,60,130,W_SINE,95), REST(450), NOTE(110,60,110,W_SINE,95), REST(70), NOTE(110,60,130,W_SINE,95), REST(200), NOTEV(1047,1319,350,W_SINE,50,6,2) };
static const Seg LOV2[] = { NOTE(300,700,70,W_SINE,70), REST(50), NOTE(900,250,70,W_SINE,75), NOISE(30,45), REST(250), NOTEV(880,1180,300,W_SINE,55,6,3) };
static const Seg LOV3[] = { NOTEV(450,800,700,W_SINE,65,5,4), NOTEV(800,700,500,W_SINE,55,5,5), REST(80), NOTE(1568,1568,60,W_SINE,40), NOTE(2093,2093,120,W_SINE,40) };
static const Seg LOV4[] = { NOTE(1047,1047,160,W_SINE,50), NOTE(1319,1319,160,W_SINE,50), NOTE(1568,1568,160,W_SINE,50), NOTE(2093,2093,160,W_SINE,50), NOTEV(1568,1568,420,W_SINE,45,5,2) };

// ---- SAD: whimper | rain | sigh droop | sob | sad trombone ----
static const Seg SAD0[] = { NOTEV(520,420,350,W_SINE,70,5,3), REST(60), NOTEV(420,300,750,W_SINE,65,5,5) };
static const Seg SAD1[] = { NOISE(60,45), REST(70), NOISE(50,40), REST(110), NOISE(60,45), REST(60), NOISE(50,40), REST(90), NOISE(60,40), REST(80), NOTEV(400,290,800,W_SINE,55,4,4) };
static const Seg SAD2[] = { NOISE(450,30), NOTEV(450,200,1000,W_SINE,55,3,5) };
static const Seg SAD3[] = { NOTEV(600,520,120,W_TRI,65,0,0), REST(120), NOTEV(580,500,120,W_TRI,65,0,0), REST(120), NOTEV(560,470,120,W_TRI,65,0,0), REST(140), NOTEV(520,330,500,W_SINE,60,8,6) };
static const Seg SAD4[] = { NOTE(233,233,280,W_SAW,50), NOTE(220,220,280,W_SAW,50), NOTE(208,208,280,W_SAW,50), NOTEV(196,170,800,W_SAW,50,6,6) };

// ---- ANGRY: growls | BAT swing | steam kettle | flame roar | PUNCH ----
static const Seg ANG0[] = { NOTET(120,90,380,W_SAW,85,0,0,32), REST(50), NOTET(120,80,380,W_SAW,90,0,0,38), REST(40), NOTET(200,120,260,W_SQUARE,70,0,0,45) };
static const Seg ANG1[] = { NOTET(110,90,700,W_SAW,70,0,0,30), REST(150), NOTE(250,1100,170,W_SAW,55), NOISE(70,60), NOTE(160,45,150,W_SQUARE,100), NOISE(110,90), REST(250), NOTET(130,90,420,W_SAW,80,0,0,34) };
static const Seg ANG2[] = { NOISE(900,38), NOTEV(1500,1900,600,W_SINE,50,10,4), NOTET(110,90,350,W_SAW,70,0,0,30) };
static const Seg ANG3[] = { NOTET(70,55,1000,W_SAW,95,0,0,18), NOISE(900,60), NOTET(140,100,300,W_SQUARE,75,0,0,40) };
static const Seg ANG4[] = { NOTE(120,520,330,W_SAW,60), REST(60), NOTE(190,40,200,W_SQUARE,100), NOISE(170,95), REST(200), NOTET(130,90,330,W_SAW,80,0,0,34) };

// ---- SURPRISED: huh | JUMP SCARE | gasp | boing pop-eyes | double take ----
static const Seg SUR0[] = { NOTE(400,1500,110,W_SINE,85), REST(25), NOTE(1500,1500,70,W_SINE,70) };
static const Seg SUR1[] = { NOISE(70,100), NOTE(1800,2500,220,W_SQUARE,60), REST(60), NOTEV(1500,1000,250,W_SQUARE,45,18,6) };
static const Seg SUR2[] = { NOISE(260,45), NOTE(900,1150,140,W_SINE,65), REST(60), NOTEV(800,700,300,W_SINE,45,5,3) };
static const Seg SUR3[] = { NOTEV(200,950,220,W_SINE,80,22,25), NOTEV(950,300,330,W_SINE,75,18,20), REST(60), NOTE(700,700,60,W_SINE,60) };
static const Seg SUR4[] = { NOTE(500,900,100,W_SINE,75), REST(240), NOTE(500,1600,120,W_SINE,85), REST(40), NOTE(1600,1600,70,W_SINE,70) };

// ---- CONFUSED: wobble | rising hmm? | uh-oh | slow wobble | glitch error ----
static const Seg CON0[] = { NOTEV(500,420,160,W_TRI,75,9,6), NOTEV(420,560,160,W_TRI,75,9,6), NOTEV(560,450,160,W_TRI,75,9,6), REST(40), NOTE(450,800,230,W_TRI,80) };
static const Seg CON1[] = { NOTEV(350,380,250,W_TRI,70,7,5), REST(50), NOTE(380,900,380,W_TRI,75) };
static const Seg CON2[] = { NOTE(520,520,130,W_SQUARE,45), REST(30), NOTE(390,390,260,W_SQUARE,45), REST(150), NOTE(600,330,260,W_TRI,60) };
static const Seg CON3[] = { NOTET(500,450,500,W_TRI,65,6,8,6), NOTET(450,520,500,W_TRI,65,6,8,6), NOTET(520,430,500,W_TRI,65,6,8,6) };
static const Seg CON4[] = { NOTET(900,300,90,W_SQUARE,55,0,0,48), NOTE(1400,1400,40,W_SQUARE,50), REST(30), NOTET(200,250,100,W_SQUARE,55,0,0,48), NOISE(60,50), NOTE(1100,1100,50,W_SQUARE,50), REST(60), NOTET(700,350,200,W_SQUARE,55,0,0,40) };

// ---- SUSPICIOUS: hmmm | spy tiptoe | side-eye hmph | peek ooh | dun-dun-DUNN ----
static const Seg SUS0[] = { NOTEV(260,240,380,W_TRI,70,6,4), REST(120), NOTEV(240,200,450,W_TRI,70,6,4) };
static const Seg SUS1[] = { NOTE(262,262,80,W_TRI,60), REST(190), NOTE(277,277,80,W_TRI,60), REST(190), NOTE(294,294,80,W_TRI,60), REST(190), NOTE(311,311,80,W_TRI,60), REST(190), NOTE(330,330,200,W_TRI,60) };
static const Seg SUS2[] = { NOISE(120,25), NOTEV(220,170,500,W_SAW,50,4,4), REST(100), NOTE(180,150,250,W_SAW,45) };
static const Seg SUS3[] = { NOTE(300,700,400,W_SINE,50), REST(300), NOTE(450,300,300,W_SINE,40) };
static const Seg SUS4[] = { NOTE(196,196,160,W_SAW,60), REST(50), NOTE(196,196,160,W_SAW,60), REST(50), NOTEV(147,147,650,W_SAW,70,5,2) };

// ---- SLEEPY: yawn+sigh | heavy yawn | nodding-off JOLT | coffee slurp | lullaby ----
static const Seg SLP0[] = { NOTEV(420,260,600,W_SINE,60,4,4), REST(80), NOTEV(300,180,700,W_SINE,45,4,5) };
static const Seg SLP1[] = { NOTEV(300,650,700,W_SINE,55,4,3), NOTEV(650,200,1200,W_SINE,60,4,4) };
static const Seg SLP2[] = { NOTEV(400,250,600,W_SINE,50,4,4), REST(250), NOTEV(300,220,500,W_SINE,45,4,4), REST(450), NOTE(900,1300,90,W_SQUARE,70), REST(60), NOTE(1000,1000,60,W_SQUARE,55) };
static const Seg SLP3[] = { NOISE(380,32), REST(80), NOTEV(520,340,700,W_SINE,55,4,4) };
static const Seg SLP4[] = { NOTE(659,659,300,W_TRI,35), NOTE(523,523,320,W_TRI,35), NOTEV(392,392,650,W_TRI,35,4,2) };

// ---- SNORE (while asleep): rattle | whistle | wet bubble | soft breath | snort+mumble ----
static const Seg SNR0[] = { NOISE(300,28), NOTET(85,62,700,W_SAW,55,0,0,26) };
static const Seg SNR1[] = { NOISE(260,22), NOTEV(900,700,700,W_SINE,32,5,3) };
static const Seg SNR2[] = { NOISE(200,25), NOTET(100,70,500,W_SAW,45,0,0,20), NOTE(500,150,80,W_SINE,40), NOISE(40,55) };
static const Seg SNR3[] = { NOISE(500,18), REST(100), NOISE(650,16) };
static const Seg SNR4[] = { NOISE(110,60), REST(80), NOTET(180,150,220,W_TRI,45,0,0,10), REST(70), NOTEV(200,170,240,W_TRI,45,0,0) };

// ---- WAKEUP (timed to the 5 wake-up animations) ----
static const Seg WAK0[] = { REST(800), NOTEV(350,520,420,W_SINE,60,5,4), NOTEV(520,260,500,W_SINE,60,5,4), REST(550),
                            NOTE(784,784,60,W_TRI,75), REST(20), NOTE(1047,1047,60,W_TRI,80), REST(20), NOTE(1319,1319,130,W_TRI,85) };
static const Seg WAK1[] = { NOTET(1800,2200,100,W_SQUARE,60,0,0,0), REST(60), NOTE(2200,1800,100,W_SQUARE,60), REST(60), NOTE(1800,2200,100,W_SQUARE,60), REST(60), NOTE(2200,1800,100,W_SQUARE,60), REST(60),
                            NOTE(1800,2200,100,W_SQUARE,60), REST(60), NOTE(2200,1800,100,W_SQUARE,60), REST(200),
                            NOTE(500,1500,120,W_SINE,85), REST(300), NOTET(150,110,450,W_SAW,60,0,0,30), REST(500),
                            NOTE(784,784,60,W_TRI,75), REST(20), NOTE(1047,1047,60,W_TRI,80), REST(20), NOTE(1319,1319,130,W_TRI,85) };
static const Seg WAK2[] = { NOTE(262,262,70,W_SQUARE,45), REST(60), NOTE(330,330,70,W_SQUARE,45), REST(60), NOTE(392,392,70,W_SQUARE,45), REST(60), NOTE(523,523,70,W_SQUARE,45), REST(600),
                            NOTE(1500,1500,25,W_SQUARE,40), REST(55), NOTE(1500,1500,25,W_SQUARE,40), REST(55), NOTE(1500,1500,25,W_SQUARE,40), REST(55), NOTE(1500,1500,25,W_SQUARE,40), REST(400),
                            NOTE(784,784,90,W_TRI,70), NOTE(1047,1047,90,W_TRI,75), NOTEV(1568,1568,380,W_TRI,80,6,2) };
static const Seg WAK3[] = { REST(300), NOTEV(300,650,900,W_SINE,55,4,3), NOTEV(650,280,900,W_SINE,60,4,4), REST(300), NOTE(1319,1319,70,W_TRI,70), REST(30), NOTE(1568,1568,150,W_TRI,75) };
static const Seg WAK4[] = { REST(500), NOTEV(2400,3000,70,W_SINE,35,0,0), REST(60), NOTE(2800,3300,60,W_SINE,35), REST(60), NOTE(3000,2500,90,W_SINE,35), REST(300),
                            NOTE(2500,3200,70,W_SINE,35), REST(50), NOTE(2900,2400,100,W_SINE,35), REST(500),
                            NOTE(523,523,160,W_SINE,50), NOTE(659,659,160,W_SINE,50), NOTE(784,784,160,W_SINE,50), NOTEV(1047,1047,500,W_SINE,55,5,2) };

// ---- DIZZY: siren wobble | star twinkle | spin swirl | hiccup | slide-whistle fall ----
static const Seg DIZ0[] = { NOTEV(600,600,1500,W_SINE,75,3,45) };
static const Seg DIZ1[] = { NOTEV(700,700,500,W_SINE,55,5,25), NOTE(2093,2093,60,W_SINE,35), REST(70), NOTEV(700,700,500,W_SINE,55,5,25), NOTE(2637,2637,60,W_SINE,35), REST(60), NOTE(2349,2349,80,W_SINE,35) };
static const Seg DIZ2[] = { NOTEV(300,1200,500,W_SINE,70,6,30), NOTEV(1200,300,500,W_SINE,70,6,30), NOTEV(300,1000,400,W_SINE,65,6,30) };
static const Seg DIZ3[] = { NOTE(700,900,50,W_SQUARE,55), REST(300), NOTE(750,950,50,W_SQUARE,55), REST(350), NOTEV(1300,350,700,W_SINE,60,10,10), NOTE(800,1000,50,W_SQUARE,55) };
static const Seg DIZ4[] = { NOTEV(1500,200,900,W_SINE,70,12,8), REST(60), NOTE(100,50,120,W_SQUARE,90), NOISE(90,60) };

// ---- HURT: OW | bandage | cartoon bonk | crunch squeak | cry-pop ----
static const Seg HRT0[] = { NOTE(1400,350,150,W_SQUARE,70), REST(60), NOTEV(700,450,200,W_TRI,70,10,6), REST(40), NOTEV(600,380,260,W_TRI,65,10,6) };
static const Seg HRT1[] = { NOTE(1300,300,130,W_SQUARE,70), REST(100), NOTEV(520,420,220,W_TRI,60,9,6), REST(500), NOTE(1500,1500,40,W_SQUARE,45), REST(50), NOTE(1800,1800,60,W_SQUARE,45) };
static const Seg HRT2[] = { NOTE(900,150,110,W_SQUARE,90), NOISE(60,60), REST(80), NOTE(2093,2093,70,W_SINE,35), NOTE(1760,1760,70,W_SINE,35), NOTE(1568,1568,70,W_SINE,35), NOTE(1319,1319,140,W_SINE,35) };
static const Seg HRT3[] = { NOISE(130,85), NOTE(1900,800,170,W_SINE,60), REST(80), NOTEV(500,350,350,W_TRI,55,10,6) };
static const Seg HRT4[] = { NOTE(1400,350,150,W_SQUARE,70), REST(60), NOTEV(750,520,700,W_SINE,65,10,8), NOTEV(520,440,500,W_SINE,55,9,7) };

// ---- THINK: bloop | ticking | idea ding | gears | hmm ----
static const Seg THK0[] = { NOTE(660,660,45,W_SINE,45), REST(30), NOTE(880,880,45,W_SINE,45), REST(30), NOTE(740,740,60,W_SINE,40) };
static const Seg THK1[] = { NOTE(1200,1200,18,W_SQUARE,35), REST(90), NOTE(1200,1200,18,W_SQUARE,35), REST(90), NOTE(1200,1200,18,W_SQUARE,35), REST(90), NOTE(1500,1500,25,W_SQUARE,40) };
static const Seg THK2[] = { NOTE(600,600,50,W_SINE,40), REST(40), NOTE(800,800,50,W_SINE,40), REST(40), NOTE(1200,1200,110,W_TRI,45) };
static const Seg THK3[] = { NOTET(120,150,350,W_SAW,35,0,0,28), NOTE(900,900,20,W_SQUARE,30), REST(40), NOTE(900,900,20,W_SQUARE,30) };
static const Seg THK4[] = { NOTEV(220,260,350,W_TRI,50,5,5), REST(80), NOTE(300,340,200,W_TRI,45) };

// ---- WINK: ting | tongue raspberry | double ting | heart pop | harp sparkle ----
static const Seg WNK0[] = { NOTE(1760,1760,50,W_SINE,55), REST(10), NOTEV(2349,2349,170,W_SINE,55,12,2) };
static const Seg WNK1[] = { NOTE(1760,1760,50,W_SINE,50), REST(60), NOTET(180,150,350,W_SAW,55,0,0,35) };
static const Seg WNK2[] = { NOTE(1760,1760,60,W_SINE,55), REST(260), NOTEV(2093,2093,60,W_SINE,55,0,0), REST(40), NOTEV(2637,2637,170,W_SINE,50,12,2) };
static const Seg WNK3[] = { NOTE(1760,1760,50,W_SINE,50), REST(200), NOTE(500,2000,110,W_SINE,55), NOTE(2200,2200,70,W_SINE,40) };
static const Seg WNK4[] = { NOTE(1047,1047,45,W_SINE,45), NOTE(1319,1319,45,W_SINE,45), NOTE(1568,1568,45,W_SINE,45), NOTE(2093,2093,45,W_SINE,45), NOTE(2637,2637,45,W_SINE,45), NOTEV(3136,3136,260,W_SINE,40,12,2) };

// ---- LAUGH: ha ha | ROFL | giggle | belly HO HO | wheeze ----
static const Seg LAF0[] = { NOTE(620,520,80,W_SQUARE,50), REST(55), NOTE(590,500,80,W_SQUARE,50), REST(55), NOTE(560,470,80,W_SQUARE,50), REST(55), NOTE(540,450,80,W_SQUARE,50), REST(55), NOTEV(520,420,180,W_SQUARE,50,14,6) };
static const Seg LAF1[] = { NOTE(760,620,60,W_SQUARE,50), REST(35), NOTE(740,600,60,W_SQUARE,50), REST(35), NOTE(720,580,60,W_SQUARE,50), REST(35), NOTE(700,560,60,W_SQUARE,50), REST(35),
                            NOTE(680,540,60,W_SQUARE,50), REST(35), NOTE(660,520,60,W_SQUARE,50), REST(35), NOTE(1100,2200,300,W_SINE,45), NOTEV(500,400,180,W_SQUARE,45,14,6) };
static const Seg LAF2[] = { NOTE(1300,1500,50,W_TRI,45), REST(45), NOTE(1250,1450,50,W_TRI,45), REST(45), NOTE(1350,1550,50,W_TRI,45), REST(45), NOTE(1200,1400,50,W_TRI,45), REST(45), NOTE(1300,1500,50,W_TRI,45), REST(45), NOTEV(1250,1100,180,W_TRI,45,12,4) };
static const Seg LAF3[] = { NOTE(300,240,180,W_SQUARE,60), REST(110), NOTE(280,220,180,W_SQUARE,60), REST(110), NOTE(260,200,180,W_SQUARE,60), REST(160), NOTEV(240,170,350,W_SQUARE,55,10,6) };
static const Seg LAF4[] = { NOISE(260,35), REST(90), NOISE(260,35), REST(90), NOISE(220,35), NOTE(1500,2700,320,W_SINE,45), REST(60), NOISE(180,30) };

// ---- COOL: shades | beat | shing | whistle | surf twang ----
static const Seg COL0[] = { NOTE(262,262,120,W_SQUARE,55), REST(30), NOTE(262,262,120,W_SQUARE,55), REST(30), NOTE(196,196,420,W_SAW,60), REST(60), NOTE(2093,2093,110,W_SINE,40) };
static const Seg COL1[] = { NOTE(130,50,110,W_SINE,95), REST(130), NOISE(70,55), REST(130), NOTE(130,50,110,W_SINE,95), NOTE(130,50,110,W_SINE,95), REST(20), NOISE(70,55), REST(130), NOTE(130,50,110,W_SINE,95), REST(130), NOISE(70,55), NOTE(1320,1320,40,W_SQUARE,30) };
static const Seg COL2[] = { NOTE(300,600,80,W_SAW,35), REST(100), NOTE(2093,3136,200,W_SINE,50), REST(100), NOTEV(2637,2637,300,W_SINE,35,10,2) };
static const Seg COL3[] = { NOTEV(1500,2300,260,W_SINE,50,6,2), REST(70), NOTEV(2300,1400,300,W_SINE,50,6,2) };
static const Seg COL4[] = { NOTEV(330,330,200,W_SQUARE,40,7,3), NOTEV(392,392,200,W_SQUARE,40,7,3), NOTEV(440,440,200,W_SQUARE,40,7,3), NOTEV(392,330,500,W_SQUARE,40,7,3) };

// ---- SCARED: squeak | ghost ooOOoo | hide | teeth chatter | scream ----
static const Seg SCA0[] = { NOTET(1000,1150,600,W_TRI,70,14,6,16), REST(80), NOTEV(900,500,350,W_TRI,60,12,6) };
static const Seg SCA1[] = { NOTEV(300,500,500,W_SINE,50,6,10), NOTEV(500,250,550,W_SINE,50,6,10), REST(150), NOTE(1400,1800,120,W_TRI,65), NOTET(1000,800,300,W_TRI,55,14,6,16) };
static const Seg SCA2[] = { NOTE(1500,1900,90,W_TRI,70), REST(100), NOTET(250,230,700,W_TRI,55,0,0,18), NOTE(1300,1300,50,W_TRI,50) };
static const Seg SCA3[] = { NOTE(900,900,25,W_SQUARE,45), REST(35), NOTE(950,950,25,W_SQUARE,45), REST(35), NOTE(900,900,25,W_SQUARE,45), REST(35), NOTE(950,950,25,W_SQUARE,45), REST(35),
                            NOTE(900,900,25,W_SQUARE,45), REST(35), NOTE(950,950,25,W_SQUARE,45), REST(35), NOTE(900,900,25,W_SQUARE,45), REST(35), NOTE(950,950,25,W_SQUARE,45), REST(60), NOTEV(800,500,300,W_TRI,45,12,5) };
static const Seg SCA4[] = { NOTET(1200,2000,320,W_SAW,60,10,5,18), NOTET(2000,1700,700,W_SAW,60,10,5,18), REST(60), NOTEV(900,500,250,W_TRI,50,12,6) };

// ---- CRY: wah wah | waterfall | WAAAH | hiccup sobs | dripping puddle ----
static const Seg CRY0[] = { NOTEV(650,420,260,W_SINE,70,8,5), REST(70), NOTEV(600,380,260,W_SINE,70,8,5), REST(70), NOTEV(560,340,260,W_SINE,70,8,5), REST(70), NOTEV(560,300,500,W_SINE,65,7,6) };
static const Seg CRY1[] = { NOTEV(700,450,400,W_SINE,70,9,6), NOISE(300,22), NOTEV(650,400,400,W_SINE,70,9,6), NOISE(300,22), NOTEV(600,330,700,W_SINE,65,8,7) };
static const Seg CRY2[] = { NOTEV(700,520,1300,W_SINE,80,9,8), REST(100), NOTEV(650,400,900,W_SINE,70,9,8) };
static const Seg CRY3[] = { NOTE(500,430,70,W_TRI,60), REST(100), NOTE(500,430,70,W_TRI,60), REST(100), NOISE(150,40), REST(120), NOTE(520,430,70,W_TRI,60), REST(100), NOTE(500,420,70,W_TRI,60), REST(100), NOISE(180,40), REST(80), NOTEV(520,320,400,W_SINE,55,8,6) };
static const Seg CRY4[] = { NOTE(1300,600,60,W_SINE,45), REST(350), NOTE(1200,550,60,W_SINE,45), REST(250), NOTE(1250,580,60,W_SINE,45), REST(450), NOTE(1180,520,60,W_SINE,45), REST(300), NOTEV(450,350,600,W_SINE,45,7,6) };

// ---- SHY: eh-he-he | eep | soft ohh | peek pi-pi | tiny giggle ----
static const Seg SHY0[] = { NOTE(880,880,50,W_SINE,40), REST(40), NOTE(990,990,50,W_SINE,40), REST(40), NOTE(784,784,140,W_SINE,40) };
static const Seg SHY1[] = { NOTE(1400,1750,90,W_SINE,50), REST(110), NOTEV(1200,1000,200,W_SINE,35,8,3) };
static const Seg SHY2[] = { NOTEV(500,680,400,W_SINE,40,6,3), NOTEV(680,600,300,W_SINE,35,6,3) };
static const Seg SHY3[] = { NOTE(1100,1100,50,W_TRI,35), REST(250), NOTE(1250,1250,50,W_TRI,35), REST(200), NOTEV(1000,900,150,W_TRI,30,6,3) };
static const Seg SHY4[] = { NOTE(1500,1600,40,W_SINE,35), REST(45), NOTE(1450,1550,40,W_SINE,35), REST(45), NOTE(1550,1650,40,W_SINE,35), REST(80), NOTE(2093,2093,60,W_SINE,30), NOTE(2637,2637,140,W_SINE,30) };

// ---- BORED: meeeh | gum bubble pop | tumbleweed | clock tick-tock | sigh ----
static const Seg BOR0[] = { NOTEV(220,200,500,W_TRI,50,3,3), REST(150), NOTEV(210,150,700,W_TRI,45,3,5) };
static const Seg BOR1[] = { NOTE(200,900,900,W_SINE,45), REST(150), NOISE(45,85), REST(250), NOTEV(220,170,400,W_TRI,40,3,4) };
static const Seg BOR2[] = { NOISE(700,18), NOTE(2600,2600,40,W_SINE,22), REST(80), NOTE(2600,2600,40,W_SINE,22), REST(80), NOTE(2600,2600,40,W_SINE,22), REST(100), NOISE(500,15) };
static const Seg BOR3[] = { NOTE(1000,1000,15,W_SQUARE,40), REST(285), NOTE(700,700,15,W_SQUARE,40), REST(285), NOTE(1000,1000,15,W_SQUARE,40), REST(285), NOTE(700,700,15,W_SQUARE,40), REST(285), NOTE(1000,1000,15,W_SQUARE,40), REST(285), NOTE(700,700,15,W_SQUARE,40) };
static const Seg BOR4[] = { NOISE(500,25), NOTEV(260,160,900,W_TRI,45,3,5) };

// ---- MISCHIEF: he-he | mwahaha | plotting bom-bom | raspberry | ninja whoosh ----
static const Seg MIS0[] = { NOTE(700,700,55,W_SQUARE,42), REST(45), NOTE(660,660,55,W_SQUARE,42), REST(45), NOTE(700,700,55,W_SQUARE,42), REST(45), NOTE(620,620,55,W_SQUARE,42), REST(45), NOTEV(580,520,170,W_SQUARE,42,12,4) };
static const Seg MIS1[] = { NOTEV(330,300,450,W_SAW,55,8,5), REST(60), NOTE(300,270,120,W_SAW,55), REST(40), NOTE(300,270,120,W_SAW,55), REST(40), NOTE(300,270,120,W_SAW,55), REST(40), NOTEV(290,220,500,W_SAW,55,9,6) };
static const Seg MIS2[] = { NOTE(196,196,200,W_SAW,50), REST(60), NOTE(196,196,200,W_SAW,50), REST(60), NOTE(233,233,200,W_SAW,50), REST(150), NOTE(1500,1500,60,W_SINE,40), NOTEV(2000,2000,200,W_SINE,40,10,2) };
static const Seg MIS3[] = { NOTE(1500,1900,50,W_SINE,45), REST(80), NOTET(160,130,500,W_SAW,60,0,0,38), REST(60), NOTE(900,1300,80,W_SQUARE,40), NOTE(1300,900,80,W_SQUARE,40) };
static const Seg MIS4[] = { NOTE(300,1400,200,W_SAW,35), NOISE(220,30), REST(300), NOTE(1800,1800,40,W_SINE,40), REST(150), NOTE(1400,300,220,W_SAW,35) };

// ---- CURIOUS: hm?-oh | sonar scan | huh? huh? | butterfly flutter | radar ping ----
static const Seg CUR0[] = { NOTE(450,450,90,W_SINE,65), REST(30), NOTE(450,700,230,W_SINE,70), REST(40), NOTE(900,900,70,W_SINE,60) };
static const Seg CUR1[] = { NOTE(700,900,70,W_SINE,50), REST(210), NOTE(850,1100,70,W_SINE,50), REST(210), NOTE(1000,1300,70,W_SINE,50), REST(210), NOTE(1300,1700,140,W_SINE,55) };
static const Seg CUR2[] = { NOTE(420,780,150,W_SINE,65), REST(160), NOTE(480,950,170,W_SINE,70) };
static const Seg CUR3[] = { NOTET(1800,2300,600,W_SINE,35,10,5,22), REST(60), NOTE(1568,1568,70,W_SINE,40), NOTE(2093,2093,150,W_SINE,40) };
static const Seg CUR4[] = { NOTEV(1400,1380,260,W_SINE,55,3,1), REST(450), NOTEV(1400,1380,260,W_SINE,45,3,1), REST(450), NOTEV(1400,1380,260,W_SINE,35,3,1) };

// ---- LISTEN cue (short! the mic opens right after it) ----
static const Seg LIS0[] = { NOTE(880,880,50,W_SINE,55), NOTE(1320,1320,90,W_SINE,60) };
static const Seg LIS1[] = { NOTEV(1320,1320,170,W_SINE,55,6,1) };
static const Seg LIS2[] = { NOTE(660,660,70,W_TRI,55), REST(15), NOTE(990,990,110,W_TRI,60) };
static const Seg LIS3[] = { NOTE(1000,1000,60,W_SINE,50), REST(20), NOTE(1500,1500,80,W_SINE,55) };
static const Seg LIS4[] = { NOTE(500,1500,140,W_SINE,55) };

// =====================================================================
//  ONE-OFF SOUNDS: games, battery, UI
// =====================================================================
static const Seg G_START[]   = { NOTE(523,523,80,W_SQUARE,45), NOTE(659,659,80,W_SQUARE,45), NOTE(784,784,80,W_SQUARE,45), NOTE(1047,1047,200,W_SQUARE,45) };
static const Seg G_OVER[]    = { NOTE(392,392,150,W_SQUARE,45), NOTE(330,330,150,W_SQUARE,45), NOTE(262,262,150,W_SQUARE,45), NOTEV(196,150,400,W_SQUARE,45,6,6) };
static const Seg G_PHIT[]    = { NOTE(480,480,45,W_SQUARE,45) };
static const Seg G_PWALL[]   = { NOTE(300,300,40,W_SQUARE,40) };
static const Seg G_PSCORE[]  = { NOTE(300,300,60,W_SQUARE,45), NOTE(600,600,60,W_SQUARE,45), NOTE(900,900,120,W_SQUARE,45) };
static const Seg G_FLAP[]    = { NOTE(450,900,60,W_SQUARE,35) };
static const Seg G_FSCORE[]  = { NOTE(1319,1319,50,W_SQUARE,40), NOTE(1760,1760,110,W_SQUARE,40) };
static const Seg G_FHIT[]    = { NOISE(100,70), NOTE(300,100,260,W_SQUARE,50) };
static const Seg G_MJUMP[]   = { NOTE(300,900,150,W_SQUARE,45) };
static const Seg G_COIN[]    = { NOTE(1319,1319,60,W_SQUARE,40), NOTE(1760,1760,200,W_SQUARE,40) };
static const Seg G_STOMP[]   = { NOTE(500,150,100,W_SQUARE,55), NOISE(30,50) };
static const Seg G_BRICK[]   = { NOISE(60,60), NOTE(220,110,90,W_SQUARE,45) };
static const Seg G_DJUMP[]   = { NOTE(500,1000,90,W_SQUARE,40) };
static const Seg G_DPOINT[]  = { NOTE(1500,1500,50,W_SQUARE,40), REST(40), NOTE(1500,1500,50,W_SQUARE,40) };
static const Seg G_DDIE[]    = { NOTE(700,300,120,W_SQUARE,50), REST(30), NOTE(300,150,260,W_SQUARE,50) };
static const Seg B_PLUG[]    = { NOTE(700,700,80,W_TRI,70), NOTE(1050,1050,80,W_TRI,70), NOTE(1400,1400,180,W_TRI,75) };
static const Seg B_UNPLUG[]  = { NOTE(1400,1400,80,W_TRI,65), NOTE(1050,1050,80,W_TRI,65), NOTE(700,700,180,W_TRI,65) };
static const Seg B_FULL[]    = { NOTE(784,784,110,W_TRI,75), NOTE(988,988,110,W_TRI,75), NOTE(1175,1175,110,W_TRI,75), NOTE(1568,1568,110,W_TRI,80), REST(60), NOTE(1175,1175,100,W_TRI,70), NOTEV(1568,1568,450,W_TRI,80,6,2) };
static const Seg B_LOW[]     = { NOTE(880,880,120,W_SQUARE,50), REST(80), NOTE(660,660,120,W_SQUARE,50), REST(80), NOTE(440,440,250,W_SQUARE,50) };
static const Seg B_CRIT[]    = { NOTE(1000,1000,100,W_SQUARE,60), REST(70), NOTE(1000,1000,100,W_SQUARE,60), REST(70), NOTE(1000,1000,100,W_SQUARE,60), REST(200), NOTE(500,300,400,W_SQUARE,60) };
static const Seg B_STYLE[]   = { NOTE(1000,1000,40,W_SINE,50), NOTE(1500,1500,60,W_SINE,50) };
static const Seg B_BEEP[]    = { NOTE(1200,1200,100,W_SINE,60) };

// =====================================================================
//  SONGS (all public-domain tunes) - MAC "sings" them while holding his microphone.
//  SNG = one sung note with a tiny gap after it (vibrato gives the singing feel).
// =====================================================================
#define SNG(f, ms)  NOTEV(f, f, (ms) - 22, W_TRI, 72, 5, 2), REST(22)
#define SNL(f, ms)  NOTEV(f, f, (ms) - 22, W_TRI, 74, 6, 3), REST(22)    // long note: a bit more vibrato
#define NR(ms)      REST(ms)
// pitches
#define N_C5 523
#define N_D5 587
#define N_E5 659
#define N_F5 698
#define N_G5 784
#define N_A5 880
#define N_B5 988
#define N_C6 1047
#define N_D6 1175
#define N_E6 1319
#define N_F6 1397
#define N_G6 1568
#define N_Ds6 1245
#define N_Gs5 831

// Twinkle Twinkle Little Star
#define Q 380
#define H 760
static const Seg SONG_TWINKLE[] = {
  SNG(N_C5,Q), SNG(N_C5,Q), SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_A5,Q), SNG(N_A5,Q), SNL(N_G5,H),
  SNG(N_F5,Q), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_E5,Q), SNG(N_D5,Q), SNG(N_D5,Q), SNL(N_C5,H),
  SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_F5,Q), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_E5,Q), SNL(N_D5,H),
  SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_F5,Q), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_E5,Q), SNL(N_D5,H),
  SNG(N_C5,Q), SNG(N_C5,Q), SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_A5,Q), SNG(N_A5,Q), SNL(N_G5,H),
  SNG(N_F5,Q), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_E5,Q), SNG(N_D5,Q), SNG(N_D5,Q), SNL(N_C5,1000)
};
#undef Q
#undef H

// Ode to Joy
#define Q 400
static const Seg SONG_ODE[] = {
  SNG(N_E5,Q), SNG(N_E5,Q), SNG(N_F5,Q), SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_D5,Q),
  SNG(N_C5,Q), SNG(N_C5,Q), SNG(N_D5,Q), SNG(N_E5,Q), SNG(N_E5,600), SNG(N_D5,200), SNL(N_D5,800),
  SNG(N_E5,Q), SNG(N_E5,Q), SNG(N_F5,Q), SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_D5,Q),
  SNG(N_C5,Q), SNG(N_C5,Q), SNG(N_D5,Q), SNG(N_E5,Q), SNG(N_D5,600), SNG(N_C5,200), SNL(N_C5,900),
  SNG(N_D5,Q), SNG(N_D5,Q), SNG(N_E5,Q), SNG(N_C5,Q), SNG(N_D5,Q), SNG(N_E5,200), SNG(N_F5,200), SNG(N_E5,Q), SNG(N_C5,Q),
  SNG(N_D5,Q), SNG(N_E5,200), SNG(N_F5,200), SNG(N_E5,Q), SNG(N_D5,Q), SNG(N_C5,Q), SNG(N_D5,Q), SNL(N_G5,900)
};
#undef Q

// Happy Birthday
#define Q 420
static const Seg SONG_BIRTHDAY[] = {
  SNG(N_G5,320), SNG(N_G5,110), SNG(N_A5,Q), SNG(N_G5,Q), SNG(N_C6,Q), SNL(N_B5,850),
  SNG(N_G5,320), SNG(N_G5,110), SNG(N_A5,Q), SNG(N_G5,Q), SNG(N_D6,Q), SNL(N_C6,850),
  SNG(N_G5,320), SNG(N_G5,110), SNG(N_G6,Q), SNG(N_E6,Q), SNG(N_C6,Q), SNG(N_B5,Q), SNL(N_A5,850),
  SNG(N_F6,320), SNG(N_F6,110), SNG(N_E6,Q), SNG(N_C6,Q), SNG(N_D6,Q), SNL(N_C6,1100)
};
#undef Q

// Jingle Bells (chorus)
#define Q 330
#define H 660
static const Seg SONG_JINGLE[] = {
  SNG(N_E5,Q), SNG(N_E5,Q), SNL(N_E5,H), SNG(N_E5,Q), SNG(N_E5,Q), SNL(N_E5,H),
  SNG(N_E5,Q), SNG(N_G5,Q), SNG(N_C5,500), SNG(N_D5,160), SNL(N_E5,1000),
  SNG(N_F5,Q), SNG(N_F5,Q), SNG(N_F5,500), SNG(N_F5,160), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_E5,Q), SNG(N_E5,160), SNG(N_E5,160),
  SNG(N_E5,Q), SNG(N_D5,Q), SNG(N_D5,Q), SNG(N_E5,Q), SNL(N_D5,H), SNL(N_G5,H),
  SNG(N_E5,Q), SNG(N_E5,Q), SNL(N_E5,H), SNG(N_E5,Q), SNG(N_E5,Q), SNL(N_E5,H),
  SNG(N_E5,Q), SNG(N_G5,Q), SNG(N_C5,500), SNG(N_D5,160), SNL(N_E5,1000),
  SNG(N_F5,Q), SNG(N_F5,Q), SNG(N_F5,500), SNG(N_F5,160), SNG(N_F5,Q), SNG(N_E5,Q), SNG(N_E5,Q), SNG(N_E5,160), SNG(N_E5,160),
  SNG(N_G5,Q), SNG(N_G5,Q), SNG(N_F5,Q), SNG(N_D5,Q), SNL(N_C5,1100)
};
#undef Q
#undef H

// Fur Elise (opening theme)
#define Q 230
static const Seg SONG_ELISE[] = {
  SNG(N_E6,Q), SNG(N_Ds6,Q), SNG(N_E6,Q), SNG(N_Ds6,Q), SNG(N_E6,Q), SNG(N_B5,Q), SNG(N_D6,Q), SNG(N_C6,Q), SNL(N_A5,600),
  NR(120), SNG(N_C5,Q), SNG(N_E5,Q), SNG(N_A5,Q), SNL(N_B5,600),
  NR(120), SNG(N_E5,Q), SNG(N_Gs5,Q), SNG(N_B5,Q), SNL(N_C6,600),
  NR(120), SNG(N_E5,Q), SNG(N_E6,Q), SNG(N_Ds6,Q), SNG(N_E6,Q), SNG(N_Ds6,Q), SNG(N_E6,Q), SNG(N_B5,Q), SNG(N_D6,Q), SNG(N_C6,Q), SNL(N_A5,600),
  NR(120), SNG(N_C5,Q), SNG(N_E5,Q), SNG(N_A5,Q), SNL(N_B5,600),
  NR(120), SNG(N_E5,Q), SNG(N_C6,Q), SNG(N_B5,Q), SNL(N_A5,1200)
};
#undef Q

// =====================================================================
//  TABLES
// =====================================================================
struct Sound { const Seg* segs; uint16_t n; };
#define SQ(arr) { arr, (uint16_t)(sizeof(arr) / sizeof(arr[0])) }

static const Sound BANK[SC_COUNT][SOUND_VARIANTS] = {
  { SQ(HAP0), SQ(HAP1), SQ(HAP2), SQ(HAP3), SQ(HAP4) },
  { SQ(EXC0), SQ(EXC1), SQ(EXC2), SQ(EXC3), SQ(EXC4) },
  { SQ(LOV0), SQ(LOV1), SQ(LOV2), SQ(LOV3), SQ(LOV4) },
  { SQ(SAD0), SQ(SAD1), SQ(SAD2), SQ(SAD3), SQ(SAD4) },
  { SQ(ANG0), SQ(ANG1), SQ(ANG2), SQ(ANG3), SQ(ANG4) },
  { SQ(SUR0), SQ(SUR1), SQ(SUR2), SQ(SUR3), SQ(SUR4) },
  { SQ(CON0), SQ(CON1), SQ(CON2), SQ(CON3), SQ(CON4) },
  { SQ(SUS0), SQ(SUS1), SQ(SUS2), SQ(SUS3), SQ(SUS4) },
  { SQ(SLP0), SQ(SLP1), SQ(SLP2), SQ(SLP3), SQ(SLP4) },
  { SQ(SNR0), SQ(SNR1), SQ(SNR2), SQ(SNR3), SQ(SNR4) },
  { SQ(WAK0), SQ(WAK1), SQ(WAK2), SQ(WAK3), SQ(WAK4) },
  { SQ(DIZ0), SQ(DIZ1), SQ(DIZ2), SQ(DIZ3), SQ(DIZ4) },
  { SQ(HRT0), SQ(HRT1), SQ(HRT2), SQ(HRT3), SQ(HRT4) },
  { SQ(THK0), SQ(THK1), SQ(THK2), SQ(THK3), SQ(THK4) },
  { SQ(WNK0), SQ(WNK1), SQ(WNK2), SQ(WNK3), SQ(WNK4) },
  { SQ(LAF0), SQ(LAF1), SQ(LAF2), SQ(LAF3), SQ(LAF4) },
  { SQ(COL0), SQ(COL1), SQ(COL2), SQ(COL3), SQ(COL4) },
  { SQ(SCA0), SQ(SCA1), SQ(SCA2), SQ(SCA3), SQ(SCA4) },
  { SQ(CRY0), SQ(CRY1), SQ(CRY2), SQ(CRY3), SQ(CRY4) },
  { SQ(SHY0), SQ(SHY1), SQ(SHY2), SQ(SHY3), SQ(SHY4) },
  { SQ(BOR0), SQ(BOR1), SQ(BOR2), SQ(BOR3), SQ(BOR4) },
  { SQ(MIS0), SQ(MIS1), SQ(MIS2), SQ(MIS3), SQ(MIS4) },
  { SQ(CUR0), SQ(CUR1), SQ(CUR2), SQ(CUR3), SQ(CUR4) },
  { SQ(LIS0), SQ(LIS1), SQ(LIS2), SQ(LIS3), SQ(LIS4) },
};

static const Sound SINGLES[SND_COUNT] = {
  { nullptr, 0 },
  SQ(G_START), SQ(G_OVER),
  SQ(G_PHIT), SQ(G_PWALL), SQ(G_PSCORE),
  SQ(G_FLAP), SQ(G_FSCORE), SQ(G_FHIT),
  SQ(G_MJUMP), SQ(G_COIN), SQ(G_STOMP), SQ(G_BRICK),
  SQ(G_DJUMP), SQ(G_DPOINT), SQ(G_DDIE),
  SQ(B_PLUG), SQ(B_UNPLUG), SQ(B_FULL), SQ(B_LOW), SQ(B_CRIT), SQ(B_STYLE), SQ(B_BEEP),
  SQ(SONG_TWINKLE), SQ(SONG_ODE), SQ(SONG_BIRTHDAY), SQ(SONG_JINGLE), SQ(SONG_ELISE)
};

static const char* const SONG_NAMES[SONG_COUNT] = {
  "Twinkle Twinkle", "Ode to Joy", "Happy Birthday", "Jingle Bells", "Fur Elise"
};

// ---------------------------------------------------------------
// Engine
// ---------------------------------------------------------------
#define CODE_BANK_BASE 100                    // pendingCode: 1..99 = SoundId, 100+ = bank (cat * 5 + variant)

static const int SINE_N = 512;
static int16_t sineTab[SINE_N];
static uint32_t rngState = 0x1234ABCD;

static SemaphoreHandle_t busLock = nullptr;
static TaskHandle_t soundTaskHandle = nullptr;
static volatile int  pendingCode = -1;
static volatile bool abortFlag = false;
static volatile bool stopRequested = false;
static volatile bool playing = false;
static volatile bool enabled = SOUND_ENABLED_DEFAULT;
static volatile uint8_t masterVolume = SOUND_VOLUME;
static Preferences soundPrefs;
static volatile unsigned long lastAudioAt = 0;

static inline int16_t sineAt(uint32_t phase) { return sineTab[phase >> 23]; }   // 9 bits of a 32-bit phase

static inline int32_t noiseRaw() {
  rngState ^= rngState << 13; rngState ^= rngState >> 17; rngState ^= rngState << 5;   // xorshift32
  return (int32_t)(rngState >> 16) - 32768;
}

static const Sound* lookup(int code) {
  if (code >= CODE_BANK_BASE) {
    int k = code - CODE_BANK_BASE;
    int cat = k / SOUND_VARIANTS, var = k % SOUND_VARIANTS;
    if (cat < SC_COUNT) return &BANK[cat][var];
    return nullptr;
  }
  if (code > SND_NONE && code < SND_COUNT) return &SINGLES[code];
  return nullptr;
}

static void renderSegment(const Seg& s) {
  const uint32_t SR = SOUND_SAMPLE_RATE;
  const uint32_t total = (uint32_t)s.ms * SR / 1000UL;
  const float master = (float)masterVolume / 100.0f * (float)s.vol / 100.0f * 0.95f;
  const uint32_t att = SR / 160, rel = SR / 100;           // 6 ms attack, 10 ms release (no clicks)

  static int16_t buf[256];
  uint32_t phase = 0, vibPh = 0, tremPh = 0, i = 0;
  const uint32_t vibInc  = s.vibHz  ? (uint32_t)((float)s.vibHz  * 4294967296.0f / SR) : 0;
  const uint32_t tremInc = s.tremHz ? (uint32_t)((float)s.tremHz * 4294967296.0f / SR) : 0;
  int32_t lp = 0;                                          // noise low-pass state

  while (i < total) {
    if (abortFlag) return;
    uint32_t n = total - i; if (n > 256) n = 256;
    int32_t peak = 0;
    for (uint32_t k = 0; k < n; k++, i++) {
      int32_t v = 0;
      if (s.f0 != 0) {
        float u = (float)i / (float)total;
        float f = (float)s.f0 + ((float)s.f1 - (float)s.f0) * u;
        if (vibInc) { f *= 1.0f + (float)s.vibPct * 0.01f * ((float)sineAt(vibPh) / 32767.0f); vibPh += vibInc; }
        phase += (uint32_t)(f * (4294967296.0f / (float)SR));

        switch (s.wave) {
          case W_SINE:   v = sineAt(phase); break;
          case W_TRI: {  int32_t p = (int32_t)(phase >> 16);
                         v = (p < 32768) ? (p * 2 - 32768) : (32767 - (p - 32768) * 2); break; }
          case W_SQUARE: v = (phase & 0x80000000u) ? -14500 : 14500; break;
          case W_SAW:    v = ((int32_t)(phase >> 16) - 32768) * 6 / 10; break;
          case W_NOISE:  lp += (noiseRaw() - lp) / 5; v = lp * 2; break;
        }
        float env = 1.0f;
        if (i < att) env = (float)i / (float)att;
        if (total - i < rel) env = fminf(env, (float)(total - i) / (float)rel);
        float g = master * env;
        if (tremInc) { g *= 0.55f + 0.45f * ((float)sineAt(tremPh) / 32767.0f); tremPh += tremInc; }
        v = (int32_t)((float)v * g);
        if (v > 32767) v = 32767; else if (v < -32768) v = -32768;
      }
      buf[k] = (int16_t)v;
      int32_t av = v < 0 ? -v : v; if (av > peak) peak = av;
    }
    facesSetAudioLevel((float)peak / 14000.0f);            // the mouth follows the song / the sound
    audioTxWrite(buf, n);
  }
}

static void writeSilence(uint32_t ms) {
  static int16_t z[256];
  uint32_t left = (uint32_t)SOUND_SAMPLE_RATE * ms / 1000UL;
  while (left) { uint32_t n = left > 256 ? 256 : left; audioTxWrite(z, n); left -= n; }
}

static void playOne(int code) {
  const Sound* snd = lookup(code);
  if (!snd) return;
  for (uint16_t k = 0; k < snd->n && !abortFlag; k++) {
    if (snd->segs[k].f0 == 0) {                            // rests are cut into small pieces so an abort is quick
      uint32_t left = snd->segs[k].ms;
      while (left && !abortFlag) { uint32_t c = left > 40 ? 40 : left; writeSilence(c); left -= c; }
    } else renderSegment(snd->segs[k]);
  }
}

static void soundTask(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    if (pendingCode < 0) continue;
    if (!enabled || !audioBusLock(0)) { pendingCode = -1; continue; }    // mic / TTS is using the speaker: skip

    playing = true;
    stopRequested = false;
    if (!audioTxBegin(SOUND_SAMPLE_RATE)) {                // v14: the speaker driver would not start - say so instead of failing silently
      static bool told = false;
      if (!told) { told = true; Serial.println("[SOUND] speaker I2S driver failed to start - no sound effects (see [AUDIO] error above)."); }
      pendingCode = -1; playing = false; audioBusUnlock();
      continue;
    }
    writeSilence(20);

    // Keep the speaker open for a short while after a sound, so quick follow-up sounds (game effects)
    // start with no delay.
    unsigned long idleSince = millis();
    for (;;) {
      if (pendingCode >= 0 && enabled) {
        int code = pendingCode;
        pendingCode = -1;
        abortFlag = false;
        playOne(code);
        lastAudioAt = millis();
        idleSince = millis();
        continue;
      }
      if (!enabled || stopRequested || millis() - idleSince > 350UL) break;
      writeSilence(10);
    }
    writeSilence(40);
    vTaskDelay(pdMS_TO_TICKS(60));                         // let the DMA buffers drain before shutting I2S down
    audioTxEnd();
    playing = false;
    lastAudioAt = millis();
    audioBusUnlock();
  }
}

// ---------------------------------------------------------------
// Public API
// ---------------------------------------------------------------
void soundsInit() {
  soundPrefs.begin("mac-audio", false);
  // Keep any previously saved higher volume (for example 90%) from overriding
  // the new low-power 30% setting after a firmware update.
  masterVolume = (uint8_t)constrain(soundPrefs.getUChar("volume", SOUND_VOLUME), 0, SOUND_VOLUME);
  soundPrefs.putUChar("volume", masterVolume);
  for (int i = 0; i < SINE_N; i++) sineTab[i] = (int16_t)(32767.0f * sinf(6.2831853f * (float)i / (float)SINE_N));
  if (!busLock) { busLock = xSemaphoreCreateBinary(); if (busLock) xSemaphoreGive(busLock); }
  if (!soundTaskHandle) xTaskCreate(soundTask, "sound", 6144, NULL, 2, &soundTaskHandle);
}

bool audioBusLock(uint32_t waitMs) {
  if (!busLock) return true;
  return xSemaphoreTake(busLock, pdMS_TO_TICKS(waitMs)) == pdTRUE;
}
void audioBusUnlock() { if (busLock) xSemaphoreGive(busLock); lastAudioAt = millis(); }

void audioNoteActivity() { lastAudioAt = millis(); }
unsigned long audioQuietForMs() { return (playing) ? 0UL : (millis() - lastAudioAt); }

static void request(int code) {
  if (!enabled || !soundTaskHandle || code < 0) return;
  stopRequested = false;
  abortFlag = true;                                        // cut off the previous sound; the new one starts right away
  pendingCode = code;
  xTaskNotifyGive(soundTaskHandle);
}

void soundPlay(SoundId id) {
  if (id == SND_NONE || id >= SND_COUNT) return;
  request((int)id);
}

void soundPlayCat(SoundCat cat, uint8_t variant) {
  if (cat >= SC_COUNT) return;
  request(CODE_BANK_BASE + (int)cat * SOUND_VARIANTS + (int)(variant % SOUND_VARIANTS));
}

void soundSnore(uint8_t variant) { soundPlayCat(SC_SNORE, variant); }

void soundSong(uint8_t song) { if (song < SONG_COUNT) soundPlay((SoundId)(SND_SONG_0 + song)); }

uint32_t soundSongMs(uint8_t song) {
  if (song >= SONG_COUNT) return 0;
  const Sound& s = SINGLES[SND_SONG_0 + song];
  uint32_t ms = 0;
  for (uint16_t i = 0; i < s.n; i++) ms += s.segs[i].ms;
  return ms;
}

const char* soundSongName(uint8_t song) { return song < SONG_COUNT ? SONG_NAMES[song] : "?"; }

void soundStop() {
  pendingCode = -1;
  abortFlag = true;
  stopRequested = true;
}

void soundsSetEnabled(bool on) { enabled = on; if (!on) soundStop(); }
bool soundsEnabled() { return enabled; }
bool soundsBusy() { return playing; }

void soundForFace(FaceState f, uint8_t v) {
  switch (f) {
    case FACE_HAPPY:        soundPlayCat(SC_HAPPY, v); break;
    case FACE_EXCITED:      soundPlayCat(SC_EXCITED, v); break;
    case FACE_LOVE:         soundPlayCat(SC_LOVE, v); break;
    case FACE_SAD:          soundPlayCat(SC_SAD, v); break;
    case FACE_ANGRY:        soundPlayCat(SC_ANGRY, v); break;
    case FACE_SURPRISED:    soundPlayCat(SC_SURPRISED, v); break;
    case FACE_CONFUSED:     soundPlayCat(SC_CONFUSED, v); break;
    case FACE_SUSPICIOUS:   soundPlayCat(SC_SUSPICIOUS, v); break;
    case FACE_SLEEPY:       soundPlayCat(SC_SLEEPY, v); break;
    case FACE_WAKEUP:       soundPlayCat(SC_WAKEUP, v); break;
    case FACE_DIZZY:        soundPlayCat(SC_DIZZY, v); break;
    case FACE_HURT:         soundPlayCat(SC_HURT, v); break;
    case FACE_THINKING:     soundPlayCat(SC_THINK, v); break;
    case FACE_LISTENING:    soundPlayCat(SC_LISTEN, v); break;
    case FACE_WINK:         soundPlayCat(SC_WINK, v); break;
    case FACE_LAUGHING:     soundPlayCat(SC_LAUGH, v); break;
    case FACE_COOL:         soundPlayCat(SC_COOL, v); break;
    case FACE_SCARED:       soundPlayCat(SC_SCARED, v); break;
    case FACE_CRYING:       soundPlayCat(SC_CRY, v); break;
    case FACE_SHY:          soundPlayCat(SC_SHY, v); break;
    case FACE_BORED:        soundPlayCat(SC_BORED, v); break;
    case FACE_MISCHIEVOUS:  soundPlayCat(SC_MISCHIEF, v); break;
    case FACE_CURIOUS:      soundPlayCat(SC_CURIOUS, v); break;
    case FACE_SINGING:      soundSong(v); break;
    case FACE_GAME:         soundPlay(SND_GAME_START); break;
    default: break;          // idle / talking / sleeping: silent here (snoring is timed in faces.cpp)
  }
}

uint8_t soundMasterVolume() { return masterVolume; }
void soundSetMasterVolume(uint8_t volume) {
  if (volume > SOUND_VOLUME) volume = SOUND_VOLUME;
  masterVolume = volume;
  soundPrefs.putUChar("volume", volume);
  Serial.printf("[VOLUME] Master volume set to %u%% and saved.\n", (unsigned)volume);
}
