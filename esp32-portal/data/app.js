// Emergency report form for the ESP32 LoRa node (served over HTTPS so GPS works).
//
// Talks to the node firmware (see ../PROTOCOL.md):
//   POST /api/send            body: {from, id, code, people, injured, lat, lon, acc, loc, name, text}
//   GET  /api/status?from=ID  ->   {node:{id, lora, clients}, messages:[{id, status}], replies:[{ref, seq, text}]}
(function () {
  'use strict';

  // ---- presets: code goes over LoRa, the centre maps it back to text ----
  var PRESETS = [
    { code: 'MED',  level: 'critical', title: 'Potrzebna pomoc medyczna', hint: 'Uraz, choroba, ból' },
    { code: 'UNC',  level: 'critical', title: 'Osoba nieprzytomna',       hint: 'Nie reaguje, nie oddycha' },
    { code: 'TRP',  level: 'critical', title: 'Jestem uwięziony',          hint: 'Zasypany, zablokowany' },
    { code: 'FIR',  level: 'critical', title: 'Pożar',                     hint: 'Ogień lub dym' },
    { code: 'FLD',  level: 'urgent',   title: 'Zalanie',                   hint: 'Woda wzbiera' },
    { code: 'EVA',  level: 'urgent',   title: 'Potrzebna ewakuacja',       hint: 'Nie mogę wyjść sam' },
    { code: 'SUP',  level: 'urgent',   title: 'Brak wody, jedzenia, leków', hint: 'Zapasy się kończą' },
    { code: 'MIS',  level: 'urgent',   title: 'Zaginiona osoba',           hint: 'Szukam kogoś bliskiego' },
    { code: 'SAFE', level: 'info',     title: 'Jestem bezpieczny',         hint: 'Informacja dla bliskich' },
    { code: 'OTH',  level: 'info',     title: 'Inne',                      hint: 'Opisz w wiadomości' }
  ];

  // Byte budgets keep the whole LoRa packet under the SX1278 limit of 255 bytes. Same as firmware.
  var LIMITS = { loc: 60, name: 30, text: 100 };

  var STATUS_LABEL = {
    sending: 'Przekazywanie…',
    queued:  'Czeka na nadanie',
    sent:    'Nadano radiem',
    ack:     'Odebrane w centrum',
    failed:  'Nie dotarło'
  };

  var GPS_GOOD_M = 50;          // accuracy considered good
  var POLL_MS = 4000;
  var STORE_KEY = 'sos.v2';

  var $ = function (id) { return document.getElementById(id); };
  var enc = new TextEncoder();
  var byteLen = function (s) { return enc.encode(s).length; };

  // ---------------- state ----------------
  var state = load() || { deviceId: newDeviceId(), nextId: 1, messages: [] };
  var selected = null;
  var gps = null;               // {lat, lon, acc, ts}
  var nodeOnline = false;

  function newDeviceId() {
    var a = new Uint8Array(2);
    crypto.getRandomValues(a);
    return Array.prototype.map.call(a, function (b) { return ('0' + b.toString(16)).slice(-2); }).join('').toUpperCase();
  }
  function load() {
    try { return JSON.parse(localStorage.getItem(STORE_KEY)); } catch (e) { return null; }
  }
  function save() {
    try { localStorage.setItem(STORE_KEY, JSON.stringify(state)); } catch (e) { /* storage may be blocked */ }
  }

  // ---------------- GPS ----------------
  var watchId = null;

  function setGps(stateName, title, detail, retry) {
    $('gps').dataset.state = stateName;
    $('gps-title').textContent = title;
    $('gps-detail').textContent = detail;
    $('gps-retry').hidden = !retry;
  }

  function startGps() {
    if (!window.isSecureContext || !navigator.geolocation) {
      setGps('error', 'GPS niedostępny na tej stronie',
             'Wróć do strony sieci SIEĆ AWARYJNA i stuknij „Otwórz formularz zgłoszenia” albo wpisz w przeglądarce 192.168.4.1', false);
      return;
    }
    if (watchId !== null) navigator.geolocation.clearWatch(watchId);
    setGps('wait', 'Ustalanie pozycji…', 'Zezwól stronie na dostęp do lokalizacji, gdy telefon zapyta.', false);
    watchId = navigator.geolocation.watchPosition(onPosition, onGpsError,
      { enableHighAccuracy: true, maximumAge: 10000, timeout: 30000 });
  }

  function onPosition(p) {
    var next = { lat: p.coords.latitude, lon: p.coords.longitude, acc: Math.round(p.coords.accuracy), ts: Date.now() };
    // Keep a more precise fix unless it is getting old.
    if (gps && next.acc > gps.acc * 1.5 && Date.now() - gps.ts < 30000) return;
    gps = next;
    var where = gps.lat.toFixed(5) + ', ' + gps.lon.toFixed(5) + ' · dokładność ±' + gps.acc + ' m';
    if (gps.acc <= GPS_GOOD_M) setGps('ok', 'Pozycja ustalona', where, false);
    else setGps('weak', 'Pozycja przybliżona', where + '. Podejdź do okna lub wyjdź na zewnątrz.', false);
    if ($('form-error').dataset.gps) setError('');
  }

  function onGpsError(e) {
    if (e.code === 1) {
      setGps('error', 'Brak zgody na lokalizację',
             'Stuknij ikonę obok adresu strony, wybierz Uprawnienia lub Lokalizacja i zezwól. Potem stuknij „Spróbuj ponownie”.', true);
    } else if (e.code === 2) {
      setGps('error', 'Nie można ustalić pozycji',
             'Włącz lokalizację (GPS) w ustawieniach telefonu i stuknij „Spróbuj ponownie”.', true);
    } else if (!gps) {
      setGps('wait', 'Szukam sygnału GPS…', 'To może potrwać do minuty. Podejdź do okna lub wyjdź na zewnątrz.', false);
    }
  }

  $('gps-retry').addEventListener('click', startGps);

  // ---------------- presets ----------------
  function renderPresets() {
    var box = $('presets');
    PRESETS.forEach(function (p) {
      var b = document.createElement('button');
      b.type = 'button';
      b.className = 'preset';
      b.setAttribute('role', 'radio');
      b.setAttribute('aria-checked', 'false');
      b.dataset.code = p.code;
      b.dataset.level = p.level;
      b.innerHTML = '<strong></strong><small></small>';
      b.querySelector('strong').textContent = p.title;
      b.querySelector('small').textContent = p.hint;
      b.addEventListener('click', function () { selectPreset(p.code); });
      box.appendChild(b);
    });
  }
  function selectPreset(code) {
    selected = selected === code ? null : code;
    Array.prototype.forEach.call($('presets').children, function (b) {
      b.setAttribute('aria-checked', String(b.dataset.code === selected));
    });
    setError('');
  }
  function presetOf(code) {
    for (var i = 0; i < PRESETS.length; i++) if (PRESETS[i].code === code) return PRESETS[i];
    return PRESETS[PRESETS.length - 1];
  }

  // ---------------- counters & byte meters ----------------
  function clampInput(input) {
    var min = +input.min, max = +input.max, v = parseInt(input.value, 10);
    if (isNaN(v)) v = min;
    input.value = Math.max(min, Math.min(max, v));
  }
  document.querySelectorAll('[data-step]').forEach(function (btn) {
    btn.addEventListener('click', function () {
      var input = $(btn.dataset.step);
      input.value = (parseInt(input.value, 10) || 0) + +btn.dataset.dir;
      clampInput(input);
      if (input.id === 'people') syncInjuredMax();
    });
  });
  ['people', 'injured'].forEach(function (id) {
    $(id).addEventListener('change', function () { clampInput($(id)); syncInjuredMax(); });
  });
  function syncInjuredMax() {
    $('injured').max = $('people').value;
    clampInput($('injured'));
  }

  function meter(id) {
    var left = LIMITS[id] - byteLen($(id).value.trim());
    var el = $(id + '-bytes');
    el.textContent = left >= 0 ? 'zostało ' + left : 'za długie o ' + (-left);
    el.classList.toggle('over', left < 0);
    return left >= 0;
  }
  Object.keys(LIMITS).forEach(function (id) {
    $(id).addEventListener('input', function () { meter(id); });
    meter(id);
  });

  // ---------------- form ----------------
  function setError(msg, isGps) {
    $('form-error').textContent = msg;
    if (isGps) $('form-error').dataset.gps = '1'; else delete $('form-error').dataset.gps;
  }

  $('sos-form').addEventListener('submit', function (e) {
    e.preventDefault();
    var text = $('text').value.trim();

    if (!selected && !text) { setError('Wybierz rodzaj zgłoszenia albo napisz wiadomość.'); return; }
    if (selected === 'OTH' && !text) { setError('Opisz sytuację w polu „Twoja wiadomość”.'); $('text').focus(); return; }
    if (!gps) {
      setError('Czekam na pozycję GPS. Bez niej służby cię nie znajdą.', true);
      $('gps-card').scrollIntoView({ behavior: 'smooth', block: 'start' });
      return;
    }
    if (!meter('loc') || !meter('name') || !meter('text')) { setError('Skróć tekst oznaczony na czerwono.'); return; }
    setError('');

    var msg = {
      id: state.nextId++,
      code: selected || 'OTH',
      people: +$('people').value,
      injured: +$('injured').value,
      lat: +gps.lat.toFixed(5),
      lon: +gps.lon.toFixed(5),
      acc: Math.min(gps.acc, 9999),
      loc: $('loc').value.trim(),
      name: $('name').value.trim(),
      text: text,
      ts: Date.now(),
      status: 'sending',
      reply: null,
      replySeq: 0
    };
    state.messages.unshift(msg);
    save();
    renderHistory();
    send(msg);

    // Keep place and name: the next report usually comes from the same spot.
    $('text').value = '';
    meter('text');
    selectPreset(null);
    lockSend(8);
    $('history-card').scrollIntoView({ behavior: 'smooth', block: 'start' });
  });

  // Short cooldown against double taps and flooding the radio channel.
  function lockSend(seconds) {
    var btn = $('send-btn'), left = seconds;
    btn.disabled = true;
    var tick = function () {
      if (left <= 0) { btn.disabled = false; btn.textContent = 'Wyślij zgłoszenie'; return; }
      btn.textContent = 'Wysłano. Kolejne za ' + left-- + ' s';
      setTimeout(tick, 1000);
    };
    tick();
  }

  // ---------------- transport ----------------
  function send(m) {
    setStatus(m, 'sending');
    fetch('/api/send', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        from: state.deviceId, id: m.id, code: m.code, people: m.people, injured: m.injured,
        lat: m.lat, lon: m.lon, acc: m.acc, loc: m.loc, name: m.name, text: m.text
      })
    })
      .then(function (r) { return r.json(); })
      .then(function (res) {
        if (!res || !res.ok) throw new Error(res && res.error || 'send failed');
        setStatus(m, res.status || 'queued');
      })
      .catch(function () {
        setStatus(m, 'failed');
        toast('Nie udało się przekazać zgłoszenia do węzła. Sprawdź, czy jesteś połączony z siecią BHL-SOS.');
      });
  }

  function poll() {
    fetch('/api/status?from=' + encodeURIComponent(state.deviceId), { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(applyStatus)
      .catch(function () {
        nodeOnline = false;
        setNode('bad', 'Brak połączenia z węzłem');
      });
  }

  function applyStatus(s) {
    var node = s.node || {};
    nodeOnline = true;
    if (node.lora === false) setNode('bad', 'Węzeł ' + (node.id || '') + ' · radio nie działa');
    else setNode('ok', 'Węzeł ' + (node.id || '') + ' · radio gotowe');

    var known = {};
    (s.messages || []).forEach(function (u) {
      known[u.id] = true;
      var m = find(u.id);
      if (m && m.status !== u.status && m.status !== 'sending') setStatus(m, u.status);
    });
    // The node forgot a report (restart): let the user send it again.
    state.messages.forEach(function (m) {
      if (!known[m.id] && (m.status === 'queued' || m.status === 'sent') && Date.now() - m.ts > 10000) setStatus(m, 'failed');
    });
    (s.replies || []).forEach(function (r) {
      var m = find(r.ref);
      if (m && r.seq !== m.replySeq) {
        m.reply = { text: r.text, ts: Date.now() };
        m.replySeq = r.seq;
        m.status = 'ack';
        save();
        renderHistory();
        toast('Nowa odpowiedź z centrum');
        if (navigator.vibrate) navigator.vibrate([200, 100, 200]);
      }
    });
  }

  function find(id) {
    for (var i = 0; i < state.messages.length; i++) if (state.messages[i].id === id) return state.messages[i];
    return null;
  }
  function setStatus(m, status) {
    m.status = status;
    save();
    renderHistory();
  }

  // ---------------- rendering ----------------
  function setNode(level, text) {
    $('node-dot').className = 'dot ' + level;
    $('node-text').textContent = text;
  }

  function time(ts) {
    var d = new Date(ts);
    return ('0' + d.getHours()).slice(-2) + ':' + ('0' + d.getMinutes()).slice(-2);
  }

  function renderHistory() {
    var list = $('history');
    list.innerHTML = '';
    $('history-card').hidden = state.messages.length === 0;

    state.messages.forEach(function (m) {
      var li = document.createElement('li');
      li.className = 'msg';

      var head = document.createElement('div');
      head.className = 'msg-head';
      var title = document.createElement('span');
      title.className = 'msg-title';
      title.textContent = presetOf(m.code).title;
      var badge = document.createElement('span');
      badge.className = 'badge ' + m.status;
      badge.textContent = STATUS_LABEL[m.status] || m.status;
      head.appendChild(title);
      head.appendChild(badge);
      li.appendChild(head);

      var body = document.createElement('div');
      body.className = 'msg-body';
      var parts = ['GPS ' + m.lat.toFixed(5) + ', ' + m.lon.toFixed(5) + ' (±' + m.acc + ' m)'];
      if (m.loc) parts.push(m.loc);
      parts.push('osób: ' + m.people + ', rannych: ' + m.injured);
      if (m.text) parts.push('„' + m.text + '”');
      body.textContent = parts.join(' · ');
      li.appendChild(body);

      var t = document.createElement('div');
      t.className = 'msg-time';
      t.textContent = 'Wysłane ' + time(m.ts) + ' · nr ' + m.id;
      li.appendChild(t);

      if (m.status === 'failed') {
        var retry = document.createElement('button');
        retry.type = 'button';
        retry.className = 'retry';
        retry.textContent = 'Wyślij ponownie';
        retry.addEventListener('click', function () { send(m); });
        li.appendChild(retry);
      }

      if (m.reply) {
        var rep = document.createElement('div');
        rep.className = 'reply';
        rep.innerHTML = '<div class="reply-from"></div><div class="reply-text"></div>';
        rep.firstChild.textContent = 'Centrum kryzysowe · ' + time(m.reply.ts);
        rep.lastChild.textContent = m.reply.text;
        li.appendChild(rep);
      }

      list.appendChild(li);
    });
  }

  var toastTimer;
  function toast(text) {
    var el = $('toast');
    el.textContent = text;
    el.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { el.hidden = true; }, 4000);
  }

  // ---------------- start ----------------
  $('device-id').textContent = state.deviceId;
  save();
  renderPresets();
  renderHistory();
  syncInjuredMax();
  startGps();
  poll();
  setInterval(poll, POLL_MS);
})();
