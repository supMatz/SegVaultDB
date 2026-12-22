/*
SCOPO: date e ore di MySQL (analisi, DATE_FORMAT, STR_TO_DATE, intervalli, settimane, fusi) e hash / codifiche (MD5, CRC32, esadecimale).
       Diviso da eval.c (CR-M6); tipi e funzioni comuni in exec_int.h.
*/
#include "exec_int.h"

// ── date ──

long long days_from_civil(long long y, int m, int d) {
    y -= m <= 2;
    long long era = (y >= 0 ? y : y - 399) / 400;
    long long yoe = y - era * 400;
    long long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(long long z, int* y, int* m, int* d) {
    z += 719468;
    long long era = (z >= 0 ? z : z - 146096) / 146097;
    long long doe = z - era * 146097;
    long long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long yy = yoe + era * 400;
    long long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    long long mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}

int days_in_month(int y, int m) {
    static const int D[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 31;
    return D[m - 1] + (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0));
}

// 'YYYY-MM-DD[ HH:MM[:SS[.f]]]', 'YYYY/MM/DD', 'YYYYMMDD[HHMMSS]', 'HH:MM:SS' (solo ora)
bool mydt_parse(const char* s, MyDT* t) {
    memset(t, 0, sizeof(*t));
    while (isspace((unsigned char)*s)) s++;
    int k = 0, y, mo, d;
    if (sscanf(s, "%d%*[-/.]%d%*[-/.]%d%n", &y, &mo, &d, &k) == 3 && k >= 8) {
        t->y = y; t->mo = mo; t->d = d; t->has_date = true;
        s += k;
    } else {
        int n = 0;
        while (isdigit((unsigned char)s[n])) n++;
        if (n == 8 || n == 14) {
            char b[16];
            memcpy(b, s, (size_t)n); b[n] = '\0';
            t->y = (b[0] - '0') * 1000 + (b[1] - '0') * 100 + (b[2] - '0') * 10 + (b[3] - '0');
            t->mo = (b[4] - '0') * 10 + (b[5] - '0');
            t->d = (b[6] - '0') * 10 + (b[7] - '0');
            t->has_date = true;
            if (n == 14) {
                t->h = (b[8] - '0') * 10 + (b[9] - '0'); t->mi = (b[10] - '0') * 10 + (b[11] - '0'); t->s = (b[12] - '0') * 10 + (b[13] - '0');
                t->has_time = true;
            }
            s += n;
        } else {
            int h, mi, sec = 0;
            if (sscanf(s, "%d:%d%n", &h, &mi, &k) == 2) {
                t->h = h; t->mi = mi; s += k;
                if (*s == ':') { if (sscanf(s + 1, "%d%n", &sec, &k) == 1) { t->s = sec; s += 1 + k; } }
                if (*s == '.') { s++; long us = 0; int dg = 0; while (isdigit((unsigned char)*s) && dg < 6) { us = us * 10 + (*s++ - '0'); dg++; } while (dg++ < 6) us *= 10; t->us = us; }
                t->has_time = true;
                return h >= -838 && h <= 838 && mi >= 0 && mi < 60 && t->s >= 0 && t->s < 60;
            }
            return false;
        }
    }
    if (*s == ' ' || *s == 'T') {
        int h, mi, sec = 0;
        if (sscanf(s + 1, "%d:%d%n", &h, &mi, &k) == 2) {
            s += 1 + k;
            if (*s == ':' && sscanf(s + 1, "%d%n", &sec, &k) == 1) s += 1 + k;
            t->h = h; t->mi = mi; t->s = sec; t->has_time = true;
            if (*s == '.') { s++; long us = 0; int dg = 0; while (isdigit((unsigned char)*s) && dg < 6) { us = us * 10 + (*s++ - '0'); dg++; } while (dg++ < 6) us *= 10; t->us = us; }
        }
    }
    if (t->y == 0 && t->mo == 0 && t->d == 0) return true;          // data zero di MySQL
    return t->mo >= 1 && t->mo <= 12 && t->d >= 1 && t->d <= days_in_month(t->y, t->mo) &&
           t->h >= 0 && t->h < 24 && t->mi >= 0 && t->mi < 60 && t->s >= 0 && t->s < 60;
}

long long mydt_secs(const MyDT* t) {
    return days_from_civil(t->y, t->mo, t->d) * 86400LL + t->h * 3600LL + t->mi * 60LL + t->s;
}

void mydt_from_secs(long long secs, MyDT* t) {
    long long days = secs >= 0 ? secs / 86400 : -((-secs + 86399) / 86400);
    long long rem = secs - days * 86400;
    civil_from_days(days, &t->y, &t->mo, &t->d);
    t->h = (int)(rem / 3600); t->mi = (int)(rem / 60 % 60); t->s = (int)(rem % 60);
    t->has_date = true;
}

void mydt_text(const MyDT* t, bool with_time, char* out, size_t n) {
    if (!with_time) snprintf(out, n, "%04d-%02d-%02d", t->y, t->mo, t->d);
    else if (t->us) snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d.%06ld", t->y, t->mo, t->d, t->h, t->mi, t->s, t->us);
    else snprintf(out, n, "%04d-%02d-%02d %02d:%02d:%02d", t->y, t->mo, t->d, t->h, t->mi, t->s);
}

// colonna DATE / DATETIME confrontata con una stringa costante: la costante nella forma della colonna, come la
// conversione di MySQL ('2024-02-01' = '2024-02-01 00:00:00' per un DATETIME, '2024-01-15 00:00:00' = '2024-01-15'
// per un DATE). Prima i due testi si confrontavano così com'erano: niente uguaglianze, bordi sbagliati con < e >.
// Riscrivere la costante vale anche per le ricerche con gli indici
void temporal_literal(const ASTExpr* col, ASTExpr* lit, BindCtx* b) {
    if (!col || !lit || col->type != EXPR_COLUMN || col->bound <= 0 || col->rt_const || lit->type != EXPR_STRING || !lit->str_val) return;
    const BindCtx* bb = b;
    for (int k = 0; k < col->outer && bb; k++) bb = bb->outer;
    int s = BOUND_SRC(col->bound), c = BOUND_COL(col->bound);
    if (!bb || s >= bb->nsrc || !bb->src[s].ts || c >= bb->src[s].ts->num_columns) return;
    DataType t = bb->src[s].ts->columns[c].type;
    if (t != SV_TYPE_DATE && t != SV_TYPE_DATETIME) return;
    MyDT d;
    if (!mydt_parse(lit->str_val, &d) || !d.has_date) return;
    char out[40];
    if (t == SV_TYPE_DATE) {
        if (d.has_time && (d.h || d.mi || d.s || d.us)) return;   // un orario vero: il confronto fra testi è già giusto
        mydt_text(&d, false, out, sizeof(out));
    } else {
        if (!d.has_time) { d.h = d.mi = d.s = 0; d.us = 0; d.has_time = true; }
        mydt_text(&d, true, out, sizeof(out));
    }
    if (!strcmp(out, lit->str_val)) return;
    char* nv = sv_strdup(out);
    if (!nv) return;
    free(lit->str_val);
    lit->str_val = nv;
}

// testo di una data nella forma di un DATE (kind 1) o DATETIME (2); false = non è una data (resta com'è)
bool tnorm_text(const char* sv, int kind, char* buf, size_t n) {
    MyDT d;
    if (!mydt_parse(sv, &d) || !d.has_date) return false;
    if (kind == 1) {
        if (d.has_time && (d.h || d.mi || d.s || d.us)) return false;   // un orario vero: resta (viene dopo la mezzanotte)
        mydt_text(&d, false, buf, n);
    } else {
        if (!d.has_time) { d.h = d.mi = d.s = 0; d.us = 0; d.has_time = true; }
        mydt_text(&d, true, buf, n);
    }
    return true;
}

// tipo DATE / DATETIME di una colonna legata (0 = altro)
static DataType bound_temporal(const ASTExpr* col, const BindCtx* b) {
    if (!col || col->type != EXPR_COLUMN || col->bound <= 0 || col->rt_const) return 0;
    const BindCtx* bb = b;
    for (int k = 0; k < col->outer && bb; k++) bb = bb->outer;
    int s = BOUND_SRC(col->bound), c = BOUND_COL(col->bound);
    if (!bb || s >= bb->nsrc || !bb->src[s].ts || c >= bb->src[s].ts->num_columns) return 0;
    DataType t = bb->src[s].ts->columns[c].type;
    return t == SV_TYPE_DATE || t == SV_TYPE_DATETIME ? t : 0;
}

// CR-B10: colonna DATE / DATETIME confrontata con un'espressione calcolata (t = CURDATE(), t > DATE_SUB(...),
// d = t fra un DATE e un DATETIME): come temporal_literal ma a ogni valutazione, con __TNORM(espr, tipo) intorno
// all'altro operando (il DATE diventa DATETIME a mezzanotte, come in MySQL). Prima si confrontavano i testi:
// '2026-11-28 00:00:00' = '2026-11-28' era falso
void temporal_operand(ASTExpr* cmp, BindCtx* b) {
    for (int side = 0; side < 2; side++) {
        ASTExpr* col = side ? cmp->right : cmp->left;
        ASTExpr** other = side ? &cmp->left : &cmp->right;
        DataType t = bound_temporal(col, b);
        ASTExpr* o = *other;
        if (!t || !o || o->type == EXPR_STRING || o->type == EXPR_NULL || o->type == EXPR_INT || o->type == EXPR_FLOAT || o->param) continue;
        if (o->type == EXPR_FUNC && !strcmp(o->func, "__TNORM")) return;     // già fatto (piano rifatto, prepared)
        DataType ot = bound_temporal(o, b);
        if (o->type == EXPR_COLUMN && !(ot && ot != t)) continue;     // colonna dello stesso tipo o non di date: com'era
        if (ot == SV_TYPE_DATE && t == SV_TYPE_DATETIME) { /* d = t: il DATE diventa DATETIME */ }
        else if (ot == SV_TYPE_DATETIME && t == SV_TYPE_DATE) continue;   // lo fa il giro con i lati scambiati
        ASTExpr* w = sv_calloc(1, sizeof(ASTExpr));
        ASTExpr** args = w ? sv_calloc(2, sizeof(ASTExpr*)) : NULL;
        ASTExpr* k = args ? sv_calloc(1, sizeof(ASTExpr)) : NULL;
        if (!k) { free(args); free(w); return; }
        k->type = EXPR_INT;
        k->int_val = t == SV_TYPE_DATETIME ? 2 : 1;
        w->type = EXPR_FUNC;
        snprintf(w->func, sizeof(w->func), "__TNORM");
        w->args = args;
        w->nargs = 2;
        args[0] = o;
        args[1] = k;
        w->depth = o->depth + 1;
        *other = w;
        return;
    }
}

void local_now(MyDT* t, bool utc) {
    time_t now = time(NULL);
    struct tm tmv = {0};
#ifdef _WIN32
    if (utc) gmtime_s(&tmv, &now); else localtime_s(&tmv, &now);
#else
    if (utc) gmtime_r(&now, &tmv); else localtime_r(&now, &tmv);
#endif
    memset(t, 0, sizeof(*t));
    t->y = tmv.tm_year + 1900; t->mo = tmv.tm_mon + 1; t->d = tmv.tm_mday;
    t->h = tmv.tm_hour; t->mi = tmv.tm_min; t->s = tmv.tm_sec;
    t->has_date = t->has_time = true;
}

// differenza fra l'ora locale e UTC in secondi (per UNIX_TIMESTAMP / FROM_UNIXTIME)
long long tz_offset(time_t at) {
    struct tm l = {0}, g = {0};
#ifdef _WIN32
    localtime_s(&l, &at); gmtime_s(&g, &at);
#else
    localtime_r(&at, &l); gmtime_r(&at, &g);
#endif
    long long dl = days_from_civil(l.tm_year + 1900, l.tm_mon + 1, l.tm_mday) * 86400LL + l.tm_hour * 3600 + l.tm_min * 60 + l.tm_sec;
    long long dg = days_from_civil(g.tm_year + 1900, g.tm_mon + 1, g.tm_mday) * 86400LL + g.tm_hour * 3600 + g.tm_min * 60 + g.tm_sec;
    return dl - dg;
}

const char* const MONTH_NAMES[] = { "January", "February", "March", "April", "May", "June", "July", "August",
                                           "September", "October", "November", "December" };
const char* const DAY_NAMES[] = { "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday" };

int weekday_mon0(const MyDT* t) {          // 0 = lunedì
    long long z = days_from_civil(t->y, t->mo, t->d);
    long long w = (z + 3) % 7;                    // 1970-01-01 era giovedì
    return (int)(w < 0 ? w + 7 : w);
}

int day_of_year(const MyDT* t) { return (int)(days_from_civil(t->y, t->mo, t->d) - days_from_civil(t->y, 1, 1)) + 1; }

// WEEK(d, mode) di MySQL: modi 0..7 (primo giorno, intervallo 0-53 o 1-53, regola della prima settimana)
int mysql_week(const MyDT* t, int mode, int* year_out) {
    bool monday_first = mode & 1;
    bool range1_53 = mode & 2;
    bool first_week_4days = (mode == 1 || mode == 3 || mode == 4 || mode == 6);
    if (mode == 4 || mode == 6) monday_first = false; else if (mode == 5 || mode == 7) monday_first = true;
    if (mode == 1 || mode == 3) monday_first = true;
    int y = t->y;
    long long day = days_from_civil(t->y, t->mo, t->d);
    long long jan1 = days_from_civil(y, 1, 1);
    int wd_jan1 = (int)(((jan1 + 3) % 7 + 7) % 7);                     // 0 = lunedì
    int first_day_off = monday_first ? wd_jan1 : (wd_jan1 + 1) % 7;    // giorni dall'inizio della settimana
    long long week_start;
    if (first_week_4days) week_start = first_day_off <= 3 ? jan1 - first_day_off : jan1 + (7 - first_day_off);
    else week_start = first_day_off == 0 ? jan1 : jan1 + (7 - first_day_off);
    int week;
    if (day < week_start) {
        if (!range1_53) { if (year_out) *year_out = y; return 0; }
        MyDT prev = { y - 1, 12, 31, 0, 0, 0, 0, true, false };
        return mysql_week(&prev, mode, year_out);
    }
    week = (int)((day - week_start) / 7) + 1;
    if (year_out) *year_out = y;
    if (range1_53 && week >= 52) {                                     // forse è la settimana 1 dell'anno dopo
        long long njan1 = days_from_civil(y + 1, 1, 1);
        int nwd = (int)(((njan1 + 3) % 7 + 7) % 7);
        int noff = monday_first ? nwd : (nwd + 1) % 7;
        long long nstart = first_week_4days ? (noff <= 3 ? njan1 - noff : njan1 + (7 - noff)) : (noff == 0 ? njan1 : njan1 + (7 - noff));
        if (day >= nstart) { if (year_out) *year_out = y + 1; return 1; }
    }
    return week;
}

void date_format_into(const MyDT* t, const char* fmt, TextBuf* tb) {
    char b[64];
    for (const char* p = fmt; *p; p++) {
        if (*p != '%' || !p[1]) { tb_put(tb, p, 1); continue; }
        p++;
        b[0] = '\0';
        int h12 = t->h % 12 == 0 ? 12 : t->h % 12;
        switch (*p) {
            case 'Y': snprintf(b, sizeof(b), "%04d", t->y); break;
            case 'y': snprintf(b, sizeof(b), "%02d", t->y % 100); break;
            case 'm': snprintf(b, sizeof(b), "%02d", t->mo); break;
            case 'c': snprintf(b, sizeof(b), "%d", t->mo); break;
            case 'd': snprintf(b, sizeof(b), "%02d", t->d); break;
            case 'e': snprintf(b, sizeof(b), "%d", t->d); break;
            case 'D': snprintf(b, sizeof(b), "%d%s", t->d, (t->d % 100 >= 11 && t->d % 100 <= 13) ? "th" : t->d % 10 == 1 ? "st" : t->d % 10 == 2 ? "nd" : t->d % 10 == 3 ? "rd" : "th"); break;
            case 'H': snprintf(b, sizeof(b), "%02d", t->h); break;
            case 'k': snprintf(b, sizeof(b), "%d", t->h); break;
            case 'h': case 'I': snprintf(b, sizeof(b), "%02d", h12); break;
            case 'l': snprintf(b, sizeof(b), "%d", h12); break;
            case 'i': snprintf(b, sizeof(b), "%02d", t->mi); break;
            case 's': case 'S': snprintf(b, sizeof(b), "%02d", t->s); break;
            case 'f': snprintf(b, sizeof(b), "%06ld", t->us); break;
            case 'p': sv_strlcpy(b, sizeof(b), t->h < 12 ? "AM" : "PM"); break;
            case 'T': snprintf(b, sizeof(b), "%02d:%02d:%02d", t->h, t->mi, t->s); break;
            case 'r': snprintf(b, sizeof(b), "%02d:%02d:%02d %s", h12, t->mi, t->s, t->h < 12 ? "AM" : "PM"); break;
            case 'M': sv_strlcpy(b, sizeof(b), t->mo >= 1 && t->mo <= 12 ? MONTH_NAMES[t->mo - 1] : ""); break;
            case 'b': snprintf(b, sizeof(b), "%.3s", t->mo >= 1 && t->mo <= 12 ? MONTH_NAMES[t->mo - 1] : ""); break;
            case 'W': sv_strlcpy(b, sizeof(b), DAY_NAMES[weekday_mon0(t)]); break;
            case 'a': snprintf(b, sizeof(b), "%.3s", DAY_NAMES[weekday_mon0(t)]); break;
            case 'w': snprintf(b, sizeof(b), "%d", (weekday_mon0(t) + 1) % 7); break;
            case 'j': snprintf(b, sizeof(b), "%03d", day_of_year(t)); break;
            case 'U': snprintf(b, sizeof(b), "%02d", mysql_week(t, 0, NULL)); break;
            case 'u': snprintf(b, sizeof(b), "%02d", mysql_week(t, 1, NULL)); break;
            case 'V': snprintf(b, sizeof(b), "%02d", mysql_week(t, 2, NULL)); break;
            case 'v': snprintf(b, sizeof(b), "%02d", mysql_week(t, 3, NULL)); break;
            case 'X': { int yy; mysql_week(t, 2, &yy); snprintf(b, sizeof(b), "%04d", yy); break; }
            case 'x': { int yy; mysql_week(t, 3, &yy); snprintf(b, sizeof(b), "%04d", yy); break; }
            default: b[0] = *p; b[1] = '\0';
        }
        tb_put(tb, b, strlen(b));
    }
}

// STR_TO_DATE: i formati più usati; false se il testo non corrisponde
bool str_to_date(const char* s, const char* fmt, MyDT* t) {
    memset(t, 0, sizeof(*t));
    bool pm = false, h12 = false;
    for (const char* p = fmt; *p; p++) {
        if (*p != '%') {
            if (isspace((unsigned char)*p)) { while (isspace((unsigned char)*s)) s++; continue; }
            if (*s != *p) return false;
            s++;
            continue;
        }
        p++;
        int v = 0, n = 0;
        int maxd = (*p == 'Y') ? 4 : (*p == 'f') ? 6 : (*p == 'j') ? 3 : 2;
        switch (*p) {
            case 'Y': case 'y': case 'm': case 'c': case 'd': case 'e': case 'H': case 'k': case 'h': case 'I': case 'l':
            case 'i': case 's': case 'S': case 'f': case 'j':
                while (n < maxd && isdigit((unsigned char)*s)) { v = v * 10 + (*s++ - '0'); n++; }
                if (!n) return false;
                if (*p == 'Y') t->y = v; else if (*p == 'y') t->y = v < 70 ? 2000 + v : 1900 + v;
                else if (*p == 'm' || *p == 'c') t->mo = v; else if (*p == 'd' || *p == 'e') t->d = v;
                else if (*p == 'H' || *p == 'k') t->h = v; else if (*p == 'i') t->mi = v; else if (*p == 's' || *p == 'S') t->s = v;
                else if (*p == 'f') { while (n++ < 6) v *= 10; t->us = v; }
                else if (*p == 'j') { MyDT x; mydt_from_secs((days_from_civil(t->y, 1, 1) + v - 1) * 86400LL, &x); t->mo = x.mo; t->d = x.d; }
                else { t->h = v; h12 = true; }
                break;
            case 'p':
                if (!strncasecmp(s, "PM", 2)) pm = true; else if (strncasecmp(s, "AM", 2)) return false;
                s += 2;
                break;
            case 'M': case 'b': {
                bool ok = false;
                for (int m = 0; m < 12 && !ok; m++) {
                    size_t l = *p == 'b' ? 3 : strlen(MONTH_NAMES[m]);
                    if (!strncasecmp(s, MONTH_NAMES[m], l)) { t->mo = m + 1; s += l; ok = true; }
                }
                if (!ok) return false;
                break;
            }
            case 'W': case 'a':
                while (isalpha((unsigned char)*s)) s++;
                break;
            case 'T': if (sscanf(s, "%d:%d:%d%n", &t->h, &t->mi, &t->s, &n) != 3) return false; s += n; break;
            case '%': if (*s++ != '%') return false; break;
            default: return false;
        }
    }
    if (h12) { if (t->h == 12) t->h = 0; if (pm) t->h += 12; }
    t->has_date = true;
    t->has_time = t->h || t->mi || t->s || strchr(fmt, 'H') || strchr(fmt, 'T') || strchr(fmt, 'i');
    return t->mo >= 0 && t->mo <= 12 && t->d >= 0 && t->d <= 31 && t->h < 24 && t->mi < 60 && t->s < 60;
}

// aggiunge un INTERVAL (unità di MySQL, anche composte come DAY_HOUR '1 2'); false = valore non valido
bool mydt_add(MyDT* t, const char* unit, const char* val, int sign) {
    long long parts[5] = {0};
    int np = 0;
    const char* p = val;
    bool neg = false;
    long long frac = 0;                                          // microsecondi dopo il punto di SECOND
    while (isspace((unsigned char)*p)) p++;
    if (*p == '-') { neg = true; p++; }
    while (*p && np < 5) {
        if (isdigit((unsigned char)*p)) {
            // oltre 10^12 nessuna unità resta dentro gli anni 0-9999: valore non valido (prima: overflow, UB)
            long long v = 0;
            while (isdigit((unsigned char)*p)) {
                if (v > 1000000000000LL) return false;
                v = v * 10 + (*p++ - '0');
            }
            parts[np++] = v;
        } else if (*p == '.' && !strcmp(unit, "SECOND")) {      // INTERVAL 1.5 SECOND
            p++;
            long us = 0; int dg = 0;
            while (isdigit((unsigned char)*p) && dg < 6) { us = us * 10 + (*p++ - '0'); dg++; }
            while (dg++ < 6) us *= 10;
            frac = us;
        } else p++;
    }
    if (np == 0) return false;
    long long sg = (neg ? -1 : 1) * sign;
    long long secs = 0, months = 0;
    #define LAST(k) (np >= (k) ? parts[np - (k)] : 0)
    if (!strcmp(unit, "MICROSECOND")) frac = parts[0];
    else if (!strcmp(unit, "SECOND")) secs = parts[0];
    else if (!strcmp(unit, "MINUTE")) secs = parts[0] * 60;
    else if (!strcmp(unit, "HOUR")) secs = parts[0] * 3600;
    else if (!strcmp(unit, "DAY")) secs = parts[0] * 86400;
    else if (!strcmp(unit, "WEEK")) secs = parts[0] * 7 * 86400;
    else if (!strcmp(unit, "MONTH")) months = parts[0];
    else if (!strcmp(unit, "QUARTER")) months = parts[0] * 3;
    else if (!strcmp(unit, "YEAR")) months = parts[0] * 12;
    else if (!strcmp(unit, "YEAR_MONTH")) months = LAST(2) * 12 + LAST(1);
    else if (!strcmp(unit, "DAY_HOUR")) secs = LAST(2) * 86400 + LAST(1) * 3600;
    else if (!strcmp(unit, "DAY_MINUTE")) secs = LAST(3) * 86400 + LAST(2) * 3600 + LAST(1) * 60;
    else if (!strcmp(unit, "DAY_SECOND")) secs = LAST(4) * 86400 + LAST(3) * 3600 + LAST(2) * 60 + LAST(1);
    else if (!strcmp(unit, "HOUR_MINUTE")) secs = LAST(2) * 3600 + LAST(1) * 60;
    else if (!strcmp(unit, "HOUR_SECOND")) secs = LAST(3) * 3600 + LAST(2) * 60 + LAST(1);
    else if (!strcmp(unit, "MINUTE_SECOND")) secs = LAST(2) * 60 + LAST(1);
    else return false;
    #undef LAST
    if (months) {
        long long total = (long long)t->y * 12 + (t->mo - 1) + sg * months;
        t->y = (int)(total >= 0 ? total / 12 : -((-total + 11) / 12));
        t->mo = (int)(total - (long long)t->y * 12) + 1;
        int dim = days_in_month(t->y, t->mo);
        if (t->d > dim) t->d = dim;                             // 31 gennaio + 1 mese = 28/29 febbraio
    }
    // prima la parte in microsecondi si leggeva e poi si perdeva: INTERVAL 1.5 SECOND sommava 1 s, MICROSECOND niente
    long long u = t->us + sg * frac;
    long long carry = u >= 0 ? u / 1000000 : -((-u + 999999) / 1000000);
    if (secs || frac) {
        MyDT r;
        mydt_from_secs(mydt_secs(t) + sg * secs + carry, &r);
        r.us = (long)(u - carry * 1000000); r.has_time = t->has_time;
        *t = r;
    }
    return t->y >= 0 && t->y <= 9999;
}

// ── hash e codifiche ──
void md5_bytes(const uint8_t* msg, size_t len, uint8_t out[16]) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af,
        0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
        0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8, 0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
        0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665, 0xf4292244, 0x432aff97,
        0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
        0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391 };
    static const uint8_t R[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    uint32_t h0 = 0x67452301, h1 = 0xefcdab89, h2 = 0x98badcfe, h3 = 0x10325476;
    size_t total = ((len + 8) / 64 + 1) * 64;
    uint8_t* m = sv_calloc(total, 1);
    if (!m) { memset(out, 0, 16); return; }
    memcpy(m, msg, len);
    m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++) m[total - 8 + i] = (uint8_t)(bits >> (8 * i));
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)m[off + i * 4] | (uint32_t)m[off + i * 4 + 1] << 8 | (uint32_t)m[off + i * 4 + 2] << 16 | (uint32_t)m[off + i * 4 + 3] << 24;
        uint32_t a = h0, b = h1, c = h2, d = h3;
        for (int i = 0; i < 64; i++) {
            uint32_t f; int g;
            if (i < 16) { f = (b & c) | (~b & d); g = i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) % 16; }
            else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) % 16; }
            else { f = c ^ (b | ~d); g = (7 * i) % 16; }
            uint32_t tmp = d; d = c; c = b;
            uint32_t x = a + f + K[i] + w[g];
            b = b + ((x << R[i]) | (x >> (32 - R[i])));
            a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d;
    }
    free(m);
    uint32_t h[4] = { h0, h1, h2, h3 };
    for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (uint8_t)(h[i] >> (8 * j));
}

uint32_t crc32_bytes(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    }
    return c ^ 0xFFFFFFFFu;
}

void hex_into(TextBuf* tb, const uint8_t* p, size_t n) {
    static const char H[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { char b[2] = { H[p[i] >> 4], H[p[i] & 15] }; tb_put(tb, b, 2); }
}

const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";


