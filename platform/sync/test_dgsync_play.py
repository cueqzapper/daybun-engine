#!/usr/bin/env python3
"""Spielsitzungen im Outbox von dgsync.sh gegen einen lokalen Testserver.

  python3 platform/sync/test_dgsync_play.py

Prüft: 404 (Spiel zurückgezogen) wird genau einmal gesendet, still verworfen und nicht
wiederholt; 400 landet in rejected/; 200 wird entfernt; 503 bleibt für den nächsten Versuch.
"""
import http.server, os, socketserver, subprocess, sys, tempfile, threading, time
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "dgsync.sh"

SESSIONS = {  # Sitzung -> HTTP-Code des Testservers
    "gone_session_404_aaaaaaaa": 404,
    "bad_session_400_aaaaaaaaa": 400,
    "ok_session_200_aaaaaaaaaa": 200,
    "flaky_session_503_aaaaaaa": 503,
}


def run():
    hits, manifests = {}, [0]
    lock = threading.Lock()

    class H(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def reply(self, code, body=b""):
            self.send_response(code)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def do_POST(self):
            body = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
            if self.path != "/api/device/play":
                return self.reply(404)
            sess = dict(p.split("=", 1) for p in body.split("&")).get("session", "")
            with lock:
                hits[sess] = hits.get(sess, 0) + 1
                n = hits[sess]
            code = SESSIONS.get(sess, 400)
            if code == 503 and n >= 3:
                code = 200  # vorübergehender Fehler: später klappt es
            self.reply(code, b"ok\n" if code == 200 else b"error\tTest\n")

        def do_GET(self):
            if self.path.startswith("/api/device/manifest"):
                with lock:
                    manifests[0] += 1
                return self.reply(200, b"daybun-sync 1\nsame\t5\nend\n")
            self.reply(404)

    class S(socketserver.ThreadingMixIn, http.server.HTTPServer):
        daemon_threads = True

    srv = S(("127.0.0.1", 0), H)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    with tempfile.TemporaryDirectory() as tmp:
        cloud = Path(tmp) / "cloud"
        (cloud / "outbox").mkdir(parents=True)
        (cloud / "server").write_text(f"http://127.0.0.1:{srv.server_address[1]}\n")
        (cloud / "token").write_text("testtoken\n")
        (cloud / "rev").write_text("5\n")
        for sess in SESSIONS:
            (cloud / "outbox" / f"{sess}.req").write_text(
                f"session={sess}&publication=1fc52d3cb6653a6451a253a3&seconds=30&score=0")
        log = open(Path(tmp) / "sync.log", "w")
        p = subprocess.Popen(["sh", str(SCRIPT), str(cloud), str(HERE)], stderr=log, stdout=log)
        try:
            t0 = time.time()
            while manifests[0] < 6 and time.time() - t0 < 30:
                time.sleep(0.2)
        finally:
            (cloud / "stop").write_text("1\n")
            try:
                p.wait(timeout=20)
            except subprocess.TimeoutExpired:
                p.terminate()
            log.close()
        text = (Path(tmp) / "sync.log").read_text()
        outbox = sorted(f.name for f in (cloud / "outbox").glob("*.req"))
        rejected = sorted(f.name for f in (cloud / "rejected").glob("*.req")) if (cloud / "rejected").exists() else []
    srv.shutdown()

    ok = True

    def check(cond, msg):
        nonlocal ok
        print(("ok    " if cond else "FEHLER") + "  " + msg)
        ok = ok and cond

    check(manifests[0] >= 6, f"dgsync lief mehrere Runden ({manifests[0]} Manifest-Abrufe)")
    check(hits.get("gone_session_404_aaaaaaaa") == 1, f"404 genau einmal gesendet (Treffer: {hits.get('gone_session_404_aaaaaaaa')})")
    check("gone_session_404_aaaaaaaa.req" not in outbox + rejected, "404-Sitzung verworfen (weder outbox noch rejected)")
    check(text.count("Spielsitzung verworfen: Spiel nicht mehr veröffentlicht") == 1, "404: genau eine ruhige Log-Zeile")
    check("zurückgewiesen: 404" not in text, "404 nicht als «zurückgewiesen» gemeldet")
    check(hits.get("bad_session_400_aaaaaaaaa") == 1 and rejected == ["bad_session_400_aaaaaaaaa.req"], "400 einmal gesendet, liegt in rejected/")
    check(hits.get("ok_session_200_aaaaaaaaaa") == 1, "200 einmal gesendet und entfernt")
    check(hits.get("flaky_session_503_aaaaaaa", 0) >= 3 and outbox == [], "503 wird wiederholt, bis der Server annimmt")
    print("--- sync.log ---\n" + text.strip())
    return ok


if __name__ == "__main__":
    sys.exit(0 if run() else 1)
