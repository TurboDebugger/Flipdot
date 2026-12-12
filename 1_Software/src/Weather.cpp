/*
 * Weather.cpp — задача DataTask: погода и курсы валют из интернета.
 *
 * Погода: OpenWeather (нужны координаты и бесплатный ключ API),
 *         раз в 30 минут; при ошибке — повтор через 5 минут.
 *         Вместе с текущей погодой запрашивается прогноз на 48 часов
 *         (/data/2.5/forecast — есть в бесплатном тарифе, шаг 3 часа):
 *         из него считаются итоги на сегодня и завтра (Weather_Day).
 * Курсы:  ЦБ РФ через зеркало cbr-xml-daily.ru (без ключа),
 *         раз в час; при ошибке — повтор через 5 минут.
 *
 * Почему отдельная задача: HTTPS-запрос (шифрование + ожидание ответа) идёт
 * от долей секунды до 10 секунд. EngineTask и EthernetTask под watchdog
 * (10 с) и так долго стоять не могут, а эта задача в watchdog не добавлена.
 *
 * В старой прошивке запрос делался только в 00 секунд нужной минуты и без
 * повтора: одна неудача — и до следующего часа на табло «Err». Теперь повтор
 * через 5 минут, а старые данные показываются, пока им меньше 3 часов.
 */
#include "Weather.h"
#include "Flip.h"
#include <WiFiClientSecure.h> // HTTPS (в ядре 3.x это NetworkClientSecure)
#include <HTTPClient.h>

static WeatherSnap D;                  // Сами данные (под DataMutex)
static SemaphoreHandle_t DataMutex = NULL;

#define WEATHER_PERIOD_MS (30UL * 60000UL)
#define CURRENCY_PERIOD_MS (60UL * 60000UL)
#define RETRY_MS (5UL * 60000UL)
#define HTTP_TIMEOUT_MS 10000

void Weather_Init()
{
  if (!DataMutex)
    DataMutex = xSemaphoreCreateMutex();
}

// Копия данных для табло и веба. Если мьютекс занят дольше 100 мс
// (идёт запись — это микросекунды), вернётся пустой снимок.
void Weather_Get(WeatherSnap &s)
{
  if (DataMutex && xSemaphoreTake(DataMutex, pdMS_TO_TICKS(100)) == pdTRUE)
  {
    s = D;
    xSemaphoreGive(DataMutex);
  }
  else
    s = WeatherSnap();
}

static void lockData() { xSemaphoreTake(DataMutex, portMAX_DELAY); }
static void unlockData() { xSemaphoreGive(DataMutex); }

static void setErr(EventBits_t bit, bool on)
{
  on ? xEventGroupSetBits(Status_Event, bit) : xEventGroupClearBits(Status_Event, bit);
}

/////////////////////////////////////////////////////////////////////////////
//                               Погода                                    //
/////////////////////////////////////////////////////////////////////////////
static bool fetchWeather(const Flip_Config_struct &c)
{
  if (!c.wLat[0] || !c.wLon[0] || !c.wApi[0])
  {
    syslog.send("Weather: no coordinates or API key");
    return false;
  }
  String url = String("https://api.openweathermap.org/data/2.5/weather?lat=") + c.wLat +
               "&lon=" + c.wLon + "&appid=" + c.wApi + "&units=metric&lang=ru";

  WiFiClientSecure client;
  client.setInsecure(); // Сертификат сервера не проверяем: прошивке негде обновлять корневые сертификаты
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  if (!http.begin(client, url))
    return false;
  int code = http.GET();
  if (code != 200)
  {
    // 401 — неверный ключ API, 404 — неверные координаты
    syslog.sendf("Weather: HTTP %d", code);
    http.end();
    return false;
  }
  String body = http.getString(); // Ответ маленький (~600 байт)
  http.end();

  JsonDocument doc;
  if (deserializeJson(doc, body) || doc["main"].isNull())
  {
    syslog.send("Weather: bad JSON");
    return false;
  }

  WeatherSnap n;
  n.temp = doc["main"]["temp"] | 0.0f;
  n.feels = doc["main"]["feels_like"] | 0.0f;
  n.hum = doc["main"]["humidity"] | 0;
  // OpenWeather даёт давление в гектопаскалях, привычнее — мм рт. ст.
  n.press = (int)lroundf((doc["main"]["pressure"] | 0.0f) * 0.750062f);
  n.wind = doc["wind"]["speed"] | 0.0f;
  n.id = doc["weather"][0]["id"] | 800;
  Flip_CopyUtf8(n.city, doc["name"] | "", sizeof(n.city) - 1);

  lockData();
  D.temp = n.temp;
  D.feels = n.feels;
  D.hum = n.hum;
  D.press = n.press;
  D.wind = n.wind;
  D.id = n.id;
  strcpy(D.city, n.city);
  snprintf(D.wTime, sizeof(D.wTime), "%02d:%02d", DS.hour, DS.minute);
  D.wHas = true;
  D.wMs = millis();
  unlockData();
  syslog.sendf("Weather: %.1f C, %d%%, id %d", n.temp, n.hum, n.id);
  return true;
}

/////////////////////////////////////////////////////////////////////////////
//                         Прогноз на сутки                                //
/////////////////////////////////////////////////////////////////////////////
// Ответ /data/2.5/forecast — список 3-часовых отрезков (~600 байт каждый),
// поэтому разбираем прямо из потока с фильтром: берём только нужные поля.
static bool fetchForecast(const Flip_Config_struct &c)
{
  String url = String("https://api.openweathermap.org/data/2.5/forecast?lat=") + c.wLat +
               "&lon=" + c.wLon + "&appid=" + c.wApi + "&units=metric&cnt=" + FC_MAX;

  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  http.useHTTP10(true); // Без chunked — можно разбирать из потока (см. fetchCurrency)
  if (!http.begin(client, url))
    return false;
  int code = http.GET();
  if (code != 200)
  {
    syslog.sendf("Forecast: HTTP %d", code);
    http.end();
    return false;
  }

  // Фильтр: [0] в фильтре массива применяется ко всем его элементам
  JsonDocument filter;
  JsonObject f = filter["list"][0].to<JsonObject>();
  f["dt"] = true;
  f["main"]["temp_min"] = true;
  f["main"]["temp_max"] = true;
  f["pop"] = true;
  f["wind"]["speed"] = true;
  f["weather"][0]["id"] = true;
  filter["city"]["timezone"] = true;
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  JsonArrayConst list = doc["list"];
  if (e || list.isNull() || list.size() == 0)
  {
    syslog.sendf("Forecast: bad JSON (%s)", e.c_str());
    return false;
  }

  // Сдвиг местного времени города от UTC, секунды (Москва: 10800)
  long tz = doc["city"]["timezone"] | 0L;
  FcSlot n[FC_MAX];
  uint8_t cnt = 0;
  for (JsonObjectConst o : list)
  {
    if (cnt >= FC_MAX)
      break;
    int64_t local = (int64_t)(o["dt"] | 0LL) + tz; // Местное время отрезка, секунды от 1970
    FcSlot &s = n[cnt++];
    s.day = (uint32_t)(local / 86400);
    s.hour = (uint8_t)((local % 86400) / 3600);
    s.tmin = (int8_t)lroundf(o["main"]["temp_min"] | 0.0f);
    s.tmax = (int8_t)lroundf(o["main"]["temp_max"] | 0.0f);
    s.pop = (uint8_t)lroundf((o["pop"] | 0.0f) * 100); // OpenWeather даёт долю 0..1
    s.wind = (uint8_t)lroundf(o["wind"]["speed"] | 0.0f);
    s.id = o["weather"][0]["id"] | 800;
  }

  lockData();
  memcpy(D.fc, n, sizeof(n));
  D.fN = cnt;
  D.fHas = true;
  D.fMs = millis();
  unlockData();
  syslog.sendf("Forecast: %d slots", cnt);
  return true;
}

// Число суток от 01.01.1970 по календарной дате (алгоритм Howard Hinnant
// «days_from_civil»: без таблиц, работает для любого года после 1970).
uint32_t Weather_DayNum(int y, int m, int d)
{
  y -= m <= 2;
  int era = y / 400;
  int yoe = y - era * 400;
  int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (uint32_t)(era * 146097 + doe - 719468);
}

// Насколько «заметна» погода: из всех отрезков дня значком дня становится
// самая заметная. Порядок: гроза, снег, дождь, небольшой дождь, морось,
// туман, пасмурно, облачно, малооблачно, ясно.
static int weatherRank(int id)
{
  if (id >= 200 && id <= 232) return 9;
  if (id >= 600 && id <= 622) return 8;
  if (id >= 502 && id <= 531) return 7;
  if (id == 500 || id == 501) return 6;
  if (id >= 300 && id <= 321) return 5;
  if (id >= 701 && id <= 781) return 4;
  if (id == 803 || id == 804) return 3;
  if (id == 802) return 2;
  if (id == 801) return 1;
  return 0;
}

// Итог прогноза на сутки. Значок дня — по светлому времени (отрезки,
// начинающиеся с 6 до 18 часов); если таких нет — по всем отрезкам суток.
// Для сегодня учитывается и текущая погода: часть дня уже прошла и
// в прогнозе её нет, а сейчас — тоже «сегодня».
bool Weather_Day(const WeatherSnap &w, uint32_t dayNum, bool today, DaySum &out)
{
  bool any = false, anyDay = false;
  int bestAll = -1, bestDay = -1;
  out.pop = 0;
  out.wind = 0;
  if (today && w.wHas)
  {
    out.tmin = out.tmax = (int)lroundf(w.temp);
    out.wind = (int)lroundf(w.wind);
    bestAll = w.id;
    any = true;
  }
  for (int i = 0; i < w.fN; i++)
  {
    const FcSlot &s = w.fc[i];
    if (s.day != dayNum)
      continue;
    if (!any)
    {
      out.tmin = s.tmin;
      out.tmax = s.tmax;
    }
    any = true;
    if (s.tmin < out.tmin) out.tmin = s.tmin;
    if (s.tmax > out.tmax) out.tmax = s.tmax;
    if (s.pop > out.pop) out.pop = s.pop;
    if (s.wind > out.wind) out.wind = s.wind;
    if (bestAll < 0 || weatherRank(s.id) > weatherRank(bestAll)) bestAll = s.id;
    if (s.hour >= 6 && s.hour <= 18)
    {
      if (!anyDay || weatherRank(s.id) > weatherRank(bestDay)) bestDay = s.id;
      anyDay = true;
    }
  }
  out.id = anyDay ? bestDay : (bestAll < 0 ? 800 : bestAll);
  return any;
}

/////////////////////////////////////////////////////////////////////////////
//                              Курсы ЦБ РФ                                 //
/////////////////////////////////////////////////////////////////////////////
static bool fetchCurrency(const Flip_Config_struct &c)
{
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setTimeout(HTTP_TIMEOUT_MS);
  http.setConnectTimeout(HTTP_TIMEOUT_MS);
  // HTTP/1.0 — сервер отдаёт ответ одним куском (без chunked), тогда его можно
  // разбирать прямо из потока, не складывая все ~20 КБ в память
  http.useHTTP10(true);
  if (!http.begin(client, "https://www.cbr-xml-daily.ru/daily_json.js"))
    return false;
  int code = http.GET();
  if (code != 200)
  {
    syslog.sendf("Currency: HTTP %d", code);
    http.end();
    return false;
  }

  // Фильтр: из всего ответа берём только дату и нужные валюты
  JsonDocument filter;
  filter["Date"] = true;
  for (int i = 0; i < CUR_MAX; i++)
    if (c.cCodes[i][0])
    {
      filter["Valute"][c.cCodes[i]]["Value"] = true;
      filter["Valute"][c.cCodes[i]]["Previous"] = true;
    }
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (e || doc["Valute"].isNull())
  {
    syslog.sendf("Currency: bad JSON (%s)", e.c_str());
    return false;
  }

  lockData();
  for (int i = 0; i < CUR_MAX; i++)
  {
    strcpy(D.codes[i], c.cCodes[i]);
    JsonVariantConst v = doc["Valute"][c.cCodes[i]];
    D.valOk[i] = c.cCodes[i][0] && !v.isNull();
    D.val[i] = v["Value"] | 0.0f;
    D.prev[i] = v["Previous"] | 0.0f; // Прошлый курс ЦБ — для стрелки {USD+}
  }
  // "2026-10-21T11:30:00+03:00" → "21.10.2026"
  const char *dt = doc["Date"] | "";
  if (strlen(dt) >= 10)
    snprintf(D.cDate, sizeof(D.cDate), "%.2s.%.2s.%.4s", dt + 8, dt + 5, dt);
  D.cHas = true;
  D.cMs = millis();
  unlockData();
  syslog.sendf("Currency: OK, date %s", D.cDate);
  return true;
}

/////////////////////////////////////////////////////////////////////////////
//                               Задача                                    //
/////////////////////////////////////////////////////////////////////////////
void Data_Task(void *pvParameters)
{
  // Своя копия настроек (в куче, чтобы не занимать стек задачи)
  Flip_Config_struct *cfg = new Flip_Config_struct;
  Flip_GetDataCfg(*cfg);
  uint32_t nextW = 0, nextC = 0; // millis() следующих запросов (0 — как только будет сеть)
  bool first = true;

  while (true)
  {
    uint32_t now = millis();
    EventBits_t cmd = xEventGroupGetBits(Commands_Event);

    // Настройки поменяли в вебе — перечитать и сразу запросить заново
    if (first || (cmd & C_Data_Cfg))
    {
      xEventGroupClearBits(Commands_Event, C_Data_Cfg);
      Flip_GetDataCfg(*cfg);
      lockData();
      D.wOn = cfg->wOn;
      D.cOn = cfg->cOn;
      for (int i = 0; i < CUR_MAX; i++)
        if (strcmp(D.codes[i], cfg->cCodes[i]))
        {
          strcpy(D.codes[i], cfg->cCodes[i]); // Валюту в ячейке сменили — старый курс не годится
          D.valOk[i] = false;
        }
      unlockData();
      if (!first)
        nextW = nextC = now;
      first = false;
    }
    if (cmd & C_Weather_Now)
    {
      xEventGroupClearBits(Commands_Event, C_Weather_Now);
      nextW = now;
    }
    if (cmd & C_Currency_Now)
    {
      xEventGroupClearBits(Commands_Event, C_Currency_Now);
      nextC = now;
    }

    // Интернет нужен: есть IP и это не режим собственной точки доступа
    bool net = (xEventGroupGetBits(Status_Event2) & S_Net_Up) && EthCfg.NETMode != 2;

    if (!cfg->wOn)
    {
      setErr(S_Er_Weather, false);
      D.wErr = false;
      D.fErr = false;
    }
    else if (net && (int32_t)(now - nextW) >= 0)
    {
      bool ok = fetchWeather(*cfg);
      // Прогноз — тем же ключом и координатами; если погода не пришла, нет смысла и в нём
      bool okF = ok && fetchForecast(*cfg);
      lockData();
      D.wErr = !ok;
      D.fErr = !okF;
      unlockData();
      // Индикатор «Погода» красный, если не пришло что-то одно (что именно — в syslog)
      setErr(S_Er_Weather, !okF);
      nextW = millis() + (okF ? WEATHER_PERIOD_MS : RETRY_MS);
    }

    if (!cfg->cOn)
    {
      setErr(S_Er_Currency, false);
      D.cErr = false;
    }
    else if (net && (int32_t)(millis() - nextC) >= 0)
    {
      bool ok = fetchCurrency(*cfg);
      lockData();
      D.cErr = !ok;
      unlockData();
      setErr(S_Er_Currency, !ok);
      nextC = millis() + (ok ? CURRENCY_PERIOD_MS : RETRY_MS);
    }

    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}
