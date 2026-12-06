// Drone drop assistant: while a drone carries a beacon (switched on, in flight mode: a heartbeat
// every 10 s), predict how good the link will be once the beacon lies on the ground, and tell the
// operator when to put it down.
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
    var hc = num('hc') || 10, hg = num('hg') || 0.3, alt = num('alt') || 30, clut = num('clut') || 0;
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
    var d = num('dist');
    var loss = landingLoss(d);
    var margin = worst - loss - floor;
    var res = { up: up, down: down, worst: worst, loss: loss, margin: margin, floor: floor, maxDist: null };
    // Furthest distance with the required margin: the air link weakens by 20*log10 (free space over
    // the river), the landing loss grows on top of it.
    if (d) {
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
    $('d-pen').textContent = p.loss.toFixed(0) + ' dB' + (num('dist') ? '' : ' (typowo, bez odległości)');
    $('d-margin').textContent = fmtDb(p.margin);
    $('d-margin').className = 'big ' + (p.margin >= req + 4 ? 'ok' : p.margin >= req ? 'warn' : 'bad');
    var d = num('dist');
    $('d-max').textContent = !d ? 'podaj odległość' : p.maxDist == null ? 'bliżej niż teraz' :
      fmtM(p.maxDist) + (p.maxDist > d ? ' (jeszcze ~' + fmtM(p.maxDist - d) + ')' : '');

    if (stale) {
      verdict('bad', 'BRAK ŁĄCZNOŚCI – ZAWRÓĆ',
        'Ostatni sygnał ' + Math.round(ageS) + ' s temu. Wróć do miejsca, gdzie prognoza była zielona.');
    } else if (p.margin >= req + 4) {
      verdict('ok', 'MOŻNA LECIEĆ DALEJ',
        'Po postawieniu tutaj zapas byłby ' + fmtDb(p.margin) + '.' + (p.maxDist && d && p.maxDist > d ? ' Zostało ok. ' + fmtM(p.maxDist - d) + '.' : ''));
    } else if (p.margin >= req) {
      verdict('warn', 'STAWIAJ TERAZ',
        'To ostatni pewny punkt: po postawieniu zapas ' + fmtDb(p.margin) + ' (wymagane ' + req + ' dB). Dalej będzie za słabo.');
    } else {
      verdict('bad', 'ZA DALEKO – COFNIJ SIĘ',
        'Na ziemi zapas byłby tylko ' + fmtDb(p.margin) + ' (wymagane ' + req + ' dB). Beacon mógłby nie dotrzeć do centrali.');
    }
    if (n.downRssi == null && !stale) $('dv-sub').textContent += ' Brak pomiaru w stronę beacona – liczę tylko jeden kierunek.';
    drawSpark(list, req);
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
  $('d-flight-on').addEventListener('click', function () { flight(20); });
  $('d-flight-off').addEventListener('click', function () { flight(0); });
})();
