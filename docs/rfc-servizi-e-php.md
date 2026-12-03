# RFC — Servizi nella GUI e PHP multi-versione

Stato: proposta, 3 dicembre 2026. Parte 2.1 (versioni di PHP per sito) già fatta nello stesso giorno.
Voci della roadmap: P4.7, P4.8, P4.10, P4.11, P4.14 di [TODO.md](../TODO.md).

## 1. Dove siamo rispetto agli altri

| | SegVault (oggi) | FlyEnv | EnvKit (beta) | Laravel Herd | LAMP / LEMP nativo |
|---|---|---|---|---|---|
| Tecnologia dell'app | C, un processo, GUI nativa | Electron + Vue | Electron, codice chiuso | app nativa, Pro a pagamento | pacchetti del sistema |
| Database | motore proprio, protocollo MySQL | MySQL / MariaDB / PostgreSQL / MongoDB | MySQL / MariaDB / PostgreSQL / MongoDB | MySQL / MariaDB / PostgreSQL (Pro) | MySQL / MariaDB |
| PHP per sito | ✅ (`.php-version`, `--site-php`, pool alla prima richiesta) | ✅ per progetto | ✅ più versioni | ✅ per sito | a mano (più php-fpm) |
| Installazione di versioni PHP | ✗ (si trovano quelle presenti) | ✅ | ✅ | ✅ | gestore pacchetti |
| Estensioni con un clic | ✗ | parziale | n/d | Xdebug automatico (Pro) | `pecl` / pacchetti |
| Cattura email | ✅ SMTP + pagina in tempo reale (SSE) + API | ✅ Mailpit | ✅ Mailpit | ✅ caselle per applicazione (Pro) | ✗ |
| Redis / Valkey | ✗ | ✅ | ✅ | ✅ (Pro) | pacchetto |
| Processi del progetto (Vite, code) | ✗ (solo proxy) | parziale | n/d | n/d | systemd / supervisor |
| HTTPS locale fidato | ✅ CA locale con vincoli di nome | ✅ | ✅ `.test` | ✅ | a mano |
| Piattaforme | Linux, Windows | Windows, macOS, Linux | Windows, macOS | macOS, Windows | tutte |

Fonti: README di FlyEnv (github.com/xpf0000/FlyEnv), articolo di Laravel News su EnvKit, documentazione di Herd
(herd.laravel.com). Celle "n/d": non documentato nelle pagine lette.

**Il nostro vantaggio vero** è il peso: un processo da pochi MB che fa web, PHP, database, posta e HTTPS, contro
app Electron (centinaia di MB solo per la GUI) che orchestrano demoni separati. Le misure riproducibili sono in
`bench/footprint.py` (avvio, memoria, disco) e `bench/wire.sh` (prestazioni del database contro MariaDB).
**Dove siamo sotto:** installazione di runtime ed estensioni, Redis, processi del progetto, macOS.

## 2. PHP multi-versione

### 2.1 Fatto: una versione per sito

- Versioni trovate da sole: le sottocartelle di `php/` accanto all'eseguibile (`php/8.3/`,
  `php/php-8.2.27-nts-Win32-vs16-x64/`) e, su Linux, i `php-cgi8.3` / `php-cgi83` / `php83-cgi` del `PATH`; a mano
  con `--php-version 8.3=/percorso/php-cgi`.
- Scelta per sito: `--site-php NOME=8.3`, altrimenti il file `.php-version` (o la riga `php 8.3` di `.tool-versions`,
  come asdf) nella cartella del sito o in quella sopra `public/` (Laravel, Symfony), altrimenti la predefinita.
- Un pool di processi per versione, avviato dalla prima richiesta che lo chiede (circa 20 ms), con le stesse
  impostazioni della predefinita (estensioni presenti, limiti degli upload, `mail()` verso la cattura, socket MySQL);
  fermato e riavviato insieme a PHP. Una versione chiesta e non installata usa la predefinita e lo scrive nel log
  una volta; una versione che non parte dà 502 col motivo, senza toccare gli altri siti.

### 2.2 Da fare: configurazioni per sito come chiave del pool

Il pool oggi è scelto dalla versione. Si generalizza a una **chiave di configurazione**:
`(versione, insieme di estensioni, impostazioni ini)`. Ogni combinazione diversa ha il suo pool, avviato alla prima
richiesta e fermato dopo N minuti senza richieste (i siti fermi non tengono processi).

Manifest dichiarativo facoltativo nella cartella del progetto, `segvault.json` (o la sezione `extra.segvault` di
`composer.json`, per non aggiungere file):

```json
{ "php": "8.3", "extensions": ["xdebug", "redis", "imagick"], "ini": { "memory_limit": "512M" },
  "procs": { "vite": "npm run dev", "queue": "php artisan queue:work" } }
```

- `php.ini` per versione generato in `DATA/php/<versione>/php.ini` (mai nella cartella di PHP, che può essere di
  sistema); le impostazioni del sito passano con `-d`, quindi due siti sulla stessa versione con ini diversi non
  si disturbano.
- **Xdebug senza costo**: per ogni sito con Xdebug disponibile, un secondo pool con `zend_extension=xdebug` e
  `xdebug.start_with_request=trigger` che riceve **solo** le richieste con il cookie / parametro `XDEBUG_SESSION` o
  `XDEBUG_TRIGGER`: le altre restano sul pool veloce. È quello che Herd vende nella versione Pro; qui è una regola di
  instradamento in `php_acquire`.
- Rifiutato: un `php.ini` globale modificato a mano (rompe i progetti paralleli), un processo per sito sempre acceso
  (memoria).

### 2.3 Da fare: installazione di runtime ed estensioni

- Runtime: Windows da windows.php.net (zip NTS x64, SHA-256 di `releases.json` verificato prima di estrarre);
  Linux dai pacchetti della distribuzione (si indica il comando: `apt install php8.3-cgi`) o da build statiche
  verificate; macOS da build statiche. Mai un file non verificato.
- Estensioni: Windows dalle DLL di PECL (versione PHP / NTS / x64 corrispondenti, hash verificato); Linux e macOS
  con PIE (PHP Installer for Extensions) quando c'è, altrimenti il pacchetto della distribuzione.
- GUI: una tabella versioni × estensioni con interruttori; ogni interruttore riavvia solo i pool di quella chiave.

## 3. Servizi nella GUI

### 3.1 Architettura: moduli di servizio

Oggi i servizi (PHP, MySQL, posta, HTTPS) sono casi di uno `switch` in `server.c`. Si introduce un'interfaccia comune:

```c
typedef struct SvModule {
    const char* id;                                  // "mail", "redis", "procs", ...
    bool (*start)(SvServer*, char* err, size_t n);   // apre socket / thread solo qui
    void (*stop)(SvServer*);
    void (*status)(SvServer*, JsonBuf* out);         // stato, porte, contatori per la scheda della GUI
    SvLogRing* log;                                  // ultime righe, lette dal visualizzatore dei log
} SvModule;
```

Regole per non appesantire il motore: un modulo spento non ha thread, socket né memoria allocata; si accende alla
prima richiesta o dall'interruttore. La GUI disegna una scheda generica dallo `status` di ogni modulo e costruisce
il pannello di dettaglio solo quando lo si apre. Niente plugin caricati da file (firma, ABI, sicurezza): moduli
compilati dentro, accesi o spenti.

### 3.2 Posta (P4.14) — portarla oltre Mailpit

C'è già: SMTP che tiene i messaggi, pagina web aggiornata in tempo reale (`/.segvault/mail/api/events`, SSE),
schede HTML / testo / sorgente, conservazione per numero (2 000), API JSON per i test. Manca:

1. **Pannello nella GUI**: oggi la posta si legge nel browser; il pannello nativo legge `MailStore` nello stesso
   processo (nessun HTTP) e si aggiorna con lo stesso contatore dell'SSE (`mail_seq`).
2. **Caselle per sito** (Herd Pro): il `sendmail_path` di ogni pool aggiunge `--site NOME`, il messaggio prende
   un'intestazione `X-SegVault-Site`; filtro per sito nella pagina, nella GUI e nell'API.
3. **Inoltro a un SMTP vero** di un messaggio scelto (per provarlo su un client reale), con credenziali salvate
   nel portachiavi del sistema.
4. Controlli: HTML (tag non chiusi, immagini senza `alt`), link rotti, dimensione, intestazioni `List-Unsubscribe`.

Conservazione anche per dimensione totale, oltre che per numero.

### 3.3 Redis compatibile (P4.11)

Un modulo RESP2 nel processo su 127.0.0.1:6379: stringhe con scadenza, hash, liste con `BLPOP`, insiemi, insiemi
ordinati di base, `MULTI` / `EXEC`, pub/sub, `INFO`, `SELECT`; memoria con un tetto e fotografia alla chiusura.
Bastano per la cache, le sessioni e le code di Laravel e per gli object cache di WordPress. Rifiutato: includere i
binari di Redis / Valkey (nessuna build ufficiale per Windows, licenze cambiate).

### 3.4 Processi del progetto (P4.10)

`procs` del manifest (o della GUI): comando, cartella, variabili, porta attesa, riavvio con attesa crescente; i
figli si fermano con il sito (Job Object su Windows, gruppi di processi su POSIX); l'uscita va nel log del sito.
Il reverse proxy già esistente punta da solo alla porta del processo.

### 3.5 Log in tempo reale, certificati, database

- Log: un anello di righe per servizio e per sito, letto dalla GUI e da `/.segvault/logs` (SSE), con filtro.
- Certificati: la CA locale c'è; pannello con l'elenco dei certificati emessi, scadenza, rigenera, "fidati".
- Database: l'editor nativo c'è già; si aggiunge il collegamento "apri il database di questo sito" dal
  manifest / `.env`.

## 4. Ordine proposto

1. Chiave di configurazione del pool + manifest `segvault.json` + Xdebug instradato (2.2).
2. Posta: pannello nativo e caselle per sito (3.2, punti 1-2): piccolo, alto valore.
3. Modulo Redis (3.3).
4. Processi del progetto (3.4), poi l'interfaccia dei moduli (3.1) applicata a tutti i servizi.
5. Installazione verificata di runtime ed estensioni (2.3).

Ogni passo ha un test automatico prima di essere fatto: un finto php-cgi che riporta le sue opzioni (`tests/test_php.c`
lo fa già per le versioni), un client RESP minimo per Redis, un finto dev server per i processi.
