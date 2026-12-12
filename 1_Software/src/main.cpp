/*
 * main.cpp — запуск устройства и задача работы с железом.
 *
 * setup(): загружает настройки, монтирует файловую систему, находит модули I2C
 * и запускает задачи FreeRTOS:
 *   EthernetTask (ядро 0) — сеть, веб, syslog, NTP (Ethernet.cpp); она же
 *                           запускает DataTask — погода и курсы (Weather.cpp)
 *   EngineTask   (ядро 1) — табло, подсветка, часы, галетный переключатель (этот файл)
 * Логика табло — в Flip.cpp, вывод точек и текст — в FlipDisplay.cpp.
 */
// Кто что вызывает (для ориентира):
//   setup()               — ядро Arduino, один раз после включения (задача loopTask, ядро 1)
//   loop()                — ядро Arduino, сразу «засыпает» навсегда
//   Engine_Task()         — задача FreeRTOS «EngineTask», бесконечный цикл на ядре 1
//   confirmFirmware()     — из Engine_Task и Ethernet.cpp (подтверждение новой прошивки)
//   resetReasonStr()      — из setup() и HTTP.cpp (вывод в syslog и веб)
#include <main.h>
#include <esp_system.h>
#include <esp_ota_ops.h> // Откат прошивки (rollback)
#include <Preferences.h>
#include "Flip.h"     // Табло: настройки, экраны, вывод

// Строка версии прошивки (FIRMWARE_VERSION) определена в файле src/version_auto.cpp,
// который создаёт скрипт сборки version.py. Объявление — в main.h.

/////////////////////////////////////////////////////////////////////////////
//                        EventGroup объявления
/////////////////////////////////////////////////////////////////////////////
// Группы событий создаются «статически»: память под них (StaticEventGroup_t)
// выделена здесь как обычная глобальная переменная, а не берётся из кучи.
// Так создание не может завершиться ошибкой нехватки памяти.
// EventBufferN — сама память группы, ..._Event — дескриптор для работы с ней.
StaticEventGroup_t EventBuffer1;
EventGroupHandle_t Status_Event = NULL;
StaticEventGroup_t EventBuffer2;
EventGroupHandle_t Commands_Event = NULL;
StaticEventGroup_t EventBuffer3;
EventGroupHandle_t Status_Event2 = NULL;

/////////////////////////////////////////////////////////////////////////////
//                      Причина последней перезагрузки
/////////////////////////////////////////////////////////////////////////////
// Возвращает причину последней перезагрузки текстом.
// esp_reset_reason() — функция ESP-IDF: чип сам запоминает, почему он перезапустился.
// Полезно для поиска редких зависаний: «Task watchdog» = задача зависла,
// «Panic» = программа упала, «Brownout» = просело питание.
// Возвращает указатель на постоянную строку (её не нужно освобождать).
// Вызывается из setup() (строка в syslog при старте) и из HTTP.cpp (показ в вебе).
const char *resetReasonStr()
{
  switch (esp_reset_reason())
  {
  case ESP_RST_POWERON:   return "Power on";
  case ESP_RST_EXT:       return "External reset";
  case ESP_RST_SW:        return "Software restart";
  case ESP_RST_PANIC:     return "Panic (crash)";
  case ESP_RST_INT_WDT:   return "Interrupt watchdog";
  case ESP_RST_TASK_WDT:  return "Task watchdog";
  case ESP_RST_WDT:       return "Other watchdog";
  case ESP_RST_DEEPSLEEP: return "Deep sleep";
  case ESP_RST_BROWNOUT:  return "Brownout (low voltage)";
  case ESP_RST_SDIO:      return "SDIO";
  default:                return "Unknown";
  }
}

/////////////////////////////////////////////////////////////////////////////
//                    Откат прошивки после неудачного OTA
/////////////////////////////////////////////////////////////////////////////
// Как это работает:
//   Во флеше два раздела под прошивку (app0 и app1). OTA пишет новую прошивку
//   в свободный раздел, старая остаётся нетронутой. После перезагрузки новая
//   прошивка запускается со статусом «на проверке» (PENDING_VERIFY).
//   - Если она проработала FW_CONFIRM_MS без перезагрузок — отмечаем её как
//     рабочую (esp_ota_mark_app_valid_cancel_rollback), и она становится основной.
//   - Если она перезагрузилась раньше (упала, зависла и сработал watchdog,
//     циклическая перезагрузка) — загрузчик сам помечает её плохой
//     и запускает предыдущую прошивку.
//
// Ядро Arduino по умолчанию ставит отметку «рабочая» само, ещё до setup(),
// поэтому откат никогда не срабатывал. verifyRollbackLater() = true говорит
// ядру: «отметку ставлю я сам». Функция объявлена в ядре на языке C,
// поэтому extern "C".
//
// Важно: откатывается только прошивка, файловая система (веб, база) — нет.
extern "C" bool verifyRollbackLater() { return true; }

#define FW_CONFIRM_MS 60000 // Сколько новая прошивка должна проработать до подтверждения, мс

static bool fwPendingVerify = false; // Новая прошивка ещё на проверке
// (ставится в firmwareCheckAtBoot(), снимается в confirmFirmware();
//  static — переменная видна только внутри main.cpp)

// Вызывается один раз в setup(): узнать, на проверке ли прошивка,
// и не было ли отката предыдущего обновления.
// Параметров и результата нет: итог — флаг fwPendingVerify и записи в syslog.
// NVS (Preferences) — небольшое хранилище «ключ-значение» во флеше ESP32,
// не зависит от файловой системы LittleFS.
static void firmwareCheckAtBoot()
{
  // Узнаём, из какого раздела (app0/app1) запущена текущая прошивка и её статус

  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (running && esp_ota_get_state_partition(running, &state) == ESP_OK &&
      state == ESP_OTA_IMG_PENDING_VERIFY)
  {
    fwPendingVerify = true;
    syslog.sendf("New firmware on trial, will be confirmed after %d s", FW_CONFIRM_MS / 1000);
  }

  // Был ли откат: загрузчик помечает неудачную прошивку как invalid.
  // Эта отметка остаётся до следующего OTA, поэтому, чтобы не писать
  // в syslog при каждом старте, запоминаем в NVS, о какой прошивке
  // (по дате и времени её сборки) уже сообщили.
  const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
  esp_app_desc_t desc;
  if (bad && esp_ota_get_partition_description(bad, &desc) == ESP_OK)
  {
    String id = String(desc.date) + " " + desc.time;
    Preferences prefs;
    prefs.begin("state", false);
    if (prefs.getString("rbLogged", "") != id)
    {
      syslog.sendf("Rollback: new firmware (built %s) failed, running previous", id.c_str());
      prefs.putString("rbLogged", id);
    }
    prefs.end();
  }
}

// Отметить текущую прошивку как рабочую. Вызывается через FW_CONFIRM_MS
// работы и перед любой плановой перезагрузкой (кнопка «Перезагрузить»,
// после обновления ФС, смена режима сети) — иначе плановая перезагрузка
// в первую минуту после OTA откатила бы новую прошивку.
// Можно вызывать сколько угодно раз: если прошивка уже подтверждена
// (или не была на проверке), функция сразу выходит.
void confirmFirmware()
{
  if (!fwPendingVerify)
    return;
  if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK)
  {
    fwPendingVerify = false;
    syslog.send("Firmware confirmed");
  }
}

/////////////////////////////////////////////////////////////////////////////
//                              setup()
/////////////////////////////////////////////////////////////////////////////
// setup() вызывается ядром Arduino один раз после включения/перезагрузки.
// Выполняется в задаче loopTask (ядро 1). Задача setup() — подготовить всё
// и запустить две рабочие задачи; дальше работа идёт в них.
void setup()
{
// Порядок важен: сначала объекты синхронизации (очереди, группы флагов),
// потом настройки, потом железо, и только в конце — задачи.
  // Пины табло — первым делом: до этого они «висят» входами, и драйверы точек
  // могут поймать помеху (а GPIO2/12/15 ещё и влияют на загрузку чипа)
  Flip_InitPins();

  Serial.begin(115200); // Отладочный вывод в USB-UART, 115200 бод (syslog дублирует сообщения сюда)

  // Инициализация EventGroup
  Status_Event = xEventGroupCreateStatic(&EventBuffer1);
  Status_Event2 = xEventGroupCreateStatic(&EventBuffer3);
  Commands_Event = xEventGroupCreateStatic(&EventBuffer2);

  // Очереди создаём до всего остального: ими пользуются все модули
  syslog.init();     // Очередь syslog: сообщения копятся в ней, пока сеть не поднимется
  Weather_Init();    // Мьютекс данных погоды и курсов (Weather.cpp)

  // Настройки из NVS загружаем всегда, даже если файловая система не смонтировалась
// Если при включении зажата кнопка сброса (Default_Pin) — записываем настройки по умолчанию
  checkDefaultButton();
  loadDeviceFromNVS();
  loadNetworkFromNVS();
  Flip_LoadNVS();    // Настройки табло (экраны, ночь, подсветка...) — свой раздел NVS "flip"

  syslog.send("=== " DEVICE_NAME " start ===");
  syslog.sendf("Firmware: %s, reset reason: %s", FIRMWARE_VERSION, resetReasonStr());
  firmwareCheckAtBoot(); // Новая прошивка на проверке? Был ли откат?

  // Часовой пояс для системного времени (нужен до установки времени из RTC).
  // Задаёт переменную окружения TZ, по которой ESP32 переводит UTC в местное время.
  applyTimeZone();

  // Инициализация I2C (пины SDA=33, SCL=32, 100 кГц — см. main.h).
  // Шина общая для DS3231 и PCF8574 (галетный переключатель).
  Wire.begin(SDA, SCL, I2C_Freq);

  // Инициализация файловой системы.
  // При ошибке устройство продолжает работать (без веб-файлов, веб — в аварийном режиме).
  if (!LittleFS_Init())
    xEventGroupSetBits(Status_Event, S_Er_LittleFS);

  // Инициализация RTC
  if (!DS3231_Init())
    xEventGroupSetBits(Status_Event2, S_Er_DS3231);

  // Инициализация PCF8574 (входы галетного переключателя)
  if (!PCF8574_Init())
    xEventGroupSetBits(Status_Event2, S_Er_PCF8574);

// Watchdog (сторожевой таймер): если задача, добавленная в него, не вызывает
// esp_task_wdt_reset() дольше WATCHDOG_TIMEOUT_MS (10 с), устройство перезагрузится.
// Это защита от «зависания навсегда».
// idle_core_mask — следить и за системными задачами простоя обоих ядер;
// trigger_panic — при срабатывании перезагрузка с записью причины «Task watchdog».
  esp_task_wdt_config_t wdt_config = {
      .timeout_ms = WATCHDOG_TIMEOUT_MS,
      .idle_core_mask = (1 << 0) | (1 << 1),
      .trigger_panic = true};
  // esp_err_t — код результата функций ESP-IDF (ESP_OK = 0 — успех)
  // Сначала reconfigure: ядро Arduino 3.x уже запускает watchdog само, и прямой
  // esp_task_wdt_init печатал в монитор порта «TWDT already initialized».
  // init — только если watchdog ещё не запущен (reconfigure вернёт INVALID_STATE).
  esp_err_t wdtErr = esp_task_wdt_reconfigure(&wdt_config);
  if (wdtErr == ESP_ERR_INVALID_STATE)
    wdtErr = esp_task_wdt_init(&wdt_config);
  if (wdtErr != ESP_OK)
    syslog.sendf("WDT config error: %d", wdtErr);

  if (xEventGroupGetBits(Status_Event) & S_Er_LittleFS)
    syslog.send("Device-Error: LittleFS not mounted, running without database and web files");
  else
    syslog.send("Device-init. START!");

  // Задачи запускаются всегда: работа с железом не должна зависеть от файловой системы
// xTaskCreatePinnedToCore(функция, имя, стек в байтах, параметр, приоритет, &handle, ядро)
// EthernetTask — ядро 0 (там же работает Wi-Fi/сеть ESP32), EngineTask — ядро 1.
// Размер стека в ESP-IDF задаётся в БАЙТАХ (в «чистой» FreeRTOS — в словах).
// Сеть и веб требуют много стека — 16 КБ; EngineTask — 8 КБ (рисование текста табло).
// Приоритет: чем больше число, тем важнее задача. Задачи на разных ядрах
// работают параллельно; на одном ядре более приоритетная задача вытесняет менее приоритетную.
// После создания каждая задача добавляется в watchdog (esp_task_wdt_add):
// теперь она обязана регулярно вызывать esp_task_wdt_reset().
  TaskHandle_t ethTask = NULL;
  xTaskCreatePinnedToCore(Ethernet_Task, "EthernetTask", 16384, NULL, 2, &ethTask, 0);
  if (ethTask)
  {
    esp_task_wdt_add(ethTask);
    syslog.send("EthernetTask created");
  }

  TaskHandle_t engTask = NULL;
  xTaskCreatePinnedToCore(Engine_Task, "EngineTask", 8192, NULL, 1, &engTask, 1);
  if (engTask)
  {
    esp_task_wdt_add(engTask);
    syslog.send("EngineTask created");
  }
}

/////////////////////////////////////////////////////////////////////////////
//                              loop()
/////////////////////////////////////////////////////////////////////////////
// loop() в этом проекте не нужен: ядро Arduino вызывает его в задаче loopTask
// бесконечно, а мы сразу усыпляем эту задачу навсегда (portMAX_DELAY),
// чтобы она не тратила процессорное время ядра 1.
void loop()
{
  vTaskDelay(portMAX_DELAY); // Бесконечное ожидание, всё делается в задачах
}




/////////////////////////////////////////////////////////////////////////////
//                    Задача работы с железом (EngineTask)
/////////////////////////////////////////////////////////////////////////////
// Главная «рабочая» задача: табло, подсветка, часы, галетный переключатель
// и выполнение команд из Commands_Event.
// Запускается из setup() на ядре 1 с приоритетом 1. Никогда не завершается
// (задача FreeRTOS не должна делать return — для этого бесконечный while).
// pvParameters — параметр задачи из xTaskCreatePinnedToCore (здесь NULL, не используется).
// Важное правило: в этой задаче нельзя надолго блокироваться (delay на секунды,
// ожидание сети) — иначе табло перестанет реагировать, а watchdog
// перезагрузит устройство через 10 с. Самое долгое здесь — перещёлкнуть
// все 420 точек табло: ~0,45 с.
// Вся шина I2C (часы, PCF8574) обслуживается только отсюда —
// так к шине никогда не обращаются две задачи одновременно.
void Engine_Task(void *pvParameters)
{
  // Начальная инициализация: подсветка, первая копия настроек табло,
  // тест «всё зажечь — всё погасить» (идёт по шагам внутри Flip_Loop)
  Flip_Init();

  syslog.send("EngineTask initialized");

  // Главный цикл. Один проход — ~10 мс (пауза vTaskDelay в конце цикла).
  // Остальное делается по таймерам: каждые 100 мс — галетный переключатель;
  // каждую секунду — время, обслуживание I2C, команды.
  while (true)
  {
    // Сброс Watchdog: «я жива». Проход цикла длится ~10 мс, так что запас
    // до WATCHDOG_TIMEOUT_MS (10 с) огромный — сработает только при реальном зависании.
    esp_task_wdt_reset();

    // Снимок флагов команд на этот проход цикла (EventBits_t — просто целое
    // число с битами). Команда, поставленная другой задачей уже после снимка,
    // будет выполнена в следующем проходе.
    EventBits_t Commands = xEventGroupGetBits(Commands_Event);

    //................Табло................
    // Каждый проход: команды табло из веба, выбор экрана, вывод изменившихся точек
    Flip_Loop();

    //................Опрос входов раз в 100 мс................
    // static внутри функции — переменная создаётся один раз и сохраняет значение
    // между проходами цикла (в отличие от обычной локальной переменной).
    static unsigned long previousMillis_100 = 0;
    if (millis() - previousMillis_100 >= 100)
    {
      previousMillis_100 = millis();
      // Читаем все 8 входов PCF8574 одним байтом по I2C (замкнутый вход = 0).
      // При ошибке связи вернётся 0xFF — «ни одно положение не выбрано».
      Flip_TriggerInput(PCF8574_Read());
    }

    //................Выполнение операций 1 раз в 1 секунду................
    static unsigned long previousMillis_1c = 0;
    if (millis() - previousMillis_1c >= 1000)
    {
      previousMillis_1c = millis();

      //................Обновление времени................
      // Читает часы DS3231 в глобальную переменную DS (дата/время для табло
      // и веба). Если часов нет — берёт системное время ESP32.
      DS3231_GetTime();

      //................Восстановление I2C-шины и модулей после ошибок................
      I2C_Maintenance();

      // Свежий снимок флагов: за время работы функций выше флаги могли измениться
      Commands = xEventGroupGetBits(Commands_Event);
      EventBits_t Status2 = xEventGroupGetBits(Status_Event2);

      // Общий индикатор «ошибка I2C» = ошибка часов ИЛИ ошибка PCF8574
      ((Status2 & S_Er_DS3231) || (Status2 & S_Er_PCF8574)) ? xEventGroupSetBits(Status_Event, S_Er_I2C) : xEventGroupClearBits(Status_Event, S_Er_I2C);

      //................Подтверждение новой прошивки................
      // Проработала FW_CONFIRM_MS без перезагрузок — значит, рабочая (см. confirmFirmware)
      if (fwPendingVerify && millis() > FW_CONFIRM_MS)
        confirmFirmware();

      //................Команда обновления времени................
      // Новое время заранее положено в DSNewTime (HTTP.cpp или NTP в EthernetTask),
      // а записывает его в DS3231 только EngineTask — так к часам по I2C
      // обращается одна задача и обмены не перемешиваются.
      if (Commands & C_NewTime)
      {
        xEventGroupClearBits(Commands_Event, C_NewTime);
        DS3231_SetTime(DSNewTime); // Время пришло из веба или NTP (EthernetTask) в DSNewTime
        syslog.send("Time updated");
      }

      //................Команда на перезагрузку................
      // Ставится из веба (кнопка «Перезагрузить», после OTA). Бит не снимается —
      // после ESP.restart() все флаги всё равно обнуляются.
      // Пока EngineTask ждёт 2 с, EthernetTask (на другом ядре) продолжает работать
      // и успевает отправить накопленные сообщения syslog.
      // Табло перед перезагрузкой не гасим: точки магнитные, картинка остаётся сама.
      if (Commands & C_Restart)
      {
        syslog.send("Rebooting in 2 seconds...");
        ledcWrite(LED_PWM_Pin, 0); // Подсветку выключаем
        vTaskDelay(2000 / portTICK_PERIOD_MS);
        confirmFirmware(); // Плановая перезагрузка — не повод откатывать прошивку
        ESP.restart();
      }
    }

    // Пауза ~10 мс: отдаём процессор другим задачам и задаём темп цикла.
    // 10 / portTICK_PERIOD_MS переводит 10 мс в тики планировщика.
    vTaskDelay(10 / portTICK_PERIOD_MS);
  }
}
