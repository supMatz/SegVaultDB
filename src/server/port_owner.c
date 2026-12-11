/*
SCOPO: chi tiene una porta occupata (sv_port_owner) e la chiusura ordinata di un altro SegVault che la tiene
(sv_busy_segvault_pid, sv_stop_segvault, P4.22). Separato da server.c (CR-M6).
*/
#include "server_int.h"
#include <signal.h>

bool sv_port_owner(int port, char* out, size_t outsz) {
    out[0] = '\0';
#ifdef _WIN32
    ULONG sz = 0;
    GetExtendedTcpTable(NULL, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    MIB_TCPTABLE_OWNER_PID* t = sz ? malloc(sz) : NULL;
    bool found = false;
    if (t && GetExtendedTcpTable(t, &sz, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) == NO_ERROR) {
        for (DWORD i = 0; i < t->dwNumEntries && !found; i++) {
            if (ntohs((u_short)t->table[i].dwLocalPort) != port) continue;
            DWORD pid = t->table[i].dwOwningPid;
            char name[MAX_PATH] = "";
            HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (h) {
                DWORD nl = sizeof(name);
                if (!QueryFullProcessImageNameA(h, 0, name, &nl)) name[0] = '\0';
                CloseHandle(h);
            }
            const char* b = strrchr(name, '\\');
            snprintf(out, outsz, "%s (pid %lu)", name[0] ? (b ? b + 1 : name) : "another program", (unsigned long)pid);
            found = true;
        }
    }
    free(t);
    return found;
#else
    // /proc/net/tcp[6]: la riga in ascolto (stato 0A) sulla porta -> inode del socket -> processo con quel socket
    unsigned long inode = 0;
    unsigned uid = 0;
    static const char* const F[] = { "/proc/net/tcp", "/proc/net/tcp6" };
    for (int k = 0; k < 2 && !inode; k++) {
        FILE* f = fopen(F[k], "r" SV_FE);
        if (!f) continue;
        char line[512];
        if (!fgets(line, sizeof(line), f)) { fclose(f); continue; }
        while (fgets(line, sizeof(line), f)) {
            char local[64], rem[64];
            unsigned st, u;
            unsigned long ino;
            if (sscanf(line, "%*d: %63s %63s %x %*s %*s %*s %u %*d %lu", local, rem, &st, &u, &ino) != 5) continue;
            char* colon = strrchr(local, ':');
            if (st != 0x0A || !colon || (int)strtol(colon + 1, NULL, 16) != port) continue;
            inode = ino;
            uid = u;
            break;
        }
        fclose(f);
    }
    if (!inode) return false;
    char want[64];
    snprintf(want, sizeof(want), "socket:[%lu]", inode);
    DIR* d = opendir("/proc");
    struct dirent* e;
    while (d && (e = readdir(d)) && !out[0]) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        char fdp[300];
        snprintf(fdp, sizeof(fdp), "/proc/%s/fd", e->d_name);
        DIR* fd = opendir(fdp);
        struct dirent* x;
        while (fd && (x = readdir(fd))) {
            char lp[600], tgt[128];
            snprintf(lp, sizeof(lp), "%s/%s", fdp, x->d_name);
            ssize_t n = readlink(lp, tgt, sizeof(tgt) - 1);
            if (n <= 0) continue;
            tgt[n] = '\0';
            if (strcmp(tgt, want)) continue;
            char cp[300], comm[64] = "";
            snprintf(cp, sizeof(cp), "/proc/%s/comm", e->d_name);
            FILE* c = fopen(cp, "r" SV_FE);
            if (c) { if (fgets(comm, sizeof(comm), c)) comm[strcspn(comm, "\n")] = '\0'; fclose(c); }
            snprintf(out, outsz, "%s (pid %s)", comm[0] ? comm : "a program", e->d_name);
            break;
        }
        if (fd) closedir(fd);
    }
    if (d) closedir(d);
    // processo di un altro utente (es. il servizio mysqld del sistema): almeno il suo utente
    if (!out[0]) snprintf(out, outsz, "a program of user %u%s", uid, uid == 0 ? " (root: a system service)" : "");
    return true;
#endif
}

// P4.22: il pid di un altro SegVault che tiene la porta di un errore di avvio ("port 8484 (web) is in use by
// segvault-server (pid 123)"), 0 se la tiene un altro programma o non si sa chi
int sv_busy_segvault_pid(const char* err) {
    const char* by = err ? strstr(err, " is in use by ") : NULL;
    if (!by) return 0;
    by += 14;
    static const char SV[] = "segvault";
    for (int i = 0; SV[i]; i++) if (tolower((unsigned char)by[i]) != SV[i]) return 0;
    const char* p = strstr(by, "(pid ");
    int pid = p ? atoi(p + 5) : 0;
#ifdef _WIN32
    if (pid == (int)GetCurrentProcessId()) return 0;
#else
    if (pid == (int)getpid()) return 0;
#endif
    return pid > 0 ? pid : 0;
}

#ifdef _WIN32
typedef struct { DWORD pid; int n; } CloseCtx;
static BOOL CALLBACK close_windows_of(HWND h, LPARAM lp) {
    CloseCtx* c = (CloseCtx*)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == c->pid && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) { PostMessageA(h, WM_CLOSE, 0, 0); c->n++; }
    return TRUE;
}
#endif

// P4.22: chiede all'altro SegVault di chiudersi in modo ordinato (SIGTERM: salva e chiude i dati come Ctrl+C; su
// Windows WM_CLOSE alla sua finestra) e aspetta al più wait_ms che esca
bool sv_stop_segvault(int pid, int wait_ms, char* err, size_t errsz) {
    if (err && errsz) err[0] = '\0';
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) { if (err) snprintf(err, errsz, "process %d is gone or not accessible", pid); return false; }
    char name[MAX_PATH] = "";
    DWORD nl = sizeof(name);
    if (!QueryFullProcessImageNameA(h, 0, name, &nl)) name[0] = '\0';
    const char* b = strrchr(name, '\\');
    b = b ? b + 1 : name;
    if (_strnicmp(b, "segvault", 8)) { CloseHandle(h); if (err) snprintf(err, errsz, "process %d is not SegVault", pid); return false; }
    CloseCtx c = { (DWORD)pid, 0 };
    EnumWindows(close_windows_of, (LPARAM)&c);
    if (!c.n) {
        CloseHandle(h);
        if (err) snprintf(err, errsz, "%s (pid %d) has no window to close: stop it from its console with Ctrl+C", b, pid);
        return false;
    }
    bool gone = WaitForSingleObject(h, (DWORD)wait_ms) == WAIT_OBJECT_0;
    CloseHandle(h);
#else
    char cp[64], comm[64] = "";
    snprintf(cp, sizeof(cp), "/proc/%d/comm", pid);
    FILE* f = fopen(cp, "r" SV_FE);
    if (f) { if (!fgets(comm, sizeof(comm), f)) comm[0] = '\0'; fclose(f); }
    if (strncmp(comm, "segvault", 8)) {             // il pid può essere stato riusato da un altro programma
        if (err) snprintf(err, errsz, "process %d is not SegVault (or is gone)", pid);
        return false;
    }
    if (kill(pid, SIGTERM) != 0) {
        if (err) snprintf(err, errsz, "cannot stop process %d: %s", pid, strerror(errno));
        return false;
    }
    bool gone = false;
    for (int t = 0; t < wait_ms && !gone; t += 50) {
        sleep_ms(50);
        gone = kill(pid, 0) != 0 && errno == ESRCH;
        if (!gone) {                                    // uscito ma non ancora raccolto (zombie): è chiuso, la porta è libera
            char sp[64], st[256] = "";
            snprintf(sp, sizeof(sp), "/proc/%d/stat", pid);
            FILE* sf = fopen(sp, "r" SV_FE);
            if (sf) { if (!fgets(st, sizeof(st), sf)) st[0] = '\0'; fclose(sf); }
            const char* rp = strrchr(st, ')');
            gone = !sf || (rp && rp[1] == ' ' && rp[2] == 'Z');
        }
    }
#endif
    if (!gone && err) snprintf(err, errsz, "SegVault (pid %d) did not close within %d s", pid, wait_ms / 1000);
    return gone;
}
