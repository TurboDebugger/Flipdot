// Ethernet.h — объявления сетевого модуля (Ethernet.cpp).
//
// Здесь: пины и параметры чипа Ethernet (PHY LAN8720), пины переключателя
// режима сети и прототипы функций задачи EthernetTask.
// Сам модуль запускает сеть, следит за ней, синхронизирует время по NTP,
// пингует шлюз и DNS и запускает задачу погоды и курсов (DataTask, Weather.cpp).
#ifndef ETHERNET_H
#define ETHERNET_H

#include <main.h>
#include <WiFi.h>         // Wi-Fi и система сетевых событий (WiFi.onEvent работает и для Ethernet)
#include <ETH.h>          // Драйвер встроенного в ESP32 Ethernet-контроллера (MAC) + внешний PHY
// Свой ping (ICMP echo) через raw-сокет lwIP — см. icmpPing() в Ethernet.cpp.
// Библиотека ESP32Ping убрана (одинаковый идентификатор ICMP «залипал» в NAT роутера).
// ВНИМАНИЕ: после lwip/sockets.h INADDR_NONE = 255.255.255.255 (не 0.0.0.0)!
#include <lwip/sockets.h>
#include <lwip/inet_chksum.h>
#include <lwip/prot/ip.h>
#include <lwip/prot/icmp.h>
#include <lwip/prot/ip4.h>
#include <esp_random.h>
#include <ArduinoJson.h>
#include <HTTP.h>         // HTTP_init(), broadcastStatus() — веб-сервер и WebSocket
#include <microDS3231.h>  // Часы реального времени DS3231 (структура DateTime для DSNewTime)
#include "time.h"         // Системное время: time(), localtime_r(), struct tm
#include "Weather.h"      // Data_Task — задача погоды и курсов, запускается отсюда
#include "Syslog.h"

//------------------------------------------------------------------------------
// Конфигурация Ethernet (для режима 0)
//------------------------------------------------------------------------------
// В ESP32 есть встроенный Ethernet-контроллер (MAC), но нет «физики» —
// приёмопередатчика, который работает с сигналами в кабеле. Эту роль играет
// внешняя микросхема PHY, здесь LAN8720. Связь ESP32 и PHY:
//   - RMII — линии данных (на ESP32 они на фиксированных пинах, тут не задаются);
//   - MDC/MDIO — служебная шина управления (настройка PHY, чтение состояния линка);
//   - тактовый сигнал 50 МГц для RMII.
// Для нового ядра ESP32 используем правильные типы
#define ETH_PHY_TYPE    ETH_PHY_LAN8720      // или ETH_PHY_DP83848
#define ETH_PHY_ADDR    1                    // PHY адрес на шине MDIO (задаётся ногами PHY, на плате = 1)
#define ETH_PHY_POWER   16                   // GPIO питание PHY (включение/сброс микросхемы)
#define ETH_PHY_MDC     23                   // GPIO MDC — тактовая линия шины управления
#define ETH_PHY_MDIO    18                   // GPIO MDIO — линия данных шины управления
#define ETH_CLK_MODE    ETH_CLOCK_GPIO0_IN   // или ETH_CLOCK_GPIO17_OUT
// ETH_CLOCK_GPIO0_IN — тактовые 50 МГц формирует внешний генератор на плате
// и подаёт на вход GPIO0 ESP32 (а не ESP32 выдаёт их для PHY).

// Пины переключателя режима сети (GPIO36 и GPIO39 — только входы, без
// встроенной подтяжки, поэтому подтяжка должна быть на плате).
// Как их сочетание превращается в режим 0/1/2 — см. GetStatusNETModeButton().
#define WiFiNETMode_Pin 36
#define APWiFiNETMode_Pin 39
//------------------------------------------------------------------------------
// Глобальные переменные
//------------------------------------------------------------------------------

//------------------------------------------------------------------------------
// Основные функции
//------------------------------------------------------------------------------
// Запустить сеть в режиме EthCfg.NETMode (0 — Ethernet, 1 — Wi-Fi клиент,
// 2 — точка доступа). Не ждёт получения IP. true — запуск начат успешно.
bool NET_Init();
// DNS-серверы, которыми устройство пользуется прямо сейчас (от роутера или из
// настроек). Обновляются раз в секунду в Ethernet_Task, показываются в вебе.
extern IPAddress NetDNS1, NetDNS2;
// Диагностика Wi-Fi клиента (показывается в вебе, вкладка «Сеть»):
//   WiFiDrops  — сколько раз с момента включения роутер «отваливался»;
//   WiFiReason — код причины последнего обрыва от драйвера Wi-Fi
//                (200 — пропал сигнал роутера, 15 — не прошёл обмен ключами и т.п.).
extern volatile uint16_t WiFiDrops;
extern volatile uint8_t WiFiReason;
// Главная функция задачи EthernetTask (создаётся в setup(), ядро 0, в watchdog).
void Ethernet_Task(void *pvParameters);
// static — функции видны только внутри Ethernet.cpp (вызываются из NET_Init)
static bool initEthernet();
static bool initWiFiClient();
static void initWiFiAP();
void NTP_Apply();   // Применить NTP_On и часовой пояс (при старте и из веба)

// Прочитать переключатель режима сети: 0 — Ethernet, 1 — Wi-Fi клиент, 2 — точка доступа
byte GetStatusNETModeButton();


#endif