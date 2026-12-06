// Operator panel for the central LoRa unit.
//   GET  /api/state?since=SEQ  -> {seq, nowMs, epoch, lora, reports:[...changed], nodes:[...]}
//   POST /api/reply            {key, text}    queued; several replies may be on their way at once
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
  // Delivery steps of one reply: queued in the centre, sent by radio, stored on the node, shown on the phone.
  var REPLY_STEPS = ['W kolejce', 'Nadane radiem', 'Na węźle', 'Odczytane'];
  function replyStep(x) {
    if (x.status === 'seen') return 4;
    if (x.status === 'delivered') return 3;
    return x.tries ? 2 : 1;
  }
  function replyText(x) {
    if (x.status === 'seen') return 'Odczytane na telefonie';
    if (x.status === 'delivered') return 'Dotarło do węzła · czeka, aż telefon je pokaże';
    return x.tries ? 'W drodze · nadano ' + x.tries + '× · ponawiam do skutku' : 'Czeka na nadanie radiem';
  }
  var REPLY_TAG = { sending: 'odp. w drodze', delivered: 'odp. dostarczona', seen: 'odp. odczytana' };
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
  var gen = null;            // history reset number from /api/state
  var serverNowMs = 0, serverSeenAt = 0;
  var selected = null;
  var filter = 'open';
  // Order of the list: prio = urgency (critical, urgent, info), then newest; new / old = time received.
  // Closed reports always go last. Remembered in this browser.
  var sortBy = 'prio';
  try { sortBy = localStorage.getItem('panel.sort') || 'prio'; } catch (e) {}
  var firstLoad = true;
  var lastNodesJson = '';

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
        // History reset (here or in another operator's panel): start over with a clean page.
        if (gen !== null && s.gen !== gen) { location.reload(); return; }
        gen = s.gen;
        serverNowMs = s.nowMs;
        serverSeenAt = Date.now();
        since = s.seq;
        if (!s.epoch) post('/api/time', { ms: Date.now() }).catch(function () {});

        (s.reports || []).forEach(function (r) {
          var old = reports[r.key];
          reports[r.key] = r;
          if (!old && !firstLoad) toast('Nowe zgłoszenie: ' + info(r.code)[0]);
          else if (old && (r.followups || []).length > (old.followups || []).length)
            toast('Nowa wiadomość od zgłaszającego: ' + info(r.code)[0]);
        });
        var nodesJson = JSON.stringify(s.nodes || []);
        var changed = firstLoad || (s.reports || []).length > 0 || nodesJson !== lastNodesJson;
        nodes = s.nodes || [];
        lastNodesJson = nodesJson;
        firstLoad = false;
        setLink(s.lora ? 'ok' : 'bad', s.lora ? 'Radio LoRa działa' : 'Radio LoRa nie działa');
        if (changed) render();     // rebuilding the list on every poll would eat clicks
        document.dispatchEvent(new CustomEvent('panelstate', { detail: s }));   // drone.js listens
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
        var ta = reportTime(a) || 0, tb = reportTime(b) || 0;
        if (sortBy === 'old') return ta - tb;
        if (sortBy === 'prio') {
          var la = LEVEL_RANK[info(a.code)[1]], lb = LEVEL_RANK[info(b.code)[1]];
          if (la !== lb) return la - lb;
        }
        return tb - ta;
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
      if (REPLY_TAG[r.replyStatus]) {
        var rt = document.createElement('span');
        rt.className = 'tag reply-' + r.replyStatus;
        rt.textContent = REPLY_TAG[r.replyStatus];
        sub.appendChild(rt);
      }
      if (r.lat == null) {
        var ng = document.createElement('span');
        ng.className = 'tag nogps';
        ng.textContent = 'bez GPS';
        sub.appendChild(ng);
      }
      if (unread(r)) {
        var un = document.createElement('span');
        un.className = 'tag unread';
        un.textContent = 'nowa wiadomość';
        sub.appendChild(un);
      }
      sub.appendChild(document.createTextNode(
        r.people + ' os. · ' + r.injured + ' rann. · ' +
        (r.loc || r.text || (r.lat != null ? r.lat.toFixed(4) + ', ' + r.lon.toFixed(4) : ''))));
      list.appendChild(li);
    });

    renderBeacons();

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

    // No GPS: the phone could not get a position and the person typed an address (in loc).
    var hasGps = r.lat != null;
    $('gps-yes').hidden = !hasGps;
    $('gps-no').hidden = hasGps;
    $('loc-h').textContent = hasGps ? 'Lokalizacja GPS' : 'Lokalizacja';
    if (hasGps) {
      var lat = r.lat.toFixed(5), lon = r.lon.toFixed(5);
      $('c-dd').textContent = lat + ', ' + lon;
      $('c-dm').textContent = toDM(r.lat, 'N', 'S', 2) + ' ' + toDM(r.lon, 'E', 'W', 3);
      $('c-dms').textContent = toDMS(r.lat, 'N', 'S') + ' ' + toDMS(r.lon, 'E', 'W');
      $('d-acc').textContent = 'Dokładność ±' + r.acc + ' m';
      $('osm').href = 'https://www.openstreetmap.org/?mlat=' + lat + '&mlon=' + lon + '#map=18/' + lat + '/' + lon;
      $('gmaps').href = 'https://www.google.com/maps?q=' + lat + ',' + lon;
    } else {
      $('d-addr').textContent = r.loc || '—';
    }

    renderThread(r);
    if (unread(r)) { markRead(r); render(); return; }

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

    meter();
  }

  // Conversation: messages from the phone (left) and the operator's replies (right) in time order.
  // Each reply shows how far it got: queued, sent by radio, on the node, read on the phone.
  function itemTime(x) { return x.at ? x.at * 1000 : x.ms ? serverSeenAt - (serverNowMs - x.ms) : 0; }
  function renderThread(r) {
    var items = (r.followups || []).map(function (f) { return { who: 'phone', x: f, t: itemTime(f), k: 0 }; })
      .concat((r.replies || []).map(function (x) { return { who: 'centre', x: x, t: itemTime(x), k: 1 }; }));
    // Unknown times (clock not set before a restart) go by number, after the known ones.
    items.sort(function (a, b) { return (a.t || 9e15) - (b.t || 9e15) || a.k - b.k || a.x.n - b.x.n; });
    var ul = $('thread');
    ul.innerHTML = '';
    $('thread-empty').hidden = items.length > 0;
    items.forEach(function (it) {
      var li = document.createElement('li');
      li.className = 'msg ' + it.who;
      var head = document.createElement('div');
      head.className = 'msg-head';
      head.textContent = (it.who === 'phone' ? 'Zgłaszający' : 'Centrum · odpowiedź ' + it.x.n) + (it.t ? ' · ' + hhmm(it.t) : '');
      var p = document.createElement('p');
      p.textContent = it.x.text;
      li.appendChild(head);
      li.appendChild(p);
      if (it.who === 'centre') {
        var step = replyStep(it.x);
        var bar = document.createElement('ol');
        bar.className = 'rsteps';
        REPLY_STEPS.forEach(function (name, i) {
          var s = document.createElement('li');
          s.className = i < step ? 'done' : '';
          if (i === step - 1 && step < 4) s.className += ' now';
          s.textContent = name;
          bar.appendChild(s);
        });
        var st = document.createElement('div');
        st.className = 'msg-status ' + it.x.status;
        st.textContent = replyText(it.x);
        li.appendChild(bar);
        li.appendChild(st);
      }
      ul.appendChild(li);
    });
  }

  // ---------------- actions ----------------
  $('list').addEventListener('click', function (e) {
    var li = e.target.closest('.item');
    if (li) { selected = li.dataset.key; render(); }
  });

  $('sort').value = sortBy;
  if ($('sort').value !== sortBy) $('sort').value = sortBy = 'prio';
  $('sort').addEventListener('change', function () {
    sortBy = this.value;
    try { localStorage.setItem('panel.sort', sortBy); } catch (e) {}
    render();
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

  // Coordinate formats. Only ASCII characters besides the degree sign, so every GPS app and map
  // search box accepts a pasted value.
  //   DM:  N 52°13.786' E 021°00.707'   (handheld GPS, Garmin: hemisphere first, zero-padded)
  //   DMS: 52°13'47.2"N 21°00'42.4"E    (Google Maps accepts it too)
  function pad(n, width) { var s = String(n); while (s.length < width) s = '0' + s; return s; }
  function toDM(v, pos, neg, degWidth) {
    var a = Math.abs(v), d = Math.floor(a), m = (a - d) * 60;
    if (+m.toFixed(3) >= 60) { d++; m = 0; }
    var mm = m.toFixed(3);
    return (v < 0 ? neg : pos) + ' ' + pad(d, degWidth) + '°' + (+mm < 10 ? '0' : '') + mm + "'";
  }
  function toDMS(v, pos, neg) {
    var a = Math.abs(v), d = Math.floor(a), mf = (a - d) * 60, m = Math.floor(mf), s = (mf - m) * 60;
    if (+s.toFixed(1) >= 60) { s = 0; m++; }
    if (m >= 60) { m = 0; d++; }
    var ss = s.toFixed(1);
    return d + '°' + pad(m, 2) + "'" + (+ss < 10 ? '0' : '') + ss + '"' + (v < 0 ? neg : pos);
  }

  // The panel runs over plain HTTP, where navigator.clipboard is missing, and some browsers refuse it
  // anyway: fall back to execCommand.
  function copyText(text) {
    if (navigator.clipboard && window.isSecureContext) {
      return navigator.clipboard.writeText(text).catch(function () { return legacyCopy(text); });
    }
    return legacyCopy(text);
  }
  function legacyCopy(text) {
    var ta = document.createElement('textarea');
    ta.value = text;
    ta.style.position = 'fixed';
    ta.style.opacity = '0';
    document.body.appendChild(ta);
    ta.select();
    var ok = document.execCommand('copy');
    ta.remove();
    return ok ? Promise.resolve() : Promise.reject();
  }

  document.querySelectorAll('.copy').forEach(function (b) {
    b.addEventListener('click', function () {
      var text = $(b.dataset.copy).textContent;
      copyText(text).then(function () {
        toast('Skopiowano: ' + text);
        b.classList.add('done');
        b.textContent = 'Skopiowano';
        setTimeout(function () { b.classList.remove('done'); b.textContent = 'Kopiuj'; }, 2000);
      }, function () { toast('Nie udało się skopiować. Zaznacz tekst i skopiuj ręcznie.'); });
    });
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
    var r = selected && reports[selected];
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
        if (!res.ok) throw res;
        $('reply').value = '';
        var rep = reports[selected];
        rep.replies = (rep.replies || []).concat([{ n: res.n || (rep.replyN || 0) + 1, text: text, status: 'sending',
                                                    tries: 0, at: 0, ms: serverNowMs + (Date.now() - serverSeenAt) }]);
        rep.replyN = res.n || (rep.replyN || 0) + 1;
        rep.replyStatus = 'sending';
        renderDetail();
        toast('Odpowiedź w kolejce do wysłania');
        poll();
      })
      .catch(function (res) {
        toast(res && res.error === 'too many replies on their way'
          ? 'Za dużo odpowiedzi czeka na dostarczenie. Spróbuj za chwilę.'
          : 'Nie udało się wysłać odpowiedzi.');
        meter();
      });
  });

  // ---------------- unread follow-ups ----------------
  // How many follow-ups of each report the operator has seen, kept in this browser.
  var readCount = {};
  try { readCount = JSON.parse(localStorage.getItem('panel.read') || '{}'); } catch (e) {}
  function unread(r) { return (r.followups || []).length > (readCount[r.key] || 0); }
  function markRead(r) {
    readCount[r.key] = (r.followups || []).length;
    try { localStorage.setItem('panel.read', JSON.stringify(readCount)); } catch (e) {}
  }

  // ---------------- beacons ----------------
  // Dropdown in the top bar: every beacon (node) heard since the centre started, with its state.
  // A beacon sends a heartbeat every ~60 s; after NODE_STALE_MS of silence it is shown as offline.
  function uptime(min) {
    if (min < 60) return min + ' min';
    var h = Math.floor(min / 60);
    return h < 48 ? h + ' h ' + (min % 60) + ' min' : Math.floor(h / 24) + ' dni';
  }

  // Last known online state per beacon: a change is announced, so the operator notices a beacon
  // that went silent (battery, moved out of range) even with the list closed.
  var beaconWasOnline = {};

  function renderBeacons() {
    var now = serverNowMs + (Date.now() - serverSeenAt);
    var off = 0;
    var list = $('beacon-list');
    list.innerHTML = '';
    nodes.slice().sort(function (a, b) { return a.id < b.id ? -1 : 1; }).forEach(function (n) {
      var age = Math.max(0, now - n.lastMs);
      var online = age <= NODE_STALE_MS;
      if (!online) off++;
      if (beaconWasOnline[n.id] === true && !online) toast('Beacon ' + n.id + ': brak sygnału (ostatni ' + ago(age) + '). Sprawdź zasilanie i zasięg.');
      if (beaconWasOnline[n.id] === false && online) toast('Beacon ' + n.id + ' znowu nadaje.');
      beaconWasOnline[n.id] = online;
      var open = Object.keys(reports).filter(function (k) {
        return reports[k].node === n.id && reports[k].state !== 'closed';
      }).length;

      var li = document.createElement('li');
      li.className = 'beacon' + (online ? '' : ' off');
      li.innerHTML = '<div class="beacon-top"><span class="dot"></span><span class="beacon-id"></span>' +
        '<span class="beacon-state"></span></div><div class="beacon-grid"></div>';
      li.querySelector('.dot').style.background = online ? '#22c55e' : '#ef4444';
      li.querySelector('.beacon-id').textContent = n.id;
      li.querySelector('.beacon-state').textContent = online ? 'działa' : 'brak sygnału';
      var grid = li.querySelector('.beacon-grid');
      [
        ['Ostatni sygnał', ago(age)],
        // Behind a relay: the centre does not hear this beacon itself, the relay passes its packets on.
        n.via ? ['Łączność', 'przez beacon ' + n.via + (n.hops > 1 ? ' (' + n.hops + ' przeskoki)' : '')]
              : ['Centrala słyszy beacon', n.rssi + ' dBm · SNR ' + n.snr.toFixed(1)],
        [n.via ? 'Beacon słyszy pośrednika' : 'Beacon słyszy centralę',
          n.downRssi == null ? 'brak danych' : n.downRssi + ' dBm · SNR ' + n.downSnr.toFixed(1)],
        ['Telefony w sieci', String(n.clients)],
        ['Czeka na wysłanie', String(n.pending)],
        ['Otwarte zgłoszenia', String(open)],
        ['Czas pracy', uptime(n.uptimeMin)],
        ['Tryb lotu', !n.flightLeft ? 'wyłączony' : n.deploy ? 'ROZSTAW WĘZEŁ' : 'zostało ' + Math.ceil(n.flightLeft / 60) + ' min']
      ].forEach(function (row) {
        var label = document.createElement('span');
        label.textContent = row[0];
        var val = document.createElement('b');
        val.textContent = row[1];
        var cell = document.createElement('div');
        cell.appendChild(label);
        cell.appendChild(document.createElement('br'));
        cell.appendChild(val);
        grid.appendChild(cell);
      });
      list.appendChild(li);
    });
    $('beacons-empty').hidden = nodes.length > 0;
    var btn = $('beacons-btn');
    btn.className = 'pill beacons-btn ' + (!nodes.length ? 'warn' : off ? 'bad' : 'ok');
    $('beacons-text').textContent = !nodes.length ? 'Brak beaconów'
      : nodes.length === 1 ? 'Beacon ' + nodes[0].id + (off ? ' · brak sygnału' : ' · działa')
      : 'Beacony: ' + (nodes.length - off) + '/' + nodes.length + ' działa';
  }

  $('beacons-btn').addEventListener('click', function (e) {
    e.stopPropagation();
    var open = $('beacons-menu').hidden;
    $('beacons-menu').hidden = !open;
    $('beacons-btn').setAttribute('aria-expanded', String(open));
  });
  document.addEventListener('click', function (e) {
    if ($('beacons-menu').hidden || e.target.closest('.beacons')) return;
    $('beacons-menu').hidden = true;
    $('beacons-btn').setAttribute('aria-expanded', 'false');
  });
  document.addEventListener('keydown', function (e) {
    if (e.key === 'Escape') { $('beacons-menu').hidden = true; $('beacons-btn').setAttribute('aria-expanded', 'false'); }
  });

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

  // ---------------- history reset (hidden) ----------------
  // Five quick clicks on the red "SOS" mark: clean slate before a presentation. Clears the centre,
  // the beacons (X packet) and the history on the phones; see apiReset() in esp32-central.ino.
  var markClicks = [];
  document.querySelector('.mark').addEventListener('click', function () {
    var now = Date.now();
    markClicks = markClicks.filter(function (t) { return now - t < 3000; }).concat([now]);
    if (markClicks.length < 5) return;
    markClicks = [];
    if (!confirm('Wyczyścić historię całego systemu?\n\nZnikną wszystkie zgłoszenia, odpowiedzi, wiadomości ' +
                 'i log radiowy w centrali, zgłoszenia w beaconach i historia na telefonach. Tego nie da się cofnąć.')) return;
    post('/api/reset', { confirm: 'RESET' })
      .then(function (res) { if (!res.ok) throw res; location.reload(); })
      .catch(function () { toast('Nie udało się wyczyścić historii.'); });
  });

  poll();
  setInterval(poll, POLL_MS);
  setInterval(render, 15000);     // refresh "x min temu"
})();
