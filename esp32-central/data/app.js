// Operator panel for the central LoRa unit.
//   GET  /api/state?since=SEQ  -> {seq, nowMs, epoch, lora, reports:[...changed], nodes:[...]}
//   POST /api/reply            {key, text}
//   POST /api/status           {key, state}   state: new | accepted | progress | closed
//   POST /api/time             {ms}           sets the unit's clock from this browser
(function () {
  'use strict';

  var CODES = {
    MED:  ['Potrzebna pomoc medyczna', 'critical'],
    UNC:  ['Osoba nieprzytomna', 'critical'],
    TRP:  ['Osoba uwięziona', 'critical'],
    FIR:  ['Pożar', 'critical'],
    FLD:  ['Zalanie', 'urgent'],
    EVA:  ['Potrzebna ewakuacja', 'urgent'],
    SUP:  ['Brak wody, jedzenia, leków', 'urgent'],
    MIS:  ['Zaginiona osoba', 'urgent'],
    SAFE: ['Jestem bezpieczny', 'info'],
    OTH:  ['Inne', 'info']
  };
  var LEVEL_NAME = { critical: 'Krytyczne', urgent: 'Pilne', info: 'Informacja' };
  var LEVEL_RANK = { critical: 0, urgent: 1, info: 2 };
  var STATE_NAME = { 'new': 'Nowe', accepted: 'Przyjęte', progress: 'W realizacji', closed: 'Zamknięte' };
  var REPLY_STATUS = {
    sending:   'Wysyłanie przez radio…',
    delivered: 'Dostarczone do węzła',
    failed:    'Nie dostarczono. Wyślij ponownie.'
  };
  var QUICK = [
    'Zgłoszenie przyjęte. Pomoc jest w drodze.',
    'Zostań na miejscu. Ratownicy dotrą jak najszybciej.',
    'Jeśli możesz bezpiecznie, idź do najbliższego punktu ewakuacji.',
    'Opisz stan rannych: czy są przytomni, czy krwawią?',
    'Ratownicy są w pobliżu. Daj znak głosem lub światłem.'
  ];
  var REPLY_LIMIT = 160;
  var POLL_MS = 2000;
  var NODE_STALE_MS = 3 * 60 * 1000;

  var $ = function (id) { return document.getElementById(id); };
  var enc = new TextEncoder();

  var reports = {};          // key -> report
  var nodes = [];
  var since = 0;
  var serverNowMs = 0, serverSeenAt = 0;
  var selected = null;
  var filter = 'open';
  var firstLoad = true;
  var lastNodesJson = '';
  var soundOn = false, audio = null;

  function info(code) { return CODES[code] || ['Kod ' + code, 'info']; }

  // Wall-clock time of a report: epoch from the unit, else derived from its uptime.
  function reportTime(r) {
    if (r.at) return r.at * 1000;
    if (r.ms) return serverSeenAt - (serverNowMs - r.ms);
    return null;
  }
  function hhmm(ts) {
    if (!ts) return '--:--';
    var d = new Date(ts);
    return ('0' + d.getHours()).slice(-2) + ':' + ('0' + d.getMinutes()).slice(-2);
  }
  function ago(ms) {
    var s = Math.round(ms / 1000);
    if (s < 60) return s + ' s temu';
    if (s < 3600) return Math.round(s / 60) + ' min temu';
    return Math.round(s / 3600) + ' h temu';
  }

  // ---------------- data ----------------
  function post(url, body) {
    return fetch(url, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) })
      .then(function (r) { return r.json(); });
  }

  function poll() {
    fetch('/api/state?since=' + since, { cache: 'no-store' })
      .then(function (r) { return r.json(); })
      .then(function (s) {
        serverNowMs = s.nowMs;
        serverSeenAt = Date.now();
        since = s.seq;
        if (!s.epoch) post('/api/time', { ms: Date.now() }).catch(function () {});

        var alarm = false;
        (s.reports || []).forEach(function (r) {
          var isNew = !reports[r.key];
          reports[r.key] = r;
          if (isNew && !firstLoad) {
            if (info(r.code)[1] === 'critical') alarm = true;
            toast('Nowe zgłoszenie: ' + info(r.code)[0]);
          }
        });
        var nodesJson = JSON.stringify(s.nodes || []);
        var changed = firstLoad || (s.reports || []).length > 0 || nodesJson !== lastNodesJson;
        nodes = s.nodes || [];
        lastNodesJson = nodesJson;
        firstLoad = false;
        setLink(s.lora ? 'ok' : 'bad', s.lora ? 'Radio LoRa działa' : 'Radio LoRa nie działa');
        if (alarm) beep();
        if (changed) render();     // rebuilding the list on every poll would eat clicks
      })
      .catch(function () { setLink('bad', 'Brak połączenia z centralą'); });
  }

  // ---------------- rendering ----------------
  function sorted() {
    return Object.keys(reports).map(function (k) { return reports[k]; })
      .filter(function (r) {
        if (filter === 'open') return r.state !== 'closed';
        if (filter === 'new') return r.state === 'new';
        return true;
      })
      .sort(function (a, b) {
        if ((a.state === 'closed') !== (b.state === 'closed')) return a.state === 'closed' ? 1 : -1;
        var la = LEVEL_RANK[info(a.code)[1]], lb = LEVEL_RANK[info(b.code)[1]];
        if (la !== lb) return la - lb;
        return (reportTime(b) || 0) - (reportTime(a) || 0);
      });
  }

  function render() {
    var all = Object.keys(reports).map(function (k) { return reports[k]; });
    var open = all.filter(function (r) { return r.state !== 'closed'; });
    $('n-open').textContent = open.length;
    $('n-crit').textContent = open.filter(function (r) { return info(r.code)[1] === 'critical'; }).length;
    $('n-urg').textContent = open.filter(function (r) { return info(r.code)[1] === 'urgent'; }).length;
    var fresh = all.filter(function (r) { return r.state === 'new'; }).length;
    document.title = (fresh ? '(' + fresh + ') ' : '') + 'Centrum kryzysowe · zgłoszenia';

    var list = $('list');
    list.innerHTML = '';
    var items = sorted();
    $('empty').hidden = items.length > 0;
    items.forEach(function (r) {
      var li = document.createElement('li');
      var lvl = info(r.code)[1];
      li.dataset.key = r.key;
      li.className = 'item ' + lvl + (r.key === selected ? ' sel' : '') + (r.state === 'closed' ? ' closed' : '') + (r.state === 'new' ? ' fresh' : '');
      li.innerHTML = '<div class="item-top"><span class="item-title"></span><span class="item-time"></span></div><div class="item-sub"></div>';
      li.querySelector('.item-title').textContent = info(r.code)[0];
      li.querySelector('.item-time').textContent = hhmm(reportTime(r));
      var sub = li.querySelector('.item-sub');
      var tag = document.createElement('span');
      tag.className = 'tag ' + r.state;
      tag.textContent = STATE_NAME[r.state];
      sub.appendChild(tag);
      sub.appendChild(document.createTextNode(
        r.people + ' os. · ' + r.injured + ' rann. · ' + (r.loc || r.text || r.lat.toFixed(4) + ', ' + r.lon.toFixed(4))));
      list.appendChild(li);
    });

    var nl = $('nodes');
    nl.innerHTML = '';
    $('nodes-empty').hidden = nodes.length > 0;
    nodes.forEach(function (n) {
      var age = serverNowMs - n.lastMs;
      var li = document.createElement('li');
      li.className = 'node' + (age > NODE_STALE_MS ? ' stale' : '');
      var l = document.createElement('span');
      l.innerHTML = '<b></b> · ' ;
      l.firstChild.textContent = n.id;
      l.appendChild(document.createTextNode(n.clients + ' tel. · kolejka ' + n.pending));
      var r = document.createElement('span');
      r.textContent = ago(age) + ' · ' + n.rssi + ' dBm';
      li.appendChild(l);
      li.appendChild(r);
      nl.appendChild(li);
    });

    renderDetail();
  }

  function renderDetail() {
    var r = selected && reports[selected];
    $('placeholder').hidden = !!r;
    $('report').hidden = !r;
    if (!r) return;

    var i = info(r.code);
    $('d-level').className = 'level ' + i[1];
    $('d-level').textContent = LEVEL_NAME[i[1]];
    $('d-title').textContent = i[0];
    $('d-time').textContent = 'Odebrano ' + hhmm(reportTime(r));

    var lat = r.lat.toFixed(5), lon = r.lon.toFixed(5);
    $('d-coords').textContent = lat + ', ' + lon;
    $('d-acc').textContent = 'Dokładność ±' + r.acc + ' m';
    $('osm').href = 'https://www.openstreetmap.org/?mlat=' + lat + '&mlon=' + lon + '#map=18/' + lat + '/' + lon;
    $('gmaps').href = 'https://www.google.com/maps?q=' + lat + ',' + lon;

    $('d-people').textContent = r.people;
    $('d-injured').textContent = r.injured;
    $('d-loc').textContent = r.loc || '—';
    $('d-name').textContent = r.name || '—';
    $('d-text').textContent = r.text || 'Brak dodatkowej wiadomości.';
    $('d-radio').textContent = 'Węzeł ' + r.node + ' · telefon ' + r.from + ' · zgłoszenie nr ' + r.id +
      ' · sygnał ' + r.rssi + ' dBm, SNR ' + r.snr.toFixed(1) + (r.dupes ? ' · powtórzeń ' + r.dupes : '');

    Array.prototype.forEach.call($('states').children, function (b) {
      b.classList.toggle('on', b.dataset.state === r.state);
    });

    var has = r.replyStatus && r.replyStatus !== 'none';
    $('last-reply').hidden = !has;
    if (has) {
      $('last-reply').className = 'last-reply ' + r.replyStatus;
      $('last-reply-status').textContent = 'Ostatnia odpowiedź · ' + REPLY_STATUS[r.replyStatus];
      $('last-reply-text').textContent = r.reply;
    }
  }

  // ---------------- actions ----------------
  $('list').addEventListener('click', function (e) {
    var li = e.target.closest('.item');
    if (li) { selected = li.dataset.key; render(); }
  });

  document.querySelectorAll('.filter').forEach(function (b) {
    b.addEventListener('click', function () {
      filter = b.dataset.filter;
      document.querySelectorAll('.filter').forEach(function (x) { x.classList.toggle('active', x === b); });
      render();
    });
  });

  $('states').addEventListener('click', function (e) {
    var st = e.target.dataset && e.target.dataset.state;
    if (!st || !selected) return;
    post('/api/status', { key: selected, state: st })
      .then(function (res) { if (!res.ok) throw 0; reports[selected].state = st; render(); })
      .catch(function () { toast('Nie udało się zmienić statusu.'); });
  });

  $('copy').addEventListener('click', function () {
    var text = $('d-coords').textContent;
    var done = function () { toast('Skopiowano: ' + text); };
    if (navigator.clipboard && window.isSecureContext) navigator.clipboard.writeText(text).then(done);
    else {
      var ta = document.createElement('textarea');
      ta.value = text; document.body.appendChild(ta); ta.select();
      document.execCommand('copy'); ta.remove(); done();
    }
  });

  QUICK.forEach(function (q) {
    var b = document.createElement('button');
    b.type = 'button';
    b.textContent = q;
    b.addEventListener('click', function () { $('reply').value = q; meter(); $('reply').focus(); });
    $('quick').appendChild(b);
  });

  function meter() {
    var left = REPLY_LIMIT - enc.encode($('reply').value.trim()).length;
    $('reply-bytes').textContent = left >= 0 ? 'zostało ' + left + ' bajtów' : 'za długie o ' + (-left) + ' bajtów';
    $('reply-bytes').classList.toggle('over', left < 0);
    $('reply-send').disabled = left < 0 || left === REPLY_LIMIT;
  }
  $('reply').addEventListener('input', meter);
  meter();

  $('reply-form').addEventListener('submit', function (e) {
    e.preventDefault();
    var text = $('reply').value.trim();
    if (!selected || !text) return;
    $('reply-send').disabled = true;
    post('/api/reply', { key: selected, text: text })
      .then(function (res) {
        if (!res.ok) throw 0;
        $('reply').value = '';
        meter();
        toast('Odpowiedź w kolejce do wysłania');
        poll();
      })
      .catch(function () { toast('Nie udało się wysłać odpowiedzi.'); meter(); });
  });

  // ---------------- alarm ----------------
  $('sound').addEventListener('click', function () {
    soundOn = !soundOn;
    if (soundOn && !audio) audio = new (window.AudioContext || window.webkitAudioContext)();
    $('sound').setAttribute('aria-pressed', String(soundOn));
    $('sound').textContent = soundOn ? 'Alarm dźwiękowy włączony' : 'Włącz alarm dźwiękowy';
    if (soundOn) beep();
  });

  function beep() {
    if (!soundOn || !audio) return;
    [0, 0.35, 0.7].forEach(function (t) {
      var o = audio.createOscillator(), g = audio.createGain();
      o.type = 'square';
      o.frequency.value = 880;
      g.gain.value = 0.15;
      o.connect(g); g.connect(audio.destination);
      o.start(audio.currentTime + t);
      o.stop(audio.currentTime + t + 0.2);
    });
  }

  // ---------------- misc ----------------
  function setLink(level, text) {
    $('link').className = 'pill ' + level;
    $('link-text').textContent = text;
  }

  var toastTimer;
  function toast(text) {
    $('toast').textContent = text;
    $('toast').hidden = false;
    clearTimeout(toastTimer);
    toastTimer = setTimeout(function () { $('toast').hidden = true; }, 4000);
  }

  poll();
  setInterval(poll, POLL_MS);
  setInterval(render, 15000);     // refresh "x min temu"
})();
