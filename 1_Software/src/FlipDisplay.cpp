/*
 * FlipDisplay.cpp — вывод точек на табло и рисование текста.
 *
 * Две независимые части:
 *  1) Железо: Flip_Show() сравнивает новый кадр с тем, что уже показано,
 *     и перекидывает только изменившиеся точки. Протокол — как в старой
 *     прошивке (Plata Flipdot 11.03.2026), он проверен на этом табло.
 *  2) Текст: Flip_Render() разбирает строку экрана с {токенами}, подставляет
 *     время/погоду/курсы и раскладывает буквы по колонкам. Раскладка
 *     сделана точь-в-точь как в старой прошивке, чтобы старые экраны
 *     выглядели так же: буквы «сжаты» (пустые края убраны), между буквами
 *     одна пустая колонка, каждый кусок между {LEFT}/{CENTER}/{RIGHT}
 *     выравнивается сам по себе.
 */
#include "FlipDisplay.h"
#include "Font.h"
#include "Weather.h"
#include <new> // new (std::nothrow) — при нехватке памяти вернёт nullptr, а не упадёт

uint8_t FlipShown[FLIP_COLS];       // Что сейчас на табло (см. FlipDisplay.h)
static bool shownKnown = false;     // false — после включения состояние точек неизвестно
static volatile uint16_t pulseUs = 1000; // Импульс на катушку, мкс

/////////////////////////////////////////////////////////////////////////////
//                               Железо                                    //
/////////////////////////////////////////////////////////////////////////////

// Все пины табло — выходы, низкий уровень (ни одна катушка не под током).
// Вызывается первой строкой setup(): пока пины «висят» входами, драйверы
// табло могут поймать помеху. GPIO2, 12, 15 — «пины загрузки» ESP32,
// поэтому трогаем их только после старта, а не держим внешней подтяжкой.
void Flip_InitPins()
{
  const uint8_t pins[] = {DOT_DATA_Pin, DOT_LATCH_Pin, DOT_CLOCK_Pin,
                          DOT_SETRESET_Pin, DOT_PULSE_Pin, DOT_HALF_Pin};
  for (uint8_t p : pins)
  {
    // Ядро 3.x не даёт писать уровень в пин до pinMode (ошибка в мониторе порта),
    // поэтому сначала режим. «Всплеска» HIGH нет: после сброса выходной регистр = 0.
    pinMode(p, OUTPUT);
    digitalWrite(p, LOW);
  }
}

// Длительность импульса на катушку. Меньше 200 мкс точка может не перекинуться,
// больше 5 мс — катушка лишний раз греется. Старая прошивка: всегда 1000 мкс.
void Flip_SetPulse(uint16_t us)
{
  if (us < 200)
    us = 200;
  if (us > 5000)
    us = 5000;
  pulseUs = us;
}

// Перекинуть одну точку. col 0..59, row 0..6, on — показать (true) или убрать.
// Команда драйверу — 8 бит: 3 бита строки и 5 бит колонки в своей половине
// табло; передаётся старшим битом вперёд, затем «защёлка» и импульс на катушку.
static void dotWrite(uint8_t col, uint8_t row, bool on)
{
  bool right = col >= 30;
  digitalWrite(DOT_HALF_Pin, right ? HIGH : LOW); // Какая половина табло
  uint8_t c = right ? col - 30 : col;
  uint8_t cmd = (uint8_t)((row & 0x07) << 5) | (c & 0x1F);

  digitalWrite(DOT_LATCH_Pin, LOW);
  for (int8_t i = 7; i >= 0; i--)
  {
    digitalWrite(DOT_CLOCK_Pin, LOW);
    digitalWrite(DOT_DATA_Pin, (cmd >> i) & 1);
    digitalWrite(DOT_CLOCK_Pin, HIGH); // Бит записывается по фронту такта
  }
  digitalWrite(DOT_LATCH_Pin, HIGH); // Защёлкнуть команду
  delayMicroseconds(10);
  digitalWrite(DOT_LATCH_Pin, LOW);

  digitalWrite(DOT_SETRESET_Pin, on ? HIGH : LOW); // Куда перекинуть
  digitalWrite(DOT_PULSE_Pin, HIGH);               // Ток через катушку
  delayMicroseconds(pulseUs);
  digitalWrite(DOT_PULSE_Pin, LOW);
}

// Вывести кадр на табло (вызывает только EngineTask, см. FlipDisplay.h).
// Старая прошивка при любом изменении перекидывала все 420 точек (~0,45 с щелчков);
// теперь — только те, что изменились: при смене секунд на часах это 5–15 точек.
// Чтобы залипшая точка не висела вечно, Flip.cpp периодически вызывает force.
int Flip_Show(const uint8_t *frame, bool force)
{
  if (!shownKnown)
    force = true; // После включения не знаем, что на табло — перекидываем всё
  int flipped = 0;
  for (uint8_t col = 0; col < FLIP_COLS; col++)
  {
    uint8_t want = frame[col] & 0x7F; // Бит 7 не существует (7 строк)
    uint8_t diff = force ? 0x7F : (uint8_t)(want ^ FlipShown[col]);
    if (!diff)
      continue;
    for (uint8_t row = 0; row < FLIP_ROWS; row++)
      if (diff & (1 << row))
      {
        dotWrite(col, row, want & (1 << row));
        flipped++;
      }
    FlipShown[col] = want;
  }
  shownKnown = true;
  return flipped;
}

/////////////////////////////////////////////////////////////////////////////
//                               Шрифт                                     //
/////////////////////////////////////////////////////////////////////////////

// Дополнительные знаки, которых нет в Font.h. Код Unicode → 5 столбцов.
struct ExtraGlyph
{
  uint32_t cp;
  uint8_t cols[5];
};
static const ExtraGlyph EXTRA[] = {
    {0x00B0, {0x06, 0x09, 0x09, 0x06, 0x00}}, // ° градус (тот же, что старый «&»)
    {0x20BD, {0x20, 0x7F, 0x29, 0x29, 0x06}}, // ₽ рубль
    {0x20AC, {0x14, 0x3E, 0x55, 0x41, 0x22}}, // € евро
    {0x2191, {0x04, 0x02, 0x7F, 0x02, 0x04}}, // ↑ стрелка вверх (курс вырос)
    {0x2193, {0x10, 0x20, 0x7F, 0x20, 0x10}}, // ↓ стрелка вниз (курс упал)
};

// Взять символ из шрифта и «сжать»: убрать пустые колонки слева и справа.
// cp — код символа Unicode, out — сюда кладутся колонки (до 5).
// Возвращает ширину 1..5. Пробел и неизвестный символ — одна пустая колонка
// (так было и в старой прошивке).
static uint8_t glyph(uint32_t cp, uint8_t *out)
{
  const uint8_t *src = nullptr;
  if (cp >= 32 && cp <= 126)
    src = english_font[cp - 32];
  else if (cp >= 0x0410 && cp <= 0x044F)
    src = russian_font[cp - 0x0410]; // А..Я (0..31), а..я (32..63)
  else if (cp == 0x0401)
    src = russian_font[64]; // Ё
  else if (cp == 0x0451)
    src = russian_font[65]; // ё
  else
    for (const ExtraGlyph &g : EXTRA)
      if (g.cp == cp)
        src = g.cols;

  if (!src)
  {
    out[0] = 0;
    return 1;
  }
  int left = 0, right = 4;
  while (left < 5 && src[left] == 0)
    left++;
  while (right >= 0 && src[right] == 0)
    right--;
  if (left > right)
  {
    out[0] = 0;
    return 1;
  }
  uint8_t w = right - left + 1;
  memcpy(out, src + left, w);
  return w;
}

// Прочитать один символ UTF-8 и сдвинуть указатель. Русская буква в UTF-8 —
// 2 байта, знаки ₽ € ↑ ↓ — 3 байта. Битая последовательность → 0xFFFD.
static uint32_t utf8Next(const char *&p)
{
  uint8_t c = (uint8_t)*p++;
  if (c < 0x80)
    return c;
  int more;
  uint32_t cp;
  if ((c & 0xE0) == 0xC0)      { more = 1; cp = c & 0x1F; }
  else if ((c & 0xF0) == 0xE0) { more = 2; cp = c & 0x0F; }
  else if ((c & 0xF8) == 0xF0) { more = 3; cp = c & 0x07; }
  else
    return 0xFFFD;
  while (more--)
  {
    if (((uint8_t)*p & 0xC0) != 0x80) // Не продолжение (или конец строки) — дальше не читаем
      return 0xFFFD;
    cp = (cp << 6) | ((uint8_t)*p++ & 0x3F);
  }
  return cp;
}

// Скопировать строку src в dst, не больше maxBytes байт (dst — минимум maxBytes + 1).
// Если обрезать пришлось — по границе символа, чтобы не осталось половины русской буквы.
void Flip_CopyUtf8(char *dst, const char *src, size_t maxBytes)
{
  size_t n = strlen(src);
  if (n > maxBytes)
  {
    n = maxBytes;
    while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) // src[n] — середина буквы: отступаем к её началу
      n--;
  }
  memcpy(dst, src, n);
  dst[n] = 0;
}

/////////////////////////////////////////////////////////////////////////////
//                               Токены                                    //
/////////////////////////////////////////////////////////////////////////////

// Значок погоды по коду OpenWeather (таблица из старой прошивки)
static int weatherIcon(int id)
{
  if (id >= 200 && id <= 232) return 6; // гроза
  if (id >= 300 && id <= 321) return 4; // морось
  if (id == 500 || id == 501) return 5; // небольшой дождь
  if (id >= 502 && id <= 531) return 4; // дождь
  if (id >= 600 && id <= 622) return 7; // снег
  if (id >= 701 && id <= 781) return 8; // туман
  if (id == 801) return 1;              // малооблачно
  if (id == 802) return 2;              // облачно
  if (id == 803 || id == 804) return 3; // пасмурно
  return 0;                             // ясно
}

// Токены прогноза: MIN/MAX/POP/WMAX/WDAY — сегодня, MIN2/MAX2/POP2/WMAX2/WDAY2 — завтра.
// Возвращает -1 — это не токен прогноза; 0 — токен прогноза, но данных нет
// (выключено, устарели, часы не идут); 1 — итог дня в ds посчитан.
static int forecastDay(const char *name, const DateTime &t, bool timeOk,
                       const WeatherSnap &w, DaySum &ds)
{
  static const char *NAMES[] = {"MIN", "MAX", "POP", "WMAX", "WDAY",
                                "MIN2", "MAX2", "POP2", "WMAX2", "WDAY2"};
  int idx = -1;
  for (int i = 0; i < 10; i++)
    if (!strcmp(name, NAMES[i]))
      idx = i;
  if (idx < 0)
    return -1;
  bool tomorrow = idx >= 5;
  bool fresh = w.wOn && w.fHas && (millis() - w.fMs < DATA_FRESH_MS);
  if (!fresh || !timeOk)
    return 0;
  // «Сегодня» — по часам устройства (местное время), как и {DD}/{DAY}
  uint32_t today = Weather_DayNum(t.year, t.month, t.date);
  return Weather_Day(w, today + (tomorrow ? 1 : 0), !tomorrow, ds) ? 1 : 0;
}

// Заменить токен {name} значением. Возвращает false, если токен незнакомый —
// тогда он остаётся на табло как обычный текст (видно опечатку).
// Значения погоды и курсов:
//   Off — выключено в настройках; число — данные свежие (моложе 3 часов);
//   Err — последний запрос не удался; nd — данных ещё не было.
static bool tokenValue(const char *name, char *out, size_t sz,
                       const DateTime &t, bool timeOk, const WeatherSnap &w)
{
  static const char *DAYS[] = {"ПН", "ВТ", "СР", "ЧТ", "ПТ", "СБ", "ВС"};
  static const char *MONTHS[] = {"ЯНВ", "ФЕВ", "МАР", "АПР", "МАЙ", "ИЮН",
                                 "ИЮЛ", "АВГ", "СЕН", "ОКТ", "НОЯ", "ДЕК"};
  // --- Время ---
  if (!strcmp(name, "TIME"))
  {
    if (timeOk) snprintf(out, sz, "%02d:%02d", t.hour, t.minute);
    else        snprintf(out, sz, "--:--");
    return true;
  }
  if (!strcmp(name, "SS"))   { snprintf(out, sz, "%02d", t.second); return true; }
  if (!strcmp(name, "DD"))   { snprintf(out, sz, "%02d", t.date); return true; }
  if (!strcmp(name, "MM"))   { snprintf(out, sz, "%02d", t.month); return true; }
  if (!strcmp(name, "YYYY")) { snprintf(out, sz, "%04d", t.year); return true; }
  if (!strcmp(name, "DAY"))
  {
    // В часах день недели 1..7 (пн = 1, вс = 7). В старой прошивке воскресенье
    // не заменялось (оставался текст «{DAY}») — исправлено.
    snprintf(out, sz, "%s", (t.day >= 1 && t.day <= 7) ? DAYS[t.day - 1] : "--");
    return true;
  }
  if (!strcmp(name, "MON"))
  {
    snprintf(out, sz, "%s", (t.month >= 1 && t.month <= 12) ? MONTHS[t.month - 1] : "---");
    return true;
  }

  // --- Погода ---
  bool isW = !strcmp(name, "TEMP") || !strcmp(name, "HUM") || !strcmp(name, "FEELS") ||
             !strcmp(name, "WIND") || !strcmp(name, "PRESS");
  if (isW)
  {
    bool fresh = w.wHas && (millis() - w.wMs < DATA_FRESH_MS);
    if (!w.wOn)        snprintf(out, sz, "Off");
    else if (!fresh)   snprintf(out, sz, w.wErr ? "Err" : "nd");
    else if (!strcmp(name, "TEMP"))  snprintf(out, sz, "%d", (int)lroundf(w.temp));
    else if (!strcmp(name, "FEELS")) snprintf(out, sz, "%d", (int)lroundf(w.feels));
    else if (!strcmp(name, "WIND"))  snprintf(out, sz, "%d", (int)lroundf(w.wind));
    else if (!strcmp(name, "HUM"))   snprintf(out, sz, "%d", w.hum);
    else                             snprintf(out, sz, "%d", w.press);
    return true;
  }

  // --- Прогноз: {MIN} {MAX} {POP} {WMAX} — сегодня, то же с «2» на конце — завтра ---
  DaySum ds;
  int fc = forecastDay(name, t, timeOk, w, ds);
  if (fc >= 0)
  {
    const char *base = name; // Имя без «2» на конце
    char nm[8];
    size_t bl = strlen(name);
    if (bl > 1 && name[bl - 1] == '2' && bl - 1 < sizeof(nm))
    {
      memcpy(nm, name, bl - 1);
      nm[bl - 1] = 0;
      base = nm;
    }
    if (!w.wOn)                   snprintf(out, sz, "Off");
    else if (fc == 0)             snprintf(out, sz, w.fErr ? "Err" : "nd");
    else if (!strcmp(base, "MIN")) snprintf(out, sz, "%d", ds.tmin);
    else if (!strcmp(base, "MAX")) snprintf(out, sz, "%d", ds.tmax);
    else if (!strcmp(base, "POP")) snprintf(out, sz, "%d", ds.pop);
    else                           snprintf(out, sz, "%d", ds.wind);
    return true;
  }

  // --- Курсы: {USD} — курс, {USD+} — стрелка изменения ---
  size_t nl = strlen(name);
  bool arrow = nl > 1 && name[nl - 1] == '+';
  size_t codeLen = arrow ? nl - 1 : nl;
  for (int i = 0; i < CUR_MAX; i++)
  {
    if (!w.codes[i][0] || strlen(w.codes[i]) != codeLen || strncmp(name, w.codes[i], codeLen))
      continue;
    bool fresh = w.cHas && w.valOk[i] && (millis() - w.cMs < DATA_FRESH_MS);
    if (!w.cOn)       snprintf(out, sz, "Off");
    else if (!fresh)  snprintf(out, sz, w.cErr ? "Err" : "nd");
    else if (!arrow)  snprintf(out, sz, "%.2f", w.val[i]);
    else if (w.val[i] > w.prev[i] + 0.00001f) snprintf(out, sz, "↑");
    else if (w.val[i] < w.prev[i] - 0.00001f) snprintf(out, sz, "↓");
    else              snprintf(out, sz, "=");
    return true;
  }
  return false;
}

/////////////////////////////////////////////////////////////////////////////
//                            Раскладка текста                             //
/////////////////////////////////////////////////////////////////////////////
// Строка сначала превращается в список «элементов»: символы (код Unicode),
// метки выравнивания и значок погоды. Потом список раскладывается по колонкам.
#define EL_LEFT 0x80000001u
#define EL_CENTER 0x80000002u
#define EL_RIGHT 0x80000003u
#define EL_ICON 0x80000100u   // + номер значка (0..8), EL_ICON + 0xFF — пустое место
#define EL_MAX 200            // Больше 60 колонок всё равно не поместится

static inline bool isGlyph(uint32_t e) { return e < 0x80000000u; }

struct ElemList
{
  uint32_t e[EL_MAX];
  int n = 0;
  void push(uint32_t v)
  {
    if (n < EL_MAX)
      e[n++] = v;
  }
  void pushText(const char *s)
  {
    while (*s)
      push(utf8Next(s));
  }
};

// Нарисовать значок погоды (10 колонок) с выравниванием align (0 — влево,
// 1 — по центру, 2 — вправо)
static void drawIcon(uint8_t *frame, int align, uint32_t el)
{
  const int W = 10;
  int start = align == 0 ? 0 : align == 2 ? FLIP_COLS - W : (FLIP_COLS - W) / 2;
  int idx = el - EL_ICON;
  for (int c = 0; c < W; c++)
    frame[start + c] = (idx <= 8) ? weather_icons[idx][c] : 0;
}

void Flip_Render(const char *text, uint8_t *frame)
{
  memset(frame, 0, FLIP_COLS);
  if (!text || !*text)
    return;

  // Снимки времени и данных: на всё время рисования значения не меняются
  DateTime t = DS;
  bool timeOk = t.year >= 2020;
  WeatherSnap w;
  Weather_Get(w);

  // 1. Текст → элементы
  // Список большой (800 байт), поэтому в куче: Flip_Render зовут и из веба,
  // а там стек задачи небольшой.
  ElemList *L = new (std::nothrow) ElemList;
  if (!L)
    return;
  const char *p = text;
  while (*p)
  {
    if (*p == '{')
    {
      const char *end = strchr(p + 1, '}');
      if (end && end - p - 1 > 0 && end - p - 1 < 12)
      {
        char name[12];
        memcpy(name, p + 1, end - p - 1);
        name[end - p - 1] = 0;
        char val[24];
        bool ok = true;
        if (!strcmp(name, "LEFT"))        L->push(EL_LEFT);
        else if (!strcmp(name, "CENTER")) L->push(EL_CENTER);
        else if (!strcmp(name, "RIGHT"))  L->push(EL_RIGHT);
        else if (!strcmp(name, "WEATHER"))
        {
          bool fresh = w.wOn && w.wHas && (millis() - w.wMs < DATA_FRESH_MS);
          L->push(EL_ICON + (fresh ? weatherIcon(w.id) : 0xFF));
        }
        else if (!strcmp(name, "WDAY") || !strcmp(name, "WDAY2"))
        {
          // Значок погоды на день (сегодня / завтра); нет прогноза — пустое место
          DaySum ds;
          L->push(EL_ICON + (forecastDay(name, t, timeOk, w, ds) == 1 ? weatherIcon(ds.id) : 0xFF));
        }
        else if (tokenValue(name, val, sizeof(val), t, timeOk, w))
          L->pushText(val);
        else
          ok = false;
        if (ok)
        {
          p = end + 1;
          continue;
        }
      }
    }
    L->push(utf8Next(p)); // Обычный символ (или незнакомый токен — как текст)
  }

  // 2. Элементы → колонки.
  // После каждого символа — пустая колонка, кроме самого последнего элемента строки
  // (как в старой прошивке: там после каждой буквы вставлялся пробел шириной 1).
  int align = 0; // По умолчанию — влево
  int i = 0;
  uint8_t g[5];
  while (i < L->n)
  {
    uint32_t e = L->e[i];
    if (e == EL_LEFT || e == EL_CENTER || e == EL_RIGHT)
    {
      align = e - EL_LEFT;
      i++;
      continue;
    }
    if (!isGlyph(e))
    {
      drawIcon(frame, align, e);
      i++;
      continue;
    }
    // Кусок подряд идущих символов: считаем ширину, потом рисуем
    int j = i, width = 0;
    while (j < L->n && isGlyph(L->e[j]))
    {
      width += glyph(L->e[j], g) + (j < L->n - 1 ? 1 : 0);
      j++;
    }
    int pos = align == 0 ? 0 : align == 2 ? FLIP_COLS - width : (FLIP_COLS - width) / 2;
    if (pos < 0)
      pos = 0; // Не помещается — прижимаем влево, лишнее справа обрезается
    for (int k = i; k < j && pos < FLIP_COLS; k++)
    {
      uint8_t gw = glyph(L->e[k], g);
      for (uint8_t c = 0; c < gw && pos < FLIP_COLS; c++)
        frame[pos++] = g[c];
      if (k < L->n - 1 && pos < FLIP_COLS)
        frame[pos++] = 0; // Промежуток между буквами
    }
    i = j;
  }
  delete L;
}
