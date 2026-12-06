// Deploying a beacon with a drone. The beacon rides on the drone in flight mode (a heartbeat every
// 10 s). The centre measures the link of every heartbeat and turns on the deploy alert once it is as
// weak as the threshold (deployRssi in /api/state, DEPLOY_RSSI in esp32-central.ino): the beacon has
// to be put down there. This file shows that alert on top of the panel, with a sound, and the
// "Rozstawienie węzła" window: link now, recent measurements against the threshold, flight mode.
(function () {
  'use strict';

  var $ = function (id) { return document.getElementById(id); };
  var HISTORY = 40;          // measurements per beacon in the chart

  var state = null;          // last /api/state
  var nodeId = '';           // beacon shown in the window
  var samples = {};          // beacon id -> worse-direction RSSI of each heartbeat in flight
  var lastMs = {};           // beacon id -> lastMs of the last sample
  var announced = {};        // beacon id -> deploy alert already announced (sound)

  function nodeList() { return state && state.nodes ? state.nodes : []; }
  function findNode(id) { return nodeList().filter(function (n) { return n.id === id; })[0]; }

  // The same rule as the centre: the worse direction; behind a relay, how the beacon hears the relay.
  function worse(n) {
    if (n.via) return n.downRssi;
    return n.downRssi == null ? n.rssi : Math.min(n.rssi, n.downRssi);
  }

  document.addEventListener('panelstate', function (e) {
    state = e.detail;
    nodeList().forEach(function (n) {
      if (!n.flightLeft) { samples[n.id] = []; return; }
      if (lastMs[n.id] === n.lastMs) return;
      lastMs[n.id] = n.lastMs;
      var v = worse(n);
      if (v == null) return;
      var list = samples[n.id] = samples[n.id] || [];
      list.push(v);
      if (list.length > HISTORY) list.shift();
    });
    renderAlert();
    if (!$('drone').hidden) render();
  });

  // ---------------- alert on top of the panel ----------------
  function renderAlert() {
    var on = nodeList().filter(function (n) { return n.deploy; });
    nodeList().forEach(function (n) {
      if (n.deploy && !announced[n.id]) beep();
      announced[n.id] = !!n.deploy;
    });
    var bar = $('deploy-alert');
    bar.hidden = !on.length || !$('drone').hidden;   // the open window shows the alert itself
    if (!on.length) return;
    bar.textContent = 'ROZSTAW WĘZEŁ: ' + on.map(function (n) {
      return 'beacon ' + n.id + ' (sygnał ' + n.linkRssi + ' dBm)';
    }).join(', ') + ' · próg ' + state.deployRssi + ' dBm · kliknij, aby otworzyć';
    bar.dataset.node = on[0].id;
  }

  // Browsers allow sound only after the user has clicked on the page: the first click unlocks it.
  var audio = null;
  document.addEventListener('click', function () {
    var Ctx = window.AudioContext || window.webkitAudioContext;
    if (!audio && Ctx) audio = new Ctx();
    if (audio && audio.state === 'suspended') audio.resume();
  }, true);
  function beep() {
    if (!audio) return;
    [0, 0.3, 0.6].forEach(function (t) {
      var o = audio.createOscillator(), g = audio.createGain();
      o.frequency.value = 880;
      g.gain.value = 0.2;
      o.connect(g);
      g.connect(audio.destination);
      o.start(audio.currentTime + t);
      o.stop(audio.currentTime + t + 0.18);
    });
  }

  // ---------------- window ----------------
  function renderSelect() {
    var sel = $('drone-node'), ids = nodeList().map(function (n) { return n.id; });
    if (ids.indexOf(nodeId) < 0) nodeId = ids[0] || '';
    if (sel.dataset.ids !== ids.join(',')) {
      sel.dataset.ids = ids.join(',');
      sel.innerHTML = '';
      ids.forEach(function (id) {
        var o = document.createElement('option');
        o.value = id;
        o.textContent = 'Beacon ' + id;
        sel.appendChild(o);
      });
    }
    sel.value = nodeId;
    sel.hidden = ids.length < 2;
  }

  function verdict(level, main, sub) {
    $('dv').dataset.level = level;
    $('dv-main').textContent = main;
    $('dv-sub').textContent = sub;
  }

  function linkText(rssi, snr) { return rssi == null ? 'brak danych' : rssi + ' dBm · SNR ' + snr.toFixed(1); }

  function render() {
    renderSelect();
    var thr = state ? state.deployRssi : -90;
    $('d-thr').textContent = thr;
    var n = findNode(nodeId);
    if (!n) {
      verdict('none', 'Brak beacona', 'Włącz beacon. Pojawi się tu po pierwszym sygnale życia.');
      return;
    }
    var flying = n.flightLeft > 0;
    var ageS = Math.max(0, Math.round((state.nowMs - n.lastMs) / 1000));

    $('d-up-h').textContent = n.via ? 'Łączność' : 'Centrala słyszy beacon';
    $('d-up').textContent = n.via ? 'przez beacon ' + n.via : linkText(n.rssi, n.snr);
    $('d-down-h').textContent = n.via ? 'Beacon słyszy pośrednika' : 'Beacon słyszy centralę';
    $('d-down').textContent = linkText(n.downRssi, n.downSnr);
    $('d-age').textContent = ageS + ' s temu';
    $('d-link').textContent = n.linkRssi == null ? '—' : n.linkRssi + ' dBm';
    $('d-link').className = 'big ' + (n.linkRssi == null ? '' : n.deploy ? 'bad' : n.linkRssi <= thr + 5 ? 'warn' : 'ok');
    $('d-flight').textContent = n.flightPending ? 'Wysyłam polecenie do beacona…'
      : flying ? 'Tryb lotu: pomiar co 10 s, zostało ' + Math.ceil(n.flightLeft / 60) + ' min'
      : 'Tryb zwykły: pomiar co minutę';

    if (!flying) {
      verdict('none', 'Beacon nie jest w trybie lotu',
        'Beacon jest w trybie lotu przez 20 min od włączenia. Włącz go ponownie przyciskiem poniżej przed startem drona.');
    } else if (ageS > 35) {
      verdict('bad', 'BRAK ŁĄCZNOŚCI – ZAWRÓĆ', 'Ostatni sygnał ' + ageS + ' s temu. Wróć bliżej centrali i rozstaw węzeł tam.');
    } else if (n.deploy) {
      verdict('bad', 'ROZSTAW WĘZEŁ TERAZ', 'Sygnał ' + n.linkRssi + ' dBm, próg ' + thr +
        ' dBm. Postaw beacon tutaj, potem kliknij „Węzeł rozstawiony”.');
    } else if (n.linkRssi == null) {
      verdict('none', 'Czekam na pomiar', 'W trybie lotu beacon wysyła sygnał życia co 10 s.');
    } else if (n.linkRssi <= thr + 5) {
      verdict('warn', 'ZARAZ ROZSTAWIENIE', 'Sygnał ' + n.linkRssi + ' dBm, próg ' + thr + ' dBm. Leć wolniej.');
    } else {
      verdict('ok', 'MOŻNA LECIEĆ DALEJ', 'Sygnał ' + n.linkRssi + ' dBm, alarm przy ' + thr + ' dBm.');
    }
    drawSpark(samples[n.id] || [], thr);
  }

  // Recent measurements, the threshold as a dashed line.
  function drawSpark(list, thr) {
    var lo = Math.min(thr - 15, Math.min.apply(null, list.concat([thr])));
    var hi = Math.max(thr + 25, Math.max.apply(null, list.concat([thr])));
    var y = function (v) { return 66 - (v - lo) / (hi - lo) * 62; };
    var html = '<line x1="0" x2="300" y1="' + y(thr) + '" y2="' + y(thr) + '" class="req"/>';
    if (list.length > 1) {
      html += '<polyline points="' + list.map(function (v, i) {
        return (i / (list.length - 1) * 300).toFixed(1) + ',' + y(v).toFixed(1);
      }).join(' ') + '"/>';
    }
    $('d-spark').innerHTML = html;
  }

  // ---------------- controls ----------------
  function open(id) {
    if (id) nodeId = id;
    $('drone').hidden = false;
    renderAlert();
    render();
  }
  function close() {
    $('drone').hidden = true;
    renderAlert();
  }
  $('drone-node').addEventListener('change', function () { nodeId = this.value; render(); });
  $('drone-btn').addEventListener('click', function () { open(); });
  $('deploy-alert').addEventListener('click', function () { open(this.dataset.node); });
  $('drone-close').addEventListener('click', close);
  $('drone').addEventListener('click', function (e) { if (e.target === this) close(); });
  document.addEventListener('keydown', function (e) { if (e.key === 'Escape') close(); });

  // Flight mode on the beacon: sent with the answer to its next heartbeat.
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
