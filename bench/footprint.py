#!/usr/bin/env python3
"""Avvio, memoria e disco: SegVault contro MariaDB (il database degli stack XAMPP / Laragon / FlyEnv / EnvKit).

Uso:  python3 -I bench/footprint.py [--mariadb build-bench/mariadb] [--mariadb-libs build-bench/mariadb-shim]
                                     [--php /usr/bin/php-cgi] [--runs 5] [--json] [--max-rss-mb 8]
                                     [--max-start-ms 500] [--no-gui]

Misura, per ognuno, la mediana di --runs esecuzioni:
  - prima messa in servizio: cartella dati vuota -> server pronto (SegVault crea i file da sé; MariaDB:
    mariadb-install-db + primo avvio)
  - avvio con dati esistenti: processo lanciato -> handshake MySQL letto (SegVault: anche /api/v1/readyz 200)
  - GUI (se c'è un display e ./segvault): lancio -> primo fotogramma, a freddo (cartella vuota) e a caldo, e RSS
  - arresto: SIGTERM -> processo uscito
  - memoria a riposo (RSS) 2 s dopo l'avvio; con PHP, a parte la RSS dei processi php-cgi
  - disco: cartella dati appena creata, eseguibili
  - PHP: prima richiesta a un .php dopo l'avvio, e prima richiesta di un sito su un'altra versione (pool avviato
    alla prima richiesta: qui un collegamento allo stesso php-cgi, per misurare il costo dell'avvio)
Nessuna rete fuori da 127.0.0.1. Solo Linux (/proc).
"""
import argparse, json, os, shutil, signal, socket, statistics, subprocess, sys, tempfile, time, urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def mysql_ready(port):
    try:
        with socket.create_connection(("127.0.0.1", port), timeout=0.2) as s:
            s.settimeout(0.5)
            return len(s.recv(64)) > 4          # il pacchetto di benvenuto del protocollo MySQL
    except OSError:
        return False


def http_ok(port, path="/", host=None):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", headers={"Host": host} if host else {})
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            r.read()
            return r.status
    except urllib.error.HTTPError as e:
        return e.code
    except OSError:
        return 0


def wait(cond, limit=60.0):
    t0 = time.perf_counter()
    while time.perf_counter() - t0 < limit:
        if cond():
            return time.perf_counter() - t0
        time.sleep(0.002)
    raise RuntimeError("server not ready")


def rss_kb(pid):
    try:
        with open(f"/proc/{pid}/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except OSError:
        pass
    return 0


def children(pid):
    out = []
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        try:
            with open(f"/proc/{d}/stat") as f:
                if int(f.read().rsplit(")", 1)[1].split()[1]) == pid:
                    out.append(int(d))
        except (OSError, ValueError, IndexError):
            pass
    return out


def tree_rss_kb(pid):
    return sum(rss_kb(c) + tree_rss_kb(c) for c in children(pid))


def du_kb(path):
    total = 0
    for dp, _, fs in os.walk(path):
        for f in fs:
            try:
                total += os.lstat(os.path.join(dp, f)).st_blocks * 512
            except OSError:
                pass
    return total // 1024


def stop(proc):
    t0 = time.perf_counter()
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=60)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
    return time.perf_counter() - t0


class SegVault:
    name = "SegVault"

    def __init__(self, php):
        self.exe = os.path.join(ROOT, "segvault-server")
        self.php = php

    def start(self, data, www):
        self.http, self.my = free_port(), free_port()
        args = [self.exe, data, "--port", str(self.http), "--mysql-port", str(self.my), "-q"]
        if www:
            args += ["--static", www]
        if self.php and www:
            args += ["--php", self.php, "--php-version", f"8.1={www}/../php81/php-cgi", "--php-workers", "4"]
        t0 = time.perf_counter()
        self.proc = subprocess.Popen(args, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait(lambda: mysql_ready(self.my) and http_ok(self.http, "/api/v1/readyz") == 200)   # R3: pronto davvero
        return time.perf_counter() - t0

    def provision(self, data):
        return self.start(data, None)


class MariaDB:
    name = "MariaDB 10.11"

    def __init__(self, base, libs):
        self.base = base
        self.env = dict(os.environ)
        if libs:
            self.env["LD_LIBRARY_PATH"] = libs + ":" + self.env.get("LD_LIBRARY_PATH", "")

    def start(self, data, www=None):
        self.my = free_port()
        args = [f"{self.base}/bin/mariadbd", "--no-defaults", f"--basedir={self.base}", f"--datadir={data}",
                f"--port={self.my}", "--bind-address=127.0.0.1", f"--socket={data}/mysql.sock",
                f"--log-error={data}/error.log", f"--pid-file={data}/mariadb.pid"]
        t0 = time.perf_counter()
        self.proc = subprocess.Popen(args, env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait(lambda: mysql_ready(self.my))
        return time.perf_counter() - t0

    def provision(self, data):
        t0 = time.perf_counter()
        subprocess.run([f"{self.base}/scripts/mariadb-install-db", "--no-defaults", f"--basedir={self.base}",
                        f"--datadir={data}", "--auth-root-authentication-method=normal"],
                       env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        return (time.perf_counter() - t0) + self.start(data)


def measure(srv, runs, work, www):
    res = {"provision_s": [], "start_s": [], "stop_s": [], "rss_kb": [], "data_kb": []}
    for i in range(runs):
        data = os.path.join(work, f"{srv.name.split()[0].lower()}-{i}")
        res["provision_s"].append(srv.provision(data))
        time.sleep(1.0)
        stop(srv.proc)
        res["data_kb"].append(du_kb(data))                # (dopo l'arresto: SegVault scrive i file chiudendo)
        res["start_s"].append(srv.start(data, None))
        time.sleep(2.0)
        res["rss_kb"].append(rss_kb(srv.proc.pid))
        res["stop_s"].append(stop(srv.proc))
    return {k: statistics.median(v) for k, v in res.items()}


def gui_env(work, **extra):
    home = os.path.join(work, "home")                    # mai la configurazione vera di chi lancia la misura
    return dict(os.environ, HOME=home, XDG_CONFIG_HOME=os.path.join(home, ".config"), SEGVAULT_NO_UPDATE_CHECK="1", **extra)


def gui_rss(exe, data, work, chat=False):
    """RSS della GUI dopo 7 s alla schermata iniziale, o nell'editor con la chat aperta (O2).
    Mai uno screenshot: gonfia l'heap (~35 contro ~17 MB)."""
    extra = {}
    if chat:
        # senza un modello collegato la scorciatoia apre le Impostazioni, non la chat; non si manda nessun messaggio
        with open(os.path.join(data, "settings.ini"), "w") as f:
            f.write("assist_provider=Local / OpenAI-compatible\nassist_model=x\n")
        ctl = extra["SEGVAULT_UI_SCRIPT"] = tempfile.mkdtemp(dir=work)
        with open(os.path.join(ctl, "cmd"), "w") as f:
            f.write("mode editor\nkey a ctrl shift\n")
    proc = subprocess.Popen([exe, data], env=gui_env(work, **extra), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        time.sleep(7.0)
        if chat:
            with open(os.path.join(ctl, "done")) as f:
                if not f.read().startswith("ok"):
                    raise RuntimeError("GUI script failed")
        return rss_kb(proc.pid) if proc.poll() is None else 0
    finally:
        stop(proc)


def gui_start(exe, data, work):
    """R3: lancio della GUI -> primo fotogramma disegnato (comando shot di SEGVAULT_UI_SCRIPT), in secondi."""
    ctl = tempfile.mkdtemp(dir=work)
    env = gui_env(work, SEGVAULT_UI_SCRIPT=ctl)
    with open(os.path.join(ctl, "cmd"), "w") as f:
        f.write(f"shot {ctl}/f.png\n")                  # shortcut: include la codifica del PNG (~ms), per ora trascurabile
    done = os.path.join(ctl, "done")
    t0 = time.perf_counter()
    proc = subprocess.Popen([exe, data], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait(lambda: os.path.exists(done) or proc.poll() is not None)
        took = time.perf_counter() - t0
        with open(done) as f:
            if not f.read().startswith("ok"):
                raise RuntimeError("GUI script failed")
        os.unlink(done)
        with open(os.path.join(ctl, "cmd"), "w") as f:
            f.write("quit\n")
        proc.wait(timeout=30)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    return took


def measure_gui(runs, work):
    exe = os.path.join(ROOT, "segvault")
    if not (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")) or not os.access(exe, os.X_OK):
        return None
    res = {"cold_s": [], "warm_s": [], "rss_kb": [], "chat_rss_kb": []}
    for i in range(runs):
        data = os.path.join(work, f"gui-{i}")
        res["cold_s"].append(gui_start(exe, data, work))
        res["warm_s"].append(gui_start(exe, data, work))
        res["rss_kb"].append(gui_rss(exe, data, work))
        res["chat_rss_kb"].append(gui_rss(exe, data, work, chat=True))
    return {k: statistics.median(v) for k, v in res.items()}


def measure_php(sv, runs, work, www):
    res = {"rss_kb": [], "php_rss_kb": [], "first_php_ms": [], "next_php_ms": [], "other_version_first_ms": []}
    for i in range(runs):
        data = os.path.join(work, f"php-{i}")
        sv.start(data, www)
        time.sleep(2.0)
        res["rss_kb"].append(rss_kb(sv.proc.pid))
        res["php_rss_kb"].append(tree_rss_kb(sv.proc.pid))
        t0 = time.perf_counter(); http_ok(sv.http, "/index.php", "def.localhost"); res["first_php_ms"].append((time.perf_counter() - t0) * 1e3)
        t0 = time.perf_counter(); http_ok(sv.http, "/index.php", "def.localhost"); res["next_php_ms"].append((time.perf_counter() - t0) * 1e3)
        t0 = time.perf_counter(); st = http_ok(sv.http, "/index.php", "old.localhost")
        res["other_version_first_ms"].append((time.perf_counter() - t0) * 1e3 if st == 200 else float("nan"))
        stop(sv.proc)
    return {k: statistics.median(v) for k, v in res.items()}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mariadb", default=os.path.join(ROOT, "build-bench/mariadb"))
    ap.add_argument("--mariadb-libs", default=os.path.join(ROOT, "build-bench/mariadb-shim"))
    ap.add_argument("--php", default=shutil.which("php-cgi"))
    ap.add_argument("--runs", type=int, default=5)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--max-rss-mb", type=float, help="exit 1 if the server's RSS at rest is over this (M2, CI budget)")
    ap.add_argument("--max-start-ms", type=float, help="exit 1 if the server's start (cold or warm) until /readyz is over this (R3)")
    ap.add_argument("--max-chat-rss-mb", type=float, help="exit 1 if the GUI's RSS with the chat open is over this, or cannot be measured (O2)")
    ap.add_argument("--no-gui", action="store_true", help="skip the GUI start measurement")
    a = ap.parse_args()
    os.makedirs(os.path.join(ROOT, "build-bench"), exist_ok=True)
    work = tempfile.mkdtemp(prefix="svfoot", dir=os.path.join(ROOT, "build-bench"))
    try:
        www = os.path.join(work, "www")
        for site in ("def", "old"):
            os.makedirs(os.path.join(www, site))
            with open(os.path.join(www, site, "index.php"), "w") as f:
                f.write("<?php echo PHP_VERSION;\n")
        with open(os.path.join(www, "old", ".php-version"), "w") as f:
            f.write("8.1\n")
        if a.php:
            os.makedirs(os.path.join(work, "php81"))
            os.symlink(a.php, os.path.join(work, "php81", "php-cgi"))
        out = {"segvault": measure(SegVault(None), a.runs, work, None)}
        if os.path.exists(f"{a.mariadb}/bin/mariadbd"):
            out["mariadb"] = measure(MariaDB(a.mariadb, a.mariadb_libs), a.runs, work, None)
        if a.php:
            out["segvault_php"] = measure_php(SegVault(a.php), a.runs, work, www)
        gui = None if a.no_gui else measure_gui(a.runs, work)
        if gui:
            out["gui"] = gui
        out["binary_kb"] = {"segvault-server": os.path.getsize(os.path.join(ROOT, "segvault-server")) // 1024}
        if shutil.which("strip"):                         # senza simboli di debug (come i pacchetti di rilascio)
            st = os.path.join(work, "sv-stripped")
            subprocess.run(["strip", "-o", st, os.path.join(ROOT, "segvault-server")], check=False)
            if os.path.exists(st):
                out["binary_kb"]["segvault-server stripped"] = os.path.getsize(st) // 1024
        if os.path.exists(f"{a.mariadb}/bin/mariadbd"):
            out["binary_kb"]["mariadbd"] = os.path.getsize(f"{a.mariadb}/bin/mariadbd") // 1024
            out["binary_kb"]["mariadb_install_dir"] = du_kb(a.mariadb)
        if any(m is not None for m in (a.max_rss_mb, a.max_start_ms, a.max_chat_rss_mb)):
            over = False
            if a.max_rss_mb is not None:
                mb = out["segvault"]["rss_kb"] / 1024
                print(f"segvault-server RSS at rest: {mb:.1f} MB (budget {a.max_rss_mb:.1f} MB)")
                over |= mb > a.max_rss_mb
            if a.max_start_ms is not None:
                cold, warm = out["segvault"]["provision_s"] * 1e3, out["segvault"]["start_s"] * 1e3
                print(f"segvault-server start until /readyz: cold {cold:.1f} ms, warm {warm:.1f} ms (budget {a.max_start_ms:.0f} ms)")
                over |= max(cold, warm) > a.max_start_ms
            if a.max_chat_rss_mb is not None:
                mb = gui["chat_rss_kb"] / 1024 if gui else 0
                print(f"GUI RSS with the chat open: {mb:.1f} MB (budget {a.max_chat_rss_mb:.1f} MB)" if mb else "GUI not measured: no display or no ./segvault")
                over |= not 0 < mb <= a.max_chat_rss_mb
            return 1 if over else 0
        if a.json:
            print(json.dumps(out, indent=1))
            return
        print(f"{'':34}{'SegVault':>14}{'MariaDB 10.11':>16}")
        m = out.get("mariadb", {})
        rows = [("first start on an empty data dir", "provision_s", 1e3, "ms"), ("start with existing data", "start_s", 1e3, "ms"),
                ("stop (SIGTERM -> exit)", "stop_s", 1e3, "ms"), ("memory at rest (RSS)", "rss_kb", 1 / 1024, "MB"),
                ("fresh data directory", "data_kb", 1 / 1024, "MB")]
        for label, k, f, unit in rows:
            sv = out["segvault"][k] * f
            mv = f"{m[k] * f:.1f} {unit}" if m else "-"
            print(f"{label:34}{sv:>11.1f} {unit}{mv:>16}")
        if gui:
            print(f"\nGUI (./segvault) until the first frame: cold {gui['cold_s'] * 1e3:.0f} ms, warm {gui['warm_s'] * 1e3:.0f} ms, "
                  f"RSS at rest {gui['rss_kb'] / 1024:.1f} MB, editor with the chat open {gui['chat_rss_kb'] / 1024:.1f} MB")
        if "segvault_php" in out:
            p = out["segvault_php"]
            print(f"\nSegVault + PHP ({a.php}, 4 workers): server {p['rss_kb'] / 1024:.1f} MB, php-cgi processes {p['php_rss_kb'] / 1024:.1f} MB")
            print(f"  first PHP request {p['first_php_ms']:.1f} ms, next {p['next_php_ms']:.1f} ms, "
                  f"first request of a site on another PHP version (pool started on demand) {p['other_version_first_ms']:.1f} ms")
        print("\nbinaries:", ", ".join(f"{k} {v / 1024:.1f} MB" for k, v in out["binary_kb"].items()))
    finally:
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
