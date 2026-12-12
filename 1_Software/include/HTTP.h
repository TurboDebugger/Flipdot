// HTTP.h
// Заголовок модуля веб-интерфейса (реализация — src/HTTP.cpp).
// Модуль поднимает HTTP-сервер на порту 80 (библиотека ESPAsyncWebServer) и
// WebSocket /ws, через которые работает веб-страница управления: вход по паролю,
// команды (перезагрузка, время, настройки), ежесекундный статус,
// OTA-обновление прошивки и файловой системы.
// Все обработчики запросов вызываются библиотекой в её задаче async_tcp и не должны
// блокировать (подробно — в начале HTTP.cpp).
// #ifndef / #define / #endif — «защита от повторного включения»: если файл подключат
// дважды, второй раз его содержимое будет пропущено.
#ifndef HTTP_H
#define HTTP_H

//------------------------------------------------------------------------------
// Подключение библиотек
//------------------------------------------------------------------------------
#include <main.h>              // Группы событий (Status_Event, Commands_Event), биты S_..., C_...
#include <ArduinoJson.h>       // Сборка и разбор JSON (обмен со страницей)
#include <ESPAsyncWebServer.h> // Асинхронный веб-сервер
#include <AsyncWebSocket.h>    // WebSocket поверх этого сервера
#include <microDS3231.h>       // Тип DateTime (время часов DS3231) для formatTime/formatDate
#include <LittleFS.h>          // Файловая система во флеше: веб-файлы
#include <Update.h>            // Запись OTA-обновлений во флеш

//------------------------------------------------------------------------------
// Глобальные объекты
//------------------------------------------------------------------------------
// extern — «переменная существует, но создана в другом файле» (в HTTP.cpp).
// Так другие модули могут использовать её, не создавая свою копию.
extern AsyncWebServer server;            // Веб-сервер (порт 80)
extern AsyncWebSocket ws;                // WebSocket ws://<IP>/ws
// Идёт OTA файловой системы: раздел LittleFS перезаписывается, поэтому другие модули
// в это время в LittleFS не пишут (проверяйте этот флаг, если пишете свои файлы).
// После удачного обновления остаётся true до перезагрузки.
extern volatile bool fsUpdateInProgress; // Идёт OTA файловой системы

//------------------------------------------------------------------------------
// Основные функции
//------------------------------------------------------------------------------
// Зарегистрировать все обработчики и запустить сервер.
// Вызывается один раз из Ethernet_Task (Ethernet.cpp).
void HTTP_init();

// OTA Update
// Обработчик загрузки файла для /updateFirmware и /updateFilesystem: библиотека
// вызывает его на каждый кусок файла (index — смещение, final — последний кусок).
// Пишет данные через Update; результат кладёт в request->_tempObject.
void handleOTAUpdate(AsyncWebServerRequest *request, const String& filename, size_t index, uint8_t *data, size_t len, bool final);

// Авторизация (сессии с токеном в cookie "sid", подробно — в HTTP.cpp)
void setupAuth(AsyncWebServer &server);              // Регистрирует /auth-page, /auth, /logout
void setupDiscovery(AsyncWebServer &server);         // /lion.json, /icon.png и UDP-поиск для приложения Lion Device
bool checkAuth(AsyncWebServerRequest *request);      // true — запрос от вошедшего пользователя
void handleAuth(AsyncWebServerRequest *request);     // POST /auth: проверка пароля, выдача cookie
void handleAuthPage(AsyncWebServerRequest *request); // GET /auth-page: страница входа
void handleLogout(AsyncWebServerRequest *request);   // GET /logout: удалить сессию и cookie

// WebSocket
// Все события WebSocket: подключение/отключение вкладки и команды от страницы
// (JSON {"command":"/Reboot", "data":{...}}; список команд — в HTTP.cpp).
void onWebSocketEvent(AsyncWebSocket *server, AsyncWebSocketClient *client, AwsEventType type, void *arg, uint8_t *data, size_t len);
// Разослать JSON со статусом устройства всем открытым страницам.
// Вызывается раз в секунду из Status_Task и при подключении новой вкладки.
void broadcastStatus();
// Задача StatusTask: только рассылка статуса раз в секунду (запускает Ethernet_Task).
// Отдельно от EthernetTask, чтобы ping, syslog и прочая сетевая работа
// не задерживали статус: страница считает 6 с без статуса обрывом связи.
void Status_Task(void *pvParameters);
extern volatile uint32_t WsDisc;       // Диагностика веба (см. HTTP.cpp)
extern volatile uint32_t StatusGapMax;

//------------------------------------------------------------------------------
// Вспомогательные функции
//------------------------------------------------------------------------------
String formatTime(const DateTime &dt); // "ЧЧ:ММ:СС"
String formatDate(const DateTime &dt); // "ДД.ММ.ГГГГ"

#endif // HTTP_H