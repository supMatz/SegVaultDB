// Catalogo italiano (src/app/i18n_it.inc): niente chiavi doppie, stesse specifiche printf nello stesso ordine,
// ricerca in inglese / italiano, pseudo-localizzazione.
#include "src/app/i18n.h"
#include "src/app/sql_explain.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "harness.h"

// Sequenza delle conversioni printf ("%d", "%.60s", "%lld"...): flag/larghezza/precisione + lunghezza + tipo.
static void specs(const char* s, char* out, size_t cap) {
    size_t n = 0;
    out[0] = 0;
    for (; *s; s++) {
        if (*s != '%') continue;
        if (s[1] == '%') { s++; continue; }
        s++;
        while (*s && strchr("-+ #0123456789.*", *s)) s++;
        char spec[16]; int k = 0;
        while (*s && strchr("hlLqjzt", *s) && k < 8) spec[k++] = *s++;
        if (!*s) break;
        spec[k++] = *s; spec[k] = 0;
        if (n + (size_t)k + 2 < cap) { out[n++] = '%'; memcpy(out + n, spec, (size_t)k); n += (size_t)k; out[n] = 0; }
    }
}

int main(void) {
    int n = i18n_count();
    CHECK(n > 400, "catalogo con %d voci", n);
    for (int i = 0; i < n; i++) {
        const char* k = i18n_key(i); const char* v = i18n_it(i);
        CHECK(k && v && k[0] && v[0], "voce %d vuota", i);
        for (int j = i + 1; j < n; j++) CHECK(strcmp(k, i18n_key(j)) != 0, "chiave doppia: %s", k);
        char a[128], b[128];
        specs(k, a, sizeof a); specs(v, b, sizeof b);
        CHECK(strcmp(a, b) == 0, "specifiche diverse in \"%s\": %s / %s", k, a, b);
    }
    i18n_set(LANG_EN);
    CHECK(i18n_lang() == LANG_EN, "inglese");
    CHECK(strcmp(tr("Settings"), "Settings") == 0, "EN invariato");
    i18n_set(LANG_IT);
    CHECK(strcmp(tr("Settings"), "Impostazioni") == 0, "IT tradotto: %s", tr("Settings"));
    CHECK(strcmp(tr("Structure of %.60s\xe2\x80\xa6"), "Struttura di %.60s\xe2\x80\xa6") == 0, "IT formato");
    CHECK(strcmp(tr("customers"), "customers") == 0, "testo sconosciuto invariato");
    CHECK(tr(NULL) == NULL && strcmp(tr(""), "") == 0, "NULL e vuoto");
    for (int i = 0; i < n; i++) CHECK(tr(i18n_key(i)) == i18n_it(i), "ricerca della voce %d", i);
    const char* themes[] = { "Sky", "Violet", "Graphite", "Forest", "Daylight", "light", "dark", "Midnight", "Ocean",
                             "Peony", "Ember", "Mocha", "Nightfall", "High contrast", "Paper", "Mint", "Lavender",
                             "High contrast light" };
    for (int i = 0; i < (int)(sizeof themes / sizeof *themes); i++) CHECK(strcmp(tr(themes[i]), themes[i]) != 0, "nome del tema tradotto: %s", themes[i]);
    setenv("LANG", "it_IT.UTF-8", 1); unsetenv("LC_ALL"); unsetenv("LC_MESSAGES");
    CHECK(i18n_system_lang() == LANG_IT, "LANG=it_IT");
    setenv("LANG", "en_US.UTF-8", 1);
    CHECK(i18n_system_lang() == LANG_EN, "LANG=en_US");
    // spiegazioni degli errori: il messaggio vero del motore trova la sua, tradotta; gli sconosciuti nessuna
    const char* errs[][2] = {
        { "Unknown column 'nme' in field list", "colonna" },
        { "Table or view 'clienti' not found", "tabella o vista" },
        { "Table not found", "tabella o vista" },
        { "Database not found", "database" },
        { "database 'x' not found", "database" },
        { "Table or view 'p' already exists", "Esiste gi\xc3\xa0" },
        { "Duplicate entry '5' for primary key 'id'", "unica" },
        { "Column 'nome' cannot be NULL", "DEFAULT" },
        { "Expected ')' after the column list", "parentesi" },
        { "Unterminated string literal", "apice" },
        { "Column 'id' is ambiguous: qualify it with the table name", "tabella.colonna" },
        { "Function 'f' not found", "CREATE FUNCTION" },
    };
    for (int i = 0; i < (int)(sizeof errs / sizeof *errs); i++) {
        const char* e = sql_error_explain(errs[i][0]);
        CHECK(e && strstr(e, errs[i][1]), "spiegazione di \"%s\": %s", errs[i][0], e ? e : "(nessuna)");
    }
    CHECK(sql_error_explain("Procedure 'p' not found") == NULL && sql_error_explain(NULL) == NULL, "errore senza spiegazione");
    i18n_set(LANG_AUTO);
    CHECK(i18n_lang() == LANG_EN, "automatica = sistema");
    return test_summary("i18n");
}
