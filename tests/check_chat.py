#!/usr/bin/env python3
"""T2: la chat dell'assistente vista a schermo, leggendo i pixel della finestra vera (SEGVAULT_UI_SCRIPT).
Un finto modello su 127.0.0.1 trattiene la risposta: intanto si vedono la bolla della domanda (a destra, angoli
tondi) e tre puntini che si muovono; poi la risposta con il blocco SQL; infine il bordo trascinato allarga il
pannello e la larghezza finisce in settings.ini.
  make test-chat      (serve un display: DISPLAY o xvfb-run)"""
import http.server, json, os, re, shutil, struct, subprocess, sys, tempfile, threading, time, zlib

# tema Sky, scritto in settings.ini: src/widgets/theme.c (surface_2, accent_soft) e chat_md.c (CODE_BG)
BG, BUBBLE, CODE = (19, 25, 36), (15, 52, 78), (0x1B, 0x1E, 0x26)
TOP = 82   # menu e barra degli strumenti: lì accent_soft segna il pulsante acceso
asked, answer = threading.Event(), threading.Event()


class Model(http.server.BaseHTTPRequestHandler):
    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        asked.set()
        answer.wait(60)
        body = json.dumps({"choices": [{"message": {"role": "assistant", "content": "Try:\n```sql\nSELECT 1;\n```"},
                                        "finish_reason": "stop"}]}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


class Shot:
    """PNG di png_write.c: RGB a 8 bit, righe senza filtro."""
    def __init__(self, path):
        with open(path, "rb") as f:
            b = f.read()
        self.w, self.h = struct.unpack(">II", b[16:24])
        i, z = 8, b""
        while i < len(b):
            n = struct.unpack(">I", b[i:i + 4])[0]
            if b[i + 4:i + 8] == b"IDAT":
                z += b[i + 8:i + 8 + n]
            i += n + 12
        self.d = zlib.decompress(z)

    def at(self, x, y):
        o = y * (self.w * 3 + 1) + 1 + x * 3
        return tuple(self.d[o:o + 3])

    def edge(self):
        """Prima colonna del pannello: a metà altezza, sotto la conversazione, c'è solo il suo sfondo."""
        y, x = self.h * 3 // 4, self.w - 3
        while x > 0 and self.at(x, y) == BG:
            x -= 1
        return x + 1

    def box(self, color, x0):
        """Rettangolo che contiene i pixel di quel colore a destra di x0 (sotto la barra), o None."""
        p = [(x, y) for y in range(TOP, self.h) for x in range(x0, self.w) if self.at(x, y) == color]
        return p and (min(x for x, _ in p), min(y for _, y in p), max(x for x, _ in p), max(y for _, y in p)) or None


def main():
    work = tempfile.mkdtemp(prefix="sv-chat-")
    ctl, data, home = (os.path.join(work, d) for d in ("ui", "data", "home"))
    for d in (ctl, data, home):
        os.mkdir(d)
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
    srv.daemon_threads = True
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    ini = os.path.join(data, "settings.ini")
    with open(ini, "w") as f:
        f.write("theme=Sky\nlanguage=English\nui_scale=100 %\nassist_provider=Local / OpenAI-compatible\nassist_model=fake\n"
                f"assist_url=http://127.0.0.1:{srv.server_port}/v1\n")
    env = dict(os.environ, HOME=home, XDG_CONFIG_HOME=os.path.join(home, ".config"), SEGVAULT_NO_UPDATE_CHECK="1",
               SEGVAULT_UI_SCRIPT=ctl)
    log = open(os.path.join(work, "log"), "w+")
    app = subprocess.Popen(["./segvault", data], env=env, stdout=log, stderr=log)
    done, bad = os.path.join(ctl, "done"), []

    def ui(*cmds):
        with open(os.path.join(ctl, "cmd.t"), "w") as f:
            f.write("\n".join(cmds) + "\n")
        os.rename(os.path.join(ctl, "cmd.t"), os.path.join(ctl, "cmd"))
        end = time.time() + 30
        while not (os.path.exists(done) and os.path.getsize(done)):
            if time.time() > end or app.poll() is not None:
                raise RuntimeError("the GUI did not run " + cmds[0])
            time.sleep(0.02)
        with open(done) as f:
            r = f.read()
        os.unlink(done)
        if not r.startswith("ok"):
            raise RuntimeError(r.strip())

    def shot(name):
        p = os.path.join(work, name + ".png")
        ui("shot " + p)
        return Shot(p)

    def check(ok, what):
        print(("ok   " if ok else "FAIL ") + what)
        if not ok:
            bad.append(what)

    try:
        ui("wait 500", "mode editor", "wait 300", "key a ctrl shift", "wait 300")
        s = shot("empty")
        left = s.edge()
        check(250 < s.w - left < s.w // 2 + 50, f"the panel is on the right, {s.w - left} px wide")
        check(s.box(BUBBLE, left) is None, "no bubble before a question")

        ui("text hello", "key enter")
        if not asked.wait(20):
            raise RuntimeError("the question never reached the model")
        shots = []
        for k in range(4):
            shots.append(shot(f"wait{k}"))
            time.sleep(0.17)
        b = shots[0].box(BUBBLE, left)
        check(b is not None, "the question has its bubble")
        if b:
            x0, y0, x1, y1 = b
            check(s.w - 20 < x1 < s.w - 10 and x0 > left + (s.w - left) // 3, f"bubble on the right, as wide as its text {b}")
            check(shots[0].at(x0, y0) == BG and shots[0].at(x1, y1) == BG and shots[0].at(x0, (y0 + y1) // 2) == BUBBLE,
                  "bubble with round corners")
            # y dell'etichetta = fine bolla + 12; i puntini stanno 18 px sotto (CHAT_LABEL), fino a 4 px più su
            area = [(x, y) for y in range(y1 + 33, y1 + 46) for x in range(left + 12, left + 62)]
            cols = {x for x, y in area if shots[0].at(x, y) != BG}
            check(sum(x - 1 not in cols for x in cols) == 3, "three separate dots")
            check(len({tuple(q.at(x, y) for x, y in area) for q in shots}) > 1, "the dots move")

        answer.set()
        end, code = time.time() + 20, None
        while not code and time.time() < end:
            time.sleep(0.2)
            s = shot("answer")
            code = s.box(CODE, left)
        check(code is not None and code[2] - code[0] > 100, "the answer shows its SQL block")
        check(s.box(BUBBLE, left) == b, "the question stays where it was")

        y = s.h // 2
        ui(f"move {left - 2} {y}", f"down {left - 2} {y}", f"move {left - 40} {y}", f"move {left - 82} {y}",
           f"up {left - 82} {y}", "move 5 5", "wait 200")
        s = shot("wide")
        check(abs(s.edge() - (left - 80)) <= 2, f"dragging the edge 80 px: from {left} to {s.edge()}")
        c2 = s.box(CODE, s.edge())
        check(bool(code and c2) and c2[2] - c2[0] > code[2] - code[0] + 60, "the answer uses the new width")
        ui("quit")
        app.wait(30)
        with open(ini) as f:
            m = re.search(r"^side_right\s*=\s*(\d+)", f.read(), re.M)
        check(bool(m) and abs(int(m[1]) - (s.w - s.edge())) <= 4, f"width saved: {m and m[1]}")
    except (RuntimeError, OSError, subprocess.TimeoutExpired) as e:
        check(False, str(e))
    finally:
        answer.set()
        if app.poll() is None:
            app.kill()
            app.wait()
    if bad:
        log.seek(0)
        print(log.read()[-2000:], "\nscreenshots in", work)
        return 1
    shutil.rmtree(work)
    print("OK: chat edge, dots and bubbles on screen")
    return 0


if __name__ == "__main__":
    if not os.access("./segvault", os.X_OK):
        sys.exit("check_chat: ./segvault is missing (make)")
    if not os.environ.get("DISPLAY"):
        if not shutil.which("xvfb-run"):
            print("check_chat: no display and no xvfb-run: skipped")
            sys.exit(0)
        os.execvp("xvfb-run", ["xvfb-run", "-a", "-s", "-screen 0 1280x1024x24", sys.executable, "-I", os.path.abspath(__file__)])
    sys.exit(main())
