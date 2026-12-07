#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Preferences.h>
#include <ESPidiHub.h>

// Имя и версия для ESPidi HUB. Смена версии = новая сборка для сайта (workflow, espidi.json).
ESPIDI_FIRMWARE("redsea", "RED SEA", "1.2", "Daniil Vlasenko");
#include "cover.h"  // из cover.png: python3 <ESPidi-HUB>/tools/espidi_hub.py repo . --sync-cover

// ============================================================
// 1. КОНФИГУРАЦИЯ
// ============================================================
namespace Pins {
  constexpr uint8_t PLAY   = 1;
  constexpr uint8_t TAP    = 2;
  constexpr uint8_t PAGE   = 3;
  constexpr uint8_t ENC_SW = 4;
  constexpr uint8_t ENC_A  = 5;
  constexpr uint8_t ENC_B  = 6;
  constexpr uint8_t MIDI_RX = 7;
  constexpr uint8_t MIDI_TX = 10;
  constexpr uint8_t SDA    = 8;
  constexpr uint8_t SCL    = 9;
  constexpr uint32_t MIDI_BAUD = 31250;
}

namespace Display {
  constexpr uint8_t W = 128;
  uint8_t H = 32;
  constexpr uint8_t COL_W = 31;
  uint8_t METER_Y = 12;
  uint8_t METER_H = 20;
}

// Экран с передачей кадра по I²C в отдельной задаче. Отрисовка идёт как раньше, в буфер
// Adafruit_SSD1306; flush() вместо display() копирует готовый кадр (512 байт) и сразу
// возвращается, а задача отправляет его по I²C (~12,7 мс). Пока она ждёт шину, процессор
// свободен для loop() — такты и MIDI-вход не стоят на время передачи. Если следующий кадр
// готов раньше, чем ушёл текущий, отправляется самый свежий; кадр, совпадающий с уже
// отправленным, не передаётся вовсе.
class RedSeaDisplay : public Adafruit_SSD1306 {
public:
  using Adafruit_SSD1306::Adafruit_SSD1306;

  void startSender() {
    xTaskCreate(senderTask, "oled", 3072, this, 2, &task);  // выше loop() (приоритет 1)
  }

  void flush() {
    if (!task) { display(); return; }  // до запуска задачи (setup) — как раньше
    portENTER_CRITICAL(&mux);
    memcpy(pending, getBuffer(), frameBytes);
    hasPending = true;
    portEXIT_CRITICAL(&mux);
    xTaskNotifyGive(task);
  }

  // Дождаться, пока все отданные кадры уйдут (для прямой работы с шиной в обход задачи).
  void waitIdle() {
    while (task && (hasPending || sendingNow)) vTaskDelay(1);
  }

private:
  static constexpr uint16_t MAX_BYTES = Display::W * 64 / 8;
  const uint16_t frameBytes = Display::W * Display::H / 8;
  uint8_t pending[MAX_BYTES];
  uint8_t sending[MAX_BYTES];
  uint8_t lastSent[MAX_BYTES];
  volatile bool hasPending = false;
  volatile bool sendingNow = false;
  bool hasLastSent = false;
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  TaskHandle_t task = nullptr;

  static void senderTask(void* arg) {
    RedSeaDisplay* d = static_cast<RedSeaDisplay*>(arg);
    for (;;) {
      ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
      for (;;) {
        portENTER_CRITICAL(&d->mux);
        if (!d->hasPending) { portEXIT_CRITICAL(&d->mux); break; }
        memcpy(d->sending, d->pending, d->frameBytes);
        d->hasPending = false;
        d->sendingNow = true;
        portEXIT_CRITICAL(&d->mux);
        if (!d->hasLastSent || memcmp(d->sending, d->lastSent, d->frameBytes) != 0) {
          d->sendFrame(d->sending);
          memcpy(d->lastSent, d->sending, d->frameBytes);
          d->hasLastSent = true;
        }
        d->sendingNow = false;
      }
    }
  }

  // То же, что Adafruit_SSD1306::display() для I²C, но из переданного буфера.
  void sendFrame(const uint8_t* buf) {
    const uint8_t addressing[] = {SSD1306_PAGEADDR, 0, uint8_t(Display::H / 8 - 1), SSD1306_COLUMNADDR};
    const uint16_t chunk = min(256, I2C_BUFFER_LENGTH);
    wire->setClock(wireClk);
    ssd1306_commandList(addressing, sizeof(addressing));
    ssd1306_command1(0);
    ssd1306_command1(Display::W - 1);
    wire->beginTransmission(i2caddr);
    wire->write((uint8_t)0x40);
    uint16_t bytesOut = 1;
    for (uint16_t i = 0; i < frameBytes; i++) {
      if (bytesOut >= chunk) {
        wire->endTransmission();
        wire->beginTransmission(i2caddr);
        wire->write((uint8_t)0x40);
        bytesOut = 1;
      }
      wire->write(buf[i]);
      bytesOut++;
    }
    wire->endTransmission();
    wire->setClock(restoreClk);
  }
};

RedSeaDisplay* oled;
HardwareSerial midi(1);

// ------------------------------------------------------------
// Отправка MIDI: очередь вместо прямой записи в UART.
// Байт на 31250 бод уходит 0,32 мс; пачка CC или нот занимает миллисекунды, и
// midi.write() при заполненном FIFO ждал бы. Поэтому сообщения встают в очередь, а
// midiPump() (задача движка, раз в 0,5 мс) докладывает их в аппаратный FIFO понемногу.
// Реалтайм (Clock, Start, Stop) идёт отдельной очередью вне общей и уходит следующим же
// байтом — Clock не ждёт пачку CC; по спецификации MIDI его можно вставлять даже внутрь
// другого сообщения.
// ------------------------------------------------------------
#include <hal/uart_ll.h>

namespace MidiOut {
  constexpr uint16_t RT_SIZE = 64;      // степени двойки
  constexpr uint16_t TX_SIZE = 1024;
  constexpr uint32_t FIFO_KEEP = 3;     // байт в FIFO UART: ~1 мс, Clock ждёт не дольше
  uint8_t rt[RT_SIZE], tx[TX_SIZE];
  volatile uint16_t rtHead = 0, rtTail = 0, txHead = 0, txTail = 0;
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
}

void midiPump() {
  using namespace MidiOut;
  portENTER_CRITICAL(&mux);
  uart_dev_t* hw = UART_LL_GET_HW(1);
  uint32_t inFifo = UART_LL_FIFO_DEF_LEN - uart_ll_get_txfifo_len(hw);
  while (inFifo < FIFO_KEEP) {
    uint8_t b;
    if (rtTail != rtHead) { b = rt[rtTail]; rtTail = (rtTail + 1) & (RT_SIZE - 1); }
    else if (txTail != txHead) { b = tx[txTail]; txTail = (txTail + 1) & (TX_SIZE - 1); }
    else break;
    uart_ll_write_txfifo(hw, &b, 1);
    inFifo++;
  }
  portEXIT_CRITICAL(&mux);
}

void midiRealtime(uint8_t b) {
  using namespace MidiOut;
  portENTER_CRITICAL(&mux);
  uint16_t next = (rtHead + 1) & (RT_SIZE - 1);
  if (next != rtTail) { rt[rtHead] = b; rtHead = next; }
  portEXIT_CRITICAL(&mux);
  midiPump();  // обычно уходит сразу
}

// Сообщение целиком — одной операцией, чтобы сообщения из задачи движка и из loop()
// не перемешались по байтам.
void midiMessage(uint8_t s, uint8_t d1, uint8_t d2) {
  using namespace MidiOut;
  for (;;) {
    portENTER_CRITICAL(&mux);
    uint16_t freeBytes = (txTail - txHead - 1) & (TX_SIZE - 1);
    if (freeBytes >= 3) {
      tx[txHead] = s; txHead = (txHead + 1) & (TX_SIZE - 1);
      tx[txHead] = d1; txHead = (txHead + 1) & (TX_SIZE - 1);
      tx[txHead] = d2; txHead = (txHead + 1) & (TX_SIZE - 1);
    }
    portEXIT_CRITICAL(&mux);
    if (freeBytes >= 3) break;
    midiPump();               // очередь полна (~340 сообщений) — ждём, пока UART освободит место
    delayMicroseconds(100);
  }
  midiPump();
}

// Задача движка (см. «Движок» ниже) и loop() делят состояние. Всё, что меняет его из loop()
// (кнопки, энкодер, сбросы, сохранение), выполняется под этой блокировкой. Отрисовка только
// читает состояние и идёт без неё — иначе такты снова ждали бы кадр.
SemaphoreHandle_t engineMutex = nullptr;
inline void engineLock()   { if (engineMutex) xSemaphoreTakeRecursive(engineMutex, portMAX_DELAY); }
inline void engineUnlock() { if (engineMutex) xSemaphoreGiveRecursive(engineMutex); }
Preferences storage;

// ============================================================
// 2. ТИПЫ И КОНСТАНТЫ
// ============================================================
enum class WeatherMode : uint8_t { FOG, SUN, RAIN, SNOW, TWST };
constexpr uint8_t NUM_WEATHERS = 5;
const char* weatherNames[NUM_WEATHERS] = {"FOG", "SUN", "RAIN", "SNOW", "TWST"};
enum class Page : uint8_t { MAIN, CC, STORM, SEQUENCER };
enum class BypassMode : uint8_t { OFF, BYPASS, FREEZE };
enum class SeqDest : uint8_t { WAV, AMT, WTH };

constexpr uint8_t NUM_PARAMS = 4;
constexpr uint8_t SEQUENCER_STEPS = 16;

const uint8_t waveIntervals[5] = {6, 12, 24, 48, 96};
const char* waveIntervalNames[5] = {"1/16", "1/8", "1/4", "1/2", "1"};
const uint8_t retrigIntervals[5] = {24, 12, 6, 3, 1};
const char* retrigNames[5] = {"1/4", "1/8", "1/16", "1/32", "1/64"};
const uint8_t scaleMultipliers[4] = {1, 2, 4, 8};
const char* scaleNames[4] = {"1", "1/2", "1/4", "1/8"};

// Шкала Freeze Roll: 1/4 … 1/128. Интервал — в четвертях такта MIDI Clock (24 такта на
// четверть): у 1/64 и 1/128 он дробный в тактах (1,5 и 0,75), в четвертях — целый.
constexpr uint8_t ROLL_STEPS = 6;
const uint16_t rollQ[ROLL_STEPS] = {96, 48, 24, 12, 6, 3};
const char* rollNames[ROLL_STEPS] = {"1/4", "1/8", "1/16", "1/32", "1/64", "1/128"};
const char* rollLabels[ROLL_STEPS] = {"4", "8", "16", "32", "64", "128"};

// TWST. SCAT — окно, в которое падают осколки: всегда 16 позиций (у 1/8 — 8), но не
// мельче 1/64. Позиция — в четвертях такта, как у ролла.
constexpr uint8_t TWST_SCATS = 5;
const uint8_t twstSlotQ[TWST_SCATS] = {6, 6, 12, 24, 48};
const uint8_t twstSlots[TWST_SCATS] = {8, 16, 16, 16, 16};
const char* twstScatNames[TWST_SCATS] = {"1/8", "1/4", "1/2", "1", "2"};
// RADS — куда по высоте разлетаются осколки: та же нота, ±октава, квинты и октавы,
// ±2 октавы, любой полутон в пределах октавы.
constexpr uint8_t TWST_RADS = 5;
const char* twstRadsNames[TWST_RADS] = {"0", "OCT", "5+8", "2OCT", "CHR"};
constexpr uint8_t TWST_MAX_DEBR = 8;

const char* seqDestNames[3] = {"WAV", "AMT", "WTH"};

// Порядок ОТОБРАЖЕНИЯ колонок на шаге секвенсора: NOTE, DST, CC, RTRG
// (визуально DST и CC поменяны местами относительно порядка данных).
// SEQ_COL_ORDER[визуальная позиция] = индекс данных (0=NOTE, 1=CC,
// 2=DST/WAV, 3=RTRG) — этот индекс данных остаётся неизменным везде,
// где завязана логика (triggerSequencerStep, onClockTick, handleEncoder,
// переключение active[] по двойному клику) — меняется только то, в
// какой позиции на экране рисуется каждая колонка.
const uint8_t SEQ_COL_ORDER[4] = {0, 2, 1, 3};

// ============================================================
// 3. СТРУКТУРЫ ДАННЫХ
// ============================================================
// Канал 0 — NO: параметр никуда не отправляет ни CC, ни ноты.
constexpr uint8_t CH_NONE = 0;

struct Param {
  uint8_t cc;
  uint8_t value;
  uint8_t min;
  uint8_t max;
  uint8_t baseValue;
  uint8_t ch;       // 0 = NO, 1..16
  bool seqTrig;     // ноты секвенсора (и ARP у SUN) уходят и на канал этого параметра
};

struct SequencerStep {
  bool active[4];
  uint8_t note;
  uint8_t cc;
  uint8_t wavesIndex;
  uint8_t retrigIndex;
};

struct State {
  // MAIN
  Param params[NUM_PARAMS] = {
    {00, 00, 0, 127, 00, 1, true}, {00, 00, 0, 127, 00, 1, true},
    {00, 00, 0, 127, 00, 1, true}, {00, 00, 0, 127, 00, 1, true}
  };
  bool frozen[NUM_PARAMS] = {false};
  bool frozenActive = false;
  // Бэкап заморозки на время глобального BypassMode::FREEZE — теперь
  // покрывает все 8 целей заморозки (P1-4 + AMT/WAV/WTH/ARM, та же
  // индексация, что и у SNOW-заморозки), а не только P1-4.
  bool frozenBackup[8];

  // STORM
  WeatherMode weatherMode = WeatherMode::SUN;
  uint8_t chaos = 00;
  uint8_t waveIntervalIndex = 2;
  bool randomizerEnabled = true;

  // ----- ПАРАМЕТРЫ ДЛЯ SUN -----
  uint8_t sunRflct = 0;   // 0..4, количество отражений
  // Бывший DSPRS (дисперсия) — теперь арпеджиатор нот для RFLCT:
  // 0=OFF, 1=Same, 2=5th, 3=Oct, 4=2Oct. См. sunArpSemitones[].
  uint8_t sunArp = 0;
  int8_t sunDflct = 00;   // 0..127, доп. шанс взвести RFLCT даже без выхода за CLAMP
  int8_t sunBias = 0;     // -63..64, смещение вверх/вниз

  // Состояние арпеджио RFLCT — взводится при аресте серии отражений,
  // ТОЛЬКО если нота секвенсора реально прозвучала на том же тике
  // (см. lastNoteOnTick ниже). По одному "заряду" на параметр (P1-4).
  bool sunArpActive[NUM_PARAMS] = {false};
  uint8_t sunArpBaseNote[NUM_PARAMS] = {0};
  uint8_t sunArpLastNote[NUM_PARAMS] = {0};
  // Звучащая нота арпеджио и канал, на котором она ушла: Note Off идёт туда же, даже если
  // канал параметра успели поменять. В GATE нота гаснет сама в sunArpOffAt (micros).
  bool sunArpSounding[NUM_PARAMS] = {false};
  uint8_t sunArpCh[NUM_PARAMS] = {0};
  bool sunArpGatePending[NUM_PARAMS] = {false};
  uint32_t sunArpOffAt[NUM_PARAMS] = {0};
  // Тик, на котором секвенсор реально отправил Note On (обычный шаг
  // ИЛИ внутришаговый ретриггер) — используется для проверки строгого
  // совпадения по тику при аресте серии RFLCT.
  uint32_t lastNoteOnTick = 0;

  // ----- ПАРАМЕТРЫ ДЛЯ RAIN -----
  uint8_t rainDrip = 0;      // 0..127, разброс тайминга капли от клока на каждый параметр
  uint8_t rainWet = 114;     // 0..127, сила стягивания к базовому значению (было зашито 9/10 ≈ 114)
  uint8_t rainSplsh = 0;     // 0..127, шанс капли задеть соседний параметр
  bool rainThunder = false; // вкл/выкл случайные разряды-молнии

  // DRIP: у каждого параметра свой независимый тик следующей капли —
  // при DRIP=0 все четыре бьют строго по клоку синхронно, чем больше
  // DRIP, тем сильнее каждый "расстраивается" от общего интервала.
  uint32_t rainNextTick[NUM_PARAMS] = {0};
  // Вспышка-индикатор удара молнии (для drawRain()).
  bool rainStrikeActive = false;
  uint32_t rainStrikeTime = 0;

  // Состояние серии повторов RFLCT — по одному "заряду" на параметр.
  // sunReflectLevel: 0 = серия неактивна; 1..sunRflct = номер
  // ожидаемого повтора (интервал до него = Waves >> level, т.е.
  // 1/2, 1/4, 1/8, 1/16 текущего Waves — каждый следующий вдвое
  // быстрее предыдущего). Взводится в mutateParam(), когда параметр
  // упирается в свой CLAMP; отрабатывается по реальным тикам клока
  // в processSunReflects().
  uint8_t sunReflectLevel[NUM_PARAMS] = {0};
  uint32_t sunReflectNextTick[NUM_PARAMS] = {0};

  // ----- ПАРАМЕТРЫ ДЛЯ SNOW -----
  uint8_t snowFlake = 8;      // 3..12, число шагов евклидового секвенсора
  uint8_t snowRotation = 0;   // 0..11, поворот паттерна (по модулю snowFlake)
  uint8_t snowFrz = 0;        // 0..127, шанс заморозки/разморозки цели на "хит"
  int8_t snowTime = 0;        // -63..64, длительность заморозки (см. snowFreezeDuration)

  uint8_t snowStepIndex = 0;      // текущая позиция в паттерне (0..snowFlake-1)
  uint32_t snowLastStepTick = 0;  // тик последнего продвижения шага

  // Индикация "хита" евклидового секвенсора — короткая вспышка
  // снежинки за баром WEATHER на странице STORM (только в SNOW).
  bool snowPulseActive = false;
  uint32_t snowPulseTime = 0;

  // AMT/WAV/WEATHER/ARM не имеют штатного per-параметр freeze-флага
  // (frozen[] покрывает только P1-4) — заводим отдельные флаги под
  // остальные цели заморозки SNOW.
  bool frozenAmt = false;
  bool frozenWav = false;
  bool frozenWth = false;
  bool frozenArm = false;

  // Автоматическая разморозка целей, замороженных именно SNOW (FRZ),
  // по достижении заданного тика. Индексация целей: 0-3 = P1-4,
  // 4=AMT, 5=WAV, 6=WTH, 7=ARM.
  bool snowFreezeActive[8] = {false};
  uint32_t snowFreezeUntilTick[8] = {0};

  // ----- ПАРАМЕТРЫ ДЛЯ TWST -----
  // Каждая входящая нота звучит сразу и разлетается облаком копий (осколков): DEBR штук,
  // в случайные позиции окна SCAT, на случайную высоту из набора RADS. Каждый удар
  // (сама нота и осколки) задевает по кругу один из P1–P4: тот отскакивает от базы на
  // величину до GUST × AMT и за время WAV возвращается обратно.
  uint8_t twstDebr = 0;   // 0..8
  uint8_t twstRads = 0;   // 0..4, см. twstRadsNames
  uint8_t twstScat = 0;   // 0..4, см. twstScatNames
  uint8_t twstGust = 0;   // 0..127
  uint8_t twstGustNext = 0;                    // следующий P по кругу
  bool twstGustActive[NUM_PARAMS] = {false};   // P возвращается к базе
  uint8_t twstGustFrom[NUM_PARAMS] = {0};      // куда отскочил
  uint32_t twstGustAt[NUM_PARAMS] = {0};       // когда (micros)
  uint32_t twstRng = 0x2545F491;               // свой генератор: во FREEZE узор повторяется
  bool twstFrozenSeedValid = false;
  uint32_t twstFrozenSeed = 0;
  uint32_t twstHitTime = 0;                    // millis() последнего удара — для анимации
  bool twstWasOn = false;

  // LFO (для FOG)
  uint8_t lfoType = 0;
  int8_t lfoShape = 0;
  int8_t lfoPhase = 0;
  uint8_t lfoGlide = 0;
  float lfoPhaseAccum = 0.0f;
  float lfoCurrentValue = 0.0f;
  float lfoTargetValue = 0.0f;

  // SEQUENCER
  SequencerStep steps[SEQUENCER_STEPS];
  uint8_t sequencerSteps = 16;
  uint8_t sequencerScaleIndex = 0;
  uint8_t sequencerCC = 00;
  uint16_t sequencerBPM = 120;  // 1..300 — в uint8_t не помещается
  // Свинг 50..75 %: каждый второй шаг сдвигается позже на (свинг − 50) × 2 % длины шага
  // (75 % — на полшага). Чётность берётся от счётчика шагов с запуска, а не от номера шага,
  // чтобы на нечётной длине паттерна два качнутых шага не встали подряд.
  uint8_t sequencerSwing = 50;
  uint32_t seqStepCount = 0;
  bool swingPending = false;   // качнутый шаг ждёт своего момента (micros)
  uint8_t swingStep = 0;
  uint32_t swingAt = 0;
  uint32_t swingHitUs = 0;
  uint8_t sequencerCursor = 0;
  uint8_t sequencerPlayhead = 0;
  // Шаг, который реально триггерится/подсвечивается на этом тике.
  // Вне FREEZE всегда равен sequencerPlayhead. Во FREEZE равен
  // sequencerCursor — при этом sequencerPlayhead всё равно
  // продолжает молча продвигаться по кругу (см. onClockTick), чтобы
  // после выхода из FREEZE секвенсор оказался ровно там, где был бы,
  // если бы режим вообще не включался, а не "перезапускался".
  uint8_t sequencerDisplayStep = 0;
  uint32_t sequencerLastStepTick = 0;
  // Такт, на котором прозвучал первый шаг после запуска: от него отсчитывается сетка
  // Freeze Roll, чтобы удары ложились на доли относительно секвенсора.
  uint32_t seqOriginTick = 0;
  bool sequencerRunning = false;
  // Запуск: первый шаг (шаг 1, плейхед 0) звучит на ближайшем такте, а при запуске двойным
  // TAP под внешний Clock — на ближайшей доле (см. onClockTick).
  bool sequencerStartPending = false;
  bool sequencerStartOnBeat = false;
  // Нота секвенсора, которая сейчас звучит (-1 — нет): Note Off ей уходит перед следующей
  // нотой, по Stop, при входе в BYPASS, а в GATE — сама в seqGateOffAt (micros).
  // seqSoundingMask — каналы, на которые ушёл её Note On (бит ch-1).
  int16_t seqSoundingNote = -1;
  uint16_t seqSoundingMask = 0;
  bool seqGatePending = false;
  uint32_t seqGateOffAt = 0;
  // millis() последнего принятого 0xF8 — внешний Clock «жив», даже если не было Start.
  uint32_t extClockLastMs = 0;

  // Retrigger
  bool retriggerActive[4] = {false};
  bool lastActive[4] = {false};
  uint32_t retrigLastTickGlobal = 0;
  uint8_t lastNote = 72;
  uint8_t lastCC = 20;
  uint8_t lastWavesIndex = 2;
  uint32_t triggerTime[4] = {0};
  uint32_t retriggerTime[4] = {0};
  bool stepFlashActive = false;
  uint32_t stepFlashTime = 0;

  // MIDI
  volatile uint32_t midiTicks = 0;
  uint32_t lastTickMicros = 0;  // micros() последнего такта — для позиции внутри такта
  volatile uint32_t beatCounter = 0;
  volatile uint32_t barCounter = 0;
  volatile bool midiRunning = false;
  volatile uint32_t lastClockMicros = 0;
  volatile uint32_t clockAccumulator = 0;
  volatile uint8_t clockCount = 0;
  volatile float bpmSmooth = 0.0f;
  volatile float bpm = 0.0f;

  // ----- ГЛОБАЛЬНЫЕ НАСТРОЙКИ -----
  // LEN: false — LEG (нота звучит до следующей), true — GATE (гаснет на середине
  // интервала до следующего удара).
  bool gateMode = false;
  BypassMode bypassMode = BypassMode::OFF;
  // OFF — не выбираемый режим, это просто "выключено". Пользователь
  // выбирает между BYPASS и FREEZE на подстранице CC.
  BypassMode selectedBypassMode = BypassMode::FREEZE;
  SeqDest seqDest = SeqDest::WAV;
  bool gfxEnabled = true;

  bool bypassTransition = false;
  uint32_t transitionStart = 0;
  bool transitionDirection = false;

  // UI
  Page currentPage = Page::MAIN;
  uint8_t selectedParam = 0;
  uint8_t subPageMain = 0;
  uint8_t subPageCC = 0;
  uint8_t subPageSequencer = 0;
  uint8_t subPageStorm = 0;

  // Анимация
  bool animationPaused = false;
  uint32_t animationPauseTime = 0;
  uint32_t animationTimeOffset = 0;
  uint32_t frozenAnimTime = 0;
  uint32_t iceEffectTime = 0;

  bool displayDirty = true;

  // Сохранение
  bool needSaveMinMax = false;
  bool needSaveCC = false;
  bool needSaveStorm = false;
  bool needSaveGlobal = false;
  uint32_t lastSaveTime = 0;

  // Долгие нажатия
  uint32_t encLongPressStart = 0;
  bool encLongPressActive = false;
  bool encLongPressFrameVisible = false;
  uint32_t encLongPressLastBlink = 0;
  bool encLongPressTriggered = false;

  uint32_t tapPageLongPressStart = 0;
  bool tapPageLongPressActive = false;
  bool tapPageLongPressTriggered = false;
  bool tapPageLongPressFrameVisible = false;
  uint32_t tapPageLongPressLastBlink = 0;

  // TAP+PLAY 3с на странице SEQUENCER (подстраница шагов) — то же
  // самое randomizeSequencerAll(), что и у TAP+PAGE, просто другая
  // пара кнопок.
  uint32_t tapPlayLongPressStart = 0;
  bool tapPlayLongPressActive = false;
  bool tapPlayLongPressTriggered = false;
  bool tapPlayLongPressFrameVisible = false;
  uint32_t tapPlayLongPressLastBlink = 0;

  // ----- FREEZE ROLL -----
  // Пока PLAY зажат и включён FREEZE, поворот энкодера запускает ролл: шаг под курсором
  // повторяется по шкале rollQ вместо обычного повтора с длиной шага. Гаснет через 2 с без
  // вращения, при отпускании PLAY и при выходе из FREEZE; ничего не сохраняется.
  bool rollActive = false;
  uint8_t rollIndex = 2;
  uint32_t rollLastTurnMs = 0;
  bool rollUsedThisHold = false;   // за это удержание PLAY крутили ролл — не рандомизировать
  uint16_t rollQLast = 0;          // интервал, по которому отсчитан rollLastSlot
  uint32_t rollLastSlot = 0;
  // Kill: пока во время ролла зажат энкодер, удары молчат, а сетка идёт дальше.
  // rollKillMask — какие из последних 64 ударов прошли заглушёнными (бит 0 — текущий);
  // по нему окно рисует «дыру» в огибающих.
  bool rollKill = false;
  uint64_t rollKillMask = 0;

  // Кнопки
  bool playWasPressed = false;
  uint32_t playPressTime = 0;
  uint32_t encSWLastPress = 0;
  bool encSWDoubleClicked = false;
  // Тройной клик ENC_SW — независимый от double-click счётчик (тот
  // сбрасывает свою метку времени при срабатывании, что мешало бы
  // отследить третий клик). Считает подряд идущие нажатия в пределах
  // DOUBLE_CLICK_TIME друг от друга.
  uint8_t encSWTripleCount = 0;
  uint32_t encSWTripleWindowStart = 0;
  uint32_t lastTapReleaseTime = 0;
  bool tapDoubleClicked = false;

  // ----- MIDI LEARN -----
  // Тройной клик ENC_SW включает ожидание: следующее входящее
  // CC-сообщение (с любого канала) переназначает CC-номер, а параметру
  // P1-4 — ещё и канал. Работает на двух страницах: CC (подстраница 0,
  // курсор на P1-4) и SEQUENCER
  // (подстраница 1 "setup", курсор на колонке CC) — какая из целей,
  // определяет midiLearnSequencerCC.
  bool midiLearnActive = false;
  uint8_t midiLearnParam = 0;
  bool midiLearnSequencerCC = false;
} state;

bool g_fillBackground = true;

// ============================================================
// FORWARD DECLARATIONS
// Используются до определения (updateButtons/processMIDI ссылаются
// на них раньше раздела 11/14) — нужны для сборки как .cpp.
// ============================================================
void randomizeCurrentPage();
void randomizeSequencerAll();
void resetToDefaults();
void resetSequencerState();
void saveSequencerSettings();

// ============================================================
// 4. КНОПКИ И ДЕБАУНС
// ============================================================
struct Button {
  uint8_t pin;
  bool lastStable;
  bool raw;
  uint32_t lastChange;
  bool processed;
};

Button buttons[4] = {
  {Pins::PLAY, HIGH, HIGH, 0, false},
  {Pins::TAP, HIGH, HIGH, 0, false},
  {Pins::PAGE, HIGH, HIGH, 0, false},
  {Pins::ENC_SW, HIGH, HIGH, 0, false}
};

constexpr uint32_t DEBOUNCE_MS = 35;
// У ENC_SW ход короче, чем у остальных кнопок, и двойной клик по нему
// обычно быстрее физически. При общем 35мс дебаунсе быстрый двойной
// клик рискует "слиться" в один: если кнопка не удержится в отпущенном
// состоянии дольше DEBOUNCE_MS, код вообще не зафиксирует отпускание
// между нажатиями (b.lastChange постоянно сбрасывается дребезгом), и
// два клика читаются как одно долгое нажатие — MANUAL FREEZE (двойной
// клик) в такие моменты просто не срабатывает. Меньший дебаунс именно
// для этой кнопки даёт больше запаса для быстрых кликов.
constexpr uint32_t ENC_SW_DEBOUNCE_MS = 15;
constexpr uint32_t DOUBLE_CLICK_TIME = 300;
constexpr uint32_t PLAY_HOLD_EXIT_TIME = 750;

// ============================================================
// 5. ЭНКОДЕР
// ============================================================
volatile int encoderTicks = 0;
volatile uint8_t lastEncState = 0;

void IRAM_ATTR encoderISR() {
  uint8_t A = digitalRead(Pins::ENC_A);
  uint8_t B = digitalRead(Pins::ENC_B);
  uint8_t stateEnc = (A << 1) | B;
  if (stateEnc != lastEncState) {
    int8_t dir = 0;
    if ((lastEncState == 0 && stateEnc == 1) ||
        (lastEncState == 1 && stateEnc == 3) ||
        (lastEncState == 3 && stateEnc == 2) ||
        (lastEncState == 2 && stateEnc == 0)) dir = 1;
    else if ((lastEncState == 0 && stateEnc == 2) ||
             (lastEncState == 2 && stateEnc == 3) ||
             (lastEncState == 3 && stateEnc == 1) ||
             (lastEncState == 1 && stateEnc == 0)) dir = -1;
    if (dir) encoderTicks += dir;
    lastEncState = stateEnc;
  }
}

// ============================================================
// 6. ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ
// ============================================================
inline uint8_t clampU8(int v, uint8_t min, uint8_t max) {
  if (v < min) return min;
  if (v > max) return max;
  return (uint8_t)v;
}
inline int clampInt(int v, int min, int max) {
  if (v < min) return min;
  if (v > max) return max;
  return v;
}

const uint8_t bayer[8][8] = {
  {0,32,8,40,2,34,10,42},
  {48,16,56,24,50,18,58,26},
  {12,44,4,36,14,46,6,38},
  {60,28,52,20,62,30,54,22},
  {3,35,11,43,1,33,9,41},
  {51,19,59,27,49,17,57,25},
  {15,47,7,39,13,45,5,37},
  {63,31,55,23,61,29,53,21}
};

inline uint8_t getNoise(uint8_t x, uint8_t y, uint32_t time) {
  uint32_t h = x * 374761393 + y * 668265263 + time * 1274126177;
  h = (h ^ (h >> 13)) * 1274126177;
  return (h ^ (h >> 16)) & 0xFF;
}

// Синус и косинус для анимаций, аргумент которых растёт со временем работы. sinf/cosf
// из newlib для аргумента больше ~200 переходят на точное, но очень медленное приведение
// к периоду (у ESP32-C3 нет FPU): через ~3 минуты после включения кадр MAIN дорожал с
// ~6 до ~32 мс. Здесь большой аргумент сначала приводится к одному периоду через fmod —
// это быстро; до 200 вычисление в точности прежнее.
inline float animSin(float a) { if (fabsf(a) > 200.0f) a = fmodf(a, 6.2831853f); return sin(a); }
inline float animCos(float a) { if (fabsf(a) > 200.0f) a = fmodf(a, 6.2831853f); return cos(a); }
inline double animCos(double a) { if (fabs(a) > 200.0) a = fmod(a, 6.283185307179586); return cos(a); }

inline uint32_t getAnimTime() {
  if (state.animationPaused) return state.frozenAnimTime;
  return millis() - state.animationTimeOffset;
}

float computeLFO(float phase, uint8_t type, int8_t shape, int8_t phaseOffset) {
  float offset = (phaseOffset / 127.0f) * 2.0f * 3.14159f;
  float p = phase + offset;
  if (p > 2.0f * 3.14159f) p -= 2.0f * 3.14159f;
  if (p < 0) p += 2.0f * 3.14159f;
  float out = 0.0f;
  float shapeNorm = (float)shape / 64.0f;
  if (shapeNorm > 1.0f) shapeNorm = 1.0f;
  if (shapeNorm < -1.0f) shapeNorm = -1.0f;
  switch (type) {
    case 0: {
      // SHAPE в плюс: подмешиваем 2-ю/3-ю/4-ю гармоники — синус
      // обрастает частотами, становится "богаче". Веса гармоник в
      // сумме дают 1.0, поэтому harmonics сама по себе гарантированно
      // в пределах -1..1, и convex-блендинг с чистым синусом (тоже
      // -1..1) остаётся в тех же границах без доп. клампа.
      // SHAPE в минус: чем отрицательнее, тем сильнее жёсткий клиппинг
      // (дисторсия) и подмешанный шум — синус разваливается в шум.
      float sinP = sin(p);
      if (shapeNorm > 0) {
        float t = shapeNorm;
        float harmonics = 0.5f * sin(2.0f * p) + 0.3f * sin(3.0f * p) + 0.2f * sin(4.0f * p);
        out = sinP * (1.0f - t) + harmonics * t;
      } else if (shapeNorm < 0) {
        float amt = -shapeNorm;
        float driven = sinP * (1.0f + amt * 6.0f);
        if (driven > 1.0f) driven = 1.0f;
        if (driven < -1.0f) driven = -1.0f;
        float noise = (float)random(-1000, 1001) / 1000.0f;
        out = driven * (1.0f - amt * 0.6f) + noise * (amt * 0.6f);
      } else {
        out = sinP;
      }
      break;
    }
    case 1: {
      // tri — корректный треугольник (-1..1), общая база и для
      // shapeNorm=0, и как отправная точка морфа в пилу; непрерывен
      // от skew=0 (чистый треугольник) до skew=1 (чистая пила), т.к.
      // обе стороны сходятся к одному tri.
      float t = p / (2.0f * 3.14159f);
      float tri = 4.0f * fabs(t - floor(t + 0.5f)) - 1.0f;
      if (shapeNorm < 0) {
        float skew = -shapeNorm;
        out = tri * (1 - skew) + (2.0f * t - 1.0f) * skew;
      } else if (shapeNorm > 0) {
        float skew = shapeNorm;
        out = tri * (1 - skew) + (1.0f - 2.0f * t) * skew;
      } else out = tri;
      break;
    }
    case 2: {
      float duty = 0.5f + shapeNorm * 0.45f;
      float t = p / (2.0f * 3.14159f);
      float phaseFrac = t - floor(t);
      out = (phaseFrac < duty) ? 1.0f : -1.0f;
      break;
    }
    default: out = 0;
  }
  return out;
}

void midiNoteToString(uint8_t note, char* out) {
  const char* notes[] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
  int octave = (note / 12) - 1;
  int ni = note % 12;
  sprintf(out, "%s%d", notes[ni], octave);
}

// ============================================================
// 7. MIDI-ФУНКЦИИ
// ============================================================
// BYPASS полностью глушит исходящий MIDI: движок (рандомайзер,
// секвенсор, SNOW и т.д.) продолжает работать как обычно, но наружу
// ничего не уходит — единая точка контроля для всех функций
// отправки, независимо от того, кто их вызвал. Канал NO (0) — тоже
// ничего не уходит.
void sendCCCh(uint8_t ch, uint8_t cc, uint8_t val) {
  if (state.bypassMode == BypassMode::BYPASS || ch == CH_NONE) return;
  midiMessage(0xB0 | ((ch - 1) & 0x0F), cc & 0x7F, val & 0x7F);
}
void sendNoteOnCh(uint8_t ch, uint8_t note, uint8_t vel) {
  if (state.bypassMode == BypassMode::BYPASS || ch == CH_NONE) return;
  midiMessage(0x90 | ((ch - 1) & 0x0F), note & 0x7F, vel & 0x7F);
}
void sendNoteOffCh(uint8_t ch, uint8_t note) {
  if (state.bypassMode == BypassMode::BYPASS || ch == CH_NONE) return;
  midiMessage(0x80 | ((ch - 1) & 0x0F), note & 0x7F, 0);
}

// CC параметра idx: его номер и текущее значение — на его канал.
void sendParamCC(uint8_t idx) {
  sendCCCh(state.params[idx].ch, state.params[idx].cc, state.params[idx].value);
}

// Новое значение параметра от погоды: CC уходит, только если значение изменилось — при
// AMT 0 или упоре в край погода не забивает линию повторами и не перебивает другие CC.
void setParamFromWeather(uint8_t idx, uint8_t v) {
  if (state.params[idx].value == v) return;
  state.params[idx].value = v;
  sendParamCC(idx);
}

// Наборы каналов — маска, бит ch-1. Одинаковые каналы у разных параметров схлопываются.
inline uint16_t chBit(uint8_t ch) { return (ch >= 1 && ch <= 16) ? (uint16_t)(1u << (ch - 1)) : 0; }

// Каналы нот секвенсора: каналы параметров с Seq Trig.
uint16_t seqChannelMask() {
  uint16_t m = 0;
  for (uint8_t i = 0; i < NUM_PARAMS; i++) if (state.params[i].seqTrig) m |= chBit(state.params[i].ch);
  return m;
}

// Все каналы, куда что-либо уходит, — для All Notes Off.
uint16_t usedChannelMask() {
  uint16_t m = 0;
  for (uint8_t i = 0; i < NUM_PARAMS; i++) m |= chBit(state.params[i].ch);
  return m;
}

void sendCCMask(uint16_t mask, uint8_t cc, uint8_t val) {
  for (uint8_t ch = 1; ch <= 16; ch++) if (mask & chBit(ch)) sendCCCh(ch, cc, val);
}
void sendNoteOnMask(uint16_t mask, uint8_t note, uint8_t vel) {
  for (uint8_t ch = 1; ch <= 16; ch++) if (mask & chBit(ch)) sendNoteOnCh(ch, note, vel);
}
void sendNoteOffMask(uint16_t mask, uint8_t note) {
  for (uint8_t ch = 1; ch <= 16; ch++) if (mask & chBit(ch)) sendNoteOffCh(ch, note);
}

// Длительность такта MIDI Clock в мкс: при внешнем клоке — по измеренному темпу, иначе
// по внутреннему BPM. Нужна, чтобы гасить ноты в GATE на середине интервала, который в
// тактах бывает дробным (половина 1/32 — полтора такта).
uint32_t internalTickPeriodUs();
bool externalClockActive();
uint32_t tickPeriodUs() {
  if (externalClockActive() && state.bpm > 1.0f) return (uint32_t)(60000000.0f / (state.bpm * 24.0f));
  return internalTickPeriodUs();
}

// Интервал в тактах — в мкс (не меньше одного такта).
uint32_t ticksToUs(uint32_t ticks) {
  if (ticks < 1) ticks = 1;
  return ticks * tickPeriodUs();
}

// Момент Note Off для GATE: половина интервала до следующего удара.
uint32_t gateOffTime(uint32_t intervalUs) {
  return micros() + intervalUs / 2;
}

inline int getRandomAmount() {
  return map(state.chaos, 0, 100, 0, 63);
}

// Транспозиция в полутонах НА ОДИН уровень отражения, по режиму
// sunArp (0=OFF, 1=Same, 2=5th, 3=Oct, 4=2Oct). Итоговая транспозиция
// на уровне N = sunArpSemitones[sunArp] * N (см. armSunReflect и
// processSunReflects) — каждое следующее отражение в каскаде уезжает
// на ту же величину дальше.
const int8_t sunArpSemitones[5] = {0, 0, 7, 12, 24};
const char* sunArpNames[5] = {"OFF", "SAME", "5th", "OCT", "2OCT"};

// Взводит очередной уровень серии RFLCT для параметра idx.
// Интервал до срабатывания = текущий Waves-интервал, делённый на
// 2^level (level=1 -> 1/2 Waves, level=2 -> 1/4 Waves, ...) — каждый
// следующий повтор ударяет вдвое быстрее предыдущего.
void armSunReflect(uint8_t idx, uint8_t level) {
  uint32_t waveInterval = waveIntervals[state.waveIntervalIndex];
  uint32_t interval = waveInterval >> level;
  if (interval < 1) interval = 1;
  state.sunReflectLevel[idx] = level;
  state.sunReflectNextTick[idx] = state.midiTicks + interval;
}

// Гасит звучащую ноту арпеджио параметра idx — на том канале, куда она ушла.
void releaseSunArpNote(uint8_t idx) {
  state.sunArpGatePending[idx] = false;
  if (!state.sunArpSounding[idx]) return;
  sendNoteOffCh(state.sunArpCh[idx], state.sunArpLastNote[idx]);
  state.sunArpSounding[idx] = false;
  // Та же нота секвенсора на этом канале теперь тоже погашена — снимаем канал с учёта,
  // чтобы гейт секвенсора не погасил потом одноимённую ноту следующего отражения.
  if (state.seqSoundingNote == state.sunArpLastNote[idx]) {
    state.seqSoundingMask &= ~chBit(state.sunArpCh[idx]);
    if (!state.seqSoundingMask) { state.seqSoundingNote = -1; state.seqGatePending = false; }
  }
}

// Гасит зависшую арпеджио-ноту RFLCT (если была) и снимает флаг
// активности для параметра idx — вызывается везде, где каскад
// обрывается или не начинается (не только там, где заканчивается
// естественным путём).
void stopSunArp(uint8_t idx) {
  releaseSunArpNote(idx);
  state.sunArpActive[idx] = false;
}

// Ноты арпеджио идут на канал параметра, если у него включён Seq Trig: это повторы ноты
// секвенсора, и на канал, куда секвенсор не играет, они не уходят.
inline bool sunArpAllowed(uint8_t idx) {
  return state.params[idx].seqTrig && state.params[idx].ch != CH_NONE;
}

void mutateParam(uint8_t idx) {
  if (state.frozen[idx] || idx >= NUM_PARAMS) return;
  int amt = getRandomAmount();
  int newVal = state.params[idx].value;
  uint8_t base = state.params[idx].baseValue;

  switch (state.weatherMode) {
    case WeatherMode::SUN: {
      // BIAS смещает распределение
      int bias = state.sunBias;  // -63..64
      int offset = random(-amt, amt + 1) + bias;
      newVal = state.params[idx].value + offset;

      // Триггер RFLCT: значение этого параметра вышло за его CLAMP —
      // гарантированный (100%) повод взвести серию.
      bool hitClamp = (newVal < state.params[idx].min || newVal > state.params[idx].max);
      // DFLCT: независимо от CLAMP, на каждой мутации даёт свой шанс
      // взвести серию (0..127 -> 0..~100%). Не заменяет hitClamp, а
      // добавляет параллельный повод для повторов.
      bool dflctTrigger = ((int)random(0, 128) < state.sunDflct);

      newVal = clampU8(newVal, state.params[idx].min, state.params[idx].max);
      state.params[idx].baseValue = (uint8_t)newVal;
      setParamFromWeather(idx, (uint8_t)newVal);

      // ----- ЛОГИКА RFLCT -----
      // Не шлём повтор мгновенно здесь (внутри одного вызова CC
      // подряд неотличимы на слух). Вместо этого взводим 1-й уровень
      // серии для ЭТОГО параметра — он сработает через Waves/2 тиков
      // в processSunReflects(). Если тот повтор снова упрётся в
      // CLAMP, взведётся следующий уровень через вдвое меньший
      // интервал (Waves/4), и так вплоть до sunRflct уровней (0..4).
      if ((hitClamp || dflctTrigger) && state.sunRflct > 0) {
        armSunReflect(idx, 1);
        // Арпеджиатор RFLCT: взводится ТОЛЬКО если нота секвенсора
        // реально прозвучала на этом же тике (строгое совпадение).
        // Сама нота на старте не дублируется — секвенсор её уже
        // сыграл; арпеджио озвучивает именно последующие повторы.
        if (state.sunArp != 0 && state.lastNoteOnTick == state.midiTicks && sunArpAllowed(idx)) {
          // Нота прежней серии ещё звучит — гасим, кроме случая, когда это та же нота
          // на том же канале: секвенсор только что сыграл её заново.
          uint8_t ch = state.params[idx].ch;
          bool sameAsSeq = state.sunArpSounding[idx] && state.sunArpCh[idx] == ch &&
                           state.sunArpLastNote[idx] == state.lastNote;
          if (!sameAsSeq) releaseSunArpNote(idx);
          state.sunArpActive[idx] = true;
          state.sunArpBaseNote[idx] = state.lastNote;
          // Первое отражение снимет ноту секвенсора на этом канале и сыграет транспонированную.
          state.sunArpLastNote[idx] = state.lastNote;
          state.sunArpCh[idx] = ch;
          state.sunArpSounding[idx] = true;
          state.sunArpGatePending[idx] = false;
        } else {
          stopSunArp(idx);
        }
      } else {
        state.sunReflectLevel[idx] = 0;
        stopSunArp(idx);
      }
      break;
    }
    case WeatherMode::FOG:
      newVal += random(-amt, amt + 1);
      newVal = clampU8(newVal, state.params[idx].min, state.params[idx].max);
      setParamFromWeather(idx, (uint8_t)newVal);
      break;
    case WeatherMode::RAIN: {
      newVal += random(-amt, amt + 1);
      // Каплю "тянет" обратно к базовому (home) значению — WET
      // задаёт силу этого стягивания: 0 = чистое случайное блуждание
      // (как FOG), 127 = почти не сдвигается с места.
      bool hitClamp = (newVal < state.params[idx].min || newVal > state.params[idx].max);
      newVal = (int)(((long)newVal * (127 - state.rainWet) + (long)base * state.rainWet) / 127);
      newVal = clampU8(newVal, state.params[idx].min, state.params[idx].max);
      setParamFromWeather(idx, (uint8_t)newVal);

      // SPLSH: капля, "приземлившаяся" за CLAMP, может задеть один из
      // соседних параметров небольшим случайным толчком.
      if (hitClamp && state.rainSplsh > 0 && (int)random(0, 128) < state.rainSplsh) {
        uint8_t neighbor = (random(0, 2) == 0) ? (idx + NUM_PARAMS - 1) % NUM_PARAMS : (idx + 1) % NUM_PARAMS;
        if (!state.frozen[neighbor]) {
          int splashAmt = amt / 2;
          int nv = state.params[neighbor].value + random(-splashAmt, splashAmt + 1);
          nv = clampU8(nv, state.params[neighbor].min, state.params[neighbor].max);
          setParamFromWeather(neighbor, (uint8_t)nv);
        }
      }
      break;
    }
    case WeatherMode::SNOW:
      // Евклидов ритм лишь решает, КОГДА применить изменение
      // (см. processSnowSequencer); сама операция — обычный
      // AMT-масштабированный оффсет, как у FOG.
      newVal += random(-amt, amt + 1);
      newVal = clampU8(newVal, state.params[idx].min, state.params[idx].max);
      setParamFromWeather(idx, (uint8_t)newVal);
      break;
    case WeatherMode::TWST:
      break;  // P1–P4 двигают только удары входящих нот (twstGustImpact)
  }
}

// THNDR: пока включён, на каждый реальный тик есть небольшой шанс
// "разряда" (растёт вместе с AMT) — случайный незамороженный параметр
// мгновенно выбивается в свой крайний край (min или max). baseValue
// НЕ трогаем: последующие обычные капли (WET) сами утянут значение
// обратно — гроза естественным образом "стихает" через уже
// существующий механизм, без отдельного таймера восстановления.
void processRainThunder(int amt) {
  if (!state.rainThunder) return;
  if ((int)random(0, 4000) >= amt) return;
  uint8_t idx = random(0, NUM_PARAMS);
  if (state.frozen[idx]) return;
  uint8_t extreme = (random(0, 2) == 0) ? state.params[idx].min : state.params[idx].max;
  setParamFromWeather(idx, extreme);
  state.rainStrikeActive = true;
  state.rainStrikeTime = millis();
}

// DRIP: продвигает "капли" RAIN по их собственному, слегка
// расстроенному от общего клока графику. При DRIP=0 у всех четырёх
// параметров rainNextTick шагает ровно на interval, так что они
// остаются синхронны — как обычный modulo-триггер. Чем выше DRIP,
// тем шире случайный разброс (jitter) вокруг interval у каждого
// параметра, и они всё сильнее "расходятся" по времени друг с другом
// и с клоком.
void processRainDrops(uint32_t interval) {
  int maxJitter = (int)(((long)interval / 2) * state.rainDrip / 127);
  for (uint8_t i = 0; i < NUM_PARAMS; i++) {
    if (state.midiTicks < state.rainNextTick[i]) continue;
    mutateParam(i);
    int jitter = (maxJitter > 0) ? random(-maxJitter, maxJitter + 1) : 0;
    long next = (long)state.midiTicks + (long)interval + jitter;
    if (next <= (long)state.midiTicks) next = state.midiTicks + 1;
    state.rainNextTick[i] = (uint32_t)next;
  }
  processRainThunder(getRandomAmount());
}

// Отыгрывает срабатывания серии RFLCT по реальным тикам клока.
// Когда подходит запланированный тик для параметра idx, операция
// мутации повторно применяется к нему (тот же расчёт offset/bias,
// что и в обычной мутации). Если результат снова упёрся в CLAMP и
// лимит sunRflct ещё не исчерпан — взводится следующий уровень с
// вдвое меньшим интервалом (Waves/2 -> Waves/4 -> Waves/8 ->
// Waves/16). Если в диапазон — серия останавливается.
void processSunReflects() {
  if (state.weatherMode != WeatherMode::SUN) {
    // Смена режима погоды гасит все незавершённые серии.
    for (uint8_t idx = 0; idx < NUM_PARAMS; idx++) {
      state.sunReflectLevel[idx] = 0;
      stopSunArp(idx);
    }
    return;
  }
  for (uint8_t idx = 0; idx < NUM_PARAMS; idx++) {
    uint8_t level = state.sunReflectLevel[idx];
    if (level == 0) continue;
    if (state.frozen[idx]) {
      state.sunReflectLevel[idx] = 0;
      stopSunArp(idx);
      continue;
    }
    if (state.midiTicks < state.sunReflectNextTick[idx]) continue;

    int amt = getRandomAmount();
    int bias = state.sunBias;
    int offset = random(-amt, amt + 1) + bias;
    int reflectVal = state.params[idx].value + offset;
    bool hitClampAgain = (reflectVal < state.params[idx].min || reflectVal > state.params[idx].max);
    reflectVal = clampU8(reflectVal, state.params[idx].min, state.params[idx].max);
    state.params[idx].baseValue = (uint8_t)reflectVal;
    setParamFromWeather(idx, (uint8_t)reflectVal);

    // Арпеджио: это отражение (уровень level) транспонирует базовую
    // ноту на sunArpSemitones[sunArp]*level полутонов — накопительно
    // от каскада к каскаду, как и просили (3 отражения + Oct = финал
    // на 3 октавы выше).
    if (state.sunArpActive[idx]) {
      int semitones = (int)sunArpSemitones[state.sunArp] * level;
      int transposed = clampInt((int)state.sunArpBaseNote[idx] + semitones, 0, 127);
      releaseSunArpNote(idx);
      if (sunArpAllowed(idx)) {
        uint8_t ch = state.params[idx].ch;
        sendNoteOnCh(ch, (uint8_t)transposed, 100);
        state.sunArpLastNote[idx] = (uint8_t)transposed;
        state.sunArpCh[idx] = ch;
        // В BYPASS нота не ушла — гасить потом нечего.
        state.sunArpSounding[idx] = (state.bypassMode != BypassMode::BYPASS);
        if (state.gateMode && state.sunArpSounding[idx]) {
          // Следующее отражение — через вдвое меньший интервал; нота гаснет на его середине.
          state.sunArpGatePending[idx] = true;
          state.sunArpOffAt[idx] = gateOffTime(ticksToUs(waveIntervals[state.waveIntervalIndex] >> (level + 1)));
        }
      }
    }

    if (hitClampAgain && level < state.sunRflct) {
      armSunReflect(idx, level + 1);
    } else {
      state.sunReflectLevel[idx] = 0;
      // В GATE последняя нота серии доигрывает свой гейт, в LEG снимается сразу, как раньше.
      if (state.gateMode && state.sunArpGatePending[idx]) state.sunArpActive[idx] = false;
      else stopSunArp(idx);
    }
  }
}

// ============================================================
// SNOW — евклидов секвенсор + заморозка целей
// ============================================================
// Индексация целей заморозки: 0-3 = P1-4, 4 = AMT, 5 = WAV,
// 6 = WTH (weatherMode), 7 = ARM (randomizerEnabled).
constexpr uint8_t SNOW_FREEZE_TARGETS = 8;

void updateFrozenActive() {
  state.frozenActive = false;
  for (uint8_t i = 0; i < NUM_PARAMS; i++) if (state.frozen[i]) state.frozenActive = true;
}

bool getSnowTargetFrozen(uint8_t target) {
  switch (target) {
    case 0: case 1: case 2: case 3: return state.frozen[target];
    case 4: return state.frozenAmt;
    case 5: return state.frozenWav;
    case 6: return state.frozenWth;
    default: return state.frozenArm;
  }
}

void setSnowTargetFrozen(uint8_t target, bool f) {
  switch (target) {
    case 0: case 1: case 2: case 3: state.frozen[target] = f; break;
    case 4: state.frozenAmt = f; break;
    case 5: state.frozenWav = f; break;
    case 6: state.frozenWth = f; break;
    default: state.frozenArm = f; break;
  }
  if (target < NUM_PARAMS) updateFrozenActive();
}

// Простая аппроксимация евклидова ритма (эквивалентна Bjorklund для
// небольших N): хит на шаге i, если целая часть (i*pulses/steps)
// отличается от целой части ((i-1)*pulses/steps) — здесь считается
// через остаток от деления, что эквивалентно и не требует рекурсии.
bool euclideanHit(uint8_t i, uint8_t steps, uint8_t pulses) {
  if (pulses == 0) return false;
  if (pulses >= steps) return true;
  return (((uint16_t)i * pulses) % steps) < pulses;
}

// Длительность заморозки (в тиках) по параметру TIME:
// TIME=0 -> длина одного шага секвенсора (stepTicks);
// TIME 0..64 -> линейно растёт до длины всего паттерна (patternTicks);
// TIME 0..-63 -> случайный разброс вокруг stepTicks, чем отрицательнее,
// тем шире разброс (и тем более рандомна длина между параметрами).
uint32_t snowFreezeDuration(uint32_t stepTicks, uint32_t patternTicks) {
  if (state.snowTime >= 0) {
    return map(state.snowTime, 0, 64, stepTicks, patternTicks);
  }
  uint8_t variancePct = map(-state.snowTime, 0, 63, 0, 100);
  int32_t range = (int32_t)((stepTicks * variancePct) / 100);
  int32_t duration = (int32_t)stepTicks + (range > 0 ? random(-range, range + 1) : 0);
  if (duration < 1) duration = 1;
  return (uint32_t)duration;
}

// Продвигает евклидов секвенсор SNOW на текущем тике. Один шаг
// паттерна занимает interval тиков (interval берётся из текущего
// WAVES — та же величина, что задаёт интервал обычного рандомайзера
// у FOG/RAIN/SUN). На "хит"-шаге паттерна применяется мутация ко
// всем P1-4 через AMT, и для каждой из 8 целей заморозки независимо
// бросается шанс FRZ на заморозку/разморозку.
void processSnowSequencer(uint32_t interval) {
  if (interval == 0) return;
  if (state.midiTicks - state.snowLastStepTick < interval) return;
  state.snowLastStepTick = state.midiTicks;

  uint8_t steps = clampU8(state.snowFlake, 3, 12);
  uint8_t pulses = clampU8(map(state.chaos, 0, 100, 1, steps), 1, steps);
  uint8_t rotation = state.snowRotation % steps;
  uint8_t patternIdx = (state.snowStepIndex + rotation) % steps;
  bool hit = euclideanHit(patternIdx, steps, pulses);

  if (hit) {
    for (uint8_t i = 0; i < NUM_PARAMS; i++) mutateParam(i);

    uint32_t stepTicks = interval;
    uint32_t patternTicks = interval * steps;
    for (uint8_t target = 0; target < SNOW_FREEZE_TARGETS; target++) {
      if ((int)random(0, 128) >= state.snowFrz) continue; // не повезло
      if (getSnowTargetFrozen(target)) {
        setSnowTargetFrozen(target, false);
        state.snowFreezeActive[target] = false;
      } else {
        setSnowTargetFrozen(target, true);
        state.snowFreezeActive[target] = true;
        state.snowFreezeUntilTick[target] = state.midiTicks + snowFreezeDuration(stepTicks, patternTicks);
      }
    }
    state.iceEffectTime = millis();
    state.snowPulseActive = true;
    state.snowPulseTime = millis();
  }

  state.snowStepIndex = (state.snowStepIndex + 1) % steps;
}

// Снимает заморозку с целей, взведённых SNOW, по истечении их
// таймера. Работает независимо от текущего weatherMode — переключение
// погоды не должно "замораживать" уже идущий отсчёт навечно.
void processSnowFreezeExpiry() {
  for (uint8_t target = 0; target < SNOW_FREEZE_TARGETS; target++) {
    if (!state.snowFreezeActive[target]) continue;
    if (state.midiTicks >= state.snowFreezeUntilTick[target]) {
      setSnowTargetFrozen(target, false);
      state.snowFreezeActive[target] = false;
    }
  }
}

// ============================================================
// Глобальный BypassMode::FREEZE — замораживает/размораживает ВСЕ
// 8 целей (P1-4 + AMT/WAV/WTH/ARM), переиспользуя те же примитивы,
// что и точечная заморозка SNOW. Вход бэкапит текущее состояние и
// инвертирует его; выход восстанавливает бэкап — то есть буквально
// "инвертирует фризы параметров" в обе стороны, как и требуется.
void enterGlobalFreeze() {
  for (uint8_t t = 0; t < SNOW_FREEZE_TARGETS; t++) {
    state.frozenBackup[t] = getSnowTargetFrozen(t);
    setSnowTargetFrozen(t, !state.frozenBackup[t]);
  }
}

void exitGlobalFreeze() {
  for (uint8_t t = 0; t < SNOW_FREEZE_TARGETS; t++) {
    setSnowTargetFrozen(t, state.frozenBackup[t]);
  }
}

// Длина шага секвенсора в тактах MIDI Clock (1/16 × SCALE).
uint32_t seqStepTicks() {
  return 12 * scaleMultipliers[state.sequencerScaleIndex] / 2;
}

// Интервал до следующего удара ноты на шаге step: ретриг шага, если он чаще шага, иначе шаг.
uint32_t seqHitTicks(uint8_t step) {
  uint32_t t = seqStepTicks();
  uint8_t r = state.steps[step].retrigIndex;
  if (r > 0 && r < 5 && retrigIntervals[r] < t) t = retrigIntervals[r];
  return t;
}

// Нота секвенсора уходит на все каналы с Seq Trig. В LEG звучит до следующей ноты (в том
// числе через пустые шаги): перед новым Note On гасим звучащую — сначала Off, потом On;
// та же нота перезапускается. В GATE гаснет сама на середине hitUs — интервала до
// следующего удара (см. processGates).
void seqNoteOn(uint8_t note, uint32_t hitUs) {
  if (state.seqSoundingNote >= 0) sendNoteOffMask(state.seqSoundingMask, (uint8_t)state.seqSoundingNote);
  uint16_t mask = seqChannelMask();
  sendNoteOnMask(mask, note, 100);
  // В BYPASS выход заглушён: нота на самом деле не ушла, и гасить её потом не нужно.
  bool sent = (state.bypassMode != BypassMode::BYPASS) && mask;
  state.seqSoundingNote = sent ? note : -1;
  state.seqSoundingMask = sent ? mask : 0;
  state.seqGatePending = sent && state.gateMode;
  if (state.seqGatePending) state.seqGateOffAt = gateOffTime(hitUs);
}

// Погасить звучащую ноту секвенсора; allNotesOff — ещё и All Notes Off (CC 123) на всех
// каналах параметров.
void seqNotesOff(bool allNotesOff) {
  if (state.seqSoundingNote >= 0) sendNoteOffMask(state.seqSoundingMask, (uint8_t)state.seqSoundingNote);
  state.seqSoundingNote = -1;
  state.seqSoundingMask = 0;
  state.seqGatePending = false;
  if (allNotesOff) sendCCMask(usedChannelMask(), 123, 0);
}

// CC-колонка секвенсора уходит туда же, куда его ноты.
void sendSeqCC(uint8_t val) {
  sendCCMask(seqChannelMask(), state.sequencerCC, val);
}

// Погасить всё, что звучит: ноту секвенсора, ноты арпеджио RFLCT и TWST (перед тем как
// выход заглушит BYPASS — иначе ноты повиснут).
void twstReleaseAll();
void releaseSoundingNotes() {
  seqNotesOff(false);
  for (uint8_t i = 0; i < NUM_PARAMS; i++) stopSunArp(i);
  twstReleaseAll();
}

// GATE: гасит ноты, у которых подошёл момент Note Off. Задача движка зовёт её каждые 0,5 мс.
void processGates() {
  uint32_t now = micros();
  if (state.seqGatePending && (int32_t)(now - state.seqGateOffAt) >= 0) seqNotesOff(false);
  for (uint8_t i = 0; i < NUM_PARAMS; i++) {
    if (state.sunArpGatePending[i] && (int32_t)(now - state.sunArpOffAt[i]) >= 0) releaseSunArpNote(i);
  }
}

// hitUs — интервал до следующего удара для GATE; 0 — по шагу и его ретригу (Freeze Roll
// передаёт свой).
void triggerSequencerStep(uint8_t stepIndex, bool retrigger = false, uint32_t hitUs = 0) {
  if (stepIndex >= state.sequencerSteps) return;
  if (hitUs == 0) hitUs = ticksToUs(seqHitTicks(stepIndex));
  uint32_t now = millis();
  for (uint8_t p = 0; p < 4; p++) {
    if (state.steps[stepIndex].active[p]) {
      if (retrigger) state.retriggerTime[p] = now;
      else state.triggerTime[p] = now;
      switch (p) {
        case 0:
          seqNoteOn(state.steps[stepIndex].note, hitUs);
          // Метка тика для проверки строгого совпадения по тику у
          // арпеджиатора RFLCT (см. sunArp / mutateParam).
          state.lastNoteOnTick = state.midiTicks;
          break;
        case 1:
          sendSeqCC(state.steps[stepIndex].cc);
          break;
        case 2: {
          uint8_t val = state.steps[stepIndex].wavesIndex;
          switch (state.seqDest) {
            case SeqDest::WAV:
              if (!state.frozenWav) state.waveIntervalIndex = constrain(val, 0, 4);
              break;
            case SeqDest::AMT:
              if (!state.frozenAmt) state.chaos = constrain(map(val, 0, 127, 0, 100), 0, 100);
              break;
            case SeqDest::WTH: {
              if (!state.frozenWth) {
                uint8_t mode = constrain(val, 0, NUM_WEATHERS - 1);
                state.weatherMode = (WeatherMode)mode;
              }
              break;
            }
          }
          break;
        }
        case 3:
          break;
      }
    }
  }
}

// ============================================================
// FREEZE ROLL
// ============================================================
// Позиция в четвертях такта от первого шага секвенсора: целые такты плюс доля текущего
// такта по времени (не больше 3/4 — следующий такт ещё не пришёл).
uint32_t rollPosQ() {
  uint32_t period = tickPeriodUs();
  uint32_t dt = micros() - state.lastTickMicros;
  uint32_t sub = (dt >= period) ? 3 : dt * 4 / period;
  return (state.midiTicks - state.seqOriginTick) * 4 + sub;
}

// Самая частая ступень, которую MIDI-линия успевает отыграть: байты одного удара (Off+On
// ноты и CC на каждый канал Seq Trig) по 320 мкс, с запасом 25% на CC движка и Clock.
uint8_t rollMaxIndex() {
  const SequencerStep& st = state.steps[state.sequencerCursor];
  uint8_t nCh = __builtin_popcount(seqChannelMask());
  uint32_t bytes = ((st.active[0] ? 6 : 0) + (st.active[1] ? 3 : 0)) * nCh;
  if (bytes == 0) return ROLL_STEPS - 1;
  uint32_t needUs = bytes * 320 * 5 / 4;
  uint32_t period = tickPeriodUs();
  for (uint8_t i = ROLL_STEPS - 1; i > 0; i--)
    if ((uint32_t)rollQ[i] * period / 4 >= needUs) return i;
  return 0;
}

// Ступень шкалы для интервала в тактах (длина шага или его ретриг): длиннее четверти —
// 1/4, ретриг «1/64» (1 такт) — 1/64.
uint8_t rollIndexForTicks(uint32_t ticks) {
  if (ticks >= 24) return 0;
  if (ticks >= 12) return 1;
  if (ticks >= 6) return 2;
  if (ticks >= 3) return 3;
  return 4;
}

// Ступень, которая реально играет: выбранная, но не чаще, чем успевает MIDI-линия.
uint8_t rollEffectiveIndex() {
  uint8_t maxIdx = rollMaxIndex();
  return (state.rollIndex > maxIdx) ? maxIdx : state.rollIndex;
}

bool rollStepEmpty() {
  const SequencerStep& st = state.steps[state.sequencerCursor];
  return !(st.active[0] || st.active[1] || st.active[2]);
}

// Поворот энкодера при зажатом PLAY во FREEZE (вправо — чаще). Первый щелчок включает
// ролл с той частоты, что сейчас звучит (шаг или его ретриг), и сразу сдвигает на ступень.
void rollTurn(int mov) {
  if (!state.rollActive) {
    state.rollActive = true;
    state.rollIndex = rollIndexForTicks(seqHitTicks(state.sequencerCursor));
    state.rollQLast = 0;
  }
  state.rollIndex = clampU8((int)state.rollIndex + mov, 0, rollMaxIndex());
  state.rollLastTurnMs = millis();
  state.rollUsedThisHold = true;
  state.displayDirty = true;
}

void stopRoll() {
  state.rollKill = false;
  if (!state.rollActive) return;
  state.rollActive = false;
  state.displayDirty = true;
}

// Kill: зажали энкодер во время ролла — звучащая нота гаснет сразу, дальше удары молчат.
void startRollKill() {
  state.rollKill = true;
  state.rollUsedThisHold = true;
  seqNotesOff(false);
  state.displayDirty = true;
}

void stopRollKill() {
  if (!state.rollKill) return;
  state.rollKill = false;
  state.rollLastTurnMs = millis();   // 2 с до сброса ролла — от отпускания
  state.displayDirty = true;
}

// Удары ролла; задача движка зовёт каждые 0,5 мс. Удар — на каждой границе сетки
// выбранной ступени, отсчитанной от первого шага. При смене ступени отсчёт перестраивается
// без лишнего удара — следующий ложится на ближайшую долю новой сетки.
void processRoll() {
  if (!state.rollActive) return;
  if (state.bypassMode != BypassMode::FREEZE) { stopRoll(); return; }
  if (!state.sequencerRunning || state.sequencerStartPending) return;
  uint16_t q = rollQ[rollEffectiveIndex()];
  uint32_t slot = rollPosQ() / q;
  if (q != state.rollQLast) { state.rollQLast = q; state.rollLastSlot = slot; state.rollKillMask = 0; return; }
  if (slot == state.rollLastSlot) return;
  uint32_t ds = slot - state.rollLastSlot;
  state.rollLastSlot = slot;
  state.rollKillMask = (ds >= 64) ? 0 : state.rollKillMask << ds;
  if (state.rollKill) {
    state.rollKillMask |= (ds >= 64) ? ~0ULL : (1ULL << ds) - 1;
    return;
  }
  triggerSequencerStep(state.sequencerCursor, true, (uint32_t)q * tickPeriodUs() / 4);
}

// ============================================================
// TWST — входящие ноты разлетаются осколками
// ============================================================
// Всё по времени (micros), а не по тактам: осколки бывают по 1/64 (1,5 такта), и режим
// работает при остановленном секвенсоре — темп тогда берётся из внутреннего BPM.
namespace Twst {
  constexpr uint8_t VOICES = 16;   // звучащие и запланированные осколки вместе
  struct Voice {
    bool used, sounding;
    uint8_t note, vel;
    uint16_t mask;                 // каналы Note On
    uint32_t onAt, offAt;
  };
  Voice voices[VOICES];
  uint16_t dryMask[128];           // входная нота -> каналы, где звучит сам удар
}

uint32_t twstNext() {
  uint32_t x = state.twstRng;
  x ^= x << 13; x ^= x >> 17; x ^= x << 5;
  return state.twstRng = x;
}
int twstRand(int lo, int hiExcl) {
  return lo + (int)(twstNext() % (uint32_t)(hiExcl - lo));
}

// Интервал осколка по набору RADS.
int twstInterval() {
  static const int8_t oct[] = {-12, 12};
  static const int8_t fifthOct[] = {-12, -7, 7, 12};
  static const int8_t twoOct[] = {-24, -12, 12, 24};
  switch (state.twstRads) {
    case 1: return oct[twstRand(0, 2)];
    case 2: return fifthOct[twstRand(0, 4)];
    case 3: return twoOct[twstRand(0, 4)];
    case 4: return twstRand(-12, 13);
    default: return 0;
  }
}

// Одна нота на канале звучит одним экземпляром: перед новым Note On гасим ту же ноту на
// тех же каналах — у сыгранной клавиши и у звучащих осколков.
void twstFreeNote(uint8_t note, uint16_t mask) {
  uint16_t d = Twst::dryMask[note] & mask;
  if (d) { sendNoteOffMask(d, note); Twst::dryMask[note] &= ~d; }
  for (uint8_t i = 0; i < Twst::VOICES; i++) {
    Twst::Voice& v = Twst::voices[i];
    if (!v.used || !v.sounding || v.note != note || !(v.mask & mask)) continue;
    uint16_t o = v.mask & mask;
    sendNoteOffMask(o, note);
    v.mask &= ~o;
    if (!v.mask) v.used = false;
  }
}

void twstReleaseAll() {
  for (uint8_t i = 0; i < Twst::VOICES; i++) {
    Twst::Voice& v = Twst::voices[i];
    if (v.used && v.sounding) sendNoteOffMask(v.mask, v.note);
    v.used = false;
  }
  for (uint8_t n = 0; n < 128; n++) {
    if (Twst::dryMask[n]) { sendNoteOffMask(Twst::dryMask[n], n); Twst::dryMask[n] = 0; }
  }
  for (uint8_t i = 0; i < NUM_PARAMS; i++) state.twstGustActive[i] = false;
}

// Удар задевает следующий по кругу незамороженный P: тот отскакивает от базы на
// величину от половины до полной GUST × AMT, вверх или вниз (куда есть место в CLAMP).
void twstGustImpact() {
  state.twstHitTime = millis();
  int maxJump = (int)state.twstGust * state.chaos / 100;
  if (maxJump < 1) return;
  uint8_t idx = NUM_PARAMS;
  for (uint8_t n = 0; n < NUM_PARAMS; n++) {
    uint8_t i = state.twstGustNext;
    state.twstGustNext = (i + 1) % NUM_PARAMS;
    if (!state.frozen[i]) { idx = i; break; }
  }
  if (idx == NUM_PARAMS) return;
  Param& p = state.params[idx];
  int jump = twstRand(maxJump / 2, maxJump + 1);
  if (twstRand(0, 2)) jump = -jump;
  int v = (int)p.baseValue + jump;
  if (v > p.max || v < p.min) v = (int)p.baseValue - jump;
  setParamFromWeather(idx, clampU8(v, p.min, p.max));
  state.twstGustFrom[idx] = p.value;
  state.twstGustAt[idx] = micros();
  state.twstGustActive[idx] = true;
}

// Входящий Note On (любой канал). Сам удар звучит сразу на каналах с Seq Trig, следом
// планируются осколки. ARM выключен — только сам удар, без осколков и GUST.
void twstNoteOn(uint8_t note, uint8_t vel) {
  if (state.weatherMode != WeatherMode::TWST) return;
  uint16_t mask = seqChannelMask();
  if (!mask) return;
  // FREEZE: каждый удар разлетается по одному и тому же узору.
  if (state.bypassMode == BypassMode::FREEZE) {
    if (!state.twstFrozenSeedValid) { state.twstFrozenSeed = state.twstRng; state.twstFrozenSeedValid = true; }
    state.twstRng = state.twstFrozenSeed;
  } else {
    state.twstFrozenSeedValid = false;
  }
  twstFreeNote(note, mask);
  sendNoteOnMask(mask, note, vel);
  if (state.bypassMode != BypassMode::BYPASS) Twst::dryMask[note] = mask;
  if (!state.randomizerEnabled) return;
  twstGustImpact();

  // Осколки — в случайные неповторяющиеся позиции окна (позиция 0 — сам удар).
  uint8_t slots = twstSlots[state.twstScat];
  uint32_t slotUs = (uint32_t)twstSlotQ[state.twstScat] * tickPeriodUs() / 4;
  uint32_t lenUs = state.gateMode ? slotUs / 2 : slotUs;  // LEG — до следующей позиции
  uint8_t pos[16];
  for (uint8_t i = 0; i < slots; i++) pos[i] = i + 1;
  uint8_t count = (state.twstDebr < slots) ? state.twstDebr : slots;
  uint32_t now = micros();
  uint8_t v = 0;
  for (uint8_t k = 0; k < count; k++) {
    uint8_t j = k + twstRand(0, slots - k);
    uint8_t t = pos[k]; pos[k] = pos[j]; pos[j] = t;
    int n = clampInt((int)note + twstInterval(), 0, 127);
    while (v < Twst::VOICES && Twst::voices[v].used) v++;
    if (v >= Twst::VOICES) continue;  // все голоса заняты — осколок теряется
    Twst::Voice& voice = Twst::voices[v];
    voice.used = true;
    voice.sounding = false;
    voice.note = (uint8_t)n;
    voice.vel = vel;
    voice.mask = mask;
    voice.onAt = now + pos[k] * slotUs;
    voice.offAt = voice.onAt + lenUs;
  }
}

void twstNoteOff(uint8_t note) {
  if (!Twst::dryMask[note]) return;
  sendNoteOffMask(Twst::dryMask[note], note);
  Twst::dryMask[note] = 0;
}

// Задача движка зовёт каждые 0,5 мс: Note Off и Note On осколков, возврат P к базе.
void processTwst() {
  if (state.weatherMode != WeatherMode::TWST) {
    // Ушли с TWST — гасим всё, что звучит и запланировано.
    if (state.twstWasOn) { twstReleaseAll(); state.twstWasOn = false; }
    return;
  }
  state.twstWasOn = true;
  uint32_t now = micros();
  for (uint8_t i = 0; i < Twst::VOICES; i++) {
    Twst::Voice& v = Twst::voices[i];
    if (v.used && v.sounding && (int32_t)(now - v.offAt) >= 0) {
      sendNoteOffMask(v.mask, v.note);
      v.used = false;
    }
  }
  for (uint8_t i = 0; i < Twst::VOICES; i++) {
    Twst::Voice& v = Twst::voices[i];
    if (!v.used || v.sounding || (int32_t)(now - v.onAt) < 0) continue;
    if (state.bypassMode == BypassMode::BYPASS) { v.used = false; continue; }
    twstFreeNote(v.note, v.mask);
    sendNoteOnMask(v.mask, v.note, v.vel);
    v.sounding = true;
    twstGustImpact();
  }
  // Возврат задетых P к базе — линейно за время WAV.
  uint32_t durUs = ticksToUs(waveIntervals[state.waveIntervalIndex]);
  for (uint8_t i = 0; i < NUM_PARAMS; i++) {
    if (!state.twstGustActive[i]) continue;
    if (state.frozen[i]) { state.twstGustActive[i] = false; continue; }
    Param& p = state.params[i];
    uint32_t el = now - state.twstGustAt[i];
    int target = p.baseValue;
    int val;
    if (el >= durUs) {
      val = target;
      state.twstGustActive[i] = false;
    } else {
      val = target + (int)((int32_t)(state.twstGustFrom[i] - target) * (int32_t)(durUs - el) / (int32_t)durUs);
    }
    val = clampU8(val, p.min, p.max);
    if (val != p.value) { p.value = val; sendParamCC(i); }
  }
}

// ============================================================
// 8. ОБРАБОТКА MIDI CLOCK
// ============================================================
uint32_t lastInternalTickMicros = 0;

// Внешний Clock ведёт такты: после Start/Continue или пока приходят 0xF8 (многие DAW шлют
// Clock и в стопе, без Start). Тогда внутренние такты не генерируются — иначе обе
// последовательности шли бы в один счётчик и темп складывался.
bool externalClockActive() {
  return state.midiRunning || (state.extClockLastMs && millis() - state.extClockLastMs < 300);
}

// Генерирует синтетический тик MIDI-клока (24 ppqn) из
// state.sequencerBPM, когда нет внешнего клока. Возвращает true
// не чаще одного раза за проход границы тика — это ЕДИНСТВЕННОЕ,
// что должно управлять привязанной к темпу логикой во внутреннем
// режиме.
uint32_t internalTickPeriodUs() {
  float bpm = state.sequencerBPM;
  if (bpm < 1) bpm = 120;
  float tickPeriodUs = (60.0f / bpm) * 1000000.0f / 24.0f;
  return (uint32_t)tickPeriodUs;
}

bool generateInternalTicks() {
  if (!state.sequencerRunning) return false;
  uint32_t now = micros();
  if (lastInternalTickMicros == 0) {
    lastInternalTickMicros = now;
    return false;
  }
  uint32_t period = internalTickPeriodUs();
  if (now - lastInternalTickMicros >= period) {
    lastInternalTickMicros += period;
    return true;
  }
  return false;
}

// Начало шага секвенсора: подсветка, запоминание значений для ретрига и сам шаг.
// Ровные шаги начинаются прямо на такте, качнутые свингом — позже, из processSwing().
void startSequencerStep(uint8_t step, uint32_t hitUs) {
  state.sequencerDisplayStep = step;
  uint8_t retrigIdx = state.steps[step].retrigIndex;
  for (uint8_t p = 0; p < 4; p++) {
    bool active = state.steps[step].active[p];
    if (active) {
      if (p == 0) state.lastNote = state.steps[step].note;
      if (p == 1) state.lastCC = state.steps[step].cc;
      if (p == 2) state.lastWavesIndex = state.steps[step].wavesIndex;
      state.retriggerActive[p] = true;
      state.lastActive[p] = true;
    } else {
      if (retrigIdx == 0) state.retriggerActive[p] = false;
      state.lastActive[p] = false;
    }
  }
  state.stepFlashActive = true;
  state.stepFlashTime = millis();
  // Во время Freeze Roll шаг под курсором играет processRoll() по своей сетке.
  if (!state.rollActive) triggerSequencerStep(step, false, hitUs);
}

// Отложенный свингом шаг — когда подошло его время. Задача движка зовёт каждые 0,5 мс.
void processSwing() {
  if (!state.swingPending) return;
  if (!state.sequencerRunning) { state.swingPending = false; return; }
  if ((int32_t)(micros() - state.swingAt) < 0) return;
  state.swingPending = false;
  startSequencerStep(state.swingStep, state.swingHitUs);
}

// Вся логика "на каждый тик" вызывается СТРОГО один раз за реальный
// тик — либо из processExternalClockTick() (на каждый 0xF8), либо из
// loop(), когда generateInternalTicks() вернул true.
void onClockTick() {
  state.midiTicks++;
  state.lastTickMicros = micros();
  if (state.midiTicks % 24 == 0) {
    state.beatCounter++;
    if (state.beatCounter % 4 == 0) state.barCounter++;
  }

  bool tapPressed = (buttons[1].lastStable == LOW);

  // Автоматическая разморозка целей, замороженных SNOW-серией —
  // должна работать всегда, даже если сейчас выбран другой режим.
  processSnowFreezeExpiry();

  // Sequencer идёт перед Randomizer: к моменту ареста серии RFLCT
  // (внутри Randomizer -> mutateParam) уже должно быть известно,
  // отправил ли секвенсор Note On именно на этом тике
  // (state.lastNoteOnTick) — иначе проверка "совпадения по тику" для
  // арпеджиатора SUN смотрела бы на события прошлого тика.
  if (state.sequencerRunning) {
    uint32_t ticksPerStep = seqStepTicks();
    // Первый шаг после запуска играет сам шаг 1 (плейхед уже 0) на первом такте после
    // Start, а при запуске под внешний Clock — на ближайшей доле. Доли отсчитываются от
    // Start: первый 0xF8 после него — сильная доля, то есть такты 1, 25, 49…
    bool firstStep = false;
    if (state.sequencerStartPending &&
        (!state.sequencerStartOnBeat || state.midiTicks % 24 == 1)) {
      state.sequencerStartPending = false;
      firstStep = true;
      state.seqOriginTick = state.midiTicks;
    }
    bool tick = firstStep || (!state.sequencerStartPending &&
                              state.midiTicks - state.sequencerLastStepTick >= ticksPerStep);
    if (tick) {
      // Качнутый шаг не успел прозвучать до следующего (темп резко вырос) — играем сейчас.
      if (state.swingPending) {
        state.swingPending = false;
        startSequencerStep(state.swingStep, state.swingHitUs);
      }
      state.sequencerLastStepTick = state.midiTicks;
      // Реальный плейхед продвигается всегда, независимо от FREEZE —
      // это и даёт бесшовное продолжение после выхода из режима
      // (см. комментарий у sequencerDisplayStep).
      if (!firstStep) state.sequencerPlayhead = (state.sequencerPlayhead + 1) % state.sequencerSteps;
      // Во FREEZE триггерим и подсвечиваем шаг под курсором, не
      // трогая при этом настоящий плейхед выше.
      uint8_t newPlayhead = (state.bypassMode == BypassMode::FREEZE)
        ? state.sequencerCursor : state.sequencerPlayhead;
      if (firstStep) state.seqStepCount = 0; else state.seqStepCount++;
      // Свинг: нечётный по счёту шаг откладывается на сдвиг; GATE считает интервал до
      // следующего удара с учётом сдвига — перед качнутым шагом он длиннее, после короче.
      uint32_t stepUs = ticksToUs(ticksPerStep);
      uint32_t swingUs = (uint32_t)(state.sequencerSwing - 50) * 2 * stepUs / 100;
      bool swung = (state.seqStepCount & 1) && swingUs > 0;
      uint32_t hitUs = ticksToUs(seqHitTicks(newPlayhead));
      if (seqHitTicks(newPlayhead) == ticksPerStep) hitUs = swung ? hitUs - swingUs : hitUs + swingUs;
      if (swung) {
        state.swingPending = true;
        state.swingStep = newPlayhead;
        state.swingAt = micros() + swingUs;
        state.swingHitUs = hitUs;
      } else {
        startSequencerStep(newPlayhead, hitUs);
      }
    }

    // Retrigger — тоже относительно отображаемого/триггеримого шага
    // (во FREEZE это шаг под курсором, не молча идущий плейхед).
    uint8_t playhead = state.sequencerDisplayStep;
    uint8_t retrigIdx = state.steps[playhead].retrigIndex;
    if (state.rollActive) {
      state.retrigLastTickGlobal = state.midiTicks;  // ретриг шага заменяет ролл
    } else if (retrigIdx > 0 && retrigIdx < 5) {
      uint32_t interval = retrigIntervals[retrigIdx];
      uint32_t elapsed = state.midiTicks - state.retrigLastTickGlobal;
      for (uint8_t p = 0; p < 4; p++) {
        if (state.retriggerActive[p] && elapsed >= interval) {
          if (p == 0) { seqNoteOn(state.lastNote, ticksToUs(seqHitTicks(playhead))); state.lastNoteOnTick = state.midiTicks; }
          if (p == 1) sendSeqCC(state.lastCC);
          if (p == 2) {
            uint8_t val = state.lastWavesIndex;
            switch (state.seqDest) {
              case SeqDest::WAV: if (!state.frozenWav) state.waveIntervalIndex = constrain(val, 0, 4); break;
              case SeqDest::AMT: if (!state.frozenAmt) state.chaos = constrain(map(val, 0, 127, 0, 100), 0, 100); break;
              case SeqDest::WTH: if (!state.frozenWth) state.weatherMode = (WeatherMode)constrain(val, 0, NUM_WEATHERS - 1); break;
            }
          }
          state.retrigLastTickGlobal = state.midiTicks;
          state.retriggerTime[p] = millis();
        }
      }
    } else {
      for (uint8_t p = 0; p < 4; p++) state.retriggerActive[p] = false;
      state.retrigLastTickGlobal = state.midiTicks;
    }
  }

  // Randomizer
  if (!tapPressed && state.randomizerEnabled && state.waveIntervalIndex < 5) {
    uint8_t interval = waveIntervals[state.waveIntervalIndex];
    if (state.weatherMode == WeatherMode::SNOW) {
      // SNOW заменяет плоский modulo-триггер евклидовым секвенсором,
      // идущим с тем же интервалом WAVES между шагами паттерна.
      processSnowSequencer(interval);
    } else if (state.weatherMode == WeatherMode::RAIN) {
      // RAIN: у каждого параметра свой, расстроенный от клока по
      // DRIP тайминг капель (см. processRainDrops), плюс THNDR.
      processRainDrops(interval);
    } else if (state.weatherMode != WeatherMode::FOG && state.weatherMode != WeatherMode::TWST &&
               state.midiTicks % interval == 0) {
      // FOG сюда не входит: его параметры ведёт LFO ниже, и случайный сдвиг на том же
      // такте давал лишний CC прямо перед значением LFO. TWST двигает P только от входящих
      // нот (processTwst).
      for (uint8_t i = 0; i < NUM_PARAMS; i++) mutateParam(i);
    }
  }

  if (state.stepFlashActive && (millis() - state.stepFlashTime > 100)) state.stepFlashActive = false;
  if (state.snowPulseActive && (millis() - state.snowPulseTime > 150)) state.snowPulseActive = false;
  if (state.rainStrikeActive && (millis() - state.rainStrikeTime > 120)) state.rainStrikeActive = false;

  // Отыгрываем взведённые серии повторов RFLCT (SUN) — по тикам,
  // независимо от wave-интервала рандомайзера.
  processSunReflects();

  // LFO для FOG
  if (state.weatherMode == WeatherMode::FOG && state.randomizerEnabled) {
    float phaseIncrement = 2.0f * 3.14159f / (float)waveIntervals[state.waveIntervalIndex];
    state.lfoPhaseAccum += phaseIncrement;
    if (state.lfoPhaseAccum > 2.0f * 3.14159f) state.lfoPhaseAccum -= 2.0f * 3.14159f;
    float raw = computeLFO(state.lfoPhaseAccum, state.lfoType, state.lfoShape, state.lfoPhase);
    // GLIDE=0 -> коэффициент 1.0 (мгновенное отслеживание), GLIDE=127
    // -> маленький, но ненулевой коэффициент (медленный, но живой
    // глайд — никогда не застывает совсем).
    float glideFactor = 1.0f - (state.lfoGlide / 127.0f) * 0.98f;
    state.lfoTargetValue = raw;
    state.lfoCurrentValue += (state.lfoTargetValue - state.lfoCurrentValue) * glideFactor;
    float amp = getRandomAmount() / 63.0f;
    for (uint8_t i = 0; i < NUM_PARAMS; i++) {
      if (state.frozen[i]) continue;
      int center = (state.params[i].min + state.params[i].max) / 2;
      int halfRange = (state.params[i].max - state.params[i].min) / 2;
      int delta = (int)(state.lfoCurrentValue * amp * halfRange);
      int newVal = center + delta;
      newVal = clampU8(newVal, state.params[i].min, state.params[i].max);
      if (newVal == state.params[i].value) continue;  // CC — только при изменении значения
      state.params[i].value = newVal;
      sendParamCC(i);
    }
  }
}

// Вызывается на каждый принятый байт 0xF8 (внешний MIDI-клок).
// Оценивает внешний BPM по реальным интервалам между байтами,
// затем прогоняет общую per-tick логику через onClockTick().
void processExternalClockTick() {
  uint32_t now = micros();
  state.extClockLastMs = millis();
  if (state.lastClockMicros) {
    uint32_t delta = now - state.lastClockMicros;
    if (delta > 500 && delta < 100000) {
      state.clockAccumulator += delta;
      if (++state.clockCount >= 24) {
        float avg = (float)state.clockAccumulator / state.clockCount;
        float bpmInst = 60.0f / (avg / 1000000.0f * 24.0f);
        state.bpmSmooth = (state.bpmSmooth == 0) ? bpmInst : state.bpmSmooth * 0.7f + bpmInst * 0.3f;
        state.bpm = state.bpmSmooth;
        state.clockAccumulator = 0; state.clockCount = 0;
      }
    } else {
      state.clockAccumulator = 0; state.clockCount = 0;
    }
  }
  state.lastClockMicros = now;
  onClockTick();
}

// ----- Минимальный парсер входящих канальных сообщений -----
// Control Change — для MIDI Learn, Note On/Off — для TWST.
// Состояние running status переживает между вызовами processMIDI(),
// т.к. байты одного сообщения могут прийти по кускам в разных
// проходах loop().
uint8_t midiRunningStatus = 0;
uint8_t midiParsePendingByte = 0;
bool midiParseHaveFirstData = false;

// Сколько data-байт ждать после статус-байта данного типа.
uint8_t midiDataBytesFor(uint8_t status) {
  uint8_t type = status & 0xF0;
  if (type == 0xC0 || type == 0xD0) return 1; // Program Change, Channel Pressure
  return 2; // Note On/Off, Poly AT, CC, Pitch Bend
}

// MIDI Learn: сработавшее входящее CC переназначает параметру под
// курсором и номер CC, и канал (ch — 1..16) — покрутил ручку на треке
// драм-машины, и параметр шлёт ровно туда. Ждём на любом канале (omni).
// CC секвенсора учит только номер: он уходит на каналы с Seq Trig.
void handleIncomingCC(uint8_t ch, uint8_t cc, uint8_t val) {
  (void)val;
  if (!state.midiLearnActive) return;
  if (state.midiLearnSequencerCC) {
    state.sequencerCC = cc;
  } else {
    uint8_t idx = state.midiLearnParam;
    if (idx >= NUM_PARAMS) { state.midiLearnActive = false; return; }
    state.params[idx].cc = cc;
    state.params[idx].ch = ch;
    state.needSaveCC = true;
  }
  state.midiLearnActive = false;
  state.displayDirty = true;
}

// Расписания движков (капли RAIN, повторы RFLCT, заморозки SNOW) хранят абсолютные номера
// тактов. Start обнуляет счётчик тактов — переносим их к новому нулю, сохраняя оставшееся
// время; иначе движок ждал бы, пока счётчик дорастёт до номера из прошлого прогона.
void rebaseTickSchedules(uint32_t oldTicks) {
  auto rebase = [oldTicks](uint32_t& t) { t = (t > oldTicks) ? t - oldTicks : 0; };
  for (uint8_t i = 0; i < NUM_PARAMS; i++) {
    rebase(state.rainNextTick[i]);
    rebase(state.sunReflectNextTick[i]);
  }
  for (uint8_t t = 0; t < SNOW_FREEZE_TARGETS; t++) rebase(state.snowFreezeUntilTick[t]);
  rebase(state.snowLastStepTick);
  rebase(state.lastNoteOnTick);
}

void processMIDI() {
  uint8_t count = 0;
  while (midi.available() && count < 64) {
    uint8_t data = midi.read();
    count++;
    // FREEZE не про MIDI-thru, а про заморозку параметров и
    // зацикливание шага секвенсора — входящий поток всегда
    // обрабатывается как обычно; блокировка исходящего сигнала
    // реализована отдельно в sendCC/sendNoteOn/sendNoteOff (BYPASS).
    if (data >= 0xF8) {
      // System Realtime — не влияет на running status канальных сообщений.
      switch (data) {
        case 0xF8: processExternalClockTick(); break;
        case 0xFA:
          state.midiRunning = true;
          rebaseTickSchedules(state.midiTicks);
          state.midiTicks = 0; state.beatCounter = 0; state.barCounter = 0;
          state.lastClockMicros = 0; state.clockAccumulator = 0; state.clockCount = 0; state.bpmSmooth = 0;
          state.sequencerRunning = true;
          // Start приводит секвенсор в то же чистое состояние, что и Stop.
          resetSequencerState();
          state.sequencerStartPending = true;   // шаг 1 — на первом 0xF8 после Start
          state.sequencerStartOnBeat = false;
          break;
        case 0xFB: state.midiRunning = true; state.sequencerRunning = true; break;
        case 0xFC:
          state.midiRunning = false;
          state.sequencerRunning = false;
          seqNotesOff(true);
          resetSequencerState();
          break;
      }
      continue;
    }
    if (data & 0x80) {
      // Новый статус-байт канального сообщения (или System Common
      // 0xF1-F7, который мы просто игнорируем как валидный статус
      // без интересующих нас data-байт).
      midiRunningStatus = data;
      midiParseHaveFirstData = false;
      continue;
    }
    // Data-байт — копим по running status.
    if (midiRunningStatus == 0) continue; // байт без статуса — мусор, пропускаем
    uint8_t need = midiDataBytesFor(midiRunningStatus);
    if (need == 1) {
      // Program Change / Channel Pressure нам не нужны — просто съедаем байт.
      continue;
    }
    if (!midiParseHaveFirstData) {
      midiParsePendingByte = data;
      midiParseHaveFirstData = true;
    } else {
      uint8_t type = midiRunningStatus & 0xF0;
      uint8_t d1 = midiParsePendingByte & 0x7F, d2 = data & 0x7F;
      if (type == 0xB0) {
        handleIncomingCC((midiRunningStatus & 0x0F) + 1, d1, d2);
      } else if (type == 0x90 && d2 > 0) {
        twstNoteOn(d1, d2);
      } else if (type == 0x80 || type == 0x90) {   // Note On с velocity 0 — тоже Note Off
        twstNoteOff(d1);
      }
      midiParseHaveFirstData = false;
    }
  }
}

// ============================================================
// 9. ОБРАБОТКА КНОПОК
// ============================================================
void updateButtons() {
  static uint32_t tapReleaseTime = 0;
  static bool tapWasReleased = false;

  for (uint8_t i = 0; i < 4; i++) {
    Button &b = buttons[i];
    bool raw = digitalRead(b.pin);
    if (raw != b.raw) { b.raw = raw; b.lastChange = millis(); }
    uint32_t debounceMs = (i == 3) ? ENC_SW_DEBOUNCE_MS : DEBOUNCE_MS;
    if (millis() - b.lastChange >= debounceMs && b.lastStable != b.raw) {
      bool prev = b.lastStable;
      b.lastStable = b.raw;
      if (prev == LOW && b.lastStable == HIGH) {
        // Отпускание
        if (i == 0) stopRoll();  // ролл живёт, пока держат PLAY
        if (i == 1) { tapReleaseTime = millis(); tapWasReleased = true; }
        else if (i == 0 && state.playWasPressed) {
          if (buttons[1].lastStable == LOW) {
            // Если за это удержание крутили ролл, отпускание с TAP — не рандомайз.
            if (!state.rollUsedThisHold) randomizeCurrentPage();
          } else {
            // Вход уже произошёл по нажатию (см. обработку нажатия
            // выше). Здесь — только перфоманс-выход: держишь PLAY
            // дольше PLAY_HOLD_EXIT_TIME и отпускаешь — режим гасится.
            // Быстрое нажатие-отпускание (<=0.75с) ничего не делает —
            // режим остаётся включённым "залипшим", пока его не снимут
            // именно долгим удержанием с отпусканием.
            uint32_t heldMs = millis() - state.playPressTime;
            if (heldMs > PLAY_HOLD_EXIT_TIME && state.bypassMode != BypassMode::OFF) {
              bool wasFreeze = (state.bypassMode == BypassMode::FREEZE);
              state.bypassMode = BypassMode::OFF;
              if (wasFreeze) exitGlobalFreeze();
              state.iceEffectTime = millis();
              state.bypassTransition = true;
              state.transitionStart = millis();
              state.transitionDirection = false;
              state.displayDirty = true;
              state.needSaveGlobal = true;
            }
          }
          state.playWasPressed = false;
          b.processed = true;
        }
        else if (i == 3) {
          if (prev == LOW && b.lastStable == HIGH) {
            stopRollKill();
            if (state.encLongPressActive) {
              state.encLongPressActive = false;
              state.encLongPressFrameVisible = false;
              state.displayDirty = true;
            }
          }
        }
        b.processed = false;
      } else if (prev == HIGH && b.lastStable == LOW) {
        // Нажатие
        if (b.processed) continue;

        // Ожидание MIDI Learn отменяет любая кнопка. PAGE и ENC_SW обрабатывают это ниже
        // сами; PLAY и TAP здесь только отменяют ожидание — без переключения BYPASS/FREEZE
        // и транспорта.
        if (state.midiLearnActive && (i == 0 || i == 1)) {
          state.midiLearnActive = false;
          state.displayDirty = true;
          b.processed = true;
          continue;
        }

        if (i == 1) {
          if (tapWasReleased && (millis() - state.lastTapReleaseTime) < DOUBLE_CLICK_TIME && !state.tapDoubleClicked) {
            state.sequencerRunning = !state.sequencerRunning;
            if (state.sequencerRunning) {
              // Шаг 1 — на ближайшем такте; под внешний Clock — на ближайшей доле.
              resetSequencerState();
              state.sequencerStartPending = true;
              state.sequencerStartOnBeat = externalClockActive();
              // Внутренний темп: RED SEA — ведущий, Start уходит наружу, первый Clock — с шагом 1.
              if (!state.sequencerStartOnBeat) midiRealtime(0xFA);
            } else {
              seqNotesOff(true);
              resetSequencerState();
              if (!externalClockActive()) midiRealtime(0xFC);
            }
            state.tapDoubleClicked = true;
            state.lastTapReleaseTime = 0;
            tapWasReleased = false;
            b.processed = true;
            continue;
          }

          state.tapDoubleClicked = false;
          state.lastTapReleaseTime = 0;
          tapWasReleased = false;
          b.processed = true;
          continue;
        }

        if (i == 0) {
          state.playWasPressed = true;
          state.playPressTime = millis();
          state.rollUsedThisHold = false;
          // Энкодер зажали до PLAY — дальше он работает на ролл, сброс страницы не нужен.
          state.encLongPressActive = false;
          state.encLongPressFrameVisible = false;
          // Перфоманс-функционал: вход в BYPASS/FREEZE происходит
          // сразу по нажатию, а не по отпусканию — чтобы моментально
          // "давить" эффект вживую. Если режим уже включён (залип с
          // прошлого нажатия), новое нажатие PLAY сразу его выключает
          // — это ДОПОЛНИТЕЛЬНЫЙ, мгновенный способ выйти, наряду с
          // уже существующим удержанием >0.75с + отпускание (см. ветку
          // отпускания ниже — она всё ещё актуальна для сценария
          // "нажал из OFF, держишь дольше 0.75с, отпустил"). TAP
          // держится зажатым отдельно для комбо-рандомайза, поэтому
          // пока TAP зажат, PLAY не трогает режим вовсе.
          if (buttons[1].lastStable == HIGH) {
            bool wasFreeze = (state.bypassMode == BypassMode::FREEZE);
            if (state.bypassMode == BypassMode::OFF) {
              if (state.selectedBypassMode == BypassMode::BYPASS) releaseSoundingNotes();
              state.bypassMode = state.selectedBypassMode;
              if (state.bypassMode == BypassMode::FREEZE) enterGlobalFreeze();
            } else {
              state.bypassMode = BypassMode::OFF;
              if (wasFreeze) exitGlobalFreeze();
            }
            state.iceEffectTime = millis();
            state.bypassTransition = true;
            state.transitionStart = millis();
            state.transitionDirection = (state.bypassMode == BypassMode::FREEZE);
            state.displayDirty = true;
            state.needSaveGlobal = true;
          }
          b.processed = true;
          continue;
        }
        else if (i == 2) {
          // Уход со страницы CC (или её подстраницы) — разумная точка
          // отмены зависшего ожидания MIDI Learn, чтобы не застрять
          // в нём при навигации в другое место.
          state.midiLearnActive = false;
          if (buttons[1].lastStable == LOW) {
            if (state.currentPage == Page::MAIN) state.subPageMain = (state.subPageMain + 1) % 2;
            else if (state.currentPage == Page::CC) state.subPageCC = (state.subPageCC + 1) % 2;
            else if (state.currentPage == Page::SEQUENCER) state.subPageSequencer = (state.subPageSequencer + 1) % 2;
            else if (state.currentPage == Page::STORM) state.subPageStorm = (state.subPageStorm + 1) % 2;
          } else {
            state.currentPage = (Page)(((uint8_t)state.currentPage + 1) % 4);
            state.subPageMain = 0;
            state.subPageCC = 0;
            state.subPageSequencer = 0;
            state.subPageStorm = 0;
          }
          state.displayDirty = true;
          b.processed = true;
        }
        else if (i == 3) {
          uint32_t now = millis();

          // Пока зажат PLAY, энкодер принадлежит Freeze Roll: нажатие во время ролла —
          // kill, без ролла — ничего (ни сброса по удержанию, ни двойного/тройного клика).
          if (buttons[0].lastStable == LOW) {
            if (state.rollActive && state.bypassMode == BypassMode::FREEZE) startRollKill();
            b.processed = true;
            continue;
          }

          // Пока MIDI Learn ждёт данных — любое нажатие ENC_SW просто
          // отменяет ожидание, не запуская обычную double/triple-click
          // логику ниже.
          if (state.midiLearnActive) {
            state.midiLearnActive = false;
            state.displayDirty = true;
            b.processed = true;
            continue;
          }

          // Тройной клик на странице CC (подстраница CC-номеров) —
          // включает MIDI Learn для параметра под курсором. Отдельный
          // от double-click счётчик: тот сбрасывает encSWLastPress в 0
          // при срабатывании специально, чтобы не спутать третий клик
          // со вторым — здесь же нужен именно счёт подряд идущих кликов.
          if (now - state.encSWTripleWindowStart < DOUBLE_CLICK_TIME) {
            state.encSWTripleCount++;
          } else {
            state.encSWTripleCount = 1;
          }
          state.encSWTripleWindowStart = now;
          if (state.encSWTripleCount >= 3) {
            state.encSWTripleCount = 0;
            if (state.currentPage == Page::CC && state.subPageCC == 0) {
              state.midiLearnActive = true;
              state.midiLearnSequencerCC = false;
              state.midiLearnParam = state.selectedParam;
              state.displayDirty = true;
            } else if (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 1 &&
                       state.selectedParam == 2) {
              // Колонка CC на подстранице setup секвенсора.
              state.midiLearnActive = true;
              state.midiLearnSequencerCC = true;
              state.displayDirty = true;
            }
            b.processed = true;
            continue;
          }

          if (now - state.encSWLastPress < DOUBLE_CLICK_TIME) {
            state.encSWDoubleClicked = true;
            state.encSWLastPress = 0;
            bool handled = false;
            if ((state.currentPage == Page::MAIN && state.subPageMain == 0) ||
                (state.currentPage == Page::STORM && state.subPageStorm == 0)) {
              if (state.bypassMode == BypassMode::OFF || state.bypassMode == BypassMode::FREEZE) {
                // selectedParam — общий курсор для MAIN и STORM; на STORM
                // он указывает на AMT/WAV/WTH/ARM, а не на P1-4. Индексация
                // целей та же, что у SNOW/глобального FREEZE: 0-3=P1-4,
                // 4-7=AMT/WAV/WTH/ARM. В FREEZE это переключает конкретную
                // цель поверх уже инвертированного enterGlobalFreeze()
                // состояния — можно точечно разморозить/заморозить
                // параметр, не выходя из общего FREEZE; exitGlobalFreeze()
                // всё равно откатит всё к состоянию до входа в FREEZE.
                uint8_t target = (state.currentPage == Page::MAIN)
                  ? state.selectedParam
                  : (uint8_t)(state.selectedParam + NUM_PARAMS);
                setSnowTargetFrozen(target, !getSnowTargetFrozen(target));
                state.iceEffectTime = millis();
                state.displayDirty = true;
                handled = true;
              }
            }
            if (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 0) {
              uint8_t p = SEQ_COL_ORDER[state.selectedParam];
              state.steps[state.sequencerCursor].active[p] = !state.steps[state.sequencerCursor].active[p];
              state.displayDirty = true;
              handled = true;
            }
            if (handled) {
              b.processed = true;
              continue;
            }
          } else {
            state.encSWLastPress = now;
            state.encSWDoubleClicked = false;
          }

          if (!state.encSWDoubleClicked) {
            if (buttons[1].lastStable == LOW) {
              // FIX: selectedParam означает визуальную позицию колонки
              // ВЕЗДЕ и всегда (как на остальных страницах) — простой
              // +1 по кругу. Перевод в индекс данных для секвенсора
              // (см. SEQ_COL_ORDER) делается только там, где реально
              // читаются/пишутся данные шага, а не здесь.
              state.selectedParam = (state.selectedParam + 1) % NUM_PARAMS;
              b.processed = true;
              state.displayDirty = true;
              continue;
            } else {
              state.encLongPressActive = false;
              state.encLongPressFrameVisible = false;
              state.encLongPressTriggered = false;
              state.encLongPressActive = true;
              state.encLongPressStart = now;
              state.encLongPressTriggered = false;
              state.encLongPressFrameVisible = false;
              b.processed = true;
              continue;
            }
          }
        }
      }
    }
  }
  if (tapWasReleased) state.lastTapReleaseTime = tapReleaseTime;
}

void checkTapPageLongPress() {
  bool tapPressed = (buttons[1].lastStable == LOW);
  bool pagePressed = (buttons[2].lastStable == LOW);
  bool isSequencerMain = (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 0);
  if (tapPressed && pagePressed && isSequencerMain) {
    if (!state.tapPageLongPressActive) {
      state.tapPageLongPressActive = true;
      state.tapPageLongPressStart = millis();
      state.tapPageLongPressTriggered = false;
      state.tapPageLongPressFrameVisible = false;
    }
  } else {
    if (state.tapPageLongPressActive) {
      state.tapPageLongPressActive = false;
      state.tapPageLongPressFrameVisible = false;
      state.displayDirty = true;
    }
  }
}

void checkTapPlayLongPress() {
  bool tapPressed = (buttons[1].lastStable == LOW);
  bool playPressed = (buttons[0].lastStable == LOW);
  bool isSequencerMain = (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 0);
  // Крутили Freeze Roll за это удержание — это не жест «рандомизировать все шаги».
  if (tapPressed && playPressed && isSequencerMain && !state.rollUsedThisHold) {
    if (!state.tapPlayLongPressActive) {
      state.tapPlayLongPressActive = true;
      state.tapPlayLongPressStart = millis();
      state.tapPlayLongPressTriggered = false;
      state.tapPlayLongPressFrameVisible = false;
    }
  } else {
    if (state.tapPlayLongPressActive) {
      state.tapPlayLongPressActive = false;
      state.tapPlayLongPressFrameVisible = false;
      state.displayDirty = true;
    }
  }
}

// ============================================================
// 10. ОБРАБОТКА ЭНКОДЕРА
// ============================================================
void handleEncoderDetent(int mov);

// Забирает все накопленные щелчки (4 перехода квадратуры на щелчок) и обрабатывает их по
// одному — пока кадр рисуется, их может набраться несколько, и ни один не должен теряться.
// Неполный щелчок остаётся на следующий раз. Чтение и вычитание — под запретом прерываний,
// иначе переход, пришедший между ними, пропал бы.
void handleEncoder() {
  noInterrupts();
  int detents = encoderTicks / 4;
  encoderTicks -= detents * 4;
  interrupts();
  if (detents == 0) return;
  state.displayDirty = true;
  int dir = (detents > 0) ? 1 : -1;
  for (int i = 0; i != detents; i += dir) handleEncoderDetent(dir);
}

void handleEncoderDetent(int mov) {
  bool tapPressed = (buttons[1].lastStable == LOW);

  // Пока зажат PLAY, энкодер управляет только Freeze Roll (во FREEZE), а параметры не
  // трогает — в том числе когда PLAY только что выключил режим или выбран BYPASS.
  if (buttons[0].lastStable == LOW) {
    if (state.bypassMode == BypassMode::FREEZE) rollTurn(mov);
    return;
  }

  // Зажатый энкодер + вращение. Сброс страницы — это удержание БЕЗ вращения, поэтому любой
  // поворот отменяет его отсчёт. На шагах секвенсора поворот двигает курсор шага (вправо —
  // вперёд, по кругу), а следующее нажатие не считается вторым кликом двойного.
  if (buttons[3].lastStable == LOW) {
    if (state.encLongPressActive) {
      state.encLongPressActive = false;
      state.encLongPressFrameVisible = false;
      state.displayDirty = true;
    }
    if (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 0) {
      uint8_t n = state.sequencerSteps;
      state.sequencerCursor = (uint8_t)((state.sequencerCursor + (mov > 0 ? 1 : n - 1)) % n);
      state.encSWLastPress = 0;
      state.encSWTripleCount = 0;
      state.displayDirty = true;
      return;
    }
  }

  // SEQUENCER main
  if (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 0) {
    int stepSize = tapPressed ? 12 : 1;
    mov *= stepSize;
    uint8_t p = SEQ_COL_ORDER[state.selectedParam]; // визуальная позиция -> индекс данных
    switch (p) {
      case 0: { int v = (int)state.steps[state.sequencerCursor].note + mov; state.steps[state.sequencerCursor].note = clampU8(v, 0, 127); break; }
      case 1: { int v = (int)state.steps[state.sequencerCursor].cc + mov; state.steps[state.sequencerCursor].cc = clampU8(v, 0, 127); break; }
      case 2: {
        int v = (int)state.steps[state.sequencerCursor].wavesIndex + mov;
        switch (state.seqDest) {
          case SeqDest::WAV: v = clampU8(v, 0, 4); break;
          case SeqDest::AMT: v = clampU8(v, 0, 127); break;
          case SeqDest::WTH: v = clampU8(v, 0, NUM_WEATHERS - 1); break;
        }
        state.steps[state.sequencerCursor].wavesIndex = (uint8_t)v;
        break;
      }
      case 3: { int idx = (int)state.steps[state.sequencerCursor].retrigIndex + mov; state.steps[state.sequencerCursor].retrigIndex = clampU8(idx, 0, 4); break; }
    }
    state.displayDirty = true;
    return;
  }

  // SEQUENCER setup
  if (state.currentPage == Page::SEQUENCER && state.subPageSequencer == 1) {
    // TAP+энкодер на SCALE — свинг (второе значение колонки, как MAX на CLAMP).
    if (tapPressed && state.selectedParam == 3) {
      state.sequencerSwing = clampU8((int)state.sequencerSwing + mov, 50, 75);
      state.displayDirty = true;
      return;
    }
    int stepSize = tapPressed ? 12 : 1;
    mov *= stepSize;
    switch (state.selectedParam) {
      // BPM редактируется вручную, только когда секвенсор не идёт от
      // внешнего MIDI-клока.
      case 0: if (!state.midiRunning) { int v = (int)state.sequencerBPM + mov; state.sequencerBPM = clampInt(v, 1, 300); } break;
      case 1: { int v = (int)state.sequencerSteps + mov; state.sequencerSteps = clampU8(v, 1, 16); if (state.sequencerCursor >= state.sequencerSteps) state.sequencerCursor = state.sequencerSteps - 1; if (state.sequencerPlayhead >= state.sequencerSteps) state.sequencerPlayhead = 0; break; }
      case 2: { if (state.midiLearnActive) break; int v = (int)state.sequencerCC + mov; state.sequencerCC = clampU8(v, 0, 127); break; }
      case 3: { int idx = (int)state.sequencerScaleIndex + mov; state.sequencerScaleIndex = clampU8(idx, 0, 3); break; }
    }
    state.displayDirty = true;
    return;
  }

  // STORM subpage (расширена для SUN)
  if (state.currentPage == Page::STORM && state.subPageStorm == 1) {
    if (state.weatherMode == WeatherMode::FOG) {
      // LFO параметры
      int stepSize = tapPressed ? 4 : 1;
      mov *= stepSize;
      switch (state.selectedParam) {
        case 0: { int v = (int)state.lfoType + mov; state.lfoType = clampU8(v, 0, 2); break; }
        case 1: { int v = (int)state.lfoShape + mov; state.lfoShape = clampInt(v, -128, 127); break; }
        case 2: { int v = (int)state.lfoPhase + mov; state.lfoPhase = clampInt(v, -128, 127); break; }
        case 3: { int v = (int)state.lfoGlide + mov; state.lfoGlide = clampU8(v, 0, 127); break; }
      }
    } else if (state.weatherMode == WeatherMode::SUN) {
      // Параметры SUN
      int stepSize = tapPressed ? 4 : 1;
      mov *= stepSize;
      switch (state.selectedParam) {
        case 0: { int v = (int)state.sunRflct + mov; state.sunRflct = clampU8(v, 0, 4); break; }
        case 1: { int v = (int)state.sunArp + mov; state.sunArp = clampU8(v, 0, 4); break; }
        case 2: { int v = (int)state.sunDflct + mov; state.sunDflct = clampU8(v, 0, 127); break; }
        case 3: { int v = (int)state.sunBias + mov; state.sunBias = clampInt(v, -63, 64); break; }
      }
    } else if (state.weatherMode == WeatherMode::SNOW) {
      // Параметры SNOW
      int stepSize = tapPressed ? 4 : 1;
      mov *= stepSize;
      switch (state.selectedParam) {
        case 0: { int v = (int)state.snowFlake + mov; state.snowFlake = clampU8(v, 3, 12); break; }
        case 1: { int v = (int)state.snowRotation + mov; state.snowRotation = clampU8(v, 0, 11); break; }
        case 2: { int v = (int)state.snowFrz + mov; state.snowFrz = clampU8(v, 0, 127); break; }
        case 3: { int v = (int)state.snowTime + mov; state.snowTime = clampInt(v, -63, 64); break; }
      }
    } else if (state.weatherMode == WeatherMode::RAIN) {
      // Параметры RAIN
      int stepSize = tapPressed ? 4 : 1;
      mov *= stepSize;
      switch (state.selectedParam) {
        case 0: { int v = (int)state.rainDrip + mov; state.rainDrip = clampU8(v, 0, 127); break; }
        case 1: { int v = (int)state.rainWet + mov; state.rainWet = clampU8(v, 0, 127); break; }
        case 2: { int v = (int)state.rainSplsh + mov; state.rainSplsh = clampU8(v, 0, 127); break; }
        case 3: { if (mov != 0) state.rainThunder = !state.rainThunder; break; }
      }
    } else if (state.weatherMode == WeatherMode::TWST) {
      // Параметры TWST; крупный шаг с TAP — только у GUST
      switch (state.selectedParam) {
        case 0: { int v = (int)state.twstDebr + mov; state.twstDebr = clampU8(v, 0, TWST_MAX_DEBR); break; }
        case 1: { int v = (int)state.twstRads + mov; state.twstRads = clampU8(v, 0, TWST_RADS - 1); break; }
        case 2: { int v = (int)state.twstScat + mov; state.twstScat = clampU8(v, 0, TWST_SCATS - 1); break; }
        case 3: { int v = (int)state.twstGust + mov * (tapPressed ? 4 : 1); state.twstGust = clampU8(v, 0, 127); break; }
      }
    } else {
      return;
    }
    state.needSaveStorm = true;
    state.displayDirty = true;
    return;
  }

  // CC subpage
  if (state.currentPage == Page::CC && state.subPageCC == 1) {
    int stepSize = tapPressed ? 4 : 1;
    mov *= stepSize;
    switch (state.selectedParam) {
      case 0: {
        if (mov != 0) {
          state.gateMode = !state.gateMode;  // LEN: LEG <-> GATE
          state.needSaveGlobal = true;
        }
        break;
      }
      case 1: {
        if (mov != 0) {
          // OFF не выбирается — это только BYPASS или FREEZE.
          state.selectedBypassMode = (state.selectedBypassMode == BypassMode::FREEZE)
            ? BypassMode::BYPASS : BypassMode::FREEZE;
          state.needSaveGlobal = true;
          state.displayDirty = true;
        }
        break;
      }
      case 2: {
        int v = (int)state.seqDest + mov;
        if (v < 0) v = 2;
        if (v > 2) v = 0;
        state.seqDest = (SeqDest)v;
        state.needSaveGlobal = true;
        break;
      }
      case 3: {
        if (mov != 0) {
          state.gfxEnabled = !state.gfxEnabled;
          state.needSaveGlobal = true;
        }
        break;
      }
    }
    state.displayDirty = true;
    return;
  }

  // MAIN / CC / STORM (основные подстраницы) и MAIN sub 1 – min/max. Крупный шаг ×12 с
  // TAP — только на STORM: на MAIN и CC TAP+энкодер правит второе значение колонки (номер
  // CC, Seq Trig), как MAX на CLAMP.
  int step = (tapPressed && state.currentPage == Page::STORM) ? 12 : 1;
  mov *= step;

  if (state.currentPage == Page::MAIN && state.subPageMain == 1) {
    if (tapPressed) {
      int v = state.params[state.selectedParam].max + mov;
      state.params[state.selectedParam].max = clampU8(v, state.params[state.selectedParam].min, 127);
    } else {
      int v = state.params[state.selectedParam].min + mov;
      state.params[state.selectedParam].min = clampU8(v, 0, state.params[state.selectedParam].max);
    }
    state.needSaveMinMax = true;
    state.displayDirty = true;
    return;
  }

  // Основные страницы
  switch (state.currentPage) {
    case Page::MAIN: {
      Param& p = state.params[state.selectedParam];
      if (tapPressed) {
        // TAP+энкодер — номер CC параметра (заморозка значения на него не влияет).
        p.cc = clampU8((int)p.cc + mov, 0, 127);
        state.needSaveCC = true;
      } else {
        if (state.frozen[state.selectedParam]) break;
        p.value = clampU8((int)p.value + mov, p.min, p.max);
        p.baseValue = p.value;
        sendParamCC(state.selectedParam);
      }
      state.displayDirty = true;
      break;
    }
    case Page::CC: {
      if (state.midiLearnActive) break; // ждём входящий CC — ручное редактирование не мешаем
      Param& p = state.params[state.selectedParam];
      if (tapPressed) {
        if (mov != 0) p.seqTrig = !p.seqTrig;
      } else {
        p.ch = clampU8((int)p.ch + mov, CH_NONE, 16);  // 0 = NO
      }
      state.needSaveCC = true;
      state.displayDirty = true;
      break;
    }
    case Page::STORM: {
      // Собственные флаги заморозки для AMT/WAV/WTH/ARM — не путать с
      // state.frozen[] (P1-4 на MAIN), т.к. selectedParam общий курсор.
      bool blocked = false;
      switch (state.selectedParam) {
        case 0: blocked = state.frozenAmt; break;
        case 1: blocked = state.frozenWav; break;
        case 2: blocked = state.frozenWth; break;
        case 3: blocked = state.frozenArm; break;
      }
      if (blocked) break;
      switch (state.selectedParam) {
        case 0: { int v = state.chaos + mov * 2; state.chaos = clampU8(v, 0, 100); break; }
        case 1: { int idx = (int)state.waveIntervalIndex + mov; state.waveIntervalIndex = clampU8(idx, 0, 4); break; }
        case 2: { int m = (int)state.weatherMode + mov; if (m < 0) m = 0; if (m > NUM_WEATHERS - 1) m = NUM_WEATHERS - 1; state.weatherMode = (WeatherMode)m; break; }
        case 3: { if (mov != 0) state.randomizerEnabled = !state.randomizerEnabled; break; }
      }
      state.needSaveStorm = true;
      state.displayDirty = true;
      break;
    }
    default: break;
  }
}

// ============================================================
// 11. ЛОГИКА СТРАНИЦ
// ============================================================
void randomizeCurrentPage() {
  switch (state.currentPage) {
    case Page::MAIN: {
      for (uint8_t i = 0; i < NUM_PARAMS; i++) {
        int v = random(state.params[i].min, state.params[i].max + 1);
        state.params[i].value = (uint8_t)v;
        state.params[i].baseValue = (uint8_t)v;
        sendParamCC(i);
      }
      state.displayDirty = true;
      break;
    }
    case Page::CC: {
      if (state.subPageCC == 0) {
        // Каналы 1..16 (без NO — случайно заглушённый параметр выглядел бы поломкой).
        for (uint8_t i = 0; i < NUM_PARAMS; i++) {
          state.params[i].ch = random(1, 17);
          state.params[i].seqTrig = random(0, 2);
        }
        state.needSaveCC = true;
      } else {
        state.gateMode = random(0, 2);
        state.selectedBypassMode = (random(0, 2) == 0) ? BypassMode::BYPASS : BypassMode::FREEZE;
        state.seqDest = (SeqDest)random(0, 3);
        state.gfxEnabled = random(0, 2);
        state.needSaveGlobal = true;
      }
      state.displayDirty = true;
      break;
    }
    case Page::STORM: {
      if (state.subPageStorm == 1) {
        if (state.weatherMode == WeatherMode::FOG) {
          state.lfoType = random(0, 3);
          state.lfoShape = random(-128, 128);
          state.lfoPhase = random(-128, 128);
          state.lfoGlide = random(0, 128);
        } else if (state.weatherMode == WeatherMode::SUN) {
          state.sunRflct = random(0, 5);  // 0..4
          state.sunArp = random(0, 5);    // 0..4 (OFF/Same/5th/Oct/2Oct)
          state.sunDflct = random(0, 128);
          state.sunBias = random(-63, 65);
        } else if (state.weatherMode == WeatherMode::SNOW) {
          state.snowFlake = random(3, 13);
          state.snowRotation = random(0, 12);
          state.snowFrz = random(0, 128);
          state.snowTime = random(-63, 65);
        } else if (state.weatherMode == WeatherMode::RAIN) {
          state.rainDrip = random(0, 128);
          state.rainWet = random(0, 128);
          state.rainSplsh = random(0, 128);
          state.rainThunder = random(0, 2);
        } else if (state.weatherMode == WeatherMode::TWST) {
          state.twstDebr = random(0, TWST_MAX_DEBR + 1);
          state.twstRads = random(0, TWST_RADS);
          state.twstScat = random(0, TWST_SCATS);
          state.twstGust = random(0, 128);
        }
        state.needSaveStorm = true;
      } else {
        if (!state.frozenAmt) state.chaos = random(0, 101);
        if (!state.frozenWav) state.waveIntervalIndex = random(0, 5);
        if (!state.frozenWth) state.weatherMode = (WeatherMode)random(0, NUM_WEATHERS);
        state.needSaveStorm = true;
      }
      state.displayDirty = true;
      break;
    }
    case Page::SEQUENCER: {
      if (state.subPageSequencer == 0) {
        uint8_t i = state.sequencerCursor;
        for (uint8_t p = 0; p < 4; p++) state.steps[i].active[p] = random(0, 2);
        // Нота — в пределах ±октавы от текущей, а не любая из 10 октав.
        state.steps[i].note = clampInt((int)state.steps[i].note + random(-12, 13), 0, 127);
        state.steps[i].cc = random(0, 128);
        switch (state.seqDest) {
          case SeqDest::WAV: state.steps[i].wavesIndex = random(0, 5); break;
          case SeqDest::AMT: state.steps[i].wavesIndex = random(0, 128); break;
          case SeqDest::WTH: state.steps[i].wavesIndex = random(0, NUM_WEATHERS); break;
        }
        state.steps[i].retrigIndex = random(0, 5);
      } else {
        // Темп не трогаем — на живом выступлении случайный BPM ломает всё вокруг.
        state.sequencerSteps = random(1, 17);
        state.sequencerSwing = random(50, 76);
        state.sequencerCC = random(0, 128);
        state.sequencerScaleIndex = random(0, 4);
        if (state.sequencerCursor >= state.sequencerSteps) state.sequencerCursor = state.sequencerSteps - 1;
        if (state.sequencerPlayhead >= state.sequencerSteps) state.sequencerPlayhead = 0;
        // сохранится в loop() через 2 с после последнего изменения
      }
      state.displayDirty = true;
      break;
    }
    default: break;
  }
}

void randomizeSequencerAll() {
  for (uint8_t step = 0; step < SEQUENCER_STEPS; step++) {
    for (uint8_t p = 0; p < 4; p++) state.steps[step].active[p] = random(0, 2);
    state.steps[step].note = clampInt((int)state.steps[step].note + random(-12, 13), 0, 127);
    state.steps[step].cc = random(0, 128);
    switch (state.seqDest) {
      case SeqDest::WAV: state.steps[step].wavesIndex = random(0, 5); break;
      case SeqDest::AMT: state.steps[step].wavesIndex = random(0, 128); break;
      case SeqDest::WTH: state.steps[step].wavesIndex = random(0, NUM_WEATHERS); break;
    }
    state.steps[step].retrigIndex = random(0, 5);
  }
  state.retrigLastTickGlobal = 0;
  for (uint8_t p = 0; p < 4; p++) {
    state.retriggerActive[p] = false;
    state.lastActive[p] = false;
    state.retriggerTime[p] = 0;
    state.triggerTime[p] = 0;
  }
  state.lastNote = 72;
  state.lastCC = 20;
  state.lastWavesIndex = 2;
  state.displayDirty = true;
  // сохранится в loop() через 2 с после последнего изменения
}

void resetToDefaults() {
  Page page = state.currentPage;
  uint8_t sub = 0;
  switch (page) {
    case Page::MAIN:
      sub = state.subPageMain;
      if (sub == 0) {
        for (uint8_t i = 0; i < NUM_PARAMS; i++) {
          state.params[i].value = 0;
          state.params[i].baseValue = 0;
          state.params[i].min = 0;
          state.params[i].max = 127;
          state.frozen[i] = false;
        }
        state.frozenActive = false;
        state.needSaveMinMax = true;
      } else if (sub == 1) {
        for (uint8_t i = 0; i < NUM_PARAMS; i++) {
          state.params[i].min = 0;
          state.params[i].max = 127;
        }
        state.needSaveMinMax = true;
      }
      break;
    case Page::CC:
      sub = state.subPageCC;
      if (sub == 0) {
        // Номера CC живут на MAIN (TAP-слой) и здесь не сбрасываются.
        for (uint8_t i = 0; i < NUM_PARAMS; i++) {
          state.params[i].ch = 1;
          state.params[i].seqTrig = true;
        }
        state.needSaveCC = true;
      } else if (sub == 1) {
        state.gateMode = false;
        if (state.bypassMode == BypassMode::FREEZE) exitGlobalFreeze();
        state.bypassMode = BypassMode::OFF;
        state.selectedBypassMode = BypassMode::FREEZE;
        state.seqDest = SeqDest::WAV;
        state.gfxEnabled = true;
        state.needSaveGlobal = true;
        state.iceEffectTime = millis();
      }
      break;
    case Page::STORM:
      sub = state.subPageStorm;
      if (sub == 0) {
        state.chaos = 0;
        state.waveIntervalIndex = 2;
        state.weatherMode = WeatherMode::SUN;
        state.randomizerEnabled = true;
        state.needSaveStorm = true;
      } else if (sub == 1) {
        if (state.weatherMode == WeatherMode::FOG) {
          state.lfoType = 0;
          state.lfoShape = 0;
          state.lfoPhase = 0;
          state.lfoGlide = 0;
          state.lfoPhaseAccum = 0.0f;
          state.lfoCurrentValue = 0.0f;
          state.lfoTargetValue = 0.0f;
        } else if (state.weatherMode == WeatherMode::SUN) {
          state.sunRflct = 0;
          state.sunArp = 0;
          state.sunDflct = 0;
          state.sunBias = 0;
          for (uint8_t i = 0; i < NUM_PARAMS; i++) {
            state.sunReflectLevel[i] = 0;
            stopSunArp(i);
          }
        } else if (state.weatherMode == WeatherMode::SNOW) {
          state.snowFlake = 8;
          state.snowRotation = 0;
          state.snowFrz = 0;
          state.snowTime = 0;
          // Гасим все заморозки, ещё активные из-за SNOW.
          for (uint8_t t = 0; t < SNOW_FREEZE_TARGETS; t++) {
            if (state.snowFreezeActive[t]) {
              setSnowTargetFrozen(t, false);
              state.snowFreezeActive[t] = false;
            }
          }
        } else if (state.weatherMode == WeatherMode::RAIN) {
          state.rainDrip = 0;
          state.rainWet = 114;
          state.rainSplsh = 0;
          state.rainThunder = false;
          for (uint8_t i = 0; i < NUM_PARAMS; i++) state.rainNextTick[i] = 0;
          state.rainStrikeActive = false;
        } else if (state.weatherMode == WeatherMode::TWST) {
          state.twstDebr = 0;
          state.twstRads = 0;
          state.twstScat = 0;
          state.twstGust = 0;
          for (uint8_t i = 0; i < NUM_PARAMS; i++) state.twstGustActive[i] = false;
        }
        state.needSaveStorm = true;
      }
      break;
    case Page::SEQUENCER:
      sub = state.subPageSequencer;
      if (sub == 0) {
        for (uint8_t step = 0; step < SEQUENCER_STEPS; step++) {
          for (uint8_t p = 0; p < 4; p++) state.steps[step].active[p] = false;
          state.steps[step].note = 72;
          state.steps[step].cc = 00;
          state.steps[step].wavesIndex = 2;
          state.steps[step].retrigIndex = 0;
        }
        state.retrigLastTickGlobal = 0;
        for (uint8_t p = 0; p < 4; p++) {
          state.retriggerActive[p] = false;
          state.lastActive[p] = false;
          state.retriggerTime[p] = 0;
          state.triggerTime[p] = 0;
        }
        state.lastNote = 72;
        state.lastCC = 00;
        state.lastWavesIndex = 2;
        // сохранится в loop() через 2 с после последнего изменения
      } else if (sub == 1) {
        state.sequencerSteps = 16;
        state.sequencerScaleIndex = 0;
        state.sequencerSwing = 50;
        state.sequencerCC = 00;
        state.sequencerBPM = 120;
        state.sequencerCursor = 0;
        state.sequencerPlayhead = 0;
        if (state.sequencerRunning) {
          seqNotesOff(true);
          if (!externalClockActive()) midiRealtime(0xFC);
        }
        state.sequencerRunning = false;
        state.sequencerStartPending = false;
        state.sequencerLastStepTick = 0;
        lastInternalTickMicros = 0;
        // сохранится в loop() через 2 с после последнего изменения
      }
      break;
    default: break;
  }
  state.displayDirty = true;
  state.iceEffectTime = millis();
}

void resetSequencerState() {
  state.stepFlashActive = false;
  state.stepFlashTime = 0;
  state.retrigLastTickGlobal = 0;
  for (uint8_t i = 0; i < 4; i++) {
    state.retriggerTime[i] = 0;
    state.lastActive[i] = false;
    state.retriggerActive[i] = false;
  }
  state.lastNote = 72;
  state.lastCC = 00;
  state.lastWavesIndex = 2;
  state.sequencerPlayhead = 0;
  state.sequencerDisplayStep = 0;
  state.sequencerLastStepTick = 0;
  state.sequencerStartPending = false;
  state.swingPending = false;
  state.seqStepCount = 0;
  lastInternalTickMicros = 0;
  state.displayDirty = true;
}

// ============================================================
// 12. ОТРИСОВКА
// ============================================================
void drawTextWithOutline(int16_t x, int16_t y, const char* text, uint16_t color, uint16_t outlineColor) {
  oled->setCursor(x-1, y); oled->setTextColor(outlineColor); oled->print(text);
  oled->setCursor(x+1, y); oled->print(text);
  oled->setCursor(x, y-1); oled->print(text);
  oled->setCursor(x, y+1); oled->print(text);
  oled->setCursor(x, y); oled->setTextColor(color); oled->print(text);
}

void drawDashedRect(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint16_t color) {
  for (uint8_t i=0; i<w; i+=2) { oled->drawPixel(x+i, y, color); oled->drawPixel(x+i, y+h-1, color); }
  for (uint8_t i=0; i<h; i+=2) { oled->drawPixel(x, y+i, color); oled->drawPixel(x+w-1, y+i, color); }
}

void drawDitherFill(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t fillPct, uint32_t time, uint8_t amt, bool invert=false) {
  if (fillPct==0 || fillPct>100) return;
  uint8_t rows = constrain((fillPct * h) / 100, 1, h);
  uint8_t startY = y + h - rows;
  float noiseAmt;
  if (amt < 30) noiseAmt = (amt / 30.0f) * 0.2f;
  else if (amt < 70) noiseAmt = 0.2f + (amt - 30) / 40.0f * 0.5f;
  else noiseAmt = 0.7f + (amt - 70) / 30.0f * 0.3f;
  uint16_t speed = constrain(150 - amt * 1.3f, 10, 150);
  uint8_t offset = (uint8_t)((time / speed) % 64);
  // Пороги не зависят от пикселя — считаем один раз на столбик, а не для каждого
  // из ~500 пикселей (у ESP32-C3 нет FPU, каждая операция float — программная).
  float density = fillPct / 100.0f;
  uint8_t patThreshold = (uint8_t)(56 * (1.0f - noiseAmt * 0.5f));
  uint8_t noiseThreshold = (uint8_t)(128 * (1.0f - noiseAmt * density));
  for (uint8_t dy=0; dy<rows; dy++) {
    uint8_t py = startY + dy;
    if (py >= y+h) break;
    for (uint8_t dx=0; dx<w; dx++) {
      uint8_t px = x + dx;
      if (px >= x+w) break;
      uint8_t noise = getNoise(px, py + time/100, time);
      uint8_t pat = bayer[(dy + offset) & 7][(dx + offset/4) & 7];
      bool white = false;
      if (amt == 0) white = true;
      else if (amt == 100) white = (noise < 128);
      else {
        if (pat < patThreshold) white = true;
        else if (noise < noiseThreshold) white = true;
      }
      if (white) oled->drawPixel(px, py, invert ? SSD1306_BLACK : SSD1306_WHITE);
    }
  }
}

void drawCornerCursor(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint16_t color) {
  for (uint8_t i=0; i<3; i++) {
    if (x+i < Display::W && y < Display::H) oled->drawPixel(x+i, y, color);
    if (x < Display::W && y+i < Display::H) oled->drawPixel(x, y+i, color);
    if (x+w-1-i < Display::W && y < Display::H) oled->drawPixel(x+w-1-i, y, color);
    if (x+w-1 < Display::W && y+i < Display::H) oled->drawPixel(x+w-1, y+i, color);
    if (x+i < Display::W && y+h-1 < Display::H) oled->drawPixel(x+i, y+h-1, color);
    if (x < Display::W && y+h-1-i < Display::H) oled->drawPixel(x, y+h-1-i, color);
    if (x+w-1-i < Display::W && y+h-1 < Display::H) oled->drawPixel(x+w-1-i, y+h-1, color);
    if (x+w-1 < Display::W && y+h-1-i < Display::H) oled->drawPixel(x+w-1, y+h-1-i, color);
  }
}

void drawWaveform(uint8_t x, uint8_t y, uint8_t w, uint8_t h, uint8_t type, int8_t shape, int8_t phase, uint32_t time, uint16_t color) {
  float phaseOffset = (phase / 127.0f) * 2.0f * 3.14159f;
  float ampScale = 0.7f;
  float prevVal = 0;
  for (uint8_t px=0; px<w; px++) {
    float t = (float)px / w;
    float p = t * 2.0f * 3.14159f + phaseOffset;
    float val = computeLFO(p, type, shape, 0) * ampScale;
    int py = y + h/2 - (int)(val * (h/2 - 1));
    if (py < y) py = y;
    if (py >= y+h) py = y+h-1;
    if (px == 0) oled->drawPixel(x+px, py, color);
    else {
      int prevPy = y + h/2 - (int)(prevVal * (h/2 - 1));
      if (prevPy < y) prevPy = y;
      if (prevPy >= y+h) prevPy = y+h-1;
      int minY = min(prevPy, py), maxY = max(prevPy, py);
      for (int lineY = minY; lineY <= maxY; lineY++) {
        if (lineY >= y && lineY < y+h) oled->drawPixel(x+px, lineY, color);
      }
    }
    prevVal = val;
  }
}

// ----- Погодные эффекты -----
void drawSeaLines(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  uint8_t yTop = (Display::H == 64 ? 23 : 7) + (int8_t)(animSin(time / 1200.0f) * 1.5);
  uint8_t yBottom = (Display::H == 64 ? 29 : 17) + (int8_t)(animCos(time / 1400.0f) * 1.5);
  // Порог по столбцу зависит только от x и AMT — таблица пересчитывается, лишь когда
  // меняется AMT. Фаза волны от времени одна на весь кадр.
  static uint8_t thresholds[Display::W];
  static int16_t thresholdsAmt = -1;
  if (thresholdsAmt != amt) {
    for (uint8_t x=0; x<Display::W; x++) {
      float fade = 1.0;
      if (x < 40) fade = (float)x / 40.0;
      else if (x > 88) fade = (float)(Display::W - x) / 40.0;
      if (fade < 0) fade = 0;
      thresholds[x] = (uint8_t)(30 + amt / 4 * fade);
    }
    thresholdsAmt = amt;
  }
  float wavePhase = time / 900.0f;
  for (uint8_t x=0; x<Display::W; x++) {
    int8_t waveOffset = (int8_t)(animSin(x * 0.15f + wavePhase) * 1.2);
    uint8_t y1 = yTop + waveOffset;
    uint8_t y2 = yBottom + waveOffset;
    uint8_t patTop = bayer[(y1 + time/60) & 7][(x + time/80) & 7];
    uint8_t patBottom = bayer[(y2 + time/70) & 7][(x + time/90) & 7];
    uint8_t threshold = thresholds[x];
    if (patTop < threshold && y1 < Display::H) oled->drawPixel(x, y1, color);
    if (patBottom < threshold && y2 < Display::H) oled->drawPixel(x, y2, color);
  }
}

void drawFog(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  uint8_t base = 12 + amt / 6;
  uint32_t slow = time / 4;
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  for (uint8_t layer=0; layer<1; layer++) {
    float sp = 0.4f + layer * 0.35f;
    int8_t ox = (int8_t)(animSin(slow / 3500.0f * sp + layer * 2) * (2 + layer * 2));
    int8_t oy = (int8_t)(animCos(slow / 4500.0f * sp + layer * 1.5) * (1 + layer));
    uint8_t dens = base + layer * 6;
    for (uint8_t dy=0; dy<16; dy++) {
      for (uint8_t dx=0; dx<Display::W; dx++) {
        uint8_t px = dx + ox, py = dy + oy + layer * 2 + 8;
        uint32_t h = px * 374761393 + py * 668265263 + slow / (250 + layer * 120) * 1274126177;
        h = (h ^ (h >> 13)) * 1274126177;
        if (((h ^ (h >> 16)) & 0xFF) < dens + layer * 8) {
          uint8_t pat = bayer[(py + slow / 250) & 7][(px + slow / 350) & 7];
          if (pat < 55) oled->drawPixel(dx, dy, color);
        }
      }
    }
  }
}

void drawSun(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  uint8_t sx=82, sy=3;
  uint8_t pulse = (uint8_t)(animSin(time / 3000.0f) * 1 + 2);
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  for (uint8_t i=0; i<6; i++) {
    float ang = (float)i / 6 * 2 * 3.14159f + time / 6000.0f;
    uint8_t len = 1 + pulse / 4;
    for (uint8_t j=0; j<len; j++) {
      uint8_t rx = sx + animCos(ang) * len * j / len;
      uint8_t ry = sy + animSin(ang) * len * j / len;
      uint8_t pat = bayer[(ry + time/300) & 7][(rx + time/400) & 7];
      if (pat < 15 + amt/15 && rx < Display::W && ry < Display::H) oled->drawPixel(rx, ry, color);
    }
  }
  for (int8_t dy=-2; dy<=2; dy++) {
    for (int8_t dx=-2; dx<=2; dx++) {
      if (dx*dx + dy*dy <= 4) {
        uint8_t px = sx+dx, py = sy+dy;
        uint8_t pat = bayer[(py + time/200) & 7][(px + time/250) & 7];
        if (pat < 40 + amt/12 && px < Display::W && py < Display::H) oled->drawPixel(px, py, color);
      }
    }
  }
}

// Молния: ломаная линия сверху экрана вниз, координаты берутся
// заново на каждый вызов — за ~120мс вспышки (rainStrikeActive)
// пара перерисовок даёт эффект мерцающего разряда, а не статичную
// картинку.
void drawLightning(bool bypass) {
  if (!state.rainThunder || !state.rainStrikeActive) return;
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  int16_t x = 20 + random(0, Display::W - 40);
  int16_t y = 0;
  for (uint8_t i = 0; i < 4; i++) {
    int16_t nx = constrain((int16_t)(x + random(-4, 5)), (int16_t)0, (int16_t)(Display::W - 1));
    int16_t ny = y + 4;
    oled->drawLine(x, y, nx, ny, color);
    x = nx; y = ny;
  }
}

void drawRain(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  uint8_t num = 10 + amt / 10;
  uint32_t fast = (time & 0x1FFFFFFF) * 8;
  uint32_t seed = fast / 50 + 12345;
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  for (uint8_t i=0; i<num; i++) {
    uint8_t r1 = (seed + i*31) & 0x0F, r2 = (seed + i*53) & 0x07;
    uint8_t sp = 10 + amt/5 + (r1 & 0x03);
    uint8_t px = i * (Display::W / num) + (fast/50 + i*7 + r1) % (Display::W / num);
    uint8_t py = (fast / 10 * sp / 3 + i*17 + r2) % 18;
    uint8_t len = 4 + (i % 4) + (r1 & 0x01);
    for (uint8_t j=0; j<len; j++) {
      uint8_t py2 = (py + j*2 + i*3) % 18;
      if (py2 < 16 && px < Display::W) {
        uint8_t pat = bayer[(py2 + fast/15) & 7][(px + fast/25) & 7];
        if (pat < 70 + amt/6) oled->drawPixel(px, py2, color);
      }
    }
  }
  if (amt > 20) {
    uint8_t splash = 3 + amt / 20;
    for (uint8_t i=0; i<splash; i++) {
      uint8_t sx = (fast / 30 + i*23) % Display::W;
      uint8_t pat = bayer[(15 + fast/25) & 7][(sx + fast/35) & 7];
      if (pat < 45 + amt/8 && sx < Display::W) {
        oled->drawPixel(sx, 15, color);
        if (pat < 30 && sx+1 < Display::W) oled->drawPixel(sx+1, 15, color);
      }
    }
  }
  drawLightning(bypass);
}

void drawSnow(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  // AMT ускоряет падение и увеличивает количество частиц.
  uint8_t num = 6 + amt / 7;
  uint32_t fall = (time * (25 + amt)) / 25;
  uint32_t seed = fall / 60 + 54321;
  for (uint8_t i=0; i<num; i++) {
    uint8_t r1 = (seed + i*29) & 0x0F, r2 = (seed + i*47) & 0x07;
    uint8_t fallSpeed = 6 + (r1 & 0x03);
    uint8_t px0 = i * (Display::W / num) + (r1 * 5) % (Display::W / num);
    int8_t drift = (int8_t)(animSin((fall / 500.0f) + i * 1.3f) * 2.5f);
    uint8_t px = (px0 + drift + Display::W) % Display::W;
    uint8_t py = ((fall / fallSpeed) + i*13 + r2) % 18;
    uint8_t pat = bayer[(py + fall/80) & 7][(px + fall/90) & 7];
    if (pat < 55 + amt/4) {
      oled->drawPixel(px, py, color);
      if (amt > 60 && pat < 15) oled->drawPixel(px+1, py, color);
    }
  }
}

// TWST: воронка — узкая внизу, широкая вверху, крутится (быстрее с AMT) и медленно гуляет
// по экрану; задняя сторона прорежена дизерингом. После каждого удара на входе от неё
// ~0,4 с разлетаются обломки.
void drawTwister(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  float t = time / 1000.0f;
  int16_t cx = 88 + (int16_t)(animSin(t * 0.3f) * 6.0f);
  float spin = t * (3.0f + amt / 25.0f);
  for (uint8_t y = 0; y < 17; y++) {
    float r = 1.0f + (16 - y) * 0.45f;
    int16_t bend = (int16_t)(animSin(t * 0.8f + y * 0.15f) * (16 - y) * 0.15f);
    for (uint8_t k = 0; k < 3; k++) {
      float a = spin + y * 0.45f + k * 2.094f;
      int16_t px = cx + bend + (int16_t)(animCos(a) * r);
      if (px < 0 || px >= Display::W) continue;
      bool front = animSin(a) > 0;
      if (front || bayer[y & 7][px & 7] < 24) oled->drawPixel(px, y, color);
    }
  }
  uint32_t since = millis() - state.twstHitTime;
  if (state.twstHitTime && since < 400) {
    int16_t d = 3 + since / 25;
    for (uint8_t i = 0; i < 6; i++) {
      float a = i * 1.047f + (state.twstHitTime % 7);
      int16_t px = cx + (int16_t)(animCos(a) * d * 1.6f);
      int16_t py = 8 + (int16_t)(animSin(a) * d * 0.5f);
      if (px >= 0 && px < Display::W && py >= 0 && py < 17) oled->drawPixel(px, py, color);
    }
  }
}

void drawWeather(uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  switch (state.weatherMode) {
    case WeatherMode::FOG:  drawFog(time, amt, bypass); break;
    case WeatherMode::SUN:  drawSun(time, amt, bypass); break;
    case WeatherMode::RAIN: drawRain(time, amt, bypass); break;
    case WeatherMode::SNOW: drawSnow(time, amt, bypass); break;
    case WeatherMode::TWST: drawTwister(time, amt, bypass); break;
  }
}

// Move the freshly painted weather band down by one SSD1306 page.
void placeWeatherBand(bool inverted) {
  if (Display::H == 32) return;
  uint8_t* frame = oled->getBuffer();
  memmove(frame + Display::W, frame, Display::W * 4);
  memset(frame, inverted ? 0xff : 0, Display::W);
}

// ----- Колонки -----
// Значок ноты 5×6 — у канала включён Seq Trig.
const uint8_t noteIcon[6] = {0b00110, 0b00101, 0b00100, 0b00100, 0b11100, 0b11100};

// Колонка канала на странице CC: номер канала (или NO) по центру, значок ноты в правом
// верхнем углу, если на этот канал идут ноты секвенсора.
void drawChannelColumn(uint8_t x, uint8_t ch, bool seqTrig, bool selected, bool bypass) {
  const uint8_t cw=Display::COL_W, my=Display::METER_Y, mh=Display::METER_H;
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  if (g_fillBackground) {
    uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
    oled->fillRect(x, my, cw, mh, bg);
  }
  if (selected) drawCornerCursor(x, my, cw, mh, fg);
  // Без паддинга — getTextBounds должен мерить реально видимую ширину,
  // иначе центрирование съезжает.
  char txt[4];
  if (ch == CH_NONE) strcpy(txt, "NO"); else sprintf(txt, "%u", ch);
  oled->setTextSize(1); oled->setTextColor(fg);
  int16_t x1,y1; uint16_t w,h;
  oled->getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
  oled->setCursor(x + (cw-w)/2, my + (mh-h)/2 + 1);
  oled->print(txt);
  if (seqTrig && ch != CH_NONE) {
    for (uint8_t r = 0; r < 6; r++)
      for (uint8_t c = 0; c < 5; c++)
        if (noteIcon[r] & (0x10 >> c)) oled->drawPixel(x + cw - 8 + c, my + 3 + r, fg);
  }
}

// isFrozen передаётся явно вызывающим — на STORM индекс колонки не
// совпадает с индексом в state.frozen[] (P1-4, только на MAIN).
void drawColumn(uint8_t x, uint8_t val, bool selected, uint32_t time, uint8_t amt, bool bypass, bool isFrozen) {
  const uint8_t cw=Display::COL_W, my=Display::METER_Y, mh=Display::METER_H;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  if (g_fillBackground) oled->fillRect(x, my, cw, mh, bg);
  uint8_t fillPct = map(val, 0, 127, 0, 100);
  if (fillPct > 0) drawDitherFill(x+1, my+1, cw-2, mh-2, fillPct, time, amt, bypass);
  if (selected) drawCornerCursor(x, my, cw, mh, fg);
  char txt[4]; sprintf(txt, "%d", val);
  oled->setTextSize(1);
  bool inv = fillPct > 50;
  uint16_t textColor = inv ? bg : fg;
  uint16_t outlineColor = inv ? fg : bg;
  int16_t x1,y1; uint16_t w,h;
  oled->getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
  drawTextWithOutline(x + (cw-w)/2, my + (mh-h)/2 + 1, txt, textColor, outlineColor);
  if (isFrozen) {
    uint32_t elapsed = millis() - state.iceEffectTime;
    uint8_t iceIntensity = (elapsed < 1000) ? map(elapsed % 200, 0, 200, 200, 50) : 200;
    uint16_t iceColor = fg;
    for (uint8_t dy=0; dy<mh; dy++) {
      for (uint8_t dx=0; dx<cw; dx++) {
        if (dx==0 || dx==cw-1 || dy==0 || dy==mh-1) {
          uint8_t pat = bayer[(dy + millis()/100) & 7][(dx + millis()/150) & 7];
          if (pat < (uint8_t)(iceIntensity / 4)) oled->drawPixel(x+dx, my+dy, iceColor);
        }
      }
    }
  }
}

void drawColumnText(uint8_t x, uint8_t val, const char* text, bool selected, uint32_t time, uint8_t amt, bool bypass, bool isFrozen) {
  const uint8_t cw=Display::COL_W, my=Display::METER_Y, mh=Display::METER_H;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  if (g_fillBackground) oled->fillRect(x, my, cw, mh, bg);
  uint8_t fillPct = map(val, 0, 127, 0, 100);
  if (fillPct > 0) drawDitherFill(x+1, my+1, cw-2, mh-2, fillPct, time, amt, bypass);
  if (selected) drawCornerCursor(x, my, cw, mh, fg);
  oled->setTextSize(1);
  bool inv = fillPct > 50;
  uint16_t textColor = inv ? bg : fg;
  uint16_t outlineColor = inv ? fg : bg;
  int16_t x1,y1; uint16_t w,h;
  oled->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  drawTextWithOutline(x + (cw-w)/2, my + (mh-h)/2 + 1, text, textColor, outlineColor);
  if (isFrozen) {
    uint32_t elapsed = millis() - state.iceEffectTime;
    uint8_t iceIntensity = (elapsed < 1000) ? map(elapsed % 200, 0, 200, 200, 50) : 200;
    uint16_t iceColor = fg;
    for (uint8_t dy=0; dy<mh; dy++) {
      for (uint8_t dx=0; dx<cw; dx++) {
        if (dx==0 || dx==cw-1 || dy==0 || dy==mh-1) {
          uint8_t pat = bayer[(dy + millis()/100) & 7][(dx + millis()/150) & 7];
          if (pat < (uint8_t)(iceIntensity / 4)) oled->drawPixel(x+dx, my+dy, iceColor);
        }
      }
    }
  }
}

void drawColumnMode(uint8_t x, const char* text, bool selected, uint32_t time, bool bypass, bool isFrozen) {
  const uint8_t cw=Display::COL_W, my=Display::METER_Y, mh=Display::METER_H;
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  if (selected) drawCornerCursor(x, my, cw, mh, fg);
  oled->setTextSize(1); oled->setTextColor(fg);
  int16_t x1,y1; uint16_t w,h;
  oled->getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
  oled->setCursor(x + (cw-w)/2, my + (mh-h)/2 + 1);
  oled->print(text);
  if (isFrozen) {
    uint32_t elapsed = millis() - state.iceEffectTime;
    uint8_t iceIntensity = (elapsed < 1000) ? map(elapsed % 200, 0, 200, 200, 50) : 200;
    uint16_t iceColor = fg;
    for (uint8_t dy=0; dy<mh; dy++) {
      for (uint8_t dx=0; dx<cw; dx++) {
        if (dx==0 || dx==cw-1 || dy==0 || dy==mh-1) {
          uint8_t pat = bayer[(dy + millis()/100) & 7][(dx + millis()/150) & 7];
          if (pat < (uint8_t)(iceIntensity / 4)) oled->drawPixel(x+dx, my+dy, iceColor);
        }
      }
    }
  }
}

void drawColumnYesNo(uint8_t x, bool stateVal, bool selected, uint32_t time, uint8_t amt, bool bypass, bool isFrozen) {
  const uint8_t cw=Display::COL_W, my=Display::METER_Y, mh=Display::METER_H;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  if (g_fillBackground) oled->fillRect(x, my, cw, mh, bg);
  if (stateVal) drawDitherFill(x+1, my+1, cw-2, mh-2, 100, time, amt, bypass);
  if (selected) drawCornerCursor(x, my, cw, mh, fg);
  const char* txt = stateVal ? "YES" : "NO";
  oled->setTextSize(1);
  uint16_t textColor = stateVal ? bg : fg;
  uint16_t outlineColor = stateVal ? fg : bg;
  int16_t x1,y1; uint16_t w,h;
  oled->getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
  drawTextWithOutline(x + (cw-w)/2, my + (mh-h)/2 + 1, txt, textColor, outlineColor);
  if (isFrozen) {
    uint32_t elapsed = millis() - state.iceEffectTime;
    uint8_t iceIntensity = (elapsed < 1000) ? map(elapsed % 200, 0, 200, 200, 50) : 200;
    uint16_t iceColor = fg;
    for (uint8_t dy=0; dy<mh; dy++) {
      for (uint8_t dx=0; dx<cw; dx++) {
        if (dx==0 || dx==cw-1 || dy==0 || dy==mh-1) {
          uint8_t pat = bayer[(dy + millis()/100) & 7][(dx + millis()/150) & 7];
          if (pat < (uint8_t)(iceIntensity / 4)) oled->drawPixel(x+dx, my+dy, iceColor);
        }
      }
    }
  }
}

// ----- Кораблик -----
const uint8_t sailboat[9][8] = {
  {0,0,0,0,0,0,0,0},{0,0,0,1,1,0,0,0},{0,0,0,1,1,1,0,0},
  {0,0,1,1,1,1,0,0},{0,1,0,1,1,1,0,0},{0,1,0,1,1,0,0,1},
  {1,1,1,1,1,1,1,1},{1,1,1,1,1,1,1,0},{0,1,1,1,1,1,0,0}
};
const uint8_t sailboatAlt[9][8] = {
  {0,0,0,0,0,0,0,0},{0,0,0,1,1,0,0,0},{0,0,0,1,1,1,0,0},
  {0,0,1,1,1,1,0,0},{0,1,0,0,1,1,0,0},{0,1,0,1,1,0,0,0},
  {1,1,1,1,1,1,1,1},{1,1,1,1,1,1,1,0},{0,1,1,1,1,1,0,0}
};

void drawSailboat(uint8_t x, uint8_t y, uint32_t time, uint8_t amt, bool bypass=false) {
  if (!state.gfxEnabled) return;
  bool alt = ((time / 400) & 1) == 0;
  const uint8_t (*boat)[8] = alt ? sailboatAlt : sailboat;
  float wave = 1.0f + (amt / 100.0f) * 0.8f;
  int8_t off = (int8_t)(animSin(time / 800.0f * wave) * 1.5);
  uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  for (uint8_t r=0; r<9; r++) {
    for (uint8_t c=0; c<8; c++) {
      if (boat[r][c]) {
        uint8_t px = x + c, py = y + r + (r>=8 ? off : 0);
        if (px < Display::W && py < Display::H) {
          uint8_t pat = bayer[(py + time/100) & 7][(px + time/50) & 7];
          if (pat < 56 || amt > 80) oled->drawPixel(px, py, color);
        }
      }
    }
  }
  if (amt > 60 && random(0,100) < ((amt-60)/40.0f)*30) {
    if (x+3 < Display::W) { oled->drawPixel(x+3, y, color); if (random(0,100)<50 && x+4<Display::W) oled->drawPixel(x+4, y, color); }
  }
}

// ----- Заголовок и страницы -----
const char* pageNames[] = {"Main", "MIDI", "Storm", ""};
const char* paramNames[4][4] = {
  {"P1","P2","P3","P4"},
  {"P1","P2","P3","P4"},
  {"AMT","WAV","WTH","ARM"},
  {"","","",""}
};

// Возвращает x, где закончился текст заголовка: кораблик встаёт не левее него.
uint8_t drawHeader(Page page, uint8_t sel, bool bypass=false) {
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  if (Display::H == 64) {
    const int bpm = externalClockActive() && state.bpm > 1 ? int(state.bpm + 0.5f) : state.sequencerBPM;
    char tempo[12];
    snprintf(tempo, sizeof(tempo), "%d", bpm);
    int tx = Display::W - 6 * strlen(tempo);
    drawTextWithOutline(tx, 0, tempo, fg, bg);
    if (state.sequencerRunning) oled->fillTriangle(tx-7, 0, tx-7, 6, tx-4, 3, fg);
    else oled->drawFastVLine(tx-6, 0, 7, fg);
    if (page == Page::SEQUENCER) {
      drawTextWithOutline(0, 0, "SEQUENCER", fg, bg);
      return 54;
    }
  }
  if (state.bypassMode == BypassMode::FREEZE && page != Page::SEQUENCER) {
    drawTextWithOutline(2, 2, "FROZEN", fg, bg);
    return 40;
  }
  // BYPASS ничего не морозит (движок работает как обычно), поэтому
  // не переворачивает цвета всей страницы — bypass здесь останется
  // false, и баннер рисуется обычными цветами.
  if (state.bypassMode == BypassMode::BYPASS && page != Page::SEQUENCER) {
    drawTextWithOutline(2, 2, "BYPASS", fg, bg);
    return 40;
  }
  uint8_t idx = (uint8_t)page;
  const char* pName = (Display::H == 64 && page == Page::MAIN) ? "MAIN" : pageNames[idx];
  const char* param;
  if (page == Page::STORM && state.subPageStorm == 1) {
    static const char* fogSubParams[4]  = {"TYPE","SHAPE","PHAS","GLIDE"};
    static const char* sunSubParams[4]  = {"RFLCT","ARP","DFLCT","BIAS"};
    static const char* snowSubParams[4] = {"FLAKE","ROTATE","FRZ","TIME"};
    static const char* rainSubParams[4] = {"DRIP","WET","SPLSH","THNDR"};
    static const char* twstSubParams[4] = {"DEBRIS","RADIUS","SCATTER","GUST"};
    switch (state.weatherMode) {
      case WeatherMode::SUN:  param = sunSubParams[sel]; break;
      case WeatherMode::SNOW: param = snowSubParams[sel]; break;
      case WeatherMode::RAIN: param = rainSubParams[sel]; break;
      case WeatherMode::TWST: param = twstSubParams[sel]; break;
      default:                param = fogSubParams[sel]; break;
    }
  } else if (page == Page::CC && state.subPageCC == 1) {
    static const char* ccSubParams[4] = {"NOTE LEN","BYPASS","SEQ DEST","GFX"};
    param = ccSubParams[sel];
  } else {
    param = paramNames[idx][sel];
  }
  int x = 0, y = 0;
  drawTextWithOutline(x, y, pName, fg, bg);
  x += strlen(pName)*6 + 2;
  drawTextWithOutline(x, y, " ", fg, bg);
  x += 4;
  char buf[16];
  strcpy(buf, param);
  if ((int)strlen(param)*6 > 128 - x - 40) {
    int max = (128 - x - 40) / 6 - 1;
    if (max > 1) { strncpy(buf, param, max); buf[max]=0; strcat(buf, "."); }
  }
  drawTextWithOutline(x, y, buf, fg, bg);
  x += strlen(buf)*6 + 2;
  if (Display::H == 64) return (uint8_t)x;
  // Позиция "S" считается относительно stateX/pageX ниже, чтобы не
  // пересекаться со счётчиком страниц "N/4".
  bool showSub = (page == Page::MAIN && state.subPageMain == 1) ||
                 (page == Page::CC && state.subPageCC == 1);
  if (page != Page::SEQUENCER) {
    char p[8]; sprintf(p, "%d/4", idx+1);
    int pageX = 128 - strlen(p)*6;
    const char* stateSymbol = state.sequencerRunning ? ">" : "|";
    int stateX = pageX - 8; if (stateX < 0) stateX = 0;
    drawTextWithOutline(stateX, y, stateSymbol, fg, bg);
    drawTextWithOutline(pageX, y, p, fg, bg);
    if (showSub) {
      int sX = stateX - 8; if (sX < 0) sX = 0;
      drawTextWithOutline(sX, y, "S", fg, bg);
    }
  } else if (showSub) {
    drawTextWithOutline(120, y, "S", fg, bg);
  }
  return (uint8_t)x;
}

// Лампа ударов ролла (7×7 справа от заголовка). Пока удар длиннее двух кадров экрана, она
// мигает честно — горит первую половину каждого удара. Быстрее экран мигать не успевает
// (вышел бы стробоскоп), и лампа переходит на дизеринг, заново случайный на каждом ударе;
// чем больше ударов приходится на кадр, тем мельче зерно: блоки 2×2 → шум по пикселю →
// шахматка, инвертирующаяся каждый кадр (самое быстрое мерцание, какое может экран).
// Пороги — от реального времени между кадрами, а не от заданной частоты обновления.
void drawRollLamp(uint8_t x, uint8_t y, uint16_t fg, uint32_t hitUs, uint8_t phase,
                  uint32_t hitNo, bool playing, bool killed) {
  static uint32_t lastFrameUs = 0;
  static uint8_t flip = 0;
  uint32_t now = micros();
  uint32_t frameUs = now - lastFrameUs;
  lastFrameUs = now;
  if (frameUs < 10000) frameUs = 10000;
  if (frameUs > 60000) frameUs = 60000;
  flip ^= 1;
  oled->drawRect(x, y, 7, 7, fg);
  if (killed) {   // kill: лампа перечёркнута, ударов нет
    oled->drawLine(x + 1, y + 1, x + 5, y + 5, fg);
    oled->drawLine(x + 5, y + 1, x + 1, y + 5, fg);
    return;
  }
  if (!playing || hitUs == 0) return;
  uint32_t perFrame10 = frameUs * 10 / hitUs;   // ударов за кадр × 10
  for (uint8_t dy = 0; dy < 5; dy++) {
    for (uint8_t dx = 0; dx < 5; dx++) {
      bool on;
      if (perFrame10 < 5) {
        on = phase < 128;
      } else if (perFrame10 < 30) {
        uint32_t gx = dx, gy = dy;
        if (perFrame10 < 15) { gx >>= 1; gy >>= 1; }
        uint32_t h = gx * 73856093u ^ gy * 19349663u ^ hitNo * 83492791u;
        h ^= h >> 13; h *= 0x5bd1e995u; h ^= h >> 15;
        on = h & 1;
      } else {
        on = (dx + dy + flip) & 1;
      }
      if (on) oled->drawPixel(x + 1 + dx, y + 1 + dy, fg);
    }
  }
}

// Окно Freeze Roll поверх любой страницы. Сверху «Freeze Roll», лампа ударов и размер (1/32).
// Ниже бар-тахометр: его длина — скорость (каждая ступень 1/4…1/128 удлиняет его на
// шестую), стрелка на конце плавно доезжает до новой ступени. Внутри бара — огибающие нот:
// каждая выходит из стрелки и уезжает влево, окно — одна доля, так что чем мельче размер,
// тем гуще зубцы; в GATE между ними паузы. Под баром шкала 4…128, текущая ступень
// инвертирована; ступени, которые MIDI-линия сейчас не успевает, приглушены.
void drawRollOverlay(bool bypass) {
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  const uint8_t bx = 3, by = 3, bw = Display::W - 6, bh = 26;
  oled->fillRect(bx - 1, by - 1, bw + 2, bh + 2, bg);
  oled->drawRect(bx, by, bw, bh, fg);
  oled->setTextSize(1);
  oled->setTextColor(fg);
  oled->setCursor(bx + 4, by + 2);
  oled->print("Freeze Roll");
  int16_t x1, y1; uint16_t w, h;
  oled->getTextBounds("Freeze Roll", 0, 0, &x1, &y1, &w, &h);
  const uint8_t lampX = bx + 4 + w + 2;
  if (rollStepEmpty()) {
    oled->getTextBounds("EMPTY", 0, 0, &x1, &y1, &w, &h);
    oled->setCursor(bx + (bw - w) / 2, by + 12);
    oled->print("EMPTY");
    return;
  }
  uint8_t eff = rollEffectiveIndex();

  // Стрелка доезжает плавно; если окно только что открылось — сразу на место.
  static float lvl = 0;
  static uint32_t lastDrawMs = 0;
  if (millis() - lastDrawMs > 200) lvl = eff;
  lastDrawMs = millis();
  lvl += ((float)eff - lvl) * 0.35f;

  // Позиция в 1/256 четверти такта Clock: целые такты от первого шага плюс доля текущего
  // по времени. Доля (24 такта) кратна интервалу любой ступени, поэтому огибающие можно
  // считать по остатку внутри доли и не бояться переполнения.
  bool playing = state.sequencerRunning && !state.sequencerStartPending;
  uint32_t period = tickPeriodUs();
  uint16_t q = rollQ[eff];
  uint32_t qU = (uint32_t)q * 256;
  const uint32_t BEAT_U = 24 * 1024;
  uint32_t ticks = state.midiTicks - state.seqOriginTick;
  uint32_t dt = micros() - state.lastTickMicros;
  uint32_t sub = (dt >= period) ? 1023 : dt * 1024 / period;
  uint32_t total = ticks * 1024 + sub;
  uint32_t base = (ticks % 24) * 1024 + sub;

  bool killed = state.rollKill;
  drawRollLamp(lampX, by + 2, fg, (uint32_t)q * period / 4, (base % qU) * 256 / qU,
               rollPosQ() / q, playing, killed);
  if (killed) {
    // KILL вместо размера — инвертированной плашкой.
    oled->getTextBounds("KILL", 0, 0, &x1, &y1, &w, &h);
    int16_t kx = bx + bw - 4 - w;
    oled->fillRect(kx - 2, by + 1, w + 3, 9, fg);
    oled->setTextColor(bg);
    oled->setCursor(kx, by + 2);
    oled->print("KILL");
    oled->setTextColor(fg);
  } else {
    oled->getTextBounds(rollNames[eff], 0, 0, &x1, &y1, &w, &h);
    oled->setCursor(bx + bw - 4 - w, by + 2);
    oled->print(rollNames[eff]);
  }

  const int16_t barX = bx + 5, barW = 112, top = by + 10, A = 7, bot = top + A - 1;
  auto levelX = [&](float l) -> int16_t { return barX + (int16_t)((l + 0.5f) * barW / 6.0f + 0.5f); };
  for (int16_t x = barX; x < barX + barW; x += 2) oled->drawPixel(x, bot + 1, fg);
  int16_t fx = levelX(lvl);
  if (playing) {
    uint32_t curSlot = total / qU;
    for (int16_t x = barX; x <= fx; x++) {
      uint32_t off = (uint32_t)(fx - x) * BEAT_U / barW;
      if (ticks < 24 && total < off) continue;   // в первой доле: до первого шага ударов не было
      // Kill: удар этого места прошёл заглушённым — вместо зубца тишина. Текущий удар
      // глушится сразу при нажатии, а «дыра» потом уезжает влево вместе с огибающими.
      uint32_t d = curSlot - (total - off) / qU;
      if ((d == 0 && killed) || (d < 64 && ((state.rollKillMask >> d) & 1))) continue;
      uint32_t l = ((base + BEAT_U - off) % qU) * 256 / qU;   // 0..255 внутри удара
      uint32_t e = state.gateMode ? (l < 128 ? 255 - 2 * l : 0) : 255 - l;
      uint8_t hgt = (e * A + 127) / 255;
      if (hgt) oled->drawFastVLine(x, bot - hgt + 1, hgt, fg);
    }
  }
  if (killed) {
    for (int16_t yy = top - 1; yy <= bot + 1; yy += 2) oled->drawPixel(fx + 1, yy, fg);
  } else {
    oled->drawFastVLine(fx + 1, top - 1, A + 2, fg);
  }

  // Шкала: подписи по центру своих ступеней, справа налево без наложений.
  int16_t lx[ROLL_STEPS];
  uint16_t lw[ROLL_STEPS];
  for (int8_t i = ROLL_STEPS - 1; i >= 0; i--) {
    oled->getTextBounds(rollLabels[i], 0, 0, &x1, &y1, &lw[i], &h);
    lx[i] = (i == ROLL_STEPS - 1) ? bx + bw - 4 - lw[i] : levelX(i) - lw[i] / 2;
    if (i < ROLL_STEPS - 1 && lx[i] > lx[i + 1] - (int16_t)lw[i] - 2) lx[i] = lx[i + 1] - lw[i] - 2;
    oled->drawPixel(levelX(i), bot + 1, fg);
  }
  uint8_t maxIdx = rollMaxIndex();
  for (uint8_t i = 0; i < ROLL_STEPS; i++) {
    if (i == eff) {
      oled->fillRect(lx[i] - 1, bot + 2, lw[i] + 1, 7, fg);
      oled->setTextColor(bg);
    } else {
      oled->setTextColor(fg);
    }
    oled->setCursor(lx[i], bot + 2);
    oled->print(rollLabels[i]);
    if (i > maxIdx) {  // недоступна сейчас — убрать каждый второй пиксель подписи
      for (int16_t yy = bot + 2; yy < bot + 9; yy++)
        for (int16_t xx = lx[i]; xx < lx[i] + (int16_t)lw[i]; xx++)
          if ((xx + yy) & 1) oled->drawPixel(xx, yy, bg);
    }
  }
}

// Конец кадра любой страницы: поверх всего — окно Freeze Roll, затем отправка на экран.
void finishFrame(bool bypass) {
  if (state.rollActive) drawRollOverlay(bypass);
  oled->flush();
}

// TAP держат дольше 200 мс — колонки показывают своё второе значение (номер CC, свинг).
// Короткие нажатия (двойной TAP — старт/стоп) подписи не переключают.
bool tapLayerShown() {
  return buttons[1].lastStable == LOW && millis() - buttons[1].lastChange > 200;
}

void drawMain(bool bypass) {
  g_fillBackground = false;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  oled->fillScreen(bg);
  uint32_t animTime = getAnimTime();
  uint8_t amt = state.chaos;
  drawSeaLines(animTime, amt, bypass);
  drawWeather(animTime, amt, bypass);
  placeWeatherBand(bypass);
  uint8_t hx = drawHeader(Page::MAIN, state.selectedParam, bypass);
  drawSailboat(Display::H == 64 ? 45 : (hx > 64 ? hx : 64), Display::H == 64 ? 23 : 0, animTime, amt, bypass);
  if (state.subPageMain == 0) {
    // Пока зажат TAP, энкодер правит номер CC — колонки подписаны номерами, а не значениями.
    bool showCC = tapLayerShown();
    for (uint8_t i=0; i<NUM_PARAMS; i++) {
      if (showCC) {
        char txt[6]; sprintf(txt, "CC%u", state.params[i].cc);
        drawColumnText(i*32, state.params[i].value, txt, state.selectedParam==i, animTime, amt, bypass, state.frozen[i]);
      } else {
        drawColumn(i*32, state.params[i].value, state.selectedParam==i, animTime, amt, bypass, state.frozen[i]);
      }
    }
  } else {
    for (uint8_t i=0; i<NUM_PARAMS; i++) {
      uint8_t x = i*32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) oled->fillRect(x, Display::METER_Y, Display::COL_W, Display::METER_H, fg);
      else oled->fillRect(x, Display::METER_Y, Display::COL_W, Display::METER_H, bg2);
      oled->setTextSize(1);
      oled->setTextColor(state.selectedParam == i ? bg2 : fg);
      oled->setCursor(x+2, Display::METER_Y+2); oled->print("mi");
      oled->setCursor(x+2, Display::METER_Y+Display::METER_H-10); oled->print("ma");
      char buf[4]; sprintf(buf, "%3d", state.params[i].min);
      oled->setCursor(x+14, Display::METER_Y+2); oled->print(buf);
      sprintf(buf, "%3d", state.params[i].max);
      oled->setCursor(x+14, Display::METER_Y+Display::METER_H-10); oled->print(buf);
      if (state.selectedParam == i) {
        // Подчёркнуто то, что правит энкодер: без TAP — min, с TAP — max. Цветом текста:
        // прежняя рамка цвета заливки была не видна и только стирала пиксели цифр.
        bool editMax = (buttons[1].lastStable == LOW);
        uint8_t yy = editMax ? Display::METER_Y+Display::METER_H-10 : Display::METER_Y+2;
        oled->drawFastHLine(x+14, yy+7, 17, bg2);
      }
    }
  }
  finishFrame(bypass);
}

// Прямоугольная плашка поверх страницы CC на время ожидания входящего
// MIDI Learn — "Waiting for midi data" в две строки (не влезает
// одной при 22 символах на 128px экране).
void drawMidiLearnBanner(bool bypass) {
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  // Рамка на 2px больше в каждом измерении (по 1px на сторону),
  // центр остался на месте.
  const uint8_t bx = 7, by = 5, bw = Display::W - 14, bh = Display::H - 10;
  oled->fillRect(bx, by, bw, bh, bg);
  oled->drawRect(bx, by, bw, bh, fg);
  oled->setTextSize(1);
  oled->setTextColor(fg);
  const char* line1 = "Waiting for";
  const char* line2 = "midi data";
  int16_t x1, y1; uint16_t w1, h1, w2, h2;
  oled->getTextBounds(line1, 0, 0, &x1, &y1, &w1, &h1);
  oled->getTextBounds(line2, 0, 0, &x1, &y1, &w2, &h2);
  // Обе строки центрируются как единый блок по вертикали.
  const uint8_t gap = 2;
  uint16_t blockH = h1 + gap + h2;
  int16_t textTop = by + ((int16_t)bh - (int16_t)blockH) / 2;
  oled->setCursor(bx + (bw - w1) / 2, textTop);
  oled->print(line1);
  oled->setCursor(bx + (bw - w2) / 2, textTop + h1 + gap);
  oled->print(line2);
}

void drawCC(bool bypass) {
  g_fillBackground = false;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  oled->fillScreen(bg);
  uint32_t animTime = getAnimTime();
  uint8_t amt = state.chaos;
  drawSeaLines(animTime, amt, bypass);
  drawWeather(animTime, amt, bypass);
  placeWeatherBand(bypass);
  uint8_t hx = drawHeader(Page::CC, state.selectedParam, bypass);
  drawSailboat(Display::H == 64 ? 45 : (hx > 64 ? hx : 64), Display::H == 64 ? 23 : 0, animTime, amt, bypass);
  if (state.subPageCC == 0) {
    for (uint8_t i=0; i<NUM_PARAMS; i++)
      drawChannelColumn(i*32, state.params[i].ch, state.params[i].seqTrig, state.selectedParam==i, bypass);
  } else {
    const char* labels[4] = {"LEN", "BYP", "DST", "GFX"};
    char values[4][8];
    sprintf(values[0], "%s", state.gateMode ? "GATE" : "LEG");
    sprintf(values[1], "%s", (state.selectedBypassMode == BypassMode::FREEZE) ? "FRZ" : "BYP");
    sprintf(values[2], "%s", seqDestNames[(uint8_t)state.seqDest]);
    sprintf(values[3], "%s", state.gfxEnabled ? "ON" : "OFF");
    for (uint8_t i=0; i<4; i++) {
      uint8_t x = i*32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) {
        oled->fillRect(x, Display::METER_Y, Display::COL_W, Display::METER_H, fg);
        oled->setTextColor(bg2);
      } else {
        oled->fillRect(x, Display::METER_Y, Display::COL_W, Display::METER_H, bg2);
        oled->setTextColor(fg);
      }
      oled->setTextSize(1);
      int16_t x1,y1; uint16_t w,h;
      oled->getTextBounds(labels[i], 0, 0, &x1, &y1, &w, &h);
      int labelX = x + (Display::COL_W - w) / 2;
      int labelY = Display::METER_Y + 1;
      oled->setCursor(labelX, labelY);
      oled->print(labels[i]);
      oled->getTextBounds(values[i], 0, 0, &x1, &y1, &w, &h);
      int valX = x + (Display::COL_W - w) / 2;
      int valY = Display::METER_Y + Display::METER_H - h - 1;
      oled->setCursor(valX, valY);
      oled->print(values[i]);
      if (state.selectedParam == i) {
        drawCornerCursor(x, Display::METER_Y, Display::COL_W, Display::METER_H, fg);
      }
    }
  }
  if (state.midiLearnActive) drawMidiLearnBanner(bypass);
  finishFrame(bypass);
}

// Одна снежинка: petals лучей из центра, у каждого луча — короткая
// боковая "веточка" примерно на середине. Число лучей визуально
// передаёт число шагов евклидового секвенсора (FLAKE, 3..12).
void drawSnowflakeSprite(int16_t cx, int16_t cy, uint8_t radius, uint8_t petals, uint16_t color) {
  oled->drawPixel(cx, cy, color);
  for (uint8_t i = 0; i < petals; i++) {
    float ang = (2.0f * 3.14159f * i) / petals - 3.14159f / 2.0f;
    float dx = cos(ang), dy = sin(ang);
    for (uint8_t r = 1; r <= radius; r++) {
      oled->drawPixel(cx + (int16_t)lroundf(dx * r), cy + (int16_t)lroundf(dy * r), color);
    }
    float branchR = radius * 0.55f;
    float bx = cx + dx * branchR, by = cy + dy * branchR;
    float perpX = -dy, perpY = dx;
    oled->drawPixel((int16_t)lroundf(bx + perpX), (int16_t)lroundf(by + perpY), color);
    oled->drawPixel((int16_t)lroundf(bx - perpX), (int16_t)lroundf(by - perpY), color);
  }
}

// Пиктограмма RFLCT: стопка прямоугольников, "убегающих" по диагонали
// назад-вправо-вниз, как эхо-повторы. count = state.sunRflct (0..4):
// count=0 — один сплошной прямоугольник (источник, без отражений);
// иначе к нему добавляются count контурных прямоугольников позади —
// каждое следующее "эхо" на step пикселей дальше от источника.
void drawEchoRectSprite(int16_t cx, int16_t cy, uint8_t count, uint16_t color) {
  const uint8_t rw = 7, rh = 5, step = 2;
  int16_t stackW = rw + (int16_t)count * step;
  int16_t stackH = rh + (int16_t)count * step;
  int16_t originX = cx - stackW / 2;
  int16_t originY = cy - stackH / 2;
  for (int8_t r = count; r >= 1; r--) {
    oled->drawRect(originX + r * step, originY + r * step, rw, rh, color);
  }
  oled->fillRect(originX, originY, rw, rh, color);
}

// Пиктограмма DEBR: точка удара в центре и count осколков (0..8) вокруг неё, на разном
// расстоянии — как разлетевшиеся обломки.
void drawDebrisSprite(int16_t cx, int16_t cy, uint8_t count, uint16_t color) {
  static const int8_t pts[TWST_MAX_DEBR][2] = {
    {-5, -2}, {5, 1}, {-2, 3}, {3, -3}, {-7, 2}, {8, -2}, {1, 4}, {-4, -4}
  };
  oled->fillRect(cx - 1, cy - 1, 2, 2, color);
  for (uint8_t i = 0; i < count && i < TWST_MAX_DEBR; i++)
    oled->drawPixel(cx + pts[i][0], cy + pts[i][1], color);
}

// Пиктограмма DRIP: круги на воде. Точка падения капли в центре,
// плюс кольца — число колец растёт вместе со значением (0..127).
void drawRippleSprite(int16_t cx, int16_t cy, uint8_t value, uint16_t color) {
  oled->fillCircle(cx, cy, 1, color);
  uint8_t rings = map(value, 0, 127, 0, 4);
  for (uint8_t r = 1; r <= rings; r++) {
    oled->drawCircle(cx, cy, r * 2 + 1, color);
  }
}

void drawStorm(bool bypass) {
  g_fillBackground = false;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  oled->fillScreen(bg);
  uint32_t animTime = getAnimTime();
  uint8_t amt = state.chaos;
  drawSeaLines(animTime, amt, bypass);
  drawWeather(animTime, amt, bypass);
  placeWeatherBand(bypass);
  uint8_t hx = drawHeader(Page::STORM, state.selectedParam, bypass);
  drawSailboat(Display::H == 64 ? 45 : (hx > 64 ? hx : 64), Display::H == 64 ? 23 : 0, animTime, amt, bypass);
  drawColumn(0, map(state.chaos, 0, 100, 0, 127), state.selectedParam==0, animTime, amt, bypass, state.frozenAmt);
  uint8_t interval = waveIntervals[state.waveIntervalIndex];
  uint32_t currentPos = state.midiTicks % interval;
  uint8_t wavFill = map(currentPos, 0, interval, 0, 127);
  drawColumnText(32, wavFill, waveIntervalNames[state.waveIntervalIndex], state.selectedParam==1, animTime, amt, bypass, state.frozenWav);
  const char* wthText = ((uint8_t)state.weatherMode < NUM_WEATHERS) ? weatherNames[(uint8_t)state.weatherMode] : "---";
  // Индикация пульсации евклидового секвенсора SNOW — вспышка
  // снежинки за баром WEATHER. drawColumnMode ничего не заливает под
  // собой (в отличие от других колонок), так что вспышка остаётся
  // видна позади текста/курсора, а не перекрывается им. Видна только
  // в режиме SNOW и только в момент "хита" (см. processSnowSequencer).
  if (state.weatherMode == WeatherMode::SNOW && state.snowPulseActive) {
    uint16_t pulseColor = bypass ? SSD1306_BLACK : SSD1306_WHITE;
    int16_t cx = 64 + Display::COL_W / 2;
    int16_t cy = Display::METER_Y + Display::METER_H / 2;
    drawSnowflakeSprite(cx, cy, 9, state.snowFlake, pulseColor);
  }
  drawColumnMode(64, wthText, state.selectedParam==2, animTime, bypass, state.frozenWth);
  drawColumnYesNo(96, state.randomizerEnabled, state.selectedParam==3, animTime, amt, bypass, state.frozenArm);
  finishFrame(bypass);
}

void drawStormSubpage(bool bypass) {
  g_fillBackground = false;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  oled->fillScreen(bg);
  uint32_t animTime = getAnimTime();
  uint8_t amt = state.chaos;
  drawSeaLines(animTime, amt, bypass);
  drawWeather(animTime, amt, bypass);
  placeWeatherBand(bypass);
  uint8_t hx = drawHeader(Page::STORM, state.selectedParam, bypass);
  drawSailboat(Display::H == 64 ? 45 : (hx > 64 ? hx : 64), Display::H == 64 ? 23 : 0, animTime, amt, bypass);

  if (state.weatherMode == WeatherMode::FOG) {
    // Унифицировано с SUN/SNOW/RAIN: выбранная колонка заливается
    // инвертированным фоном целиком (а не только уголки курсора).
    const uint8_t my = Display::METER_Y;
    const uint8_t mh = Display::METER_H;
    for (uint8_t i = 0; i < 4; i++) {
      uint8_t x = i * 32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) {
        oled->fillRect(x, my, Display::COL_W, mh, fg);
        oled->setTextColor(bg2);
      } else {
        oled->fillRect(x, my, Display::COL_W, mh, bg2);
        oled->setTextColor(fg);
      }
      oled->setTextSize(1);
      uint16_t contentColor = (state.selectedParam == i) ? bg2 : fg;
      if (i == 0) {
        // Форма волны сама себя объясняет — подпись не нужна.
        drawWaveform(x, my, Display::COL_W, mh, state.lfoType, state.lfoShape, state.lfoPhase, animTime, contentColor);
      } else if (i == 1 || i == 2) {
        const char* lbl = (i == 1) ? "SHAPE" : "PHASE";
        char buf[5];
        sprintf(buf, "%d", (i == 1) ? state.lfoShape : state.lfoPhase);
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(lbl, 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(lbl);
        oled->getTextBounds(buf, 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + mh - h - 1);
        oled->print(buf);
      } else if (i == 3) {
        const char* lbl = "GLIDE";
        char buf[4];
        sprintf(buf, "%d", state.lfoGlide);
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(lbl, 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(lbl);
        oled->getTextBounds(buf, 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + mh - h - 1);
        oled->print(buf);
      }
      if (state.selectedParam == i) drawCornerCursor(x, my, Display::COL_W, mh, fg);
    }
  } else if (state.weatherMode == WeatherMode::SUN) {
    const char* labels[4] = {"RFLCT", "ARP", "DFLCT", "BIAS"};
    char values[4][8];
    sprintf(values[1], "%s", sunArpNames[state.sunArp]);
    sprintf(values[2], "%d", state.sunDflct);
    sprintf(values[3], "%d", state.sunBias);

    const uint8_t my = Display::METER_Y;
    const uint8_t mh = Display::METER_H;
    for (uint8_t i = 0; i < 4; i++) {
      uint8_t x = i * 32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) {
        oled->fillRect(x, my, Display::COL_W, mh, fg);
        oled->setTextColor(bg2);
      } else {
        oled->fillRect(x, my, Display::COL_W, mh, bg2);
        oled->setTextColor(fg);
      }
      oled->setTextSize(1);
      if (i == 0) {
        // RFLCT: вместо числа — пиктограмма из прямоугольников,
        // "убегающих" по диагонали как эхо-повторы (0..4 штуки).
        uint16_t iconColor = (state.selectedParam == i) ? bg2 : fg;
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(labels[0], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(labels[0]);
        int16_t cx = x + Display::COL_W / 2;
        int16_t cy = my + 1 + h + 1 + (mh - (h + 2)) / 2;
        drawEchoRectSprite(cx, cy, state.sunRflct, iconColor);
      } else {
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(labels[i], 0, 0, &x1, &y1, &w, &h);
        int labelX = x + (Display::COL_W - w) / 2;
        int labelY = my + 1;
        oled->setCursor(labelX, labelY);
        oled->print(labels[i]);
        oled->getTextBounds(values[i], 0, 0, &x1, &y1, &w, &h);
        int valX = x + (Display::COL_W - w) / 2;
        int valY = my + mh - h - 1;
        oled->setCursor(valX, valY);
        oled->print(values[i]);
      }
      if (state.selectedParam == i) {
        drawCornerCursor(x, my, Display::COL_W, mh, fg);
      }
    }
  } else if (state.weatherMode == WeatherMode::SNOW) {
    const char* labels[4] = {"FLAKE", "ROTATE", "FRZ", "TIME"};
    char values[4][8];
    sprintf(values[0], "%d", state.snowFlake);
    sprintf(values[1], "%d", state.snowRotation);
    sprintf(values[2], "%d", state.snowFrz);
    sprintf(values[3], "%d", state.snowTime);

    const uint8_t my = Display::METER_Y;
    const uint8_t mh = Display::METER_H;
    for (uint8_t i = 0; i < 4; i++) {
      uint8_t x = i * 32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) {
        oled->fillRect(x, my, Display::COL_W, mh, fg);
        oled->setTextColor(bg2);
      } else {
        oled->fillRect(x, my, Display::COL_W, mh, bg2);
        oled->setTextColor(fg);
      }
      oled->setTextSize(1);
      uint16_t dotColor = (state.selectedParam == i) ? bg2 : fg;

      if (i == 0) {
        // FLAKE: одна снежинка, число лучей = число шагов секвенсора (3..12).
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(values[0], 0, 0, &x1, &y1, &w, &h);
        uint8_t valueY = my + mh - h - 1;
        int16_t cx = x + Display::COL_W / 2;
        int16_t cy = my + 2 + (valueY - (my + 2)) / 2;
        drawSnowflakeSprite(cx, cy, 5, state.snowFlake, dotColor);
        oled->setCursor(x + (Display::COL_W - w) / 2, valueY);
        oled->print(values[0]);
      } else {
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(labels[i], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(labels[i]);
        oled->getTextBounds(values[i], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + mh - h - 1);
        oled->print(values[i]);
      }
      if (state.selectedParam == i) drawCornerCursor(x, my, Display::COL_W, mh, fg);
    }
  } else if (state.weatherMode == WeatherMode::RAIN) {
    const char* labels[4] = {"DRIP", "WET", "SPLSH", "THNDR"};
    char values[4][8];
    sprintf(values[1], "%d", state.rainWet);
    sprintf(values[2], "%d", state.rainSplsh);

    const uint8_t my = Display::METER_Y;
    const uint8_t mh = Display::METER_H;
    for (uint8_t i = 0; i < 4; i++) {
      uint8_t x = i * 32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) {
        oled->fillRect(x, my, Display::COL_W, mh, fg);
        oled->setTextColor(bg2);
      } else {
        oled->fillRect(x, my, Display::COL_W, mh, bg2);
        oled->setTextColor(fg);
      }
      oled->setTextSize(1);
      if (i == 0) {
        // DRIP: вместо числового бара — круги на воде (рябь), число
        // колец растёт вместе со значением.
        uint16_t iconColor = (state.selectedParam == i) ? bg2 : fg;
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(labels[0], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(labels[0]);
        int16_t cx = x + Display::COL_W / 2;
        int16_t cy = my + 1 + h + 1 + (mh - (h + 2)) / 2;
        drawRippleSprite(cx, cy, state.rainDrip, iconColor);
      } else if (i == 3) {
        // THNDR: простой вкл/выкл-переключатель, как ARM на STORM.
        const char* txt = state.rainThunder ? "ON" : "OFF";
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(labels[3], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(labels[3]);
        oled->getTextBounds(txt, 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + mh - h - 1);
        oled->print(txt);
      } else {
        int16_t x1, y1; uint16_t w, h;
        oled->getTextBounds(labels[i], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
        oled->print(labels[i]);
        oled->getTextBounds(values[i], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + mh - h - 1);
        oled->print(values[i]);
      }
      if (state.selectedParam == i) drawCornerCursor(x, my, Display::COL_W, mh, fg);
    }
  } else if (state.weatherMode == WeatherMode::TWST) {
    const char* labels[4] = {"DEBR", "RADS", "SCAT", "GUST"};
    char values[4][8];
    sprintf(values[1], "%s", twstRadsNames[state.twstRads]);
    sprintf(values[2], "%s", twstScatNames[state.twstScat]);
    sprintf(values[3], "%d", state.twstGust);

    const uint8_t my = Display::METER_Y;
    const uint8_t mh = Display::METER_H;
    for (uint8_t i = 0; i < 4; i++) {
      uint8_t x = i * 32;
      uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
      uint16_t bg2 = bypass ? SSD1306_WHITE : SSD1306_BLACK;
      if (state.selectedParam == i) {
        oled->fillRect(x, my, Display::COL_W, mh, fg);
        oled->setTextColor(bg2);
      } else {
        oled->fillRect(x, my, Display::COL_W, mh, bg2);
        oled->setTextColor(fg);
      }
      oled->setTextSize(1);
      int16_t x1, y1; uint16_t w, h;
      oled->getTextBounds(labels[i], 0, 0, &x1, &y1, &w, &h);
      oled->setCursor(x + (Display::COL_W - w) / 2, my + 1);
      oled->print(labels[i]);
      if (i == 0) {
        // DEBR: вместо числа — точка удара и столько осколков вокруг, сколько их летит.
        uint16_t iconColor = (state.selectedParam == i) ? bg2 : fg;
        int16_t cx = x + Display::COL_W / 2;
        int16_t cy = my + 1 + h + 1 + (mh - (h + 2)) / 2;
        drawDebrisSprite(cx, cy, state.twstDebr, iconColor);
      } else {
        oled->getTextBounds(values[i], 0, 0, &x1, &y1, &w, &h);
        oled->setCursor(x + (Display::COL_W - w) / 2, my + mh - h - 1);
        oled->print(values[i]);
      }
      if (state.selectedParam == i) drawCornerCursor(x, my, Display::COL_W, mh, fg);
    }
  } else {
    oled->setTextSize(1);
    oled->setTextColor(bypass ? SSD1306_BLACK : SSD1306_WHITE);
    oled->setCursor(10, 16);
    oled->print("Coming soon...");
  }
  finishFrame(bypass);
}

void drawSequencer(bool bypass) {
  g_fillBackground = true;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  oled->fillScreen(bg);
  uint32_t animTime = getAnimTime();
  uint8_t amt = state.chaos;
  drawWeather(animTime, amt, bypass);
  placeWeatherBand(bypass);
  drawHeader(Page::SEQUENCER, state.selectedParam, bypass);
  const uint8_t cellSize=7, spacing=1, total=cellSize+spacing;
  uint8_t startX = (Display::W - SEQUENCER_STEPS * total) / 2;
  uint8_t y = Display::H == 64 ? 26 : 3;
  bool flashNow = state.stepFlashActive && (millis() - state.stepFlashTime < 100);
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  for (uint8_t step=0; step<state.sequencerSteps; step++) {
    uint8_t x = startX + step * total;
    // Верхний ряд показывает активность той же колонки, что выбрана
    // внизу — переводим визуальную позицию в индекс данных так же,
    // как и везде на этой странице (см. SEQ_COL_ORDER).
    bool active = state.steps[step].active[SEQ_COL_ORDER[state.selectedParam]];
    bool isPlayhead = (step == state.sequencerDisplayStep);
    bool isCursor = (step == state.sequencerCursor);
    if (Display::H == 64 && isPlayhead && state.sequencerRunning)
      oled->fillTriangle(x + 1, y - 5, x + 5, y - 5, x + 3, y - 3, fg);
    if (isPlayhead && flashNow) oled->fillRect(x, y, cellSize, cellSize, fg);
    else oled->fillRect(x, y, cellSize, cellSize, active ? fg : bg);
    if (bypass) drawDashedRect(x, y, cellSize, cellSize, fg);
    else oled->drawRect(x, y, cellSize, cellSize, fg);
    if (isPlayhead && !flashNow) {
      if (active) oled->drawRect(x+1, y+1, cellSize-2, cellSize-2, fg);
      else {
        for (uint8_t i=0; i<cellSize; i+=2) {
          oled->drawPixel(x+i, y, fg); oled->drawPixel(x+i, y+cellSize-1, fg);
          oled->drawPixel(x, y+i, fg); oled->drawPixel(x+cellSize-1, y+i, fg);
        }
      }
    }
    if (isCursor) oled->fillRect(x+2, y+2, 3, 3, active ? bg : fg);
  }
  const uint8_t my=Display::H == 64 ? 38 : 11, mh=Display::H == 64 ? 26 : Display::METER_H;
  const char* columnLabels[4] = {"NOTE", "CC", seqDestNames[(uint8_t)state.seqDest], "RTRG"};
  uint8_t noteVal = state.steps[state.sequencerCursor].note;
  uint8_t ccVal = state.steps[state.sequencerCursor].cc;
  uint8_t destVal = state.steps[state.sequencerCursor].wavesIndex;
  uint8_t retrigVal = state.steps[state.sequencerCursor].retrigIndex;
  char noteText[6]; midiNoteToString(noteVal, noteText);
  char ccText[4]; sprintf(ccText, "%d", ccVal);
  char destText[8];
  switch (state.seqDest) {
    case SeqDest::WAV: {
      uint8_t idx = constrain(destVal, 0, 4);
      strcpy(destText, waveIntervalNames[idx]);
      break;
    }
    case SeqDest::AMT: {
      sprintf(destText, "%d", destVal);
      break;
    }
    case SeqDest::WTH: {
      uint8_t w = constrain(destVal, 0, NUM_WEATHERS - 1);
      strcpy(destText, weatherNames[w]);
      break;
    }
  }
  char retrigText[6]; strcpy(retrigText, retrigNames[retrigVal]);
  const char* texts[4] = {noteText, ccText, destText, retrigText};

  for (uint8_t i=0; i<4; i++) {
    uint8_t p = SEQ_COL_ORDER[i]; // визуальная позиция i -> индекс данных p
    uint8_t x = i*32;
    bool triggerActive = state.steps[state.sequencerCursor].active[p];
    oled->fillRect(x, my, Display::COL_W, mh, triggerActive ? fg : bg);
    uint32_t elapsed = millis() - state.triggerTime[p];
    if (elapsed < 150) {
      uint8_t alpha = map(elapsed, 0, 150, 255, 0);
      uint16_t frameColor = triggerActive ? bg : fg;
      uint8_t threshold = map(alpha, 0, 255, 80, 20);
      for (uint8_t dy=0; dy<mh; dy++) {
        for (uint8_t dx=0; dx<Display::COL_W; dx++) {
          if (dx==0 || dx==Display::COL_W-1 || dy==0 || dy==mh-1) {
            uint8_t pat = bayer[(dy + millis()/100) & 7][(dx + millis()/150) & 7];
            if (pat < threshold) oled->drawPixel(x+dx, my+dy, frameColor);
          }
        }
      }
    }
    uint8_t retrigIdx = state.steps[state.sequencerCursor].retrigIndex;
    if (retrigIdx > 0) {
      uint32_t retrigElapsed = millis() - state.retriggerTime[p];
      if (retrigElapsed < 80) {
        uint8_t alpha = map(retrigElapsed, 0, 80, 255, 0);
        uint16_t frameColor = triggerActive ? bg : fg;
        uint8_t threshold = map(alpha, 0, 255, 60, 15);
        for (uint8_t dy=0; dy<mh; dy++) {
          for (uint8_t dx=0; dx<Display::COL_W; dx++) {
            if (dx==0 || dx==Display::COL_W-1 || dy==0 || dy==mh-1) {
              if ((dx+dy)%2==0) {
                uint8_t pat = bayer[(dy + millis()/100) & 7][(dx + millis()/150) & 7];
                if (pat < threshold) oled->drawPixel(x+dx, my+dy, frameColor);
              }
            }
          }
        }
      }
    }
    if (state.selectedParam == i) drawCornerCursor(x, my, Display::COL_W, mh, triggerActive ? bg : fg);
    oled->setTextSize(1);
    uint16_t textColor = triggerActive ? bg : fg;
    uint16_t outlineColor = triggerActive ? fg : bg;
    int16_t x1,y1; uint16_t w,h;
    oled->getTextBounds(columnLabels[p], 0, 0, &x1, &y1, &w, &h);
    drawTextWithOutline(x + (Display::COL_W-w)/2, my+2, columnLabels[p], textColor, outlineColor);
    oled->getTextBounds(texts[p], 0, 0, &x1, &y1, &w, &h);
    drawTextWithOutline(x + (Display::COL_W-w)/2, my + mh - h - 1, texts[p], textColor, outlineColor);
  }
  finishFrame(bypass);
}

void drawSequencerSetup(bool bypass) {
  g_fillBackground = true;
  uint16_t bg = bypass ? SSD1306_WHITE : SSD1306_BLACK;
  oled->fillScreen(bg);
  uint32_t animTime = getAnimTime();
  uint8_t amt = state.chaos;
  drawWeather(animTime, amt, bypass);
  placeWeatherBand(bypass);
  drawHeader(Page::SEQUENCER, state.selectedParam, bypass);
  const uint8_t cellSize=7, spacing=1, total=cellSize+spacing;
  uint8_t startX = (Display::W - SEQUENCER_STEPS * total) / 2;
  uint8_t y = Display::H == 64 ? 26 : 3;
  bool flashNow = state.stepFlashActive && (millis() - state.stepFlashTime < 100);
  uint16_t fg = bypass ? SSD1306_BLACK : SSD1306_WHITE;
  for (uint8_t step=0; step<state.sequencerSteps; step++) {
    uint8_t x = startX + step * total;
    bool active = state.steps[step].active[state.selectedParam];
    bool isPlayhead = (step == state.sequencerDisplayStep);
    bool isCursor = (step == state.sequencerCursor);
    if (Display::H == 64 && isPlayhead && state.sequencerRunning)
      oled->fillTriangle(x + 1, y - 5, x + 5, y - 5, x + 3, y - 3, fg);
    if (isPlayhead && flashNow) oled->fillRect(x, y, cellSize, cellSize, fg);
    else oled->fillRect(x, y, cellSize, cellSize, active ? fg : bg);
    if (bypass) drawDashedRect(x, y, cellSize, cellSize, fg);
    else oled->drawRect(x, y, cellSize, cellSize, fg);
    if (isPlayhead && !flashNow) {
      if (active) oled->drawRect(x+1, y+1, cellSize-2, cellSize-2, fg);
      else {
        for (uint8_t i=0; i<cellSize; i+=2) {
          oled->drawPixel(x+i, y, fg); oled->drawPixel(x+i, y+cellSize-1, fg);
          oled->drawPixel(x, y+i, fg); oled->drawPixel(x+cellSize-1, y+i, fg);
        }
      }
    }
    if (isCursor) oled->fillRect(x+2, y+2, 3, 3, active ? bg : fg);
  }
  const uint8_t setupY=Display::H == 64 ? 38 : 11, setupH=Display::H == 64 ? 26 : Display::METER_H;
  const char* labels[4] = {"BPM","STEPS","CC","SCALE"};
  char values[4][8];
  if (state.midiRunning) sprintf(values[0], "%.0f", state.bpm);
  else sprintf(values[0], "%d", state.sequencerBPM);
  sprintf(values[1], "%d", state.sequencerSteps);
  sprintf(values[2], "%d", state.sequencerCC);
  // Пока зажат TAP — свинг; иначе SCALE, с «~», если свинг включён.
  if (tapLayerShown()) {
    labels[3] = "SWING";
    sprintf(values[3], "%u%%", state.sequencerSwing);
  } else {
    sprintf(values[3], "%s%s", scaleNames[state.sequencerScaleIndex], state.sequencerSwing > 50 ? "~" : "");
  }
  for (uint8_t i=0; i<4; i++) {
    uint8_t x = i*32;
    oled->fillRect(x, setupY, Display::COL_W, setupH, bg);
    if (state.selectedParam == i) drawCornerCursor(x, setupY, Display::COL_W, setupH, fg);
    oled->setTextSize(1); oled->setTextColor(fg);
    int16_t x1,y1; uint16_t w,h;
    oled->getTextBounds(labels[i], 0, 0, &x1, &y1, &w, &h);
    oled->setCursor(x + (Display::COL_W-w)/2, setupY+2);
    oled->print(labels[i]);
    oled->getTextBounds(values[i], 0, 0, &x1, &y1, &w, &h);
    oled->setCursor(x + (Display::COL_W-w)/2, setupY + setupH - h - 1);
    oled->print(values[i]);
  }
  if (state.midiLearnActive) drawMidiLearnBanner(bypass);
  finishFrame(bypass);
}

// ============================================================
// 13. ОБНОВЛЕНИЕ ДИСПЛЕЯ
// ============================================================
void updateDisplay() {
  bool bypass = (state.bypassMode == BypassMode::FREEZE);

  if (state.bypassTransition) {
    uint32_t elapsed = millis() - state.transitionStart;
    if (elapsed < 150) {
      uint16_t bg = state.transitionDirection ? SSD1306_WHITE : SSD1306_BLACK;
      uint16_t fg = state.transitionDirection ? SSD1306_BLACK : SSD1306_WHITE;
      oled->fillScreen(bg);
      uint8_t progress = map(elapsed, 0, 150, 0, 100);
      uint8_t radius = map(progress, 0, 100, 0, 64);
      // «Пиксель внутри круга» без корня: при целом радиусе floor(sqrt(d²)) < r
      // равносильно d² < r². Порог узора за кадр не меняется — считаем один раз.
      int32_t radius2 = (int32_t)radius * radius;
      long patThreshold = map(progress, 0, 100, 0, 64);
      for (uint8_t y = 0; y < Display::H; y++) {
        for (uint8_t x = 0; x < Display::W; x++) {
          int16_t dx = x - Display::W / 2;
          int16_t dy = y - Display::H / 2;
          if (dx * dx + dy * dy < radius2) {
            uint8_t pat = bayer[y & 7][x & 7];
            if (pat < patThreshold) {
              oled->drawPixel(x, y, fg);
            }
          }
        }
      }
      oled->flush();
      state.displayDirty = true;
      return;
    } else {
      state.bypassTransition = false;
      state.displayDirty = true;
    }
  }

  if (!state.displayDirty) return;
  state.displayDirty = false;

  switch (state.currentPage) {
    case Page::MAIN:   drawMain(bypass); break;
    case Page::CC:     drawCC(bypass); break;
    case Page::STORM:
      if (state.subPageStorm == 0) drawStorm(bypass);
      else drawStormSubpage(bypass);
      break;
    case Page::SEQUENCER:
      if (state.subPageSequencer == 0) drawSequencer(bypass);
      else drawSequencerSetup(bypass);
      break;
    default: drawMain(bypass); break;
  }

  bool needDisplay = false;
  if (state.encLongPressFrameVisible && state.encLongPressActive && !state.encLongPressTriggered) {
    uint32_t elapsed = millis() - state.encLongPressStart;
    if (elapsed >= 1000 && elapsed < 3000) {
      uint32_t blinkPhase = (millis() - state.encLongPressLastBlink) % 500;
      if (blinkPhase < 250) {
        uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
        for (uint8_t i = 0; i < 2; i++) {
          for (uint8_t x = 0; x < Display::W; x++) {
            oled->drawPixel(x, i, color);
            oled->drawPixel(x, Display::H - 1 - i, color);
          }
          for (uint8_t y = 0; y < Display::H; y++) {
            oled->drawPixel(i, y, color);
            oled->drawPixel(Display::W - 1 - i, y, color);
          }
        }
        needDisplay = true;
      }
    }
  }
  if (state.tapPageLongPressFrameVisible && state.tapPageLongPressActive && !state.tapPageLongPressTriggered) {
    uint32_t elapsed = millis() - state.tapPageLongPressStart;
    if (elapsed >= 1000 && elapsed < 3000) {
      uint32_t blinkPhase = (millis() - state.tapPageLongPressLastBlink) % 500;
      if (blinkPhase < 250) {
        uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
        for (uint8_t i = 0; i < 2; i++) {
          for (uint8_t x = 0; x < Display::W; x++) {
            oled->drawPixel(x, i, color);
            oled->drawPixel(x, Display::H - 1 - i, color);
          }
          for (uint8_t y = 0; y < Display::H; y++) {
            oled->drawPixel(i, y, color);
            oled->drawPixel(Display::W - 1 - i, y, color);
          }
        }
        needDisplay = true;
      }
    }
  }
  if (state.tapPlayLongPressFrameVisible && state.tapPlayLongPressActive && !state.tapPlayLongPressTriggered) {
    uint32_t elapsed = millis() - state.tapPlayLongPressStart;
    if (elapsed >= 1000 && elapsed < 3000) {
      uint32_t blinkPhase = (millis() - state.tapPlayLongPressLastBlink) % 500;
      if (blinkPhase < 250) {
        uint16_t color = bypass ? SSD1306_BLACK : SSD1306_WHITE;
        for (uint8_t i = 0; i < 2; i++) {
          for (uint8_t x = 0; x < Display::W; x++) {
            oled->drawPixel(x, i, color);
            oled->drawPixel(x, Display::H - 1 - i, color);
          }
          for (uint8_t y = 0; y < Display::H; y++) {
            oled->drawPixel(i, y, color);
            oled->drawPixel(Display::W - 1 - i, y, color);
          }
        }
        needDisplay = true;
      }
    }
  }
  if (needDisplay) oled->flush();
}

// ============================================================
// 14. ХРАНИЛИЩЕ
// ============================================================
void loadSettings() {
  storage.begin("redsea", true);
  // Прежние версии хранили один общий канал "midiCh" — при первой загрузке он становится
  // каналом всех четырёх параметров, и поведение не меняется.
  uint8_t legacyCh = storage.getUChar("midiCh", 1);
  if (legacyCh < 1 || legacyCh > 16) legacyCh = 1;
  for (uint8_t i = 0; i < NUM_PARAMS; i++) {
    char key[8], keyMin[8], keyMax[8], keyCh[8], keyTrg[8];
    sprintf(key, "cc%u", i);
    sprintf(keyMin, "min%u", i);
    sprintf(keyMax, "max%u", i);
    sprintf(keyCh, "ch%u", i);
    sprintf(keyTrg, "trg%u", i);
    state.params[i].cc = storage.getUChar(key, state.params[i].cc);
    state.params[i].min = storage.getUChar(keyMin, 0);
    state.params[i].max = storage.getUChar(keyMax, 127);
    state.params[i].ch = storage.getUChar(keyCh, legacyCh);
    if (state.params[i].ch > 16) state.params[i].ch = legacyCh;
    state.params[i].seqTrig = storage.getBool(keyTrg, true);
  }
  state.chaos = storage.getUChar("chaos", state.chaos);
  state.waveIntervalIndex = storage.getUChar("waveIdx", 2);
  if (state.waveIntervalIndex > 4) state.waveIntervalIndex = 2;
  uint8_t weather = storage.getUChar("weather", 0);
  if (weather >= NUM_WEATHERS) weather = 0;
  state.weatherMode = (WeatherMode)weather;
  // LFO
  state.lfoType = storage.getUChar("lfoType", 0);
  state.lfoShape = storage.getInt("lfoShape", 0);
  state.lfoPhase = storage.getInt("lfoPhase", 0);
  state.lfoGlide = storage.getUChar("lfoGlide", 0);
  // SUN-параметры
  state.sunRflct = storage.getUChar("sunRflct", 0);
  if (state.sunRflct > 4) state.sunRflct = 4;
  state.sunArp = storage.getUChar("sunArp", 0);
  if (state.sunArp > 4) state.sunArp = 0;
  state.sunDflct = storage.getUChar("sunDflct", 64);
  state.sunBias = storage.getInt("sunBias", 0);
  if (state.sunBias < -63) state.sunBias = -63;
  if (state.sunBias > 64) state.sunBias = 64;
  // SNOW-параметры
  state.snowFlake = storage.getUChar("snowFlake", 8);
  if (state.snowFlake < 3 || state.snowFlake > 12) state.snowFlake = 8;
  state.snowRotation = storage.getUChar("snowRot", 0);
  if (state.snowRotation > 11) state.snowRotation = 0;
  state.snowFrz = storage.getUChar("snowFrz", 0);
  state.snowTime = storage.getInt("snowTime", 0);
  if (state.snowTime < -63) state.snowTime = -63;
  if (state.snowTime > 64) state.snowTime = 64;
  // RAIN-параметры
  state.rainDrip = storage.getUChar("rainDrip", 0);
  state.rainWet = storage.getUChar("rainWet", 114);
  state.rainSplsh = storage.getUChar("rainSplsh", 0);
  state.rainThunder = storage.getBool("rainThndr", false);
  // TWST-параметры
  state.twstDebr = storage.getUChar("twDebr", 0);
  if (state.twstDebr > TWST_MAX_DEBR) state.twstDebr = 0;
  state.twstRads = storage.getUChar("twRads", 0);
  if (state.twstRads >= TWST_RADS) state.twstRads = 0;
  state.twstScat = storage.getUChar("twScat", 0);
  if (state.twstScat >= TWST_SCATS) state.twstScat = 0;
  state.twstGust = storage.getUChar("twGust", 0);
  if (state.twstGust > 127) state.twstGust = 0;

  state.gateMode = storage.getBool("gate", false);
  // Сохраняется/загружается только ВЫБОР режима (BYPASS/FREEZE) —
  // сам bypassMode всегда стартует в OFF, иначе после перезагрузки
  // устройство просыпалось бы в "FROZEN" с баннером на экране, но
  // ни один параметр фактически не был бы заморожен (frozen[] не
  // персистится и всегда стартует пустым).
  uint8_t mode = storage.getUChar("bypassMode", (uint8_t)BypassMode::FREEZE);
  state.selectedBypassMode = (mode == (uint8_t)BypassMode::BYPASS) ? BypassMode::BYPASS : BypassMode::FREEZE;
  state.bypassMode = BypassMode::OFF;
  uint8_t dest = storage.getUChar("seqDest", 0);
  state.seqDest = (dest < 3) ? (SeqDest)dest : SeqDest::WAV;
  state.gfxEnabled = storage.getBool("gfx", true);
  state.sequencerSteps = storage.getUChar("seqSteps", 16);
  if (state.sequencerSteps < 1 || state.sequencerSteps > 16) state.sequencerSteps = 16;
  // Темп хранится 16-битным под ключом "seqBPM16"; прежние версии писали 8-битный
  // "seqBPM" — он читается, если нового ключа ещё нет.
  state.sequencerBPM = storage.getUShort("seqBPM16", storage.getUChar("seqBPM", 120));
  if (state.sequencerBPM < 1 || state.sequencerBPM > 300) state.sequencerBPM = 120;
  state.sequencerCC = storage.getUChar("seqCC", 20);
  state.sequencerScaleIndex = storage.getUChar("seqScale", 0);
  if (state.sequencerScaleIndex > 3) state.sequencerScaleIndex = 0;
  state.sequencerSwing = storage.getUChar("seqSwing", 50);
  if (state.sequencerSwing < 50 || state.sequencerSwing > 75) state.sequencerSwing = 50;
  size_t stepsSize = storage.getBytesLength("steps");
  if (stepsSize == sizeof(state.steps)) {
    storage.getBytes("steps", state.steps, sizeof(state.steps));
  }
  storage.end();
  state.displayDirty = true;
}

void saveSequencerSettings() {
  storage.begin("redsea", false);
  storage.putUChar("seqSteps", state.sequencerSteps);
  storage.putUShort("seqBPM16", state.sequencerBPM);
  storage.putUChar("seqCC", state.sequencerCC);
  storage.putUChar("seqScale", state.sequencerScaleIndex);
  storage.putUChar("seqSwing", state.sequencerSwing);
  storage.putBytes("steps", state.steps, sizeof(state.steps));
  storage.end();
}

// ============================================================
// Движок: такты, MIDI-вход и отправка — в отдельной задаче
// ============================================================
// loop() рисует экран, опрашивает кнопки и пишет настройки во флеш; всё это занимает
// миллисекунды, и такты, которые проверялись раз за проход loop(), опаздывали на это
// время. Задача движка с приоритетом выше loop() просыпается каждые 0,5 мс по таймеру и
// точно к моменту очередного внутреннего такта (отдельный одноразовый таймер).
#include <esp_timer.h>

TaskHandle_t engineTask = nullptr;
esp_timer_handle_t engineTimer = nullptr, engineTickTimer = nullptr;
constexpr uint32_t ENGINE_PERIOD_US = 500;

void onEngineTimer(void*) { if (engineTask) xTaskNotifyGive(engineTask); }

void engineLoop(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));
    engineLock();
    processMIDI();
    bool internal = state.sequencerRunning && !externalClockActive();
    if (internal) {
      // Обычно не больше одного такта; несколько — только если задача стояла (запись во флеш).
      for (uint8_t n = 0; n < 8 && generateInternalTicks(); n++) {
        midiRealtime(0xF8);  // Clock наружу: при внутреннем темпе RED SEA — ведущий
        onClockTick();
      }
    } else {
      lastInternalTickMicros = 0;  // когда внешний Clock пропадёт — начать с нуля, без «догоняния»
    }
    processRoll();
    processSwing();
    processTwst();
    processGates();
    midiPump();
    uint32_t last = lastInternalTickMicros;
    uint32_t period = internalTickPeriodUs();
    engineUnlock();
    // Следующий такт раньше очередного пробуждения — разбудить точно к нему.
    if (internal && last) {
      int32_t dt = (int32_t)(last + period - micros());
      if (dt > 0 && dt <= (int32_t)ENGINE_PERIOD_US) {
        esp_timer_stop(engineTickTimer);
        esp_timer_start_once(engineTickTimer, dt);
      }
    }
  }
}

void engineBegin() {
  engineMutex = xSemaphoreCreateRecursiveMutex();  // мьютекс с наследованием приоритета
  xTaskCreate(engineLoop, "engine", 6144, nullptr, configMAX_PRIORITIES - 4, &engineTask);
  esp_timer_create_args_t args = {};
  args.callback = onEngineTimer;
  args.name = "engine";
  esp_timer_create(&args, &engineTimer);
  args.name = "engine_tick";
  esp_timer_create(&args, &engineTickTimer);
  esp_timer_start_periodic(engineTimer, ENGINE_PERIOD_US);
}

// Контрольные суммы сохраняемых настроек: по ним loop() видит момент последнего
// изменения (флаги needSave* ставятся при первом изменении и о следующих не говорят)
// и то, изменился ли секвенсор с последнего сохранения.
static uint32_t fnvAdd(uint32_t h, const void* data, size_t n) {
  const uint8_t* b = (const uint8_t*)data;
  for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 16777619u;
  return h;
}
#define FNV_FIELD(h, f) h = fnvAdd(h, &(f), sizeof(f))

// Состояние логики сохранения (см. конец loop()).
struct SaveState {
  bool init = false;
  uint32_t lastSig = 0, savedSig = 0, savedSeqSig = 0, lastChangeMs = 0;
} saveState;

uint32_t sequencerSignature() {
  uint32_t h = 2166136261u;
  h = fnvAdd(h, state.steps, sizeof(state.steps));
  FNV_FIELD(h, state.sequencerSteps); FNV_FIELD(h, state.sequencerBPM);
  FNV_FIELD(h, state.sequencerCC); FNV_FIELD(h, state.sequencerScaleIndex);
  FNV_FIELD(h, state.sequencerSwing);
  return h;
}

uint32_t settingsSignature() {
  uint32_t h = 2166136261u;
  for (uint8_t i = 0; i < NUM_PARAMS; i++) {
    FNV_FIELD(h, state.params[i].cc); FNV_FIELD(h, state.params[i].min); FNV_FIELD(h, state.params[i].max);
    FNV_FIELD(h, state.params[i].ch); FNV_FIELD(h, state.params[i].seqTrig);
  }
  FNV_FIELD(h, state.chaos); FNV_FIELD(h, state.waveIntervalIndex); FNV_FIELD(h, state.weatherMode);
  FNV_FIELD(h, state.lfoType); FNV_FIELD(h, state.lfoShape); FNV_FIELD(h, state.lfoPhase); FNV_FIELD(h, state.lfoGlide);
  FNV_FIELD(h, state.sunRflct); FNV_FIELD(h, state.sunArp); FNV_FIELD(h, state.sunDflct); FNV_FIELD(h, state.sunBias);
  FNV_FIELD(h, state.snowFlake); FNV_FIELD(h, state.snowRotation); FNV_FIELD(h, state.snowFrz); FNV_FIELD(h, state.snowTime);
  FNV_FIELD(h, state.rainDrip); FNV_FIELD(h, state.rainWet); FNV_FIELD(h, state.rainSplsh); FNV_FIELD(h, state.rainThunder);
  FNV_FIELD(h, state.twstDebr); FNV_FIELD(h, state.twstRads); FNV_FIELD(h, state.twstScat); FNV_FIELD(h, state.twstGust);
  FNV_FIELD(h, state.gateMode); FNV_FIELD(h, state.selectedBypassMode); FNV_FIELD(h, state.seqDest);
  FNV_FIELD(h, state.gfxEnabled);
  return h;
}

// ============================================================
// 15. SETUP & LOOP
// ============================================================
void setup() {
  pinMode(Pins::PLAY, INPUT_PULLUP);
  pinMode(Pins::TAP, INPUT_PULLUP);
  pinMode(Pins::PAGE, INPUT_PULLUP);
  pinMode(Pins::ENC_SW, INPUT_PULLUP);
  pinMode(Pins::ENC_A, INPUT_PULLUP);
  pinMode(Pins::ENC_B, INPUT_PULLUP);
  Wire.begin(Pins::SDA, Pins::SCL);
  Display::H = espidi::displayHeight();
  if (Display::H == 64) {
    Display::METER_Y = 40;
    Display::METER_H = 24;
  }
  static RedSeaDisplay panel(Display::W, Display::H, &Wire, -1);
  oled = &panel;
  randomSeed(analogRead(0) + micros());
  state.twstRng = (uint32_t)random(1, 0x7FFFFFFF);
  if (!oled->begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    while (1) delay(1000);
  }
  oled->clearDisplay();
  oled->setTextSize(1);
  oled->setTextColor(SSD1306_WHITE);
  oled->setCursor(0, 0);
  oled->print("RED SEA");
  oled->setCursor(0, 10);
  oled->print("BOOTING...");
  oled->display();
  lastEncState = (digitalRead(Pins::ENC_A) << 1) | digitalRead(Pins::ENC_B);
  attachInterrupt(digitalPinToInterrupt(Pins::ENC_A), encoderISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(Pins::ENC_B), encoderISR, CHANGE);
  midi.begin(Pins::MIDI_BAUD, SERIAL_8N1, Pins::MIDI_RX, Pins::MIDI_TX);
  loadSettings();
  for (uint8_t i = 0; i < 8; i++) state.frozenBackup[i] = getSnowTargetFrozen(i);
  delay(50);
  oled->clearDisplay();
  oled->display();
  oled->startSender();
  state.displayDirty = true;
  engineBegin();
}

void loop() {
  // MIDI-вход и такты — в задаче движка (engineLoop). Здесь — интерфейс и сохранение;
  // всё, что меняет общее состояние, под блокировкой, отрисовка — без неё.
  engineLock();
  updateButtons();
  handleEncoder();
  checkTapPageLongPress();
  checkTapPlayLongPress();

  // Freeze Roll: 2 с без вращения — частота возвращается к обычной.
  if (state.rollActive && !state.rollKill && millis() - state.rollLastTurnMs >= 2000) stopRoll();

  static uint32_t lastAnimTime = 0;
  // Пока открыто окно Freeze Roll — 40 кадров/с вместо 20, чтобы бежали огибающие и мигала лампа.
  if (millis() - lastAnimTime >= (state.rollActive ? 25u : 50u)) {
    lastAnimTime = millis();
    if (state.bypassMode == BypassMode::FREEZE && !state.animationPaused) {
      state.animationPaused = true;
      state.animationPauseTime = millis();  // от неё при выходе отсчитывается длительность паузы
      state.frozenAnimTime = millis() - state.animationTimeOffset;
    } else if (state.bypassMode == BypassMode::OFF && state.animationPaused) {
      state.animationPaused = false;
      state.animationTimeOffset += (millis() - state.animationPauseTime);
    }
    state.displayDirty = true;
  }

  if (state.encLongPressActive) {
    uint32_t elapsed = millis() - state.encLongPressStart;
    if (elapsed >= 3000) {
      if (!state.encLongPressTriggered) {
        resetToDefaults();
        state.encLongPressTriggered = true;
      }
      state.encLongPressActive = false;
      state.encLongPressFrameVisible = false;
      state.displayDirty = true;
    } else if (elapsed >= 1000) {
      state.encLongPressFrameVisible = true;
      uint32_t blinkPeriod = 250;
      if (millis() - state.encLongPressLastBlink >= blinkPeriod) {
        state.encLongPressLastBlink = millis();
        state.displayDirty = true;
      }
    } else {
      state.encLongPressFrameVisible = false;
    }
  } else {
    state.encLongPressFrameVisible = false;
  }

  if (state.tapPageLongPressActive) {
    uint32_t elapsed = millis() - state.tapPageLongPressStart;
    if (elapsed >= 3000) {
      if (!state.tapPageLongPressTriggered) {
        randomizeSequencerAll();
        state.tapPageLongPressTriggered = true;
      }
      state.tapPageLongPressActive = false;
      state.tapPageLongPressFrameVisible = false;
      state.displayDirty = true;
    } else if (elapsed >= 1000) {
      state.tapPageLongPressFrameVisible = true;
      uint32_t blinkPeriod = 250;
      if (millis() - state.tapPageLongPressLastBlink >= blinkPeriod) {
        state.tapPageLongPressLastBlink = millis();
        state.displayDirty = true;
      }
    } else {
      state.tapPageLongPressFrameVisible = false;
    }
  } else {
    state.tapPageLongPressFrameVisible = false;
  }

  if (state.tapPlayLongPressActive) {
    uint32_t elapsed = millis() - state.tapPlayLongPressStart;
    if (elapsed >= 3000) {
      if (!state.tapPlayLongPressTriggered) {
        randomizeSequencerAll();
        state.tapPlayLongPressTriggered = true;
        // Подавляем randomizeCurrentPage() и BYPASS-логику на грядущем
        // отпускании PLAY — этот жест уже полностью отработал здесь.
        state.playWasPressed = false;
      }
      state.tapPlayLongPressActive = false;
      state.tapPlayLongPressFrameVisible = false;
      state.displayDirty = true;
    } else if (elapsed >= 1000) {
      state.tapPlayLongPressFrameVisible = true;
      uint32_t blinkPeriod = 250;
      if (millis() - state.tapPlayLongPressLastBlink >= blinkPeriod) {
        state.tapPlayLongPressLastBlink = millis();
        state.displayDirty = true;
      }
    } else {
      state.tapPlayLongPressFrameVisible = false;
    }
  } else {
    state.tapPlayLongPressFrameVisible = false;
  }

  engineUnlock();
  updateDisplay();
  engineLock();

  // Сохранение: через 2 с после последнего изменения — пока крутят энкодер, во флеш ничего
  // не пишется. Запись останавливает процессор (~2 мс, изредка — до ~20 мс, когда NVS
  // уплотняет сектор), поэтому, если идут такты, она делается сразу после очередного такта:
  // до следующего — целый период (20,8 мс на 120 BPM), и такты не опаздывают.
  uint32_t now = millis();
  uint32_t seqSig = sequencerSignature();
  uint32_t sig = settingsSignature() ^ (seqSig * 31u);
  SaveState& sv = saveState;
  if (!sv.init) { sv.init = true; sv.lastSig = sv.savedSig = sig; sv.savedSeqSig = seqSig; sv.lastChangeMs = now; }
  if (sig != sv.lastSig) { sv.lastSig = sig; sv.lastChangeMs = now; }
  if (sig != sv.savedSig && now - sv.lastChangeMs >= 2000) {
    // Каждая группа (настройки, секвенсор) пишется в свой промежуток сразу после такта:
    // две записи подряд на быстром темпе в один промежуток не помещаются.
    auto waitAfterTick = []() {
      if (!state.sequencerRunning && !externalClockActive()) return;
      uint32_t tick = state.midiTicks, waitStart = millis();
      engineUnlock();
      while (state.midiTicks == tick && millis() - waitStart < 250) vTaskDelay(1);
      engineLock();
    };
    bool needSave = state.needSaveMinMax || state.needSaveCC || state.needSaveStorm || state.needSaveGlobal;
    if (needSave) {
      waitAfterTick();
      storage.begin("redsea", false);
      if (state.needSaveMinMax) {
        for (uint8_t i = 0; i < NUM_PARAMS; i++) {
          char keyMin[8], keyMax[8];
          sprintf(keyMin, "min%u", i);
          sprintf(keyMax, "max%u", i);
          storage.putUChar(keyMin, state.params[i].min);
          storage.putUChar(keyMax, state.params[i].max);
        }
        state.needSaveMinMax = false;
      }
      if (state.needSaveCC) {
        // Маршрутизация всех четырёх параметров (номер CC, канал, Seq Trig): флаг один на
        // всех, а менять их могут рандомизация, сброс и MIDI Learn, в том числе не для
        // параметра под курсором. Неизменные NVS не перезаписывает.
        for (uint8_t i = 0; i < NUM_PARAMS; i++) {
          char key[8], keyCh[8], keyTrg[8];
          sprintf(key, "cc%u", i);
          sprintf(keyCh, "ch%u", i);
          sprintf(keyTrg, "trg%u", i);
          storage.putUChar(key, state.params[i].cc);
          storage.putUChar(keyCh, state.params[i].ch);
          storage.putBool(keyTrg, state.params[i].seqTrig);
        }
        state.needSaveCC = false;
      }
      if (state.needSaveStorm) {
        storage.putUChar("chaos", state.chaos);
        storage.putUChar("waveIdx", state.waveIntervalIndex);
        storage.putUChar("weather", (uint8_t)state.weatherMode);
        storage.putUChar("lfoType", state.lfoType);
        storage.putInt("lfoShape", state.lfoShape);
        storage.putInt("lfoPhase", state.lfoPhase);
        storage.putUChar("lfoGlide", state.lfoGlide);
        storage.putUChar("sunRflct", state.sunRflct);
        storage.putUChar("sunArp", state.sunArp);
        storage.putUChar("sunDflct", state.sunDflct);
        storage.putInt("sunBias", state.sunBias);
        storage.putUChar("snowFlake", state.snowFlake);
        storage.putUChar("snowRot", state.snowRotation);
        storage.putUChar("snowFrz", state.snowFrz);
        storage.putInt("snowTime", state.snowTime);
        storage.putUChar("rainDrip", state.rainDrip);
        storage.putUChar("rainWet", state.rainWet);
        storage.putUChar("rainSplsh", state.rainSplsh);
        storage.putBool("rainThndr", state.rainThunder);
        storage.putUChar("twDebr", state.twstDebr);
        storage.putUChar("twRads", state.twstRads);
        storage.putUChar("twScat", state.twstScat);
        storage.putUChar("twGust", state.twstGust);
        state.needSaveStorm = false;
      }
      if (state.needSaveGlobal) {
        storage.putBool("gate", state.gateMode);
        storage.putUChar("bypassMode", (uint8_t)state.selectedBypassMode);
        storage.putUChar("seqDest", (uint8_t)state.seqDest);
        storage.putBool("gfx", state.gfxEnabled);
        state.needSaveGlobal = false;
      }
      storage.end();
    }
    if (seqSig != sv.savedSeqSig) {
      waitAfterTick();
      saveSequencerSettings();
      sv.savedSeqSig = seqSig;
    }
    sv.savedSig = sig;
  }
  engineUnlock();
}
