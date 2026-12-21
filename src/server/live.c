// N1, siti in tempo reale: il flusso SSE /api/v1/live e lo script /api/v1/live.js (spostati da server.c, CR-M6)
#include "server_int.h"

// N1, siti in tempo reale: GET /live?tables=db.t1,db.t2 manda per SSE le righe cambiate (dopo il COMMIT) di quelle
// tabelle: event: rows, data: [{"op":"D","table":"db.t","key":"5"}]. op D/I/U per riga, T = tabella cambiata
// (senza chiave primaria). event: reset = eventi persi (il lettore è rimasto indietro): ricaricare i dati.
// Solo chi ha SELECT sulle tabelle; perso il permesso (GRANT/REVOKE) arriva event: revoked e il flusso si chiude
#define LIVE_SSE_MAX 32
#define LIVE_TABLES 16
static atomic_int g_live_sse;
typedef struct { char db[SV_MAX_NAME_LEN], t[SV_MAX_NAME_LEN]; } LiveWant;

static const char* live_denied(const char* user, const LiveWant* w, int n) {
    static _Thread_local char m[2 * SV_MAX_NAME_LEN + 8];
    for (int i = 0; i < n; i++)
        if (!db_user_can_select(user, w[i].db, w[i].t)) { snprintf(m, sizeof(m), "%s.%s", w[i].db, w[i].t); return m; }
    return NULL;
}

void live_events(SvServer* s, Request* rq, Response* rs) {
    if (strcmp(rq->method, "GET")) { json_error(rs, 405, "use GET"); return; }
    char q[LIVE_TABLES * 2 * SV_MAX_NAME_LEN];
    LiveWant w[LIVE_TABLES] = {0};
    int nw = 0;
    if (!query_param(rq->query, "tables", q, sizeof(q)) || !q[0]) { json_error(rs, 400, "add ?tables=db.table,db.table2"); return; }
    char* save = NULL;
    for (char* t = strtok_r(q, ",", &save); t; t = strtok_r(NULL, ",", &save)) {
        while (*t == ' ') t++;
        char* dot = strchr(t, '.');
        if (!dot || dot == t || !dot[1] || (size_t)(dot - t) >= SV_MAX_NAME_LEN || strlen(dot + 1) >= SV_MAX_NAME_LEN) {
            json_error(rs, 400, "'%s': write the table as database.table", t);
            return;
        }
        if (nw == LIVE_TABLES) { json_error(rs, 400, "at most %d tables in one stream", LIVE_TABLES); return; }
        snprintf(w[nw].db, sizeof(w[nw].db), "%.*s", (int)(dot - t), t);
        snprintf(w[nw].t, sizeof(w[nw].t), "%s", dot + 1);
        nw++;
    }
    const char* no = live_denied(rq->user, w, nw);
    if (no) { json_error(rs, 403, "user '%s' has no SELECT on %s", rq->user, no); return; }
    if (atomic_fetch_add(&g_live_sse, 1) >= LIVE_SSE_MAX) {
        atomic_fetch_sub(&g_live_sse, 1);
        json_error(rs, 503, "too many live streams");
        return;
    }
    static const char H[] = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
                            "X-Accel-Buffering: no\r\nConnection: close\r\n\r\nretry: 2000\n\n";
    rs->status = 200;
    rs->close = true;
    rs->streamed = true;
    snprintf(rs->detail, sizeof(rs->detail), "live events (%d tables)", nw);
    bl_live_listen(+1);
    uint64_t from = bl_live_seq();
    unsigned long uv = auth_users_version();
    bool ok = send_all(rq->fd, H, sizeof(H) - 1);
    double ping = now_ms();
    BlLive ev[64];
    while (ok && !s->stop) {
        int n = bl_live_read(&from, ev, 64);
        if (n < 0) {
            ok = send_all(rq->fd, "event: reset\ndata: {}\n\n", 23);
            ping = now_ms();
        } else if (n > 0) {
            JsonBuf b = { 0 };
            for (int i = 0; i < n; i++) {
                int k = 0;
                while (k < nw && (strcasecmp(ev[i].db, w[k].db) || strcasecmp(ev[i].table, w[k].t))) k++;
                if (k == nw) continue;
                if (b.len) jb_lit(&b, ",{\"op\":\"");
                else jb_lit(&b, "event: rows\ndata: [{\"op\":\"");
                jb_raw(&b, &ev[i].op, 1);
                jb_lit(&b, "\",\"table\":");
                char tn[2 * SV_MAX_NAME_LEN + 2];
                snprintf(tn, sizeof(tn), "%s.%s", ev[i].db, ev[i].table);
                jb_str(&b, tn);
                if (ev[i].op != 'T') { jb_lit(&b, ",\"key\":"); jb_str(&b, ev[i].key); }
                jb_lit(&b, "}");
            }
            if (b.len) {
                jb_lit(&b, "]\n\n");
                ok = !b.oom && send_all(rq->fd, b.data, b.len);
                ping = now_ms();
            }
            free(b.data);
            if (n == 64) continue;                      // ce ne sono altri: niente attesa
        } else if (now_ms() - ping > 25000) {
            ok = send_all(rq->fd, ": ping\n\n", 8);
            ping = now_ms();
        }
        if (ok && auth_users_version() != uv) {          // GRANT / REVOKE: si rilegge il permesso
            uv = auth_users_version();
            if (live_denied(rq->user, w, nw)) { send_all(rq->fd, "event: revoked\ndata: {}\n\n", 25); break; }
        }
        SvPoll pf = { rq->fd, 1, 0 };                   // il browser ha chiuso: basta
        if (ok && sv_poll(&pf, 1, 100) > 0) break;
    }
    bl_live_listen(-1);
    atomic_fetch_sub(&g_live_sse, 1);
}

// lo script per le pagine (README, "Siti in tempo reale"): <script src="/api/v1/live.js">
const char LIVE_JS[] =
    "// SegVault live (N1): le pagine sentono le righe cambiate da altri client. Uso: README, Siti in tempo reale\n"
    "(function () {\n"
    "  'use strict';\n"
    "  var me = document.currentScript, base = '/api/v1';\n"
    "  if (me && me.src) base = me.src.slice(0, me.src.lastIndexOf('/live.js'));\n"
    "  function css() {\n"
    "    if (document.getElementById('sv-live-css')) return;\n"
    "    var st = document.createElement('style');\n"
    "    st.id = 'sv-live-css';\n"
    "    st.textContent = '.sv-removing{transition:opacity .4s ease,transform .4s ease;opacity:0;transform:translateX(-16px);pointer-events:none}' +\n"
    "      '@media (prefers-reduced-motion:reduce){.sv-removing{transition:none}}';\n"
    "    document.head.insertBefore(st, document.head.firstChild);\n"
    "  }\n"
    "  function secs(v) {\n"
    "    return Math.max.apply(null, (v || '0s').split(',').map(function (x) {\n"
    "      return (parseFloat(x) || 0) * (x.indexOf('ms') > 0 ? 1 : 1000);\n"
    "    }));\n"
    "  }\n"
    "  function remove(el) {\n"
    "    if (el.classList.contains('sv-removing')) return;\n"
    "    el.classList.add('sv-removing');\n"
    "    var cs = getComputedStyle(el);\n"
    "    var ms = Math.max(secs(cs.transitionDuration) + secs(cs.transitionDelay), secs(cs.animationDuration) + secs(cs.animationDelay));\n"
    "    setTimeout(function () { el.remove(); }, ms + 20);\n"
    "  }\n"
    "  function rows(table, key) {\n"
    "    var t = table.toLowerCase(), out = [];\n"
    "    document.querySelectorAll('[data-sv-row]').forEach(function (el) {\n"
    "      var v = el.getAttribute('data-sv-row'), i = v.indexOf(':');\n"
    "      if (i > 0 && v.slice(0, i).toLowerCase() === t && v.slice(i + 1) === key) out.push(el);\n"
    "    });\n"
    "    return out;\n"
    "  }\n"
    "  function subscribe(tables, opt) {\n"
    "    opt = opt || {};\n"
    "    css();\n"
    "    var stop = false, ctl = null, wait = 1000, again = false, h = {};\n"
    "    if (opt.auth) h.Authorization = opt.auth;\n"
    "    function tell(ev) { if (opt.onChange) try { opt.onChange(ev); } catch (e) { console.error(e); } }\n"
    "    function handle(type, data) {\n"
    "      if (type === 'rows') {\n"
    "        var list;\n"
    "        try { list = JSON.parse(data); } catch (e) { return; }\n"
    "        list.forEach(function (ev) {\n"
    "          if (ev.op === 'D') rows(ev.table, ev.key).forEach(remove);\n"
    "          tell(ev);\n"
    "        });\n"
    "      } else if (type === 'reset') tell({ op: 'reset' });\n"
    "      else if (type === 'revoked') { stop = true; if (opt.onError) opt.onError(403); }\n"
    "    }\n"
    "    function connect() {\n"
    "      if (stop) return;\n"
    "      ctl = new AbortController();\n"
    "      fetch(base + '/live?tables=' + encodeURIComponent(tables.join(',')), { headers: h, signal: ctl.signal, cache: 'no-store' })\n"
    "        .then(function (r) {\n"
    "          if (r.status === 400 || r.status === 401 || r.status === 403) { stop = true; if (opt.onError) opt.onError(r.status); return; }\n"
    "          if (!r.ok || !r.body) throw new Error('HTTP ' + r.status);\n"
    "          wait = 1000;\n"
    "          if (again) tell({ op: 'reset' });\n"
    "          again = true;\n"
    "          var rd = r.body.getReader(), dec = new TextDecoder(), buf = '';\n"
    "          return rd.read().then(function pump(x) {\n"
    "            if (x.done) return;\n"
    "            buf += dec.decode(x.value, { stream: true });\n"
    "            for (var i; (i = buf.indexOf('\\n\\n')) >= 0;) {\n"
    "              var type = 'message', data = '';\n"
    "              buf.slice(0, i).split('\\n').forEach(function (l) {\n"
    "                if (l.indexOf('event:') === 0) type = l.slice(6).trim();\n"
    "                else if (l.indexOf('data:') === 0) data += l.slice(5).trim();\n"
    "              });\n"
    "              buf = buf.slice(i + 2);\n"
    "              if (data) handle(type, data);\n"
    "            }\n"
    "            return rd.read().then(pump);\n"
    "          });\n"
    "        })\n"
    "        .catch(function () {})\n"
    "        .then(function () {\n"
    "          if (stop) return;\n"
    "          setTimeout(connect, wait);\n"
    "          wait = Math.min(wait * 2, 30000);\n"
    "        });\n"
    "    }\n"
    "    connect();\n"
    "    return { close: function () { stop = true; if (ctl) ctl.abort(); } };\n"
    "  }\n"
    "  window.SegVaultLive = { subscribe: subscribe, remove: remove };\n"
    "})();\n"
;
const size_t LIVE_JS_LEN = sizeof(LIVE_JS) - 1;
