#!/usr/bin/env python3
"""Preview server for the phone form: serves data/ and fakes the node's API.

Usage: python3 mock-server.py [port]   (default 8091), then open http://localhost:8091/
(localhost counts as a secure page, so the browser still offers GPS). http://localhost:8091/portal.html
shows the captive-portal landing page. Edit files in data/ and reload. No ESP32 needed.

Fake behaviour for every report: queued, radio try 1 after 2 s, try 2 after 8 s, delivered after 14 s.
About 10 s later the centre answers. A message from the phone (follow-up) is delivered after 6 s and the
centre answers it 8 s later.
The preview has no real GPS: the served index.html gets a fake position (The Tides, Wioślarska 8).
Add ?gps=off to the address to test the page with location denied.
The signal bars (radio link to the centre) cycle 4, 3, 2, 1, 0 every 8 s.
"""
import json
import os
import sys
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8091
HOST = "siec-awaryjna.duckdns.org"     # what the node puts into portal.html (from host.txt)
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), "data"))

# Fake geolocation, injected into index.html only by this preview server (never on the node).
FAKE_GPS = """<script>
(function () {
  var pos = { coords: { latitude: 52.23180, longitude: 21.04090, accuracy: 12 }, timestamp: Date.now() };
  var geo = {
    getCurrentPosition: function (ok) { setTimeout(function () { ok(pos); }, 800); },
    watchPosition: function (ok) { setTimeout(function () { ok(pos); }, 800); return 1; },
    clearWatch: function () {}
  };
  Object.defineProperty(navigator, 'geolocation', { value: geo, configurable: true });
})();
</script>
"""
DENIED_GPS = """<script>
(function () {
  var err = { code: 1, message: 'denied' };
  var geo = {
    getCurrentPosition: function (ok, bad) { setTimeout(function () { bad && bad(err); }, 500); },
    watchPosition: function (ok, bad) { setTimeout(function () { bad && bad(err); }, 500); return 1; },
    clearWatch: function () {}
  };
  Object.defineProperty(navigator, 'geolocation', { value: geo, configurable: true });
})();
</script>
"""

REPLIES = ["Zgłoszenie przyjęte. Pomoc jest w drodze. Zostań na miejscu.",
           "Dziękujemy, przekazaliśmy ratownikom.",
           "Ratownicy będą za ok. 20 minut."]
reports = {}     # (from, id) -> {"t": time received, "seen": int}
followups = {}   # (from, id, n) -> time received


def state(r):
    age = time.time() - r["t"]
    if age < 2:
        return "queued", 0
    if age < 8:
        return "sent", 1
    if age < 14:
        return "sent", 2
    return "ack", 2


class Handler(SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def end_headers(self):
        self.send_header("Cache-Control", "no-store")
        super().end_headers()

    def json(self, obj, code=200):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def html(self, text):
        body = text.encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def body(self):
        return json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")

    def do_GET(self):
        url = urlparse(self.path)
        now = time.time()
        if url.path == "/api/status":
            frm = parse_qs(url.query).get("from", [""])[0]
            msgs, reps, fol = [], [], []
            for (f, rid), r in reports.items():
                if f != frm:
                    continue
                st, tries = state(r)
                msgs.append(dict(id=rid, status=st, tries=tries))
                # Reply 1 after the report, one more 8 s after each delivered follow-up.
                n = 1 if st == "ack" and now - r["t"] > 24 else 0
                n += sum(1 for (ff, fid, _), t in followups.items() if ff == f and fid == rid and now - t > 14)
                if n:
                    reps.append(dict(ref=rid, seq=n, text=REPLIES[min(n, len(REPLIES)) - 1], seen=r["seen"] >= n))
            for (f, rid, n), t in followups.items():
                if f == frm:
                    fol.append(dict(ref=rid, n=n, status="ack" if now - t > 6 else "sent"))
            # Signal bars cycle 4,3,2,1,0 every 8 s, so every look can be checked.
            bars = [4, 3, 2, 1, 0][int(now / 8) % 5]
            return self.json(dict(node=dict(id="51376", lora=True, clients=1, bars=bars), messages=msgs, replies=reps,
                                  followups=fol))
        if url.path in ("/", "/index.html"):
            with open("index.html", encoding="utf-8") as f:
                html = f.read()
            gps = DENIED_GPS if "gps=off" in url.query else FAKE_GPS
            return self.html(html.replace('<script src="app.js"></script>', gps + '<script src="app.js"></script>'))
        if url.path == "/portal.html":
            with open("portal.html", encoding="utf-8") as f:
                return self.html(f.read().replace("%HOST%", HOST))
        return super().do_GET()

    def do_POST(self):
        url = urlparse(self.path)
        b = self.body()
        if url.path == "/api/send":
            has_gps = "lat" in b and "lon" in b
            if not has_gps and not b.get("loc"):
                return self.json(dict(ok=False, error="missing fields or position"), 400)
            key = (b.get("from"), b.get("id"))
            if key not in reports:
                reports[key] = dict(t=time.time(), seen=0)
            return self.json(dict(ok=True, status=state(reports[key])[0]))
        if url.path == "/api/followup":
            key = (b.get("from"), b.get("id"))
            if key not in reports:
                return self.json(dict(ok=False, error="unknown report"), 404)
            followups.setdefault((key[0], key[1], b.get("n")), time.time())
            return self.json(dict(ok=True))
        if url.path == "/api/seen":
            r = reports.get((b.get("from"), b.get("id")))
            if r:
                r["seen"] = max(r["seen"], b.get("n", 0))
            return self.json(dict(ok=bool(r)))
        self.json(dict(ok=False, error="unknown"), 400)


print(f"Form preview: http://localhost:{PORT}/")
ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
