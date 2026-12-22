/*
SCOPO: markdown minimo delle risposte della chat (AS2): blocchi di codice SQL a colori, titoli, elenchi.
       Separato da window_chat.c per provarlo da solo (tests/test_chat_md.c).
*/
#include "chat_md.h"
#include "theme.h"
#include "../app/sql_text.h"
#include <ctype.h>
#include <string.h>

// blocchi di codice sempre scuri, anche col tema chiaro
static const Color CODE_BG = { 0x1b, 0x1e, 0x26, 0xff }, CODE_EDGE = { 0x2e, 0x33, 0x40, 0xff }, CODE_FG = { 0xd6, 0xdb, 0xe5, 0xff },
                   CODE_KW = { 0xc6, 0x92, 0xf0, 0xff }, CODE_TYPE = { 0x6c, 0xc4, 0xe0, 0xff }, CODE_FN = { 0x82, 0xaa, 0xff, 0xff },
                   CODE_STR = { 0xa8, 0xd6, 0x7e, 0xff }, CODE_NUM = { 0xf7, 0x9b, 0x6a, 0xff }, CODE_CMT = { 0x6b, 0x73, 0x86, 0xff };

// una riga SQL a colori, tagliata a xmax
static void code_line(PlatformWindow* win, const char* s, int n, int x, int y, int xmax, int px) {
    for (int i = 0, j; i < n && x < xmax; i = j) {
        Color col = CODE_FG; FontStyle fs = FONT_MONO;
        unsigned char ch = (unsigned char)s[i];
        j = i + 1;
        if (ch == '-' && j < n && s[j] == '-') { j = n; col = CODE_CMT; }
        else if (ch == '\'' || ch == '"') { while (j < n && s[j] != (char)ch) j++; j += j < n; col = CODE_STR; }
        else if (isdigit(ch)) { while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '.')) j++; col = CODE_NUM; }
        else if (isalpha(ch) || ch == '_') {
            while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
            SqlWordKind k = sql_classify_word(s + i, j - i);
            if (k == SQL_WORD_KEYWORD) { col = CODE_KW; fs = FONT_MONO_BOLD; }
            else if (k == SQL_WORD_TYPE) col = CODE_TYPE;
            else if (k == SQL_WORD_FUNC || (j < n && s[j] == '(')) col = CODE_FN;
            else if (k == SQL_WORD_LITERAL) col = CODE_NUM;
        } else while (j < n && (s[j] & 0xc0) == 0x80) j++;     // resto del carattere UTF-8
        x += platform_draw_text_ex(win, s + i, j - i, (Point){ x, y }, col, px, fs);
    }
}

// quanti byte di una riga di codice entrano in maxc colonne, senza spezzare un carattere UTF-8
static int code_chunk(const char* p, int m, int maxc) {
    if (m <= maxc) return m;
    int k = maxc;
    while (k > 1 && (p[k] & 0xc0) == 0x80) k--;
    return k;
}

// markdown minimo delle risposte: ```blocchi``` scuri, # titoli, - elenchi, ** e ` tolti; draw=false misura soltanto
int chat_md(PlatformWindow* win, const char* t, int x, int y, int w, Color fg, bool draw) {
    int y0 = y, px = TH_FONT_UI - 1, ch = platform_text_height(win, px, FONT_MONO) + 3;
    Color none = { 0, 0, 0, 0 }, c = draw ? fg : none;
    while (*t) {
        size_t n = strcspn(t, "\n");
        const char* p = t[n] ? t + n + 1 : t + n;
        if (!strncmp(t, "```", 3)) {
            int lines = 0, lab = n > 3 ? 16 : 0, cw = platform_measure_text_ex(win, "M", 1, px, FONT_MONO);
            int maxc = (w - 20) / (cw > 0 ? cw : 7);
            if (maxc < 8) maxc = 8;
            for (const char* q = p; *q && strncmp(q, "```", 3); q += *q == '\n') {
                int m = (int)strcspn(q, "\n"), o = 0;
                do { o += code_chunk(q + o, m - o, maxc); lines++; } while (o < m);
                q += m;
            }
            int bh = lines * ch + 16 + lab;
            if (draw) {
                ui_round_box(win, (Rect){ x, y, w, bh }, CODE_BG, CODE_EDGE, 6);
                if (lab) platform_draw_text_ex(win, t + 3, (int)n - 3, (Point){ x + 10, y + 5 }, CODE_CMT, TH_FONT_SMALL, FONT_MONO);
            }
            for (int ly = y + 8 + lab; *p && strncmp(p, "```", 3);) {
                int m = (int)strcspn(p, "\n"), o = 0;
                do {                                           // le righe lunghe vanno a capo (shortcut: anche dentro una parola)
                    int k = code_chunk(p + o, m - o, maxc);
                    if (draw) code_line(win, p + o, k, x + 10, ly, x + w - 10, px);
                    o += k; ly += ch;
                } while (o < m);
                p += m + (p[m] == '\n');
            }
            if (*p) { p += strcspn(p, "\n"); p += *p == '\n'; }
            y += bh + 6; t = p;
            continue;
        }
        char line[1600];
        const char* q = t;
        int h = 0, ind = 0, k = 0;
        bool head = *q == '#';
        while (*q == '#') q++;
        while (*q == ' ' && q < t + n) q++;
        if (!head && (q[0] == '-' || q[0] == '*') && q[1] == ' ') { q += 2; ind = 16; }
        for (; q < t + n && k < (int)sizeof(line) - 1; q++)
            if (*q != '`' && !(q[0] == '*' && q[1] == '*' && q++)) line[k++] = *q;
        line[k] = 0;
        if (!k) h = 6;
        else if (head) {
            if (draw) platform_draw_text_ex(win, line, k, (Point){ x, y + 2 }, fg, TH_FONT_UI, FONT_UI_BOLD);
            h = platform_text_height(win, TH_FONT_UI, FONT_UI_BOLD) + 6;
        } else {
            if (ind && draw) platform_draw_text_ex(win, "\xe2\x80\xa2", -1, (Point){ x + 3, y }, fg, TH_FONT_UI, FONT_UI);
            h = ui_text_wrap(win, line, x + ind, y, w - ind, c, TH_FONT_UI) + 2;
        }
        y += h; t = p;
    }
    return y - y0;
}
