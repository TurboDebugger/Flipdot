// Flip.h — «верх» табло: настройки экранов и логика, что когда показывать.
//
// Настройки табло хранятся одной JSON-строкой в NVS (раздел "flip", ключ "cfg").
// Это НЕ файл в LittleFS: заливка новой файловой системы их не стирает
// (в старой прошивке ScoreboardConfig.json лежал в data/ и затирался).
// Кнопка сброса (Default_Pin) их тоже не трогает — она сбрасывает только
// сеть и пароль.
//
// Кто что вызывает:
//   Flip_LoadNVS()      — setup(), до запуска задач;
//   Flip_Init(), Flip_Loop(), Flip_TriggerInput() — только EngineTask (main.cpp);
//   Flip_ToJson(), Flip_ApplyJson(), Flip_SetPreview() — веб (HTTP.cpp, задача async_tcp);
//   Flip_GetDataCfg()   — DataTask (Weather.cpp): координаты, ключ, валюты.
// Общая структура FlipCfg защищена мьютексом FlipMutex: веб пишет её целиком,
// EngineTask и DataTask берут себе копии по командам C_Flip_Cfg / C_Data_Cfg.
#ifndef FLIP_H
#define FLIP_H

#include <main.h>
#include "FlipDisplay.h"
#include "Weather.h"

#define FLIP_SCREENS 8   // Экранов в карусели
#define FLIP_NO_SCREEN 255

// Один экран карусели
struct FlipScreen
{
  char text[FLIP_TEXT_MAX + 1] = ""; // Текст с токенами
  uint8_t sec = 6;     // Сколько секунд показывать (1..255)
  uint8_t on = 0;      // 1 — экран участвует в карусели
  uint8_t days = 0x7F; // Дни недели: бит 0 — пн ... бит 6 — вс (0x7F — все)
  uint16_t from = 0;   // Показывать с (минуты от полуночи)...
  uint16_t to = 0;     // ...до (не включая). from == to — весь день
};

struct Flip_Config_struct
{
  FlipScreen scr[FLIP_SCREENS];

  // Галетный переключатель на PCF8574 (входы P0..P7, замкнут = 0)
  uint8_t trigOn = 0;          // 1 — переключатель работает
  uint8_t trigMap[8] = {1, 2, 0, 3, 4, 7, 5, 6}; // Вход Pn → номер экрана (0..7), 255 — ничего.
                               // По умолчанию — как было в старой прошивке
  uint8_t trigMode = 0;        // 0 — экран держится, пока переключатель стоит в положении;
                               // 1 — показать trigSec секунд после поворота, потом карусель
  uint16_t trigSec = 10;       // Для trigMode = 1
  uint8_t trigIdle = 1;        // Положение без экрана (все входы разомкнуты):
                               // 1 — табло чёрное, 0 — обычная карусель

  // Режим работы (важнее переключателя): когда табло работает.
  // Вне этого времени и в невыбранные дни табло полностью чёрное, подсветка выключена.
  // workOn = 0 — табло работает всегда. Окно может переходить через полночь
  // (22:00–02:00): тогда день недели — день, когда окно началось.
  // До v2.5.0 здесь был «ночной режим» (время, когда табло НЕ работает) —
  // старые настройки переводятся при загрузке (fromJson).
  uint8_t workOn = 0;
  uint16_t workFrom = 7 * 60;  // Работает с (минуты от полуночи)...
  uint16_t workTo = 23 * 60;   // ...до (не включая). from == to — весь день
  uint8_t workDays = 0x7F;     // Дни работы: бит 0 — пн ... бит 6 — вс

  // Подсветка (ШИМ на LED_PWM_Pin)
  uint8_t ledOn = 0;
  uint16_t ledFrom = 18 * 60;
  uint16_t ledTo = 6 * 60;
  uint8_t ledPct = 50;         // Яркость, %

  // Погода OpenWeather
  uint8_t wOn = 0;
  char wLat[16] = "";
  char wLon[16] = "";
  char wApi[48] = "";          // Ключ API OpenWeather (секрет: в веб уходит маской)

  // Курсы ЦБ РФ
  uint8_t cOn = 0;
  char cCodes[CUR_MAX][4] = {"USD", "EUR", "GBP", "CNY", "JPY", "CHF", "AUD", "AZN"};

  // Железо табло
  uint16_t pulseUs = 1000;     // Импульс на катушку, мкс
  uint16_t refreshMin = 60;    // Раз в сколько минут перещёлкнуть все точки (0 — никогда)
};

// Что сейчас делает табло (для веба)
enum FlipModeEnum : uint8_t
{
  FM_TEST = 0,   // Тест: всё включить, потом выключить
  FM_PREVIEW,    // Предпросмотр текста из веба (2 минуты)
  FM_STOP,       // «Стоп»: табло застыло
  FM_OFF,        // Вне режима работы — чёрное табло (раньше «ночной режим»)
  FM_TRIG,       // Экран по галетному переключателю
  FM_CAROUSEL,   // Обычная карусель экранов
  FM_BLANK       // Нечего показывать — чёрное табло
};

extern Flip_Config_struct FlipCfg;    // Общие настройки (под FlipMutex)
extern SemaphoreHandle_t FlipMutex;
extern volatile uint8_t FlipMode;     // FlipModeEnum
extern volatile uint8_t FlipScreenIdx; // Номер показываемого экрана или 255
extern volatile uint8_t FlipTrigPos;  // Положение переключателя: 0..7 или 255 (нет)

void Flip_LoadNVS();                       // NVS → FlipCfg (setup)
void Flip_Init();                          // Подсветка, тест при старте (EngineTask)
void Flip_Loop();                          // Каждый проход EngineTask (~10 мс)
void Flip_TriggerInput(uint8_t port);      // Входы PCF8574 раз в 100 мс (EngineTask)
void Flip_ToJson(String &out, bool maskSecret); // FlipCfg → JSON (для веба)
bool Flip_ApplyJson(const char *json, size_t len, String &err); // JSON из веба → FlipCfg + NVS
void Flip_SetPreview(const char *text);    // Показать текст на табло 2 минуты
void Flip_GetDataCfg(Flip_Config_struct &c); // Копия настроек (для DataTask)

#endif // FLIP_H
