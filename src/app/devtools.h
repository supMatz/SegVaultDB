/*
SCOPO: strumenti di sviluppo attorno a SegVault (P4.24): PHP, Composer, Node.js, Git, VS Code. Per ognuno: se c'è
       e quale versione, la pagina ufficiale da cui scaricarlo e, su Linux, il comando del gestore di pacchetti
       della distribuzione (letto da /etc/os-release). Su Windows scarica PHP nella cartella php accanto a
       segvault.exe (come packaging/windows/get-php.cmd) e apre una cartella in VS Code. Niente widget: lo usa la
       scheda dei siti (pannello "Tools"), da un thread per le operazioni lente.
*/
#ifndef SV_DEVTOOLS_H
#define SV_DEVTOOLS_H

#include <stdbool.h>
#include <stddef.h>

typedef enum { DT_PHP, DT_COMPOSER, DT_NODE, DT_GIT, DT_VSCODE, DT_COUNT } DevToolId;
typedef enum { PM_NONE = -1, PM_APT, PM_DNF, PM_PACMAN, PM_ZYPPER, PM_COUNT } PkgManager;

typedef struct {
    const char* name;            // "Composer"
    const char* what;            // a cosa serve, una riga (inglese, tradotta da tr())
    const char* exe;             // comando da provare ("composer"); NULL per PHP (php-cgi cercato da fastcgi.c)
    const char* url;             // pagina ufficiale di download
    const char* url_win;         // su Windows, se diversa (NULL = url)
    const char* pkg[PM_COUNT];   // pacchetti per apt, dnf, pacman, zypper (NULL = non nei repository)
} DevTool;

const DevTool* devtools_get(int id);                 // NULL se id non è valido
const char*    devtools_url(int id);                 // la pagina giusta per questo sistema

// "PHP 8.3.6 (cgi-fcgi) ...", "v22.1.0", "git version 2.47.1" -> "8.3.6", "22.1.0", "2.47.1"; false se non c'è
bool devtools_parse_version(const char* line, char* out, size_t n);

// gestore di pacchetti dal testo di /etc/os-release (ID e ID_LIKE); PM_NONE se non è noto
PkgManager devtools_pkg_manager(const char* os_release);
PkgManager devtools_local_pkg_manager(void);         // quello di questo computer (Linux), PM_NONE altrove

// "sudo apt install composer"; false se lo strumento non è nei repository di quel gestore
bool devtools_install_cmd(int id, PkgManager pm, char* out, size_t n);

// esegue lo strumento con --version (PHP: php_cgi con -v) e ne legge la versione; false se non c'è o non risponde.
// Lento (fino a qualche secondo): da un thread
bool devtools_probe(int id, const char* php_cgi, char* ver, size_t n);

// lo strumento è nel PATH (senza eseguirlo: per i menu)
bool devtools_in_path(const char* exe);

// VS Code (code, code-oss o codium) è nel PATH
bool devtools_editor_available(void);

// apre la cartella in VS Code (code, staccato dall'app); false se non parte
bool devtools_open_in_editor(const char* folder);

// cartella dell'eseguibile di SegVault (senza barra finale)
bool devtools_exe_dir(char* out, size_t n);

// da releases.json di windows.php.net, per la versione "8.4": lo zip Non Thread Safe x64 ("php-8.4.28-nts-Win32-vs17-x64.zip";
// il compilatore cambia da una versione all'altra), il suo SHA-256 (64 cifre esadecimali minuscole) e la versione
// completa ("8.4.28"). false se la versione manca o se nome e hash non sono puliti
bool devtools_php_release(const char* json, size_t len, const char* ver, char* zip, size_t zn, char sha[65], char* full, size_t fn);

// SHA-256 di un file, in esadecimale minuscolo; false se non si legge
bool devtools_file_sha256(const char* path, char hex[65]);

// il file ha quell'hash; se no lo cancella (un download alterato non si apre) e lo dice in err
bool devtools_verify_file(const char* path, const char* sha, char* err, size_t en);

// Windows: scarica PHP Non Thread Safe x64 da windows.php.net con curl, ne controlla lo SHA-256 pubblicato in
// releases.json e lo estrae con tar (Windows 10/11). ver NULL: il più recente fra 8.5, 8.4 e 8.3 nella cartella php
// accanto all'eseguibile; ver "8.3": in php\8.3, una versione in più per il menu dei siti. Altrove false con il
// consiglio del gestore di pacchetti. Lento: da un thread
bool devtools_get_php(const char* exe_dir, const char* ver, char* err, size_t en);

// U6: dall'API delle release di GitHub (releases/latest di cloudflare/cloudflared) l'asset want
// ("cloudflared-linux-amd64"): indirizzo di download (solo github.com/cloudflare/cloudflared) e SHA-256 dal campo digest
bool devtools_cloudflared_asset(const char* json, size_t len, const char* want, char* url, size_t un, char sha[65]);

// scarica l'ultimo cloudflared per questo sistema in sv_cloudflared_local, verificato con lo SHA-256 pubblicato
// (Linux x64/arm64, Windows x64; altrove false con il consiglio). Lento: da un thread
bool devtools_get_cloudflared(char* err, size_t en);

// U9: confronto di versioni "v2.10.0" / "2.9.1" (la "v" iniziale è facoltativa): <0, 0, >0
int devtools_version_cmp(const char* a, const char* b);

// tag_name di una risposta releases/latest di GitHub, solo "v" cifre e punti; false se manca o non è pulito
bool devtools_release_tag(const char* json, size_t len, char* tag, size_t tn);

// legge l'ultima release di supMatz/SegVaultDB (tag in tag). -1 errore in err, 0 già aggiornato, 1 c'è una versione
// nuova (apply false), 2 apply: segvault e, se è accanto, segvault-server scaricati, verificati con lo SHA-256
// di GitHub e sostituiti nella cartella dell'eseguibile; valgono dal prossimo avvio. Lento: da un thread
int devtools_update(bool apply, char* tag, size_t tn, char* err, size_t en);

#endif
