/*
 * LoadConfig.cpp — настройки и данные.
 *
 * - Настройки (сеть, пароль...) хранятся в NVS (энергонезависимая память ESP32),
 *   функции saveXxxToNVS / loadXxxFromNVS.
 * - Монтирование файловой системы LittleFS (веб-интерфейс и файлы проекта).
 *
 * Что такое NVS и LittleFS и почему данные разложены по двум местам:
 * - NVS (Non-Volatile Storage) — отдельный небольшой раздел флеш-памяти ESP32
 *   (в таблице разделов 16MB_2OTA_SPIFFS.csv это «nvs», 20 КБ). Он хранит пары
 *   «ключ — значение» и сам распределяет записи по флешу, чтобы не изнашивать одно место.
 *   Удобен для небольших настроек. Перепрошивка программы и обновление LittleFS
 *   его не затирают, поэтому настройки переживают обновления.
 * - LittleFS — файловая система в разделе «spiffs» (около 3,4 МБ). В ней лежат
 *   веб-страницы; сюда же проект может класть свои файлы (журналы, базы).
 *
 * Кто что вызывает:
 *   setup() (main.cpp)  — checkDefaultButton, loadDeviceFromNVS,
 *                         loadNetworkFromNVS, applyTimeZone, LittleFS_Init;
 *   EthernetTask        — applyTimeZone (через NTP_Apply);
 *   веб-сервер (HTTP)   — saveXxxToNVS.
 */
// LoadConfig.cpp
#include "LoadConfig.h"
#include <esp_partition.h> // Прямое чтение разделов флеша (проверка «раздел ещё пустой»)

//------------------------------------------------------------------------------
// Глобальные переменные
//------------------------------------------------------------------------------
// Объекты настроек. При создании они заполняются значениями по умолчанию из
// LoadConfig.h, а в setup() поверх них загружаются сохранённые значения из NVS.
Ethernet_Config_struct EthCfg;
Device_Config_struct DevCfg;

/////////////////////////////////////////////////////////////////////////////
//                      Сохранение Device настроек в NVS                  //
/////////////////////////////////////////////////////////////////////////////
// Настройки хранятся в NVS парами «имя — значение». Раздел «device» — настройки устройства,
// раздел «network» — сеть и syslog, раздел «flip» — табло (Flip.cpp). Объект Preferences создаётся в каждой
// функции заново: их вызывают из разных задач, общий объект мог бы сломаться.
//
// Как устроена работа с NVS через Preferences:
//   prefs.begin("device", false) — открыть раздел (namespace) с именем «device»;
//     второй параметр readOnly: false — можно писать, true — только чтение.
//     Раздел — это как папка: одинаковые ключи в разных разделах не мешают друг другу.
//     Имя раздела и ключа — не длиннее 15 символов (ограничение NVS).
//   prefs.putInt / putString("ключ", значение) — записать значение под ключом
//     (byte-поля пишутся как int — так проще, места это почти не стоит);
//   prefs.end() — закрыть раздел (обязательно, иначе он останется занятым).
// Локальный объект живёт только внутри функции и при выходе уничтожается —
// так разные задачи (setup, веб) никогда не работают с одним и тем же объектом.
//
// Кто вызывает: веб (HTTP.cpp, команды по WebSocket) при смене адреса объекта,
// пароля и прочих настроек устройства;
// loadDeviceFromNVS при первом запуске; checkDefaultButton при сбросе.
void saveDeviceToNVS()
{
    Preferences prefs;
    prefs.begin("device", false);
    prefs.putString("AddressID", DevCfg.AddressID);
    prefs.putInt("NTP_On", DevCfg.NTP_On);
    prefs.putInt("TimeZone", DevCfg.TimeZone);
    prefs.putString("AdminPass", DevCfg.AdminPass);
    // ===== Настройки проекта =====
    // prefs.putInt("MyParam", DevCfg.MyParam);   (ключ — не длиннее 15 символов)
    prefs.end();
    syslog.send("Device settings saved to NVS");
}

/////////////////////////////////////////////////////////////////////////////
//                      Загрузка Device настроек из NVS                   //
/////////////////////////////////////////////////////////////////////////////
// Вызывается один раз из setup(). Заполняет DevCfg значениями из NVS.
// Если раздел «device» пустой (первое включение или NVS стёрт) — в DevCfg
// остаются значения по умолчанию, и они сразу записываются в NVS.
void loadDeviceFromNVS()
{
    Preferences prefs;
    prefs.begin("device", true); // true — только чтение

    // Проверяем, есть ли записи
    // Признак «настройки уже сохранялись» — наличие ключа AddressID
    bool hasSettings = prefs.isKey("AddressID");

    if (!hasSettings)
    {
        prefs.end(); // Закрываем раздел до сохранения: saveDeviceToNVS откроет его сама
        syslog.send("No Device settings in NVS, using defaults");
        saveDeviceToNVS();
        return;
    }

    // Второй параметр get...() — значение, если такого ключа нет
    // (совпадает со значениями по умолчанию из LoadConfig.h)
    DevCfg.AddressID = prefs.getString("AddressID", "---");
    DevCfg.NTP_On = prefs.getInt("NTP_On", 1);
    DevCfg.TimeZone = prefs.getInt("TimeZone", 3);
    DevCfg.AdminPass = prefs.getString("AdminPass", DEFAULT_ADMIN_PASS);
    // ===== Настройки проекта =====
    // DevCfg.MyParam = prefs.getInt("MyParam", 0);

    prefs.end();
    syslog.send("Device settings loaded from NVS");
}

/////////////////////////////////////////////////////////////////////////////
//                      Сохранение Network настроек в NVS                 //
/////////////////////////////////////////////////////////////////////////////
// Записывает сетевые настройки и syslog в раздел «network».
// Кто вызывает: веб (HTTP.cpp, команда NetConfig по WebSocket) при сохранении настроек;
// loadNetworkFromNVS при первом запуске; checkDefaultButton при сбросе.
bool saveNetworkToNVS()
{
    Preferences prefs;
    if (!prefs.begin("network", false))
    {
        syslog.send("Network settings: NVS open failed");
        return false;
    }

    // IP-адреса храним строками вида "192.168.1.30" — их легко прочитать обратно (fromString)
    prefs.putInt("DHCP_On", EthCfg.DHCP_On);
    prefs.putString("IP", EthCfg.IP.toString());
    prefs.putString("SN", EthCfg.SN.toString());
    prefs.putString("GW", EthCfg.GW.toString());
    prefs.putString("DNS", EthCfg.DNS.toString());
    prefs.putString("DNS2", EthCfg.DNS2.toString());
    prefs.putInt("DNS_Manual", EthCfg.DNS_Manual);
    // putString возвращает, сколько байт записано. 0 при непустой строке — запись
    // не удалась (например, память NVS заполнена) — об этом скажем вебу
    bool ok = true;
    ok &= prefs.putString("SSID", EthCfg.SSID) == EthCfg.SSID.length();
    ok &= prefs.putString("Password", EthCfg.Password) == EthCfg.Password.length();
    ok &= prefs.putString("AP_SSID", EthCfg.AP_SSID) == EthCfg.AP_SSID.length();
    ok &= prefs.putString("AP_Password", EthCfg.AP_Password) == EthCfg.AP_Password.length();
    prefs.putInt("NETMode", EthCfg.NETMode);

    // Syslog (отладочные сообщения по сети)
    prefs.putInt("Syslog_On", EthCfg.Syslog_On);
    prefs.putString("Syslog_IP", EthCfg.Syslog_IP.toString());
    prefs.putInt("Syslog_Port", EthCfg.Syslog_Port);
    prefs.end();
    syslog.send(ok ? "Network settings saved to NVS" : "Network settings: NVS write FAILED");
    return ok;
}

/////////////////////////////////////////////////////////////////////////////
//                      Загрузка Network настроек из NVS                  //
/////////////////////////////////////////////////////////////////////////////
// Вызывается один раз из setup(), сразу после loadDeviceFromNVS.
// Заполняет EthCfg. Логика та же, что у loadDeviceFromNVS:
// пустой раздел «network» → остаются значения по умолчанию и записываются в NVS.
void loadNetworkFromNVS()
{
    Preferences prefs;
    prefs.begin("network", true); // true — только чтение

    // Проверяем, есть ли записи
    // Признак «настройки уже сохранялись» — наличие ключа DHCP_On
    bool hasSettings = prefs.isKey("DHCP_On");

    if (!hasSettings)
    {
        prefs.end();
        syslog.send("No Network settings in NVS, using defaults");
        saveNetworkToNVS();
        return;
    }

    // fromString разбирает строку "a.b.c.d" обратно в IPAddress
    EthCfg.DHCP_On = prefs.getInt("DHCP_On", 1);
    EthCfg.IP.fromString(prefs.getString("IP", "192.168.1.30"));
    EthCfg.SN.fromString(prefs.getString("SN", "255.255.255.0"));
    EthCfg.GW.fromString(prefs.getString("GW", "192.168.1.1"));
    EthCfg.DNS.fromString(prefs.getString("DNS", "8.8.8.8"));
    EthCfg.DNS2.fromString(prefs.getString("DNS2", "1.1.1.1"));
    EthCfg.DNS_Manual = prefs.getInt("DNS_Manual", 0); // Старые настройки без ключа — DNS от роутера, как раньше
    EthCfg.SSID = prefs.getString("SSID", "---");
    EthCfg.Password = prefs.getString("Password", "---");
    EthCfg.AP_SSID = prefs.getString("AP_SSID", DEVICE_NAME);
    EthCfg.AP_Password = prefs.getString("AP_Password", DEFAULT_AP_PASS);
    EthCfg.NETMode = prefs.getInt("NETMode", 0);

    EthCfg.Syslog_On = prefs.getInt("Syslog_On", 0);
    EthCfg.Syslog_IP.fromString(prefs.getString("Syslog_IP", "192.168.1.100"));
    EthCfg.Syslog_Port = prefs.getInt("Syslog_Port", 514);
    prefs.end();
    syslog.send("Network settings loaded from NVS");
}

/////////////////////////////////////////////////////////////////////////////
//                 Кнопка сброса настроек (держать при старте)            //
/////////////////////////////////////////////////////////////////////////////
// Вызывается из setup() ДО loadDeviceFromNVS / loadNetworkFromNVS. В этот момент
// в DevCfg и EthCfg ещё лежат значения по умолчанию из LoadConfig.h —
// поэтому простое «сохранить текущие» и есть «записать заводские настройки»
// (включая пароль DEFAULT_ADMIN_PASS и режим сети Ethernet с DHCP). Затем load...()
// прочитает их обратно. Файлы в LittleFS и настройки табло (раздел «flip»:
// экраны, погода, курсы) при этом не трогаются — сброс нужен для забытого
// пароля или сети, а экраны терять незачем.
void checkDefaultButton()
{
#if !DEFAULT_BUTTON_ON
    return; // Кнопки на плате нет — см. DEFAULT_BUTTON_ON в Project.h
#endif
    pinMode(Default_Pin, INPUT); // GPIO35 без внутренней подтяжки — она внешняя, на плате
    if (!digitalRead(Default_Pin)) // LOW — кнопка нажата
    {
        // Повторная проверка через 100 мс отсекает дребезг и короткую помеху
        vTaskDelay(100 / portTICK_PERIOD_MS);
        if (!digitalRead(Default_Pin))
        {
            syslog.send("Default button pressed - saving default settings");
            saveDeviceToNVS();
            saveNetworkToNVS();
        }
    }
}

/////////////////////////////////////////////////////////////////////////////
//          Раздел файловой системы ни разу не записывался (весь 0xFF)?     //
/////////////////////////////////////////////////////////////////////////////
// Вспомогательная функция для LittleFS_Init. Стёртая флеш-память читается как
// байты 0xFF (все биты — единицы). Если начало раздела целиком из 0xFF, значит,
// файловую систему туда ни разу не записывали (например, залили только программу,
// без образа LittleFS) — и форматирование ничего ценного не сотрёт.
// Если же там есть данные, но смонтировать не удалось — форматировать нельзя:
// там могут лежать файлы проекта, которые ещё можно спасти.
// Возвращает true — раздел пустой; false — не пустой, не найден или ошибка чтения.
static bool fsPartitionIsBlank()
{
    // Читаем первые 8 КБ раздела напрямую (без файловой системы).
    // Если там одни 0xFF — во флеш ещё ничего не записывали, форматировать безопасно.
    // 8 КБ — это два первых блока по 4 КБ, где LittleFS хранит свой «суперблок»
    // (описание файловой системы). Раздел ищем по типу: LittleFS живёт в разделе
    // с подтипом SPIFFS (так он назван в таблице разделов).
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
    if (!p)
        return false;
    uint8_t buf[256]; // Читаем по 256 байт, чтобы не занимать много стека
    for (size_t off = 0; off < 8192; off += sizeof(buf))
    {
        if (esp_partition_read(p, off, buf, sizeof(buf)) != ESP_OK)
            return false;
        for (size_t i = 0; i < sizeof(buf); i++)
            if (buf[i] != 0xFF)
                return false;
    }
    return true;
}

/////////////////////////////////////////////////////////////////////////////
//                      Инициализация файловой системы                    //
/////////////////////////////////////////////////////////////////////////////
// Вызывается один раз из setup(). Монтирует LittleFS («подключает» файловую
// систему, после чего с файлами можно работать).
// Возвращает false, если смонтировать не удалось: тогда setup() ставит флаг
// S_Er_LittleFS (светодиод, веб, почта), а устройство продолжает работать
// без файлов (веб — в аварийном режиме, см. HTTP.cpp).
bool LittleFS_Init()
{
    // Без автоформатирования: разовый сбой монтирования не должен стирать базу
    // LittleFS.begin(true) при неудаче сам форматировал бы раздел — то есть стёр
    // бы файлы из-за случайного сбоя. Поэтому begin(false) и вторая попытка.
    bool ok = LittleFS.begin(false);
    if (!ok)
    {
        vTaskDelay(200 / portTICK_PERIOD_MS);
        ok = LittleFS.begin(false);
    }
    if (!ok && fsPartitionIsBlank())
    {
        // Раздел пустой (прошили только приложение) — терять нечего, форматируем
        syslog.send("LittleFS: blank partition, formatting");
        ok = LittleFS.begin(true);
    }
    if (!ok)
    {
        syslog.send("LittleFS Error: Mount failed");
        return false;
    }
    syslog.send("LittleFS mounted successfully");
    return true;
}

/////////////////////////////////////////////////////////////////////////////
//               Часовой пояс для системного времени ESP32                 //
/////////////////////////////////////////////////////////////////////////////
// Системные часы ESP32 внутри считают время в UTC (секунды от 1970 г.).
// Чтобы функции localtime/mktime переводили его в местное время, им нужно знать
// часовой пояс — он задаётся переменной окружения TZ (как в Linux).
// Вызывается: из setup() (до первой установки времени) и из NTP_Apply в Ethernet.cpp
// (при старте сети и после изменения настроек в вебе).
void applyTimeZone()
{
    // POSIX-формат: знак обратный. UTC+3 → "UTC-3" (так устроен стандарт, это не ошибка)
    // Почему так: в POSIX-строке TZ число означает, сколько часов нужно ПРИБАВИТЬ
    // к местному времени, чтобы получить UTC. В Москве 15:00 местного = 12:00 UTC,
    // то есть к местному надо прибавить −3 → "UTC-3". Буквы «UTC» — просто название пояса.
    // Примеры: TimeZone = 3 → "UTC-3"; TimeZone = -5 → "UTC+5"; TimeZone = 0 → "UTC+0".
    // "%+d" всегда печатает знак числа (+ или -).
    char tz[16];
    snprintf(tz, sizeof(tz), "UTC%+d", -DevCfg.TimeZone);
    setenv("TZ", tz, 1); // 1 — заменить, если переменная уже задана
    tzset();             // Библиотека времени перечитывает TZ
}

