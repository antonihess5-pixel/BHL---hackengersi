// Drone deployment assistant: while a drone carries a beacon (switched on, in flight mode: a
// heartbeat every 10 s), predict how good the link will be once the drone has landed and left the
// beacon on the ground, and tell the operator whether the spot is good. Once the drone stands on
// the ground (height from its GPS under 2 m) the link is measured there, no prediction needed.
//
// Model, per heartbeat, for both directions (centre hears beacon, beacon hears centre):
//   effective SNR in the air = RSSI - noise floor at the receiver (SNR itself saturates near +10 dB
//   when the signal is strong, RSSI does not). Noise floor = median of RSSI - SNR over packets with
//   SNR below 8 dB (default -108 dBm, measured in the city, until there are some).
//   loss after landing = two-ray ground loss 20*log10(d / dc), dc = 4*pi*h1*h2/lambda, for the beacon
//   on the ground minus the same for the beacon at flight altitude, plus extra ground losses
//   (grass, people, uneven terrain). Without the distance a typical 22 dB is assumed.
//   margin on the ground = effective SNR - loss - lowest SNR the spreading factor can decode.
// The worse direction counts. The median of the last 3 heartbeats smooths out fading.
(function () {
  'use strict';

  var $ = function (id) { return document.getElementById(id); };
  var LAMBDA = 299.79 / 434.5;              // metres at 434.5 MHz
  var SNR_FLOOR = { 7: -7.5, 8: -10, 9: -12.5, 10: -15, 11: -17.5, 12: -20 };
  var DEFAULT_NOISE = -108;               // dBm, measured at the centre in the Warsaw test (RSSI - SNR)
  var DEFAULT_LOSS = 22;
  var SET_KEYS = ['dist', 'alt', 'hc', 'hg', 'req', 'clut'];
  var DEFAULTS = { dist: '', alt: 30, hc: 10, hg: 0.3, req: 10, clut: 6 };

  var settings = {};
  try { settings = JSON.parse(localStorage.getItem('panel.drone') || '{}'); } catch (e) {}
  SET_KEYS.forEach(function (k) { if (settings[k] === undefined) settings[k] = DEFAULTS[k]; });

  var samples = {};          // node id -> [{t, up:{rssi,snr}, down:{rssi,snr}|null}]
  var lastMs = {};
  var state = null;          // last /api/state
  var nodeId = '';
  // Distance and flight height used by the model: from the drone's GPS when the beacon reports it
  // and the centre position is set, else typed in by the operator.
  var ctx = { dist: null, alt: null, gps: false };

  function haversine(a, b) {
    var R = 6371000, r = Math.PI / 180;
    var dLat = (b.lat - a.lat) * r, dLon = (b.lon - a.lon) * r;
    var h = Math.sin(dLat / 2) * Math.sin(dLat / 2) +
            Math.cos(a.lat * r) * Math.cos(b.lat * r) * Math.sin(dLon / 2) * Math.sin(dLon / 2);
    return 2 * R * Math.asin(Math.sqrt(h));
  }
  function setCtx(n) {
    var gps = !!(n && n.pos === 'F' && n.lat != null && state && state.home);
    ctx.gps = gps;
    // Landed (or left there): the beacon is already at ground level, the measurement is the answer.
    ctx.landed = !!(n && ((n.pos === 'F' && n.agl != null && Math.abs(n.agl) < 2 && n.lat != null) || n.pos === 'D'));
    ctx.dist = gps ? haversine(state.home, n) : num('dist');
    ctx.alt = gps && n.agl > 2 ? n.agl : null;
    $('s-dist').disabled = gps;
    $('s-alt').disabled = !!ctx.alt;
    if (gps) $('s-dist').value = Math.round(ctx.dist);
    if (ctx.alt) $('s-alt').value = ctx.alt;
  }

  function median(a) {
    if (!a.length) return null;
    var b = a.slice().sort(function (x, y) { return x - y; });
    return b[Math.floor(b.length / 2)];
  }
  function num(k) { var v = parseFloat(settings[k]); return isFinite(v) ? v : null; }
  function log10(x) { return Math.log(x) / Math.LN10; }

  // ---------------- collecting heartbeats ----------------
  document.addEventListener('panelstate', function (e) {
    state = e.detail;
    (state.nodes || []).forEach(function (n) {
      if (lastMs[n.id] === n.lastMs) return;      // no new packet from this beacon
      lastMs[n.id] = n.lastMs;
      var list = samples[n.id] || (samples[n.id] = []);
      list.push({
        t: Date.now(),
        up: { rssi: n.rssi, snr: n.snr },
        down: n.downRssi == null ? null : { rssi: n.downRssi, snr: n.downSnr }
      });
      if (list.length > 60) list.shift();
    });
    if (!$('drone').hidden) render();
  });

  // ---------------- model ----------------
  function noiseFloor(list, side) {
    var v = [];
    for (var i = list.length - 1; i >= 0 && v.length < 10; i--) {
      var s = list[i][side];
      if (s && s.snr < 8) v.push(s.rssi - s.snr);
    }
    var m = median(v);
    return m == null ? DEFAULT_NOISE : m;
  }

  function twoRay(d, h1, h2) {
    var dc = 4 * Math.PI * h1 * h2 / LAMBDA;
    return d > dc ? 20 * log10(d / dc) : 0;
  }

  // Extra loss when the beacon goes from flight altitude down to the ground, at distance d.
  function landingLoss(d) {
    var hc = num('hc') || 10, hg = num('hg') || 0.3, alt = ctx.alt || num('alt') || 30, clut = num('clut') || 0;
    if (!d) return DEFAULT_LOSS;
    return Math.max(0, twoRay(d, hc, hg) - twoRay(d, hc, alt)) + clut;
  }

  // Effective SNR in the air for one direction: median of the last 3 heartbeats.
  function airSnr(list, side) {
    var v = [];
    for (var i = list.length - 1; i >= 0 && v.length < 3; i--) if (list[i][side]) v.push(list[i][side].rssi);
    if (!v.length) return null;
    return median(v) - noiseFloor(list, side);
  }

  function predict(list, sf) {
    var floor = SNR_FLOOR[sf] != null ? SNR_FLOOR[sf] : -15;
    var up = airSnr(list, 'up'), down = airSnr(list, 'down');
    if (up == null && down == null) return null;
    var worst = up == null ? down : down == null ? up : Math.min(up, down);
    var d = ctx.dist;
    var loss = ctx.landed ? 0 : landingLoss(d);
    var margin = worst - loss - floor;
    var res = { up: up, down: down, worst: worst, loss: loss, margin: margin, floor: floor, maxDist: null };
    // Furthest distance with the required margin: the air link weakens by 20*log10 (free space over
    // the river), the landing loss grows on top of it.
    if (d && !ctx.landed) {
      var req = num('req') || 0, best = null;
      for (var x = Math.max(10, d * 0.2); x <= 30000; x *= 1.01) {
        var m = worst - 20 * log10(x / d) - landingLoss(x) - floor;
        if (m >= req) best = x; else if (x > d) break;
      }
      res.maxDist = best;
    }
    return res;
  }

  // ---------------- rendering ----------------
  function fmtDb(v) { return (v >= 0 ? '+' : '') + v.toFixed(0) + ' dB'; }
  function fmtM(m) { return m >= 1000 ? (m / 1000).toFixed(2).replace('.', ',') + ' km' : Math.round(m / 10) * 10 + ' m'; }
  function side(s, eff) {
    return s ? s.rssi + ' dBm · SNR ' + s.snr.toFixed(1) + (eff != null ? ' (efekt. ' + eff.toFixed(0) + ' dB)' : '') : 'brak danych';
  }

  function nodeList() { return state && state.nodes ? state.nodes : []; }

  function renderSelect() {
    var sel = $('drone-node'), ids = nodeList().map(function (n) { return n.id; });
    if (ids.indexOf(nodeId) < 0) nodeId = ids[0] || '';
    if (sel.dataset.ids === ids.join(',')) { sel.value = nodeId; return; }
    sel.dataset.ids = ids.join(',');
    sel.innerHTML = '';
    ids.forEach(function (id) {
      var o = document.createElement('option');
      o.value = id; o.textContent = 'Beacon ' + id;
      sel.appendChild(o);
    });
    sel.value = nodeId;
    sel.hidden = ids.length < 2;
  }

  function verdict(level, main, sub) {
    $('dv').dataset.level = level;
    $('dv-main').textContent = main;
    $('dv-sub').textContent = sub;
  }

  function render() {
    renderSelect();
    var n = nodeList().filter(function (x) { return x.id === nodeId; })[0];
    if (!n) { verdict('none', 'Brak beacona', 'Włącz beacon. Pojawi się tu po pierwszym sygnale życia.'); return; }
    setCtx(n);
    renderPlaces(n);
    var list = samples[n.id] || [];
    var nowMs = state.nowMs, ageS = Math.max(0, (nowMs - n.lastMs) / 1000);
    var flying = n.flightLeft > 0;
    var stale = ageS > (flying ? 35 : 150);
    var p = predict(list, state.sf);
    var req = num('req') || 0;

    $('d-up').textContent = side(n, p && p.up);
    $('d-down').textContent = n.downRssi == null ? 'brak danych' : side({ rssi: n.downRssi, snr: n.downSnr }, p && p.down);
    $('d-age').textContent = Math.round(ageS) + ' s temu';
    $('d-flight').textContent = n.flightPending ? 'Wysyłam polecenie do beacona…'
      : flying ? 'Tryb lotu: pomiar co 10 s, zostało ' + Math.ceil(n.flightLeft / 60) + ' min'
      : 'Tryb zwykły: pomiar co minutę';

    if (!p) { verdict('none', 'Czekam na pomiar', 'Beacon wysyła sygnał życia co 10 s w trybie lotu.'); drawSpark(list, req); return; }
    $('d-pen').textContent = ctx.landed ? 'brak – beacon jest już na ziemi' : p.loss.toFixed(0) + ' dB' + (ctx.dist ? '' : ' (typowo, bez odległości)');
    $('d-margin-h').textContent = ctx.landed ? 'Zmierzone na ziemi' : 'Prognoza po wylądowaniu';
    $('d-margin').textContent = fmtDb(p.margin);
    $('d-margin').className = 'big ' + (p.margin >= req + 4 ? 'ok' : p.margin >= req ? 'warn' : 'bad');
    var d = ctx.dist;
    $('d-max').textContent = ctx.landed ? '—' : !d ? 'podaj odległość' : p.maxDist == null ? 'bliżej niż teraz' :
      fmtM(p.maxDist) + (p.maxDist > d ? ' (jeszcze ~' + fmtM(p.maxDist - d) + ')' : '');

    if (stale) {
      verdict('bad', n.pos === 'D' ? 'BEACON MILCZY' : 'BRAK ŁĄCZNOŚCI – ZAWRÓĆ',
        'Ostatni sygnał ' + Math.round(ageS) + ' s temu.' + (n.pos === 'D' ? ' Beacon na ziemi nie dociera do centrali.' : ' Wróć do miejsca, gdzie prognoza była zielona.'));
    } else if (n.pos === 'D') {
      verdict(p.margin >= req ? 'ok' : 'bad', p.margin >= req ? 'BEACON ROZSTAWIONY – ZASIĘG OK' : 'BEACON ROZSTAWIONY – SŁABY ZASIĘG',
        'Zmierzony zapas na ziemi ' + fmtDb(p.margin) + ' (wymagane ' + req + ' dB).' + (p.margin >= req ? '' : ' Wiadomości mogą się opóźniać; rozważ przestawienie bliżej.'));
    } else if (ctx.landed) {
      verdict(p.margin >= req ? 'ok' : 'bad', p.margin >= req ? 'WYLĄDOWAŁ – MOŻNA ZOSTAWIĆ BEACON' : 'WYLĄDOWAŁ – ZA SŁABY ZASIĘG, NIE ZOSTAWIAJ',
        'Zmierzony zapas na ziemi ' + fmtDb(p.margin) + ' (wymagane ' + req + ' dB).' + (p.margin >= req ? '' : ' Przeleć bliżej centrali i wyląduj ponownie.'));
    } else if (p.margin >= req + 4) {
      verdict('ok', 'MOŻNA LECIEĆ DALEJ',
        'Po wylądowaniu tutaj zapas byłby ' + fmtDb(p.margin) + '.' + (p.maxDist && d && p.maxDist > d ? ' Zostało ok. ' + fmtM(p.maxDist - d) + '.' : ''));
    } else if (p.margin >= req) {
      verdict('warn', 'LĄDUJ TUTAJ',
        'To ostatni pewny punkt: po wylądowaniu zapas ' + fmtDb(p.margin) + ' (wymagane ' + req + ' dB). Dalej będzie za słabo.');
    } else {
      verdict('bad', 'ZA DALEKO – COFNIJ SIĘ',
        'Na ziemi zapas byłby tylko ' + fmtDb(p.margin) + ' (wymagane ' + req + ' dB). Beacon mógłby nie dotrzeć do centrali.');
    }
    if (n.downRssi == null && !stale) $('dv-sub').textContent += ' Brak pomiaru w stronę beacona – liczę tylko jeden kierunek.';
    drawSpark(list, req);
  }

  // Centre position and where the beacon is (on the drone or dropped).
  function fmtPos(lat, lon) { return (+lat).toFixed(6) + ', ' + (+lon).toFixed(6); }
  function renderPlaces(n) {
    $('home-text').textContent = state.home ? 'Pozycja centrali: ' + fmtPos(state.home.lat, state.home.lon) : 'Pozycja centrali: nieustawiona';
    $('home-drone').disabled = !(n.pos === 'F');
    $('d-dist').textContent = ctx.dist ? fmtM(ctx.dist) + (ctx.gps ? ' (GPS drona)' : ' (wpisana)') : '—';
    var el = $('d-pos');
    el.innerHTML = '';
    if (n.lat == null) { el.textContent = n.pos === undefined ? '—' : 'brak GPS drona'; return; }
    var t = document.createElement('span');
    t.textContent = (n.pos === 'D' ? 'rozstawiony: ' : 'na dronie: ') + fmtPos(n.lat, n.lon) +
      (n.pos === 'F' && n.agl != null ? ' · ' + n.agl + ' m nad startem' : '');
    var a = document.createElement('a');
    a.href = 'https://www.openstreetmap.org/?mlat=' + n.lat + '&mlon=' + n.lon + '#map=18/' + n.lat + '/' + n.lon;
    a.target = '_blank'; a.rel = 'noopener'; a.textContent = ' mapa';
    el.appendChild(t); el.appendChild(a);
  }

  // Margin history: what the margin would have been had the beacon been put down at each heartbeat.
  function drawSpark(list, req) {
    var svg = $('d-spark'), sf = state ? state.sf : 10;
    var pts = [];
    for (var i = 0; i < list.length; i++) {
      var p = predict(list.slice(0, i + 1), sf);
      if (p) pts.push(p.margin);
    }
    var lo = Math.min(req - 10, Math.min.apply(null, pts.concat([req]))), hi = Math.max(req + 20, Math.max.apply(null, pts.concat([req])));
    var y = function (v) { return 66 - (v - lo) / (hi - lo) * 62; };
    var html = '<line x1="0" x2="300" y1="' + y(req) + '" y2="' + y(req) + '" class="req"/>';
    if (pts.length > 1) {
      html += '<polyline points="' + pts.map(function (v, i) { return (i / (pts.length - 1) * 300).toFixed(1) + ',' + y(v).toFixed(1); }).join(' ') + '"/>';
    }
    svg.innerHTML = html;
  }

  // ---------------- controls ----------------
  SET_KEYS.forEach(function (k) {
    var el = $('s-' + k);
    el.value = settings[k];
    el.addEventListener('input', function () {
      settings[k] = el.value;
      try { localStorage.setItem('panel.drone', JSON.stringify(settings)); } catch (e) {}
      render();
    });
  });
  $('drone-node').addEventListener('change', function () { nodeId = this.value; render(); });
  $('drone-btn').addEventListener('click', function () { $('drone').hidden = false; render(); });
  $('drone-close').addEventListener('click', function () { $('drone').hidden = true; });
  $('drone').addEventListener('click', function (e) { if (e.target === this) this.hidden = true; });
  document.addEventListener('keydown', function (e) { if (e.key === 'Escape') $('drone').hidden = true; });

  function flight(minutes) {
    if (!nodeId) return;
    fetch('/api/flight', { method: 'POST', headers: { 'Content-Type': 'application/json' },
                           body: JSON.stringify({ node: nodeId, minutes: minutes }) })
      .then(function (r) { return r.json(); })
      .then(function () { $('d-flight').textContent = 'Wysyłam polecenie do beacona…'; })
      .catch(function () { $('d-flight').textContent = 'Nie udało się wysłać polecenia.'; });
  }
  function setHome(body) {
    fetch('/api/home', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) })
      .then(function (r) { return r.json(); })
      .then(function (res) { if (!res.ok) throw res; $('home-text').textContent = 'Zapisano pozycję centrali…'; })
      .catch(function () { $('home-text').textContent = 'Nie udało się zapisać pozycji centrali.'; });
  }
  $('home-drone').addEventListener('click', function () { setHome({ node: nodeId }); });
  $('home-save').addEventListener('click', function () {
    var lat = parseFloat($('home-lat').value.replace(',', '.')), lon = parseFloat($('home-lon').value.replace(',', '.'));
    if (!isFinite(lat) || !isFinite(lon)) { $('home-text').textContent = 'Wpisz szerokość i długość, np. 52.23339 i 21.03944.'; return; }
    setHome({ lat: lat, lon: lon });
  });
  $('d-flight-on').addEventListener('click', function () { flight(20); });
  $('d-flight-off').addEventListener('click', function () { flight(0); });
})();
