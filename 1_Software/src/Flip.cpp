/*
 * Flip.cpp — настройки табло и «движок»: что, когда и как долго показывать.
 *
 * Кто важнее (сверху вниз, работает первое подходящее):
 *   1. Тест (кнопка «Тест» и при включении): все точки на 1 с, потом гасим на 1 с.
 *   2. Предпросмотр из веба: текст на табло на 2 минуты (или до «Пуск»).
 *   3. «Стоп»: табло застыло, ничего не меняется.
 *   4. Режим работы: вне заданного времени и дней — чёрное табло.
 *   5. Галетный переключатель: экран по положению переключателя.
 *   6. Карусель: включённые экраны по очереди, с учётом дней недели и времени.
 *   7. Нечего показывать — чёрное табло.
 *
 * Картинка перерисовывается сразу при смене экрана/режима и раз в секунду
 * (чтобы шли часы). Перекидываются только изменившиеся точки (FlipDisplay.cpp),
 * так что если на экране ничего не поменялось — табло молчит.
 *
 * Всё, что здесь трогает железо, работает только в EngineTask.
 */
#include "Flip.h"
#include <Preferences.h>
#include "Syslog.h"
#include <new>

Flip_Config_struct FlipCfg;            // Общие настройки (веб пишет, задачи берут копии)
SemaphoreHandle_t FlipMutex = NULL;
volatile uint8_t FlipMode = FM_BLANK;
volatile uint8_t FlipScreenIdx = FLIP_NO_SCREEN;
volatile uint8_t FlipTrigPos = FLIP_NO_SCREEN;

static const char *SECRET_MASK = "********"; // Вместо ключа OpenWeather в вебе
static char previewText[FLIP_TEXT_MAX + 1];  // Текст предпросмотра (под FlipMutex)

/////////////////////////////////////////////////////////////////////////////
//                           Мелкие помощники                              //
/////////////////////////////////////////////////////////////////////////////

// Взять мьютекс настроек. Ждём не больше 200 мс: веб не должен зависнуть,
// если кто-то держит мьютекс (такого быть не должно, но на всякий случай).
static bool lockCfg()
{
  return FlipMutex && xSemaphoreTake(FlipMutex, pdMS_TO_TICKS(200)) == pdTRUE;
}
static void unlockCfg() { xSemaphoreGive(FlipMutex); }

// "ЧЧ:ММ" → минуты от полуночи; -1, если строка не похожа на время
static int parseHM(const char *s)
{
  if (!s)
    return -1;
  int h, m;
  if (sscanf(s, "%d:%d", &h, &m) != 2 || h < 0 || h > 24 || m < 0 || m > 59)
    return -1;
  int v = h * 60 + m;
  return v > 1440 ? -1 : (v == 1440 ? 0 : v); // "24:00" = полночь
}

// Минуты от полуночи → "ЧЧ:ММ"
static String hmStr(uint16_t v)
{
  char b[6];
  snprintf(b, sizeof(b), "%02u:%02u", (v / 60) % 24, v % 60);
  return String(b);
}

// Попадает ли время now (минуты) в окно [from, to). from == to — весь день.
// Окно может переходить через полночь (23:00–07:00).
static bool inWindow(uint16_t from, uint16_t to, int now)
{
  if (from == to)
    return true;
  if (from < to)
    return now >= from && now < to;
  return now >= from || now < to;
}

static int clampInt(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }

/////////////////////////////////////////////////////////////////////////////
//                      Настройки: умолчания, JSON, NVS                     //
/////////////////////////////////////////////////////////////////////////////

// Настройки по умолчанию: четыре экрана из старой прошивки владельца
static void setDefaults(Flip_Config_struct &c)
{
  c = Flip_Config_struct();
  const char *texts[4] = {"{LEFT}{DD}    {DAY}{RIGHT}{TIME}",
                          "{LEFT}{TEMP}С  {HUM}%{RIGHT}{WEATHER}",
                          "{LEFT}   USD{RIGHT}{USD}",
                          "{LEFT}   GBR{RIGHT}{GBP}"};
  for (int i = 0; i < 4; i++)
  {
    Flip_CopyUtf8(c.scr[i].text, texts[i], FLIP_TEXT_MAX);
    c.scr[i].on = 1;
  }
}

// Прочитать "ЧЧ:ММ" из JSON в dst (если поле есть и правильное)
static void getHM(JsonVariantConst v, uint16_t &dst)
{
  int m = parseHM(v.as<const char *>());
  if (m >= 0)
    dst = m;
}

// Строка из JSON (или число — координаты могут прийти числом) в буфер
static void getStr(JsonVariantConst v, char *dst, size_t size)
{
  if (v.is<const char *>())
    Flip_CopyUtf8(dst, v.as<const char *>(), size - 1);
  else if (v.is<float>())
    snprintf(dst, size, "%.5f", v.as<float>());
}

// JSON → настройки. Меняются только поля, которые есть в JSON; всё
// проверяется и подрезается до допустимых значений.
static void fromJson(JsonVariantConst r, Flip_Config_struct &c)
{
  JsonArrayConst sa = r["screens"];
  for (size_t i = 0; i < FLIP_SCREENS && i < sa.size(); i++)
  {
    JsonVariantConst s = sa[i];
    FlipScreen &d = c.scr[i];
    if (s["text"].is<const char *>())
      Flip_CopyUtf8(d.text, s["text"].as<const char *>(), FLIP_TEXT_MAX);
    d.sec = clampInt(s["sec"] | (int)d.sec, 1, 255);
    d.on = (s["on"] | (int)d.on) ? 1 : 0;
    d.days = (s["days"] | (int)d.days) & 0x7F;
    getHM(s["from"], d.from);
    getHM(s["to"], d.to);
  }

  JsonVariantConst t = r["trig"];
  if (!t.isNull())
  {
    c.trigOn = (t["on"] | (int)c.trigOn) ? 1 : 0;
    JsonArrayConst m = t["map"];
    for (size_t i = 0; i < 8 && i < m.size(); i++)
    {
      int v = m[i] | (int)FLIP_NO_SCREEN;
      c.trigMap[i] = (v >= 0 && v < FLIP_SCREENS) ? v : FLIP_NO_SCREEN;
    }
    c.trigMode = (t["mode"] | (int)c.trigMode) ? 1 : 0;
    c.trigSec = clampInt(t["sec"] | (int)c.trigSec, 1, 3600);
    c.trigIdle = (t["idle"] | (int)c.trigIdle) ? 1 : 0;
  }

  JsonVariantConst wk = r["work"];
  JsonVariantConst n = r["night"];
  if (!wk.isNull())
  {
    c.workOn = (wk["on"] | (int)c.workOn) ? 1 : 0;
    getHM(wk["from"], c.workFrom);
    getHM(wk["to"], c.workTo);
    c.workDays = (wk["days"] | (int)c.workDays) & 0x7F;
  }
  else if (!n.isNull())
  {
    // Настройки до v2.5.0: «ночной режим» с from по to табло НЕ работало.
    // Режим работы — обратное окно: работает с конца ночи до её начала, все дни.
    // (Вариант «ночью только часы» убран: вне режима работы табло всегда чёрное.)
    c.workOn = (n["on"] | 0) ? 1 : 0;
    uint16_t nf = 23 * 60, nt = 7 * 60;
    getHM(n["from"], nf);
    getHM(n["to"], nt);
    c.workFrom = nt;
    c.workTo = nf;
    c.workDays = 0x7F;
  }

  JsonVariantConst l = r["led"];
  if (!l.isNull())
  {
    c.ledOn = (l["on"] | (int)c.ledOn) ? 1 : 0;
    getHM(l["from"], c.ledFrom);
    getHM(l["to"], c.ledTo);
    c.ledPct = clampInt(l["pct"] | (int)c.ledPct, 0, 100);
  }

  JsonVariantConst w = r["weather"];
  if (!w.isNull())
  {
    c.wOn = (w["on"] | (int)c.wOn) ? 1 : 0;
    getStr(w["lat"], c.wLat, sizeof(c.wLat));
    getStr(w["lon"], c.wLon, sizeof(c.wLon));
    // Пришла маска — ключ не меняли, оставляем сохранённый
    const char *api = w["api"].as<const char *>();
    if (api && strcmp(api, SECRET_MASK) != 0)
      Flip_CopyUtf8(c.wApi, api, sizeof(c.wApi) - 1);
  }

  JsonVariantConst cu = r["cur"];
  if (!cu.isNull())
  {
    c.cOn = (cu["on"] | (int)c.cOn) ? 1 : 0;
    JsonArrayConst codes = cu["codes"];
    for (size_t i = 0; i < CUR_MAX && i < codes.size(); i++)
    {
      // Код валюты — 3 латинские буквы (USD); всё остальное отбрасываем
      const char *s = codes[i].as<const char *>();
      char code[4] = "";
      int k = 0;
      for (; s && *s && k < 3; s++)
        if (isalpha((uint8_t)*s))
          code[k++] = toupper((uint8_t)*s);
      code[k] = 0;
      strcpy(c.cCodes[i], k == 3 ? code : "");
    }
  }

  JsonVariantConst d = r["disp"];
  if (!d.isNull())
  {
    c.pulseUs = clampInt(d["pulse"] | (int)c.pulseUs, 200, 5000);
    c.refreshMin = clampInt(d["refresh"] | (int)c.refreshMin, 0, 1440);
  }
}

// Настройки → JSON. maskSecret = true — вместо ключа OpenWeather маска (для веба).
static void toJson(const Flip_Config_struct &c, String &out, bool maskSecret)
{
  JsonDocument doc;
  doc["ver"] = 1;
  JsonArray sa = doc["screens"].to<JsonArray>();
  for (int i = 0; i < FLIP_SCREENS; i++)
  {
    JsonObject o = sa.add<JsonObject>();
    o["text"] = String(c.scr[i].text);
    o["sec"] = c.scr[i].sec;
    o["on"] = c.scr[i].on;
    o["days"] = c.scr[i].days;
    o["from"] = hmStr(c.scr[i].from);
    o["to"] = hmStr(c.scr[i].to);
  }
  JsonObject t = doc["trig"].to<JsonObject>();
  t["on"] = c.trigOn;
  JsonArray m = t["map"].to<JsonArray>();
  for (int i = 0; i < 8; i++)
    m.add(c.trigMap[i] < FLIP_SCREENS ? (int)c.trigMap[i] : -1);
  t["mode"] = c.trigMode;
  t["sec"] = c.trigSec;
  t["idle"] = c.trigIdle;

  JsonObject wk = doc["work"].to<JsonObject>();
  wk["on"] = c.workOn;
  wk["from"] = hmStr(c.workFrom);
  wk["to"] = hmStr(c.workTo);
  wk["days"] = c.workDays;

  JsonObject l = doc["led"].to<JsonObject>();
  l["on"] = c.ledOn;
  l["from"] = hmStr(c.ledFrom);
  l["to"] = hmStr(c.ledTo);
  l["pct"] = c.ledPct;

  JsonObject w = doc["weather"].to<JsonObject>();
  w["on"] = c.wOn;
  w["lat"] = String(c.wLat);
  w["lon"] = String(c.wLon);
  w["api"] = (maskSecret && c.wApi[0]) ? String(SECRET_MASK) : String(c.wApi);

  JsonObject cu = doc["cur"].to<JsonObject>();
  cu["on"] = c.cOn;
  JsonArray codes = cu["codes"].to<JsonArray>();
  for (int i = 0; i < CUR_MAX; i++)
    codes.add(String(c.cCodes[i]));

  JsonObject d = doc["disp"].to<JsonObject>();
  d["pulse"] = c.pulseUs;
  d["refresh"] = c.refreshMin;

  out = "";
  serializeJson(doc, out);
}

// Сохранить настройки в NVS (с настоящим ключом API, без маски).
// Вызывается из веба после сохранения. Запись ~2,5 КБ во флеш — десятки мс.
static bool saveNVS(const Flip_Config_struct &c)
{
  String js;
  toJson(c, js, false);
  Preferences p;
  if (!p.begin("flip", false))
    return false;
  bool ok = p.putString("cfg", js) == js.length();
  p.end();
  return ok;
}

// Загрузить настройки из NVS при старте (setup). Нет записи — умолчания.
void Flip_LoadNVS()
{
  if (!FlipMutex)
    FlipMutex = xSemaphoreCreateMutex();
  setDefaults(FlipCfg);
  Preferences p;
  // Только чтение: если раздела ещё нет (первый запуск), begin вернёт false
  if (!p.begin("flip", true))
  {
    syslog.send("Flip config: defaults (no NVS yet)");
    return;
  }
  String js = p.getString("cfg", "");
  p.end();
  if (js.isEmpty())
  {
    syslog.send("Flip config: defaults");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, js))
  {
    syslog.send("Flip config: NVS damaged, defaults");
    return;
  }
  fromJson(doc.as<JsonVariantConst>(), FlipCfg);
  syslog.sendf("Flip config loaded (%u bytes)", js.length());
}

// Настройки для веба (GET /FlipConfig.json)
void Flip_ToJson(String &out, bool maskSecret)
{
  // Копия в куче (1,7 КБ): JSON собираем уже без мьютекса
  Flip_Config_struct *c = new (std::nothrow) Flip_Config_struct;
  if (!c)
  {
    out = "{}";
    return;
  }
  if (lockCfg())
  {
    *c = FlipCfg;
    unlockCfg();
  }
  toJson(*c, out, maskSecret);
  delete c;
}

// Сохранить настройки из веба (POST /FlipConfig). Возвращает false и текст ошибки.
// Порядок: разбор во временную копию → проверка → запись в FlipCfg под мьютексом →
// NVS → команды задачам взять новые настройки.
bool Flip_ApplyJson(const char *json, size_t len, String &err)
{
  JsonDocument doc;
  if (deserializeJson(doc, json, len))
  {
    err = "Неверный JSON";
    return false;
  }
  if (!doc["screens"].is<JsonArrayConst>())
  {
    err = "Нет списка экранов";
    return false;
  }
  Flip_Config_struct *c = new (std::nothrow) Flip_Config_struct;
  if (!c)
  {
    err = "Мало памяти";
    return false;
  }
  if (!lockCfg())
  {
    delete c;
    err = "Занято, повторите";
    return false;
  }
  *c = FlipCfg;
  unlockCfg();
  fromJson(doc.as<JsonVariantConst>(), *c);
  if (lockCfg())
  {
    FlipCfg = *c;
    unlockCfg();
  }
  bool saved = saveNVS(*c);
  delete c;
  xEventGroupSetBits(Commands_Event, C_Flip_Cfg | C_Data_Cfg);
  if (!saved)
  {
    err = "Не удалось записать в NVS (настройки действуют до перезагрузки)";
    return false;
  }
  syslog.send("Flip config saved");
  return true;
}

void Flip_GetDataCfg(Flip_Config_struct &c)
{
  if (lockCfg())
  {
    c = FlipCfg;
    unlockCfg();
  }
}

// Предпросмотр: текст из веба на табло на 2 минуты (выполнит EngineTask)
void Flip_SetPreview(const char *text)
{
  if (!lockCfg())
    return;
  Flip_CopyUtf8(previewText, text ? text : "", FLIP_TEXT_MAX);
  unlockCfg();
  xEventGroupSetBits(Commands_Event, C_Flip_Preview);
}

/////////////////////////////////////////////////////////////////////////////
//                         Движок (только EngineTask)                       //
/////////////////////////////////////////////////////////////////////////////

#define PREVIEW_MS 120000UL // Сколько держится предпросмотр

static Flip_Config_struct E;              // Копия настроек движка (static — не на стеке)
static char engPreview[FLIP_TEXT_MAX + 1]; // Копия текста предпросмотра
static bool running = true;               // false — «Стоп»
static uint8_t testStage = 0;             // 0 — теста нет, 1..3 — этапы
static uint32_t testMs = 0;
static bool previewOn = false;
static uint32_t previewStart = 0;
static uint8_t carIdx = FLIP_SCREENS - 1;  // Текущий экран карусели
static uint32_t carStart = 0;
static bool carValid = false;
static bool forceNext = false;            // Следующий вывод — все точки
static uint8_t lastMode = 255, lastIdx = 255;
static uint32_t lastRender = 0, lastRefresh = 0, lastSec = 0;
// Последняя выставленная яркость, %. -1 — «ещё не выставляли» (выставить при первой
// проверке). Раньше здесь был uint8_t со стартовым 255, и это же число означало
// 100 % — поэтому 100 % не включались никогда (прошивка считала, что уже стоит).
static int16_t lastPct = -1;
// Галетник: дребезг гасим тремя одинаковыми чтениями подряд (300 мс)
static uint8_t trigRaw = FLIP_NO_SCREEN, trigCnt = 0;
static uint32_t trigChangedMs = 0;

// Выставить подсветку: pct — яркость 0..100 %.
// 100 % — пин просто включён (HIGH), без ШИМ: никакой «пилы», полный ток.
// 1..99 % — ШИМ 1 кГц, 8 бит. 0 % — ШИМ с нулём (пин в LOW).
// При переходе через 100 % пин переключается между ШИМ и обычным выходом:
// ledcDetach() освобождает пин от ШИМ, ledcAttach() подключает обратно.
static bool pwmOn = false; // Пин сейчас подключён к ШИМ (а не обычный выход)
static void setBacklight(int16_t pct)
{
  if (pct >= 100)
  {
    if (pwmOn)
      ledcDetach(LED_PWM_Pin);
    pwmOn = false;
    pinMode(LED_PWM_Pin, OUTPUT);
    digitalWrite(LED_PWM_Pin, HIGH);
    return;
  }
  if (!pwmOn)
    pwmOn = ledcAttach(LED_PWM_Pin, 1000, 8);
  ledcWrite(LED_PWM_Pin, (pct * 255 + 50) / 100);
}

// Подсветка, первая копия настроек, тест при включении
void Flip_Init()
{
  if (lockCfg())
  {
    E = FlipCfg;
    unlockCfg();
  }
  Flip_SetPulse(E.pulseUs);
  // Подсветка выключена до первой проверки расписания (раз в секунду в Flip_Loop)
  setBacklight(0);
  testStage = 1; // Как в старой прошивке: при включении всё зажечь и погасить
  xEventGroupSetBits(Status_Event, S_Flip_Run);
  lastRefresh = millis();
}

// Входы PCF8574 (раз в 100 мс). Положение = единственный замкнутый вход.
// Ни одного или несколько сразу (галетник между положениями) — «нет положения».
void Flip_TriggerInput(uint8_t port)
{
  uint8_t low = ~port;
  uint8_t pos = (low && !(low & (low - 1))) ? __builtin_ctz(low) : FLIP_NO_SCREEN;
  if (pos == trigRaw)
  {
    if (trigCnt < 3)
      trigCnt++;
  }
  else
  {
    trigRaw = pos;
    trigCnt = 1;
  }
  if (trigCnt >= 3 && FlipTrigPos != trigRaw)
  {
    FlipTrigPos = trigRaw;
    trigChangedMs = millis();
    if (trigRaw == FLIP_NO_SCREEN)
      syslog.send("Switch: no position");
    else
      syslog.sendf("Switch: position P%u", trigRaw);
  }
}

// Можно ли показывать экран i в карусели сейчас
static bool screenAllowed(int i, bool timeOk, uint8_t wday, int nowMin)
{
  const FlipScreen &s = E.scr[i];
  if (!s.on)
    return false;
  if (!timeOk)
    return true; // Время неизвестно — расписание не применяем
  if (wday >= 1 && wday <= 7 && !(s.days & (1 << (wday - 1)))) // День недели 1..7, пн = 1
    return false;
  return inWindow(s.from, s.to, nowMin);
}

// Попадает ли сейчас в режим работы (время и день недели). wday — 1..7, пн = 1.
// Окно через полночь (например, 22:00–02:00): после полуночи день недели
// берётся вчерашний — окно «принадлежит» дню, в который началось.
static bool workAllowed(uint8_t wday, int nowMin)
{
  if (!inWindow(E.workFrom, E.workTo, nowMin))
    return false;
  if (wday < 1 || wday > 7)
    return true; // День недели неизвестен — не ограничиваем
  if (E.workFrom > E.workTo && nowMin < E.workTo)
    wday = wday == 1 ? 7 : wday - 1; // Хвост окна после полуночи — вчерашний день
  return E.workDays & (1 << (wday - 1));
}

// Выбрать следующий разрешённый экран карусели. false — показывать нечего.
static bool carouselNext(bool timeOk, uint8_t wday, int nowMin, uint32_t now)
{
  for (int k = 1; k <= FLIP_SCREENS; k++)
  {
    int i = (carIdx + k) % FLIP_SCREENS;
    if (screenAllowed(i, timeOk, wday, nowMin))
    {
      carIdx = i;
      carStart = now;
      carValid = true;
      return true;
    }
  }
  carValid = false;
  return false;
}

static void setBit(EventBits_t bit, bool on)
{
  on ? xEventGroupSetBits(Status_Event, bit) : xEventGroupClearBits(Status_Event, bit);
}

void Flip_Loop()
{
  uint32_t now = millis();

  //................Команды из веба................
  EventBits_t cmd = xEventGroupGetBits(Commands_Event);
  if (cmd & C_Flip_Cfg)
  {
    xEventGroupClearBits(Commands_Event, C_Flip_Cfg);
    if (lockCfg())
    {
      E = FlipCfg;
      unlockCfg();
    }
    Flip_SetPulse(E.pulseUs);
    lastMode = 255; // Перерисовать сразу
    lastPct = -1; // Подсветку выставить заново по новым настройкам
  }
  if (cmd & C_Flip_Run)
  {
    xEventGroupClearBits(Commands_Event, C_Flip_Run);
    running = true;
    previewOn = false;
    lastMode = 255;
    syslog.send("Flip: run");
  }
  if (cmd & C_Flip_Stop)
  {
    xEventGroupClearBits(Commands_Event, C_Flip_Stop);
    running = false;
    syslog.send("Flip: stop");
  }
  if (cmd & C_Flip_Test)
  {
    xEventGroupClearBits(Commands_Event, C_Flip_Test);
    testStage = 1;
  }
  if (cmd & C_Flip_Preview)
  {
    xEventGroupClearBits(Commands_Event, C_Flip_Preview);
    if (lockCfg())
    {
      strcpy(engPreview, previewText);
      unlockCfg();
    }
    previewOn = true;
    previewStart = now;
    lastMode = 255;
  }
  if (cmd & C_Flip_Refresh)
  {
    xEventGroupClearBits(Commands_Event, C_Flip_Refresh);
    forceNext = true;
    lastMode = 255;
  }

  //................Тест: 1 с всё зажжено, 1 с всё погашено................
  // Без vTaskDelay на 2 секунды: этапы идут по millis(), цикл задачи не стоит
  if (testStage)
  {
    uint8_t frame[FLIP_COLS];
    FlipMode = FM_TEST;
    if (testStage == 1)
    {
      memset(frame, 0x7F, sizeof(frame));
      Flip_Show(frame, true);
      testMs = millis();
      testStage = 2;
    }
    else if (testStage == 2 && millis() - testMs >= 1000)
    {
      memset(frame, 0, sizeof(frame));
      Flip_Show(frame, true);
      testMs = millis();
      testStage = 3;
    }
    else if (testStage == 3 && millis() - testMs >= 1000)
    {
      testStage = 0;
      lastMode = 255;
    }
    return;
  }

  //................Что показывать сейчас................
  DateTime t = DS;
  bool timeOk = t.year >= 2020;
  int nowMin = t.hour * 60 + t.minute;
  // Вне режима работы → табло чёрное. Время неизвестно — расписание не применяем.
  bool night = E.workOn && timeOk && !workAllowed(t.day, nowMin);

  if (previewOn && now - previewStart >= PREVIEW_MS)
  {
    previewOn = false;
    lastMode = 255;
  }

  uint8_t mode = FM_BLANK, idx = FLIP_NO_SCREEN;
  const char *text = "";
  bool trigUsed = false;
  if (previewOn)
  {
    mode = FM_PREVIEW;
    text = engPreview;
  }
  else if (!running)
    mode = FM_STOP;
  else if (night)
  {
    mode = FM_OFF;
    text = ""; // Полностью чёрное табло
  }
  else
  {
    bool carousel = true;
    // Переключатель работает, только если PCF8574 жив: при обрыве I2C все входы
    // читаются как «разомкнуты», и табло без этой проверки погасло бы
    if (E.trigOn && !(xEventGroupGetBits(Status_Event2) & S_Er_PCF8574))
    {
      uint8_t pos = FlipTrigPos;
      uint8_t sc = pos < 8 ? E.trigMap[pos] : FLIP_NO_SCREEN;
      if (sc >= FLIP_SCREENS)
        sc = FLIP_NO_SCREEN;
      if (E.trigMode == 0)
      {
        if (sc != FLIP_NO_SCREEN)
        {
          mode = FM_TRIG;
          idx = sc;
          carousel = false;
        }
        else if (E.trigIdle)
          carousel = false; // Пустое положение → чёрное табло
      }
      else if (sc != FLIP_NO_SCREEN && now - trigChangedMs < E.trigSec * 1000UL)
      {
        mode = FM_TRIG;
        idx = sc;
        carousel = false;
      }
      trigUsed = (mode == FM_TRIG);
    }
    if (carousel)
    {
      bool ok = carValid && screenAllowed(carIdx, timeOk, t.day, nowMin) &&
                now - carStart < E.scr[carIdx].sec * 1000UL;
      if (!ok)
        ok = carouselNext(timeOk, t.day, nowMin, now);
      if (ok)
      {
        mode = FM_CAROUSEL;
        idx = carIdx;
      }
    }
    if (idx != FLIP_NO_SCREEN)
      text = E.scr[idx].text;
  }

  //................Периодическое «перещёлкивание» всех точек................
  // Против залипших точек. Вне режима работы и на «Стоп» не щёлкаем (шумно и не нужно).
  if (E.refreshMin && now - lastRefresh >= E.refreshMin * 60000UL)
  {
    if (mode != FM_OFF && mode != FM_STOP)
      forceNext = true;
    lastRefresh = now;
  }

  //................Вывод................
  if (mode != FM_STOP)
  {
    bool changed = mode != lastMode || idx != lastIdx;
    if (changed || forceNext || now - lastRender >= 1000)
    {
      uint8_t frame[FLIP_COLS];
      Flip_Render(text, frame);
      Flip_Show(frame, forceNext);
      forceNext = false;
      lastRender = millis();
      lastMode = mode;
      lastIdx = idx;
    }
  }
  FlipMode = mode;
  FlipScreenIdx = idx;

  //................Раз в секунду: подсветка и флаги для веба................
  if (now - lastSec >= 1000)
  {
    lastSec = now;
    // Вне режима работы подсветка тоже выключена
    bool led = !night && E.ledOn && (!timeOk || inWindow(E.ledFrom, E.ledTo, nowMin));
    int16_t pct = led ? E.ledPct : 0;
    if (pct != lastPct)
    {
      setBacklight(pct);
      lastPct = pct;
    }
    setBit(S_Flip_Led, pct > 0);
    setBit(S_Flip_Run, running);
    setBit(S_Flip_Night, night);
    setBit(S_Flip_Trig, trigUsed);
  }
}
