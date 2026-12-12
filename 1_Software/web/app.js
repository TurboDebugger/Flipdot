// =========================================================================
// Веб-интерфейс табло Flipdot — логика страницы index.html.
// Дизайн «Ночной щиток» (NightPanel Kit v1.0, эталон — Привратник v4.2).
// Каркас (связь, шапка, меню, чипы, Сеть, Устройство, OTA) взят из starter/app.js
// кита; места под табло помечены «Flipdot».
// =========================================================================
//
// КАК ЭТО УСТРОЕНО:
//   1. Страница открывает WebSocket ws://<устройство>/ws. Прошивка раз в секунду
//      присылает статус {Time, Data, Net, IP, Heap, Uptime, Er_*, поля табло,
//      погоды и курсов}, страница шлёт команды {command:'/Имя', data:{...}}.
//   2. Настройки страница берёт HTTP-запросами: /FlipConfig.json (экраны и
//      настройки табло), /NetConfig.json, /DeviceConfig.json.
//   3. ДЕМО: если открыть index.html с диска (file://) или добавить ?demo к адресу,
//      устройство не нужно — данные берутся из DEMO ниже. Удобно сверять вид.
//
// ПОЛЕЗНЫЕ СЛОВА:
//   const x = ...      — постоянная;  let x = ... — переменная
//   x => x + 1         — короткая запись функции: «взять x, вернуть x + 1»
//   async / await      — «подожди ответа от устройства, потом продолжай»
//   a ? b : c          — «если a, то b, иначе c»;  x ?? y — «x, а если пусто — y»
// =========================================================================

(() => {
    'use strict';

    // =====================================================================
    // Утилиты
    // =====================================================================
    const $ = (s, r = document) => r.querySelector(s);
    const $$ = (s, r = document) => Array.from(r.querySelectorAll(s));
    const sleep = ms => new Promise(r => setTimeout(r, ms));
    const pad2 = n => String(n).padStart(2, '0');

    // h('button', {class:'btn', onclick: f}, 'Текст') — создать элемент.
    // Текст вставляется как текст (не HTML), поэтому «<b>» в данных ничего не сломает.
    function h(tag, props, ...kids) {
        const e = document.createElement(tag);
        if (props) for (const [k, v] of Object.entries(props)) {
            if (k === 'class') e.className = v;
            else if (k.startsWith('on')) e.addEventListener(k.slice(2), v);
            else if (v !== false && v != null) e.setAttribute(k, v === true ? '' : v);
        }
        for (const c of kids.flat()) if (c != null && c !== false) e.append(c);
        return e;
    }
    function debounce(fn, ms) { let t; return (...a) => { clearTimeout(t); t = setTimeout(() => fn(...a), ms); }; }

    // toast('текст', 'ok' | 'err' | 'warn', мс) — всплывающее сообщение
    // (компьютер — сверху по центру, телефон — снизу над панелью вкладок).
    let toastTimer;
    function toast(msg, type = 'ok', ms = 2600) {
        const t = $('#toast');
        t.textContent = msg;
        t.className = 'toast show ' + type;
        clearTimeout(toastTimer);
        toastTimer = setTimeout(() => { t.className = 'toast'; }, ms);
    }
    // Менять текст, только если он изменился (меньше перерисовок раз в секунду)
    function setText(el, text) { if (el.textContent !== text) el.textContent = text; }

    function download(name, text, mime) {
        const url = URL.createObjectURL(new Blob([text], { type: mime }));
        const a = h('a', { href: url, download: name });
        document.body.append(a); a.click(); a.remove();
        setTimeout(() => URL.revokeObjectURL(url), 2000);
    }

    // Длина текста в байтах (как считает прошивка: русская буква = 2 байта)
    const bytes = s => new TextEncoder().encode(s).length;
    const TEXT_MAX = 150;

    // =====================================================================
    // ДЕМО-режим: тестовые данные вместо устройства (Flipdot)
    // =====================================================================
    const DEMO_ON = location.protocol === 'file:' || /[?&]demo\b/.test(location.search);
    // Кадр «ПН 03.11.2026» — 60 колонок по байту (так его шлёт прошивка)
    const DEMO_FRAME = '7f01017f007f0808087f0000003e5149453e002141454b31004000427f4000427f400040004261514946003e5149453e004261514946003c4a494930';
    const DEMO_SCREENS = [['{LEFT}{TIME}{RIGHT}{TEMP}°', 10, 1], ['{CENTER}{DAY} {DD}.{MM}.{YYYY}', 5, 1], ['{LEFT}USD{RIGHT}{USD}{USD+}', 5, 1],
        ['{CENTER}СЕГОДНЯ {MIN}…{MAX}°', 6, 1], ['{CENTER}{WEATHER} {POP}%', 5, 1], ['{CENTER}ОТКРЫТО', 10, 0], ['{CENTER}УЧЁТ', 10, 0], ['', 6, 0]];
    const DEMO = {
        '/DeviceConfig.json': { NTP_On: 1, TimeZone: 3, Firmware: 'v2.4.0-03.11.26', ResetReason: 'Включение питания' },
        '/NetConfig.json': {
            Net_DHCP_On: 1, Net_IP: '192.168.1.57', Net_SN: '255.255.255.0', Net_GW: '192.168.1.1', Net_DNS_Mode: 0, Net_DNS: '192.168.1.1', Net_DNS2: '',
            WiFi_SSID: 'Shop-WiFi', WiFi_Password: '********', WiFi_AP_SSID: 'Flipdot', WiFi_AP_Password: '********',
            Syslog_On: 0, Syslog_Server: '192.168.1.10', Syslog_Port: 514,
        },
        '/GetSSID.json': { 'Shop-WiFi': -52, 'Neighbor': -71, 'Guest': -83 },
        '/FlipConfig.json': {
            ver: 1, screens: DEMO_SCREENS.map(([text, sec, on], i) => ({ text, sec, on, days: i === 5 ? 31 : 127, from: i === 5 ? '09:00' : '00:00', to: i === 5 ? '21:00' : '00:00' })),
            trig: { on: 1, map: [1, 2, 0, 3, 4, 7, 5, 6] }, work: { on: 1, from: '07:00', to: '23:00', days: 127 },
            led: { on: 1, from: '18:00', to: '06:00', pct: 80 }, weather: { on: 1, lat: '55.7558', lon: '37.6173', api: '********' },
            cur: { on: 1, codes: ['USD', 'EUR', 'CNY', '', '', '', '', ''] }, disp: { pulse: 1000, refresh: 60 },
        },
    };
    let demoN = 0;
    const demoStatus = () => {
        const n = new Date();
        return {
            Time: pad2(n.getHours()) + ':' + pad2(n.getMinutes()) + ':' + pad2(n.getSeconds()),
            Data: pad2(n.getDate()) + '.' + pad2(n.getMonth() + 1) + '.' + n.getFullYear(),
            Net: 1, IP: '192.168.1.57', Heap: 188416, Uptime: 273600 + demoN++, Signal: -52, WDrops: 0, WReason: 0, StGap: 1200,
            Er_I2C: 0, Er_GW: 0, Er_DNS: 0, Er_NTP: 0, Er_Bat: 0, Er_Weather: 0, Er_Cur: 0,
            Run: 1, Night: 0, Trig: 0, Led: 1, Frame: DEMO_FRAME, FMode: 5, FScreen: 1, FTrig: -1,
            W_On: 1, W_Ok: 1, W_Temp: 5, W_Hum: 78, W_Wind: 3, W_Press: 748, W_Id: 803, W_City: 'Москва', W_Time: '12:30',
            W_D0: { mn: 2, mx: 7, pop: 40, wd: 6, id: 500 }, W_D1: { mn: -1, mx: 4, pop: 10, wd: 4, id: 802 },
            C_On: 1, C_Date: '03.11.2026', Cur: [{ c: 'USD', v: '92.15', p: '91.73' }, { c: 'EUR', v: '99.80', p: '99.97' }, { c: 'CNY', v: '12.70', p: '12.70' }],
        };
    };

    // =====================================================================
    // HTTP — запросы к устройству
    // =====================================================================
    // api('/адрес') — запрос с таймаутом. 401 → страница входа.
    async function api(url, opts = {}, timeout = 10000) {
        if (DEMO_ON) {
            const d = DEMO[url];
            if (d === undefined) throw new Error('demo: нет ' + url);
            return { ok: true, status: 200, json: async () => d, text: async () => (typeof d === 'string' ? d : JSON.stringify(d)) };
        }
        const ctl = new AbortController();
        const timer = setTimeout(() => ctl.abort(), timeout);
        try {
            const r = await fetch(url, { cache: 'no-store', ...opts, signal: ctl.signal });
            if (r.status === 401 || (r.redirected && r.url.includes('auth-page'))) {
                location.href = '/auth-page';
                throw new Error('auth');
            }
            if (!r.ok) throw new Error('HTTP ' + r.status);
            return r;
        } finally {
            clearTimeout(timer);
        }
    }
    // ESP32 бывает занят — ждём до 20 с и повторяем один раз.
    // Большие файлы грузить ПО ОЧЕРЕДИ (await), а не параллельно: память ESP32 мала.
    async function getRetry(url, read) {
        try {
            return await read(await api(url, {}, 20000));
        } catch (e) {
            if (e.message === 'auth') throw e;
            await sleep(1000);
            return await read(await api(url, {}, 20000));
        }
    }
    const getJSON = url => getRetry(url, r => r.json());

    // =====================================================================
    // WebSocket — постоянная связь. Переподключается сам; команды не копятся.
    // =====================================================================
    const WS = { sock: null, open: false, last: 0, t0: 0, retry: 0, timer: null, streak: 0 };
    let isAlive = false, everAlive = false, offlineAt = 0;
    let wsDrops = 0;   // сколько раз пропадала связь веба (для строки диагностики Wi-Fi)

    function wsConnect() {
        clearTimeout(WS.timer);
        if (DEMO_ON) {   // демо: статус раз в секунду из demoStatus(), ответы на команды
            WS.open = true;
            WS.sock = {
                readyState: 1, close() { },
                send(m) {
                    const j = JSON.parse(m), c = j.command.slice(1);
                    if (c === 'FlipRender') setTimeout(() => onWS({ render: j.data.text ? DEMO_FRAME : '', id: j.data.id }), 50);
                    else setTimeout(() => onWS({ status: 'ok', command: c }), 200);
                },
            };
            const tick = () => { WS.last = Date.now(); onWS(demoStatus()); };
            tick(); setInterval(tick, 1000);
            return;
        }
        const s = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws');
        WS.sock = s;
        WS.t0 = Date.now();
        s.onopen = () => { if (WS.sock === s) { WS.open = true; WS.retry = 0; WS.last = Date.now(); WS.streak = 0; } };
        s.onmessage = e => {
            const now = Date.now();
            if (now - WS.last > 2500) WS.streak = 0;
            WS.last = now;
            let d;
            try { d = JSON.parse(e.data); } catch { return; }
            onWS(d);
        };
        // Закрылось — повтор через 0.5, 1, 2, 4, 5, 5... с
        s.onclose = () => {
            if (WS.sock !== s) return;
            WS.open = false;
            WS.streak = 0;
            WS.timer = setTimeout(wsConnect, Math.min(500 * 2 ** Math.min(WS.retry++, 4), 5000));
            // Устройство не пускает WebSocket без входа — проверяем обычным запросом (401 → вход)
            if (WS.retry === 3) api('/DeviceConfig.json').catch(() => { });
        };
        s.onerror = () => s.close();
    }

    // Команда уходит, только если связь есть сейчас. Копить нельзя: команда,
    // нажатая давно, не должна сработать после восстановления связи.
    // quiet = true — без сообщения (фоновые запросы, например предпросмотр).
    function wsSend(command, data, quiet) {
        if (!(WS.open && WS.sock && WS.sock.readyState === 1)) {
            if (!quiet) toast('Нет связи с устройством — команда не отправлена', 'err', 3500);
            return false;
        }
        WS.sock.send(JSON.stringify(data ? { command, data } : { command }));
        return true;
    }

    // Ответ {status:'ok', command:'Имя'} → фраза в toast
    const ACK = {
        BTS: 'Время синхронизировано',
        SetPassword: 'Пароль изменён. Войдите с новым паролем',
        OtherConfig: 'Настройки сохранены',
        NetConfig: 'Сетевые настройки сохранены',
        Reboot: 'Устройство перезагружается…',
        TestSyslog: 'Тестовое сообщение отправлено',
        // Flipdot
        FlipRun: 'Табло работает',
        FlipStop: 'Табло остановлено',
        FlipTest: 'Тест табло',
        WeatherNow: 'Запрашиваю погоду',
        CurrencyNow: 'Запрашиваю курсы',
        // FlipPreview — подсказку показывает сама кнопка
    };

    function onWS(d) {
        if ('Time' in d) { onStatus(d); return; }            // ежесекундный статус
        if ('render' in d) { onRender(d); return; }          // картинка предпросмотра (Flipdot)
        if (d.status === 'ok' && d.command) {
            if (ACK[d.command]) toast(ACK[d.command]);
            // Плашку «перезагрузите» показываем, только если устройство ответило reboot: 1
            if (d.command === 'NetConfig') { $('#netNote').hidden = !d.reboot; setDirty(SAVE_BTNS.net, false); }
            if (d.command === 'OtherConfig') setDirty(SAVE_BTNS.dev, false);
            if (d.command === 'SetPassword') setTimeout(() => { location.href = '/auth-page'; }, 2000);
            return;
        }
        if (d.status === 'error') toast('Ошибка: ' + (d.message || 'неизвестная'), 'err', 4000);
    }

    // Режим «связь есть / нет»: плашка сверху, бледные карточки, выключенные кнопки.
    function setAlive(a) {
        isAlive = a;
        if (a) everAlive = true; else { offlineAt = Date.now(); if (everAlive) wsDrops++; }
        const b = $('#offline');
        b.hidden = a;
        b.classList.toggle('wait', !everAlive);   // ещё не было связи — янтарная, потеряли — красная
        setText(b, !everAlive ? 'Подключение к устройству…' : 'Нет связи с устройством. Показаны последние полученные данные.');
        document.body.classList.toggle('stale', !a);
        for (const id of CMD_BUTTONS) if (!cooling.has(id)) $(id).disabled = !a;
        $('#btnSync').disabled = !a;
    }

    // Раз в секунду: статус не приходил 6 с — связи нет (по Wi-Fi пакеты иногда
    // задерживаются на 2–3 с). Полосу снимаем, только когда связь стабильна
    // (несколько статусов подряд, не раньше 8 с) — без мигания.
    // Вкладка в фоне — браузер «усыпляет» страницу; это не обрыв, не проверяем.
    document.addEventListener('visibilitychange', () => { if (!document.hidden && WS.open) WS.last = Date.now(); });
    setInterval(() => {
        if (document.hidden) return;
        const fresh = WS.open && Date.now() - WS.last < 6000;
        if (!fresh) WS.streak = 0;
        let a = isAlive;
        if (!fresh) a = false;
        else if (!isAlive) a = (!everAlive && WS.streak >= 1) || (Date.now() - offlineAt >= 8000 && WS.streak >= 3);
        if (a !== isAlive) setAlive(a);
        if (WS.sock && !DEMO_ON) {
            if (WS.open && !fresh) WS.sock.close();
            if (WS.sock.readyState === 0 && Date.now() - WS.t0 > 5000) WS.sock.close();
        }
    }, 1000);
    document.addEventListener('visibilitychange', () => {
        if (document.visibilityState === 'visible' && !isAlive && WS.sock && WS.sock.readyState > 1) { clearTimeout(WS.timer); wsConnect(); }
    });
    window.addEventListener('online', () => { if (!isAlive && WS.sock && WS.sock.readyState > 1) wsConnect(); });

    // =====================================================================
    // Статус: карточка «Система», часы, температура
    // =====================================================================
    // Индикаторы ошибок [ключ, подпись]. Прошивка шлёт Er_<ключ>: 1 ошибка, 0 норма.
    // «Погода» и «Курсы» серые («откл.»), когда выключены в настройках.
    const LED_ERR = [['I2C', 'Шина I2C'], ['Bat', 'Батарея часов'], ['GW', 'Шлюз'], ['DNS', 'Интернет'], ['NTP', 'Время NTP'],
    ['Weather', 'Погода'], ['Cur', 'Курсы ЦБ']];
    const LED_WARN = new Set(['Bat']);   // эти при «1» горят янтарным, а не красным
    // Flipdot: состояние табло [поле статуса, подпись]. 1 — зелёный «вкл.», 0 — серый «откл.»
    const LED_PROJ = [['Run', 'Табло работает'], ['Night', 'Вне расписания'], ['Trig', 'Переключатель'], ['Led', 'Подсветка']];

    const LED = {}, REF = {};

    // Каждый индикатор — в двух местах: строка в «Системе» (компьютер)
    // и таблетка под вкладкой «Табло» (#ledsChips, телефон).
    function buildLeds() {
        for (const [k, label] of [...LED_ERR.map(([k, l]) => ['Er_' + k, l]), ...LED_PROJ]) {
            const dot = h('span', { class: 'dot' }), em = h('em', null, '—'), chip = h('span', { class: 'dot' });
            $('#ledsErr').append(h('div', { class: 'srow' }, dot, h('span', null, label), em));
            $('#ledsChips').append(h('span', { class: 'pill' }, chip, label));
            LED[k] = { dot, em, chip };
        }
    }
    const LED_TEXT = { g: 'OK', r: 'ошибка', w: 'внимание', n: 'откл.' };
    function setLed(key, cls, text) {
        const l = LED[key];
        const t = text || LED_TEXT[cls];
        if (l.dot.dataset.c === cls && l.em.textContent === t) return;
        l.dot.dataset.c = cls;
        l.dot.className = l.chip.className = 'dot ' + (cls === 'n' ? '' : cls);
        l.em.className = cls;
        l.em.textContent = t;
    }

    // «03.11.2026» → «Вторник, 3 ноября» (над названием вкладки)
    const WEEKDAYS = ['Воскресенье', 'Понедельник', 'Вторник', 'Среда', 'Четверг', 'Пятница', 'Суббота'];
    const MONTHS = ['января', 'февраля', 'марта', 'апреля', 'мая', 'июня', 'июля', 'августа', 'сентября', 'октября', 'ноября', 'декабря'];
    function dayLabel(data) {
        const m = /^(\d{2})\.(\d{2})\.(\d{4})$/.exec(data || '');
        if (!m) return data || '';
        const dt = new Date(+m[3], +m[2] - 1, +m[1]);
        return WEEKDAYS[dt.getDay()] + ', ' + (+m[1]) + ' ' + MONTHS[+m[2] - 1];
    }
    function fmtUptime(s) {
        const d = Math.floor(s / 86400), hh = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
        return (d ? d + ' д ' : '') + (d || hh ? hh + ' ч ' : '') + (d || hh || m ? m + ' мин ' : '') + (s % 60) + ' с';
    }
    // Сигнал Wi-Fi 4 палочками
    function level(rssi) { return rssi >= -55 ? 4 : rssi >= -70 ? 3 : rssi >= -80 ? 2 : rssi >= -90 ? 1 : 0; }
    function barsEl(rssi) { const e = h('span', { class: 'bars' }, h('i'), h('i'), h('i'), h('i')); drawBars(e, rssi); return e; }
    function drawBars(el, rssi) {
        const n = level(rssi), cls = n >= 3 ? 'good' : n === 2 ? 'fair' : 'weak';
        $$('i', el).forEach((b, i) => { const c = i < n ? cls : 'off'; if (b.className !== c) b.className = c; });
    }

    // Статус раз в секунду (broadcastStatus в HTTP.cpp)
    function onStatus(d) {
        WS.streak++;
        setText(REF.time, d.Time || '--:--:--');
        setText(REF.date, dayLabel(d.Data));

        // Тип сети и IP — только метка в карточке TCP/IP (в шапке их нет)
        if (d.Net != null) {
            const name = ['Ethernet', 'Wi-Fi', 'Точка доступа'][d.Net] || '—';
            setText(REF.netTag, '● ' + name + (d.IP ? ' · ' + d.IP : ''));
            REF.netTag.className = 'tag ' + (d.Net === 2 ? 'w' : 'g');
        }
        for (const [k] of LED_ERR) {
            if ((k === 'Weather' && !d.W_On) || (k === 'Cur' && !d.C_On)) { setLed('Er_' + k, 'n'); continue; }
            setLed('Er_' + k, d['Er_' + k] === 1 ? (LED_WARN.has(k) ? 'w' : 'r') : 'g');
        }
        for (const [k] of LED_PROJ) setLed(k, d[k] === 1 ? 'g' : 'n', d[k] === 1 ? 'вкл.' : 'откл.');

        onFlipStatus(d);

        if (Number.isFinite(d.Uptime)) setText(REF.uptime, fmtUptime(d.Uptime));
        if (Number.isFinite(d.Heap)) setText(REF.heap, String(Math.round(d.Heap / 1024)));
        if (Number.isFinite(d.Signal)) drawBars(REF.wifiBars, d.Signal);
        showWifiDiag(d);
        retryRenders();   // предпросмотры, на которые ещё не пришёл ответ
    }

    // Диагностика Wi-Fi на вкладке «Сеть»: сигнал числом, обрывы с роутером
    // (считает прошивка) и обрывы веба (считает страница). Коды причин —
    // из драйвера ESP32 (wifi_err_reason_t), здесь самые частые.
    const WIFI_REASONS = { 2: 'роутер сбросил вход', 4: 'роутер перестал отвечать', 8: 'отключились сами',
        15: 'не прошёл обмен ключами (пароль или слабый сигнал)', 200: 'пропал сигнал роутера',
        201: 'роутер не найден', 202: 'неверный пароль', 205: 'не удалось подключиться' };
    function showWifiDiag(d) {
        if (!Number.isFinite(d.WDrops)) return;
        let t = d.Signal > -100 ? 'Сигнал ' + d.Signal + ' dBm' + (d.Signal < -75 ? ' (слабый)' : '') : 'Не подключено к роутеру';
        t += ' · обрывов Wi-Fi: ' + d.WDrops;
        if (d.WDrops && d.WReason) t += ' (последний: ' + (WIFI_REASONS[d.WReason] || 'код ' + d.WReason) + ')';
        t += ' · обрывов веба: ' + wsDrops;
        if (Number.isFinite(d.StGap)) t += ' · пауза статуса до ' + (d.StGap / 1000).toFixed(1) + ' с';
        setText($('#wifiDiag'), t);
    }

    // =====================================================================
    // Вкладки: текущая хранится в адресе после # — работают «Назад» и F5
    // =====================================================================
    // [имя, заголовок, подпись на телефоне (≤ 7 букв), SVG 24×24 (stroke)].
    const TABS = [
        ['main', 'Табло', 'Табло', '<rect x="2" y="7" width="20" height="10" rx="2"/><path d="M6 10v4M10 10v4M14 10v4M18 10v4"/>'],
        ['screens', 'Экраны', 'Экраны', '<rect x="3" y="4" width="18" height="6" rx="1.5"/><rect x="3" y="14" width="18" height="6" rx="1.5"/>'],
        ['flip', 'Настройки', 'Настр.', '<path d="M4 7h10M18 7h2M4 17h4M12 17h8"/><circle cx="16" cy="7" r="2"/><circle cx="10" cy="17" r="2"/>'],
        ['net', 'Сеть', 'Сеть', '<path d="M2 9a15 15 0 0 1 20 0M5 13a10 10 0 0 1 14 0M8.5 16.5a5 5 0 0 1 7 0"/><circle cx="12" cy="20" r="1"/>'],
        ['dev', 'Устройство', 'Устр.', '<circle cx="12" cy="12" r="3"/><path d="M12 2v3M12 19v3M2 12h3M19 12h3M5 5l2 2M17 17l2 2M5 19l2-2M17 7l2-2"/>'],
    ];
    const TAB_ALIAS = { other: 'dev' };   // старые закладки (#other) → новая вкладка
    // Что загрузить при открытии вкладки. «Экраны» и «Настройки» — один FlipConfig.json.
    const loaders = { main: () => loadMain(), screens: () => loadFlip(), flip: () => loadFlip(), net: () => loadNet(), dev: () => loadDev() };

    function buildNav() {
        const icon = p => '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">' + p + '</svg>';
        for (const [host, short] of [['#nav', false], ['#bnav', true]]) {
            for (const [name, title, s, ico] of TABS) {
                const a = h('a', { href: '#' + name, 'data-tab': name });
                a.innerHTML = icon(ico);
                a.append(short ? s : title);
                $(host).append(a);
            }
        }
    }
    function showTab(name) {
        name = TAB_ALIAS[name] || name;
        if (!loaders[name]) name = TABS[0][0];
        for (const [t] of TABS) $('#tab-' + t).hidden = t !== name;
        $$('[data-tab]').forEach(b => {
            b.classList.toggle('on', b.dataset.tab === name);
            if (b.dataset.tab === name) b.setAttribute('aria-current', 'page'); else b.removeAttribute('aria-current');
        });
        setText($('#tabTitle'), TABS.find(t => t[0] === name)[1]);
        loaders[name]();
    }

    // =====================================================================
    // Flipdot: картинка табло на canvas и предпросмотр текста
    // =====================================================================
    // Кадр — 120 hex-символов: 60 колонок по байту, бит 0 — верхняя точка.
    // Жёлтый кружок — точка показана, тёмный — убрана. Фон даёт CSS (.board).
    function drawBoard(cv, hex) {
        const ctx = cv.getContext('2d');
        const W = cv.width, H = cv.height, p = W / 61.5, r = p * 0.38;
        const ox = p * 1.25, oy = (H - p * 7) / 2 + p / 2;
        ctx.clearRect(0, 0, W, H);
        for (let c = 0; c < 60; c++) {
            const b = hex ? (parseInt(hex.substr(c * 2, 2), 16) || 0) : 0;
            for (let y = 0; y < 7; y++) {
                const on = (b >> y) & 1;
                ctx.fillStyle = on ? '#ffd84a' : '#161d2b';
                ctx.shadowColor = 'rgba(255,216,74,.55)';
                ctx.shadowBlur = on ? p * 0.5 : 0;
                ctx.beginPath();
                ctx.arc(ox + c * p, oy + y * p, r, 0, 2 * Math.PI);
                ctx.fill();
            }
        }
        ctx.shadowBlur = 0;
    }

    // Текст рисует САМА прошивка (команда /FlipRender), поэтому картинка в браузере
    // точно совпадает с табло. Табло при этом не трогается. Ответ — {render:'<hex>', id}.
    // Нет связи или ответ потерялся — canvas остаётся в renderTodo, и retryRenders()
    // (из onStatus, раз в секунду) пошлёт запрос снова.
    let renderSeq = 0;
    const renderWait = {};
    const renderTodo = new Map();
    function requestRender(cv, text) {
        if (!cv.dataset.drawn) { drawBoard(cv, ''); cv.dataset.drawn = 1; }
        renderTodo.set(cv, { text, sent: 0 });
        sendRender(cv);
    }
    function sendRender(cv) {
        const job = renderTodo.get(cv);
        const id = ++renderSeq;
        cv.dataset.want = id;          // рисуем только самый свежий ответ для этого canvas
        renderWait[id] = cv;
        if (wsSend('/FlipRender', { text: job.text, id }, true)) job.sent = Date.now();
        else delete renderWait[id];
    }
    function retryRenders() { for (const [cv, job] of renderTodo) if (Date.now() - job.sent > 3000) sendRender(cv); }
    function onRender(d) {
        const cv = renderWait[d.id];
        delete renderWait[d.id];
        if (cv && Number(cv.dataset.want) === d.id) { drawBoard(cv, d.render); renderTodo.delete(cv); }
    }

    // =====================================================================
    // Flipdot: вкладка «Табло» — что показывает табло, погода, курсы
    // =====================================================================
    // Режимы табло (FlipModeEnum в Flip.h, по порядку) и цвет метки:
    // работает — зелёный, стоп/тест/предпросмотр — янтарный, вне расписания/пусто — серый
    const MODES = ['Тест', 'Предпросмотр', 'Стоп', 'Вне расписания', 'Переключатель', 'Карусель', 'Пусто'];
    const MODE_TAG = ['w', 'w', 'w', '', 'g', 'g', ''];
    let lastFrame = null;

    // Погода по коду OpenWeather: [значок, словами]
    function weatherName(id) {
        if (id >= 200 && id <= 232) return ['⛈️', 'Гроза'];
        if (id >= 300 && id <= 321) return ['🌦️', 'Морось'];
        if (id >= 500 && id <= 501) return ['🌦️', 'Небольшой дождь'];
        if (id >= 502 && id <= 531) return ['🌧️', 'Дождь'];
        if (id >= 600 && id <= 622) return ['🌨️', 'Снег'];
        if (id >= 701 && id <= 781) return ['🌫️', 'Туман'];
        if (id === 801) return ['🌤️', 'Малооблачно'];
        if (id === 802) return ['⛅', 'Облачно'];
        if (id === 803 || id === 804) return ['☁️', 'Пасмурно'];
        return ['☀️', 'Ясно'];
    }
    const sign = t => (t > 0 ? '+' : t < 0 ? '−' : '') + Math.abs(t);   // +5, −3, 0
    const kv = (k, v, extra) => h('div', { class: 'kv' }, h('span', null, k), h('b', { class: 'num' }, v, extra || null));

    function onFlipStatus(d) {
        if (d.Frame && d.Frame !== lastFrame) { lastFrame = d.Frame; drawBoard($('#boardLive'), d.Frame); }
        setText(REF.mode, '● ' + (MODES[d.FMode] ?? '—'));
        REF.mode.className = 'tag ' + (MODE_TAG[d.FMode] ?? '');
        $('#btnStop').classList.toggle('on', d.FMode === 2);   // «Стоп» нажат — кнопка янтарная
        // Номера экранов: текущий — зелёный, выключенные в настройках — бледные
        $$('#scrChips .chip').forEach((c, i) => {
            c.classList.toggle('on', i === d.FScreen);
            c.disabled = !!CFG && !Number(CFG.screens?.[i]?.on);
        });
        setText($('#trigNow'), d.FTrig >= 0 ? 'положение P' + d.FTrig : 'ни один вход не замкнут');
        $$('#trigMap .tm-row').forEach((r, i) => r.classList.toggle('cur', i === d.FTrig));

        // --- Погода: крупно температура, плашки «Сегодня» / «Завтра», ниже строки ---
        const wi = $('#wInfo');
        const key = JSON.stringify([d.W_On, d.W_Temp, d.W_Id, d.W_Hum, d.W_Press, d.W_Wind, d.W_City, d.W_Time, d.W_Ok, d.Er_Weather, d.W_D0, d.W_D1]);
        if (wi.dataset.key !== key) {
            wi.dataset.key = key;
            setText($('#wTitle'), 'Погода' + (d.W_City ? ' · ' + d.W_City : ''));
            const empty = t => h('div', { class: 'empty' }, t);
            if (!d.W_On) wi.replaceChildren(empty('Выключена (вкладка «Настройки»)'));
            else if (d.W_Temp == null) wi.replaceChildren(empty(d.Er_Weather ? 'Запрос не удался — проверьте координаты и ключ' : 'Ждём первые данные…'));
            else {
                const [ico, name] = weatherName(d.W_Id);
                const day = (title, f) => h('div', { class: 'step' },
                    h('b', null, f ? (f.mn === f.mx ? sign(f.mn) : sign(f.mn) + '…' + sign(f.mx)) + '°' : '—'),
                    h('span', null, title + (f ? ' · ☔ ' + f.pop + '%' : '')));
                wi.replaceChildren(
                    h('div', { class: 'wnow' }, h('div', { class: 'big' }, sign(d.W_Temp), h('small', null, '°C')),
                        h('div', { class: 'sub' }, h('b', null, ico + ' ' + name),
                            'обновлено в ' + d.W_Time + (d.W_Ok ? '' : ' (устарело)') + (d.Er_Weather ? ' · запрос не удался' : ''))),
                    h('div', { class: 'steps' }, day('сегодня', d.W_D0), day('завтра', d.W_D1)),
                    kv('Влажность', d.W_Hum + ' %'), kv('Давление', d.W_Press + ' мм'), kv('Ветер', d.W_Wind + ' м/с'));
            }
        }

        // --- Курсы: код, курс, изменение к прошлому курсу ЦБ (метка) ---
        const ci = $('#cInfo');
        const ckey = JSON.stringify([d.C_On, d.Cur, d.Er_Cur, d.C_Date]);
        if (ci.dataset.key !== ckey) {
            ci.dataset.key = ckey;
            const cd = $('#cDate');
            cd.hidden = !(d.C_On && d.Cur?.length);
            setText(cd, d.C_Date || '');
            const empty = t => h('div', { class: 'empty' }, t);
            if (!d.C_On) ci.replaceChildren(empty('Выключены (вкладка «Настройки»)'));
            else if (!d.Cur || !d.Cur.length) ci.replaceChildren(empty(d.Er_Cur ? 'Запрос не удался' : 'Ждём первые данные…'));
            else ci.replaceChildren(...d.Cur.map(x => {
                const diff = x.v - x.p, up = diff > 0.00001, down = diff < -0.00001;
                return kv(x.c, x.v, h('span', { class: 'tag' + (up ? ' g' : down ? ' r' : '') },
                    (up ? '▲ ' : down ? '▼ ' : '= ') + Math.abs(diff).toFixed(2)));
            }), ...(d.Er_Cur ? [h('p', { class: 'hint' }, 'Последний запрос не удался')] : []));
        }

        // В шапке — погода с улицы (датчика в табло нет)
        const has = d.W_On && d.W_Temp != null;
        setText(REF.temp, has ? sign(d.W_Temp) + '°' : '—');
        setText(REF.hum, has && d.W_Hum != null ? d.W_Hum + '%' : '');
    }

    // Открыли вкладку «Табло»: картинка придёт со статусом сама,
    // настройки экранов нужны, чтобы показать, какие экраны выключены
    function loadMain() {
        if (lastFrame) drawBoard($('#boardLive'), lastFrame);
        loadFlip();
    }

    // =====================================================================
    // Flipdot: вкладки «Экраны» и «Настройки» — одни настройки на две вкладки
    // =====================================================================
    // Настройки приходят одним JSON (/FlipConfig.json) и сохраняются целиком
    // (POST /FlipConfig). «Сохранить» на обеих вкладках сохраняет всё сразу.
    const DAYS = ['ПН', 'ВТ', 'СР', 'ЧТ', 'ПТ', 'СБ', 'ВС'];
    // Валюты ЦБ РФ для выбора (как в старой прошивке), не больше 8
    const CURRENCIES = [['USD', 'Доллар США'], ['EUR', 'Евро'], ['GBP', 'Фунт стерлингов'], ['CNY', 'Юань'],
        ['JPY', 'Иена'], ['CHF', 'Швейцарский франк'], ['AUD', 'Австралийский доллар'], ['AZN', 'Азербайджанский манат'],
        ['DZD', 'Алжирский динар'], ['AMD', 'Армянский драм'], ['BHD', 'Бахрейнский динар'], ['BYN', 'Белорусский рубль'],
        ['BOB', 'Боливиано'], ['BRL', 'Бразильский реал'], ['HUF', 'Венгерский форинт'], ['VND', 'Вьетнамский донг'],
        ['HKD', 'Гонконгский доллар'], ['GEL', 'Грузинский лари'], ['DKK', 'Датская крона'], ['AED', 'Дирхам ОАЭ'],
        ['EGP', 'Египетский фунт'], ['INR', 'Индийская рупия'], ['IDR', 'Индонезийская рупия'], ['IRR', 'Иранский риал'],
        ['KZT', 'Казахстанский тенге'], ['CAD', 'Канадский доллар'], ['QAR', 'Катарский риал'], ['KGS', 'Киргизский сом'],
        ['CUP', 'Кубинское песо'], ['MDL', 'Молдавский лей'], ['MNT', 'Монгольский тугрик'], ['NGN', 'Нигерийская найра'],
        ['NZD', 'Новозеландский доллар'], ['NOK', 'Норвежская крона'], ['OMR', 'Оманский риал'], ['PLN', 'Польский злотый'],
        ['SAR', 'Саудовский риял'], ['RON', 'Румынский лей'], ['XDR', 'СДР'], ['SGD', 'Сингапурский доллар'],
        ['TJS', 'Таджикский сомони'], ['THB', 'Таиландский бат'], ['BDT', 'Бангладешская така'], ['TRY', 'Турецкая лира'],
        ['TMT', 'Туркменский манат'], ['UZS', 'Узбекский сум'], ['UAH', 'Украинская гривна'], ['CZK', 'Чешская крона'],
        ['SEK', 'Шведская крона'], ['ETB', 'Эфиопский быр'], ['RSD', 'Сербский динар'], ['ZAR', 'Южноафриканский рэнд'],
        ['KRW', 'Вона Республики Корея'], ['MMK', 'Мьянманский кьят']];
    const CUR_MAX = 8;

    const curChecked = () => $$('#cList input:checked').map(c => c.value);
    // После каждой галочки: счётчик, запрет выбрать больше 8, токены валют
    function curChanged() {
        const sel = curChecked();
        setText($('#cCount'), String(sel.length));
        $$('#cList input').forEach(c => { c.disabled = !c.checked && sel.length >= CUR_MAX; });
        buildTokens();
    }
    // Код, которого нет в списке (вписан вручную в старой прошивке), добавляется в конец
    function setCurrencies(codes) {
        for (const code of codes) if (code && !$('#cur_' + code)) addCurRow(code, '');
        $$('#cList input').forEach(c => { c.checked = codes.includes(c.value); });
        curChanged();
    }
    // Чип валюты: галочка внутри, название — подсказкой при наведении
    function addCurRow(code, name) {
        $('#cList').append(h('label', { class: 'chip num', title: name || null },
            h('input', { type: 'checkbox', id: 'cur_' + code, value: code, onchange: curChanged }), code));
    }

    // Кнопки-токены. Токены валют строятся из выбранных валют.
    const TOKENS_BASE = [
        ['{LEFT}', 'дальше — влево'], ['{CENTER}', 'по центру'], ['{RIGHT}', 'вправо'],
        ['{TIME}', 'часы ЧЧ:ММ'], ['{SS}', 'секунды'], ['{DD}', 'число'], ['{MM}', 'месяц числом'],
        ['{YYYY}', 'год'], ['{DAY}', 'ПН..ВС'], ['{MON}', 'ЯНВ..ДЕК'],
        ['{TEMP}', 'температура'], ['{FEELS}', 'ощущается'], ['{HUM}', 'влажность'],
        ['{WIND}', 'ветер м/с'], ['{PRESS}', 'давление мм'], ['{WEATHER}', 'значок погоды'],
        ['{MIN}', 'мин. температура сегодня'], ['{MAX}', 'макс. температура сегодня'],
        ['{POP}', 'вероятность осадков сегодня, %'], ['{WMAX}', 'макс. ветер сегодня, м/с'],
        ['{WDAY}', 'значок погоды на сегодня'],
        ['{MIN2}', 'мин. температура завтра'], ['{MAX2}', 'макс. температура завтра'],
        ['{POP2}', 'вероятность осадков завтра, %'], ['{WMAX2}', 'макс. ветер завтра, м/с'],
        ['{WDAY2}', 'значок погоды на завтра'],
    ];
    const TOKENS_SIGNS = [['°', 'градус'], ['₽', 'рубль'], ['€', 'евро'], ['↑', 'вверх'], ['↓', 'вниз']];
    function buildTokens() {
        const cur = curChecked().flatMap(c => [['{' + c + '}', 'курс ' + c], ['{' + c + '+}', 'стрелка курса ' + c]]);
        $('#tokens').replaceChildren(...[...TOKENS_BASE, ...cur, ...TOKENS_SIGNS].map(([t, hint]) => h('button', {
            class: 'chip num', type: 'button', title: hint,
            onclick: () => insertAtCursor(lastTextEl || $('#s0_text'), t),
        }, t)));
    }

    let CFG = null;          // последние настройки с устройства (или сохранённые)
    let lastTextEl = null;   // последнее поле текста, где стоял курсор (для токенов)

    function insertAtCursor(el, s) {
        const a = el.selectionStart ?? el.value.length, b = el.selectionEnd ?? a;
        el.value = el.value.slice(0, a) + s + el.value.slice(b);
        el.focus();
        el.selectionStart = el.selectionEnd = a + s.length;
        el.dispatchEvent(new Event('input'));
    }

    // 8 карточек экранов, номера экранов на «Табло», валюты, входы переключателя.
    // Вызывается один раз из init().
    function buildFlip() {
        const host = $('#screens');
        for (let i = 0; i < 8; i++) {
            const p = 's' + i + '_';
            const text = h('input', { class: 'inp num scr-text', id: p + 'text', placeholder: 'Текст с токенами', autocomplete: 'off', 'aria-label': 'Текст экрана ' + (i + 1) });
            const cv = h('canvas', { class: 'board', id: p + 'cv', width: 720, height: 90, 'aria-label': 'Предпросмотр экрана ' + (i + 1) });
            const draw = debounce(() => requestRender(cv, text.value), 300);
            // Слишком длинный текст подсвечивается красным (сохранить не даст collectFlip)
            text.addEventListener('input', () => { text.classList.toggle('invalid', bytes(text.value) > TEXT_MAX); draw(); });
            // Дни недели — чипы с галочкой внутри (id галочек: s0_d0 ... s7_d6)
            const days = DAYS.map((dn, k) => h('label', { class: 'chip' }, h('input', { type: 'checkbox', id: p + 'd' + k }), dn));
            const on = h('input', { type: 'checkbox', id: p + 'on', 'aria-label': 'Экран ' + (i + 1) + ' включён' });
            const card = h('div', { class: 'card scr-card' },
                h('div', { class: 'card-head' }, h('span', { class: 'lbl' }, 'Экран ' + (i + 1)), h('label', { class: 'sw' }, on, h('i'))),
                h('label', { class: 'f' }, h('span', null, 'Текст'), text),
                cv,
                h('div', { class: 'scr-row' },
                    h('label', { class: 'f' }, h('span', null, 'Секунд'), h('input', { class: 'inp num', type: 'number', min: 1, max: 255, id: p + 'sec' })),
                    h('label', { class: 'f' }, h('span', null, 'С'), h('input', { class: 'inp num', type: 'time', id: p + 'from' })),
                    h('label', { class: 'f' }, h('span', null, 'До'), h('input', { class: 'inp num', type: 'time', id: p + 'to' }))),
                h('div', { class: 'scr-foot' }, h('div', { class: 'chips' }, days),
                    h('button', { class: 'btn sm', type: 'button', onclick: () => { if (wsSend('/FlipPreview', { text: text.value })) toast('Экран ' + (i + 1) + ' на табло на 2 минуты'); } }, 'На табло')));
            // Выключенный экран — карточка бледнее
            const dim = () => card.classList.toggle('off', !on.checked);
            on.addEventListener('change', dim);
            card.dim = dim;
            host.append(card);
            $('#scrChips').append(h('button', { class: 'chip num', type: 'button', tabindex: -1 }, String(i + 1)));
        }
        for (const [code, name] of CURRENCIES) addCurRow(code, name);
        curChanged();
        $('#trigMap').append(...Array.from({ length: 8 }, (_, i) => h('label', { class: 'tm-row' }, 'P' + i,
            h('select', { class: 'inp num', id: 'tm' + i }, h('option', { value: -1 }, '—'),
                ...Array.from({ length: 8 }, (_, k) => h('option', { value: k }, String(k + 1)))))));
        document.addEventListener('focusin', e => {
            if (e.target.classList?.contains('scr-text') || e.target.id === 'quickText') lastTextEl = e.target;
        });
    }

    function fillFlip(c) {
        const set = (id, v) => { const el = $('#' + id); if (el) el.value = v ?? ''; };
        const chk = (id, v) => { const el = $('#' + id); if (el) el.checked = !!Number(v); };
        (c.screens || []).slice(0, 8).forEach((s, i) => {
            const p = 's' + i + '_';
            set(p + 'text', s.text);
            set(p + 'sec', s.sec ?? 6);
            set(p + 'from', s.from || '00:00');
            set(p + 'to', s.to || '00:00');
            chk(p + 'on', s.on);
            const days = s.days ?? 127;
            for (let k = 0; k < 7; k++) $('#' + p + 'd' + k).checked = !!(days & (1 << k));
            $('#' + p + 'text').dispatchEvent(new Event('input'));   // проверка длины и предпросмотр
            $('#' + p + 'on').closest('.scr-card').dim();
        });
        // Режим работы. Настройки до v2.5.0 («ночной режим» — когда НЕ работает) переводим в обратное окно
        const n = c.work || (c.night ? { on: c.night.on, from: c.night.to || '07:00', to: c.night.from || '23:00', days: 127 } : {});
        const t = c.trig || {}, l = c.led || {}, w = c.weather || {}, cu = c.cur || {}, d = c.disp || {};
        chk('trigOn', t.on);
        (t.map || []).forEach((v, i) => set('tm' + i, v));
        chk('workOn', n.on); set('workFrom', n.from || '07:00'); set('workTo', n.to || '23:00');
        for (let k = 0; k < 7; k++) $('#wd' + k).checked = !!((n.days ?? 127) & (1 << k));
        chk('ledOn', l.on); set('ledFrom', l.from || '18:00'); set('ledTo', l.to || '06:00'); set('ledPct', l.pct ?? 50);
        setText($('#ledPctVal'), String(l.pct ?? 50));
        chk('wOn', w.on); set('wLat', w.lat); set('wLon', w.lon); set('wApi', w.api);
        chk('cOn', cu.on);
        setCurrencies((cu.codes || []).filter(Boolean));
        set('pulseUs', d.pulse ?? 1000); set('refreshMin', d.refresh ?? 60);
    }

    // Собрать поля обеих вкладок. check = false — без проверок (экспорт).
    function collectFlip(check = true) {
        const v = id => $('#' + id).value;
        const num = (id, def) => { const x = parseInt(v(id), 10); return Number.isFinite(x) ? x : def; };
        const on = id => $('#' + id).checked ? 1 : 0;
        const screens = [];
        for (let i = 0; i < 8; i++) {
            const p = 's' + i + '_';
            const text = v(p + 'text');
            if (check && bytes(text) > TEXT_MAX) {
                location.hash = 'screens';
                $('#' + p + 'text').focus();
                toast('Экран ' + (i + 1) + ': текст длиннее ' + TEXT_MAX + ' байт', 'err', 4000);
                return null;
            }
            let days = 0;
            for (let k = 0; k < 7; k++) if ($('#' + p + 'd' + k).checked) days |= 1 << k;
            screens.push({ text, sec: Math.min(255, Math.max(1, num(p + 'sec', 6))), on: on(p + 'on'), days,
                from: v(p + 'from') || '00:00', to: v(p + 'to') || '00:00' });
        }
        return {
            ver: 1,
            screens,
            // Режим «держать», пустое положение — чёрное табло (в вебе не настраивается)
            trig: { on: on('trigOn'), map: Array.from({ length: 8 }, (_, i) => num('tm' + i, -1)), mode: 0, sec: CFG?.trig?.sec ?? 10, idle: 1 },
            work: { on: on('workOn'), from: v('workFrom') || '07:00', to: v('workTo') || '23:00',
                days: [0, 1, 2, 3, 4, 5, 6].reduce((m, k) => m | ($('#wd' + k).checked ? 1 << k : 0), 0) },
            led: { on: on('ledOn'), from: v('ledFrom') || '18:00', to: v('ledTo') || '06:00', pct: num('ledPct', 50) },
            weather: { on: on('wOn'), lat: v('wLat').trim(), lon: v('wLon').trim(), api: v('wApi').trim() },
            cur: { on: on('cOn'), codes: Array.from({ length: CUR_MAX }, (_, i) => curChecked()[i] || '') },
            disp: { pulse: num('pulseUs', 1000), refresh: num('refreshMin', 60) },
        };
    }

    // Загрузить при первом открытии одной из вкладок. Повторно не грузим,
    // чтобы при переходе между вкладками не пропали несохранённые правки.
    async function loadFlip() {
        if (CFG) return;
        try {
            CFG = await getJSON('/FlipConfig.json');
            fillFlip(CFG);
        } catch (e) {
            if (e.message !== 'auth') toast('Не удалось загрузить настройки табло', 'err');
        }
    }

    async function saveFlip() {
        if (!CFG) { toast('Настройки ещё не загружены', 'warn'); return; }
        const d = collectFlip();
        if (!d) return;
        if (DEMO_ON) { CFG = d; setDirty(SAVE_BTNS.flip, false); toast('Настройки табло сохранены'); return; }
        try {
            const r = await fetch('/FlipConfig', { method: 'POST', cache: 'no-store',
                headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(d) });
            if (r.status === 401) { location.href = '/auth-page'; return; }
            const j = await r.json().catch(() => ({}));
            if (r.ok) { CFG = d; setDirty(SAVE_BTNS.flip, false); toast('Настройки табло сохранены'); }
            else toast('Ошибка: ' + (j.message || 'HTTP ' + r.status), 'err', 5000);
        } catch {
            toast('Нет связи с устройством — не сохранено', 'err', 4000);
        }
    }

    // Экспорт: текущие поля в файл. Ключ OpenWeather устройство не отдаёт —
    // в файле будет маска ********, при импорте на это же табло ключ сохранится.
    function exportFlip() { download('flipdot-config.json', JSON.stringify(collectFlip(false), null, 2), 'application/json'); }

    // Старый ScoreboardConfig.json (прошивка 11.03.2026) → новый формат.
    function convertOld(o) {
        const c = structuredClone(CFG || {});
        c.screens = [];
        for (let i = 1; i <= 8; i++) {
            const s = o['Screens-' + i] || ['', 6, 0];
            c.screens.push({ text: String(s[0] ?? ''), sec: Number(s[1]) || 6, on: s[2] ? 1 : 0, days: 127, from: '00:00', to: '00:00' });
        }
        c.trig = { ...(c.trig || {}), on: o.Triger ? 1 : 0 };
        // Старая прошивка писала 0..100 прямо в 8-битный ШИМ (0..255): пересчитываем
        c.led = { ...(c.led || {}), on: o.LED_On ? 1 : 0, from: o.LED_Start || '18:00', to: o.LED_Finish || '06:00',
            pct: Math.round((Number(o.PWM) || 0) * 100 / 255) };
        c.weather = { on: o.Weather_On ? 1 : 0, lat: String(o.Weather_lat ?? ''), lon: String(o.Weather_lon ?? ''), api: String(o.Weather_API ?? '') };
        c.cur = { on: o.Currency_On ? 1 : 0, codes: (o.Currency || []).slice(0, 8).map(String) };
        return c;
    }
    async function importFlip(file) {
        if (!CFG) { toast('Дождитесь загрузки настроек', 'warn'); return; }
        let j;
        try { j = JSON.parse(await file.text()); } catch { toast('Файл не похож на JSON', 'err'); return; }
        if (Array.isArray(j.screens)) {
            fillFlip({ ...CFG, ...j });
            toast('Файл загружен в поля. Проверьте и нажмите «Сохранить»', 'warn', 5000);
        } else if ('Screens-1' in j) {
            fillFlip(convertOld(j));
            // NTP и часовой пояс — на вкладке «Устройство»: отправляем сразу
            if ('NTP_On' in j || 'TimeZone' in j)
                wsSend('/OtherConfig', { ntp_on: j.NTP_On ? 1 : 0, timezone: Number(j.TimeZone ?? 3) });
            toast('Старые настройки загружены в поля. Проверьте и нажмите «Сохранить»', 'warn', 6000);
        } else toast('Это не файл настроек табло', 'err');
        setDirty(SAVE_BTNS.flip, true);
    }

    // =====================================================================
    // Сеть — эталон кита. У табло нет Telegram и почты: только Syslog.
    // id поля в index.html = имя в NetConfig.json = имя при сохранении /NetConfig.
    // =====================================================================
    const NET_TEXT = ['Net_IP', 'Net_SN', 'Net_GW', 'Net_DNS', 'Net_DNS2', 'WiFi_SSID', 'WiFi_Password', 'WiFi_AP_SSID', 'WiFi_AP_Password', 'Syslog_Server'];
    const NET_NUM = ['Net_DHCP_On', 'Net_DNS_Mode', 'Syslog_Port'];
    const NET_BOOL = ['Syslog_On'];
    const ipOk = v => /^\d{1,3}(\.\d{1,3}){3}$/.test(v) && v.split('.').every(n => Number(n) <= 255);

    function netEl(id) {
        const el = $('#' + id);
        if (!el) console.warn('Нет поля с id="' + id + '" в index.html');
        return el;
    }
    async function loadNet() {
        try {
            const c = await getJSON('/NetConfig.json');
            for (const id of NET_TEXT) { const el = netEl(id); if (el) el.value = c[id] ?? ''; }
            for (const id of NET_NUM) { const el = netEl(id); if (el) el.value = c[id] ?? ''; }
            for (const id of NET_BOOL) { const el = netEl(id); if (el) el.checked = c[id] === 1 || c[id] === true; }
            const sp = netEl('Syslog_Port');
            if (sp && !sp.value) sp.value = 514;
            syncDhcp();
        } catch (e) {
            if (e.message !== 'auth') toast('Не удалось загрузить сетевые настройки', 'err');
        }
    }
    // DHCP — поля IP/маски/шлюза серые. Статический IP — DNS только «вручную».
    function syncDhcp() {
        const dhcp = $('#Net_DHCP_On').value === '1';
        for (const id of ['Net_IP', 'Net_SN', 'Net_GW']) $('#' + id).disabled = dhcp;
        const mode = $('#Net_DNS_Mode');
        if (!dhcp) mode.value = '1';
        mode.disabled = !dhcp;
        const dnsAuto = dhcp && mode.value === '0';
        for (const id of ['Net_DNS', 'Net_DNS2']) $('#' + id).disabled = dnsAuto;
        syncChips($('#Net_DHCP_On'));
        syncChips(mode);
    }

    // ЧИПЫ вместо выпадающего списка. Значение хранит <select hidden>, сразу после
    // него ставится <div class="chips">. Клик по чипу → select.value + событие change.
    function chipify(sel) {
        const box = h('div', { class: 'chips' });
        for (const o of sel.options) box.append(h('button', {
            class: 'chip', type: 'button', 'data-v': o.value,
            onclick: () => { if (sel.disabled) return; sel.value = o.value; sel.dispatchEvent(new Event('change', { bubbles: true })); syncChips(sel); },
        }, o.dataset.short || o.textContent));
        sel.after(box);
        syncChips(sel);
    }
    function syncChips(sel) {
        const box = sel.nextElementSibling;
        if (!box || !box.classList.contains('chips')) return;
        $$('.chip', box).forEach(c => { c.classList.toggle('on', c.dataset.v === sel.value); c.disabled = sel.disabled; });
    }

    // Ошибка в поле: открыть вкладку, где оно лежит, подсветить красным, toast.
    function netFail(id, msg) {
        const el = $('#' + id);
        const sec = el.closest('section');
        if (sec && sec.hidden) location.hash = sec.id.slice(4);
        el.classList.add('invalid');
        el.focus();
        toast(msg, 'err', 3500);
        return null;
    }
    function collectNet() {
        $$('#tab-net .invalid').forEach(e => e.classList.remove('invalid'));
        const d = {};
        const v = id => { const el = netEl(id); return el ? el.value : ''; };
        d.Net_DHCP_On = Number(v('Net_DHCP_On'));
        d.Net_DNS_Mode = d.Net_DHCP_On ? Number(v('Net_DNS_Mode')) : 1;
        if (!d.Net_DHCP_On) for (const id of ['Net_IP', 'Net_SN', 'Net_GW'])
            if (!ipOk(v(id).trim())) return netFail(id, 'Введите корректный IP-адрес');
        if (d.Net_DNS_Mode) {
            if (!ipOk(v('Net_DNS').trim())) return netFail('Net_DNS', 'Введите корректный IP-адрес DNS');
            const d2 = v('Net_DNS2').trim();
            if (d2 && !ipOk(d2)) return netFail('Net_DNS2', 'Введите корректный IP-адрес или оставьте поле пустым');
        }
        const s = v('Syslog_Port').trim(), port = s === '' ? 514 : Number(s);
        if (!Number.isInteger(port) || port < 1 || port > 65535) return netFail('Syslog_Port', 'Неверный порт Syslog (1–65535)');
        d.Syslog_Port = port;
        if (netEl('Syslog_On')?.checked && !ipOk(v('Syslog_Server').trim())) return netFail('Syslog_Server', 'Для Syslog нужен IP-адрес сервера');
        for (const id of NET_TEXT) d[id] = /Pass/.test(id) ? v(id) : v(id).trim();
        for (const id of NET_BOOL) { const el = netEl(id); d[id] = el && el.checked ? 1 : 0; }
        return d;
    }
    function saveNet() { const d = collectNet(); if (d) wsSend('/NetConfig', d); }
    function rebootDevice() { if (confirm('Перезагрузить устройство?')) wsSend('/Reboot'); }

    // ----- поиск Wi-Fi сетей -----
    // Устройство сканирует несколько секунд: пока отвечает {status:'scanning'},
    // спрашиваем снова каждые 1.5 с (до 12 раз). Ответ: { "ИмяСети": -60, ... }
    let wifiSel = null, wifiTimer = null;
    const dWifi = $('#dWifi');
    function openWifi() { wifiSel = null; dWifi.showModal(); wifiScan(0); }
    async function wifiScan(tries) {
        const list = $('#netList');
        clearTimeout(wifiTimer);
        const say = t => list.replaceChildren(h('div', { class: 'msg' }, t));
        if (tries === 0) say('Сканирование…');
        try {
            const d = await getJSON('/GetSSID.json');
            if (!dWifi.open) return;
            if (d.status === 'scanning') {
                if (tries >= 12) say('Сканирование заняло слишком много времени');
                else wifiTimer = setTimeout(() => wifiScan(tries + 1), 1500);
                return;
            }
            if (d.status === 'timeout') { say('Таймаут сканирования'); return; }
            const items = Object.entries(d).filter(([, v]) => typeof v === 'number').sort((a, b) => b[1] - a[1]);
            if (!items.length) {
                list.replaceChildren(h('div', { class: 'msg' }, 'Сети не найдены ',
                    h('button', { class: 'btn sm', type: 'button', onclick: () => wifiScan(0) }, 'Повторить')));
                return;
            }
            list.replaceChildren(...items.map(([ssid, rssi]) => h('button', {
                class: 'net-item', type: 'button',
                onclick: ev => { $$('.net-item', list).forEach(b => b.classList.remove('sel')); ev.currentTarget.classList.add('sel'); wifiSel = ssid; },
            }, h('span', null, ssid), barsEl(rssi))));
        } catch (e) {
            if (dWifi.open && e.message !== 'auth') say('Ошибка соединения');
        }
    }
    function wifiPick() {
        if (!wifiSel) { toast('Выберите сеть', 'warn'); return; }
        $('#WiFi_SSID').value = wifiSel;
        dWifi.close();
        setDirty(SAVE_BTNS.net, true);
        toast('Сеть выбрана: ' + wifiSel);
    }

    // =====================================================================
    // Устройство — эталон кита
    // =====================================================================
    // Переключатели [id в index.html, имя в DeviceConfig.json, имя при сохранении, по умолчанию]
    const TOGGLES = [
        ['NTP_On', 'NTP_On', 'ntp_on', 1],
    ];
    function showFw(c) {
        if (c.Firmware) { setText($('#fwVer'), c.Firmware); setText($('#fwShort'), c.Firmware.replace(/ - /, '-')); }
        if (c.ResetReason) setText($('#rstReason'), c.ResetReason);
    }
    async function loadDev() {
        try {
            const c = await getJSON('/DeviceConfig.json');
            for (const [id, key, , def] of TOGGLES) $('#' + id).checked = Number(c[key] ?? def) === 1;
            if (c.TimeZone !== undefined) $('#TimeZone').value = String(c.TimeZone);
            showFw(c);
        } catch (e) {
            if (e.message !== 'auth') toast('Не удалось загрузить настройки', 'err');
        }
    }
    function saveDev() {
        const d = { timezone: parseInt($('#TimeZone').value, 10) };
        for (const [id, , key] of TOGGLES) d[key] = $('#' + id).checked ? 1 : 0;
        wsSend('/OtherConfig', d);
    }
    function changePass() {
        const o = $('#passOld').value, n = $('#passNew').value, r = $('#passRep').value;
        if (!o) { toast('Введите текущий пароль', 'warn'); return; }
        if (n.length < 8) { toast('Новый пароль — не короче 8 символов', 'err'); return; }
        if (n !== r) { toast('Пароли не совпадают', 'err'); return; }
        if (wsSend('/SetPassword', { old: o, password: n })) for (const id of ['passOld', 'passNew', 'passRep']) $('#' + id).value = '';
    }

    // ----- OTA: прошивка и файловая система с полоской прогресса -----
    const FW_MAX = 0x640000;    // раздел приложения (16MB_2OTA_SPIFFS.csv) ≈ 6.25 МБ
    const FS_MAX = 0x360000;    // раздел файловой системы ≈ 3.4 МБ
    let otaBusy = false;
    function otaUpload(url, file) {
        return new Promise((resolve, reject) => {
            const x = new XMLHttpRequest();   // XHR, а не fetch: только он показывает прогресс отправки
            x.upload.onprogress = e => {
                if (!e.lengthComputable) return;
                const p = e.loaded / e.total * 100;
                $('#otaBar').value = p;
                $('#otaText').textContent = Math.round(p) + '%';
            };
            x.onload = () => x.status === 200 ? resolve() : reject(new Error('HTTP ' + x.status));
            x.onerror = () => reject(new Error('network'));
            x.ontimeout = () => reject(new Error('timeout'));
            x.timeout = 5 * 60 * 1000;
            x.open('POST', url);
            const fd = new FormData();
            fd.append('file', file);
            x.send(fd);
        });
    }
    async function waitDevice() {
        await sleep(4000);
        for (let t0 = Date.now(); Date.now() - t0 < 90000; await sleep(2000)) {
            try { await fetch('/auth-page', { cache: 'no-store' }); return true; } catch { }
        }
        return false;
    }
    async function runOta(kind) {
        if (otaBusy) return;
        const fw = kind === 'fw';
        const file = $(fw ? '#fwFile' : '#fsFile').files[0];
        if (!file) { toast('Выберите файл', 'warn'); return; }
        if (DEMO_ON) { toast('В демо-режиме обновление недоступно', 'warn'); return; }
        if (file.size > (fw ? FW_MAX : FS_MAX)) { toast('Файл больше раздела на устройстве', 'err', 4000); return; }
        if (fw) {
            // Прошивка ESP32 всегда начинается с байта 0xE9
            const b = new Uint8Array(await file.slice(0, 1).arrayBuffer());
            if (file.size < 100000 || b[0] !== 0xE9) { toast('Это не похоже на прошивку ESP32 (.bin приложения)', 'err', 4000); return; }
            if (!confirm('Обновить прошивку? Не отключайте питание до перезагрузки устройства.')) return;
        } else if (!confirm('Веб-страницы будут заменены целиком. Продолжить?')) return;
        otaBusy = true;
        for (const id of ['#fwGo', '#fsGo']) $(id).disabled = true;
        $('#otaProgress').hidden = false;
        $('#otaBar').value = 0;
        $('#otaText').textContent = '0%';
        try {
            await otaUpload(fw ? '/updateFirmware' : '/updateFilesystem', file);
            $('#otaText').textContent = 'Загружено. Устройство перезагружается…';
            toast('Файл загружен, устройство перезагружается…', 'warn', 5000);
            if (await waitDevice()) { toast('Устройство снова на связи'); await sleep(1200); location.reload(); }
            else toast('Устройство долго не отвечает. Проверьте питание и сеть.', 'err', 8000);
        } catch (e) {
            toast('Ошибка обновления (' + e.message + ')', 'err', 6000);
            $('#otaProgress').hidden = true;
        } finally {
            otaBusy = false;
            for (const id of ['#fwGo', '#fsGo']) $(id).disabled = false;
        }
    }

    // =====================================================================
    // Шапка, кнопки команд, несохранённые изменения
    // =====================================================================
    function syncTime() {
        const n = new Date();
        wsSend('/BTS', {
            Hours: n.getHours(), Minutes: n.getMinutes(), Seconds: n.getSeconds(),
            Date: n.getDate(), Month: n.getMonth() + 1, FullYear: n.getFullYear(), Day: n.getDay() || 7,
        });
    }

    // Кнопки «Сохранить» по вкладкам: зелёная обводка .dirty — есть несохранённое
    const SAVE_BTNS = { screens: ['#scrSave', '#flipSave'], flip: ['#scrSave', '#flipSave'], net: ['#netSave'], dev: ['#oSave'] };
    function setDirty(btns, on) { for (const b of btns) $(b).classList.toggle('dirty', on); }

    // Кнопка команды: отправить и заблокировать на 2.5 с (защита от двойного нажатия).
    // Без связи такие кнопки выключены (setAlive).
    const CMD_BUTTONS = [];
    const cooling = new Set();
    function cmdButton(sel, command) {
        const b = $(sel);
        CMD_BUTTONS.push(sel);
        b.addEventListener('click', () => {
            if (!wsSend(command)) return;
            cooling.add(sel);
            b.disabled = true;
            setTimeout(() => { cooling.delete(sel); b.disabled = !isAlive; }, 2500);
        });
    }

    // =====================================================================
    // Запуск
    // =====================================================================
    function init() {
        Object.assign(REF, {
            time: $('#tTime'), date: $('#tDate'), temp: $('#tTemp'), hum: $('#tHum'),
            netTag: $('#netTag'), heap: $('#heapFree'), uptime: $('#uptime'), mode: $('#boardMode'), wifiBars: barsEl(-100),
        });
        $('#wifiBars').append(REF.wifiBars);
        buildNav();
        buildLeds();
        buildFlip();
        chipify($('#Net_DHCP_On'));
        chipify($('#Net_DNS_Mode'));
        getJSON('/DeviceConfig.json').then(showFw).catch(() => { });

        for (let z = -12; z <= 14; z++) $('#TimeZone').append(h('option', { value: z }, 'UTC ' + (z > 0 ? '+' : '') + z));
        $('#TimeZone').value = '3';

        window.addEventListener('hashchange', () => showTab(location.hash.slice(1)));
        // Любая кнопка с data-close закрывает своё окно
        $$('dialog').forEach(d => d.addEventListener('click', e => { if (e.target.closest('[data-close]')) d.close(); }));
        dWifi.addEventListener('close', () => clearTimeout(wifiTimer));

        // Сеть
        $('#netSave').addEventListener('click', saveNet);
        $('#netReboot').addEventListener('click', rebootDevice);
        $('#nReboot').addEventListener('click', rebootDevice);
        $('#Net_DHCP_On').addEventListener('change', syncDhcp);
        $('#Net_DNS_Mode').addEventListener('change', syncDhcp);
        $('#wifiScan').addEventListener('click', openWifi);
        $('#wifiPick').addEventListener('click', wifiPick);
        $('#testSyslog').addEventListener('click', () => { if (wsSend('/TestSyslog')) toast('Тест использует сохранённые настройки', 'warn'); });
        // Глазок: показать/скрыть пароль в поле data-eye
        $$('[data-eye]').forEach(b => b.addEventListener('click', () => { const i = $('#' + b.dataset.eye); i.type = i.type === 'password' ? 'text' : 'password'; }));
        $$('.inp').forEach(i => i.addEventListener('input', () => { if (!i.classList.contains('scr-text')) i.classList.remove('invalid'); }));

        // Устройство: имя выбранного файла в рамке
        $$('.input-file input').forEach(i => {
            const span = i.nextElementSibling, hint = span.textContent;
            i.addEventListener('change', () => {
                span.textContent = i.files[0] ? i.files[0].name : hint;
                i.parentElement.classList.toggle('picked', !!i.files[0]);
            });
        });
        $('#oSave').addEventListener('click', saveDev);
        $('#oReboot').addEventListener('click', rebootDevice);
        $('#passGo').addEventListener('click', changePass);
        $('#fwGo').addEventListener('click', () => runOta('fw'));
        $('#fsGo').addEventListener('click', () => runOta('fs'));

        // Flipdot: вкладка «Табло»
        cmdButton('#btnRun', '/FlipRun');
        cmdButton('#btnStop', '/FlipStop');
        cmdButton('#btnTest', '/FlipTest');
        $('#wNow').addEventListener('click', () => wsSend('/WeatherNow'));
        $('#cNow').addEventListener('click', () => wsSend('/CurrencyNow'));
        const quickDraw = debounce(() => requestRender($('#quickPrev'), $('#quickText').value), 300);
        $('#quickText').addEventListener('input', quickDraw);
        $('#quickSend').addEventListener('click', () => {
            const t = $('#quickText').value;
            if (bytes(t) > TEXT_MAX) { toast('Текст длиннее ' + TEXT_MAX + ' байт', 'err'); return; }
            if (wsSend('/FlipPreview', { text: t })) toast('Текст на табло на 2 минуты');
        });
        drawBoard($('#boardLive'), null);
        drawBoard($('#quickPrev'), null);

        // Flipdot: вкладки «Экраны» и «Настройки»
        $('#scrSave').addEventListener('click', saveFlip);
        $('#flipSave').addEventListener('click', saveFlip);
        $('#cfgExport').addEventListener('click', exportFlip);
        $('#cfgImport').addEventListener('change', e => {
            const f = e.target.files[0];
            if (f) importFlip(f);
            e.target.value = '';   // чтобы тот же файл можно было выбрать ещё раз
        });
        $('#ledPct').addEventListener('input', () => setText($('#ledPctVal'), $('#ledPct').value));

        // Шапка: часы — синхронизировать время
        $('#btnSync').addEventListener('click', syncTime);

        // Несохранённые изменения: поменяли поле руками — у «Сохранить» зелёная обводка.
        // Изменения из кода (загрузка настроек) не считаются: у них isTrusted = false.
        for (const [tab, btns] of Object.entries(SAVE_BTNS)) {
            const mark = e => { if (e.isTrusted && !e.target.closest('.tab-actions')) setDirty(btns, true); };
            $('#tab-' + tab).addEventListener('input', mark);
            $('#tab-' + tab).addEventListener('change', mark);
            $('#tab-' + tab).addEventListener('click', e => { if (e.target.closest('.chips button.chip') && !e.target.closest('#tokens')) mark(e); });
        }

        window.addEventListener('beforeunload', e => { if (otaBusy) { e.preventDefault(); e.returnValue = ''; } });

        setAlive(false);
        wsConnect();
        showTab(location.hash.slice(1));
    }

    init();
})();
