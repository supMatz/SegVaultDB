/*
SCOPO: processi dei progetti tenuti in vita dal server (vedi procs.h, P4.10).
*/
#include "procs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

#ifdef _WIN32
  #include <windows.h>
  typedef CRITICAL_SECTION pr_mutex;
  static void pm_init(pr_mutex* m)    { InitializeCriticalSection(m); }
  static void pm_lock(pr_mutex* m)    { EnterCriticalSection(m); }
  static void pm_unlock(pr_mutex* m)  { LeaveCriticalSection(m); }
  static void pm_destroy(pr_mutex* m) { DeleteCriticalSection(m); }
  static double pr_now(void) { return (double)GetTickCount64(); }
#else
  #include <fcntl.h>
  #include <pthread.h>
  #include <signal.h>
  #include <sys/syscall.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
  #ifdef __linux__
  #include <sys/prctl.h>
  #endif
  typedef pthread_mutex_t pr_mutex;
  static void pm_init(pr_mutex* m)    { pthread_mutex_init(m, NULL); }
  static void pm_lock(pr_mutex* m)    { pthread_mutex_lock(m); }
  static void pm_unlock(pr_mutex* m)  { pthread_mutex_unlock(m); }
  static void pm_destroy(pr_mutex* m) { pthread_mutex_destroy(m); }
  static double pr_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000.0 + t.tv_nsec / 1e6; }
#endif

typedef struct {
    char*  key;
    char*  name;
    char*  cmd;
    char*  cwd;
    int    port;
#ifdef _WIN32
    HANDLE proc, job, out;
#else
    pid_t  pid;                  // capo del gruppo di processi (0 = non gira)
    int    out;                  // lettura dell'uscita (-1)
#endif
    char   line[2048];           // riga in arrivo
    size_t llen;
    double started, next_start;  // per i riavvii
    int    backoff_ms, restarts;
} Proc;

struct ProcSup {
    pr_mutex mx;
    Proc*    v;
    int      n, cap;
    ProcLog  out;
    void*    ud;
};

static void say(ProcSup* s, Proc* p, const char* line, bool event) { if (s->out) s->out(s->ud, p->name, line, event); }

static bool running(const Proc* p) {
#ifdef _WIN32
    return p->proc != NULL;
#else
    return p->pid > 0;
#endif
}

// ── avvio ──────────────────────────────────────────────────────

static bool start(ProcSup* s, Proc* p) {
    p->started = pr_now();
    p->llen = 0;
    char msg[300];
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    size_t cl = strlen(p->cmd) + 32;
    char* cmd = malloc(cl);
    // ambiente: quello del server più PORT (un blocco nuovo: SetEnvironmentVariable cambierebbe quello di tutti i thread)
    char* envb = NULL;
    if (p->port > 0) {
        char* cur = GetEnvironmentStringsA();
        size_t tot = 0;
        for (const char* e = cur; e && *e; e += strlen(e) + 1) tot += strlen(e) + 1;
        envb = malloc(tot + 32);
        if (envb && cur) {
            size_t at = 0;
            for (const char* e = cur; *e; e += strlen(e) + 1)
                if (_strnicmp(e, "PORT=", 5)) { size_t l = strlen(e) + 1; memcpy(envb + at, e, l); at += l; }
            at += (size_t)snprintf(envb + at, 32, "PORT=%d", p->port) + 1;
            envb[at] = '\0';
        }
        if (cur) FreeEnvironmentStringsA(cur);
    }
    if (!cmd) { CloseHandle(rd); CloseHandle(wr); free(envb); return false; }
    snprintf(cmd, cl, "cmd.exe /d /s /c \"%s\"", p->cmd);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = si.hStdError = wr;
    HANDLE job = CreateJobObjectA(NULL, NULL);
    if (job) {                                           // chiudendo il job muoiono tutti i processi che contiene
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED | CREATE_NO_WINDOW, envb, p->cwd, &si, &pi);
    free(cmd);
    free(envb);
    CloseHandle(wr);
    if (!ok) {
        snprintf(msg, sizeof(msg), "cannot start (error %lu)", (unsigned long)GetLastError());
        say(s, p, msg, true);
        CloseHandle(rd);
        if (job) CloseHandle(job);
        return false;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    p->proc = pi.hProcess;
    p->job = job;
    p->out = rd;
    snprintf(msg, sizeof(msg), "started (pid %lu): %.200s", (unsigned long)pi.dwProcessId, p->cmd);
#else
    int fds[2];
    if (pipe(fds) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) { close(fds[0]); close(fds[1]); return false; }
    if (pid == 0) {                                      // figlio: solo chiamate sicure dopo fork
        setpgid(0, 0);                                   // un gruppo suo: lo si ferma con tutti i figli
#ifdef __linux__
        prctl(PR_SET_PDEATHSIG, SIGTERM);                // se SegVault muore, la shell riceve SIGTERM
#endif
        int nul = open("/dev/null", O_RDONLY);
        if (nul >= 0) dup2(nul, 0);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
#ifdef SYS_close_range
        if (syscall(SYS_close_range, 3u, ~0u, 0u) != 0)
#endif
            for (int fd = 3; fd < 1024; fd++) close(fd);
        if (p->cwd && p->cwd[0] && chdir(p->cwd) != 0) _exit(126);
        if (p->port > 0) { char pv[16]; snprintf(pv, sizeof(pv), "%d", p->port); setenv("PORT", pv, 1); }
        execl("/bin/sh", "sh", "-c", p->cmd, (char*)NULL);
        _exit(127);
    }
    setpgid(pid, pid);                                   // (anche qui: nessuna corsa con kill(-pid))
    close(fds[1]);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    p->pid = pid;
    p->out = fds[0];
    snprintf(msg, sizeof(msg), "started (pid %d): %.200s", (int)pid, p->cmd);
#endif
    say(s, p, msg, true);
    return true;
}

// ── uscita del processo ────────────────────────────────────────

static void drain(ProcSup* s, Proc* p) {
    char buf[4096];
    for (;;) {
        long got;
#ifdef _WIN32
        DWORD avail = 0, rd = 0;
        if (!p->out || !PeekNamedPipe(p->out, NULL, 0, NULL, &avail, NULL) || !avail) return;
        if (!ReadFile(p->out, buf, avail < sizeof(buf) ? avail : (DWORD)sizeof(buf), &rd, NULL) || !rd) return;
        got = (long)rd;
#else
        if (p->out < 0) return;
        ssize_t g = read(p->out, buf, sizeof(buf));
        if (g <= 0) return;
        got = (long)g;
#endif
        for (long i = 0; i < got; i++) {
            char c = buf[i];
            if (c == '\r') continue;
            if (c == '\n' || p->llen + 1 >= sizeof(p->line)) {
                p->line[p->llen] = '\0';
                if (p->llen) say(s, p, p->line, false);
                p->llen = 0;
                if (c == '\n') continue;
            }
            p->line[p->llen++] = c;
        }
    }
}

// uscito? (codice in *code). Chiude le sue risorse
static bool exited(Proc* p, int* code) {
#ifdef _WIN32
    if (!p->proc || WaitForSingleObject(p->proc, 0) != WAIT_OBJECT_0) return false;
    DWORD ec = 0;
    GetExitCodeProcess(p->proc, &ec);
    *code = (int)ec;
    CloseHandle(p->proc);
    p->proc = NULL;
    if (p->job) { CloseHandle(p->job); p->job = NULL; }  // (i figli rimasti nel job muoiono con lui)
    if (p->out) { CloseHandle(p->out); p->out = NULL; }
#else
    int st = 0;
    if (p->pid <= 0 || waitpid(p->pid, &st, WNOHANG) != p->pid) return false;
    *code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
    kill(-p->pid, SIGTERM);                              // figli rimasti nel gruppo (un "&" nel comando)
    p->pid = 0;
    if (p->out >= 0) { close(p->out); p->out = -1; }
#endif
    return true;
}

// ferma il processo e tutto il suo gruppo: SIGTERM, al più 2 s, poi SIGKILL (Windows: il job)
static void stop_proc(Proc* p) {
#ifdef _WIN32
    if (p->job) TerminateJobObject(p->job, 1);
    else if (p->proc) TerminateProcess(p->proc, 1);
    if (p->proc) { WaitForSingleObject(p->proc, 2000); CloseHandle(p->proc); p->proc = NULL; }
    if (p->job) { CloseHandle(p->job); p->job = NULL; }
    if (p->out) { CloseHandle(p->out); p->out = NULL; }
#else
    if (p->pid > 0) {
        kill(-p->pid, SIGTERM);
        int st;
        bool gone = false;
        for (int i = 0; i < 200 && !gone; i++) {
            pid_t w = waitpid(p->pid, &st, WNOHANG);
            gone = w == p->pid || (w < 0 && errno == ECHILD);
            if (!gone) { struct timespec ts = { 0, 10 * 1000000L }; nanosleep(&ts, NULL); }
        }
        kill(-p->pid, SIGKILL);                          // il gruppo intero (anche figli che ignorano SIGTERM)
        if (!gone) waitpid(p->pid, &st, 0);
        p->pid = 0;
    }
    if (p->out >= 0) { close(p->out); p->out = -1; }
#endif
}

// ── API ────────────────────────────────────────────────────────

ProcSup* procs_create(ProcLog out, void* ud) {
    ProcSup* s = calloc(1, sizeof(ProcSup));
    if (!s) return NULL;
    pm_init(&s->mx);
    s->out = out;
    s->ud = ud;
    return s;
}

bool procs_ensure(ProcSup* s, const char* key, const char* name, const char* command, const char* cwd, int port) {
    if (!s || !key || !command || !command[0]) return false;
    pm_lock(&s->mx);
    for (int i = 0; i < s->n; i++) if (!strcmp(s->v[i].key, key)) { pm_unlock(&s->mx); return true; }
    if (s->n == s->cap) {
        int nc = s->cap ? s->cap * 2 : 8;
        Proc* nv = realloc(s->v, sizeof(Proc) * (size_t)nc);
        if (!nv) { pm_unlock(&s->mx); return false; }
        s->v = nv;
        s->cap = nc;
    }
    Proc* p = &s->v[s->n];
    memset(p, 0, sizeof(*p));
#ifndef _WIN32
    p->out = -1;
#endif
    p->key = strdup(key);
    p->name = strdup(name && name[0] ? name : key);
    p->cmd = strdup(command);
    p->cwd = cwd && cwd[0] ? strdup(cwd) : NULL;
    p->port = port;
    p->backoff_ms = 1000;
    if (!p->key || !p->name || !p->cmd || (cwd && cwd[0] && !p->cwd)) {
        free(p->key); free(p->name); free(p->cmd); free(p->cwd);
        pm_unlock(&s->mx);
        return false;
    }
    s->n++;
    if (!start(s, p)) p->next_start = pr_now() + p->backoff_ms;
    pm_unlock(&s->mx);
    return true;
}

void procs_tick(ProcSup* s) {
    if (!s) return;
    pm_lock(&s->mx);
    double now = pr_now();
    for (int i = 0; i < s->n; i++) {
        Proc* p = &s->v[i];
        drain(s, p);
        int code;
        if (running(p) && exited(p, &code)) {
            drain(s, p);
            // rimasto su almeno 30 s: si riparte subito dopo 1 s; altrimenti attese doppie fino a 30 s
            p->backoff_ms = now - p->started > 30000 ? 1000 : (p->backoff_ms < 15000 ? p->backoff_ms * 2 : 30000);
            p->next_start = now + p->backoff_ms;
            char msg[120];
            snprintf(msg, sizeof(msg), "exited with code %d: restarting in %d s", code, p->backoff_ms / 1000);
            say(s, p, msg, true);
        }
        if (!running(p) && p->next_start > 0 && now >= p->next_start) {
            p->restarts++;
            if (!start(s, p)) p->next_start = now + p->backoff_ms;
            else p->next_start = 0;
        }
    }
    pm_unlock(&s->mx);
}

int procs_count(ProcSup* s) {
    if (!s) return 0;
    pm_lock(&s->mx);
    int n = s->n;
    pm_unlock(&s->mx);
    return n;
}

int procs_restarts(ProcSup* s, const char* key) {
    int r = -1;
    if (!s) return r;
    pm_lock(&s->mx);
    for (int i = 0; i < s->n; i++) if (!strcmp(s->v[i].key, key)) r = s->v[i].restarts;
    pm_unlock(&s->mx);
    return r;
}

int procs_pid(ProcSup* s, const char* key) {
    int pid = 0;
    if (!s) return 0;
    pm_lock(&s->mx);
    for (int i = 0; i < s->n; i++)
        if (!strcmp(s->v[i].key, key) && running(&s->v[i])) {
#ifdef _WIN32
            pid = (int)GetProcessId(s->v[i].proc);
#else
            pid = (int)s->v[i].pid;
#endif
        }
    pm_unlock(&s->mx);
    return pid;
}

bool procs_stop(ProcSup* s, const char* key) {
    if (!s || !key) return false;
    pm_lock(&s->mx);
    int i = 0;
    while (i < s->n && strcmp(s->v[i].key, key)) i++;
    bool found = i < s->n;
    if (found) {
        Proc* p = &s->v[i];
        if (running(p)) { drain(s, p); stop_proc(p); say(s, p, "stopped", true); }
        free(p->key); free(p->name); free(p->cmd); free(p->cwd);
        s->v[i] = s->v[--s->n];
    }
    pm_unlock(&s->mx);
    return found;
}

void procs_free(ProcSup* s) {
    if (!s) return;
    pm_lock(&s->mx);
    for (int i = 0; i < s->n; i++) {
        Proc* p = &s->v[i];
        if (running(p)) { stop_proc(p); say(s, p, "stopped", true); }
        free(p->key); free(p->name); free(p->cmd); free(p->cwd);
    }
    free(s->v);
    pm_unlock(&s->mx);
    pm_destroy(&s->mx);
    free(s);
}

static bool is_file(const char* p) { struct stat st; return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG; }

// U6: dove l'app scarica cloudflared per l'utente (niente diritti di amministratore)
void sv_cloudflared_local(char* out, size_t n) {
#ifdef _WIN32
    const char* d = getenv("LOCALAPPDATA");
    snprintf(out, n, "%s\\SegVault\\cloudflared.exe", d && d[0] ? d : ".");
#else
    const char* x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
    if (x && x[0] == '/') snprintf(out, n, "%s/segvault/cloudflared", x);
    else snprintf(out, n, "%s/.local/share/segvault/cloudflared", h && h[0] ? h : ".");
#endif
}

bool sv_cloudflared_find(char* cf, size_t n) {
    cf[0] = '\0';
    const char* env = getenv("SEGVAULT_CLOUDFLARED");
    if (env && env[0]) { if (is_file(env)) snprintf(cf, n, "%s", env); return cf[0] != '\0'; }
#ifdef _WIN32
    const char* exe_name = "cloudflared.exe";
    char sep = ';';
#else
    const char* exe_name = "cloudflared";
    char sep = ':';
#endif
    const char* path = getenv("PATH");
    while (path && *path && !cf[0]) {
        const char* e = strchr(path, sep);
        size_t l = e ? (size_t)(e - path) : strlen(path);
        char cand[1024];
        snprintf(cand, sizeof(cand), "%.*s/%s", (int)(l < 900 ? l : 900), path, exe_name);
        if (l && is_file(cand)) snprintf(cf, n, "%s", cand);
        path = e ? e + 1 : NULL;
    }
    if (!cf[0]) {
        char loc[1024];
        sv_cloudflared_local(loc, sizeof(loc));
        if (is_file(loc)) snprintf(cf, n, "%s", loc);
    }
    return cf[0] != '\0';
}
