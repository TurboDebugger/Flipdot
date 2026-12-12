/*
 * HTTP.cpp — веб-сервер (ESPAsyncWebServer) и WebSocket.
 * 
 * - Авторизация: пароль → случайный токен сессии в cookie "sid".
 *   checkAuth() проверяет его в каждом запросе; без входа доступна только /auth-page.
 * - WebSocket /ws: команды из веба (перезагрузка, время, настройки...) — onWebSocketEvent(),
 *   раз в секунду всем клиентам уходит статус — broadcastStatus().
 * - OTA-обновление прошивки и файловой системы через браузер.
 * - Статика веб-интерфейса из LittleFS (сжатые .gz файлы, см. gzip_web.py).
 * Все обработчики выполняются в задаче библиотеки async_tcp, а не в наших задачах.
 */
// HTTP.cpp
//
// ===================== Как устроен ESPAsyncWebServer (кратко) =====================
// Обычный (синхронный) веб-сервер Arduino работает так: в loop() вызывается
// server.handleClient(), и пока один запрос обрабатывается, всё остальное стоит.
// ESPAsyncWebServer устроен иначе: сетевой стек ESP32 (lwIP) и библиотека AsyncTCP
// крутятся в своей отдельной задаче FreeRTOS "async_tcp". Когда из сети приходят
// данные, библиотека сама разбирает HTTP-запрос и вызывает НАШ обработчик
// (функцию или лямбду, зарегистрированную через server.on(...)) — прямо в этой задаче.
//
// Отсюда главные правила для всего кода в этом файле:
//  1. Обработчик НЕ ДОЛЖЕН БЛОКИРОВАТЬ: никаких delay(), долгих циклов ожидания,
//     ожидания I2C, отправки почты и т.п. Пока он работает, сервер не обслуживает
//     ни одно другое соединение (и WebSocket тоже). Если обработчик зависнет надолго,
//     сработает watchdog задачи async_tcp и ESP32 перезагрузится.
//  2. Поэтому тяжёлые/медленные действия здесь не выполняются, а «заказываются»:
//     ставится бит команды в группе событий Commands_Event (C_Restart,
//     C_NewTime, C_Flip_Test...), а выполняет её другая задача (EngineTask,
//     DataTask и т.д.), когда до неё дойдёт очередь. См. main.h.
//  3. Жизненный цикл запроса: библиотека создаёт объект AsyncWebServerRequest,
//     вызывает обработчик(и), мы ОДИН раз вызываем request->send(...) — ответ уходит
//     в фоне (даже большой файл из LittleFS отправляется кусками, без участия нашего
//     кода), после чего библиотека сама удаляет объект запроса. Хранить указатель на
//     request после завершения запроса нельзя — он станет недействительным.
//  4. Для запросов с телом (POST) есть два дополнительных вида обработчиков:
//     - onBody   — «сырое» тело (у нас — JSON настроек табло, POST /FlipConfig);
//     - onUpload — файл из формы multipart/form-data (у нас OTA-обновление).
//     Оба вызываются МНОГО РАЗ, по одному куску данных (обычно ~1,4 КБ — размер
//     TCP-пакета), с параметрами index (смещение куска) и len (его длина). Только
//     после того как пришёл последний кусок, вызывается основной обработчик
//     (onRequest), который и отправляет ответ.
//  5. Чтобы передать результат из onBody/onUpload в onRequest, используется поле
//     request->_tempObject — «свободный указатель» внутри запроса. Библиотека сама
//     вызывает free() для него при удалении запроса, поэтому память под него
//     выделяется именно malloc() (см. setUploadStatus).
// ===================================================================================
#include "HTTP.h"
#include "LoadConfig.h"
#include "Flip.h"        // Табло: настройки экранов, предпросмотр, текущий кадр
#include <esp_random.h>  // esp_fill_random() — аппаратный генератор случайных чисел ESP32
#include <esp_mac.h>     // esp_efuse_mac_get_default() — заводской MAC (для поля id в /lion.json)
#include <AsyncUDP.h>    // UDP-ответ на поиск устройства приложением (порт 50505)
#include "Icon.h"        // Ярлык устройства /icon.png (PNG в прошивке)

// Глобальные объекты сервера. Создаются при старте программы (до setup()), но
// реально начинают работать только после server.begin() в HTTP_init().
AsyncWebServer server(80);  // Веб-сервер на порту 80 (обычный http://)
// WebSocket — постоянное двустороннее соединение браузера с устройством поверх HTTP.
// В отличие от обычных запросов («спросил — получил ответ — соединение закрыто»),
// оно остаётся открытым: устройство может само в любой момент прислать данные
// (статус раз в секунду), а страница — команды.
AsyncWebSocket ws("/ws");    // WebSocket по адресу ws://<IP>/ws — постоянная связь со страницей

// Флаг читают другие задачи (запись журнала, сохранение базы в LoadConfig.cpp),
// а ставит его обработчик OTA в задаче async_tcp. volatile — чтобы компилятор
// не «запомнил» старое значение в регистре и каждый раз читал его из памяти.
volatile bool fsUpdateInProgress = false; // Идёт OTA файловой системы — в LittleFS не пишем

// Пароли в /NetConfig.json не отдаются; вместо них эта «маска».
// Если при сохранении пришла маска — пароль не меняется.
// Зачем: настоящий пароль Wi-Fi не должен попадать в браузер (его можно
// подсмотреть в инструментах разработчика или в кэше). Страница показывает в поле
// звёздочки; если пользователь поле не трогал, при сохранении назад придут те же
// "********" — и прошивка поймёт, что старый пароль надо оставить (см. /NetConfig
// в onWebSocketEvent). Побочный эффект: пароль, состоящий ровно из восьми звёздочек,
// задать нельзя.
static const char *PASS_MASK = "********";

/////////////////////////////////////////////////////////////////////////////
//                         Сессии авторизации                              //
//  После верного пароля выдаётся случайный токен (cookie sid=...).        //
//  Токены хранятся в RTC-памяти (RTC_NOINIT, см. ниже): программная        //
//  перезагрузка их не стирает, а после отключения питания нужно войти     //
//  заново.                                                                 //
//  Все обращения — из задачи async_tcp, блокировки не нужны.              //
/////////////////////////////////////////////////////////////////////////////
//
// Как это работает целиком:
//  1. Пользователь вводит пароль на странице /auth-page, браузер шлёт POST /auth.
//  2. handleAuth() сравнивает пароль; если верно — newSession() создаёт случайный
//     токен, и он отправляется браузеру в заголовке Set-Cookie: sid=<токен>.
//  3. Дальше браузер САМ прикладывает эту cookie к каждому запросу на устройство
//     (заголовок "Cookie: sid=..."), в том числе к открытию WebSocket.
//  4. checkAuth() в каждом обработчике достаёт sid из заголовка и ищет его в
//     таблице sessions[]. Нашёлся — пользователь «вошёл».
//  5. /logout или смена пароля удаляют сессию(и) из таблицы — старая cookie
//     становится бесполезной.
// Сам пароль после входа по сети больше не передаётся — только токен.
// Внимание: соединение — обычный http (без шифрования), так что в общей сети
// токен и пароль при входе теоретически можно перехватить.
#define MAX_SESSIONS 4                       // Одновременно вошедших браузеров/устройств
#define SESSION_IDLE_MS (12UL * 3600 * 1000) // Сессия без активности живёт 12 часов
#define TOKEN_LEN 32                         // Длина токена в символах (16 байт в hex)

// Одна ячейка таблицы сессий (одна «вошедшая» вкладка/браузер)
struct Session
{
   char token[TOKEN_LEN + 1]; // Сам токен (32 hex-символа + завершающий ноль)
   uint32_t lastSeen;         // millis() последнего запроса с этим токеном
   bool used;                 // Занята ли ячейка
};
// RTC_NOINIT: память переживает программную перезагрузку (OTA, «Перезагрузить»,
// watchdog), поэтому после обновления не нужно входить заново.
// При включении питания содержимое случайное — его отсекает проверка sessionsMagic.
// RTC_NOINIT_ATTR кладёт переменную в RTC slow memory (небольшая память рядом с
// часами реального времени чипа) и говорит загрузчику НЕ обнулять её при старте.
// Обычные глобальные переменные при каждом старте обнуляются/инициализируются —
// эти нет. Поэтому инициализатор (= ...) у них писать бесполезно, всё делает
// sessionsInit().
// SESSIONS_MAGIC — «подпись»: произвольное число, которое мы сами записываем.
// Если после старта в sessionsMagic лежит именно оно — память осталась от прошлой
// работы прошивки и ей можно доверять; если нет — там мусор после подачи питания.
#define SESSIONS_MAGIC 0x5E55104B
RTC_NOINIT_ATTR static Session sessions[MAX_SESSIONS];
RTC_NOINIT_ATTR static uint32_t sessionsMagic;

// sessionsInit — подготовить таблицу сессий после старта прошивки.
// Вызывается один раз из HTTP_init() (до server.begin()).
// Если RTC-память «наша» (совпал SESSIONS_MAGIC и у всех занятых токенов на месте
// завершающий ноль) — сессии сохраняются, и пользователю не нужно заново входить
// после OTA или перезагрузки. Иначе все ячейки помечаются свободными.
// Параметров и возвращаемого значения нет.
static void sessionsInit()
{
   bool valid = (sessionsMagic == SESSIONS_MAGIC);
   // Дополнительная проверка целостности: строка токена обязана заканчиваться нулём.
   // Если нет — память испорчена, и strcmp() в findSession мог бы читать за её пределы.
   for (int i = 0; i < MAX_SESSIONS && valid; i++)
      if (sessions[i].used && sessions[i].token[TOKEN_LEN] != 0)
         valid = false;
   for (int i = 0; i < MAX_SESSIONS; i++)
   {
      if (!valid)
         sessions[i].used = false;
      sessions[i].lastSeen = millis(); // millis() после перезагрузки начинается с нуля
      // (старое lastSeen из прошлой «жизни» не имеет смысла, поэтому отсчёт 12 часов
      // для уцелевших сессий начинается заново с момента загрузки)
   }
   sessionsMagic = SESSIONS_MAGIC; // Теперь память заполнена нами — при следующем старте ей можно верить
}

// Защита от подбора пароля: после 5 ошибок подряд вход блокируется на 5 минут
// Счётчик общий для всех (не по IP-адресу): блокировка действует на любого, кто
// пытается войти, в том числе на хозяина. Уже вошедших пользователей она не касается.
// Эти переменные живут в обычной RAM — после перезагрузки счётчик обнуляется.
#define LOGIN_MAX_FAILS 5
#define LOGIN_LOCK_MS (5UL * 60 * 1000)
static uint8_t loginFails = 0;      // Неверных паролей подряд
static uint32_t loginLockUntil = 0; // millis(), до которого вход запрещён; 0 — блокировки нет

// Создать новую сессию после верного пароля и вернуть её токен.
// Если все 4 ячейки заняты, место освобождает самая давняя сессия.
// Вызывается только из handleAuth().
// Возвращает указатель на строку токена внутри таблицы sessions[] (не копию!) —
// её нужно сразу использовать (вставить в cookie), пока ячейку никто не перезаписал.
static const char *newSession()
{
   int slot = 0;
   for (int i = 0; i < MAX_SESSIONS; i++)
   {
      if (!sessions[i].used)
      {
         slot = i;
         break;
      }
      if (sessions[i].lastSeen < sessions[slot].lastSeen)
         slot = i; // Все заняты — вытесняем самую старую
      // (если цикл дошёл до конца без break, slot указывает на ячейку с самым
      // маленьким lastSeen, т.е. ту, которой дольше всех не пользовались; её владелец
      // при следующем запросе получит отказ и будет отправлен на страницу входа)
   }
   // 16 случайных байт от аппаратного генератора ESP32 → 32 hex-символа.
   // Угадать такой токен невозможно (в отличие от прежнего «auth=1»).
   uint8_t rnd[TOKEN_LEN / 2];
   esp_fill_random(rnd, sizeof(rnd));
   // Каждый байт превращаем в два hex-символа ("%02x": 0x0A → "0a").
   // sprintf пишет 2 символа + ноль; ноль затирается следующим байтом, а последний
   // ноль как раз попадает в token[TOKEN_LEN] — массив на 1 больше именно для него.
   for (int i = 0; i < TOKEN_LEN / 2; i++)
      sprintf(&sessions[slot].token[i * 2], "%02x", rnd[i]);
   sessions[slot].token[TOKEN_LEN] = 0;
   sessions[slot].lastSeen = millis();
   sessions[slot].used = true;
   return sessions[slot].token;
}

// Достать значение sid из заголовка Cookie.
// Браузер присылает все cookie одной строкой: "sid=abc...; другая=..."
// Параметры: request — текущий запрос; out — буфер не меньше TOKEN_LEN + 1 байт,
// куда будет скопирован токен.
// Возвращает true, если cookie sid найдена и её длина не меньше TOKEN_LEN
// (берутся ровно первые 32 символа). Вызывают checkAuth() и handleLogout().
static bool getSid(AsyncWebServerRequest *request, char *out)
{
   if (!request->hasHeader("Cookie"))
      return false;
   const String &cookie = request->getHeader("Cookie")->value();
   int pos = 0;
   while ((pos = cookie.indexOf("sid=", pos)) != -1)
   {
      // Имя cookie должно начинаться с начала строки или после "; "
      if (pos == 0 || cookie[pos - 1] == ' ' || cookie[pos - 1] == ';')
      {
         String v = cookie.substring(pos + 4, pos + 4 + TOKEN_LEN);
         if (v.length() == TOKEN_LEN)
         {
            strcpy(out, v.c_str());
            return true;
         }
      }
      pos += 4; // Не подошло (например, "xsid=...") — ищем следующее вхождение дальше
   }
   return false;
}

// Найти сессию по токену. Попутно удаляет сессии, которые не использовались 12 часов.
// Возвращает номер ячейки или -1, если такой сессии нет.
// Вызывают checkAuth() и handleLogout().
static int findSession(const char *sid)
{
   for (int i = 0; i < MAX_SESSIONS; i++)
   {
      if (!sessions[i].used)
         continue;
      // Разность беззнаковых чисел millis() - lastSeen считается правильно даже
      // после переполнения millis() (примерно раз в 49 суток) — стандартный приём.
      if (millis() - sessions[i].lastSeen > SESSION_IDLE_MS)
      {
         sessions[i].used = false; // Истекла
         continue;
      }
      if (strcmp(sessions[i].token, sid) == 0)
         return i;
   }
   return -1;
}

// Удалить все сессии: каждый, кто был вошедшим, при следующем запросе попадёт на
// страницу входа. Вызывается после смены пароля (команда /SetPassword).
static void clearAllSessions()
{
   for (int i = 0; i < MAX_SESSIONS; i++)
      sessions[i].used = false;
}

// Главная проверка «вошёл ли пользователь». Вызывается в каждом обработчике запроса.
// При успехе продлевает сессию (lastSeen = сейчас).
// Параметр: request — текущий HTTP-запрос (из него читается заголовок Cookie).
// Возвращает true — запрос от вошедшего пользователя, false — нет cookie,
// неизвестный или истёкший токен. Также используется фильтром WebSocket
// (ws.setFilter в HTTP_init) и обработчиками загрузки файлов.
bool checkAuth(AsyncWebServerRequest *request)
{
   char sid[TOKEN_LEN + 1];
   if (!getSid(request, sid))
      return false;
   int i = findSession(sid);
   if (i < 0)
      return false;
   sessions[i].lastSeen = millis();
   return true;
}

/////////////////////////////////////////////////////////////////////////////
//                Аварийная страница (файловая система недоступна)          //
//  Позволяет войти и залить образ файловой системы или прошивку,          //
//  не снимая устройство.                                                   //
/////////////////////////////////////////////////////////////////////////////
// Обычный веб-интерфейс (index.html, app.js, Auth.html...) хранится в LittleFS.
// Если файловая система не смонтировалась (флаг S_Er_LittleFS, ставится в main.cpp),
// этих файлов нет — без запасного варианта устройство стало бы недоступно из сети.
// Поэтому две минимальные страницы зашиты прямо в прошивку:
//   RECOVERY_LOGIN — форма входа (обычная HTML-форма, POST /auth, без JavaScript);
//   RECOVERY_PAGE  — две формы загрузки: образ ФС (/updateFilesystem) и прошивка
//                    (/updateFirmware). Обработчики те же, что и для обычного OTA.
// R"rawliteral(...)rawliteral" — «сырая» строка C++: внутри можно писать кавычки и
// переносы строк без экранирования. PROGMEM на ESP32 ничего не меняет (константы
// и так лежат во флеше), оставлен по привычке Arduino.
// Текст внутри этих строк — это то, что увидит браузер; комментарии туда не пишем.
static const char RECOVERY_LOGIN[] PROGMEM = R"rawliteral(<!DOCTYPE html><html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Вход: аварийный режим</title><link rel="icon" href="/icon.png"></head>
<body style="font-family:sans-serif;max-width:420px;margin:40px auto;padding:0 16px">
<h2>Аварийный режим</h2><p>Файловая система недоступна. Войдите, чтобы загрузить образ файловой системы.</p>
<form method="post" action="/auth"><input type="password" name="password" placeholder="Пароль" style="width:100%;padding:8px"><p><button>Войти</button></p></form></body></html>)rawliteral";

static const char RECOVERY_PAGE[] PROGMEM = R"rawliteral(<!DOCTYPE html><html lang="ru"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Аварийный режим</title><link rel="icon" href="/icon.png"></head>
<body style="font-family:sans-serif;max-width:520px;margin:40px auto;padding:0 16px">
<h2>Аварийный режим</h2><p>Файловая система не смонтирована: веб-интерфейс недоступен. Сама прошивка работает.</p>
<h3>Образ файловой системы (littlefs.bin)</h3><form method="post" action="/updateFilesystem" enctype="multipart/form-data"><input type="file" name="file"> <button>Загрузить</button></form>
<h3>Прошивка (firmware.bin)</h3><form method="post" action="/updateFirmware" enctype="multipart/form-data"><input type="file" name="file"> <button>Загрузить</button></form>
<p>После загрузки устройство перезагрузится.</p></body></html>)rawliteral";

// true — файловая система не смонтировалась (веб работает в аварийном режиме)
// Читает бит S_Er_LittleFS из группы событий Status_Event (ставится при старте
// в main.cpp, если LittleFS.begin() не удался). Чтение группы событий FreeRTOS
// безопасно из любой задачи. Вызывается во многих обработчиках перед работой с ФС.
static bool fsBroken()
{
   return xEventGroupGetBits(Status_Event) & S_Er_LittleFS;
}

/////////////////////////////////////////////////////////////////////////////
//              Результат загрузки файла (OTA) внутри запроса               //
/////////////////////////////////////////////////////////////////////////////
// Результат загрузки хранится в самом запросе: у каждого запроса есть поле _tempObject,
// библиотека сама освобождает его, когда запрос завершён. Коды (как HTTP-коды ответа):
//   0 — данных не было / отказ, 100 — идёт загрузка, 200 — успех, 500 — ошибка.
// Использует OTA (handleOTAUpdate). Пригодится и для своих загрузок файлов в проекте.
// Почему не обычная static-переменная: запросов может быть несколько одновременно
// (две вкладки), и у каждого должен быть свой результат.
// Параметры: request — запрос, к которому привязан результат; code — код статуса.
static void setUploadStatus(AsyncWebServerRequest *request, int code)
{
   if (!request->_tempObject)
      request->_tempObject = malloc(sizeof(int));
   if (request->_tempObject)
      *(int *)request->_tempObject = code;
   // (если malloc не удался — код просто не сохранится, и обработчик увидит 0)
}
// Прочитать код, сохранённый setUploadStatus(). 0 — ничего не сохранялось
// (например, тело запроса вообще не приходило).
static int getUploadStatus(AsyncWebServerRequest *request)
{
   return request->_tempObject ? *(int *)request->_tempObject : 0;
}

/////////////////////////////////////////////////////////////////////////////
//                             WebSocket                                    //
/////////////////////////////////////////////////////////////////////////////
// Отправить странице сообщение об ошибке. Веб покажет его красной плашкой.
// Формат: {"status":"error","message":"<msg>"}. Сообщение уходит только этому
// клиенту (client->text), а не всем открытым страницам.
// JSON собирается через ArduinoJson, а не склейкой строк, — так кавычки и
// русские буквы в msg будут правильно экранированы.
static void wsError(AsyncWebSocketClient *client, const char *msg)
{
   JsonDocument d;
   d["status"] = "error";
   d["message"] = msg;
   String s;
   serializeJson(d, s);
   client->text(s);
}

// Все события WebSocket: подключение, отключение, сообщение от страницы.
// Страница присылает JSON вида {"command":"/Reboot","data":{...}},
// в ответ отправляется {"status":"ok","command":"Reboot"} или {"status":"error",...}.
// Сюда попадают только вошедшие пользователи (см. ws.setFilter в HTTP_init).
//
// Параметры (их передаёт библиотека): server — объект ws; client — конкретное
// соединение (одна открытая вкладка браузера); type — что произошло;
// arg — для WS_EVT_DATA указатель на AwsFrameInfo (сведения о фрейме);
// data/len — пришедшие байты. Регистрируется в HTTP_init через ws.onEvent().
// Выполняется в задаче async_tcp — поэтому команды не выполняются здесь, а
// передаются другим задачам битами Commands_Event.
//
// Протокол «страница → устройство» (поле "command", необязательное "data"):
//   /Reboot      — перезагрузка (C_Restart, EngineTask перезагрузит через 2 с).
//   /BTS         — установить время часов. data: FullYear, Month (1..12), Date,
//                  Hours, Minutes, Seconds, Day (день недели как getDay() в JS:
//                  0 = воскресенье). Ответ ok "BTS" или error «Неверное время».
//   /SetPassword — data.old (текущий пароль), data.password (новый, от 8 символов).
//                  После смены все сессии сбрасываются.
//   /OtherConfig — data: ntp_on, timezone. Ответ ok "OtherConfig".
//   /TestSyslog  — отправить тестовое сообщение syslog (если syslog включён).
//   /NetConfig   — сетевые настройки (поля как в GET /NetConfig.json).
//   Табло:
//   /FlipRun, /FlipStop — «Пуск» / «Стоп» (табло застывает на текущей картинке);
//   /FlipTest    — тест: все точки на 1 с, потом гасим;
//   /FlipRefresh — перещёлкнуть все точки заново (против залипших);
//   /FlipPreview — data.text: показать текст на табло на 2 минуты;
//   /FlipRender  — data.text, data.id: нарисовать текст в кадр и вернуть его
//                  странице (табло не трогает) — предпросмотр в браузере.
//                  Ответ {"render":"<120 hex-символов>","id":<id>};
//   /WeatherNow, /CurrencyNow — запросить погоду / курсы сейчас.
//   ping         — ответ {"status":"pong"} (проверка связи; текущий app.js его не шлёт).
// Протокол «устройство → страница»:
//   {"status":"ok","command":"<Имя>"}      — команда принята (app.js показывает
//                                            подсказку по таблице ACK);
//   {"status":"error","message":"..."}     — ошибка (красная плашка);
//   статус раз в секунду (см. broadcastStatus).
// Важно: «ok» означает «команда принята», а не «уже выполнена» — реальное
// действие выполнит другая задача чуть позже.
// Если у команды нет поля data или оно неполное, ответа может не быть совсем
// (например, /BTS без data молча игнорируется).
void onWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client,
                      AwsEventType type, void *arg, uint8_t *data, size_t len)
{
   if (type == WS_EVT_CONNECT)
   {
      // Новая вкладка подключилась. Сразу рассылаем статус, чтобы страница
      // не ждала до секунды, пока придёт очередной плановый статус.
      syslog.sendf("WebSocket client #%u connected from %s",
                   client->id(), client->remoteIP().toString().c_str());
      broadcastStatus();
   }
   else if (type == WS_EVT_DISCONNECT)
   {
      WsDisc = WsDisc + 1;
      syslog.sendf("WebSocket client #%u disconnected", client->id());
   }
   else if (type == WS_EVT_DATA)
   {
      AwsFrameInfo *info = (AwsFrameInfo *)arg;
      // Обрабатываем только сообщение, пришедшее целиком одним куском (наши команды короткие)
      // final — это последний фрейм сообщения; index == 0 и info->len == len — в этом
      // вызове пришли все байты фрейма с самого начала. Длинные сообщения, которые
      // библиотека отдаёт частями, просто игнорируются.
      if (info->final && info->index == 0 && info->len == len)
      {
         // JsonDocument (ArduinoJson 7) сам выделяет память в куче по мере надобности
         // и освобождает её при выходе из блока.
         JsonDocument doc;
         // Неправильный JSON молча игнорируется (ответа не будет)
         if (deserializeJson(doc, data, len) == DeserializationError::Ok)
         {
            // Нет поля "command" — получится строка "null", она уйдёт в ветку
            // «Unknown command»
            String command = doc["command"].as<String>();

            if (command == "/Reboot")
            {
               // Сначала ответ, потом команда: EngineTask ждёт 2 секунды перед
               // ESP.restart(), так что ответ успевает дойти до браузера
               client->text("{\"status\":\"ok\", \"command\":\"Reboot\"}");
               xEventGroupSetBits(Commands_Event, C_Restart);
               syslog.send("Command: Reboot from WebSocket");
            }
            else if (command == "/BTS")
            {
               if (!doc["data"].isNull())
               {
                  JsonObject d = doc["data"];
                  // «| 0» — значение по умолчанию, если поля нет. Затем проверяем диапазоны,
                  // чтобы в часы не записалось что-то вроде 45-го числа
                  int y = d["FullYear"] | 0, mo = d["Month"] | 0, dt = d["Date"] | 0;
                  int h = d["Hours"] | -1, mi = d["Minutes"] | -1, se = d["Seconds"] | -1;
                  if (y < 2024 || y > 2099 || mo < 1 || mo > 12 || dt < 1 || dt > 31 ||
                      h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 59)
                  {
                     wsError(client, "Неверное время");
                     return;
                  }
                  // Записывать в DS3231 здесь нельзя: I2C работает только из
                  // EngineTask. Кладём время в общую переменную DSNewTime (I2C.cpp)
                  // и ставим команду C_NewTime — EngineTask запишет его в часы.
                  DSNewTime.hour = h;
                  DSNewTime.minute = mi;
                  DSNewTime.second = se;
                  DSNewTime.date = dt;
                  DSNewTime.month = mo;
                  DSNewTime.year = y;
                  // День недели: в JS воскресенье = 0, а часы ждут 1..7 (пн=1, вс=7)
                  int wd = d["Day"] | 1;
                  DSNewTime.day = wd == 0 ? 7 : wd;
                  xEventGroupSetBits(Commands_Event, C_NewTime);
                  client->text("{\"status\":\"ok\", \"command\":\"BTS\"}");
                  syslog.send("Command: BTS from WebSocket");
               }
            }
            else if (command == "/SetPassword")
            {
               if (!doc["data"].isNull())
               {
                  // Требуем старый пароль: если кто-то воспользуется чужим открытым
                  // браузером, он не сможет сменить пароль, не зная текущего.
                  String oldPass = doc["data"]["old"].as<String>();
                  String newPass = doc["data"]["password"].as<String>();
                  if (oldPass != DevCfg.AdminPass)
                     wsError(client, "Неверный текущий пароль");
                  else if (newPass.length() < 8)
                     wsError(client, "Новый пароль — не короче 8 символов");
                  else
                  {
                     DevCfg.AdminPass = newPass;
                     saveDeviceToNVS();
                     clearAllSessions(); // Все входы (в т.ч. чужие) нужно повторить с новым паролем
                     // app.js, получив этот ответ, через 2 с откроет /auth-page
                     client->text("{\"status\":\"ok\", \"command\":\"SetPassword\"}");
                     syslog.send("Password changed from WebSocket");
                  }
               }
            }
            else if (command == "/OtherConfig")
            {
               if (!doc["data"].isNull())
               {
                  JsonObject d = doc["data"];
                  // Значения после «|» — что записать, если поля в JSON нет
                  // (timezone по умолчанию 3, т.е. UTC+3)
                  DevCfg.NTP_On = d["ntp_on"] | 0;
                  DevCfg.TimeZone = d["timezone"] | 3;
                  saveDeviceToNVS();
                  NTP_Apply(); // Часовой пояс и NTP применяются сразу, без перезагрузки
                  client->text("{\"status\":\"ok\", \"command\":\"OtherConfig\"}");
               }
            }
            else if (command == "/TestSyslog")
            {
               if (EthCfg.NETMode == 2)
                  client->text("{\"status\":\"error\", \"message\":\"в режиме точки доступа Syslog не работает\"}");
               else if (EthCfg.Syslog_On)
               {
                  // Отправка syslog — один короткий UDP-пакет, её можно сделать прямо здесь
                  syslog.test();
                  client->text("{\"status\":\"ok\", \"command\":\"TestSyslog\"}");
               }
               else
                  client->text("{\"status\":\"error\", \"message\":\"Syslog is disabled\"}");
            }
            else if (command == "/NetConfig")
            {
               if (!doc["data"].isNull())
               {
                  JsonObject d = doc["data"];
                  // Пароль из формы: если пришла маска ******** (пользователь не трогал поле) —
                  // оставляем сохранённый пароль, иначе берём новый
                  // secret — маленькая локальная функция (лямбда): v — поле из JSON,
                  // old — текущий сохранённый пароль; возвращает пароль для сохранения.
                  // Пустая строка — это «пароль удалён» (не маска), она сохраняется.
                  auto secret = [](JsonVariant v, const String &old)
                  {
                     String s = v.as<String>();
                     return s == PASS_MASK ? old : s;
                  };
                  // Что начнёт действовать только после перезагрузки: адрес, маска, шлюз,
                  // DHCP, Wi-Fi и точка доступа (сеть запускается один раз при старте).
                  // Остальное действует сразу: DNS (applyDNS раз в секунду), Syslog.
                  // Запоминаем старые значения, чтобы сказать вебу, нужна ли перезагрузка.
                  // Исключение — возврат с «DNS вручную» на «DNS от DHCP»: серверы
                  // роутера вернутся только при новом получении адреса, т.е. после перезагрузки.
                  bool wasManualDns = EthCfg.DNS_Manual && EthCfg.DHCP_On;
                  String oldNet = String(EthCfg.DHCP_On) + EthCfg.IP.toString() + EthCfg.SN.toString() +
                                  EthCfg.GW.toString() + "|" + EthCfg.SSID + "|" + EthCfg.Password + "|" +
                                  EthCfg.AP_SSID + "|" + EthCfg.AP_Password;
                  // fromString() разбирает строку вида "192.168.1.10" в IPAddress.
                  EthCfg.DHCP_On = d["Net_DHCP_On"] | 1;
                  EthCfg.IP.fromString(d["Net_IP"].as<String>());
                  EthCfg.SN.fromString(d["Net_SN"].as<String>());
                  EthCfg.GW.fromString(d["Net_GW"].as<String>());
                  EthCfg.DNS.fromString(d["Net_DNS"].as<String>());
                  // Запасной DNS необязателен: пустое поле = 0.0.0.0 (нет запасного)
                  if (!EthCfg.DNS2.fromString(d["Net_DNS2"].as<String>()))
                     EthCfg.DNS2 = IPAddress(0, 0, 0, 0);
                  EthCfg.DNS_Manual = d["Net_DNS_Mode"] | 0; // Применится сам в течение секунды (applyDNS)
                  EthCfg.SSID = d["WiFi_SSID"].as<String>();
                  EthCfg.Password = secret(d["WiFi_Password"], EthCfg.Password);
                  EthCfg.AP_SSID = d["WiFi_AP_SSID"].as<String>();
                  EthCfg.AP_Password = secret(d["WiFi_AP_Password"], EthCfg.AP_Password);
                  EthCfg.Syslog_On = d["Syslog_On"] | 0;
                  EthCfg.Syslog_IP.fromString(d["Syslog_Server"].as<String>());
                  EthCfg.Syslog_Port = d["Syslog_Port"] | 514;

                  String newNet = String(EthCfg.DHCP_On) + EthCfg.IP.toString() + EthCfg.SN.toString() +
                                  EthCfg.GW.toString() + "|" + EthCfg.SSID + "|" + EthCfg.Password + "|" +
                                  EthCfg.AP_SSID + "|" + EthCfg.AP_Password;
                  bool reboot = (newNet != oldNet) || (wasManualDns && !EthCfg.DNS_Manual && EthCfg.DHCP_On);

                  if (!saveNetworkToNVS())
                  {
                     wsError(client, "Не удалось записать настройки сети в память (NVS)");
                     return;
                  }
                  // reboot: 1 — веб покажет «перезагрузите устройство», 0 — всё уже действует
                  client->text(reboot ? "{\"status\":\"ok\", \"command\":\"NetConfig\", \"reboot\":1}"
                                      : "{\"status\":\"ok\", \"command\":\"NetConfig\", \"reboot\":0}");
                  syslog.send("Network config saved from WebSocket");
               }
            }
            // ===== Команды проекта: табло =====
            // Всё выполняет EngineTask / DataTask по битам Commands_Event — здесь только «заказ».
            else if (command == "/FlipRun" || command == "/FlipStop" || command == "/FlipTest" ||
                     command == "/FlipRefresh" || command == "/WeatherNow" || command == "/CurrencyNow")
            {
               EventBits_t bit = command == "/FlipRun"      ? C_Flip_Run
                               : command == "/FlipStop"     ? C_Flip_Stop
                               : command == "/FlipTest"     ? C_Flip_Test
                               : command == "/FlipRefresh"  ? C_Flip_Refresh
                               : command == "/WeatherNow"   ? C_Weather_Now
                                                            : C_Currency_Now;
               xEventGroupSetBits(Commands_Event, bit);
               // Имя команды без «/» — для подсказки в вебе (таблица ACK в app.js)
               client->text(String("{\"status\":\"ok\", \"command\":\"") + command.substring(1) + "\"}");
            }
            else if (command == "/FlipPreview")
            {
               Flip_SetPreview(doc["data"]["text"] | "");
               client->text("{\"status\":\"ok\", \"command\":\"FlipPreview\"}");
            }
            else if (command == "/FlipRender")
            {
               // Рисование — доли миллисекунды, железо не трогается: можно прямо здесь
               uint8_t frame[FLIP_COLS];
               Flip_Render(doc["data"]["text"] | "", frame);
               char hex[FLIP_COLS * 2 + 1];
               for (int i = 0; i < FLIP_COLS; i++)
                  sprintf(&hex[i * 2], "%02x", frame[i]);
               JsonDocument r;
               r["render"] = hex;
               r["id"] = doc["data"]["id"] | 0;
               String out;
               serializeJson(r, out);
               client->text(out);
            }

            // Обратите внимание: "ping" без косой черты, в отличие от остальных команд
            else if (command == "ping")
               client->text("{\"status\":\"pong\"}");
            else
               client->text("{\"status\":\"error\", \"message\":\"Unknown command\"}");
         }
      }
   }
}

/////////////////////////////////////////////////////////////////////////////
//                 Задача StatusTask: статус раз в секунду                 //
/////////////////////////////////////////////////////////////////////////////
// Диагностика связи веба (показывается на вкладке «Сеть»):
//   WsDisc       — сколько раз отключались вкладки (закрыли, обновили или обрыв);
//   StatusGapMax — самая долгая пауза между двумя рассылками статуса, мс.
//                  Около 1000 — норма; больше 6000 — страница видела «нет связи».
volatile uint32_t WsDisc = 0;
volatile uint32_t StatusGapMax = 0;

// Раньше статус рассылала EthernetTask в своём секундном цикле. Но в той же
// задаче идут ping (до ~1 с), syslog, NTP — и статус иногда запаздывал.
// Теперь у статуса своя задача: ничего, кроме рассылки, она не делает.
// vTaskDelayUntil держит ровный шаг 1 с (не «1 с + время работы»).
// В watchdog задача не добавлена: она ничем не управляет, и зависание
// веба не повод перезагружать табло.
void Status_Task(void *pvParameters)
{
   TickType_t wake = xTaskGetTickCount();
   uint32_t last = millis();
   while (true)
   {
      vTaskDelayUntil(&wake, pdMS_TO_TICKS(1000));
      uint32_t now = millis();
      if (now - last > StatusGapMax && now > 30000) // Первые 30 с после старта не считаем
         StatusGapMax = now - last;
      last = now;
      broadcastStatus();
   }
}

/////////////////////////////////////////////////////////////////////////////
//                      Отправка статуса всем клиентам                     //
/////////////////////////////////////////////////////////////////////////////
// Раз в секунду (из StatusTask): состояние устройства во все открытые страницы.
// По этим данным веб рисует индикаторы, время, температуру и т.п.
// Вызывают: Status_Task (ниже) раз в секунду, а также onWebSocketEvent —
// при подключении новой вкладки.
// app.js узнаёт статус по наличию поля "Time"; если статус не приходит 6 секунд,
// страница показывает «Нет связи с устройством».
// Поля сообщения:
//   Er_I2C, Er_GW, Er_DNS, Er_NTP, Er_Bat, Er_Weather, Er_Cur —
//       0/1, флаги ошибок из Status_Event (значение каждого бита — см. main.h):
//       I2C-модули, шлюз, DNS (интернет), NTP, батарейка часов, погода, курсы;
//   Time "ЧЧ:ММ:СС", Data "ДД.ММ.ГГГГ" —
//       время часов DS3231 (переменная DS, обновляется раз в секунду в I2C.cpp);
//   Табло: Frame — что сейчас на табло (60 колонок по 2 hex-символа, бит 0 — верх);
//       FMode — режим (FlipModeEnum в Flip.h), FScreen — номер экрана (-1 — нет),
//       FTrig — положение галетника P0..P7 (-1 — нет); Run, Night (вне режима работы), Trig, Led — 0/1;
//   Погода: W_On, W_Ok (данные свежие), W_Temp, W_Hum, W_Feels, W_Wind, W_Press, W_Id, W_City, W_Time;
//   Курсы: C_On, C_Date, Cur — список [{"c":"USD","v":92.45,"p":92.10}];
//   Signal — уровень WiFi в dBm (-100, если устройство не подключено к WiFi как
//       клиент, например работает по Ethernet или точкой доступа);
//   Uptime — секунд с момента загрузки; Heap / HeapMin — свободная куча сейчас и
//       минимум с момента загрузки (для диагностики утечек памяти).
void broadcastStatus()
{
   // Закрытые соединения иначе копятся в памяти
   // cleanupClients() удаляет из списка отключившихся клиентов (и закрывает самые
   // старые, если их больше лимита библиотеки)
   ws.cleanupClients();
   // Никто не смотрит — не тратим время и память на сборку JSON
   if (ws.count() == 0)
      return;

   JsonDocument doc;
   // Все биты состояния читаются одним вызовом — получается согласованный «снимок»
   EventBits_t status = xEventGroupGetBits(Status_Event);

   doc["Er_I2C"] = (status & S_Er_I2C) ? 1 : 0;
   doc["Er_GW"] = (status & S_Er_GW) ? 1 : 0;
   doc["Er_DNS"] = (status & S_Er_DNS) ? 1 : 0;
   doc["Er_NTP"] = (status & S_Er_NTP) ? 1 : 0;
   // Батарейка часов DS3231: 1 = часы теряли ход, время было потеряно (флаг OSF)
   doc["Er_Bat"] = (status & S_Er_RTC_Bat) ? 1 : 0;
   doc["Time"] = formatTime(DS);
   doc["Data"] = formatDate(DS);
   doc["Signal"] = (WiFi.status() == WL_CONNECTED) ? WiFi.RSSI() : -100;
   doc["WDrops"] = WiFiDrops;   // Обрывы связи с роутером с момента включения
   doc["WReason"] = WiFiReason; // Причина последнего обрыва (код драйвера)
   doc["WsDisc"] = WsDisc;      // Сколько раз отключались вкладки веба (с момента включения)
   doc["StGap"] = StatusGapMax; // Самая долгая пауза между статусами, мс
   doc["Uptime"] = millis() / 1000;
   doc["Heap"] = ESP.getFreeHeap();
   doc["HeapMin"] = ESP.getMinFreeHeap();
   // Сеть для шапки веба: режим (0 — Ethernet, 1 — Wi-Fi, 2 — своя точка доступа) и адрес
   doc["Net"] = EthCfg.NETMode;
   doc["IP"] = EthCfg.NETMode == 2 ? String("192.168.4.1") : EthCfg.IP.toString();
   // ===== Поля статуса проекта: табло, погода, курсы =====
   doc["Er_Weather"] = (status & S_Er_Weather) ? 1 : 0;
   doc["Er_Cur"] = (status & S_Er_Currency) ? 1 : 0;
   doc["Run"] = (status & S_Flip_Run) ? 1 : 0;
   doc["Night"] = (status & S_Flip_Night) ? 1 : 0;
   doc["Trig"] = (status & S_Flip_Trig) ? 1 : 0;
   doc["Led"] = (status & S_Flip_Led) ? 1 : 0;

   char hex[FLIP_COLS * 2 + 1];
   for (int i = 0; i < FLIP_COLS; i++)
      sprintf(&hex[i * 2], "%02x", FlipShown[i]);
   doc["Frame"] = hex; // hex — локальный массив: ArduinoJson копирует его (не литерал)
   doc["FMode"] = FlipMode;
   doc["FScreen"] = FlipScreenIdx == FLIP_NO_SCREEN ? -1 : FlipScreenIdx;
   doc["FTrig"] = FlipTrigPos == FLIP_NO_SCREEN ? -1 : FlipTrigPos;

   WeatherSnap w;
   Weather_Get(w);
   bool wFresh = w.wHas && millis() - w.wMs < DATA_FRESH_MS;
   doc["W_On"] = w.wOn ? 1 : 0;
   doc["W_Ok"] = wFresh ? 1 : 0;
   if (w.wHas)
   {
      doc["W_Temp"] = (int)lroundf(w.temp);
      doc["W_Hum"] = w.hum;
      doc["W_Feels"] = (int)lroundf(w.feels);
      doc["W_Wind"] = (int)lroundf(w.wind);
      doc["W_Press"] = w.press;
      doc["W_Id"] = w.id;
      doc["W_City"] = String(w.city);
      doc["W_Time"] = String(w.wTime);
   }
   // Прогноз на сегодня (W_D0) и завтра (W_D1): {mn, mx, pop, wd, id}.
   // «Сегодня» — по часам устройства, как и токены {MIN}/{MIN2} на табло.
   DateTime now = DS;
   if (w.fHas && millis() - w.fMs < DATA_FRESH_MS && now.year >= 2020)
   {
      uint32_t today = Weather_DayNum(now.year, now.month, now.date);
      for (int k = 0; k < 2; k++)
      {
         DaySum ds;
         if (!Weather_Day(w, today + k, k == 0, ds))
            continue;
         JsonObject o = doc[k ? "W_D1" : "W_D0"].to<JsonObject>();
         o["mn"] = ds.tmin;
         o["mx"] = ds.tmax;
         o["pop"] = ds.pop;
         o["wd"] = ds.wind;
         o["id"] = ds.id;
      }
   }
   doc["C_On"] = w.cOn ? 1 : 0;
   doc["C_Date"] = String(w.cDate);
   JsonArray cur = doc["Cur"].to<JsonArray>();
   for (int i = 0; i < CUR_MAX; i++)
      if (w.cHas && w.valOk[i])
      {
         JsonObject o = cur.add<JsonObject>();
         o["c"] = String(w.codes[i]);
         o["v"] = serialized(String(w.val[i], 2));
         o["p"] = serialized(String(w.prev[i], 2));
      }

   String response;
   serializeJson(doc, response);
   ws.textAll(response); // Одно и то же сообщение — всем подключённым вкладкам
}

/////////////////////////////////////////////////////////////////////////////
//                      Инициализация HTTP сервера                        //
/////////////////////////////////////////////////////////////////////////////
// HTTP_init — настроить и запустить веб-сервер. Вызывается один раз из
// Ethernet_Task (Ethernet.cpp) при её старте, не дожидаясь получения IP-адреса:
// сервер начнёт отвечать, как только сеть поднимется.
// Здесь только РЕГИСТРИРУЮТСЯ обработчики (server.on: адрес + метод + функция);
// сами функции будут вызываться позже библиотекой, при приходе запросов.
// Порядок поиска обработчика: библиотека перебирает зарегистрированные адреса;
// если ни один не подошёл — вызывается onNotFound (у нас — отдача статики).
// Почти все обработчики начинаются с checkAuth(): без входа данные не отдаются.
void HTTP_init()
{
   sessionsInit();     // Восстановить/очистить таблицу сессий из RTC-памяти
   setupAuth(server);  // /auth-page, /auth, /logout — доступны без входа
   setupDiscovery(server); // /lion.json, /icon.png и UDP-поиск — тоже без входа

   ws.onEvent(onWebSocketEvent);
   // WebSocket — только для вошедших: без этого любой в сети мог управлять устройством
   // Фильтр вызывается при попытке открыть WebSocket: false — соединение не устанавливается
   ws.setFilter([](AsyncWebServerRequest *request)
                { return checkAuth(request); });
   server.addHandler(&ws); // Подключить WebSocket к серверу (адрес /ws)

   // GET запрос для NetConfig.json
   // Отдаёт сетевые настройки для заполнения формы на странице.
   // Это не файл в LittleFS: JSON собирается «на лету» из структуры EthCfg
   // (загружена из NVS). Пароли заменяются маской (PASS_MASK).
   // Сохранение формы идёт обратно не через HTTP, а WebSocket-командой /NetConfig.
   server.on("/NetConfig.json", HTTP_GET, [](AsyncWebServerRequest *request)
             {
      if (!checkAuth(request))
      {
         request->send(401);
         return;
      }

      // Вместо пароля отдаём маску: пустой пароль → пусто, любой другой → ********
      auto mask = [](const String &s) { return s.isEmpty() ? String("") : String(PASS_MASK); };

      JsonDocument doc;
      doc["Net_DHCP_On"] = EthCfg.DHCP_On;
      doc["Net_IP"] = EthCfg.IP.toString();
      doc["Net_SN"] = EthCfg.SN.toString();
      doc["Net_GW"] = EthCfg.GW.toString();
      // DNS от роутера — показываем те, что сейчас выдал роутер (поле в вебе серое);
      // DNS вручную — сохранённые настройки. Пустой запасной DNS — пустое поле.
      bool dnsAuto = EthCfg.DHCP_On && !EthCfg.DNS_Manual;
      IPAddress d1 = dnsAuto ? NetDNS1 : EthCfg.DNS;
      IPAddress d2 = dnsAuto ? NetDNS2 : EthCfg.DNS2;
      doc["Net_DNS_Mode"] = EthCfg.DNS_Manual;
      doc["Net_DNS"] = d1 == IPAddress(0, 0, 0, 0) ? String("") : d1.toString();
      doc["Net_DNS2"] = d2 == IPAddress(0, 0, 0, 0) ? String("") : d2.toString();
      doc["WiFi_SSID"] = EthCfg.SSID;
      doc["WiFi_Password"] = mask(EthCfg.Password);
      doc["WiFi_AP_SSID"] = EthCfg.AP_SSID;
      doc["WiFi_AP_Password"] = mask(EthCfg.AP_Password);
      doc["Syslog_On"] = EthCfg.Syslog_On;
      doc["Syslog_Server"] = EthCfg.Syslog_IP.toString();
      doc["Syslog_Port"] = EthCfg.Syslog_Port;

      String response;
      serializeJson(doc, response);
      request->send(200, "application/json", response); });

   // GET запрос для DeviceConfig.json
   // Настройки устройства и служебная информация для вкладки «Настройки»:
   //   NTP_On, TimeZone — текущие настройки (меняются /OtherConfig);
   //   Firmware — версия прошивки; ResetReason — причина последней перезагрузки;
   //   DefaultPass — 1, если пароль всё ещё заводской (веб сейчас не предупреждает, поле оставлено);
      // app.js также использует этот запрос, чтобы проверить, не истёк ли вход
   // (при ответе 401 он переходит на страницу входа).
   server.on("/DeviceConfig.json", HTTP_GET, [](AsyncWebServerRequest *request)
             {
      if (!checkAuth(request))
      {
         request->send(401);
         return;
      }

      JsonDocument doc;
      doc["NTP_On"] = DevCfg.NTP_On;
      doc["TimeZone"] = DevCfg.TimeZone;
      doc["Firmware"] = FIRMWARE_VERSION;
      doc["ResetReason"] = resetReasonStr();
      doc["DefaultPass"] = (DevCfg.AdminPass == DEFAULT_ADMIN_PASS) ? 1 : 0;

      String response;
      serializeJson(doc, response);
      request->send(200, "application/json", response); });

   // Настройки табло (экраны, галетник, ночь, подсветка, погода, курсы).
   // Формат — см. toJson() в Flip.cpp. Ключ OpenWeather отдаётся маской.
   server.on("/FlipConfig.json", HTTP_GET, [](AsyncWebServerRequest *request)
             {
      if (!checkAuth(request))
      {
         request->send(401);
         return;
      }
      String response;
      Flip_ToJson(response, true);
      request->send(200, "application/json", response); });

   // Сохранение настроек табло: POST /FlipConfig, тело — JSON целиком.
   // Через WebSocket не отправляем: 8 экранов по 150 байт — это несколько КБ,
   // а обработчик WebSocket (выше) принимает только сообщения одним куском.
   // Тело приходит кусками в onBody (последний аргумент), складываем их в
   // _tempObject; когда пришло всё — основной обработчик разбирает JSON.
   server.on("/FlipConfig", HTTP_POST, [](AsyncWebServerRequest *request)
             {
      if (!checkAuth(request))
      {
         request->send(401);
         return;
      }
      if (!request->_tempObject)
      {
         request->send(400, "application/json", "{\"status\":\"error\",\"message\":\"Пустой запрос или больше 8 КБ\"}");
         return;
      }
      const char *body = (const char *)request->_tempObject;
      String err;
      if (Flip_ApplyJson(body, strlen(body), err))
         request->send(200, "application/json", "{\"status\":\"ok\",\"command\":\"FlipConfig\"}");
      else
      {
         JsonDocument d;
         d["status"] = "error";
         d["message"] = err;
         String out;
         serializeJson(d, out);
         request->send(400, "application/json", out);
      } },
             nullptr,
             [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t index, size_t total)
             {
      // Без входа и слишком большое тело — не копим (ответит основной обработчик)
      if (total > 8192 || !checkAuth(request))
         return;
      if (index == 0 && !request->_tempObject)
         request->_tempObject = calloc(total + 1, 1); // +1 — завершающий ноль; calloc сразу обнуляет
      if (request->_tempObject && index + len <= total)
         memcpy((uint8_t *)request->_tempObject + index, data, len); });

   // GET запрос для сканирования WiFi.
   // Поиск сетей идёт в фоне несколько секунд: первый запрос запускает его
   // (ответ "scanning"), веб повторяет запрос, пока не придёт список сетей.
   server.on("/GetSSID.json", HTTP_GET, [](AsyncWebServerRequest *request)
             {
   if (!checkAuth(request))
   {
      request->send(401);
      return;
   }

   // static внутри лямбды — переменная одна на всё время работы программы
   // (не создаётся заново при каждом запросе): помнит, когда начали поиск
   static unsigned long scanStartTime = 0;
   // scanComplete(): -2 — поиск не запускался (или результат уже удалён),
   // -1 — поиск идёт, 0 и больше — поиск закончен, столько сетей найдено
   int n = WiFi.scanComplete();

   if (n == -2)
   {
      WiFi.scanNetworks(true); // true — асинхронно: функция сразу возвращается, поиск идёт в фоне
      scanStartTime = millis();
      request->send(200, "application/json", "{\"status\":\"scanning\"}");
      return;
   }
   else if (n == -1)
   {
      // Поиск идёт дольше 10 с — что-то не так: сбрасываем и сообщаем "timeout"
      if (millis() - scanStartTime > 10000)
      {
         WiFi.scanDelete();
         scanStartTime = 0;
         request->send(200, "application/json", "{\"status\":\"timeout\"}");
         return;
      }
      request->send(200, "application/json", "{\"status\":\"scanning\"}");
      return;
   }
   else if (n == 0)
   {
      WiFi.scanDelete();
      scanStartTime = 0;
      request->send(200, "application/json", "{}");
      return;
   }
   else if (n > 0)
   {
      // Ответ вида {"ИмяСети1": -55, "ИмяСети2": -80} (имя → уровень сигнала, dBm).
      // Скрытые сети (пустое имя) пропускаются; если несколько точек с одним именем,
      // в JSON останется одна запись (последняя найденная).
      JsonDocument doc;
      for (int i = 0; i < n; i++)
      {
         String ssid = WiFi.SSID(i);
         int rssi = WiFi.RSSI(i);
         if (ssid.length() > 0)
            doc[ssid] = rssi;
      }

      WiFi.scanDelete(); // Освободить память со списком сетей; следующий запрос начнёт новый поиск
      scanStartTime = 0;

      String response;
      serializeJson(doc, response);
      request->send(200, "application/json", response);
      return;
   }

   request->send(200, "application/json", "{}"); });

   // OTA update
   // Вызывается после того, как файл обновления загружен целиком (сами данные пишет
   // handleOTAUpdate). При успехе — ответ браузеру и перезагрузка через 2 с.
   // OTA (Over-The-Air) — обновление по сети без программатора. Страница (app.js
   // или аварийная страница) отправляет файл формой multipart/form-data на
   // /updateFirmware (firmware.bin) или /updateFilesystem (littlefs.bin).
   // otaDone — общий onRequest для обоих адресов, а данные по кускам принимает
   // handleOTAUpdate (onUpload). Перезагрузку делает EngineTask по команде
   // C_Restart через 2 с — за это время ответ «Update success» успевает уйти.
   // Если вход не подтверждён, обновление не началось, сломалось при записи
   // или не прошло проверку — ответ 500 «Update failed» (или 401 без входа).
   auto otaDone = [](AsyncWebServerRequest *request)
   {
      if (!checkAuth(request))
      {
         request->send(401);
         return;
      }
      if (getUploadStatus(request) == 200)
      {
         request->send(200, "text/plain", "Update success");
         xEventGroupSetBits(Commands_Event, C_Restart);
      }
      else
         request->send(500, "text/plain", "Update failed");
   };
   server.on("/updateFirmware", HTTP_POST, otaDone, handleOTAUpdate);
   server.on("/updateFilesystem", HTTP_POST, otaDone, handleOTAUpdate);

   // Статика: все остальные адреса (страница, app.js, Style.css...).
   // Без входа — перенаправление на страницу входа.
   // onNotFound вызывается для любого адреса, для которого нет своего server.on.
   // Так одним обработчиком отдаются все файлы веб-интерфейса из LittleFS.
   // redirect() отвечает кодом 302 с заголовком Location — браузер сам перейдёт.
   // Если ФС сломана, вошедший пользователь на любой адрес получает аварийную
   // страницу (RECOVERY_PAGE) с формами загрузки образа ФС и прошивки.
   server.onNotFound([](AsyncWebServerRequest *request)
                     {
      if (!checkAuth(request))
      {
         request->redirect("/auth-page");
         return;
      }

      if (fsBroken())
      {
         request->send(200, "text/html", RECOVERY_PAGE);
         return;
      }

      String path = request->url();
      // Корень сайта — это главная страница
      if (path == "/" || path == "")
         path = "/index.html";

      // Веб-файлы лежат в LittleFS сжатыми (index.html.gz и т.д.):
      // библиотека сама отдаёт .gz с заголовком Content-Encoding: gzip
      // Сжатые файлы готовит скрипт gzip_web.py при сборке (из папки web/ в data/).
      // Мы передаём в send() имя БЕЗ .gz (например "/app.js"); библиотека, найдя
      // "/app.js.gz", отправит его и добавит заголовок — браузер распакует сам.
      // Выгода: файлы в 3–5 раз меньше, быстрее грузятся и занимают меньше флеша.
      if (LittleFS.exists(path) || LittleFS.exists(path + ".gz"))
      {
         // Content-Type по расширению: браузеру нужно знать, что это — страница,
         // стили, скрипт или картинка. По умолчанию считаем HTML.
         String contentType = "text/html";
         if (path.endsWith(".css")) contentType = "text/css";
         else if (path.endsWith(".js")) contentType = "application/javascript";
         else if (path.endsWith(".json")) contentType = "application/json";
         else if (path.endsWith(".png")) contentType = "image/png";
         else if (path.endsWith(".jpg") || path.endsWith(".jpeg")) contentType = "image/jpeg";
         else if (path.endsWith(".svg")) contentType = "image/svg+xml";
         else if (path.endsWith(".ico")) contentType = "image/x-icon";

         request->send(LittleFS, path, contentType);
         return;
      }
      request->send(404, "text/plain", "Not Found"); });

   server.begin(); // С этого момента сервер принимает соединения на порту 80
   syslog.send("HTTP server started");
}

/////////////////////////////////////////////////////////////////////////////
//              Поиск устройства в сети (протокол Lion Device v1)          //
/////////////////////////////////////////////////////////////////////////////
// Android-приложение Lion Device ищет устройства в Wi-Fi телефона двумя способами:
//   1. Шлёт UDP-пакет "LION-DISCOVER" (13 байт) на широковещательный адрес, порт 50505.
//      Мы отвечаем JSON-ом на адрес и порт отправителя.
//   2. Перебирает адреса подсети запросом GET /lion.json — тот же JSON.
// Оба ответа и ярлык /icon.png отдаются без входа: в них нет ничего секретного
// (имя, тип, версия, MAC), а без них приложение не узнает устройство до входа.
// Работают и в аварийном режиме (JSON и ярлык не зависят от LittleFS).
#define DISCOVERY_PORT 50505
static AsyncUDP discoveryUdp;

// JSON ответа: {"lion":1,"name":"Flipdot","type":"flipdot","icon":"/icon.png","fw":"2.2.0","id":"A4CF12345678"}
// name — как <title> главной страницы, чтобы приложение не переименовывало устройство.
static String discoveryJson()
{
   uint8_t mac[6];
   esp_efuse_mac_get_default(mac); // Заводской MAC — не меняется при смене Wi-Fi/Ethernet
   char id[13];
   snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
   JsonDocument doc;
   doc["lion"] = 1;
   doc["name"] = DEVICE_NAME;
   doc["type"] = "flipdot";
   doc["icon"] = "/icon.png";
   doc["fw"] = PROJECT_VERSION;
   doc["id"] = id;
   String out;
   serializeJson(doc, out);
   return out;
}

// Зарегистрировать /lion.json, /icon.png и запустить UDP-ответчик.
// Вызывается из HTTP_init() до запуска сервера. UDP слушает все сети сразу
// (Ethernet, Wi-Fi, своя точка доступа), поэтому запускается один раз, даже до получения IP.
void setupDiscovery(AsyncWebServer &server)
{
   server.on("/lion.json", HTTP_GET, [](AsyncWebServerRequest *request)
             { request->send(200, "application/json", discoveryJson()); });

   server.on("/icon.png", HTTP_GET, [](AsyncWebServerRequest *request)
             {
      AsyncWebServerResponse *r = request->beginResponse(200, "image/png", ICON_PNG, sizeof(ICON_PNG));
      r->addHeader("Cache-Control", "max-age=86400"); // Картинка меняется только с прошивкой — пусть браузер её помнит сутки
      request->send(r); });

   // Обработчик пакета вызывается в задаче библиотеки AsyncUDP: только сравнить и ответить
   if (discoveryUdp.listen(DISCOVERY_PORT))
      discoveryUdp.onPacket([](AsyncUDPPacket packet)
                            {
         static const char REQ[] = "LION-DISCOVER";
         if (packet.length() != sizeof(REQ) - 1 || memcmp(packet.data(), REQ, sizeof(REQ) - 1) != 0)
            return; // Чужие пакеты молча пропускаем
         String json = discoveryJson();
         // packet.write отвечает на адрес и порт отправителя (не широковещательно)
         // через ту сеть, откуда пришёл запрос
         packet.write((const uint8_t *)json.c_str(), json.length()); });
   else
      syslog.send("Discovery: UDP listen failed");
}

/////////////////////////////////////////////////////////////////////////////
//                      Авторизация                                       //
/////////////////////////////////////////////////////////////////////////////
// Зарегистрировать адреса входа/выхода. Вызывается из HTTP_init().
// Эти три адреса работают без проверки входа (иначе войти было бы невозможно).
//   GET  /auth-page — страница входа (handleAuthPage);
//   POST /auth      — проверка пароля (handleAuth);
//   GET  /logout    — выход (handleLogout).
void setupAuth(AsyncWebServer &server)
{
   server.on("/auth-page", HTTP_GET, handleAuthPage);
   server.on("/auth", HTTP_POST, handleAuth);
   server.on("/logout", HTTP_GET, handleLogout);
}

// Страница входа. Если пользователь уже вошёл — сразу отправляем его на главную.
// При сломанной ФС — встроенная в прошивку форма RECOVERY_LOGIN, иначе — файл
// /Auth.html из LittleFS (на самом деле Auth.html.gz, см. про gzip выше).
void handleAuthPage(AsyncWebServerRequest *request)
{
   if (checkAuth(request))
   {
      request->redirect("/");
      return;
   }
   if (fsBroken())
      request->send(200, "text/html", RECOVERY_LOGIN);
   else
      request->send(LittleFS, "/Auth.html", "text/html");
}

// Проверка пароля (POST /auth, поле формы "password").
// Ответы:
//   302 + Set-Cookie sid=... — пароль верный, браузер переходит на "/";
//   401 — неверный пароль (Auth.html пишет «Неверный пароль»);
//   429 — слишком много попыток, вход заблокирован на 5 минут.
// Пароль хранится в DevCfg.AdminPass (NVS); если он пустой — действует заводской
// DEFAULT_ADMIN_PASS (LoadConfig.h).
void handleAuth(AsyncWebServerRequest *request)
{
   // Вход заблокирован после 5 неверных паролей — отвечаем 429 «слишком много попыток»
   // (int32_t)(конец - сейчас) > 0 — «конец ещё не наступил». Приведение к знаковому
   // типу делает сравнение правильным и при переполнении millis().
   if (loginLockUntil && (int32_t)(loginLockUntil - millis()) > 0)
   {
      request->send(429, "text/plain", "Too many attempts");
      return;
   }
   loginLockUntil = 0; // Блокировки нет или она уже истекла

   String pass = DevCfg.AdminPass;
   if (pass.isEmpty())
      pass = DEFAULT_ADMIN_PASS;

   // Второй аргумент true — искать параметр в теле POST-запроса (поле формы),
   // а не в адресной строке (?password=...)
   String password = "";
   if (request->hasParam("password", true))
      password = request->getParam("password", true)->value();

   if (password == pass)
   {
      loginFails = 0; // Верный пароль — счётчик ошибок сбрасывается
      // beginResponse() создаёт ответ, не отправляя его: так можно добавить свои
      // заголовки (Location, Set-Cookie), а потом отправить через send(response).
      AsyncWebServerResponse *response = request->beginResponse(302);
      response->addHeader("Location", "/");
      // Cookie с токеном. HttpOnly — недоступна скриптам страницы,
      // SameSite=Strict — браузер не пошлёт её с чужих сайтов
      // (защита от CSRF: чужая страница не сможет «нажать» кнопку на устройстве
      // от имени вошедшего пользователя). Path=/ — cookie действует для всех
      // адресов устройства. Max-Age/Expires не указаны — это «сеансовая» cookie:
      // браузер обычно удаляет её при закрытии. Срок жизни на стороне устройства —
      // 12 часов без активности (SESSION_IDLE_MS).
      response->addHeader("Set-Cookie", String("sid=") + newSession() + "; Path=/; HttpOnly; SameSite=Strict");
      request->send(response);
      syslog.sendf("User authorized from %s", request->client()->remoteIP().toString().c_str());
   }
   else
   {
      if (++loginFails >= LOGIN_MAX_FAILS)
      {
         loginFails = 0;
         loginLockUntil = millis() + LOGIN_LOCK_MS;
         // 0 у нас означает «блокировки нет»; если сумма случайно переполнилась
         // ровно в 0, берём 1, чтобы блокировка не потерялась
         if (loginLockUntil == 0)
            loginLockUntil = 1;
         syslog.send("Too many failed logins, locked for 5 minutes");
      }
      request->send(401, "text/plain", "Unauthorized");
      syslog.sendf("Authorization failed from %s", request->client()->remoteIP().toString().c_str());
   }
}

// Выход (GET /logout): удалить сессию этого браузера из таблицы и попросить
// браузер стереть cookie (Max-Age=0 — «срок жизни истёк»), затем перейти на
// страницу входа. Работает и без действующей сессии — просто стирает cookie.
void handleLogout(AsyncWebServerRequest *request)
{
   char sid[TOKEN_LEN + 1];
   if (getSid(request, sid))
   {
      int i = findSession(sid);
      if (i >= 0)
         sessions[i].used = false;
   }
   AsyncWebServerResponse *response = request->beginResponse(302);
   response->addHeader("Location", "/auth-page");
   response->addHeader("Set-Cookie", "sid=; Path=/; Max-Age=0");
   request->send(response);
   syslog.send("User logged out");
}

/////////////////////////////////////////////////////////////////////////////
//                      OTA Update Handler                                //
//  Вход проверяется на первом куске данных: раньше прошивка записывалась  //
//  во флеш до проверки пароля.                                            //
/////////////////////////////////////////////////////////////////////////////
// Обработчик загрузки файла (onUpload) для /updateFirmware и /updateFilesystem.
// Библиотека вызывает его на каждый кусок файла из формы multipart/form-data:
//   filename — имя файла на компьютере пользователя (не используется);
//   index    — смещение куска в файле (0 — первый кусок);
//   data/len — сам кусок; final — true на последнем куске.
// Результат (0 — не начато/отказ, 100 — идёт, 200 — успех, 500 — ошибка) кладётся
// в request->_tempObject; ответ браузеру отправляет otaDone в HTTP_init.
//
// Как устроено обновление (библиотека Update из ядра ESP32):
//   Прошивка: на флеше два раздела приложения app0 и app1 (16MB_2OTA_SPIFFS.csv).
//   Новая прошивка пишется в тот, что сейчас НЕ работает; Update.end() помечает
//   его загрузочным. Если запись оборвётся — работающая прошивка цела.
//   Файловая система: образ littlefs.bin пишется прямо поверх раздела "spiffs"
//   (так он называется в таблице разделов, хотя внутри LittleFS). Отката тут нет:
//   после начала записи старые файлы уже потеряны. Если проект хранит в LittleFS
//   свои данные, их нужно сохранить до обновления ФС (или держать в NVS).
// Одновременно может идти только одно обновление (Update.isRunning()).
void handleOTAUpdate(AsyncWebServerRequest *request, const String &filename, size_t index, uint8_t *data, size_t len, bool final)
{
   static AsyncWebServerRequest *otaOwner = nullptr; // Запрос, который сейчас пишет обновление
   static size_t totalWritten = 0;                   // Сколько байт уже записано (для syslog)

   // Первый кусок: проверки и начало обновления
   if (!index)
   {
      setUploadStatus(request, 0); // Пока «не начато» — если дальше откажем, otaDone ответит ошибкой
      if (!checkAuth(request))
      {
         syslog.send("OTA rejected: not authorized");
         return;
      }
      if (Update.isRunning())
      {
         syslog.send("OTA rejected: another update in progress");
         return;
      }

      // Один обработчик на оба адреса — что именно обновляем, узнаём по URL
      bool isFirmware = (request->url() == "/updateFirmware");
      totalWritten = 0;

      syslog.sendf("OTA update started: %s", isFirmware ? "Firmware" : "Filesystem");

      if (!isFirmware)
         fsUpdateInProgress = true; // Не пишем в LittleFS, пока раздел перезаписывается

      // U_FLASH — прошивка пишется во второй раздел приложения (app1/app0), текущая не трогается;
      // U_SPIFFS — образ пишется поверх раздела файловой системы
      // UPDATE_SIZE_UNKNOWN — размер заранее не известен (берётся весь раздел);
      // begin() проверяет, что раздел есть, и готовит его к записи.
      if (!Update.begin(UPDATE_SIZE_UNKNOWN, isFirmware ? U_FLASH : U_SPIFFS))
      {
         Update.printError(Serial); // Текст ошибки — в монитор порта (USB)
         fsUpdateInProgress = false;
         syslog.send("OTA update failed: Update.begin failed");
         return;
      }
      otaOwner = request;
      setUploadStatus(request, 100);
      // Обрыв связи посреди загрузки — отменяем обновление
      request->onDisconnect([request]()
                            {
         if (otaOwner == request && Update.isRunning())
         {
            Update.abort();
            fsUpdateInProgress = false;
            otaOwner = nullptr;
            syslog.send("OTA aborted: client disconnected");
         } });
   }

   // Этот запрос не «владеет» обновлением (отказ на первом куске или обновление
   // уже прервано) — кусок пропускаем
   if (otaOwner != request || getUploadStatus(request) != 100)
      return;

   if (data && len > 0)
   {
      // Update.write() пишет кусок во флеш (стирая сектора по мере надобности).
      // Это может занять десятки миллисекунд — для async_tcp допустимо.
      size_t written = Update.write(data, len);
      if (written != len)
      {
         Update.printError(Serial);
         Update.abort();
         fsUpdateInProgress = false;
         otaOwner = nullptr;
         setUploadStatus(request, 500);
         syslog.sendf("OTA update failed at %u bytes", (unsigned)totalWritten);
         return;
      }
      totalWritten += written;
   }

   // Последний кусок: завершаем обновление
   if (final)
   {
      otaOwner = nullptr;
      // Update.end проверяет образ и помечает новый раздел загрузочным
      // (true — «размер = сколько записали», т.к. заранее он был неизвестен).
      // Сама перезагрузка будет позже — по C_Restart из otaDone.
      if (Update.end(true))
      {
         syslog.sendf("OTA update success: %u bytes", (unsigned)totalWritten);
         setUploadStatus(request, 200);
         // fsUpdateInProgress остаётся true до перезагрузки: старый LittleFS уже затёрт
      }
      else
      {
         Update.printError(Serial);
         fsUpdateInProgress = false;
         setUploadStatus(request, 500);
         syslog.send("OTA update failed: Update.end failed");
      }
   }
}

/////////////////////////////////////////////////////////////////////////////
//                      Formatting Helpers                                //
/////////////////////////////////////////////////////////////////////////////
// Время в виде "ЧЧ:ММ:СС" (например "07:05:09") для статуса веба.
// dt — структура DateTime библиотеки microDS3231 (обычно глобальная DS).
// snprintf с размером буфера не может выйти за его границы, даже если в dt мусор.
String formatTime(const DateTime &dt)
{
   char buffer[12];
   snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d", dt.hour, dt.minute, dt.second);
   return String(buffer);
}

// Дата в виде "ДД.ММ.ГГГГ" (например "07.10.2026") для статуса веба (поле "Data").
String formatDate(const DateTime &dt)
{
   char buffer[16];
   snprintf(buffer, sizeof(buffer), "%02d.%02d.%04d", dt.date, dt.month, dt.year);
   return String(buffer);
}
