// Emergency report form for the ESP32 LoRa node (served over HTTPS so GPS works).
//
// Talks to the node firmware (see ../PROTOCOL.md):
//   POST /api/send      {from, id, code, people, injured, lat?, lon?, acc?, loc, name, text}
//                       without lat/lon, loc (the address typed by the user) is required
//   GET  /api/status?from=ID -> {node:{id, lora, clients}, gen, messages:[{id, status, tries}],
//                                replies:[{ref, seq, text, seen}], followups:[{ref, n, status}]}
//                       gen: number of the last history reset in the centre; when it goes up, the
//                       page forgets its reports (otherwise it would send them to the node again)
//   POST /api/seen      {from, id, n}       reply n was shown to the user
//   POST /api/followup  {from, id, n, text} message n to the centre about report id; 404 if the node
//                                           does not know the report (the page then sends it again)
//
// Two views: the form, and the status of sent reports (sent -> on the way -> received -> reply) with a
// conversation thread. The node retries everything until the centre confirms it, so nothing here ever
// "fails". If the node forgot something (restart) or the phone could not reach it, the page resends it.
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

  // One radio packet carries the place, the name and the message: together at most TOTAL bytes
  // (Polish letters take 2). Each field also has its own cap (data-cap). Same limits as the firmware.
  var TOTAL = 170;   // = LIM_TOTAL on the beacon (room for the relay wrapper)
  var FOLLOW_CAP = 160;

  var GPS_GOOD_M = 50;          // accuracy considered good
  var POLL_MS = 4000;
  // Changing the key starts every phone with an empty history (and a new device id).
  var STORE_KEY = 'sos.v3';
  try { localStorage.removeItem('sos.v2'); } catch (e) {}
  var THEME_KEY = 'sos.theme';

  var $ = function (id) { return document.getElementById(id); };
  var enc = new TextEncoder();
  var byteLen = function (s) { return enc.encode(s).length; };

  // ---------------- state ----------------
  // gen: history reset number seen on the node; null = new page, take the node's number as it is.
  // Older pages have no gen: 0, so a reset made since then clears them too.
  var state = load() || { deviceId: newDeviceId(), nextId: 1, messages: [], gen: null };
  if (state.gen === undefined) state.gen = 0;
  var selected = null;
  var gps = null;               // {lat, lon, acc, ts}
  var manual = false;           // the user types the address instead of GPS
  var view = state.messages.length ? 'status' : 'form';
  var inflight = false;         // a POST /api/send or /api/followup is running
  var seenInflight = {};        // report id -> POST /api/seen running

  state.messages.forEach(function (m) {
    if (m.status === 'failed') m.status = 'sending';   // old pages: "failed" is simply still on its way
    if (!m.replies) m.replies = m.reply ? [{ seq: m.replySeq || 1, text: m.reply.text, ts: m.reply.ts }] : [];
    if (!m.followups) m.followups = [];
  });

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

  // Cut a string to at most max UTF-8 bytes without splitting a character.
  function cutBytes(s, max) {
    if (byteLen(s) <= max) return s;
    var out = '';
    for (var ch of s) {
      if (byteLen(out + ch) > max) break;
      out += ch;
    }
    return out;
  }

  // ---------------- night mode ----------------
  function applyTheme(t) {
    document.documentElement.dataset.theme = t;
    $('theme-btn').textContent = t === 'dark' ? '☀ Tryb dzienny' : '☾ Tryb nocny';
    $('theme-btn').setAttribute('aria-label', t === 'dark' ? 'Włącz tryb dzienny' : 'Włącz tryb nocny');
    var meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.content = t === 'dark' ? '#7f1d1d' : '#b91c1c';
  }
  $('theme-btn').addEventListener('click', function () {
    var t = document.documentElement.dataset.theme === 'dark' ? 'light' : 'dark';
    try { localStorage.setItem(THEME_KEY, t); } catch (e) {}
    applyTheme(t);
  });
  applyTheme(document.documentElement.dataset.theme || 'light');

  // ---------------- views ----------------
  function showView(v) {
    view = v;
    $('status-view').hidden = v !== 'status';
    $('sos-form').hidden = v !== 'form';
    $('back-btn').hidden = !state.messages.length;
    window.scrollTo(0, 0);
    updateBack();
  }
  $('new-btn').addEventListener('click', function () { showView('form'); });
  $('back-btn').addEventListener('click', function () { showView('status'); });

  // Back button in the form: one line about the newest report.
  function updateBack() {
    var m = state.messages[0];
    if (!m) return;
    $('back-status').textContent = 'Ostatnie: ' + presetOf(m.code).title + ' · ' +
      (m.replies.length ? 'jest odpowiedź' : m.status === 'ack' ? 'odebrane przez centrum' : 'w drodze');
  }

  // ---------------- GPS ----------------
  // Phones without network have only satellite GPS: a first fix can take minutes, longer indoors.
  // The page never gives up: a quick coarse fix first, then a precise watch that restarts on timeout.
  // Errors get instructions for the phone's own system (iPhone or Android).
  var IOS = /iPhone|iPad|iPod/.test(navigator.userAgent) ||
            (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1);
  var ANDROID = /Android/.test(navigator.userAgent);

  var HELP = {
    denied: IOS ? [
      'Otwórz Ustawienia → Prywatność i ochrona → Usługi lokalizacji i je włącz.',
      'Na tej samej liście stuknij Witryny Safari (albo Safari) i wybierz „Podczas używania aplikacji”.',
      'Wróć tutaj i stuknij „Spróbuj ponownie”. Jeśli telefon znowu zapyta o lokalizację, wybierz „Pozwól”.'
    ] : ANDROID ? [
      'Stuknij ikonę po lewej stronie adresu strony (kłódka albo suwaki).',
      'Wybierz Uprawnienia → Lokalizacja → Zezwól.',
      'Stuknij „Spróbuj ponownie”.'
    ] : [
      'Stuknij ikonę obok adresu strony i zezwól na dostęp do lokalizacji.',
      'Stuknij „Spróbuj ponownie”.'
    ],
    off: IOS ? [
      'Otwórz Ustawienia → Prywatność i ochrona → Usługi lokalizacji i je włącz.',
      'Wróć tutaj. Strona sama spróbuje ponownie.'
    ] : ANDROID ? [
      'Przeciągnij palcem z góry ekranu w dół.',
      'Stuknij ikonę Lokalizacja, żeby ją włączyć.',
      'Wróć tutaj. Strona sama spróbuje ponownie.'
    ] : [
      'Włącz lokalizację w ustawieniach telefonu.',
      'Wróć tutaj. Strona sama spróbuje ponownie.'
    ]
  };

  var watchId = null, gpsStart = 0, gpsTimer = null, gpsError = null, retryTimer = null;

  function setGps(stateName, title, detail, help, retry) {
    $('gps').dataset.state = stateName;
    $('gps-title').textContent = title;
    $('gps-detail').textContent = detail;
    var ol = $('gps-help');
    ol.innerHTML = '';
    (help || []).forEach(function (t) { var li = document.createElement('li'); li.textContent = t; ol.appendChild(li); });
    ol.hidden = !help;
    $('gps-retry').hidden = !retry;
    $('manual-btn').hidden = manual || stateName === 'ok';
  }

  function elapsed() {
    var s = Math.round((Date.now() - gpsStart) / 1000);
    return Math.floor(s / 60) + ':' + ('0' + s % 60).slice(-2);
  }

  // Searching: show how long, so the user sees it is working.
  function showSearching() {
    if (gps || gpsError) return;
    setGps('wait', 'Szukam sygnału GPS… ' + elapsed(),
           Date.now() - gpsStart < 20000
             ? 'Jeśli telefon zapyta o lokalizację, wybierz „Pozwól”.'
             : 'Bez internetu to może potrwać kilka minut. Podejdź do okna albo wyjdź na zewnątrz.');
  }

  function startGps() {
    if (!window.isSecureContext || !navigator.geolocation) {
      setGps('error', 'GPS niedostępny na tej stronie',
             'Wróć do okna sieci SIEĆ AWARYJNA i stuknij „Otwórz formularz zgłoszenia”.', null, false);
      return;
    }
    if (watchId !== null) navigator.geolocation.clearWatch(watchId);
    clearTimeout(retryTimer);
    gpsError = null;
    if (!gpsStart) gpsStart = Date.now();
    showSearching();
    clearInterval(gpsTimer);
    gpsTimer = setInterval(showSearching, 1000);
    // Quick, rough position (may come from a recent fix), then the precise one.
    navigator.geolocation.getCurrentPosition(onPosition, function () {},
      { enableHighAccuracy: false, maximumAge: 300000, timeout: 20000 });
    watchId = navigator.geolocation.watchPosition(onPosition, onGpsError,
      { enableHighAccuracy: true, maximumAge: 0, timeout: 60000 });
  }

  function onPosition(p) {
    var next = { lat: p.coords.latitude, lon: p.coords.longitude, acc: Math.round(p.coords.accuracy), ts: Date.now() };
    gpsError = null;
    // Keep a more precise fix unless it is getting old.
    if (gps && next.acc > gps.acc * 1.5 && Date.now() - gps.ts < 30000) return;
    gps = next;
    clearInterval(gpsTimer);
    var where = gps.lat.toFixed(5) + ', ' + gps.lon.toFixed(5) + ' · dokładność ±' + gps.acc + ' m';
    if (gps.acc <= GPS_GOOD_M) setGps('ok', 'Pozycja ustalona', where, null, false);
    else setGps('weak', 'Pozycja przybliżona', where + '. Szukam dokładniejszej – podejdź do okna.', null, false);
    if (manual) $('gps-title').textContent += ' – wyślemy ją razem z opisem';
    if ($('form-error').dataset.gps) setError('');
    updateSendButton();
  }

  function onGpsError(e) {
    if (gps) return;                                   // keep the position we already have
    if (e.code === 1) {                                // denied
      gpsError = 'denied';
      setGps('error', 'Brak zgody na lokalizację', 'Bez niej ratownicy mogą cię nie znaleźć. Zrób tak:',
             HELP.denied, true);
    } else if (e.code === 2) {                         // location off or no source at all
      gpsError = 'off';
      setGps('error', 'Lokalizacja w telefonie jest wyłączona', 'Włącz ją:', HELP.off, true);
      retryTimer = setTimeout(startGps, 8000);
    } else {                                           // timeout: just keep searching
      startGps();
    }
  }

  $('gps-retry').addEventListener('click', function () { gpsStart = Date.now(); startGps(); });

  // When the user allows location in the settings, start again without waiting for a tap.
  if (navigator.permissions && navigator.permissions.query) {
    navigator.permissions.query({ name: 'geolocation' }).then(function (p) {
      p.onchange = function () { if (p.state !== 'denied' && !gps) startGps(); };
    }).catch(function () {});
  }

  // ---------------- address typed by hand ----------------
  function setManual(on) {
    manual = on;
    $('manual').hidden = !on;
    $('loc-field').hidden = on;                        // the address field covers floor and flat too
    $('manual-btn').hidden = on || !!gps;
    if (on) $('addr').focus();
    updateBudget();
    updateSendButton();
  }
  $('manual-btn').addEventListener('click', function () { setManual(true); });
  $('manual-cancel').addEventListener('click', function () { setManual(false); });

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
    $('presets').classList.toggle('has-choice', !!selected);
    $('presets-card').classList.remove('attention');
    setError('');
    updateSendButton();
  }
  function presetOf(code) {
    for (var i = 0; i < PRESETS.length; i++) if (PRESETS[i].code === code) return PRESETS[i];
    return PRESETS[PRESETS.length - 1];
  }

  // ---------------- counters ----------------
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

  // ---------------- shared space for place + name + message ----------------
  function placeField() { return manual ? $('addr') : $('loc'); }
  function budgetFields() { return [placeField(), $('name'), $('text')]; }
  function used() {
    return budgetFields().reduce(function (sum, el) { return sum + byteLen(el.value.trim()); }, 0);
  }

  // Typing stops at the limit instead of complaining afterwards.
  function enforce(el) {
    var others = used() - byteLen(el.value.trim());
    var max = Math.min(+el.dataset.cap, TOTAL - others);
    if (byteLen(el.value) > max) {
      el.value = cutBytes(el.value, max);
      $('budget').classList.add('bump');
      setTimeout(function () { $('budget').classList.remove('bump'); }, 400);
    }
  }

  function updateBudget() {
    // Full when the shared radio budget or the message field's own limit is reached.
    var own = enc.encode($('text').value).length / (+$('text').dataset.cap);
    var pct = Math.min(100, Math.round(Math.max(used() / TOTAL, own) * 100));
    $('budget-fill').style.width = pct + '%';
    $('budget').dataset.level = pct >= 100 ? 'full' : pct >= 80 ? 'near' : 'ok';
    $('budget-label').textContent = pct >= 100 ? 'Brak miejsca. Skróć opis miejsca albo wiadomość.'
      : pct >= 80 ? 'Zostało mało miejsca' : 'Miejsce na wiadomość radiową';
  }

  ['loc', 'addr', 'name', 'text'].forEach(function (id) {
    $(id).addEventListener('input', function () { enforce($(id)); updateBudget(); updateSendButton(); });
  });

  // ---------------- form ----------------
  function setError(msg, isGps) {
    $('form-error').textContent = msg;
    if (isGps) $('form-error').dataset.gps = '1'; else delete $('form-error').dataset.gps;
  }

  // What is still missing, or null when the report can be sent.
  function missing() {
    var text = $('text').value.trim();
    if (!selected && !text) return 'preset';
    if (selected === 'OTH' && !text) return 'text';
    if (!gps && !manual) return 'gps';
    if (!gps && manual && !$('addr').value.trim()) return 'address';
    return null;
  }

  var BUTTON_TEXT = {
    preset: 'Wybierz, co się dzieje',
    text: 'Opisz sytuację w wiadomości',
    gps: 'Czekam na lokalizację…',
    address: 'Wpisz adres i opis miejsca'
  };
  function updateSendButton() {
    var m = missing();
    $('send-btn').textContent = m ? BUTTON_TEXT[m] : 'Wyślij zgłoszenie';
    $('send-btn').classList.toggle('not-ready', !!m);
  }

  function attention(card) {
    card.classList.remove('attention');
    void card.offsetWidth;                             // restart the animation
    card.classList.add('attention');
    card.scrollIntoView({ behavior: 'smooth', block: 'start' });
  }

  $('sos-form').addEventListener('submit', function (e) {
    e.preventDefault();
    var m = missing();
    if (m === 'preset') { setError('Najpierw wybierz, co się dzieje.'); attention($('presets-card')); return; }
    if (m === 'text') { setError('Przy „Inne” opisz sytuację w wiadomości.'); $('text').focus(); return; }
    if (m === 'gps') {
      setError('Czekam na lokalizację. Bez niej ratownicy cię nie znajdą. Możesz też wpisać adres.', true);
      attention($('gps-card'));
      return;
    }
    if (m === 'address') { setError('Wpisz adres i opis miejsca.'); $('addr').focus(); return; }
    setError('');

    var msg = {
      id: state.nextId++,
      code: selected || 'OTH',
      people: +$('people').value,
      injured: +$('injured').value,
      gps: !!gps,
      lat: gps ? +gps.lat.toFixed(5) : null,
      lon: gps ? +gps.lon.toFixed(5) : null,
      acc: gps ? Math.min(gps.acc, 9999) : 0,
      loc: placeField().value.trim(),
      name: $('name').value.trim(),
      text: $('text').value.trim(),
      ts: Date.now(),
      status: 'sending',
      tries: 0,
      replies: [],
      followups: []
    };
    state.messages.unshift(msg);
    save();
    sendReport(msg);

    // Keep place and name: the next report usually comes from the same spot.
    $('text').value = '';
    selectPreset(null);
    updateBudget();
    renderHistory();
    showView('status');
  });

  // ---------------- transport ----------------
  function post(url, body) {
    return fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) })
      .then(function (r) { return r.json().then(function (j) { j.httpStatus = r.status; return j; }); });
  }

  function sendReport(m) {
    if (inflight) return;
    inflight = true;
    var body = { from: state.deviceId, id: m.id, code: m.code, people: m.people, injured: m.injured,
                 loc: m.loc, name: m.name, text: m.text };
    if (m.gps !== false && m.lat != null) { body.lat = m.lat; body.lon = m.lon; body.acc = m.acc; }
    post('/api/send', body)
      .then(function (res) {
        inflight = false;
        if (res.ok && m.status === 'sending') { m.status = res.status || 'queued'; save(); renderHistory(); }
        // 429: this phone already has several reports waiting for the centre; 503 node full.
        // Either way the next poll tries again, the report stays on the phone.
        if (res.httpStatus === 429 && !m.limitShown) {
          m.limitShown = true;
          toast('Twoje poprzednie zgłoszenia czekają jeszcze na centralę. To wyślę, gdy centrala je potwierdzi.');
        }
      })
      .catch(function () {
        inflight = false;
        toast('Nie mogę połączyć się z siecią SIEĆ AWARYJNA. Zostań w niej: wyślę ponownie samo.');
      });
  }

  function sendFollowup(m, f) {
    if (inflight) return;
    inflight = true;
    post('/api/followup', { from: state.deviceId, id: m.id, n: f.n, text: f.text })
      .then(function (res) {
        inflight = false;
        if (res.ok && f.status === 'sending') { f.status = 'queued'; save(); renderHistory(); }
        if (res.httpStatus === 404) m.nodeForgot = true;   // node restarted: send the report again first
      })
      .catch(function () { inflight = false; });
  }

  function poll() {
    fetch('/api/status?from=' + encodeURIComponent(state.deviceId), { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(applyStatus)
      .catch(function () { setNode('bad', 'Brak połączenia'); setLink(-1); });
  }

  function applyStatus(s) {
    var node = s.node || {};
    if (node.lora === false) setNode('bad', 'Punkt ' + (node.id || '') + ' · awaria radia');
    else setNode('ok', 'Punkt ' + (node.id || ''));
    setLink(node.lora === false ? 0 : node.bars == null ? -1 : node.bars);

    // History reset in the centre: forget every report before anything below resends them.
    if (typeof s.gen === 'number') {
      if (state.gen === null) { state.gen = s.gen; save(); }
      else if (s.gen > state.gen) {
        state.gen = s.gen;
        state.messages = [];
        save();
        renderHistory();
        showView('form');
        return;
      }
    }

    var known = {}, knownF = {}, changed = false;
    (s.messages || []).forEach(function (u) {
      known[u.id] = true;
      var m = find(u.id);
      if (!m) return;
      m.nodeForgot = false;
      if (m.status !== 'ack' && (m.status !== u.status || m.tries !== u.tries)) {
        if (u.status === 'ack') toast(presetOf(m.code).title + ': odebrane przez centrum');
        m.status = u.status;
        m.tries = u.tries;
        changed = true;
      }
    });
    (s.followups || []).forEach(function (u) {
      knownF[u.ref + ':' + u.n] = true;
      var m = find(u.ref);
      var f = m && m.followups.filter(function (x) { return x.n === u.n; })[0];
      if (f && f.status !== 'ack' && f.status !== u.status) {
        if (u.status === 'ack') toast('Centrum odebrało twoją wiadomość');
        f.status = u.status;
        changed = true;
      }
    });

    // Resend what the node does not know (never reached it, or the node restarted), oldest first,
    // one request at a time. A delivered report is sent again only if a follow-up needs it.
    var todo = null;
    for (var i = state.messages.length - 1; i >= 0 && !todo; i--) {
      var m = state.messages[i];
      var pendingF = m.followups.filter(function (f) { return f.status !== 'ack'; });
      if (!known[m.id] && (m.status !== 'ack' || pendingF.length)) {
        todo = function (mm) { return function () { sendReport(mm); }; }(m);
        if (m.status !== 'ack' && m.status !== 'sending') { m.status = 'sending'; changed = true; }
      } else {
        for (var j = 0; j < pendingF.length && !todo; j++) {
          if (!knownF[m.id + ':' + pendingF[j].n]) todo = function (mm, ff) { return function () { sendFollowup(mm, ff); }; }(m, pendingF[j]);
        }
      }
    }
    if (todo) todo();

    // The centre may send several replies in a row; they can arrive in any order.
    var fresh = 0, unseen = {};
    (s.replies || []).slice().sort(function (a, b) { return a.seq - b.seq; }).forEach(function (r) {
      var m = find(r.ref);
      if (!m) return;
      var have = m.replies.some(function (x) { return x.seq === r.seq; });
      if (!have) {
        m.replies.push({ seq: r.seq, text: r.text, ts: Date.now() });
        m.replies.sort(function (a, b) { return a.seq - b.seq; });
        m.status = 'ack';
        changed = true;
        fresh++;
      }
      if (!r.seen && (!unseen[m.id] || r.seq < unseen[m.id].min)) unseen[m.id] = { m: m, min: r.seq };
    });
    if (fresh) {
      toast(fresh > 1 ? 'Nowe odpowiedzi z centrum' : 'Nowa odpowiedź z centrum');
      if (navigator.vibrate) navigator.vibrate([200, 100, 200]);
    }
    // Tell the centre the replies were seen, only while the user is looking at the status view.
    // "Seen n" covers 1..n, so report the last one with no gap before it.
    if (view === 'status' && document.visibilityState === 'visible') {
      Object.keys(unseen).forEach(function (id) {
        var m = unseen[id].m, n = 0;
        m.replies.forEach(function (x) { if (x.seq === n + 1) n = x.seq; });
        if (n >= unseen[id].min) markSeen(m, n);
      });
    }
    if (changed) { save(); renderHistory(); updateBack(); }
  }

  function markSeen(m, seq) {
    if (seenInflight[m.id]) return;
    seenInflight[m.id] = true;
    post('/api/seen', { from: state.deviceId, id: m.id, n: seq })
      .catch(function () {}).then(function () { delete seenInflight[m.id]; });
  }

  function find(id) {
    for (var i = 0; i < state.messages.length; i++) if (state.messages[i].id === id) return state.messages[i];
    return null;
  }

  // ---------------- rendering ----------------
  function setNode(level, text) {
    $('node-dot').className = 'dot ' + level;
    $('node-text').textContent = text;
  }

  // Bars: radio link between this point and the crisis centre (the worse of both directions).
  // -1 unknown, 0 no link right now, 1..4 weak to very good.
  var LINK_LABEL = ['brak łączności z centrum', 'słaby zasięg do centrum', 'średni zasięg do centrum',
                    'dobry zasięg do centrum', 'bardzo dobry zasięg do centrum'];
  function setLink(bars) {
    var el = $('node-bars');
    el.dataset.bars = bars;
    $('node-status').title = bars < 0 ? 'Sprawdzam zasięg do centrum' : 'Zasięg: ' + LINK_LABEL[bars];
    var note = $('link-note');
    note.hidden = bars < 0 || bars > 1;
    note.className = 'link-note ' + (bars === 0 ? 'bad' : 'weak');
    note.textContent = bars === 0
      ? 'Ten punkt nie ma teraz łączności radiowej z centrum. Możesz wysłać zgłoszenie – poczeka tutaj i wyjdzie samo, gdy łączność wróci. Nie zamykaj strony.'
      : 'Słaby zasięg do centrum. Wiadomości mogą iść dłużej niż zwykle, ale nie zginą – system ponawia je do skutku.';
  }

  function time(ts) {
    var d = new Date(ts);
    return ('0' + d.getHours()).slice(-2) + ':' + ('0' + d.getMinutes()).slice(-2);
  }

  // Progress steps: 0 sent, 1 on the way, 2 received, 3 reply. Returns the step in progress (4 = all done).
  function stepOf(m) {
    if (m.replies.length) return 4;
    if (m.status === 'ack') return 3;
    if (m.status === 'queued' || m.status === 'sent') return 1;
    return 0;
  }
  var STEPS = ['Wysłane', 'W drodze', 'Odebrane', 'Odpowiedź'];

  function stateText(m) {
    switch (stepOf(m)) {
      case 0: return ['Wysyłanie…', 'Nie rozłączaj się z siecią SIEĆ AWARYJNA.'];
      case 1: return ['W drodze do centrum', Date.now() - m.ts < 120000
        ? 'To może potrwać do minuty.'
        : 'Wciąż wysyłamy. Zgłoszenie dotrze, gdy tylko centrum je odbierze. Nie musisz nic robić.'];
      case 3: return ['Odebrane przez centrum', 'Czekaj na odpowiedź. Pojawi się tutaj.'];
      default: return null;
    }
  }

  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    return e;
  }

  function renderHistory() {
    // Keep what the user is typing in a reply box across the rebuild.
    var drafts = {}, focusId = null, caret = 0;
    document.querySelectorAll('.follow-input').forEach(function (t) {
      drafts[t.dataset.id] = t.value;
      if (document.activeElement === t) { focusId = t.dataset.id; caret = t.selectionStart; }
    });

    var list = $('history');
    list.innerHTML = '';
    state.messages.forEach(function (m) {
      var li = el('li', 'msg');

      var head = el('div', 'msg-head');
      head.appendChild(el('span', 'msg-title', presetOf(m.code).title));
      head.appendChild(el('span', 'msg-time', time(m.ts)));
      li.appendChild(head);

      var step = stepOf(m);
      var prog = el('ol', 'progress');
      STEPS.forEach(function (label, i) {
        prog.appendChild(el('li', i < step ? 'done' : i === step ? 'now' : '', label));
      });
      li.appendChild(prog);

      var st = stateText(m);
      if (st) {
        var box = el('div', 'msg-state' + (step === 3 ? ' ok' : ''));
        box.appendChild(el('b', '', st[0]));
        box.appendChild(el('span', '', st[1]));
        li.appendChild(box);
      }

      // What was sent, visible at once.
      var sent = el('dl', 'msg-sent');
      if (m.text) { sent.appendChild(el('dt', '', 'Wiadomość')); sent.appendChild(el('dd', '', m.text)); }
      sent.appendChild(el('dt', '', m.gps === false ? 'Adres (bez GPS)' : 'Miejsce'));
      sent.appendChild(el('dd', '', m.loc || 'pozycja GPS'));
      sent.appendChild(el('dt', '', 'Osoby'));
      sent.appendChild(el('dd', '', m.people + (m.injured ? ', rannych: ' + m.injured : ', bez rannych')));
      li.appendChild(sent);

      // Conversation: replies from the centre and the user's messages, in time order.
      var items = m.replies.map(function (r) { return { who: 'centre', text: r.text, ts: r.ts }; })
        .concat(m.followups.map(function (f) { return { who: 'me', text: f.text, ts: f.ts, status: f.status }; }))
        .sort(function (a, b) { return a.ts - b.ts; });
      if (items.length) {
        var thread = el('div', 'thread');
        items.forEach(function (it) {
          var b = el('div', 'bubble ' + it.who);
          b.appendChild(el('div', 'bubble-from', (it.who === 'centre' ? 'Centrum kryzysowe' : 'Ty') + ' · ' + time(it.ts)));
          b.appendChild(el('div', 'bubble-text', it.text));
          if (it.who === 'me') b.appendChild(el('div', 'bubble-state', it.status === 'ack' ? '✓ Odebrane' : 'W drodze…'));
          thread.appendChild(b);
        });
        li.appendChild(thread);
      }

      // Reply box.
      var form = el('form', 'follow');
      var ta = el('textarea', 'follow-input');
      ta.rows = 2;
      ta.dataset.id = m.id;
      ta.placeholder = m.replies.length ? 'Odpisz centrum…' : 'Dopisz coś do zgłoszenia…';
      ta.value = drafts[m.id] || '';
      ta.addEventListener('input', function () { if (byteLen(ta.value) > FOLLOW_CAP) ta.value = cutBytes(ta.value, FOLLOW_CAP); });
      var btn = el('button', 'follow-send', 'Wyślij');
      btn.type = 'submit';
      form.appendChild(ta);
      form.appendChild(btn);
      form.addEventListener('submit', function (e) {
        e.preventDefault();
        var text = ta.value.trim().replace(/\s+/g, ' ');
        if (!text) { ta.focus(); return; }
        var f = { n: m.followups.length + 1, text: text, ts: Date.now(), status: 'sending' };
        m.followups.push(f);
        ta.value = '';
        save();
        sendFollowup(m, f);
        renderHistory();
      });
      li.appendChild(form);

      var det = el('details', 'msg-details');
      det.appendChild(el('summary', '', 'Szczegóły techniczne'));
      det.appendChild(el('p', '', (m.gps === false ? 'Bez GPS' :
        'GPS ' + m.lat.toFixed(5) + ', ' + m.lon.toFixed(5) + ' (±' + m.acc + ' m)') +
        (m.name ? ' · kontakt: ' + m.name : '') + ' · zgłoszenie nr ' + m.id));
      li.appendChild(det);

      list.appendChild(li);
    });

    if (focusId) {
      var t = document.querySelector('.follow-input[data-id="' + focusId + '"]');
      if (t) { t.focus(); t.setSelectionRange(caret, caret); }
    }
  }

  var toastTimer;
  function toast(text) {
    var t = $('toast');
    t.textContent = text;
    t.hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { t.hidden = true; }, 4000);
  }

  // ---------------- start ----------------
  $('device-id').textContent = state.deviceId;
  save();
  renderPresets();
  renderHistory();
  syncInjuredMax();
  updateBudget();
  updateSendButton();
  showView(view);
  startGps();
  poll();
  setInterval(poll, POLL_MS);
  setInterval(function () { if (view === 'status') renderHistory(); }, 30000);   // "still sending" text
})();
