#!/usr/bin/env python3
"""Preview server for the operator panel: serves data/ and fakes the central unit's API.

Usage: python3 mock-server.py [port]   (default 8090), then open http://127.0.0.1:8090/
Edit data/index.html, style.css, app.js and reload the page. No ESP32 needed.

Fake behaviour: every reply on its own goes "sending" (a radio try every 3 s), then "delivered" after
9 s, then "seen" after 18 s. Several replies to one report can be on their way at once.
A new report arrives every 45 s so the alarm and list updates can be checked.
Drone flight: the beacon starts in flight mode and flies away from the centre at 8 m/s (a heartbeat
every 10 s, signal falling with distance), so "Zrzut dronem" can be checked. The simulated distance
is printed in the radio log.
"""
import json
import math
import os
import random
import sys
import time
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8090
os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), "data"))

T0 = time.time()
ms = lambda: int((time.time() - T0) * 1000)
SEQ = [10]


def next_seq():
    SEQ[0] += 1
    return SEQ[0]


def report(node, frm, rid, code, people, injured, lat, lon, acc, loc, name, text, rssi, snr, state="new",
           reply="", reply_status="none", reply_n=0):
    return dict(key=f"{node}:{frm}:{rid}", node=node, **{"from": frm}, id=rid, code=code, people=people,
                injured=injured, lat=lat, lon=lon, acc=acc, loc=loc, name=name, text=text, rssi=rssi, snr=snr,
                at=int(time.time()) - random.randint(60, 1800), ms=0, dupes=random.randint(0, 2), state=state,
                replyStatus=reply_status, replyN=reply_n,
                replies=[dict(n=reply_n, text=reply, status=reply_status, tries=1, at=int(time.time()) - 200, ms=0)]
                if reply_n else [], followups=[], seq=next_seq())


reports = {r["key"]: r for r in [
    report("51376", "7F3C", 1, "UNC", 2, 1, 52.22977, 21.01178, 12, "blok B, 3 piętro, mieszk. 12",
           "Anna 600123456", "mąż upadł, nie reaguje", -97, 6.5),
    report("51376", "22AA", 1, "SUP", 5, 0, 52.23011, 21.0101, 35, "szkoła, sala gimnastyczna", "", "", -110, -3.0,
           "accepted", "Zgłoszenie przyjęte. Pomoc jest w drodze.", "delivered", 1),
    report("51376", "A410", 2, "FLD", 3, 0, 52.2288, 21.0151, 20, "piwnica zalana", "Marek", "woda do kolan",
           -88, 7.1, "progress", "Ratownicy są w pobliżu. Daj znak głosem lub światłem.", "seen", 2),
    report("51376", "E7E7", 1, "EVA", 3, 0, None, None, 0,
           "ul. Wioślarska, szary blok przy rzece, obok przystani kajakowej, 4 piętro", "Ola", "starsza pani na wózku",
           -101, 4.2),
    report("51376", "9B01", 3, "SAFE", 1, 0, 52.2312, 21.0088, 8, "", "Piotr", "jestem u sąsiadów", -80, 9.0,
           "closed"),
]}
reports["51376:A410:2"]["followups"] = [
    dict(n=1, text="woda dalej rośnie, jesteśmy na schodach", at=int(time.time()) - 300, ms=0)]
replying = []   # (key, reply dict, time posted)
radio_log = ["+00:00:00 START centrala uruchomiona, radio OK"]

NEW_REPORTS = [
    ("51376", "C0DE", 1, "TRP", 1, 1, 52.2301, 21.0122, 15, "garaż podziemny, poziom -2", "", "przygnieciona noga"),
    ("51376", "77B2", 1, "FIR", 4, 0, 52.2319, 21.0071, 30, "kamienica, klatka 2", "Ola", "dym na klatce"),
    ("51376", "5E5E", 1, "MED", 1, 0, 52.2295, 21.0133, 9, "", "", "cukrzyca, brak insuliny"),
]


FLIGHT = {"until": time.time() + 1200, "hb": 0.0, "sample": None}
HOME = {"pos": None}                       # centre position, set from the panel
START = (52.23339, 21.03944)               # take-off next to the centre; the drone flies east


def beacon():
    """Fake beacon: in flight mode a fresh heartbeat every 10 s from a drone flying away at 8 m/s."""
    now = time.time()
    flying = now < FLIGHT["until"]
    period = 10 if flying else 60
    if FLIGHT["sample"] is None or now - FLIGHT["hb"] >= period:
        FLIGHT["hb"] = now
        d = 40 + 8 * (now - T0)
        up = round(-48 - 20 * math.log10(d / 40) + random.uniform(-3, 3))
        down = up - 4 + round(random.uniform(-3, 3))
        snr = lambda rssi, noise: round(min(10.5, rssi - noise + random.uniform(-1, 1)), 1)
        lat, lon = START[0], START[1] + d / (111320 * math.cos(math.radians(START[0])))
        FLIGHT["sample"] = dict(lastMs=ms(), rssi=up, snr=snr(up, -116), downRssi=down, downSnr=snr(down, -110),
                                lat=round(lat, 6), lon=round(lon, 6), agl=30, pos="F")
        radio_log.append(time.strftime("%Y-%m-%d %H:%M:%S") + f" RX {up} dBm (symulacja: dron {d:.0f} m od centrali)")
    left = max(0, int(FLIGHT["until"] - now))
    return dict(id="51376", clients=0, uptimeMin=ms() // 60000, pending=0, flightLeft=left,
                flightPending=False, **FLIGHT["sample"])


def tick():
    """Advance fake radio state: reply progress and occasional new reports."""
    now = time.time()
    for item in list(replying):
        key, x, t = item
        r = reports[key]
        tries = min(int((now - t) / 3) + 1, 3)
        if x["status"] == "sending" and tries != x["tries"]:
            x["tries"] = tries
            r["seq"] = next_seq()
        if now - t > 9 and x["status"] == "sending":
            x["status"] = "delivered"
            r["seq"] = next_seq()
        if now - t > 18 and x["status"] == "delivered":
            x["status"] = "seen"
            r["seq"] = next_seq()
            replying.remove(item)
        sts = [y["status"] for y in r["replies"]]
        r["replyStatus"] = "sending" if "sending" in sts else r["replies"][-1]["status"]
    due = int((now - T0) / 45)
    while NEW_REPORTS and due > len([r for r in reports.values() if r["from"] in ("C0DE", "77B2", "5E5E")]):
        r = report(*NEW_REPORTS.pop(0), rssi=random.randint(-115, -70), snr=round(random.uniform(-5, 10), 1))
        r["at"] = int(now)
        reports[r["key"]] = r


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

    def body(self):
        return json.loads(self.rfile.read(int(self.headers.get("Content-Length", 0))) or b"{}")

    def do_GET(self):
        tick()
        url = urlparse(self.path)
        if url.path == "/api/state":
            since = int(parse_qs(url.query).get("since", ["0"])[0])
            return self.json(dict(
                seq=SEQ[0] + 1, nowMs=ms(), epoch=int(time.time()), lora=True, sf=10, txDbm=20, home=HOME["pos"],
                reports=[r for r in reports.values() if r["seq"] >= since],
                nodes=[beacon()]))
        if url.path == "/api/radiolog":
            body = ("\n".join(radio_log) + "\n").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        return super().do_GET()

    def do_POST(self):
        url = urlparse(self.path)
        b = self.body()
        r = reports.get(b.get("key", ""))
        if url.path == "/api/status" and r:
            r.update(state=b["state"], seq=next_seq())
            return self.json(dict(ok=True))
        if url.path == "/api/reply" and r:
            n = r["replyN"] + 1
            x = dict(n=n, text=b["text"], status="sending", tries=0, at=int(time.time()), ms=ms())
            r["replies"].append(x)
            r.update(replyStatus="sending", replyN=n,
                     state="accepted" if r["state"] == "new" else r["state"], seq=next_seq())
            replying.append((r["key"], x, time.time()))
            radio_log.append(time.strftime("%Y-%m-%d %H:%M:%S") +
                             f" TX R|{r['node']}|{r['from']}|{r['id']}|{n}|{b['text']}")
            return self.json(dict(ok=True, n=n))
        if url.path == "/api/home":
            if b.get("node"):
                smp = FLIGHT["sample"] or {}
                HOME["pos"] = dict(lat=smp.get("lat"), lon=smp.get("lon"))
            else:
                HOME["pos"] = dict(lat=b["lat"], lon=b["lon"])
            return self.json(dict(ok=True))
        if url.path == "/api/flight":
            FLIGHT["until"] = time.time() + int(b.get("minutes", 0)) * 60
            return self.json(dict(ok=True))
        if url.path == "/api/time":
            return self.json(dict(ok=True))
        self.json(dict(ok=False, error="unknown"), 400)


print(f"Panel preview: http://127.0.0.1:{PORT}/")
ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
