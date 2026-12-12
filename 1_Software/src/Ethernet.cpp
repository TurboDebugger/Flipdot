/*
 * Ethernet.cpp — задача EthernetTask: всё, что связано с сетью.
 *
 * - Запуск сети в одном из трёх режимов (переключатель на плате):
 *   0 — Ethernet (LAN8720), 1 — Wi-Fi клиент, 2 — Wi-Fi точка доступа.
 * - События сети (onNetEvent): получен/потерян IP → флаг S_Net_Up.
 * - Каждую секунду: статус в веб и NTP.
 * - Каждые 5 секунд по очереди: ping шлюза и проверка интернета (свой ping
 *   со случайным идентификатором + TCP :53, ошибка после 3 неудач подряд).
 * Погода и курсы запрашиваются не здесь, а в отдельной задаче DataTask (Weather.cpp):
 * HTTPS-запрос длится секунды, а эта задача под watchdog.
 */
// Немного о задаче EthernetTask:
//   - создаётся в setup() (main.cpp) на ядре 0 с приоритетом 2 и стеком 16 КБ.
//     На ядре 0 работает и сетевой стек ESP32 (Wi-Fi, TCP/IP), железо
//     обслуживает EngineTask на ядре 1 — сеть его не тормозит;
//   - добавлена в watchdog (сторожевой таймер, 10 с): если цикл задачи «застрянет»
//     и перестанет вызывать esp_task_wdt_reset(), ESP32 перезагрузится.
//     Поэтому здесь нельзя делать долгих блокирующих операций — запросы погоды
//     и курсов вынесены в DataTask, а ping сделан по одному за раз.
//   - Syslog (syslog.processQueue) на самом деле разбирается на каждом проходе
//     цикла (~каждые 10 мс), а не раз в секунду.
#include <Ethernet.h>
#include <esp_sntp.h>     // Низкоуровневое управление службой SNTP (stop/restart, колбэк)

/////////////////////////////////////////////////////////////////////////////
//                         Состояние NTP                                   //
/////////////////////////////////////////////////////////////////////////////
// NTP (Network Time Protocol) — получение точного времени из интернета.
// В ESP32 его клиент называется SNTP (упрощённый NTP) и работает сам по себе
// в фоне, внутри сетевого стека. Он выставляет системные часы ESP32 (time()),
// а наша задача потом переносит это время в аппаратные часы DS3231.
// volatile — переменная меняется из другой задачи (колбэк SNTP), компилятор не должен её кэшировать
static volatile bool ntpSyncedFlag = false; // Выставляется из колбэка SNTP
static uint32_t lastNtpSync = 0;            // millis() последней удачной синхронизации (0 — не было)

// Колбэк: его вызывает служба SNTP (не наша задача!) каждый раз, когда получила точное время.
// Здесь только ставим флаг, а перенос времени в DS3231 делает EthernetTask.
// Почему так: колбэк выполняется в чужой (системной) задаче, и делать в нём
// что-то долгое или трогать общие данные небезопасно. Флаг — самый простой
// способ «передать весточку» в EthernetTask, которая проверит его в цикле.
// Параметр tv — полученное время (здесь не используется: берём его потом через time()).
static void onNtpSync(struct timeval *tv)
{
   ntpSyncedFlag = true;
}

/////////////////////////////////////////////////////////////////////////////
//          Включить/выключить NTP по настройке (вызывается и из веба)      //
/////////////////////////////////////////////////////////////////////////////
// Кто вызывает: Ethernet_Task при старте и HTTP.cpp после сохранения
// настроек времени в вебе (чтобы изменения работали без перезагрузки).
// Что делает:
//   1) applyTimeZone() (LoadConfig.cpp) записывает часовой пояс в переменную
//      окружения TZ в POSIX-формате (например, UTC+3 → "UTC-3"). По ней
//      функции localtime_r() и др. переводят UTC в местное время;
//   2) если NTP включён — регистрирует колбэк onNtpSync и запускает SNTP;
//   3) если выключен, а служба работает — останавливает её.
// Параметров и возвращаемого значения нет.
void NTP_Apply()
{
   applyTimeZone(); // Часовой пояс из настроек → переменная TZ
   // В режиме точки доступа (NETMode 2) интернета нет — серверы времени недоступны,
   // SNTP не запускаем (время идёт от DS3231, его можно выставить из веба)
   if (DevCfg.NTP_On && EthCfg.NETMode != 2)
   {
      sntp_set_time_sync_notification_cb(onNtpSync);
      // Запуск SNTP: два сервера (второй — запасной). Дальше служба сама
      // обновляет время примерно раз в час и вызывает onNtpSync.
      // getenv("TZ") — передаём тот же часовой пояс, что выставил applyTimeZone().
      // pool.ntp.org — общедоступный пул серверов времени, time.google.com — сервер Google.
      configTzTime(getenv("TZ"), "pool.ntp.org", "time.google.com");
   }
   else if (esp_sntp_enabled())
      esp_sntp_stop(); // NTP выключили в вебе — останавливаем службу
}

/////////////////////////////////////////////////////////////////////////////
//        События сети: кабель/Wi-Fi подключился, получен или потерян IP     //
//  Раньше прошивка ждала DHCP 10 с при старте и, не дождавшись, не         //
//  запускала веб до перезагрузки. Теперь состояние сети отслеживается      //
//  постоянно, а веб-сервер запущен всегда.                                 //
/////////////////////////////////////////////////////////////////////////////
// Вызывается системой (задача событий Arduino), а не нашим кодом.
// Здесь только запоминаем адреса и ставим/снимаем флаг S_Net_Up.
// Его проверяют: ping, отправка syslog, погода и курсы (DataTask).
//
// Подписка на события делается в Ethernet_Task: WiFi.onEvent(onNetEvent).
// Несмотря на имя «WiFi», через этот механизм приходят и события Ethernet (ETH_...).
// Параметры: event — какое событие произошло; info — подробности (здесь не нужны,
// адреса берём прямо у интерфейса через ETH./WiFi.).
//
// DHCP или статический IP:
//   - DHCP: устройство само просит адрес у роутера. Пока роутер не ответил,
//     IP нет, поэтому флаг S_Net_Up ставится только по событию «GOT_IP»;
//   - статический IP: адрес задан в настройках и известен заранее, поэтому
//     сеть считается готовой уже в момент подключения кабеля / к точке Wi-Fi.
// S_Net_Up — бит BIT2 в группе Status_Event2 (см. main.h). Группа событий
// FreeRTOS безопасна для использования из разных задач без мьютексов.
IPAddress NetDNS1, NetDNS2; // Текущие DNS (см. Ethernet.h и applyDNS)
volatile uint16_t WiFiDrops = 0; // Обрывы связи с роутером (см. Ethernet.h)
volatile uint8_t WiFiReason = 0; // Причина последнего обрыва

/////////////////////////////////////////////////////////////////////////////
//               Проверка шлюза и интернета (свой ping)                    //
/////////////////////////////////////////////////////////////////////////////
// Адреса для проверки «есть ли интернет» (индикатор DNS). Проверяем по порядку
// до первого ответа: ping 77.88.8.8 (DNS Яндекса), ping 8.8.8.8 (DNS Google),
// затем TCP-подключение к порту 53 этих же адресов — на случай, если ping
// режется по дороге, а интернет на самом деле есть.
static const IPAddress INTERNET_PING_IP[] = {IPAddress(77, 88, 8, 8), IPAddress(8, 8, 8, 8)};
static const IPAddress INTERNET_TCP_IP[] = {IPAddress(77, 88, 8, 8), IPAddress(8, 8, 8, 8)};
#define INTERNET_TCP_PORT 53
#define INTERNET_TCP_TIMEOUT_MS 1500
// Ошибка «Шлюз» / «Интернет» ставится только после стольких неудач подряд.
// Проверка каждые 5 с попеременно → каждое направление раз в 10 с →
// ошибка загорается примерно через 30 с без связи. Снимается первой удачей.
#define NET_FAIL_LIMIT 3

// Подробный лог проверок в COM-порт (115200): строки «[NET] ...».
// 0 — выключить. В syslog это не уходит (там только смена состояния).
#define NET_DEBUG_SERIAL 1
#if NET_DEBUG_SERIAL
#define NETLOG(...) Serial.printf("[NET] " __VA_ARGS__)
#else
#define NETLOG(...) \
   do              \
   {               \
   } while (0)
#endif

// Собственный ping (ICMP echo) вместо библиотеки ESP32Ping.
// Почему: ESP32Ping шлёт все ping с ОДНИМ И ТЕМ ЖЕ идентификатором ICMP (константа),
// а номер последовательности после перезагрузки снова начинается с 1. Роутер (NAT,
// conntrack) запоминает ICMP-«сессию» по паре «адрес + идентификатор» и держит её
// ~30 с после последнего пакета. Если запись у роутера испортилась (например, сменился
// внешний адрес/маршрут), устройство, пингуя каждые 10 с, само не даёт ей истечь —
// ping не проходит неделями, а быстрая перезагрузка не помогает (идентификатор тот же).
// Помогало только выключить устройство на 30 с и больше. Здесь идентификатор случайный
// для каждого ping — каждый раз новая запись у роутера, «залипнуть» нечему.
// (Так же сделано в Миртеке v3.7, там это проверено на всех устройствах Lion.)
//
// ВНИМАНИЕ: после <lwip/sockets.h> имя INADDR_NONE — макрос lwIP 255.255.255.255,
// а не 0.0.0.0, как в Arduino. В этом файле вместо INADDR_NONE пишем IPAddress().
#define PING_TIMEOUT_MS 1000 // Сколько ждать ответа на ping
#define PING_DATA_LEN 32     // Заголовок ICMP (8 байт) + данные

// Один ping. true — пришёл ответ, rttMs — время ответа. Блокирует до PING_TIMEOUT_MS.
// Вызывается только из EthernetTask (через netPing / checkInternet).
static bool icmpPing(const IPAddress &ip, unsigned long &rttMs)
{
   int s = socket(AF_INET, SOCK_RAW, IP_PROTO_ICMP);
   if (s < 0)
   {
      NETLOG("ping: socket() failed, errno %d\n", errno);
      return false;
   }
   struct timeval tv = {0, 200 * 1000}; // recvfrom ждёт не дольше 200 мс, общий таймаут — ниже
   setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

   static uint16_t seq = 0;
   uint16_t id = (uint16_t)esp_random(); // Случайный идентификатор — см. комментарий выше
   seq++;
   uint8_t buf[PING_DATA_LEN];
   memset(buf, 0, sizeof(buf));
   struct icmp_echo_hdr *h = (struct icmp_echo_hdr *)buf;
   ICMPH_TYPE_SET(h, ICMP_ECHO);
   ICMPH_CODE_SET(h, 0);
   h->id = lwip_htons(id);
   h->seqno = lwip_htons(seq);
   for (size_t i = sizeof(*h); i < sizeof(buf); i++)
      buf[i] = (uint8_t)i;
   h->chksum = 0;
   h->chksum = inet_chksum(buf, sizeof(buf));

   struct sockaddr_in to;
   memset(&to, 0, sizeof(to));
   to.sin_len = sizeof(to);
   to.sin_family = AF_INET;
   to.sin_addr.s_addr = (uint32_t)ip; // IPAddress → адрес в сетевом порядке байт

   unsigned long t = millis();
   if (sendto(s, buf, sizeof(buf), 0, (struct sockaddr *)&to, sizeof(to)) <= 0)
   {
      NETLOG("ping: sendto() failed, errno %d\n", errno);
      close(s);
      return false;
   }
   uint8_t rx[96];
   while (millis() - t < PING_TIMEOUT_MS)
   {
      struct sockaddr_in from;
      socklen_t fl = sizeof(from);
      int n = recvfrom(s, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fl);
      if (n <= 0)
         continue; // Таймаут 200 мс — проверяем общее время и ждём дальше
      if (n < (int)(IP_HLEN + sizeof(struct icmp_echo_hdr)))
         continue;
      int hl = IPH_HL((struct ip_hdr *)rx) * 4; // Длина IP-заголовка
      if (n < hl + (int)sizeof(struct icmp_echo_hdr))
         continue;
      struct icmp_echo_hdr *r = (struct icmp_echo_hdr *)(rx + hl);
      // Raw-сокет получает все входящие ICMP — берём только ответ на наш запрос
      if (from.sin_addr.s_addr == to.sin_addr.s_addr && ICMPH_TYPE(r) == ICMP_ER &&
          r->id == lwip_htons(id) && r->seqno == lwip_htons(seq))
      {
         rttMs = millis() - t;
         close(s);
         return true;
      }
   }
   close(s);
   return false;
}

// Ping с выводом результата и времени в COM-порт
static bool netPing(const IPAddress &ip, const char *name)
{
   unsigned long rtt = 0, t = millis();
   bool ok = icmpPing(ip, rtt);
   NETLOG("ping %s %s: %s, %lu ms\n", name, ip.toString().c_str(), ok ? "OK" : "FAIL",
          ok ? rtt : millis() - t);
   return ok;
}

// Есть ли интернет: 4 способа по очереди до первого ответа.
// Возвращает, каким способом проверка прошла («ping 77.88.8.8», «TCP 8.8.8.8:53»),
// или NULL — не прошёл ни один. Худший случай ~5 с (2 × 1 с + 2 × 1,5 с) —
// меньше watchdog (10 с).
static const char *checkInternet()
{
   static char way[32];
   for (const IPAddress &ip : INTERNET_PING_IP)
      if (netPing(ip, "internet"))
      {
         snprintf(way, sizeof(way), "ping %s", ip.toString().c_str());
         return way;
      }
   for (const IPAddress &ip : INTERNET_TCP_IP)
   {
      WiFiClient tcp; // Работает через любой интерфейс, в том числе Ethernet
      unsigned long t = millis();
      bool ok = tcp.connect(ip, INTERNET_TCP_PORT, INTERNET_TCP_TIMEOUT_MS);
      int err = errno;
      NETLOG("TCP %s:%d: %s, %lu ms (errno %d)\n", ip.toString().c_str(), INTERNET_TCP_PORT,
             ok ? "OK" : "FAIL", millis() - t, ok ? 0 : err);
      if (ok)
      {
         tcp.stop();
         snprintf(way, sizeof(way), "TCP %s:%d", ip.toString().c_str(), INTERNET_TCP_PORT);
         return way;
      }
   }
   return NULL;
}

static void onNetEvent(arduino_event_id_t event, arduino_event_info_t info)
{
   switch (event)
   {
   case ARDUINO_EVENT_ETH_CONNECTED: // Кабель подключён (есть линк)
      Serial.println("ETH link up");
      if (!EthCfg.DHCP_On) // При статическом IP адрес уже есть — сеть готова сразу
         xEventGroupSetBits(Status_Event2, S_Net_Up);
      break;
   case ARDUINO_EVENT_ETH_GOT_IP: // DHCP выдал адрес — запоминаем его (покажется в вебе)
      // Маска подсети и шлюз (роутер) тоже пришли от DHCP. DNS здесь не трогаем:
      // его раз в секунду проверяет applyDNS() (свой из настроек или от роутера).
      EthCfg.IP = ETH.localIP();
      EthCfg.SN = ETH.subnetMask();
      EthCfg.GW = ETH.gatewayIP();
      xEventGroupSetBits(Status_Event2, S_Net_Up);
      // Serial, а не syslog: в цикле задачи сообщение «Network up» уйдёт и в syslog
      Serial.printf("ETH got IP: %s\n", EthCfg.IP.toString().c_str());
      break;
   case ARDUINO_EVENT_ETH_DISCONNECTED: // Кабель выдернули, роутер выключен, адрес потерян
   case ARDUINO_EVENT_ETH_LOST_IP:
   case ARDUINO_EVENT_ETH_STOP:
      // Три события обрабатываются одинаково (case без break «проваливается» в следующий)
      xEventGroupClearBits(Status_Event2, S_Net_Up);
      Serial.println("ETH link down");
      break;
   case ARDUINO_EVENT_WIFI_STA_CONNECTED: // Wi-Fi клиент: то же самое, что для Ethernet
      // STA (station) — режим клиента: ESP32 подключается к чужой точке (роутеру)
      if (!EthCfg.DHCP_On)
         xEventGroupSetBits(Status_Event2, S_Net_Up);
      break;
   case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      EthCfg.IP = WiFi.localIP();
      EthCfg.SN = WiFi.subnetMask();
      EthCfg.GW = WiFi.gatewayIP();
      xEventGroupSetBits(Status_Event2, S_Net_Up);
      Serial.printf("WiFi got IP: %s\n", EthCfg.IP.toString().c_str());
      break;
   case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
      // Считаем только обрывы уже установленной связи (бит S_Net_Up ещё стоит),
      // а не каждую неудачную попытку переподключения — их бывает много подряд
      if (xEventGroupGetBits(Status_Event2) & S_Net_Up)
         WiFiDrops = WiFiDrops + 1;
      WiFiReason = info.wifi_sta_disconnected.reason;
      // break нет: дальше то же, что при потере адреса
   case ARDUINO_EVENT_WIFI_STA_LOST_IP:
      // Связь с роутером потеряна. Переподключение делает сам ESP32 (setAutoReconnect),
      // а если не выйдет за 5 минут — Ethernet_Task перезапустит Wi-Fi целиком.
      xEventGroupClearBits(Status_Event2, S_Net_Up);
      break;
   case ARDUINO_EVENT_WIFI_AP_START: // Режим точки доступа: сеть «есть», как только точка запустилась
      // AP (access point) — ESP32 сам создаёт Wi-Fi сеть, к ней подключается телефон/ноутбук
      xEventGroupSetBits(Status_Event2, S_Net_Up);
      break;
   case ARDUINO_EVENT_WIFI_AP_STOP:
      xEventGroupClearBits(Status_Event2, S_Net_Up);
      break;
   default:
      // Остальные события (сканирование, подключение клиентов к точке и т.д.) не нужны
      break;
   }
}

/////////////////////////////////////////////////////////////////////////////
//                    Задача Ethernet (основной цикл)                      //
/////////////////////////////////////////////////////////////////////////////
// Функция задачи FreeRTOS: запускается один раз из setup() (xTaskCreatePinnedToCore)
// и никогда не возвращается (бесконечный цикл while(true)).
// pvParameters — параметр задачи, здесь не используется (передаётся NULL).
// Порядок работы:
//   1) один раз: читаем переключатель режима, подписываемся на события сети,
//      запускаем сеть, syslog, веб-сервер, NTP и задачу погоды DataTask;
//   2) в цикле каждые ~10 мс: сброс watchdog, syslog, слежение за S_Net_Up;
//   3) раз в 1 с: Wi-Fi монитор, NTP, переключатель режима, статус в веб,
//      раз в 10 мин — диагностика памяти;
//   4) раз в 5 с: ping шлюза или DNS.
/////////////////////////////////////////////////////////////////////////////
//                    DNS: от роутера или из настроек                      //
/////////////////////////////////////////////////////////////////////////////
// DNS-сервер превращает имя (api.openweathermap.org, www.cbr-xml-daily.ru) в IP-адрес.
// Режимы:
//   - DNS от DHCP (DNS_Manual = 0): серверы выдаёт роутер вместе с IP, ничего не делаем;
//   - DNS вручную (DNS_Manual = 1) или статический IP: ставим DNS и DNS2 из настроек.
// Запасной DNS2 библиотека сети (lwIP) спрашивает сама, если основной не ответил.
// Почему раз в секунду, а не один раз: при продлении аренды адреса DHCP
// может снова записать DNS роутера поверх наших — тогда мы вернём свои.
// Заодно запоминаем текущие серверы в NetDNS1/NetDNS2 для веба и syslog.
static void applyDNS()
{
   if (EthCfg.NETMode == 2)
      return; // Точка доступа: устройство само раздаёт сеть, внешние DNS не нужны

   // Активный интерфейс: Ethernet или Wi-Fi клиент. Оба — наследники NetworkInterface,
   // поэтому работаем с ними через общую ссылку.
   NetworkInterface &net = (EthCfg.NETMode == 0) ? (NetworkInterface &)ETH : (NetworkInterface &)WiFi.STA;

   bool manual = EthCfg.DNS_Manual || !EthCfg.DHCP_On;
   if (manual)
   {
      IPAddress want1 = EthCfg.DNS;
      IPAddress want2 = EthCfg.DNS2;
      if (net.dnsIP(0) != want1 || net.dnsIP(1) != want2)
      {
         bool ok = net.dnsIP(0, want1) && net.dnsIP(1, want2);
         // В syslog — только при смене настроек, а не каждую секунду (если сеть
         // почему-то не принимает DNS, иначе сообщение повторялось бы постоянно)
         static IPAddress logged1, logged2;
         if (want1 != logged1 || want2 != logged2)
         {
            logged1 = want1;
            logged2 = want2;
            syslog.sendf("DNS set from settings: %s, %s%s", want1.toString().c_str(),
                         want2.toString().c_str(), ok ? "" : " (failed)");
         }
      }
   }
   NetDNS1 = net.dnsIP(0);
   NetDNS2 = net.dnsIP(1);
}

void Ethernet_Task(void *pvParameters)
{
   // GPIO36/39 — только входы, без внутренних подтяжек
   pinMode(WiFiNETMode_Pin, INPUT);
   pinMode(APWiFiNETMode_Pin, INPUT);

   // Режим сети задаётся переключателем на плате: 0 — Ethernet, 1 — Wi-Fi клиент, 2 — точка доступа
   EthCfg.NETMode = GetStatusNETModeButton();
   syslog.sendf("NETMode = %d", EthCfg.NETMode);

   // Библиотека Wi-Fi по умолчанию сама пишет имя сети и пароль в NVS при каждом
   // WiFi.begin()/softAP(). Нам это не нужно (настройки хранит EthCfg), а лишние
   // записи тратят место и ресурс флеша — отключаем.
   WiFi.persistent(false);

   // Подписка на события сети — до запуска интерфейса
   // (иначе можно пропустить ранние события, например быстро полученный IP)
   WiFi.onEvent(onNetEvent);

   // Инициализация сети (без ожидания: IP придёт событием)
   if (!NET_Init())
      syslog.send("Network init failed, will keep trying");

   // Всё остальное запускаем независимо от того, есть ли уже IP
   // syslog.begin — открыть UDP-сокет и разрешить отправку. Адрес и порт сервера
   // processQueue берёт из EthCfg при каждой отправке: изменения из веба — сразу.
   syslog.begin(EthCfg.Syslog_IP, EthCfg.Syslog_Port);
   HTTP_init();  // Веб-сервер и WebSocket (HTTP.cpp)
   NTP_Apply();  // Часовой пояс и запуск SNTP (если включён)

   // Погода и курсы — в отдельной задаче: HTTPS-запрос может длиться секунды.
   // Параметры: функция, имя, стек 12288 байт (TLS и разбор JSON требуют много памяти),
   // параметр NULL, приоритет 1 (ниже, чем у EthernetTask), handle не нужен, ядро 0.
   // Задача работает всегда: сама ждёт, пока появится сеть и включат погоду/курсы.
   xTaskCreatePinnedToCore(Data_Task, "DataTask", 12288, NULL, 1, NULL, 0);
   // Статус веба — своя маленькая задача (см. Status_Task в HTTP.cpp)
   xTaskCreatePinnedToCore(Status_Task, "StatusTask", 6144, NULL, 2, NULL, 0);

   bool wasUp = false; // Была ли сеть на прошлом проходе (чтобы написать в syslog только об изменении)

   while (true)
   {
      // Сброс Watchdog
      // («я жива»; если не вызывать дольше 10 с — перезагрузка, см. setup() в main.cpp)
      esp_task_wdt_reset();

      // Обработка очереди
      // Другие задачи только кладут записи в очереди (быстро), а медленную
      // работу — отправку по сети — делает эта задача.
      syslog.processQueue(); // Обработка очереди Syslog
      // ===== Проект: свои очереди (например, запись журнала во флеш) разбирать здесь =====

      // Читаем флаг, который ставит/снимает onNetEvent
      bool netUp = xEventGroupGetBits(Status_Event2) & S_Net_Up; // Есть ли сейчас IP-адрес
      if (netUp != wasUp)
      {
         wasUp = netUp;
         if (netUp)
         {
            applyDNS(); // Сразу, не дожидаясь секундного цикла: в syslog — настоящие DNS
            syslog.sendf("Network up. IP: %s, GW: %s, DNS: %s, %s",
                         EthCfg.IP.toString().c_str(),
                         EthCfg.GW.toString().c_str(),
                         NetDNS1.toString().c_str(), NetDNS2.toString().c_str());
         }
         else
            syslog.send("Network down"); // Отправится позже, когда сеть вернётся (лежит в очереди)
      }

      //................Выполнение операций каждую 1 секунду................
      // Приём «millis() - прошлое >= интервал» работает правильно и при переполнении
      // millis() (через ~49 суток), так как вычитание беззнаковое.
      static unsigned long previousMillis_1c = 0;
      if (millis() - previousMillis_1c >= 1000)
      {
         previousMillis_1c = millis();

         // DNS из настроек (если выбран «вручную») и текущие DNS для веба
         if (netUp)
            applyDNS();

         //................Мониторинг WiFi соединения (только в режиме клиента)................
         // Обычно переподключается сам (autoReconnect); полный перезапуск — запасной вариант
         // DisconnectTime — сколько секунд подряд нет связи. 300 с = 5 минут.
         // Автоматического перехода с Ethernet на Wi-Fi (или обратно) нет:
         // режим выбирается только переключателем.
         if (EthCfg.NETMode == 1)
         {
            static int DisconnectTime = 0;
            if (WiFi.status() != WL_CONNECTED)
            {
               DisconnectTime++;
               if (DisconnectTime >= 300)
               {
                  DisconnectTime = 0;
                  NET_Init();
                  syslog.send("WiFi reconnecting after 5 minutes");
               }
            }
            else
               DisconnectTime = 0;
         }

         //................NTP: пришла синхронизация — переносим время в RTC................
         if (ntpSyncedFlag)
         {
            ntpSyncedFlag = false;
            lastNtpSync = millis() | 1; // | 1 — чтобы значение никогда не было 0 (0 = «не было синхронизации»)
            struct tm timeinfo;
            time_t now = time(NULL);       // Секунды с 1970 г. (UTC) из системных часов
            localtime_r(&now, &timeinfo);  // → местное время по TZ, разложенное на поля
            // Время из системных часов (их только что выставил SNTP) переносим в DS3231.
            // Запись в часы делает EngineTask по команде C_NewTime (I2C — только из одной задачи).
            // Проверка года — защита от записи в часы заведомо неверного времени.
            // Поля struct tm: tm_year — лет с 1900, tm_mon — 0..11, tm_wday — 0..6 (0 = воскресенье).
            if (DevCfg.NTP_On && timeinfo.tm_year + 1900 >= 2024)
            {
               DSNewTime.hour = timeinfo.tm_hour;
               DSNewTime.minute = timeinfo.tm_min;
               DSNewTime.second = timeinfo.tm_sec;
               DSNewTime.date = timeinfo.tm_mday;
               DSNewTime.month = timeinfo.tm_mon + 1;
               DSNewTime.year = timeinfo.tm_year + 1900;
               DSNewTime.day = timeinfo.tm_wday == 0 ? 7 : timeinfo.tm_wday; // День недели 1..7 (пн=1, вс=7)
               xEventGroupSetBits(Commands_Event, C_NewTime);
               syslog.sendf("NTP time updated: %02d:%02d:%02d", timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
            }
         }
         // Ошибка NTP: включён, но за 5 минут после старта не было синхронизации
         // или последняя была больше 25 часов назад (SNTP обновляет время каждый час)
         // В режиме точки доступа (NETMode 2) интернета нет — ошибку не показываем.
         // 300000 мс = 5 мин; 25UL * 3600 * 1000 = 25 часов в мс (UL — чтобы не было переполнения int).
         if (DevCfg.NTP_On && EthCfg.NETMode != 2 &&
             ((lastNtpSync == 0 && millis() > 300000) || (lastNtpSync != 0 && millis() - lastNtpSync > 25UL * 3600 * 1000)))
            xEventGroupSetBits(Status_Event, S_Er_NTP);
         else
            xEventGroupClearBits(Status_Event, S_Er_NTP);

         //................Ручной запрос синхронизации NTP................
         // Команда C_Update_NTP — флаг в Commands_Event. В текущей версии прошивки её
         // никто не ставит (обработчик есть «на будущее»). Команду снимаем сразу.
         // esp_sntp_restart() заставляет SNTP запросить время немедленно,
         // не дожидаясь очередного часового интервала.
         if (xEventGroupGetBits(Commands_Event) & C_Update_NTP)
         {
            xEventGroupClearBits(Commands_Event, C_Update_NTP);
            if (DevCfg.NTP_On && netUp)
               esp_sntp_restart();
         }

         // Проверка изменения режима WiFi по кнопкам
         // Переключить режим сети «на лету» сложно (разные драйверы), поэтому
         // при изменении положения переключателя устройство просто перезагружается.
         byte NewWiFiMode = GetStatusNETModeButton();
         if (EthCfg.NETMode != NewWiFiMode)
         {
            syslog.send("Network mode changed, restarting...");
            confirmFirmware(); // Плановая перезагрузка — прошивку не откатываем
            ESP.restart();
         }

         // Статус веба рассылает отдельная задача StatusTask (HTTP.cpp)

         //................Диагностика памяти раз в 10 минут................
         // 600000 мс = 10 мин. В syslog уходят:
         //   free  — свободная куча (heap, динамическая память) сейчас, байт;
         //   min   — минимум свободной кучи с момента старта (если он со временем
         //           всё меньше — где-то утечка памяти);
         //   stack free — сколько стека EthernetTask ни разу не использовалось
         //           (High Water Mark; если близко к 0 — стек надо увеличить).
         static uint32_t lastDiag = 0;
         if (millis() - lastDiag >= 600000)
         {
            lastDiag = millis();
            syslog.sendf("Heap: free %u, min %u; EthernetTask stack free %u",
                         ESP.getFreeHeap(), ESP.getMinFreeHeap(), uxTaskGetStackHighWaterMark(NULL));
         }
      }

      //................Проверка сетевой доступности................
      // Каждые 5 с по очереди: шлюз (ping роутера), потом интернет (checkInternet:
      // ping 77.88.8.8 / 8.8.8.8, затем TCP :53). Ping — свой (icmpPing), со
      // случайным идентификатором, см. комментарий у icmpPing.
      // Шлюз (GW) не отвечает — проблема в локальной сети. Индикатор интернета
      // в вебе исторически называется DNS (флаг S_Er_DNS).
      // Ошибка ставится только после NET_FAIL_LIMIT (3) неудач подряд — одиночный
      // потерянный пакет красным не горит. Снимается первой удачной проверкой.
      // В syslog — только смена состояния (ошибка появилась / прошла) и смена способа.
      static unsigned long previousMillis_5c = 0;
      if (millis() - previousMillis_5c >= 5000)
      {
         previousMillis_5c = millis();
         static bool pingDns = false;           // Чередуем: в этот раз шлюз, в следующий интернет
         static uint8_t failGw = 0, failNet = 0; // Неудач подряд
         static String lastWay;                  // Каким способом прошла прошлая удачная проверка интернета
         if (EthCfg.NETMode == 2)
         {
            xEventGroupClearBits(Status_Event, S_Er_GW | S_Er_DNS); // В режиме точки доступа проверять нечего
            failGw = failNet = 0;
         }
         else if (!netUp)
         {
            xEventGroupSetBits(Status_Event, S_Er_GW | S_Er_DNS); // Нет IP — оба недоступны, пинговать бессмысленно
            failGw = failNet = NET_FAIL_LIMIT;
         }
         else if (!pingDns)
         {
            bool ok = netPing(EthCfg.GW, "gateway");
            bool wasErr = xEventGroupGetBits(Status_Event) & S_Er_GW;
            if (ok)
            {
               failGw = 0;
               if (wasErr)
               {
                  xEventGroupClearBits(Status_Event, S_Er_GW);
                  syslog.send("Gateway: OK again");
               }
            }
            else
            {
               if (failGw < 255)
                  failGw++;
               if (failGw >= NET_FAIL_LIMIT && !wasErr)
               {
                  xEventGroupSetBits(Status_Event, S_Er_GW);
                  syslog.sendf("WARNING: Gateway ping failed (RSSI %d dBm, uptime %lu s)",
                               WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : -100, millis() / 1000);
               }
            }
            NETLOG("gateway: fails %u, error %s\n", failGw, (xEventGroupGetBits(Status_Event) & S_Er_GW) ? "ON" : "off");
         }
         else
         {
            const char *way = checkInternet();
            bool wasErr = xEventGroupGetBits(Status_Event) & S_Er_DNS;
            if (way)
            {
               failNet = 0;
               if (wasErr)
               {
                  xEventGroupClearBits(Status_Event, S_Er_DNS);
                  syslog.sendf("Internet: OK again (%s)", way);
               }
               else if (lastWay != way)
                  syslog.sendf("Internet check: OK via %s", way);
               lastWay = way;
            }
            else
            {
               if (failNet < 255)
                  failNet++;
               if (failNet >= NET_FAIL_LIMIT && !wasErr)
               {
                  xEventGroupSetBits(Status_Event, S_Er_DNS);
                  syslog.sendf("WARNING: Internet check failed (ping and TCP:53 to 77.88.8.8, 8.8.8.8; RSSI %d dBm, uptime %lu s)",
                               WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : -100, millis() / 1000);
               }
            }
            NETLOG("internet: fails %u, error %s\n", failNet, (xEventGroupGetBits(Status_Event) & S_Er_DNS) ? "ON" : "off");
         }
         pingDns = !pingDns;
      }

#if NET_DEBUG_SERIAL
      //................Раз в минуту: сетевые параметры в COM-порт................
      static unsigned long lastNetInfo = 0;
      if (millis() - lastNetInfo >= 60000)
      {
         lastNetInfo = millis();
         NETLOG("mode %d, up %d, IP %s, GW %s, DNS %s / %s, RSSI %d, heap %u\n", EthCfg.NETMode, netUp ? 1 : 0,
                EthCfg.IP.toString().c_str(), EthCfg.GW.toString().c_str(), NetDNS1.toString().c_str(),
                NetDNS2.toString().c_str(), WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0, ESP.getFreeHeap());
      }
#endif

      vTaskDelay(10 / portTICK_PERIOD_MS); // Пауза 10 мс: отдаём процессор другим задачам
   }
}

/////////////////////////////////////////////////////////////////////////////
//                Определение режима WiFi по положению кнопок             //
/////////////////////////////////////////////////////////////////////////////
// Возвращает режим сети по двум входам переключателя:
//   GPIO36 = 1, GPIO39 = 0 → 1 (Wi-Fi клиент);
//   GPIO36 = 0, GPIO39 = 1 → 2 (точка доступа);
//   оба 0 или оба 1        → 0 (Ethernet).
// Если показания «прыгают» (дребезг контактов) — возвращает текущий режим EthCfg.NETMode.
// Кто вызывает: Ethernet_Task при старте и каждую секунду (чтобы заметить переключение).
// Время работы ~20 мс (две паузы по 10 тиков; при частоте тиков 1 кГц тик = 1 мс).
byte GetStatusNETModeButton()
{
   // Троекратное чтение состояния кнопок с задержками для антидребезга
   bool left1 = digitalRead(WiFiNETMode_Pin);
   bool right1 = digitalRead(APWiFiNETMode_Pin);
   vTaskDelay(10);

   bool left2 = digitalRead(WiFiNETMode_Pin);
   bool right2 = digitalRead(APWiFiNETMode_Pin);
   vTaskDelay(10);

   bool left3 = digitalRead(WiFiNETMode_Pin);
   bool right3 = digitalRead(APWiFiNETMode_Pin);

   // Если все три измерения одинаковы - состояние стабильно (нет дребезга)
   if (left1 == left2 && left2 == left3 && right1 == right2 && right2 == right3)
   {
      if (left3 && !right3)
         return 1; // Режим WiFi клиента
      if (!left3 && right3)
         return 2; // Режим точки доступа
      return 0;    // Обе кнопки отжаты или нажаты одновременно
   }

   return EthCfg.NETMode; // При дребезге оставляем текущий режим (не перезагружаемся)
}

/////////////////////////////////////////////////////////////////////////////
//                      Инициализация сети                                //
/////////////////////////////////////////////////////////////////////////////
// Запускает сеть в режиме EthCfg.NETMode. Вызывается из Ethernet_Task
// при старте и при повторной попытке подключения Wi-Fi (через 5 минут без связи).
// Сначала снимает флаги режима и «сеть есть» — их заново поставят
// init-функции и события сети.
// Возвращает true, если запуск интерфейса начался успешно (это ещё не значит,
// что IP получен), false — ошибка драйвера или неизвестный режим.
bool NET_Init()
{
   // Имя устройства в сети: его видно в списке клиентов роутера (Keenetic и др.),
   // DHCP-сервер получает его вместе с запросом адреса. Network — общий
   // менеджер сетевых интерфейсов ESP32 (Arduino 3.x): имя задаётся до запуска
   // Ethernet или Wi-Fi и действует для любого из них.
   Network.setHostname(DEVICE_HOSTNAME); // Из Project.h
   xEventGroupClearBits(Status_Event, S_Ethernet | S_Wi_Fi | S_Wi_Fi_AP);
   xEventGroupClearBits(Status_Event2, S_Net_Up);

   switch (EthCfg.NETMode)
   {
   case 0:
      return initEthernet();
   case 1:
      return initWiFiClient();
   case 2:
      initWiFiAP();
      return true;
   default:
      return false;
   }
}

/////////////////////////////////////////////////////////////////////////////
//                      Инициализация Ethernet                            //
/////////////////////////////////////////////////////////////////////////////
// Режим 0. Включает Ethernet-контроллер ESP32 и PHY LAN8720 (параметры в Ethernet.h).
// При DHCP — адрес придёт позже от роутера, при статическом IP — задаётся
// сразу из настроек (IP, шлюз, маска, DNS).
// Возвращает результат ETH.begin(): true — драйвер запущен.
static bool initEthernet()
{
   syslog.send("Ethernet initialization started");

   xEventGroupSetBits(Status_Event, S_Ethernet); // Режим «Ethernet» — для веба

   // Запуск LAN8720. Пины и тип PHY — в Ethernet.h. Функция не ждёт IP:
   // адрес придёт событием ARDUINO_EVENT_ETH_GOT_IP (см. onNetEvent)
   bool ok = ETH.begin(ETH_PHY_TYPE, ETH_PHY_ADDR, ETH_PHY_MDC, ETH_PHY_MDIO, ETH_PHY_POWER, ETH_CLK_MODE);

   if (!EthCfg.DHCP_On)
   {
      syslog.send("Static IP mode");
      // Обратите внимание на порядок аргументов: IP, шлюз, маска, DNS, запасной DNS
      ETH.config(EthCfg.IP, EthCfg.GW, EthCfg.SN, EthCfg.DNS, EthCfg.DNS2);
   }
   else
      syslog.send("DHCP mode, IP will come with network event");

   syslog.sendf("Ethernet start %s", ok ? "OK" : "failed");
   return ok;
}

/////////////////////////////////////////////////////////////////////////////
//                      Инициализация WiFi клиента                        //
/////////////////////////////////////////////////////////////////////////////
// Режим 1 (STA). Подключается к Wi-Fi сети EthCfg.SSID с паролем EthCfg.Password.
// Вызывается из NET_Init: при старте и для перезапуска Wi-Fi после 5 минут без связи.
// Не ждёт подключения — результат придёт событиями STA_CONNECTED / STA_GOT_IP.
// Всегда возвращает true.
static bool initWiFiClient()
{
   syslog.sendf("WiFi client initialization, SSID: %s", EthCfg.SSID.c_str());

   xEventGroupSetBits(Status_Event, S_Wi_Fi);

   // Полный сброс WiFi — только при перезапуске (Wi-Fi уже работал).
   // disconnect(true) — отключиться и выключить радио; WIFI_OFF и пауза 100 мс
   // дают драйверу полностью остановиться перед новым запуском.
   // При первом запуске Wi-Fi ещё не включён, и disconnect() печатал в монитор
   // порта ошибку «STA disconnect failed! ESP_ERR_WIFI_NOT_INIT» — поэтому проверка.
   if (WiFi.getMode() != WIFI_OFF)
   {
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
      vTaskDelay(100 / portTICK_PERIOD_MS);
   }
   WiFi.mode(WIFI_STA);
   WiFi.setAutoReconnect(true); // При потере связи с роутером ESP32 сам переподключится
   // Энергосбережение Wi-Fi выключаем. По умолчанию ESP32 «засыпает» между
   // маяками роутера: ответы приходят пачками с задержкой до долей секунды, а
   // WebSocket веба от этого рвётся (плашка «нет связи»). Табло питается от сети,
   // экономить нечего; заодно ток потребления становится ровным, без всплесков.
   WiFi.setSleep(false);

   // Настройка IP
   if (!EthCfg.DHCP_On)
   {
      syslog.send("Static IP mode");
      WiFi.config(EthCfg.IP, EthCfg.GW, EthCfg.SN, EthCfg.DNS, EthCfg.DNS2);
   }
   else
   {
      syslog.send("DHCP mode");
      // Все адреса 0.0.0.0 — сбросить статические настройки и включить DHCP.
      // Не INADDR_NONE: в этом файле подключён lwip/sockets.h, и там INADDR_NONE =
      // 255.255.255.255 — устройство получило бы статический адрес 255.255.255.255
      // (так было в Миртеке v3.6). IPAddress() — это 0.0.0.0.
      WiFi.config(IPAddress(), IPAddress(), IPAddress(), IPAddress());
   }

   // Подключение (результат придёт событием)
   WiFi.begin(EthCfg.SSID.c_str(), EthCfg.Password.c_str());
   // Мощность передатчика ниже максимальной (19,5 дБм → 8,5 дБм). При хорошем
   // сигнале её хватает с запасом, а пики тока при передаче (до ~300 мА)
   // заметно меньше: меньше просадки питания 3,3 В и нагрев модуля.
   // Подбиралось на табло: через ~6 минут после включения пропадали пакеты
   // (не отвечал шлюз на ping, рвался веб), хотя Wi-Fi не отключался.
   WiFi.setTxPower(WIFI_POWER_8_5dBm);
   return true;
}

/////////////////////////////////////////////////////////////////////////////
//                      Инициализация WiFi AP                             //
/////////////////////////////////////////////////////////////////////////////
// Режим 2 (AP). ESP32 создаёт собственную Wi-Fi сеть EthCfg.AP_SSID с паролем
// EthCfg.AP_Password и фиксированным адресом 192.168.4.1. Подключившись к ней
// с телефона, можно открыть веб-интерфейс по этому адресу (например, для
// первоначальной настройки). Интернета в этом режиме нет — поэтому ping
// и ошибка NTP в цикле задачи для режима 2 отключены.
// Вызывается из NET_Init. Возвращаемого значения нет.
static void initWiFiAP()
{
   syslog.sendf("WiFi AP initialization, SSID: %s", EthCfg.AP_SSID.c_str());

   xEventGroupSetBits(Status_Event, S_Wi_Fi_AP);

   IPAddress apIP(192, 168, 4, 1);

   WiFi.disconnect(true);
   vTaskDelay(100 / portTICK_PERIOD_MS);
   WiFi.mode(WIFI_AP);
   // softAPConfig(адрес точки, шлюз, маска): шлюз = сам ESP32, сеть 192.168.4.0/24.
   // Подключившиеся устройства получают адреса от встроенного DHCP-сервера точки.
   WiFi.softAPConfig(apIP, apIP, IPAddress(255, 255, 255, 0));
   WiFi.softAP(EthCfg.AP_SSID.c_str(), EthCfg.AP_Password.c_str());
   EthCfg.IP = apIP; // Чтобы адрес точки доступа был виден в вебе

   syslog.sendf("AP SSID: %s", EthCfg.AP_SSID.c_str());
}
