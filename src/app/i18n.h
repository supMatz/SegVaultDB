/*
SCOPO: lingua dell'interfaccia (P4.15).
       Le stringhe restano scritte in inglese nel codice; tr("Start server") restituisce la traduzione nella lingua
       scelta (italiano o inglese), oppure il testo stesso se manca. Il catalogo italiano è compilato dentro
       (nessuna dipendenza da gettext, un solo eseguibile). La lingua viene dal sistema (LANG / LC_* su Linux,
       lingua dell'interfaccia di Windows) o dall'opzione Language di Settings.
       SEGVAULT_PSEUDO_L10N=1 allunga ogni testo del 40 % fra parentesi quadre: serve a trovare le scritte
       tagliate nei layout fatti a mano.
       Solo il thread della GUI chiama tr().
*/
#ifndef I18N_H
#define I18N_H

enum { LANG_AUTO = 0, LANG_EN, LANG_IT };

void        i18n_set(int choice);          // LANG_AUTO = dal sistema
int         i18n_lang(void);               // LANG_EN o LANG_IT (quella in uso)
int         i18n_system_lang(void);        // quella del sistema
#if defined(__GNUC__)
__attribute__((format_arg(1)))             // i formati tradotti restano controllati sul testo inglese
#endif
const char* tr(const char* en);            // traduzione (o en); NULL -> NULL

// per i test: coppie del catalogo italiano
int         i18n_count(void);
const char* i18n_key(int i);
const char* i18n_it(int i);

#endif
