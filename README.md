# 🗄️ SegVault - DBMS relazionale in C puro

> Un **ambiente di sviluppo locale completo** e un DBMS relazionale scritti a mano in C, senza
> dipendenze: server web con PHP, siti `progetto.localhost`, HTTPS + HTTP/2, reverse proxy per
> Vite / Next.js / Django, cattura delle email, protocollo MySQL con transazioni concorrenti e MVCC,
> editor SQL e strumenti visuali, in un pacchetto da **3 MB** per **Windows** e **Linux**.
> L'alternativa a XAMPP, UniServerZ e Laragon, più veloce e senza niente da installare.

---

> 🇬🇧 English: [README.en.md](README.en.md) · formats and limits: [docs/FORMATS.md](docs/FORMATS.md) ·
> security model: [SECURITY.md](SECURITY.md) · reliability: [docs/reliability.md](docs/reliability.md) · changes: [CHANGELOG.md](CHANGELOG.md)

## 📋 Indice

- [Panoramica](#panoramica)
- [Download](#download)
- [Avvio rapido](#avvio-rapido)
- [Ambiente di sviluppo locale (meglio di XAMPP e Laragon)](#ambiente-di-sviluppo-locale-meglio-di-xampp-e-laragon)
- [Per i corsi di Basi di Dati 1 e 2](#per-i-corsi-di-basi-di-dati-1-e-2)
- [L'app desktop](#lapp-desktop)
  - [Scelta iniziale: editor o server](#scelta-iniziale-editor-o-server)
  - [Editor SQL](#editor-sql)
  - [Explorer, risultati, import ed export](#explorer-risultati-import-ed-export)
  - [Menu e impostazioni](#menu-e-impostazioni)
  - [Pannello del server API](#pannello-del-server-api)
  - [Temi](#temi)
- [SQL supportato](#sql-supportato)
- [API: usare SegVault da siti web e app desktop](#api-usare-segvault-da-siti-web-e-app-desktop)
  - [Siti in tempo reale](#siti-in-tempo-reale)
  - [Container: Docker, Podman, Kubernetes](#container-docker-podman-kubernetes)
- [Architettura](#architettura)
- [Affidabilità e test](#affidabilità-e-test)
- [Prestazioni](#prestazioni)
- [Struttura dei sorgenti](#struttura-dei-sorgenti)
- [Compilazione](#compilazione)
- [Documentazione e riferimenti](#documentazione-e-riferimenti)
- [Roadmap](#roadmap)
- [Licenza](#licenza)

---

## Panoramica

**SegVault** è un ambiente di sviluppo locale completo per sviluppatori full-stack e backend, con il
suo DBMS relazionale, scritto interamente in C: nessuna libreria esterna, nessun framework, un solo
eseguibile. Fa quello che fanno XAMPP, UniServerZ e Laragon (server web, PHP, database compatibile
MySQL, gestione del database) e in più siti per cartella su `*.localhost`, HTTPS con HTTP/2,
reverse proxy per i dev server JavaScript e Python, cattura delle email, `.htaccess`, CGI, servizi
avviabili uno per uno e un database con transazioni concorrenti e letture MVCC. Resta anche un
laboratorio per i corsi di **Basi di Dati 1 e 2** (piani di esecuzione, indici, buffer pool, log,
transazioni, trigger).

| Caratteristica | Dettagli |
|---|---|
| **Linguaggio** | C11, zero dipendenze per il motore e per il server |
| **Versione** | 2.1.1 |
| **Server di sviluppo** | Web + **PHP** (FastCGI, senza configurazione), un sito per cartella su `NOME.localhost`, **HTTPS + HTTP/2** con una CA locale, **reverse proxy** con WebSocket (Vite, Next.js, Django, Rails), `.htaccess` (`mod_rewrite`), **CGI** (Perl, Python, Ruby), **cattura delle email** (SMTP + pagina web + API), cruscotto, servizi accesi e spenti uno per uno, icona nell'area di notifica, servizio all'avvio |
| **App desktop** | Win32 / GDI (Windows) · Xlib/X11 + Xft (Linux); all'avvio si sceglie **editor SQL** o **server API** |
| **Server API** | `segvault-server` (o il pannello dell'app): HTTP/JSON, parametri `?` contro la SQL injection, sessioni con transazioni su più richieste, utenti e permessi (`GRANT`), token, CORS, limite di tempo, registro e monitor delle richieste, audit, backup pianificati; anche il **protocollo di rete MySQL** (PHP, Python, Java senza modifiche) |
| **Client** | TypeScript/JavaScript e Python pronti in [`clients/`](clients/); esempi per C# e Java; `libsegvault.a` per incorporare il motore in C/C++; motore **in-process** per Python, Node e .NET in [`bindings/`](bindings/); estensione **VS Code** in [`editors/vscode/`](editors/vscode/) |
| **SQL** | Lexer e parser a discesa ricorsiva scritti a mano; subquery anche correlate, `UNION` / `INTERSECT` / `EXCEPT`, `WITH [RECURSIVE]`, funzioni finestra con frame, `FULL` / `NATURAL` / `USING` join, `CASE`, viste, vincoli, trigger, `ALTER TABLE ... COLUMN` |
| **Vincoli** | `PRIMARY KEY` (anche composta), `UNIQUE`, `NOT NULL`, `CHECK`, `FOREIGN KEY` con `ON DELETE` / `ON UPDATE` `CASCADE`, `SET NULL`, `SET DEFAULT`, `RESTRICT` |
| **Storage** | Heap file a pagine da 4 KB con slot directory e free-space map; indici in memoria (anche su più colonne): tabella hash per le uguaglianze, chiavi ordinate per gli intervalli |
| **Buffer pool** | 1/8 della RAM (4-512 MB, `--cache-size` / `SET GLOBAL cache_size`), tabella hash per la ricerca, sostituzione **CLOCK**; statistiche con `SHOW STATUS` |
| **Ottimizzatore** | Pushdown delle selezioni, hash join (anche per `FROM a, b WHERE a.x = b.y`), accesso con indice per uguaglianza o per intervallo (scelto solo se conviene: un valore che copre più di un quarto della tabella si legge con una scansione), ordine dei join interni scelto per costo, subquery decorrelate per chiave; statistiche delle colonne con `ANALYZE TABLE` (valori distinti, NULL, istogramma); `EXPLAIN` con le stime, `EXPLAIN ANALYZE` con le righe reali, `EXPLAIN FORMAT=JSON` |
| **Transazioni** | Write-Ahead Log con undo/redo, `BEGIN` (o `START TRANSACTION`) / `COMMIT` / `ROLLBACK`, `SAVEPOINT` (`ROLLBACK TO [SAVEPOINT]`), commit implicito prima di un DDL o di un nuovo `BEGIN` come in MySQL (le tabelle `TEMPORARY` no), recovery dopo un crash (anche con più transazioni aperte), `CHECKPOINT` (anche automatico) |
| **Concorrenza** | Più transazioni aperte insieme (sessioni HTTP, connessioni MySQL, editor): **lock per riga** per le scritture per chiave primaria, anche di più colonne (`UPDATE` / `DELETE … WHERE id = …`, `INSERT … VALUES`, anche nelle tabelle figlie di chiavi esterne, `SELECT … FOR UPDATE` per chiave, `NOWAIT`, `SKIP LOCKED` per le code di job: i worker non si aspettano; anche su tabelle con altri indici `UNIQUE`: chi reinserisce un valore tolto o inserito da una transazione aperta aspetta il suo esito), lock di tabella a due fasi per il resto; una DDL (`CREATE` / `ALTER` / `DROP` / `TRUNCATE` di tabelle, indici, viste, trigger) aspetta solo le transazioni che hanno usato le sue tabelle (metadata lock come MySQL); deadlock riconosciuti (errore MySQL 1213), timeout (1205); le letture non aspettano le transazioni aperte (MVCC: versione confermata, anche con gli indici) e le `SELECT` di connessioni diverse girano in parallelo; una scrittura lunga lascia passare le letture e una lettura lunga lascia passare le scritture, anche con join, subquery, viste e `UNION` (ognuna vede la versione del suo inizio); le `SELECT` dentro una transazione girano in parallelo con le proprie modifiche visibili; `REPEATABLE READ` come InnoDB (fotografia della transazione, chi scrive non aspetta); **group commit** (un fsync per tutti i COMMIT arrivati insieme) |
| **Basi di dati attive** | Trigger `BEFORE` / `AFTER`, `FOR EACH ROW` / `FOR EACH STATEMENT`, `NEW` / `OLD`, `WHEN`, `SET NEW.col`, `SIGNAL`, `IF`; stored procedure (`CREATE PROCEDURE`, `CALL`); eventi pianificati (`CREATE EVENT ... ON SCHEDULE EVERY 1 DAY`) |
| **Testi e righe grandi** | Testi fino a 16 MB, righe fino a 64 MB: una riga oltre 2 KB va in pagine di overflow (anche dopo `ROLLBACK`, riavvio e crash) |
| **Strumenti visuali** | Designer dello schema ER (notazione di Chen) / UML a trascinamento, export PNG; modulo della struttura con SQL live; modifica dei dati nella griglia; ricerca in tutto il database; panoramica; utenti e permessi; monitor del server |
| **Piattaforme** | Linux nativo; Windows con `make windows` da Linux (MinGW-w64): `segvault.exe` e `segvault-server.exe` statici |

---

## Download

**Pacchetto completo** (eseguibili, script di avvio, sito d'esempio, README; su Windows `get-php.cmd`
scarica PHP): `SegVault-2.1.1-windows-x86_64.zip` e `SegVault-2.1.1-linux-x86_64.tar.gz` nelle
[release](https://github.com/supMatz/SegVaultDB/releases). Oppure **un solo file**, senza
installazione (i font sono dentro l'eseguibile):

| Sistema | App desktop (editor SQL + server) | Solo server |
|---|---|---|
| Windows 10 / 11 | [segvault.exe](https://github.com/supMatz/SegVaultDB/releases/latest/download/segvault.exe) | [segvault-server.exe](https://github.com/supMatz/SegVaultDB/releases/latest/download/segvault-server.exe) |
| Linux x86-64 | [segvault](https://github.com/supMatz/SegVaultDB/releases/latest/download/segvault) | [segvault-server](https://github.com/supMatz/SegVaultDB/releases/latest/download/segvault-server) |

I link puntano all'ultima [release](https://github.com/supMatz/SegVaultDB/releases), che allega anche
`SHA256SUMS` (`sha256sum -c SHA256SUMS` verifica i file scaricati); requisiti e dettagli in
[`bin/README.md`](bin/README.md). Il repository non contiene eseguibili. Per compilare dai sorgenti: sotto.

**Aggiornare:** all'avvio l'app controlla l'ultima release e, se ce n'è una nuova, lo dice nella barra di stato;
*Aiuto > Aggiorna SegVault* scarica `segvault` e `segvault-server` (se è nella stessa cartella), verifica lo SHA-256
e li sostituisce: basta riavviare. `SEGVAULT_NO_UPDATE_CHECK=1` spegne il controllo all'avvio.

## Avvio rapido

```bash
make                        # ./segvault (app desktop) e ./segvault-server
./segvault                  # chiede: editor SQL o server API (dati in ./data)
./segvault --editor dati/   # direttamente l'editor, con i dati nella cartella dati/
./segvault --server         # direttamente il server API (http://127.0.0.1:8484/api/v1)
./segvault-server           # il server senza finestra (servizi, container)
```

Su Windows: `segvault.exe` e `segvault-server.exe` (i font sono inclusi; `make dist` prepara in `dist/`
gli eseguibili e i pacchetti da allegare alla release). La cartella dati viene creata se manca e contiene:

| File | Contenuto |
|---|---|
| `segvault.db` | Pagine delle tabelle |
| `segvault.cat` | Catalogo: database, tabelle, colonne, vincoli, indici, viste, trigger |
| `segvault.wal` | Write-Ahead Log (svuotato a ogni checkpoint) |
| `settings.ini` | Impostazioni dell'app |
| `session.sql`, `session.ini` | Script aperto nell'editor, cursore, file, zoom, tema |
| `history.sql` | Cronologia degli statement eseguiti |
| `server.token` | Token del server API (creato quando serve) |
| `server.ini` | Cartella del sito servito dal pannello del server, `php_cgi=`, siti con nome `site.NOME=DEST` |
| `certs/` | Autorità di certificazione locale (`ca.crt`, `ca.key`) e chiave dei siti per HTTPS |
| `mail/` | Email catturate (`.eml`) |

Una cartella dati è usata da un solo processo alla volta: una seconda istanza sulla stessa cartella
viene rifiutata, perché la corromperebbe.

---

## Ambiente di sviluppo locale (meglio di XAMPP e Laragon)

Un solo programma da 3 MB al posto di Apache + PHP + MySQL + phpMyAdmin + Mailpit + mkcert:

```bash
segvault-server --static www --php auto --mysql-port 3306 --mail-port 1025 --https-port 8443 data
#   admin: http://segvault.localhost:8484/.segvault/login?code=...   cruscotto (link monouso stampato all'avvio)
#   www/blog          ->  http://blog.localhost:8484  e  https://blog.localhost:8443  (HTTP/2)
#   www/shop (Laravel)->  http://shop.localhost:8484  (radice: shop/public)
#   127.0.0.1:3306        protocollo MySQL (PHP, Node, Python, Java, client mysql), anche con TLS
#   127.0.0.1:1025        posta catturata: http://segvault.localhost:8484/.segvault/mail/
segvault-server --trust-ca data                                # una volta: HTTPS senza avvisi nei browser
segvault-server --site app=5173 --static www data              # http://app.localhost:8484 -> Vite / Next.js
```

Nell'app desktop gli stessi servizi si accendono dal pannello del server; l'editor SQL resta usabile
mentre il server gira.

| | **SegVault** | XAMPP | UniServerZ | Laragon |
|---|---|---|---|---|
| Dimensione | **3 MB** (PHP a parte) | ~150 MB | ~100 MB | ~150 MB |
| Installazione | nessuna (un eseguibile) | installer | zip | installer |
| Sistemi | Windows, Linux | Windows, Linux, macOS | Windows | Windows |
| Siti per cartella su `*.localhost` (senza file hosts) | ✅ | ❌ | ❌ | ✅ (`.test`, modifica hosts) |
| HTTPS con certificati fidati per ogni sito | ✅ CA locale, `--trust-ca` | ⚠️ autofirmato | ⚠️ | ✅ |
| HTTP/2 | ✅ | ❌ | ❌ | ⚠️ |
| Reverse proxy per Vite / Next.js / Django (WebSocket) | ✅ `--site app=5173` | ❌ manuale | ❌ | ⚠️ |
| Cattura delle email con pagina e API per i test E2E | ✅ integrata | ❌ | ❌ | ✅ (Mailpit) |
| `.htaccess` / `mod_rewrite` | ✅ | ✅ | ✅ | ✅ |
| PHP pronto senza configurare `php.ini` | ✅ | ✅ | ✅ | ✅ |
| CGI (Perl, Python, Ruby) | ✅ | ✅ | ✅ | ✅ |
| Database compatibile MySQL (WordPress, Laravel) | ✅ | ✅ MariaDB | ✅ | ✅ |
| Letture che non aspettano le scritture (MVCC) | ✅ | ✅ | ✅ | ✅ |
| Editor SQL, designer dello schema, grafici integrati | ✅ nativi | phpMyAdmin (web) | phpMyAdmin | HeidiSQL |
| Registro delle query dell'app e monitor in tempo reale | ✅ | ❌ | ❌ | ❌ |
| Porta occupata: chi la usa | ✅ `mysqld (pid 812)`, tutte insieme, e *Use port 3307 instead* con un clic | ✅ | ✅ | ⚠️ |
| Servizi accesi e spenti uno per uno, icona di notifica, avvio con il computer | ✅ | ✅ | ✅ | ✅ |

**Per tutto il ciclo di vita del software:**

- **Sviluppo** — PHP (WordPress, Laravel, Symfony, CodeIgniter, Drupal girano senza modifiche), dev
  server di Node / Python / Ruby / Go dietro `NOME.localhost` con la ricarica a caldo, HTTPS come in
  produzione (cookie `Secure`, service worker, OAuth), `.htaccess`, CGI.
- **Database** — protocollo MySQL (anche TLS), transazioni concorrenti con MVCC, editor SQL con
  autocompletamento, `EXPLAIN ANALYZE`, designer ER, import dei dump di phpMyAdmin / `mysqldump`,
  export CSV / XLSX / PDF / SQL.
- **Debug** — registro in tempo reale di ogni richiesta e di ogni query mandata dall'app (con il
  servizio: web, PHP, API, MySQL, posta), avvisi di PHP, monitor con tempi e percentili.
- **Test** — email catturate interrogabili via API (`/.segvault/mail/api/messages?to=...`), API HTTP
  del database per preparare e verificare i dati, backup e ripristino in un comando.
- **Rilascio** — `BACKUP TO`, backup pianificati, dump compatibile MySQL, server headless installabile
  come servizio (`segvault-server --install-service`).

### Guida pratica

**Primo avvio.** Windows (pacchetto zip): `get-php.cmd` una volta (scarica PHP nella cartella `php/`),
poi `segvault.exe` o `start-server.cmd`; il sito d'esempio è `http://hello.localhost:8484`. Linux:
`./start-server.sh` (serve `php-cgi` del sistema) o `./segvault`. Nell'app i servizi si accendono dal
pannello del server; l'editor SQL resta usabile mentre il server gira.

**Siti.** Ogni cartella di `www` è un sito: `www/blog` → `http://blog.localhost:8484` (anche
`blog.test` e `api.blog.localhost`); per Laravel e Symfony la radice è `public/` da sola. Una
cartella altrove: `--site docs=/percorso`. L'elenco dei siti è su `/.segvault/`.

**PHP.** Senza `php.ini` le estensioni presenti si attivano da sole (mysqli, pdo_mysql, openssl,
mbstring, curl, gd, intl, zip, opcache); *Edit php.ini* nel pannello lo crea e lo apre. I `.htaccess`
valgono come in Apache, quindi i progetti presi da XAMPP o da un hosting girano senza modifiche.

| App | Database |
|---|---|
| WordPress | copia WordPress in `www/wp`, apri `http://wp.localhost:8484`: host `127.0.0.1`, utente `root`, password vuota (o il token, con `-t`) |
| Laravel | `.env`: `DB_CONNECTION=mysql`, `DB_HOST=127.0.0.1`, `DB_PORT=3306`, `DB_USERNAME=root` |
| Symfony / Doctrine | `DATABASE_URL="mysql://root:@127.0.0.1:3306/app?serverVersion=8.0"` |
| Node, Python, Java | qualsiasi driver MySQL (mysql2, PyMySQL, mysql-connector, JDBC) su `127.0.0.1:3306` |

**Dev server JavaScript e Python.** Avvialo come sempre (`npm run dev`, `python manage.py runserver`)
e mettilo dietro un nome: `segvault-server --site app=5173 data` → `http://app.localhost:8484`, con la
ricarica a caldo (WebSocket). Nell'app: `site.app=http://127.0.0.1:5173` in `DATA/server.ini`. Script
Perl, Python e Ruby classici (`.cgi`, `.pl`, `.py`, `.rb`): `--cgi`.

**HTTPS.** Ogni sito risponde anche su `https://NOME.localhost:8443` (HTTP/2). Una volta sola:
`segvault-server --trust-ca data` (o *Trust certificate* nel pannello) e i browser non mostrano più
avvisi. Serve per cookie `Secure`, service worker, OAuth, webcam e microfono. Dalla 1.4.3 la CA locale può
firmare solo `localhost`, `*.localhost`, `*.test`, `127.0.0.0/8` e `::1` (name constraints): anche chi ne
copiasse la chiave non otterrebbe un certificato valido per un sito vero. Una CA creata prima si sostituisce con
`segvault-server --renew-ca data` seguito da `--trust-ca` (la vecchia resta come `ca.crt.old`).

**Posta.** Nessuna email esce dal computer; si leggono su `http://segvault.localhost:8484/.segvault/mail/` (pagine di amministrazione su un'origine tutta loro, con accesso: vedi `docs/API.md`).

| App | Configurazione |
|---|---|
| PHP `mail()`, WordPress | niente: ci arriva da sola |
| Laravel | `MAIL_MAILER=smtp`, `MAIL_HOST=127.0.0.1`, `MAIL_PORT=1025` |
| Symfony | `MAILER_DSN=smtp://127.0.0.1:1025` |
| Nodemailer, Django | host `127.0.0.1`, porta `1025`, senza TLS |

**Redis.** `--redis-port 6379` accende un Redis compatibile dentro SegVault, solo su `127.0.0.1` (accetta qualsiasi
password, quindi non va mai sulla rete): cache e sessioni di Laravel e Symfony (`REDIS_HOST=127.0.0.1`), object cache di
WordPress (Redis Object Cache, phpredis o Predis). Stringhe con scadenza, hash, liste (anche `BLPOP`), insiemi, insiemi
ordinati, 16 database, `MULTI` / `EXEC` / `WATCH`, `SCAN`, pub/sub. I dati stanno in memoria (al più 256 MB,
`--redis-max-mb`; oltre, le scritture sono rifiutate come in Redis con `noeviction`) e si perdono alla chiusura, come
una cache. Niente script Lua (`EVAL`): per le code di Laravel resta `QUEUE_CONNECTION=database`, che con
`FOR UPDATE SKIP LOCKED` lascia lavorare più worker insieme (ognuno prende il primo job che nessun altro tiene).

Nei test automatici (Playwright, Cypress, PHPUnit): `GET /.segvault/mail/api/messages/latest` o
`GET /.segvault/mail/api/messages?to=utente@test.com` per leggere il link di conferma o di reset.
I messaggi tenuti sono al massimo 2 000 e 512 MB (`--mail-max-mb N`): oltre, si cancellano i più vecchi.

Per provare un messaggio su una casella vera (come appare in Gmail o Outlook), *release* nella pagina lo manda
attraverso un server SMTP vero dato con `--mail-relay smtp://utente:password@smtp.esempio.it:587` (STARTTLS
obbligatorio: senza, la password non parte), `smtps://...:465` o `smtp+plain://127.0.0.1:25` (senza TLS, solo
in locale con una password); meglio lasciare la password fuori dall'indirizzo e metterla nella variabile
`SEGVAULT_MAIL_RELAY_PASSWORD`, perché gli altri utenti del computer vedono la riga di comando; il certificato del server viene verificato con le CA del sistema (`--mail-relay-ca
FILE` per usare solo quelle di un file). Dall'API: `POST /.segvault/mail/api/messages/ID/release?to=a@x.it,b@y.it`
(senza `to`: i destinatari originali); il mittente della busta resta quello del messaggio, le intestazioni
aggiunte da SegVault no.

**Debug.** Il registro del pannello mostra ogni richiesta e da quale servizio arriva, con i filtri
*Web / PHP / API / MySQL / Mail*: con *MySQL* si vedono una per riga le query che l'app manda al
database. Gli avvisi di PHP stanno accanto alla loro richiesta; il *Monitor* ha tempi, errori e stato
del motore. Una porta occupata viene segnalata con il programma che la usa (es. `mysqld (pid 812)`);
le porte si cambiano in *Settings › Server*.

**Sempre acceso.** Con il server acceso, chiudere la finestra lascia SegVault nell'area di notifica;
*Start with the computer* lo avvia all'accesso. Solo server: `segvault-server --install-service`
seguito dalle opzioni abituali (`--uninstall-service` lo toglie), senza diritti di amministratore.

**Limiti.** Lock di riga solo per chiave primaria di una colonna: per il resto le scritture di due transazioni
sulla *stessa tabella* si mettono in fila (le letture non aspettano mai). Le versioni di PHP si usano se sono già
installate (nessun download dal pannello). Nessuna versione nativa per macOS.

Tutti i dettagli: [docs/API.md](docs/API.md) (siti, proxy, `.htaccess`, HTTPS, posta, servizi).

---

## Per i corsi di Basi di Dati 1 e 2

La cartella [`examples/`](examples/) contiene script pronti da aprire nell'editor (`Ctrl+O`): ogni istruzione è commentata con la domanda a cui risponde. `make test` li esegue tutti, quindi funzionano sempre con la versione corrente.

| Script | Argomenti |
|---|---|
| [`01_universita.sql`](examples/01_universita.sql) | Schema relazionale con chiavi primarie (anche composte), chiavi esterne con azioni referenziali, `UNIQUE`, `CHECK`, `DEFAULT` — il database usato dagli esercizi |
| [`02_query_bd1.sql`](examples/02_query_bd1.sql) | 36 esercizi: selezione e proiezione, join impliciti ed espliciti, outer join (anche `FULL`), self join, `USING`, aggregati con `GROUP BY` / `HAVING`, `IN` / `EXISTS` / `ANY` / `ALL`, subquery correlate, **divisione relazionale** (doppio `NOT EXISTS` e conteggio), `UNION` / `INTERSECT` / `EXCEPT`, viste, `WITH`, tabelle derivate, `CASE`, **chiusura transitiva** con `WITH RECURSIVE` (propedeuticità), classifiche, somme cumulative e medie mobili con le **funzioni finestra** |
| [`03_vincoli.sql`](examples/03_vincoli.sql) | Ogni vincolo violato apposta (le istruzioni marcate *errore atteso*), `CASCADE`, `SET NULL`, `ON UPDATE CASCADE`, `ALTER TABLE ADD/DROP CONSTRAINT`, `ADD / RENAME / DROP COLUMN`, `SHOW CREATE TABLE` |
| [`04_bd2_ottimizzazione.sql`](examples/04_bd2_ottimizzazione.sql) | Generazione di 10.000 righe con un prodotto cartesiano, scansione sequenziale contro accesso con indice (per chiave e per intervallo), `CREATE INDEX`, selettività e stime, pushdown e hash join, subquery correlate, `ORDER BY` + `LIMIT`, buffer pool e checkpoint |
| [`05_bd2_transazioni_trigger.sql`](examples/05_bd2_transazioni_trigger.sql) | Atomicità con `COMMIT` / `ROLLBACK`, `SAVEPOINT`, log WAL; trigger evento-condizione-azione, trigger a cascata, rifiuto con `SIGNAL`, trigger per riga e per istruzione |
| [`06_negozio.sql`](examples/06_negozio.sql) | Un negozio online (categorie, prodotti, clienti, ordini e righe d'ordine) con `CHECK`, `ON DELETE CASCADE` e query di riepilogo; si apre anche da **Aiuto → Database di esempio** |
| [`07_noleggio.sql`](examples/07_noleggio.sql) | Un noleggio di film ispirato a Sakila ma con dati inventati (film, attori, copie, noleggi, pagamenti); anche da **Aiuto → Database di esempio** |
| [`web/index.html`](examples/web/index.html) | Una web app (registro spese) che salva e legge i dati tramite il server API: `./segvault-server --static examples/web` |

**Basi di Dati 1** — modello relazionale e SQL: tutto il linguaggio di interrogazione dei corsi (compresi gli operatori insiemistici e le interrogazioni annidate con la logica a tre valori di SQL: `NOT IN` con un `NULL` non è mai vero, `ALL` su un insieme vuoto è vero), viste, vincoli di integrità di dominio, di tupla, di chiave e referenziali, con controllo prima di ogni scrittura: uno statement che viola un vincolo non modifica nulla.

**Basi di Dati 2** — come funziona un DBMS:
- `EXPLAIN` mostra il piano: scansione sequenziale o accesso con indice, filtri anticipati, hash join o nested loop, aggregazione, ordinamento, con le **stime delle righe**: dalle statistiche di `ANALYZE TABLE` (valori distinti, frazione di NULL, istogramma equi-depth a 16 fasce, salvate in `segvault.stats`), e senza statistiche con le selettività di default di System R (1/10 per `=`, 1/3 per un intervallo). Un join solo interno fra 3 o più tabelle si esegue nell'ordine che costa meno (prima la tabella più selettiva), comunque sia scritto; `SELECT *` mantiene le colonne nell'ordine scritto. `EXPLAIN FORMAT=JSON` restituisce lo stesso piano in una riga JSON. `EXPLAIN ANALYZE` esegue la query e affianca le righe reali di ogni passo, il numero di esecuzioni delle subquery correlate e i tempi.
- `SHOW STATUS` riporta richieste al buffer pool, hit, miss, hit ratio, sostituzioni (CLOCK), pagine scritte, dimensione del log e checkpoint; `SHOW INDEXES FROM t` gli indici e se sono già stati costruiti.
- Transazioni con WAL: ogni modifica viene scritta nel log prima delle pagine; `ROLLBACK` usa le immagini precedenti (undo), dopo un crash le transazioni completate vengono rifatte (redo) e quelle aperte annullate. `CHECKPOINT` scrive le pagine e svuota il log.
- Trigger con la semantica dei DBMS reali: i `BEFORE` vedono e possono cambiare la riga prima dei controlli dei vincoli, gli `AFTER` possono attivare altri trigger; se un trigger fallisce lo statement viene annullato per intero.

---

## L'app desktop

### Scelta iniziale: editor o server

All'avvio SegVault chiede come usarlo:

```
┌───────────────────────────────┐  ┌───────────────────────────────┐
│ ▤  SQL editor             [1] │  │ ▥  API server             [2] │
│ Write and run queries,        │  │ PHP sites, MySQL databases,   │
│ explore the schema, ...       │  │ mail and the HTTP/JSON API... │
└───────────────────────────────┘  └───────────────────────────────┘
 [ ] Remember my choice (change it in Settings › Server)
```

`1` / `2` (o frecce e `Enter`) scelgono; *Remember my choice* salva la scelta in Settings › Server ›
*At startup open*. Da riga di comando `--editor` e `--server` saltano la domanda. Il selettore
*● Server | Database* a destra nella barra dei menu, uguale nelle due schermate, passa dall'una
all'altra; il pallino è verde quando il server è acceso, che resta acceso anche nell'editor.

### Editor SQL

```
┌──────────────────────────────────────────────────────────────────────┐
│ File  Edit  View  Query  Import  Export  Settings  Help   untitled.sql│
├──────────────────────────────────────────────────────────────────────┤
│ ◆ SegVault v2.1.1 [▶ Run F5] [Run statement] │ [Commit] [Rollback] │ [Format]   ● Sky  ▤ db │
├────────────┬─────────────────────────────────────────────────────────┤
│ EXPLORER ⟳ │  editor SQL (numeri di riga, highlighting, completamento)│
│  ▸ uni     │                                                         │
│    ▸ esame ├────────────────────────── ••• ─────────────────────────┤
│            │  RESULTS ● Query OK            filtro    12 rows  History│
│            │  griglia dei risultati (schede se più SELECT)           │
├────────────┴─────────────────────────────────────────────────────────┤
│ ● SegVault engine 2.1.1  ▤ uni  script.sql         Ln 3, Col 7  F1 Shortcuts│
└──────────────────────────────────────────────────────────────────────┘
```

- **Run** (`F5`) esegue l'intero script, oppure solo il testo selezionato.
- **Run statement** (`Ctrl+Enter`) esegue solo lo statement sotto il cursore (evidenziato da una barra colorata nel margine).
- Le query girano in un thread separato: l'interfaccia resta reattiva e `Esc` (o *Stop*) le interrompe, anche quelle con subquery correlate.

Gli statement separati da `;` vengono eseguiti in sequenza (i `;` dentro stringhe e commenti sono ignorati). In caso di errore l'esecuzione si ferma (o prosegue, in Settings › Execution), la riga dello statement fallito viene evidenziata in rosso, il cursore va al punto esatto dell'errore (riga e colonna anche nella barra dei risultati) e il messaggio compare nel pannello dei risultati, con sotto una spiegazione semplice di cosa non va e di cosa fare (in italiano se l'app è in italiano). Un'esecuzione con più `SELECT` mostra un risultato per scheda (`Ctrl+Tab`).

#### Scorciatoie

| Scorciatoia | Azione |
|---|---|
| `F5` / `Ctrl+Enter` | Esegui script o selezione / statement sotto il cursore |
| `F2`, `Canc`, `Ctrl+Enter` (sulla griglia) | Modifica la cella / elimina la riga / salva la riga nuova |
| `Esc` | Interrompi la query in esecuzione |
| `Ctrl+Shift+E` | `EXPLAIN` dello statement sotto il cursore |
| `Ctrl+Shift+F` | Formatta l'SQL (selezione o intero script) |
| `Ctrl+Shift+H` | Cronologia delle query |
| `Ctrl+A` / `C` / `X` / `V` | Seleziona tutto / copia / taglia / incolla (senza selezione: riga intera) |
| `Ctrl+Z` / `Ctrl+Y` (`Ctrl+Shift+Z`) | Annulla / ripeti |
| `Ctrl+D` | Duplica riga o selezione |
| `Ctrl+/` (`Ctrl+Shift+7` su tastiera italiana) | Commenta / decommenta le righe |
| `Tab` / `Shift+Tab` | Indenta / de-indenta (anche su più righe) |
| `Ctrl+←/→`, `Ctrl+Backspace/Canc` | Movimento e cancellazione per parola |
| `Home` | "Smart home": primo carattere, poi inizio riga |
| `Ctrl` + rotella, `Ctrl+=` / `Ctrl+-` / `Ctrl+0` | Zoom del font dell'editor |
| doppio / triplo click, click sul numero di riga | Seleziona parola / riga |
| `Ctrl+Space` | Autocompletamento (si apre anche da solo dopo 2 caratteri) |
| `Alt+↑` / `Alt+↓` | Sposta la riga (o il blocco selezionato) su / giù |
| `Ctrl+Shift+K` | Elimina la riga / le righe selezionate |
| `Ctrl+L` | Seleziona la riga (ripetuto: estende alla successiva) |
| `Ctrl+Shift+U` / `Ctrl+U` | Maiuscolo / minuscolo della selezione o della parola |
| `Shift+Enter` / `Ctrl+Shift+Enter` | Nuova riga indentata sotto / sopra |
| `Ctrl+F` / `Ctrl+H` / `Ctrl+G` | Trova / trova e sostituisci / vai alla riga |
| `F3` / `Shift+F3` | Risultato successivo / precedente |
| `Alt+C` / `Alt+W` | Distingui maiuscole / solo parole intere |
| `Ctrl+N` / `Ctrl+O` / `Ctrl+S` / `Ctrl+Shift+S` | Nuovo / apri / salva / salva con nome |
| `Ctrl+,` | Impostazioni |
| `Ctrl+B` | Mostra / nascondi l'explorer |
| `Ctrl+Shift+T` | Tema successivo |
| `Alt` + lettera | Apre un menu (File = `F`, Export = `X`, ...) |
| `F1` | Pannello con tutte le scorciatoie |

L'editor chiude automaticamente parentesi e apici, mantiene l'indentazione andando a capo, evidenzia la parentesi corrispondente e le altre occorrenze dell'identificatore sotto il cursore, e colora keyword, tipi, funzioni, stringhe, numeri e commenti.

**Autocompletamento:** propone colonne, tabelle, viste e database del database corrente insieme a keyword, tipi e funzioni SQL. Dopo `FROM` / `JOIN` / `INTO` / `UPDATE` le tabelle vengono prima; scrivendo `tabella.` compaiono solo le colonne di quella tabella. `↑`/`↓` per scegliere, `Enter`/`Tab` o click per inserire, `Esc` per chiudere. Le keyword rispettano il maiuscolo/minuscolo che stai usando e le funzioni vengono inserite con le parentesi.

**Formattazione (`Ctrl+Shift+F` o pulsante *Format*):** keyword in maiuscolo (o minuscolo, da Settings), una clausola per riga, `AND`/`OR` indentati, colonne di `CREATE TABLE` una per riga, spaziatura normalizzata; stringhe e commenti non vengono toccati. Si annulla con `Ctrl+Z`.

**Trova e sostituisci:** `Ctrl+F` si apre precompilato con la selezione o la parola sotto il cursore; in `Ctrl+H`, `Enter` nel campo di sostituzione sostituisce e `Ctrl+Enter` sostituisce tutto; `Esc` chiude la barra.

**File, sessione e cronologia:** *Open*, *Save as*, *Import*, *Run SQL file*, *Export* e *Database dump* aprono la finestra **Sfoglia** del sistema (Esplora risorse su Windows; quella di GNOME / KDE su Linux, con `zenity` o `kdialog`); il percorso scelto compare anche nella barra in alto dell'editor, dove si può sempre scrivere a mano (`~` viene espanso; senza `zenity` / `kdialog` si usa solo la barra); aprire un file o creare uno script nuovo resta annullabile con `Ctrl+Z`, e il footer mostra il nome del file con un pallino se ci sono modifiche non salvate. Alla chiusura (anche con `Ctrl+C` / `SIGTERM` dal terminale) script, cursore, file aperto, zoom e tema vengono salvati e ripristinati all'avvio successivo. Ogni statement eseguito finisce nella cronologia (data, esito, righe, durata): si apre nella griglia dei risultati, e doppio click o `Enter` aggiungono lo statement in fondo allo script.

### Explorer, risultati, import ed export

**Modificare i dati nella griglia** (come in phpMyAdmin): quando un risultato viene da una tabella
con la chiave primaria tra le colonne (l'anteprima dell'explorer, `SELECT * FROM t ...`, anche con
`WHERE`, `ORDER BY` o un join) l'intestazione mostra *Editable*.

| Azione | Come |
|---|---|
| Modificare una cella | doppio click, `F2` o si comincia a scrivere; `Invio` salva, `Tab` / `Shift+Tab` passa alla colonna accanto, `Esc` annulla |
| Impostare `NULL` | tasto destro › *Set to NULL* |
| Aggiungere una riga | *+ Row* (o tasto destro › *Add row*): si compilano le celle (le altre prendono il `DEFAULT`), poi *Save row*, `Ctrl+Invio` o `Invio` sull'ultima colonna; *Discard* / `Esc` la scarta |
| Eliminare una riga | `Canc` due volte (la seconda conferma) o tasto destro › *Delete row* |

Ogni modifica diventa un `UPDATE` / `INSERT` / `DELETE` che identifica la riga con la chiave
primaria, con i valori scritti come letterali sicuri; dopo la scrittura la riga viene riletta dal
database (valori di default, `AUTO_INCREMENT`, trigger). Se il database rifiuta il valore (tipo,
vincolo, trigger) il messaggio compare nella barra di stato e la cella resta in modifica. Lo
statement eseguito è nella barra dei risultati e nella cronologia; con una transazione aperta le
modifiche ne fanno parte (`COMMIT` / `ROLLBACK`). Restano in sola lettura (con il motivo nella barra
di stato) le colonne calcolate e i risultati di `GROUP BY`, `DISTINCT`, `UNION`, viste, e le tabelle
senza chiave primaria.

**Utenti e permessi** (*Settings › Users & permissions*): gli account del server API con una
matrice database × permesso (`SELECT` … `ALTER`, *All*, riga *All databases*), amministratore,
cambio password, permessi sulle singole tabelle; ogni clic è un `GRANT` / `REVOKE` mostrato sotto.
Gli stessi comandi si scrivono in SQL: `CREATE USER`, `GRANT`, `REVOKE`, `SHOW GRANTS`
([dettagli](docs/API.md#utenti-e-permessi)).

**Collegarsi a un altro server MySQL/MariaDB** (alla HeidiSQL): menu *Query › Connect to a MySQL/MariaDB
server…*, poi `utente:password@host:porta/database` (porta 3306 e database facoltativi; la password non viene
salvata). Da quel momento l'editor manda le istruzioni a quel server e la griglia mostra i suoi risultati
(righe modificate, ultimo id inserito, errori del server); l'indicatore del database mostra `utente@host:porta`
e la versione. *Query › Disconnect from the server* torna al motore di SegVault. Se la connessione cade, la
prossima istruzione si ricollega da sola; `Esc` interrompe quella in corso. Limiti: niente TLS (usarlo in
locale o dentro un tunnel SSH), al più 100 000 righe per risultato, e l'albero dei database, *Explain* e il
Designer restano sul motore locale.

**Strumenti sul database** (tasto destro su un database nell'explorer, o menu *Query*):
- *Search in database…* (`Ctrl+Shift+G`): cerca un testo in tutte le colonne di tutte le tabelle, senza
  distinguere maiuscole e minuscole (anche numeri e date; `%` e `_` sono cercati come caratteri); il risultato ha una riga per valore trovato
  con tabella, colonna, valore e chiave della riga (`id=3`), fino a 1000 valori;
- *Compare schema with…*: confronta le tabelle del database scelto con quelle di un altro e scrive
  nell'editor lo script che rende il secondo uguale al primo (`CREATE TABLE` per le tabelle che mancano,
  `ALTER TABLE` per colonne, tipi, `NOT NULL`, `DEFAULT`, `UNIQUE` e indici, `DROP TABLE` per quelle in più);
  lo script non parte da solo: si legge e si esegue con `F5`. Rinomine, chiavi esterne nuove su tabelle che
  esistono già, viste, trigger e routine non sono confrontate;
- *Grade exercises* (modalità docente): lo script nell'editor è un compito, con `-- @database scuola` in
  cima e per ogni esercizio `-- @exercise titolo`, `-- @expect SELECT …` (la query giusta) e sotto la
  risposta dello studente. La correzione esegue le due query in sola lettura e confronta i risultati
  (righe in qualunque ordine, salvo un `ORDER BY` nella query attesa): una riga per esercizio con
  *correct*, *wrong* e il motivo, *error* o *missing*, e il voto in trentesimi. Un esercizio senza `@expect`
  non entra nel voto. *Copy exercises for students* apre una copia in cui ogni `@expect` diventa
  `-- @hash …`, l'impronta del risultato atteso: lo studente non vede la soluzione e la correzione funziona
  lo stesso (va fatta sugli stessi dati). Un `-- @hint testo` sotto `@exercise` è un suggerimento per lo
  studente: resta nella copia;
- *Learn* (menu `Learn`, `Alt+L`, o la terza scheda dell'editor): lo stesso script come pagina di esercizi,
  uno alla volta. *Check* (`Ctrl+Enter`) esegue la risposta e la confronta con l'atteso: se è sbagliata dice
  le colonne mancanti o con il nome diverso, quante righe mancano e quante sono in più (le prime 20 nella
  tabella *Differences*) e l'ordine sbagliato solo se l'atteso ha `ORDER BY`; dal secondo tentativo
  sbagliato compare l'`@hint`. Gli esercizi corretti restano segnati nella cartella dei dati. Un esercizio
  su `INSERT`, `UPDATE`, `DELETE` o DDL ha uno o più `-- @expect` con le istruzioni giuste e un
  `-- @check SELECT …` che legge lo stato finale: ogni tentativo (e l'atteso) gira su una copia del database
  che poi si butta, quindi i dati veri non cambiano. Nella risposta non sono ammessi altri database, la
  creazione di database o utenti, `GRANT` e `SET` di variabili di sistema. Un compito sigillato tiene
  anche l'impronta di ogni tabella: se i dati non sono più quelli del compito, una risposta sbagliata ha
  l'esito *dati diversi* (nel voto non è corretta) invece di *sbagliata*. I corsi `examples/02_query_bd1.sql`
  (36 query), `03_vincoli.sql` (vincoli e azioni referenziali) e `05_bd2_transazioni_trigger.sql`
  (transazioni e trigger) sono già in questo formato: dopo `01_universita.sql` si aprono con `Alt+L`;
- *Explain step by step*: con il cursore su una `SELECT`, mostra il suo piano in ordine di esecuzione, una
  riga per passo (lettura della tabella, uso di un indice o del B+tree, filtro, join con tabella hash,
  ordinamento, …) con una frase semplice su cosa succede, le righe stimate e quelle contate davvero
  (la query viene eseguita). Accetta solo letture: un `EXPLAIN DELETE` viene rifiutato;
- *Ask the assistant…* (menu Query): una domanda a parole ("i 10 clienti che hanno speso di più nel 2026")
  diventa SQL scritto nell'editor, con la spiegazione in commenti `--`; **non viene mai eseguito**, va
  controllato e lanciato a mano. Usa Claude (`claude-opus-5-5`, con i fallback lato server attivi: se il
  modello è sovraccarico risponde un altro modello Claude). Accesso: `ant auth login` (consigliato, niente
  chiave da creare) oppure la variabile `ANTHROPIC_API_KEY`; poi riavviare SegVault. Serve `curl`.
  All'API vengono mandati lo schema del database scelto (`SHOW CREATE TABLE`, al più 200 KB), l'istruzione
  sotto il cursore e la domanda, **mai i dati delle tabelle**. Variabili: `SEGVAULT_ASSIST_MODEL` (altro
  modello), `ANTHROPIC_BASE_URL` (proxy);
- *Database overview*: una riga per tabella con righe, colonne, chiave primaria, indici, chiavi esterne,
  tabelle che la riferiscono e spazio su disco, più i totali (oltre ~1,5 s di conteggi le righe
  delle tabelle restanti vengono dal catalogo, segnate con `~`);
- *Drop database…*; su una tabella *Empty table…* (`TRUNCATE`) e *Drop table…*, con una conferma che
  dice quante righe si perdono (le chiavi esterne che puntano alla tabella vengono tolte prima).

**Explorer:** click su un database (o su una sua tabella) = diventa il **database in uso**, lo stesso dell'indicatore in alto a destra, segnato nell'albero con un punto e il colore d'accento (anche dopo un `USE` scritto nell'editor); click per espandere database e tabelle; doppio click su una tabella = anteprima dei dati (`SELECT * … LIMIT 200`), su una colonna = inserisce il nome nell'editor.

**Tasto destro sull'explorer:** su un database *Use this database* e *New table…*; su una tabella
*Browse data*, *Structure of …*, *Insert SELECT into editor*, *Insert CREATE TABLE into editor* e
*Copy name*. Le stesse voci per tabelle sono nel menu *Query* (sulla tabella selezionata
nell'explorer o su quella del risultato modificabile).

**Pagina Designer** (selettore *SQL editor | Designer* nella toolbar, `Ctrl+Shift+D`, o *View ›
Schema designer*): il diagramma dello schema del database scelto in alto, per progettare un database
senza scrivere SQL.

| Azione | Come |
|---|---|
| Notazione | *ER* (entità, attributi a lecca-lecca — pieno = identificatore —, relazioni a rombo con le cardinalità `(1,1)` / `(0,N)`; una tabella di collegamento, la cui chiave è fatta dalle due chiavi esterne, è disegnata come relazione molti-a-molti con i suoi attributi, come `esame(voto, data)` tra `studente` e `corso`) o *UML* (classi con attributi e tipi, molteplicità `1` / `0..1` / `*`, freccia verso la tabella riferita). Notazione, zoom e posizione della vista sono ricordati per ogni database |
| Spostare una tabella | trascinarla (posizioni salvate per database in `diagram_<db>.txt` nella cartella dei dati); frecce = sposta la selezionata |
| Navigare | trascinare lo sfondo o rotella (`Shift` = orizzontale), `Ctrl` + rotella o *− / +* = zoom, *Fit* adatta, *Arrange* ridispone (genitori a sinistra, senza linee sopra le tabelle) |
| Nuovo database | *+ Database* (o il menu del database) |
| Nuova tabella | *+ Table*, doppio click su un punto vuoto o tasto destro › *New table here*: si apre il modulo della struttura e la tabella va in quel punto |
| Modificare una tabella | doppio click, `Invio` o tasto destro › *Edit structure* |
| Relazione (chiave esterna) | trascinare dal **+** sul bordo di una tabella alla tabella a cui si riferisce (crea la colonna `<tabella>_id` del tipo giusto, o una colonna per ogni parte se la chiave è composta); in UML anche dal pallino di una colonna: diventa lei la chiave esterna. Oppure tasto destro › *Add relationship…* e click sulla destinazione |
| Relazione molti-a-molti | come sopra tenendo premuto `Shift` al rilascio, o tasto destro › *Add many-to-many relationship…*: crea la tabella di collegamento `a_b` con le due chiavi (chiave primaria composta) e la mette tra le due tabelle |
| Relazione obbligatoria / facoltativa | tasto destro sulla linea (`SET` / `DROP NOT NULL` sulle colonne della chiave) |
| Eliminare | selezione + `Canc`, o tasto destro: tabella (con conferma; le relazioni verso di lei vengono tolte) o relazione (con la casella *Also drop the column* anche le sue colonne, se non servono ad altro) |
| Dati | tasto destro › *Browse data* apre l'anteprima nella pagina SQL |
| Query builder | `Ctrl` + click sulle tabelle da aggiungere (bordo evidenziato), poi tasto destro su quella di partenza › *Write SELECT*: l'editor riceve la `SELECT` delle loro colonne con i `JOIN` sulle chiavi esterne, passando anche per le tabelle che stanno in mezzo (es. `cliente` → `ordine` → `riga_ordine` → `prodotto`). La query non parte da sola; errore se una tabella non è collegata alle altre |
| Immagine | *Export PNG*: tutto il diagramma (non solo la parte visibile) in un file `.png`, a risoluzione normale o doppia, con lo sfondo dell'app o chiaro per documenti e stampa |

Dall'explorer, tasto destro su un database o una tabella › *Show in the designer*.

**Designer di tabelle** (come la scheda *Struttura* di phpMyAdmin): un modulo con una riga per
colonna — nome, tipo (menu), lunghezza per `VARCHAR` / `CHAR`, `DEFAULT`, *Primary*, *Not null*,
*Unique*, *Index* (`CREATE INDEX` / `DROP INDEX`), *Auto inc* — e l'aggiunta o l'eliminazione di colonne. Sotto, l'SQL che verrà eseguito si
aggiorna mentre si scrive (`CREATE TABLE` per una tabella nuova, gli `ALTER TABLE` per le modifiche:
rinomina di tabella e colonne, tipo, default, `NOT NULL`, `UNIQUE`, colonne aggiunte ed eliminate),
con l'errore se la struttura non è valida. *Create table* / *Apply changes* (`Ctrl+Invio`) lo esegue
e aggiorna l'explorer; *Open in editor* lo aggiunge allo script invece di eseguirlo. Le modifiche che
dipendono dai dati (tipo, `NOT NULL`, `UNIQUE`) vengono eseguite per prime, così se i dati non le
rispettano la tabella resta com'era. La chiave primaria di una tabella esistente si cambia con
`ALTER TABLE` nell'editor.

**Risultati:**
- click su una cella e `Ctrl+C` per copiarla, frecce per navigare, doppio click o `Enter` per vederne il valore intero;
- trascina il bordo dell'intestazione per ridimensionare una colonna (doppio click = adatta al contenuto), `Shift` + rotella per lo scroll orizzontale;
- click sull'intestazione = ordina (crescente → decrescente → ordine originale);
- `Ctrl+F` sulla griglia, o il campo nell'intestazione, filtra le righe;
- tasto destro: copia di cella, riga, colonna o valore come letterale SQL, filtri, ordinamento, export.

**Query salvate:** *Query › Save query…* salva con un nome lo statement sotto il cursore (o la
selezione); *Query › Saved queries* le elenca: doppio clic o Invio le inserisce nell'editor, Canc le
toglie. Stanno in `<dati>/saved_queries.sql`, un normale script SQL.

**Grafici:** il pulsante *Chart* sopra i risultati disegna le colonne numeriche (fino a quattro
serie) rispetto alla prima colonna di testo: barre per pochi valori, linee per molti (*Bars* /
*Lines* per cambiare), valore sotto il mouse, colori leggibili anche da chi non distingue i colori.
Segue il filtro e l'ordinamento della griglia.

**Chiavi esterne dalla griglia:** Ctrl+clic su un valore di chiave esterna (o tasto destro → *Open
referenced row*) apre la riga riferita; su una chiave primaria, *Show rows that reference this*
mostra le righe che la riferiscono.

**Export** (menu *Export*): **Excel (`.xlsx`)** con numeri veri, intestazione in grassetto e prima riga bloccata, **PDF** (tabella su pagine A4 orizzontali), CSV, TSV, JSON, Markdown, HTML o `INSERT` SQL, su file o negli appunti (`Ctrl+Shift+C` copia tutto come TSV, da incollare in un foglio di calcolo; `Ctrl+E` esporta in CSV). *Database dump* scrive in un file `.sql` le istruzioni che ricreano il database corrente (tabelle, dati, chiavi esterne, viste, trigger e procedure).
**Import** (menu *Import*): un file CSV diventa una tabella (tipi delle colonne riconosciuti dai dati); *Run SQL file / MySQL dump* esegue uno script senza aprirlo. Un **dump di MySQL / MariaDB / phpMyAdmin** o uno script con `DELIMITER` viene riconosciuto e preparato: `LOCK TABLES` e i `SET` di sessione saltati, `DELIMITER` e i commenti `/*!50001 ... */` di viste, trigger, procedure ed eventi (`mysqldump --events`) risolti; il resto arriva al motore così com'è, perché SegVault capisce il dialetto di MySQL: `UNSIGNED`, `KEY` / `UNIQUE KEY` / `FULLTEXT KEY`, `ON UPDATE CURRENT_TIMESTAMP`, `ENGINE=InnoDB DEFAULT CHARSET=...`, `CHARACTER SET` / `COLLATE` sulle colonne, `CREATE SCHEMA`, `SET FOREIGN_KEY_CHECKS = 0` (tabelle e dati in qualunque ordine, controlli di nuovo attivi alla fine), tipi `SET(...)` e spaziali, letterali `0x...`, `X'...'`, `N'...'`, `_utf8mb4'...'`, `.5`, commenti `#` e `/*! ... */`. Provati per intero i database d'esempio **classicmodels**, **Northwind**, **world** e **Sakila** (tabelle, viste, trigger e tutti i dati). Stored procedure e funzioni si importano con il loro corpo (in Sakila tutte e 6, con `DECLARE`, cicli, cursori e handler); una routine che usasse un'istruzione non supportata verrebbe saltata con un avviso che la elenca, senza fermare l'import.

**File grandi** (dump da centinaia di MB o GB, WordPress / WooCommerce / Magento): oltre i 16 MB il file non si carica, si legge a blocchi da 1 MB ed ogni statement si esegue appena completo, con l'avanzamento in MB nel riquadro d'attesa (Esc annulla; le righe importate fino a lì restano, come con `mysql < dump.sql`). Gli `INSERT` senza transazioni del file vanno in transazioni da 1 000 statement (o 16 MB): niente fsync per riga. Dalla riga di comando, anche con il server spento:

```bash
segvault-server --import dump.sql -d wordpress data/      # crea il database se manca; --force continua dopo un errore
segvault-server --dump wordpress backup.sql data/         # struttura, dati, chiavi esterne, viste, trigger, routine
```

Misura (1,8 milioni di righe, 741 MB): import in 10,4 s con meno di 240 MB di memoria (cache delle pagine 64 MB, chiusura compresa); il dump dello stesso database (724 MB, `INSERT` estesi come mysqldump) con 71 MB.

### Menu e impostazioni

| Menu | Contenuto |
|---|---|
| **File** | Nuovo, apri, salva, salva con nome, esegui un file SQL, *Start API server…*, esci |
| **Edit** | Annulla / ripeti, taglia / copia / incolla, trova e sostituisci, vai alla riga, duplica / elimina / commenta righe, maiuscolo / minuscolo, formatta |
| **View** | Explorer, barra di stato, numeri di riga e di colonna, zoom, tema, cronologia, aggiorna l'explorer |
| **Query** | Esegui, esegui statement, `EXPLAIN`, stop, `BEGIN` / `COMMIT` / `ROLLBACK`, modelli di `SELECT`, `JOIN`, `GROUP BY`, `INSERT`, `UPDATE`, `DELETE`, `CREATE TABLE` |
| **Import** / **Export** | Vedi sopra |
| **Settings** | Impostazioni (`Ctrl+,`), tema e interruttori rapidi, ripristino dei valori predefiniti |
| **Help** | Scorciatoie (`F1`), SQL supportato, **Online documentation** (apre questo README nel browser), informazioni |

Le **impostazioni** (`Ctrl+,`) sono salvate in `<data>/settings.ini`:

| Sezione | Opzioni |
|---|---|
| **Appearance** | Tema, colore d'accento, dimensione del testo dell'interfaccia, pulsanti della toolbar (testo o icone), explorer, barra di stato |
| **Editor** | Dimensione del font, indentazione, numeri di riga, riga corrente evidenziata, chiusura automatica di parentesi e apici, autocompletamento, maiuscole delle keyword, cursore lampeggiante, ripristino della sessione |
| **Results** | Altezza delle righe, come mostrare `NULL`, numeri di riga, righe alterne |
| **Execution** | Fermarsi o proseguire dopo un errore, *safe updates* (blocca `UPDATE` / `DELETE` senza `WHERE`), protezione da `DROP` / `TRUNCATE`, dimensione della cronologia |
| **Export** | Separatore e intestazione dei CSV, `NULL` nei CSV, JSON leggibile o compatto |
| **Server** | All'avvio aprire (chiedi / editor / server), porta, raggiungibile dalla rete locale, token, CORS, limite di tempo delle richieste |

### Pannello del server API

Ha la stessa struttura dell'editor: toolbar, una sidebar *SERVER* al posto dell'explorer, il registro
delle richieste al posto dei risultati.

```
┌──────────────────────────────────────────────────────────────────────┐
│ ◆ SegVault v2.1.1 [■ Stop server F5] [Copy address]  ● Running · port 8484 [● Server|Database]│
├────────────────┬─────────────────────────────────────────────────────┤
│ SERVER         │ SITES REQUESTS MONITOR ● 4 requests · up 1m   All Web PHP API MySQL Mail │
│ ADDRESS        │ time     service client    method path / query     status ms │
│ http://127.0…  │ 21:51:51 php     127.0.0.1 GET    /index.php         200   3.1 │
│ PORT [−][8484][+]│ 21:51:51 mysql   127.0.0.1 SQL    SELECT * FROM wp_… 200   0.2 │
│ REACHABLE FROM │ 21:51:52 mail    127.0.0.1 MAIL   eve@example.com    200   0.0 │
│ TOKEN          │                                                     │
│ USER LOGIN     │                                                     │
│ MYSQL PROTOCOL │                                                     │
│ WEB APPS (CORS)│                                                     │
│ TIME LIMIT     │                                                     │
│ WEB FOLDER     │                                                     │
│ PHP            │                                                     │
│ HTTPS          │                                                     │
│ MAIL CATCHER   │                                                     │
│ START WITH THE COMPUTER                                              │
│ TRY IT  curl … │                                                     │
├────────────────┴─────────────────────────────────────────────────────┤
│ ● SegVault engine 2.1.1  API server running  this computer only    F5 Start / Stop│
└──────────────────────────────────────────────────────────────────────┘
```

- **Siti** (la scheda *SITES*, la prima): una scheda per ogni sito, cioè ogni sottocartella della Web folder
  (`http://NOME.localhost:8484/`) e ogni sito di `server.ini`. Per ciascuno: *Open* (e *HTTPS* se è acceso), *Folder*
  (la cartella nel gestore dei file), *Requests* (il registro filtrato su quel sito), la versione di PHP (menu: scrive
  `.php-version` o `site_php.NOME`), e nel menu *…* copia dell'indirizzo, della password del database e *Remove from
  the list* (solo per i siti di `server.ini`; nessuna cartella viene mai cancellata).
- **New site** crea un sito in tre passi: *Static site* (`index.html`), *PHP app* (`index.php` che prova la
  connessione), *Existing folder* (un progetto ovunque sia, anche Laravel con `public/`) o *Dev server* (Vite,
  Next.js… su una porta, con il comando da tenere acceso), **WordPress** (l'ultima versione da wordpress.org, SHA-1
  controllato, `wp-config.php` con database, utente e chiavi casuali) o **Laravel** (`composer create-project`, se
  Composer è installato; righe `DB_*` del suo `.env`), **Next.js** (`npx create-next-app`) o **SvelteKit** (`npx sv
  create`, minimal e TypeScript), se Node.js e npm sono installati: SegVault tiene acceso `npm run dev` sulla porta
  scelta, lo serve a `nome.localhost` e scrive `DATABASE_URL` (più le righe `DB_*`) in `.env.local` o `.env`; poi nome e versione di PHP; poi, se serve, un database con
  il suo utente e una password casuale scritti nel `.env` della cartella (`DB_HOST`, `DB_PORT`, `DB_DATABASE`,
  `DB_USERNAME`, `DB_PASSWORD`). Accende da sola PHP e il protocollo MySQL se servono, propone `~/SegVault/www` come
  Web folder se non ce n'è una e, se un passo fallisce, non lascia niente a metà. Solo WordPress, Laravel, Next.js e
  SvelteKit scaricano dalla rete, e solo quando li scegli.
- **Indirizzi** da copiare: locale e, con *Local network*, quello raggiungibile dagli altri computer.
- **Opzioni:** porta, *This computer* / *Local network*, *User login* (utente e password per ogni richiesta, con i permessi definiti in *Settings › Users & permissions*), token (obbligatorio in rete o con CORS; *Copy* e *New*, salvato in `<data>/server.token`), *Same origin* / *Any origin* per le web app, limite di tempo. Una modifica riavvia il server.
- **Registro** in tempo reale delle ultime 200 richieste, con l'SQL così come è stato inviato (con i `?`: i valori dei parametri, come password o dati personali, non compaiono a schermo).
- **MySQL protocol** (*Port 3306*): le app PHP, Python e Java e il client `mysql` si collegano come a MySQL (`127.0.0.1:3306`); l'indirizzo `mysql://` compare fra quelli da copiare. Se la porta è occupata (MySQL o XAMPP già avviati) il pannello lo dice.
- **Web folder:** una cartella con il sito (come la `htdocs` di XAMPP) viene servita su `/` insieme all'API su `/api/v1`, sulla stessa porta e quindi senza CORS; *Open site* lo apre nel browser. Il percorso è salvato in `<data>/server.ini`.
- **PHP** (*Run .php files*): i file `.php` della Web folder vengono eseguiti con `php-cgi`, come in XAMPP (vedi [PHP](#api-usare-segvault-da-siti-web-e-app-desktop) sotto). `php-cgi` viene cercato nella cartella `php/` accanto a SegVault, nel `PATH`, in `C:\xampp\php`, ...; un percorso diverso va in `server.ini` come `php_cgi=...`. Le altre versioni installate (`php/8.3/`, `php-cgi8.3`) si usano da sole per i siti che le chiedono nel file `.php-version`; per un sito di `server.ini` anche con `site_php.NOME=8.3`. Gli avvisi e gli errori di PHP compaiono nel registro delle richieste; con PHP conviene accendere anche *MySQL protocol*. Se il `php.ini` di sistema ha `mysqli` e `pdo_mysql` spenti (Arch, Fedora) SegVault li carica da sé.
- Le opzioni scorrono con la rotella quando la finestra è bassa.
- Come un server web vero: video e download grandi inviati a pezzi con `Range`, cache del browser
  (`ETag`, `304`), compressione gzip dei testi, `404.html` personalizzata, `/.well-known/` (vedi
  [docs/API.md](docs/API.md)).
- **Monitor** (scheda accanto a *Requests*): richieste al secondo, tempo medio e p95, percentuale di
  errori, righe inviate, connessioni aperte e percentuale di pagine trovate in cache; due grafici degli
  ultimi 2 minuti (richieste al secondo con gli errori in rosso, tempo di risposta medio e massimo, con
  i valori al passaggio del mouse), le richieste recenti più lente con l'utente che le ha fatte e lo
  stato del motore (file dei dati, cache delle pagine, letture dal disco, WAL, checkpoint). Il registro
  delle richieste mostra `utente@indirizzo` quando c'è il login.
- **Try it:** il comando `curl` pronto da copiare (a schermo il token è mostrato solo in parte).
- **Servizi uno per uno:** PHP, MySQL, posta e HTTPS si accendono e si spengono con il server in
  funzione, senza interrompere gli altri; una porta occupata viene segnalata con il programma che la
  usa. Le porte si cambiano in *Settings › Server*.
- **Siti:** ogni cartella della Web folder è `http://NOME.localhost:8484` (*All sites* apre il
  cruscotto); i dev server si aggiungono in `server.ini` (`site.app=http://127.0.0.1:5173`).
- **HTTPS** (*Port 8443 + HTTP/2*) con *Trust certificate* per rendere fidata la CA locale;
  **Mail catcher** (*SMTP port 1025*) con *Open inbox (N)*; **Edit php.ini** apre il `php.ini` in uso.
- **Registro per servizio:** colonna *service* e filtri *All / Web / PHP / API / MySQL / Mail*; le
  query che l'app manda con il protocollo MySQL compaiono una per riga.
- **Area di notifica:** con il server acceso, chiudere la finestra lascia SegVault nell'area di
  notifica (icona verde; su Windows con il menu Apri / Siti e servizi / Avvia-Ferma / Esci);
  *Start with the computer* lo avvia all'accesso, nascosto, con il server acceso.
- **Editor e server insieme:** il selettore *● Server | Database* nella barra dei menu passa
  dall'editor al pannello e viceversa senza fermare il server.

### Temi

16 temi, dalla pillola nella toolbar (menu su due colonne, temi scuri a sinistra e chiari a destra; anche con le frecce e `Enter`), da `Ctrl+Shift+T` o da Settings. Il colore d'accento si può cambiare per tutti i temi; l'icona dei database e il logo prendono il colore del tema.

| Tema | Tipo | Accento |
|---|---|---|
| **Sky** *(predefinito)* | scuro | azzurro `#38BDF8` |
| **Violet** | scuro | viola `#7C6AFF` |
| **Graphite** | scuro, grigio neutro | ambra `#F5A623` |
| **Forest** | scuro, verde | smeraldo `#34D399` |
| **Daylight** | chiaro | blu `#0284C7` |
| **Midnight** | nero puro (OLED) | pervinca `#8B9CFF` |
| **Ocean** | scuro, petrolio | turchese `#2DD4BF` |
| **Peony** | scuro, prugna | rosa `#F472B6` |
| **Ember** | scuro, caldo | arancio `#F59E0B` |
| **Mocha** | scuro, poco contrasto | caffellatte `#D4A373` |
| **Nightfall** | scuro, blu notte | blu `#86A8FF` |
| **High contrast** | nero, alto contrasto | giallo `#FFD400` |
| **Paper** | chiaro, carta seppia | terracotta `#A3561A` |
| **Mint** | chiaro, verde | verde `#047857` |
| **Lavender** | chiaro, lilla | viola `#7C3AED` |
| **High contrast light** | bianco, alto contrasto | blu `#0040C0` |

Ogni tema ha il testo ad almeno 7:1 sullo sfondo e quello secondario ad almeno 4,5:1 (WCAG); lo controlla `tests/test_schema_view.c`.

Tutti i colori vivono in una struct `Theme` ([`src/widgets/theme.c`](src/widgets/theme.c)): le macro `TH_*` leggono dal tema attivo, quindi il codice di disegno non cambia; per aggiungere un tema basta una voce nell'array `THEMES[]`.

| Costante | Uso |
|---|---|
| `TH_BG`, `TH_SURFACE`, `TH_SURFACE_2`, `TH_ELEVATED*` | Sfondi: app, sidebar/pannelli, toolbar/intestazioni, pulsanti |
| `TH_ACCENT*`, `TH_ON_ACCENT` | Colore principale (azione primaria, selezione, focus) e testo sopra l'accento |
| `TH_TEXT*`, `TH_CELL_*` | Testo dell'interfaccia e delle celle |
| `TH_SUCCESS` / `TH_ERROR` / `TH_WARNING` / `TH_INFO` | Stati (OK, errore, transazione aperta, info) |
| `TH_SYN_*`, `TH_EDITOR_*`, `TH_CARET`, `TH_GUTTER_*` | Editor SQL e syntax highlighting |

---

## SQL supportato

### Data Definition Language (DDL)

```sql
CREATE DATABASE [IF NOT EXISTS] uni;    DROP DATABASE [IF EXISTS] uni;    USE uni;
SHOW DATABASES;   SHOW TABLES;   DESCRIBE esame;   SHOW CREATE TABLE esame;

CREATE TABLE [IF NOT EXISTS] esame (
    studente INT        NOT NULL REFERENCES studente ON DELETE CASCADE,
    corso    VARCHAR(6) NOT NULL REFERENCES corso (codice),
    data     DATE       NOT NULL,
    voto     INT        NOT NULL CHECK (voto BETWEEN 18 AND 30),
    lode     BOOLEAN    DEFAULT 0,
    PRIMARY KEY (studente, corso),                          -- chiave composta
    CONSTRAINT lode_solo_30 CHECK (lode = 0 OR voto = 30)   -- vincolo di tupla con nome
);
DROP TABLE [IF EXISTS] esame [, altra ...];
TRUNCATE TABLE esame;
CREATE TABLE promossi AS SELECT studente, voto FROM esame WHERE voto >= 18;   -- colonne e righe del risultato
CREATE TABLE esame_copia LIKE esame;                                          -- stessa struttura, vuota
RENAME TABLE esame_copia TO esame_2024;
CREATE TEMPORARY TABLE t (...);   -- in una procedura: eliminata alla fine della CALL

-- colonne calcolate (salvate e ricalcolate a ogni INSERT / UPDATE)
CREATE TABLE riga (prezzo DECIMAL(8,2), qta INT,
                   totale DECIMAL(10,2) GENERATED ALWAYS AS (prezzo * qta) STORED,
                   sigla VARCHAR(5) AS (UPPER(LEFT(nome, 3))));
id INT GENERATED ALWAYS AS IDENTITY   -- anche SERIAL, IDENTITY(1, 1), AUTO_INCREMENT

-- sequenze (come PostgreSQL / Oracle / SQL Server; non transazionali, sopravvivono ai riavvii)
CREATE SEQUENCE fattura START WITH 1000 INCREMENT BY 1 [MINVALUE m] [MAXVALUE x] [CYCLE];
SELECT NEXTVAL('fattura'), CURRVAL('fattura'), LASTVAL();   SELECT SETVAL('fattura', 2000);
INSERT INTO f VALUES (NEXT VALUE FOR fattura, ...);          -- anche fattura.NEXTVAL
ALTER SEQUENCE fattura RESTART [WITH n];   DROP SEQUENCE [IF EXISTS] fattura;

-- ALTER TABLE con più operazioni (come le migrazioni di Laravel / Doctrine)
ALTER TABLE utente ADD voti INT DEFAULT 0, ADD INDEX utente_voti (voti), CHANGE bio descrizione TEXT,
                   DROP FOREIGN KEY utente_gruppo_fk;

ALTER TABLE esame RENAME TO esami;
ALTER TABLE studente ADD [COLUMN] email VARCHAR(60) DEFAULT 'n/d';      -- le righe esistenti ricevono il DEFAULT
ALTER TABLE studente RENAME COLUMN email TO posta;                       -- aggiorna anche CHECK, FK e trigger
ALTER TABLE studente DROP [COLUMN] posta;
ALTER TABLE studente ALTER [COLUMN] citta TYPE VARCHAR(40);              -- ogni valore viene convertito e controllato
ALTER TABLE studente MODIFY citta VARCHAR(40) NOT NULL DEFAULT 'Roma'; -- sintassi MySQL: tipo, NOT NULL e DEFAULT in un passo
                                                                        -- (tutto o niente; PK e UNIQUE ricontrollate)
ALTER TABLE studente ALTER COLUMN citta SET DEFAULT 'Milano';            -- DROP DEFAULT
ALTER TABLE studente ALTER COLUMN cognome SET NOT NULL;                  -- rifiutato se ci sono già dei NULL; DROP NOT NULL
ALTER TABLE studente ADD CONSTRAINT nome_unico UNIQUE (nome, cognome);   -- i dati esistenti vengono controllati
ALTER TABLE studente DROP CONSTRAINT nome_unico;                        -- DROP CHECK / DROP FOREIGN KEY: solo di quel tipo
SHOW CONSTRAINTS FROM esame;

CREATE INDEX idx_esame_corso ON esame (corso);   DROP INDEX idx_esame_corso ON esame;   -- fino a 16 colonne
SHOW INDEXES FROM esame;

CREATE VIEW carriera AS SELECT studente, AVG(voto) AS media FROM esame GROUP BY studente;
CREATE VIEW voti (chi, quanto) AS SELECT studente, voto FROM esame;   -- nomi delle colonne
CREATE OR REPLACE VIEW carriera AS ...;   ALTER VIEW carriera AS ...;
SHOW CREATE VIEW carriera;   SHOW FULL TABLES;   DESCRIBE carriera;
DROP VIEW [IF EXISTS] carriera;
```

Una vista viene controllata quando si crea (tabelle e colonne esistenti, nessun ciclo fra viste);
le opzioni di MySQL (`ALGORITHM`, `DEFINER`, `SQL SECURITY`, `WITH CHECK OPTION`) sono accettate.
Le viste sono di sola lettura. `SHOW TABLES` elenca anche le viste, come MySQL.

**Vincoli:** `NOT NULL`, `DEFAULT`, `AUTO_INCREMENT`, `PRIMARY KEY` (di colonna o `PRIMARY KEY (a, b)`), `UNIQUE` (più `NULL` ammessi, come in SQL), `CHECK (condizione)` di colonna o di tabella (soddisfatto se vero o sconosciuto), `FOREIGN KEY (a, b) REFERENCES t [(x, y)]` o `REFERENCES t` sulla colonna (senza colonne: la chiave primaria di `t`), con `ON DELETE` / `ON UPDATE` `NO ACTION` (predefinito), `RESTRICT`, `CASCADE`, `SET NULL`, `SET DEFAULT`; anche autoreferenziali. Le colonne riferite devono essere la chiave primaria o una chiave `UNIQUE`. Ogni statement calcola prima tutte le modifiche, comprese quelle a cascata, controlla tutti i vincoli (e la dimensione delle righe) e solo dopo scrive.

### Data Manipulation Language (DML)

```sql
INSERT INTO studente VALUES (1, 'Anna', 'Milano'), (2, 'Bruno', 'Roma');
INSERT INTO studente (matricola, nome) VALUES (3, 'Carla');
INSERT INTO archivio SELECT * FROM esame WHERE data < '2020-01-01';

INSERT INTO utente (email, nome) VALUES ('a@x.it', 'Anna')
    ON CONFLICT (email) DO UPDATE SET nome = EXCLUDED.nome         -- PostgreSQL; anche DO NOTHING
    RETURNING id, nome;                                              -- le righe scritte (anche UPDATE e DELETE)
INSERT INTO utente (email, nome) VALUES ('a@x.it', 'Anna') ON DUPLICATE KEY UPDATE nome = VALUES(nome);   -- MySQL

UPDATE esame SET voto = voto + 1, lode = 0 WHERE corso = 'BD1' AND voto < 30;
DELETE FROM esame WHERE studente NOT IN (SELECT matricola FROM studente);
-- subquery correlata: gli esami sotto la media del proprio corso
DELETE FROM esame WHERE voto < (SELECT AVG(e2.voto) FROM esame e2 WHERE e2.corso = esame.corso);

-- MERGE (standard SQL): aggiorna, cancella o inserisce secondo la corrispondenza con un'altra tabella
MERGE INTO magazzino AS m USING arrivi AS a ON m.codice = a.codice
WHEN MATCHED AND a.qta = 0 THEN DELETE
WHEN MATCHED THEN UPDATE SET qta = m.qta + a.qta
WHEN NOT MATCHED THEN INSERT (codice, qta) VALUES (a.codice, a.qta);

-- istruzioni preparate e variabili di sessione
SET @min = 24;
PREPARE bravi FROM 'SELECT studente FROM esame WHERE voto >= ?';
EXECUTE bravi USING @min;          DEALLOCATE PREPARE bravi;
SELECT COUNT(*) INTO @n FROM esame;   SELECT @n, @n := @n + 1, @@version;
```

### Interrogazioni

```sql
SELECT [DISTINCT] espressioni [AS alias]
FROM t1 [alias] { , t2 | [NATURAL] [INNER | LEFT [OUTER] | RIGHT [OUTER] | FULL [OUTER] | CROSS] JOIN t2 [alias]
                  [ON condizione | USING (colonne)] }
WHERE condizione
GROUP BY espressioni [WITH ROLLUP] | ROLLUP (...) | CUBE (...) | GROUPING SETS ((...), ...)  HAVING condizione
WINDOW w AS (PARTITION BY ... ORDER BY ...)
ORDER BY espressioni [ASC | DESC] [NULLS FIRST | NULLS LAST]
LIMIT n [OFFSET m]   |   OFFSET m ROWS FETCH FIRST n ROWS ONLY;
```

| Costrutto | Esempio |
|---|---|
| Operatori | `+ - * / %`, `DIV`, `= <> != < > <= >=`, `<=>` (uguale anche fra NULL), `AND OR NOT XOR`, `&& \|\| !` (in modalità MySQL `\|\|` è OR, altrimenti concatena), bit a bit `& \| ^ ~ << >>`, `IS [NOT] TRUE / FALSE / UNKNOWN`, `IS [NOT] DISTINCT FROM`, valori di riga `(a, b) = (1, 2)` e `(a, b) IN ((1, 2), (3, 4))`, `AND OR NOT` (logica a tre valori), `IS [NOT] NULL`, `[NOT] LIKE 'a%_'` (senza distinzione maiuscole/minuscole; `ESCAPE '!'` rende letterali `%` e `_`: `LIKE '100!%' ESCAPE '!'`), `[NOT] BETWEEN`, `[NOT] IN (lista)`; `/` fra interi dà un numero con la virgola (`7 / 2` = 3.5; MySQL stamperebbe 3.5000), fra decimali la scala del dividendo + 4 (`3.0 / 2` = 1.50000, come MySQL), la divisione per zero dà `NULL` |
| Aggregati | `COUNT(*)`, `COUNT([DISTINCT] x)`, `SUM`, `AVG`, `MIN`, `MAX` (anche su espressioni), `GROUP_CONCAT(x ORDER BY y SEPARATOR ', ')`, `STRING_AGG(x, ', ' ORDER BY y)`, `LISTAGG(x, ', ') WITHIN GROUP (ORDER BY y)`, `STDDEV` / `STDDEV_POP` / `STDDEV_SAMP` / `VARIANCE` / `VAR_POP` / `VAR_SAMP`, `BIT_AND` / `BIT_OR` / `BIT_XOR`, `BOOL_AND` / `BOOL_OR` / `EVERY`, `JSON_ARRAYAGG`, `JSON_OBJECTAGG`; `COUNT(*) FILTER (WHERE ...)`; con `ROLLUP` / `CUBE` / `GROUPING SETS` i subtotali e `GROUPING(x)` |
| Subquery | `x IN (SELECT ...)`, `NOT IN`, `EXISTS`, `NOT EXISTS`, `x > ALL (SELECT ...)`, `x = ANY / SOME (...)`, subquery scalari `(SELECT MAX(voto) FROM esame)` in `SELECT`, `WHERE`, `HAVING`, `SET`; correlate a qualunque profondità |
| Insiemi | `UNION [ALL]`, `INTERSECT`, `EXCEPT` (`INTERSECT` lega più degli altri), `ORDER BY` / `LIMIT` sul risultato |
| `LATERAL` | `FROM reparto r JOIN LATERAL (SELECT nome FROM dipendente d WHERE d.reparto = r.id ORDER BY stipendio DESC LIMIT 3) t ON TRUE` (i primi N di ogni gruppo), `LEFT JOIN LATERAL`, `, LATERAL (...)`, `CROSS APPLY` / `OUTER APPLY` di SQL Server: la subquery vede le tabelle alla sua sinistra |
| Funzioni-tabella | `SELECT * FROM generate_series(1, 10 [, passo]) AS g(n)`; `JSON_TABLE(doc, '$.righe[*]' COLUMNS (n FOR ORDINALITY, sku VARCHAR(10) PATH '$.sku', q INT PATH '$.q', ha_note INT EXISTS PATH '$.note')) AS j`, anche su una colonna: `FROM ordine o, JSON_TABLE(o.dati, ...) j`; `NESTED [PATH] '$.tel[*]' COLUMNS (...)` per gli array dentro gli elementi (più livelli; i NESTED fratelli danno righe separate; un elemento senza righe annidate resta con NULL); `q INT PATH '$.q' DEFAULT '0' ON EMPTY NULL ON ERROR` (anche `ERROR ON EMPTY` / `ERROR ON ERROR`: un valore assente, o un oggetto / testo dove serve un numero) |
| Tabelle derivate | `FROM (SELECT ...) AS t`, `JOIN (SELECT ...) AS t ON ...`, nomi delle colonne `AS t(a, b)`, righe costanti `(VALUES (1, 'a'), (2, 'b')) AS v(n, s)`; `VALUES (...), (...)` e `TABLE t` come istruzioni; gli hint `USE / FORCE / IGNORE INDEX (...)` sono accettati |
| `WITH` | `WITH medie (studente, media) AS (SELECT ...), migliori AS (SELECT ... FROM medie) SELECT ...` |
| `WITH RECURSIVE` | `WITH RECURSIVE sotto AS (SELECT id FROM persona WHERE id = 1 UNION SELECT p.id FROM persona p JOIN sotto s ON p.capo = s.id) SELECT ...` — con `UNION` i cicli terminano; una ricorsione senza fine viene fermata dopo 1000 passi |
| Funzioni finestra | `ROW_NUMBER()`, `RANK()`, `DENSE_RANK()`, `PERCENT_RANK()`, `CUME_DIST()`, `NTILE(n)`, `LAG(x [, k [, def]])`, `LEAD`, `FIRST_VALUE`, `LAST_VALUE`, `NTH_VALUE(x, n)`, finestre con nome (`OVER w` ... `WINDOW w AS (...)`), `COUNT/SUM/AVG/MIN/MAX(...)` con `OVER ([PARTITION BY ...] [ORDER BY ...] [ROWS \| RANGE BETWEEN ... AND ...])`: frame con `UNBOUNDED PRECEDING`, `n PRECEDING`, `CURRENT ROW`, `n FOLLOWING`, `UNBOUNDED FOLLOWING`; con `RANGE` la distanza è sul valore (`RANGE BETWEEN 10 PRECEDING AND 10 FOLLOWING`, sulle date `RANGE INTERVAL 7 DAY PRECEDING`: medie mobili) |
| `CASE` | `CASE WHEN voto >= 28 THEN 'alto' ELSE 'basso' END`, `CASE cfu WHEN 6 THEN ... END` |
| Funzioni | Testo: `UPPER`, `LOWER`, `INITCAP`, `LENGTH`, `CHAR_LENGTH`, `TRIM`, `CONCAT`, `CONCAT_WS`, `SUBSTRING`, `LEFT`, `RIGHT`, `REPLACE`, `INSERT(s, pos, n, nuovo)`, `REVERSE`, `LPAD`, `RPAD`, `LOCATE`, `INSTR`, `SPLIT_PART`, `SUBSTRING_INDEX`, `TRANSLATE`, `OVERLAY(s PLACING r FROM n FOR m)`, `STARTS_WITH`, `SOUNDEX`, `REGEXP_LIKE` / `REPLACE` / `SUBSTR` / `INSTR` / `COUNT`, `CHR`, `ASCII`, `HEX`, `MD5`, `SHA2`, `TO_BASE64`, ...; numeri: `ABS`, `ROUND`, `TRUNCATE`, `FLOOR`, `CEIL`, `MOD`, `POWER`, `SQRT`, `EXP`, `LN`, `LOG`, `SIN` ... `ATAN2`, `CONV`, `BIN`, `RAND`, `GREATEST`, `LEAST`; date: `NOW`, `CURDATE`, `DATE_FORMAT`, `STR_TO_DATE`, `DATE_ADD` / `DATE_SUB` / `+ INTERVAL n DAY`, `DATEDIFF`, `TIMESTAMPDIFF`, `EXTRACT`, `DATE_PART`, `DATE_TRUNC`, `LAST_DAY`, `DAYNAME`, `WEEK`, ...; altro: `COALESCE`, `IFNULL`, `NULLIF`, `IF`, `CAST`, `UUID`, `MAKE_SET`, `EXPORT_SET`; lock con nome per sessione `GET_LOCK(nome, secondi)` / `RELEASE_LOCK` / `IS_FREE_LOCK` / `IS_USED_LOCK` / `RELEASE_ALL_LOCKS` (attesa fuori dal motore, rilasciati a fine sessione) |
| Full-text | `WHERE MATCH(titolo, testo) AGAINST('basi dati')` con punteggio di pertinenza (`ORDER BY MATCH(...) AGAINST(...) DESC`); `IN BOOLEAN MODE`: `+obbligatoria -esclusa prefis* "frase esatta"`. Senza distinzione maiuscole/minuscole, anche con lettere accentate. Pertinenza come InnoDB (TF × IDF², parole vuote predefinite, parole da 3 caratteri): stessi punteggi di MariaDB su un corpus di prova; senza indice (legge la tabella) |
| Nomi qualificati | `SELECT * FROM shop.prodotto`, `INSERT INTO shop.prodotto ...`, `DROP TABLE shop.vecchia`, `shop.prodotto.nome`, senza cambiare il database corrente (`USE`); anche più database nella stessa istruzione, come MySQL: `SELECT ... FROM shop.prodotto p JOIN uni.ordine o ON ...`, `INSERT INTO copia SELECT * FROM archivio.vecchi` (le tabelle senza database sono quelle del corrente; con gli utenti i permessi servono su ogni database nominato) |
| JSON | Su colonne di testo, come MySQL: `JSON_VALID(doc)`, `JSON_EXTRACT(doc, '$.cliente.nome')` (percorsi `$`, `.chiave`, `."con spazi"`, `[n]`; `NULL` se il percorso manca), `doc->'$.tag[0]'` (= `JSON_EXTRACT`), `doc->>'$.nome'` (senza virgolette, = `JSON_UNQUOTE(JSON_EXTRACT(...))`), `JSON_UNQUOTE`, `JSON_TYPE`, `JSON_LENGTH(doc [, percorso])`, `JSON_OBJECT('a', 1, 'b', x)`, `JSON_ARRAY(1, 'z', NULL)`, modifiche `JSON_SET` / `JSON_INSERT` / `JSON_REPLACE` / `JSON_REMOVE` / `JSON_ARRAY_APPEND` / `JSON_ARRAY_INSERT` / `JSON_MERGE_PATCH` / `JSON_MERGE_PRESERVE` (= `JSON_MERGE`), risultati nella forma normalizzata di MySQL (`{"a": 1, "b": [1, 2]}`, anche per `CAST(... AS JSON)`), ricerche `JSON_CONTAINS` / `JSON_CONTAINS_PATH` / `JSON_SEARCH` / `JSON_KEYS`, `JSON_DEPTH`, `JSON_PRETTY`, `JSON_QUOTE`. Esempio: `SELECT id FROM ordine WHERE dati->>'$.stato' = 'pagato'` |

Un alias nasconde il nome della tabella, come in SQL standard: in `... FROM esame e2 WHERE e2.corso = esame.corso` il secondo `esame` è la query esterna.
Con `SELECT DISTINCT`, `ORDER BY` può usare solo ciò che la query restituisce (una colonna, un alias, una posizione o la stessa espressione), come in MySQL e PostgreSQL: altrimenti l'ordine non sarebbe definito e la query viene rifiutata.

### Piani di esecuzione e statistiche

```sql
EXPLAIN SELECT ...;            -- piano con le righe stimate di ogni passo
EXPLAIN ANALYZE SELECT ...;    -- esegue la query: righe stimate e reali, esecuzioni delle subquery, tempo
SHOW STATUS;                   -- buffer pool (hit ratio, sostituzioni CLOCK), pagine scritte, log, checkpoint
SHOW INDEXES FROM t;           -- chiavi e indici, costruiti o no, numero di chiavi distinte
CHECKPOINT;                    -- pagine modificate su disco e log svuotato
VACUUM;                        -- recupera le pagine delle righe grandi non più usate (fuori da una transazione)
BACKUP TO '/percorso/backup';  -- copia coerente di tutti i dati (database e utenti) in una cartella nuova
CHECK TABLE t1, t2;            -- legge ogni riga e controlla chiavi primarie, UNIQUE, NOT NULL e chiavi esterne
ANALYZE TABLE t;               -- statistiche dell'ottimizzatore: righe, valori distinti, NULL, istogramma
OPTIMIZE TABLE t;              -- statistiche, indici ricostruiti e VACUUM;  REPAIR TABLE t: statistiche e indici
```

Le stesse operazioni sono nel menu della tabella nell'albero (*Check / Analyze / Optimize table*);
il risultato ha le colonne di MySQL (`Table`, `Op`, `Msg_type`, `Msg_text`).

Lo statement SQL `BACKUP TO` non scrive dentro la cartella dei dati né, mentre il server web è acceso, dentro la
sua cartella `www` o quella di un sito (anche attraverso link simbolici): lì il server servirebbe database e
`users.dat`. Il backup dall'app (*File → Backup*) sceglie la cartella liberamente.

Un backup è una cartella di dati completa: si apre direttamente (`segvault-server /percorso/backup`)
o si ripristina dall'app (*File → Restore backup*; i dati sostituiti restano in `before-restore`).
`segvault-server --backup-dir DIR --backup-every 60 --backup-keep 7` ne fa uno ogni ora e tiene gli
ultimi sette. Il backup si fa a server acceso (aspetta la fine delle transazioni aperte).
`segvault-server --verify-backup DIR` controlla un backup su una copia temporanea, senza cambiarlo: lo apre come
all'avvio e fa `CHECK TABLE` di ogni tabella; esce con 0 se è integro, 1 se ha problemi, 2 se non si apre.

Una replica in un secondo server: sul sorgente `SET GLOBAL log_bin = ON`, poi
`segvault-server --mysql-port 3307 --replica-of sorgente:3306 DIR` (password in `SEGVAULT_REPLICA_PASSWORD`) applica le
sue modifiche e ricorda la posizione in `DIR/replica.pos`. Il ripristino a un istante (`SET GLOBAL wal_archive = ON`,
`RESTORE FROM 'backup' UNTIL '...'`) e i limiti sono in [docs/replication.md](docs/replication.md).

### Transazioni

```sql
BEGIN;
UPDATE conto SET saldo = saldo - 100 WHERE numero = 1;
SAVEPOINT prima;
UPDATE conto SET saldo = saldo + 100 WHERE numero = 2;
ROLLBACK TO prima;      -- annulla solo la seconda UPDATE (il savepoint resta)
COMMIT;                 -- oppure ROLLBACK
```

Un `SAVEPOINT` con un nome già usato sostituisce il precedente (come in MySQL); in una transazione ce ne possono essere fino a 64.

Il livello di isolamento predefinito è `REPEATABLE READ` come MySQL / MariaDB (`SELECT @@transaction_isolation`):
le `SELECT` della transazione leggono la fotografia presa alla prima di loro, più le modifiche della transazione
stessa, come InnoDB: una seconda lettura vede gli stessi dati e chi scrive non aspetta. Con
`SET [SESSION] TRANSACTION ISOLATION LEVEL READ COMMITTED` ogni lettura vede l'ultima versione confermata (e non
blocca chi scrive). `SERIALIZABLE` tiene invece i lock di lettura fino al `COMMIT` (chi vuole scrivere quelle tabelle
aspetta). Senza `SESSION` vale solo per la prossima transazione.

### Trigger

```sql
CREATE TRIGGER nome {BEFORE | AFTER} {INSERT | UPDATE [OF colonne] | DELETE} ON tabella
[FOR EACH ROW | FOR EACH STATEMENT]
[WHEN (condizione su NEW / OLD)]
BEGIN
    istruzione; ...      -- INSERT, UPDATE, DELETE, SELECT,
                         -- SET NEW.colonna = valore (solo BEFORE ... FOR EACH ROW),
                         -- SIGNAL [SQLSTATE '45000'] [SET MESSAGE_TEXT =] 'messaggio',
                         -- IF condizione THEN ... [ELSEIF ... THEN ...] [ELSE ...] END IF
END;

DROP TRIGGER [IF EXISTS] nome;   SHOW TRIGGERS [FROM tabella];
```

`NEW` e `OLD` si usano nel corpo come le colonne di una query esterna (`WHERE id = NEW.conto`). Un trigger può attivarne altri fino a 16 livelli; se fallisce, l'intero statement che lo ha attivato viene annullato. Scattano anche per le righe modificate dalle azioni `CASCADE` / `SET NULL` / `SET DEFAULT` delle chiavi esterne.

### Stored procedure e funzioni

```sql
CREATE PROCEDURE bonifico(IN da INT, IN a INT, IN importo DECIMAL(8,2), OUT esito VARCHAR(40))
BEGIN
    DECLARE saldo_da DECIMAL(8,2);
    DECLARE EXIT HANDLER FOR NOT FOUND SET esito = 'conto inesistente';
    IF importo <= 0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT = 'importo non valido'; END IF;
    SELECT saldo INTO saldo_da FROM conto WHERE id = da;
    UPDATE conto SET saldo = saldo - importo WHERE id = da;
    UPDATE conto SET saldo = saldo + importo WHERE id = a;
    SET esito = 'ok';
END;
CALL bonifico(1, 2, 30, @esito);   SELECT @esito;

CREATE FUNCTION fattoriale(n INT) RETURNS BIGINT DETERMINISTIC
BEGIN
    DECLARE r BIGINT DEFAULT 1;
    WHILE n > 1 DO SET r = r * n; SET n = n - 1; END WHILE;
    RETURN r;
END;
SELECT nome, fattoriale(cfu) FROM corso WHERE fattoriale(cfu) > 100;

DROP PROCEDURE [IF EXISTS] bonifico;   DROP FUNCTION [IF EXISTS] fattoriale;
SHOW PROCEDURE STATUS;   SHOW FUNCTION STATUS;   SHOW CREATE PROCEDURE bonifico;
```

Nel corpo (anche dei trigger): `DECLARE` di variabili con tipo e `DEFAULT`, `SET`, `SELECT ... INTO`,
blocchi `BEGIN ... END` annidati con etichette, `IF` / `ELSEIF`, `CASE ... END CASE`, cicli `WHILE`,
`REPEAT ... UNTIL`, `LOOP` con `LEAVE` e `ITERATE`, cursori (`DECLARE c CURSOR FOR SELECT ...`, `OPEN`,
`FETCH ... INTO`, `CLOSE`), handler (`DECLARE CONTINUE | EXIT HANDLER FOR NOT FOUND | SQLEXCEPTION |
SQLSTATE '...'`), `SIGNAL` / `RESIGNAL`, `RETURN` (funzioni), `CALL`, `INSERT` / `UPDATE` / `DELETE`,
`CREATE TEMPORARY TABLE`. I parametri sono `IN`, `OUT` o `INOUT` (verso `@variabili` o variabili della
routine che chiama). Una `CALL` è atomica: se un'istruzione fallisce senza un handler, tutte le
modifiche della procedura vengono annullate; il risultato è quello dell'ultima `SELECT`. Una funzione
si usa in qualunque espressione; le variabili della routine valgono come costanti per l'ottimizzatore
(indici). Con gli utenti del server ogni istruzione è controllata con i permessi di chi chiama. Le
routine compaiono nell'albero a sinistra e nel *Database dump*; i dump di MySQL con procedure e
funzioni (Sakila) si importano per intero.

### Eventi pianificati

```sql
CREATE EVENT pulisci_sessioni ON SCHEDULE EVERY 1 HOUR
    DO DELETE FROM sessioni WHERE scadenza < NOW();
CREATE EVENT promemoria ON SCHEDULE AT CURRENT_TIMESTAMP + INTERVAL 1 DAY
    DO INSERT INTO avvisi (testo) VALUES ('fine prova');          -- una volta, poi si toglie da solo
CREATE EVENT report ON SCHEDULE EVERY 1 MONTH STARTS '2027-01-31 06:00:00' ENDS '2027-12-31 23:59:59'
    ON COMPLETION PRESERVE COMMENT 'fine mese'
    DO BEGIN INSERT INTO storico SELECT * FROM conti; DELETE FROM conti WHERE chiuso = 1; END;

ALTER EVENT report DISABLE;   ALTER EVENT report RENAME TO report_mensile ENABLE;   DROP EVENT [IF EXISTS] promemoria;
SHOW EVENTS;   SHOW CREATE EVENT report_mensile;   SELECT * FROM information_schema.EVENTS;
SET GLOBAL event_scheduler = OFF;   -- ON di default, come MySQL 8 (solo gli amministratori lo cambiano)
```

Come in MySQL: `AT` per una volta sola, `EVERY` con `SECOND` … `YEAR` o unità composte (`'1:30' HOUR_MINUTE`),
`STARTS` / `ENDS`, `ON COMPLETION [NOT] PRESERVE` (un evento finito si toglie, o resta disattivato), `ENABLE` /
`DISABLE`. Gli orari sono nell'ora locale del computer, come `NOW()`. Un thread del motore (che parte solo se c'è
almeno un evento) esegue ogni corpo come una procedura: atomico, con i lock e la transazione di una `CALL`, coi
permessi dell'utente che ha creato l'evento (la clausola `DEFINER =` del testo non conta). Un errore nel corpo va
sul log del server e non ferma gli altri eventi; le esecuzioni perse a SegVault spento non si recuperano. Gli eventi
vanno nel *Database dump* e si importano dai dump fatti con `mysqldump --events`. Dentro un corpo (di eventi,
procedure e trigger) le tabelle di un altro database si leggono e si modificano (`INSERT INTO altro.t ...`), coi
permessi su quel database.

### Tipi di dato

| Tipo | Descrizione |
|---|---|
| `INT` / `INTEGER` | 4 byte, con segno |
| `BIGINT` | 8 byte, con segno |
| `FLOAT` / `DOUBLE` | 8 byte, virgola mobile |
| `VARCHAR(n)` | Testo fino a `n` caratteri |
| `CHAR(n)` | Testo di `n` caratteri |
| `TEXT` | Testo lungo (fino a 16 MB) |
| `BOOL` / `BOOLEAN` | `TRUE` / `FALSE` (0 / 1) |
| `DATE` | `AAAA-MM-GG`, controllata |
| `DATETIME` | `AAAA-MM-GG HH:MM:SS`, controllata |
| `BLOB` | Dati binari |
| `DECIMAL(p, s)` | Numero decimale **esatto** fino a 65 cifre (come MySQL: `0.10 + 0.20 = 0.30` è vero, `SUM` e `AVG` non perdono cifre e non usano mai l'esponente; scala del risultato: la maggiore per `+ -`, la somma per `*`, quella del dividendo + 4 per `/`; `ROUND` / `TRUNCATE` esatti). Anche i letterali con la virgola (`0.10`) sono decimali; quelli con l'esponente (`1e5`) sono double |

### Limiti

| Cosa | Limite |
|---|---|
| Database / tabelle per database | nessun limite fisso (liste che crescono; provato con 2 000 tabelle) |
| Colonne / indici / vincoli per tabella | 1024 / 64 / 64 |
| Colonne di una chiave (PRIMARY KEY, UNIQUE, indice) | 16 |
| Viste / procedure / trigger per database | nessun limite fisso |
| Tabelle in una `SELECT` (JOIN) | 61, come MySQL |
| Argomenti di una funzione / valori di una riga `(a, b, …)` | 65 535 |
| Valori per riga di `INSERT … VALUES` / tabelle in `DROP TABLE` e `CHECK TABLE` | 1024 / 65 535 |
| Parametri di una routine e argomenti di `CALL` / variabili di `SELECT … INTO` / di `EXECUTE … USING` | 1024 / 1024 / 65 535 |
| Tabelle bersaglio di `DELETE` / `UPDATE` multi-tabella / database diversi in uno statement | 61 / 64 |
| Espressioni di `ORDER BY`, `GROUP BY`, `PARTITION BY` e `ORDER BY` in `OVER` / di `RETURNING` | 4096 / 1024 |
| Colonne in `MATCH … AGAINST` (come un indice `FULLTEXT` di MySQL) | 16 |
| Lunghezza di un nome | 63 byte |
| Dimensione di una riga salvata | 64 MB: le righe oltre 2 KB vanno in una catena di pagine di overflow; oltre il limite l'`INSERT` / `UPDATE` è rifiutato senza scrivere nulla |
| Un testo | 16 MB (anche i letterali e i risultati di `CONCAT`, `REPLACE`, ...) |
| Savepoint per transazione / livelli di trigger | 64 / 16 |
| Passi di `WITH RECURSIVE` | 1000 (al massimo 1 000 000 di righe) |
| Connessioni contemporanee | HTTP 64 (256 con HTTPS), MySQL 151, SMTP 16 (`--max-http-connections`, `--max-connections`) |
| Testo nell'editor | 16 MB per script (un file più grande non si apre: si esegue o si importa con *Run SQL file*, in streaming) |

### Non supportato

Colonne calcolate `VIRTUAL` (si accettano e vengono salvate come `STORED`), frame `RANGE` con `INTERVAL` di mesi o anni (giorni, ore, minuti, secondi e settimane sì).

---

## API: usare SegVault da siti web e app desktop

SegVault può fare da database per siti web e app desktop in qualsiasi linguaggio con un client HTTP
(browser, Node.js, Python, C#, Java, Go, ...): il **server API** espone il motore come servizio
**HTTP/JSON**. Come il resto del progetto è scritto in C senza dipendenze, per Linux e Windows.
Riferimento completo del protocollo: [`docs/API.md`](docs/API.md). Client pronti: [`clients/`](clients/).

Il server si avvia in due modi:

- **dall'app desktop**, scegliendo *API server* all'avvio (o `segvault --server`): vedi [Pannello del server API](#pannello-del-server-api);
- **senza finestra**, per un server, un container o un servizio di sistema:

```bash
make server                                   # ./segvault-server (make windows: anche segvault-server.exe)
./segvault-server                             # http://127.0.0.1:8484/api/v1, dati in ./data
./segvault-server -p 9000 -d shop dati/       # porta, database predefinito, cartella dati
./segvault-server --static examples/web       # serve anche una web app: http://127.0.0.1:8484/
./segvault-server --static www --php auto --mysql-port 3306   # come XAMPP: sito PHP + database
./segvault-server --cors http://localhost:5173 # una web app su un'altra origine (es. Vite in sviluppo)
./segvault-server -b 0.0.0.0 --token auto     # in rete locale, con un token casuale (stampato all'avvio)
```

| Opzione | Significato |
|---|---|
| `-p, --port N` | porta TCP (default 8484) |
| `-b, --bind ADDR` | indirizzo (default `127.0.0.1`: solo questa macchina); in rete serve un token |
| `-t, --token T` | richiede `Authorization: Bearer T` (anche `SEGVAULT_TOKEN`; `auto` ne genera uno) |
| `--users` | richiede utente e password (HTTP Basic); ogni query ha i permessi dell'utente (`CREATE USER`, `GRANT`: vedi [docs/API.md](docs/API.md#utenti-e-permessi)). Senza utenti e senza `--token`, all'avvio viene stampato un token per creare il primo |
| `-d, --database DB` | database usato se la richiesta non ne indica uno |
| `--cors ORIGIN` | permette le chiamate dal browser da `ORIGIN` (`*` = tutte) |
| `--static DIR` | serve i file di `DIR` fuori da `/api` |
| `--php PATH\|auto` | esegue i file `.php` di `--static DIR` con `php-cgi` (vedi sotto); `auto` lo cerca |
| `--php-fcgi ADDR` | li esegue con un server FastCGI già avviato (php-fpm): `host:porta` o `unix:/run/php/php-fpm.sock` |
| `--php-workers N` | processi `php-cgi`, cioè richieste PHP eseguite insieme (default 4) |
| `--php-version V=PATH` | un'altra versione di PHP oltre a `--php` (ripetibile; quelle in `php/` e sul `PATH` si trovano da sole) |
| `--site-php NOME=V` | versione di PHP del sito `NOME` dato con `--site` (per le cartelle: file `.php-version`) |
| `--site-proc NOME=CMD` | tiene in vita `CMD` con il sito `NOME` (es. `--site app=5173 --site-proc app="npm run dev"`): riavviato se esce, fermato con il server insieme ai suoi figli |
| `--share NOME` | mette il sito `NOME` (o `localhost`) su Internet con un tunnel *quick* di [cloudflared](https://developers.cloudflare.com/cloudflare-one/connections/connect-networks/downloads/) (niente account), per i webhook (pagamenti, OAuth) e il telefono: l'indirizzo `https://...trycloudflare.com` compare nel registro. Passa solo il sito: l'API del database e le pagine di amministrazione rispondono 403 alle richieste del tunnel. **Non funziona dietro Mullvad o un firewall rigido**: il tunnel esce sulla porta 7844 (UDP o TCP) e se è bloccata Cloudflare risponde con l'errore 1033; escludi SegVault dalla VPN (`mullvad-exclude ./segvault`) o consenti la porta 7844 in uscita |
| `--allow-procs` | esegue anche i `"procs"` del `segvault.json` di un progetto, alla prima richiesta (spento: una cartella copiata da altri non deve avviare programmi) |
| `--api-prefix P` | dove sta l'API HTTP (default `/api/v1`; `none` = spenta, resta il protocollo MySQL) |
| `--timeout S` | ferma una richiesta che dura più di `S` secondi (default 30) |
| `--max-body MB` | corpo massimo di una richiesta (default 16) |
| `--backup-dir DIR` | backup automatici in `DIR/segvault-AAAAMMGG-HHMMSS` |
| `--backup-every M` / `--backup-keep N` | minuti fra due backup (default 60) / quanti tenerne (default 7) |
| `--verify-backup DIR` | controlla un backup (0 integro, 1 problemi, 2 non si apre) ed esce |
| `--replica-of HOST[:PORT]` | replica: segue il binlog di un SegVault, MySQL o MariaDB e ne applica le modifiche (password in `SEGVAULT_REPLICA_PASSWORD`; `--replica-user`, `--replica-from FILE:POS`), vedi [docs/replication.md](docs/replication.md) |
| `--audit FILE` | registro delle modifiche (chi, quando, da dove, cosa) |
| `--slow-log FILE` | query lente nel formato del slow log di MySQL |
| `--long-query-time SEC` | soglia delle query lente (predefinito 1, 0 = tutte) |
| `--mysql-port N` | parla anche il protocollo di rete di MySQL sulla porta `N` (vedi sotto) |

**PHP.** Con `--php` la cartella `--static` diventa un sito PHP come la `htdocs` di XAMPP: SegVault
avvia e sorveglia alcuni processi `php-cgi` (FastCGI, uno per richiesta contemporanea; uno che esce
o resta bloccato oltre `--timeout` viene riavviato) e si ferma insieme a loro. `--php auto` cerca
`php-cgi` nella cartella `php/` accanto a `segvault-server` (pacchetto portabile), poi nel `PATH`,
poi in `C:\php`, `C:\xampp\php` o `/usr/bin` (anche la variabile `SEGVAULT_PHP_CGI`). Su Linux va
installato `php-cgi` (Arch: `pacman -S php-cgi`, Debian/Ubuntu: `apt install php-cgi`); su Windows
basta lo zip di [windows.php.net](https://windows.php.net/download/) (contiene `php-cgi.exe`).

**Più versioni di PHP, una per sito.** Le altre versioni installate si trovano da sole: le sottocartelle di
`php/` accanto a SegVault (`php/8.3/php-cgi.exe`, o lo zip estratto così com'è: `php/php-8.2.27-nts-Win32-vs16-x64/`)
e, su Linux, i `php-cgi8.3` / `php-cgi83` del `PATH` (Debian / Ubuntu: `apt install php8.3-cgi`); a mano con
`--php-version 8.3=/percorso/php-cgi`. Un sito usa la versione scritta nel suo file `.php-version` (o nella riga
`php 8.3` di `.tool-versions`, come asdf; per Laravel e Symfony anche nella cartella sopra `public/`), oppure quella
data con `--site-php NOME=8.3`; altrimenti la predefinita. Ogni versione ha i suoi processi, avviati dalla prima
richiesta che la vuole (circa 20 ms) con le stesse impostazioni della predefinita; due siti su versioni diverse
rispondono insieme. Una versione chiesta e non installata usa la predefinita (con una riga nel log).

**Impostazioni per progetto (`segvault.json`).** Un file `segvault.json` nella cartella del sito (o in quella sopra
`public/`, per Laravel e Symfony) sceglie la versione di PHP ed estensioni e impostazioni `php.ini` solo per quel
progetto, senza toccare il `php.ini` degli altri:

```json
{ "php": "8.3", "extensions": ["redis", "intl"], "ini": { "memory_limit": "1G", "display_errors": false } }
```

Ogni combinazione diversa ha i suoi processi, avviati alla prima richiesta e fermati dopo 10 minuti senza richieste
(ripartono alla seguente). Con `--allow-procs` lo stesso file tiene in vita i processi del progetto (dev server, worker
delle code), avviati alla prima richiesta al sito, con l'uscita nel registro (servizio `proc`), riavviati se escono e
fermati con il server: `"procs": [ { "name": "vite", "command": "npm run dev", "port": 5173 }, "php artisan queue:work" ]`. La versione di `segvault.json` vale prima di `.php-version` e dopo `--site-php`. Nomi di
estensioni e chiavi solo con lettere, cifre, `_` e `.`; il resto si salta.

**Xdebug solo quando serve.** Le richieste con il cookie `XDEBUG_SESSION` o `XDEBUG_TRIGGER` (quello che mettono
l'estensione *Xdebug helper* del browser, PhpStorm e VS Code) o con `?XDEBUG_SESSION_START=...` /
`?XDEBUG_TRIGGER` nell'indirizzo vanno a un secondo gruppo di processi della stessa versione, avviato alla prima
che lo chiede, con `xdebug.mode=debug,develop` e `xdebug.start_with_request=trigger`; tutte le altre restano sui
processi senza Xdebug, che non rallentano (solo per le richieste di questo computer: con l'accesso dalla rete
locale gli altri non fermano l'IDE). Non c'è niente da accendere: SegVault trova `php_xdebug-*.dll` /
`xdebug.so` nella cartella `ext/` accanto a `php-cgi` (la DLL di [xdebug.org](https://xdebug.org/download) va
copiata lì), oppure chiede a `php-cgi -m` se il PHP di sistema lo carica (Debian / Ubuntu: `apt install
php8.3-xdebug`). L'IDE ascolta sulla porta 9003 di `localhost`, il valore predefinito di Xdebug 3 (si cambia con
`xdebug.client_port` / `xdebug.client_host` nel `php.ini`). Se per quella versione Xdebug non c'è, la richiesta
risponde lo stesso, senza debugger, con una riga nel log. Un campo `XDEBUG_SESSION` dentro un POST non conta: il
pool si sceglie prima di leggere il corpo.
- `/pagina.php` viene eseguito, anche con `PATH_INFO` (`/api.php/utenti/7`); una cartella apre
  `index.php`, altrimenti `index.html`; `/cartella` senza `/` finale viene reindirizzata.
- **URL "belli"** (WordPress, Laravel, Slim, ...): un percorso che non è un file va a `/index.php`
  con `REQUEST_URI` originale, come `try_files $uri $uri/ /index.php` di nginx.
- **`/api/v1` e il sito:** con PHP acceso solo i percorsi dell'API (`/health`, `/status`, `/query`,
  `/endpoints`, `/sessions`, `/databases`) restano a SegVault; gli altri (`/api/v1/utenti` di
  un'app Laravel) vanno al sito. Per lasciare tutto `/api/v1` all'app: `--api-prefix /_segvault`
  (i client accettano lo stesso prefisso: `new SegVault(url, {prefix: "/_segvault"})`,
  `SegVault(url, prefix="/_segvault")`), oppure `--api-prefix none` se il sito usa solo mysqli / PDO.
- Tutte le variabili CGI (`$_SERVER`), le intestazioni `HTTP_*` (non `Proxy`: falla *httpoxy*),
  ogni metodo (`POST`, `PUT`, `DELETE`, ...) e corpo (form, upload fino a `--max-body`, anche *chunked*); dalla
  risposta `Status:`, `Location:` (redirect), più `Set-Cookie`. Gli avvisi di PHP finiscono nel
  registro delle richieste.
- Senza `--php` un file `.php` non viene **mai** mandato come testo (403): il sorgente contiene le
  password del database.
- Gli script usano il database con `mysqli` / `PDO` sul protocollo MySQL (`--mysql-port 3306`,
  sotto).

```php
<?php // www/index.php
$db = new PDO('mysql:host=127.0.0.1;port=3306;dbname=shop', 'root', '');
foreach ($db->query('SELECT nome, prezzo FROM prodotto') as $r) echo htmlspecialchars($r['nome']), "<br>";
```

**Protocollo MySQL.** Con `--mysql-port 3306` il server accetta anche i driver MySQL, senza
cambiare il codice dell'app: PHP (`mysqli`, `PDO`), Python (`PyMySQL`, `mysql-connector`), Java (JDBC),
Node.js, il client `mysql` e gli strumenti grafici. Ogni connessione è una sessione con il suo
database e la sua transazione; il login usa gli utenti di SegVault (`CREATE USER`, con i loro
permessi), oppure `root` con il token come password. **Password di root (cartelle dei dati nuove):**
al primo avvio su una cartella nuova SegVault genera una password di root (stampata all'avvio, salvata in
`DATI/root-password` leggibile solo da te, copiabile dal pannello Server). Il tuo utente del sistema
entra come prima senza password dove il sistema lo può dire (socket Unix; su Linux anche TCP locale, quindi
`new PDO('mysql:host=127.0.0.1;...', 'root', '')` funziona per te); un altro utente del computer deve darla
(anche all'API HTTP, come `Authorization: Bearer <password>`). Le richieste all'API che vengono da un browser (con
`Origin`, o `Sec-Fetch-Site` diverso da `none`) la vogliono sempre, anche dal tuo utente: altrimenti il JavaScript del
sito alla radice di `localhost` (la cartella web), o un suo plugin, leggerebbe e scriverebbe ogni database con una fetch
della stessa origine. Cruscotto e posta catturata stanno su un'origine a parte, `http://segvault.localhost:PORTA/.segvault/`,
con un accesso da link monouso (vedi `docs/API.md`, *Pagine di amministrazione*). Una cartella di una versione precedente, o
`--open`, resta in modalità aperta: un server locale senza token né `--users` accetta qualunque nome. Le istruzioni di avvio dei driver (`SET NAMES`, `SELECT @@version`,
`SHOW VARIABLES`, ...) hanno una risposta. **Prepared statement lato server** (`mysqli->prepare`,
JDBC `PreparedStatement`, `mysql-connector` con `prepared=True`, PDO senza emulazione): righe in
formato binario con i tipi giusti (interi, decimali, date, `NULL`), anche `send_long_data`; i valori
non diventano mai codice SQL. **Transazioni come in MySQL:** `START TRANSACTION`, `COMMIT` /
`ROLLBACK` (anche `WORK`), e `SET autocommit = 0` (il default di Python e JDBC con
`setAutoCommit(false)`): la prima modifica apre la transazione, che resta aperta fino a `COMMIT` o
`ROLLBACK`; un `COMMIT` senza niente da confermare non è un errore. **Login:** `caching_sha2_password`
(quello dei client MySQL 8 e 9) e, per i client vecchi, `mysql_native_password`, solo per gli utenti creati
con `CREATE USER u IDENTIFIED WITH mysql_native_password BY '...'`. Il primo login di un utente dopo
l'avvio passa la password su TLS (`--https`) o sul socket Unix, altrimenti cifrata con la chiave RSA del
server (PHP `mysqli` / PDO e PyMySQL la chiedono da soli; il client `mysql` vuole `--get-server-public-key`);
i successivi usano l'accesso veloce. Gli utenti creati prima della 1.0.3 devono reimpostare la password
(`ALTER USER u IDENTIFIED BY '...'`).

```php
$db = new mysqli('127.0.0.1', 'anna', 'segreta1', 'shop', 3306);
$st = $db->prepare('SELECT nome, prezzo FROM prodotto WHERE prezzo < ?');
$st->bind_param('d', $max);
$st->execute();
foreach ($st->get_result() as $r) echo $r['nome'], "\n";
```

Ogni istruzione che modifica dati o schema può essere registrata con `--audit FILE` (una riga con
ora, client, utente, database, esito e testo; anche i tentativi rifiutati per mancanza di permessi).

**Come servizio.** Su Linux: [packaging/linux/segvault.service](packaging/linux/segvault.service) per
systemd (avvio automatico, riavvio dopo un errore, backup e audit già configurati; i pacchetti deb, rpm
e AUR lo installano già, poi basta `sudo systemctl enable --now segvault`). Su Windows:
`schtasks /create /tn SegVault /sc onstart /ru SYSTEM /tr "C:\SegVault\segvault-server.exe --users C:\SegVault\data"`
avvia il server all'accensione.

**HTTPS.** Il server parla HTTP; per esporlo su Internet si mette davanti un reverse proxy che
gestisce i certificati, ad esempio [Caddy](https://caddyserver.com) (`caddy reverse-proxy --from
db.example.com --to 127.0.0.1:8484` ottiene il certificato da solo) o nginx. Il server resta su
`127.0.0.1`, raggiungibile solo dal proxy.

Endpoint: `GET /api/v1/health`, `GET /api/v1/status`, `POST /api/v1/query`,
`GET /api/v1/databases`, `GET /api/v1/databases/{db}/tables`, `GET /api/v1/databases/{db}/tables/{t}`,
`GET|POST /api/v1/endpoints/{nome}` e `GET /api/v1/endpoints` (endpoint salvati, sotto).
Tutto il lavoro passa da `POST /api/v1/query`:

```bash
curl -s http://127.0.0.1:8484/api/v1/query -H 'Content-Type: application/json' -d '{
  "database": "shop",
  "sql": "SELECT nome, prezzo FROM prodotto WHERE prezzo < ?",
  "params": [10],
  "rows": "objects"
}'
# {"ok":true,"results":[{"columns":[...],"rows":[{"nome":"pane","prezzo":1.5}],"row_count":1,"time_ms":0.02}],"time_ms":0.05}
```

**Endpoint salvati — un'API senza scrivere backend.** Una query con un nome, salvata nella tabella
`api_endpoints` del database, diventa un URL (come in PocketBase o Supabase):

```sql
CREATE TABLE api_endpoints (name VARCHAR(60) PRIMARY KEY, sql TEXT NOT NULL,
                            access VARCHAR(10) NOT NULL DEFAULT 'token', description VARCHAR(200),
                            definer VARCHAR(64));   -- chi l'ha salvato: lo scrive SegVault
INSERT INTO api_endpoints (name, sql, access) VALUES
  ('prodotti_economici', 'SELECT id, nome, prezzo FROM prodotto WHERE prezzo < :max ORDER BY prezzo', 'public');
```

```js
// da una pagina pubblica, senza token e senza backend:
const r = await fetch("http://127.0.0.1:8484/api/v1/endpoints/prodotti_economici?database=shop&max=10");
const { results } = await r.json();          // results[0].rows = [{ id, nome, prezzo }, ...]
```

I parametri `:nome` vengono dalla query string o da un JSON nel corpo (`POST`) e sono legati in modo
sicuro; lo script è atomico; `public` = chiamabile senza token da qualsiasi sito, `token` = come il
resto dell'API; con gli utenti un endpoint ha i permessi di chi l'ha salvato (`definer`) e `public`
vale solo se l'ha salvato un amministratore. Dettagli in [`docs/API.md`](docs/API.md#endpoint-salvati-unapi-senza-scrivere-backend).
Gli endpoint si creano e modificano con l'SQL o direttamente nella griglia dell'app.

Regole da ricordare, valide per tutti i linguaggi:

- **I dati dell'utente vanno sempre in `params`**, con un `?` nell'SQL: il server li trasforma in
  letterali sicuri (niente SQL injection). Mai concatenare stringhe nell'SQL.
- Più statement separati da `;` in una richiesta danno un risultato ciascuno; con
  `"transaction": true` vengono applicati **tutti o nessuno**.
- Senza sessione ogni richiesta è un'unità chiusa: una transazione lasciata aperta viene annullata a
  fine richiesta, e il database corrente torna quello di prima.
- **Sessioni** (`POST /api/v1/sessions`, poi l'header `X-SegVault-Session`): database, utente e
  transazione restano tra le richieste (`BEGIN` in una, `COMMIT` in un'altra). Mentre una sessione ha
  una transazione aperta le altre richieste aspettano (fino a 10 s, poi HTTP 409); una transazione
  ferma da 30 s viene annullata. Dettagli in [docs/API.md](docs/API.md#sessioni).
- Le richieste di sola lettura (`SELECT`) girano in parallelo tra loro, anche sul protocollo MySQL; uno
  statement che scrive usa il motore da solo, ma uno lungo (un `UPDATE` di milioni di righe) lo lascia alle
  letture in attesa fra una riga e l'altra, e una `SELECT` che legge un'intera tabella lo lascia agli scrittori
  fra una pagina e l'altra, continuando sulla versione del suo inizio (le transazioni aperte invece non
  bloccano nessuno: lock per riga per le scritture per chiave, group commit per i `COMMIT`). `CREATE` /
  `ALTER` / `DROP` aspettano che finiscano le letture lunghe in corso.
  Una richiesta che supera il limite di tempo (default 30 s) viene fermata.
- Una pagina web di un'altra origine può chiamare il server solo se è ammessa (`--cors`, o
  *Web apps: Any origin* nel pannello); le altre ricevono 403 senza che nulla venga eseguito
  (protezione dai siti malevoli aperti nel browser). Curl, Python, C#, Java e Node non ne sono toccati.
- Il cruscotto (`/.segvault/`) e la posta catturata (`/.segvault/mail/`, con l'inoltro) rispondono solo da questo
  computer, a un indirizzo locale (`localhost`, `127.0.0.1`) e non sugli host dei siti (`blog.localhost`, `*.test`):
  una pagina con un dominio che punta a 127.0.0.1 (DNS rebinding) o il codice di terzi di un sito (plugin, pacchetti
  npm) non leggono le email catturate. Anche Xdebug si attiva solo per le richieste di questo computer.
- Tipi in JSON: `INT`/`FLOAT` → numero, `BOOL` → booleano, `NULL` → `null`, il resto (anche
  `DATE`, `AAAA-MM-GG`) → stringa.
- Con colonne qualificate (`p.nome`) la chiave JSON è `"p.nome"`: usa un alias (`p.nome AS nome`).
- I testi (letterali, parametri, risultati di `CONCAT` / `REPLACE` / ...) possono essere lunghi
  fino a 16 MB, una riga fino a 64 MB (le righe grandi vanno in pagine di overflow); oltre,
  l'`INSERT` / `UPDATE` viene rifiutato con un messaggio chiaro e non scrive nulla.

Gli esempi usano lo stesso schema:

```sql
CREATE DATABASE shop;
USE shop;
CREATE TABLE prodotto (id INT PRIMARY KEY AUTO_INCREMENT, nome VARCHAR(60) NOT NULL UNIQUE,
                       prezzo FLOAT NOT NULL CHECK (prezzo >= 0), categoria VARCHAR(20));
CREATE TABLE ordine (id INT PRIMARY KEY AUTO_INCREMENT, prodotto INT NOT NULL REFERENCES prodotto(id),
                     quantita INT NOT NULL CHECK (quantita > 0), giorno DATE NOT NULL);
```

### TypeScript / JavaScript (browser, Node.js 18+, Deno, Bun)

Client: [`clients/segvault.ts`](clients/segvault.ts) (TypeScript) o [`clients/segvault.js`](clients/segvault.js)
(JavaScript): usano solo `fetch`, nessun pacchetto da installare.

```ts
import { SegVault, SegVaultError } from "./segvault";

interface Prodotto { id: number; nome: string; prezzo: number; categoria: string | null }

const db = new SegVault("http://127.0.0.1:8484", { database: "shop" });

// salvare: un INSERT con parametri
await db.run("INSERT INTO prodotto (nome, prezzo, categoria) VALUES (?, ?, ?)", ["pane", 1.5, "cibo"]);

// salvare molti record arrivati dall'app (form, file, API esterna) in un colpo solo, atomico
const nuovi = [{ nome: "latte", prezzo: 1.2, categoria: "cibo" }, { nome: "vino", prezzo: 9.9, categoria: "bevande" }];
await db.transaction(
  "INSERT INTO prodotto (nome, prezzo, categoria) VALUES " + nuovi.map(() => "(?, ?, ?)").join(", "),
  nuovi.flatMap((p) => [p.nome, p.prezzo, p.categoria]),
);

// caricare: righe come oggetti tipizzati
const economici = await db.all<Prodotto>("SELECT * FROM prodotto WHERE prezzo < ? ORDER BY prezzo", [5]);
const uno = await db.get<Prodotto>("SELECT * FROM prodotto WHERE nome = ?", ["pane"]);

// elaborare: le aggregazioni conviene farle fare al database...
const perCategoria = await db.all<{ categoria: string; n: number; medio: number }>(
  "SELECT categoria, COUNT(*) AS n, AVG(prezzo) AS medio FROM prodotto GROUP BY categoria");
// ...e il resto in JavaScript sui dati caricati
const listino = economici.map((p) => `${p.nome}: ${p.prezzo.toFixed(2)} €`);

// aggiornare / cancellare
const cambiati = await db.run("UPDATE prodotto SET prezzo = prezzo * 1.1 WHERE categoria = ?", ["bevande"]);

// errori: vincoli violati, SQL errato, ...
try {
  await db.run("INSERT INTO prodotto (nome, prezzo) VALUES (?, ?)", ["pane", 2]);   // UNIQUE
} catch (e) {
  if (e instanceof SegVaultError) console.error(e.message, "statement", e.statement);
}
```

**Da una pagina web** ci sono due strade:
1. la pagina è servita dal server stesso (`--static cartella`) e chiama `/api/v1/...` sulla stessa
   origine: è il caso di [`examples/web/index.html`](examples/web/index.html), un registro spese completo;
2. la web app gira altrove (Vite, React, ...): avvia il server con `--cors http://localhost:5173`.

Per un **sito pubblico** il browser non deve parlare direttamente con il database (chiunque
vedrebbe e userebbe il token): il browser chiama il tuo backend (Node, Python, C#, Java, ...),
che usa SegVault con il client del suo linguaggio. Lo stesso vale per un'app **Electron/Tauri**:
le chiamate partono dal processo principale.

### Python

Client: [`clients/segvault.py`](clients/segvault.py), solo libreria standard.

```python
from segvault import SegVault, SegVaultError

db = SegVault("http://127.0.0.1:8484", database="shop")

# salvare
db.run("INSERT INTO prodotto (nome, prezzo, categoria) VALUES (?, ?, ?)", ["pane", 1.5, "cibo"])

# importare record (es. da un CSV) in un'unica transazione
import csv
with open("prodotti.csv", newline="", encoding="utf-8") as f:
    righe = [(r["nome"], float(r["prezzo"]), r["categoria"]) for r in csv.DictReader(f)]
for i in range(0, len(righe), 500):                     # blocchi da 500 righe
    blocco = righe[i:i + 500]
    db.transaction("INSERT INTO prodotto (nome, prezzo, categoria) VALUES "
                   + ", ".join(["(?, ?, ?)"] * len(blocco)),
                   [v for riga in blocco for v in riga])

# caricare: lista di dict
for p in db.all("SELECT nome, prezzo FROM prodotto WHERE prezzo < ? ORDER BY prezzo", [5]):
    print(p["nome"], p["prezzo"])

# elaborare in SQL (join + aggregazione)...
fatturato = db.all("""SELECT p.categoria AS categoria, SUM(p.prezzo * o.quantita) AS totale
                      FROM ordine o JOIN prodotto p ON p.id = o.prodotto
                      WHERE o.giorno >= ? GROUP BY p.categoria ORDER BY totale DESC""", ["2026-01-01"])

# ...o in Python, ad esempio con pandas
import pandas as pd
df = pd.DataFrame(db.all("SELECT * FROM prodotto"))
print(df.groupby("categoria")["prezzo"].describe())

try:
    db.run("INSERT INTO ordine (prodotto, quantita, giorno) VALUES (?, ?, ?)", [999, 1, "2026-11-10"])
except SegVaultError as e:                              # chiave esterna violata
    print("rifiutato:", e)
```

### C# (.NET 6+)

Nessun pacchetto: `HttpClient` e `System.Text.Json` sono nella libreria standard.

```csharp
using System.Net.Http.Json;
using System.Text.Json;
using System.Text.Json.Serialization;

public record Prodotto(int Id, string Nome, double Prezzo, string? Categoria);

public class SegVaultException(string message, int? statement) : Exception(message)
{
    public int? Statement { get; } = statement;
}

public class SegVault(string url, string database, string? token = null)
{
    static readonly JsonSerializerOptions Json = new() { PropertyNameCaseInsensitive = true };
    readonly HttpClient http = new() { BaseAddress = new Uri(url) };

    record Request(string Sql, object?[] Params, string Database, bool Transaction, string Rows);
    record Error(string Message, int? Statement);
    record Result(JsonElement[]? Rows, int? RowsAffected);
    record Response(bool Ok, Result[] Results, Error? Error);

    async Task<Result[]> Send(string sql, object?[] args, bool transaction)
    {
        using var req = new HttpRequestMessage(HttpMethod.Post, "/api/v1/query")
        {
            Content = JsonContent.Create(new Request(sql, args, database, transaction, "objects"),
                options: new JsonSerializerOptions { PropertyNamingPolicy = JsonNamingPolicy.CamelCase })
        };
        if (token != null) req.Headers.Authorization = new("Bearer", token);
        using var res = await http.SendAsync(req);
        var body = await res.Content.ReadFromJsonAsync<Response>(
            new JsonSerializerOptions(Json) { PropertyNamingPolicy = JsonNamingPolicy.SnakeCaseLower });
        if (body is null || !body.Ok)
            throw new SegVaultException(body?.Error?.Message ?? $"HTTP {(int)res.StatusCode}", body?.Error?.Statement);
        return body.Results;
    }

    // righe dell'ultimo statement convertite nel tipo T (le colonne diventano proprietà)
    public async Task<List<T>> All<T>(string sql, params object?[] args)
    {
        var results = await Send(sql, args, false);
        return results.Length == 0 || results[^1].Rows is null ? new()
             : results[^1].Rows!.Select(r => r.Deserialize<T>(Json)!).ToList();
    }

    public async Task<int> Run(string sql, params object?[] args) =>
        (await Send(sql, args, false)) is { Length: > 0 } r ? r[^1].RowsAffected ?? 0 : 0;

    public Task<Result[]> Transaction(string sql, params object?[] args) => Send(sql, args, true);
}
```

```csharp
var db = new SegVault("http://127.0.0.1:8484", "shop");

// salvare
await db.Run("INSERT INTO prodotto (nome, prezzo, categoria) VALUES (?, ?, ?)", "pane", 1.5, "cibo");

// salvare una lista di oggetti dell'app, atomicamente
var nuovi = new[] { new Prodotto(0, "latte", 1.2, "cibo"), new Prodotto(0, "vino", 9.9, "bevande") };
await db.Transaction(
    "INSERT INTO prodotto (nome, prezzo, categoria) VALUES " + string.Join(", ", nuovi.Select(_ => "(?, ?, ?)")),
    nuovi.SelectMany(p => new object?[] { p.Nome, p.Prezzo, p.Categoria }).ToArray());

// caricare in oggetti tipizzati
List<Prodotto> economici = await db.All<Prodotto>("SELECT * FROM prodotto WHERE prezzo < ?", 5);

// elaborare: in SQL o con LINQ
var medie = await db.All<JsonElement>("SELECT categoria, AVG(prezzo) AS medio FROM prodotto GROUP BY categoria");
var piuCaro = economici.MaxBy(p => p.Prezzo);

try { await db.Run("DELETE FROM prodotto WHERE id = ?", 1); }
catch (SegVaultException e) { Console.WriteLine($"errore: {e.Message}"); }   // es. RESTRICT su una FK
```

In un'app desktop (WPF, WinForms, Avalonia, MAUI) si può anche avviare il server insieme all'app con
`Process.Start("segvault-server.exe", "-p 8484 dati")` e chiuderlo all'uscita.

### Java (11+)

`java.net.http.HttpClient` è nella libreria standard; per il JSON serve una libreria, qui
**Jackson** (`com.fasterxml.jackson.core:jackson-databind`).

```java
import com.fasterxml.jackson.databind.*;
import java.net.URI;
import java.net.http.*;
import java.util.*;

public class SegVault {
    private static final ObjectMapper JSON = new ObjectMapper()
            .configure(DeserializationFeature.FAIL_ON_UNKNOWN_PROPERTIES, false);
    private final HttpClient http = HttpClient.newHttpClient();
    private final String url, database, token;

    public SegVault(String url, String database, String token) {
        this.url = url; this.database = database; this.token = token;
    }

    public static class SegVaultException extends RuntimeException {
        public final Integer statement;
        SegVaultException(String msg, Integer statement) { super(msg); this.statement = statement; }
    }

    private JsonNode send(String sql, List<?> params, boolean transaction) throws Exception {
        Map<String, Object> body = new HashMap<>();
        body.put("sql", sql);
        body.put("params", params);
        body.put("database", database);
        body.put("transaction", transaction);
        body.put("rows", "objects");
        HttpRequest.Builder rb = HttpRequest.newBuilder(URI.create(url + "/api/v1/query"))
                .header("Content-Type", "application/json")
                .POST(HttpRequest.BodyPublishers.ofString(JSON.writeValueAsString(body)));
        if (token != null) rb.header("Authorization", "Bearer " + token);
        HttpResponse<String> res = http.send(rb.build(), HttpResponse.BodyHandlers.ofString());
        JsonNode root = JSON.readTree(res.body());
        if (!root.path("ok").asBoolean()) {
            JsonNode e = root.path("error");
            throw new SegVaultException(e.path("message").asText("HTTP " + res.statusCode()),
                                        e.has("statement") ? e.get("statement").asInt() : null);
        }
        JsonNode results = root.get("results");
        return results.size() > 0 ? results.get(results.size() - 1) : JSON.createObjectNode();
    }

    /** righe dell'ultimo statement come oggetti della classe indicata */
    public <T> List<T> all(Class<T> type, String sql, Object... params) throws Exception {
        List<T> out = new ArrayList<>();
        for (JsonNode row : send(sql, Arrays.asList(params), false).path("rows")) out.add(JSON.treeToValue(row, type));
        return out;
    }

    public int run(String sql, Object... params) throws Exception {
        return send(sql, Arrays.asList(params), false).path("rows_affected").asInt();
    }

    public void transaction(String sql, List<?> params) throws Exception { send(sql, params, true); }
}
```

```java
public record Prodotto(int id, String nome, double prezzo, String categoria) {}

SegVault db = new SegVault("http://127.0.0.1:8484", "shop", null);

// salvare
db.run("INSERT INTO prodotto (nome, prezzo, categoria) VALUES (?, ?, ?)", "pane", 1.5, "cibo");

// salvare molti record in una transazione
List<Prodotto> nuovi = List.of(new Prodotto(0, "latte", 1.2, "cibo"), new Prodotto(0, "vino", 9.9, "bevande"));
String values = String.join(", ", Collections.nCopies(nuovi.size(), "(?, ?, ?)"));
List<Object> args = new ArrayList<>();
for (Prodotto p : nuovi) { args.add(p.nome()); args.add(p.prezzo()); args.add(p.categoria()); }
db.transaction("INSERT INTO prodotto (nome, prezzo, categoria) VALUES " + values, args);

// caricare in record Java
List<Prodotto> economici = db.all(Prodotto.class, "SELECT * FROM prodotto WHERE prezzo < ?", 5);

// elaborare: SQL per le aggregazioni, stream per il resto
double totale = economici.stream().mapToDouble(Prodotto::prezzo).sum();
```

### C / C++ (motore incorporato, senza server)

Un'app desktop in C o C++ può linkare direttamente il motore, come si fa con SQLite:
`make lib` produce `libsegvault.a`, l'header è [`src/bridge/db_api.h`](src/bridge/db_api.h).
Esempio in [`docs/API.md`](docs/API.md#incorporare-il-motore-in-unapp-cc-senza-server).

### Python, Node e .NET (motore in-process, al posto di SQLite)

`make so` produce `libsegvault.so`: il motore dentro il processo, senza server e senza porta. Le API sono in
[`bindings/`](bindings/) (Python con ctypes, Node con un addon N-API, .NET con P/Invoke):

```python
from segvault_local import connect
db = connect("dati/")
db.execute("CREATE TABLE IF NOT EXISTS nota (id INT PRIMARY KEY AUTO_INCREMENT, testo TEXT)")
db.execute("INSERT INTO nota (testo) VALUES (?)", ["ciao"])
print(db.execute("SELECT * FROM nota").dicts())
```

Una cartella di dati per processo, una connessione, una chiamata alla volta (vedi [`bindings/README.md`](bindings/README.md)).

### Estensione VS Code

[`editors/vscode/`](editors/vscode/) aggiunge a VS Code un explorer dei database (tabelle, viste, colonne) e
`Ctrl+Enter` per eseguire la query selezionata, con i risultati in una tabella e gli errori segnati sulla riga.
Parla con `segvault-server` via HTTP; il token resta nel portachiavi di VS Code. Installazione nel suo README.

### Siti in tempo reale

Una pagina può seguire delle tabelle. Quando un altro client le cambia (un altro browser, un'app, il PHP del sito,
la riga di comando), la pagina riceve l'evento senza ricaricare. Se un record viene eliminato su un PC, sugli altri
schermi aperti sulla pagina la riga sparisce con una breve dissolvenza.

**1. Includere lo script e iscriversi.** Il server stesso serve lo script, all'indirizzo `/api/v1/live.js`:

```html
<script src="/api/v1/live.js"></script>
<script>
  const live = SegVaultLive.subscribe(['shop.prodotto', 'shop.ordine'], {
    auth: 'Basic ' + btoa('lettore:password-del-lettore'),   // vedi "Permessi" qui sotto
    onChange(ev) {
      // ev = { op: 'I' | 'U' | 'D' | 'T', table: 'shop.prodotto', key: '5' }  oppure  { op: 'reset' }
      if (ev.op !== 'D') ricaricaElenco();     // le righe eliminate le toglie già lo script
    },
    onError(status) { console.warn('aggiornamenti in tempo reale fermi:', status); }  // 400, 401 o 403
  });
  // live.close() smette di ascoltare
</script>
```

Gli eventi portano solo tabella, operazione e chiave, **mai i dati**. Su `I` (inserita), `U` (modificata), `T`
(tabella cambiata, senza chiave) e `reset`, la pagina rilegge i dati con le sue query, con i soliti permessi.
`reset` arriva dopo una riconnessione o quando il server ha perso il conto degli eventi (troppi in poco tempo):
trattalo come "ricarica tutto". Se la connessione cade, lo script si riconnette da solo, aspettando da 1 a 30 s.

**2. Ogni tabella seguita ha bisogno di una chiave.** Serve una `PRIMARY KEY`, oppure una `UNIQUE` su colonne tutte
`NOT NULL`. Senza chiave arriva solo `T` ("la tabella è cambiata"), una sola volta per transazione, e la pagina deve
ricaricare tutto. Lo stesso succede con chiavi più lunghe di 127 byte. Un `UPDATE` che cambia la chiave arriva come
`D` della vecchia più `I` della nuova.

**3. Segnare gli elementi con `data-sv-row`.** Il formato è `db.tabella:chiave`. Su `D` lo script cerca questi
elementi, li anima e li toglie dalla pagina. Il nome della tabella vale senza distinzione tra maiuscole e minuscole,
la chiave deve coincidere esattamente. In PHP:

```php
<?php foreach ($prodotti as $row): ?>
  <tr data-sv-row="shop.prodotto:<?= $row['id'] ?>">
    <td><?= htmlspecialchars($row['nome']) ?></td>
  </tr>
<?php endforeach; ?>
```

Con una chiave composta i valori vanno separati da una virgola, nell'ordine delle colonne della chiave:
`PRIMARY KEY (ordine, riga)` con valori 5 e 2 diventa `data-sv-row="shop.dettaglio:5,2"`. Se i valori della chiave
contengono a loro volta delle virgole, la chiave è ambigua: in quel caso usa una chiave numerica. Puoi togliere un
elemento con la stessa animazione anche da codice, con `SegVaultLive.remove(el)`.

**4. Cambiare l'animazione.** Lo script inserisce il suo stile come *primo* foglio della pagina, quindi ogni regola
del sito lo sovrascrive. Lo script legge la durata dallo stile e toglie l'elemento a transizione (o `animation`)
finita:

```css
.sv-removing { transition: opacity .6s, background-color .6s; background: #fdd; opacity: 0; transform: none; }
/* oppure */
@keyframes via { to { opacity: 0; height: 0; } }
.sv-removing { animation: via .3s forwards; transition: none; }
```

Con "riduci animazioni" attivo nel sistema, l'elemento sparisce subito.

**Permessi.** Ogni tabella riceve eventi solo se l'utente ha `SELECT` su di essa. Una tabella senza permesso
risponde `403` e la pagina non riceve nulla. Se un permesso viene revocato mentre la pagina ascolta, il flusso si
chiude (evento `revoked`, poi `onError(403)`). Sull'indirizzo di un sito l'API chiede sempre una credenziale (il
token del server o un utente). **La password scritta nella pagina è visibile a chiunque la apra.** Crea perciò un
utente dedicato che abbia solo `SELECT` sulle tabelle seguite:

```sql
CREATE USER lettore IDENTIFIED BY 'password-del-lettore';
GRANT SELECT ON shop.prodotto TO lettore;
GRANT SELECT ON shop.ordine TO lettore;
```

**Query reattive.** Invece di ricaricare a mano dopo ogni evento, la pagina può iscriversi a una `SELECT` e
ricevere il risultato già aggiornato: subito all'apertura, poi ogni volta che cambia.

```html
<script src="/api/v1/live.js"></script>
<script>
  const chat = SegVaultLive.query('SELECT id, autore, testo FROM chat.messaggio WHERE stanza = ? ORDER BY id', {
    params: [3], rows: 'objects', auth: 'Basic ' + btoa('lettore:password-del-lettore'),
    onResult(r) {                  // la stessa risposta di /api/v1/query
      if (!r.ok) return console.warn(r.error.message);
      disegna(r.results[0].rows);  // [{ id: 1, autore: 'anna', testo: 'ciao' }, ...]
    },
    onError(status, testo) { console.warn(status, testo); }   // 400 (non è una SELECT), 401, 403
  });
  // chat.close() smette di ascoltare
</script>
```

Il corpo è quello di `/api/v1/query` (`sql`, `database`, `params`, `rows`) mandato con `POST /api/v1/live`, senza
`cursor`, `max_rows` o `transaction` (per limitare le righe usa `LIMIT`). Il server accetta solo letture (`SELECT` o
`WITH … SELECT`, anche più di una separate da `;`) e le esegue con i permessi dell'utente, come `/query`. Rilancia la
query dopo ogni `COMMIT` su una tabella nominata nel testo, al più una volta ogni 100 ms, e manda `event: result`
solo se il risultato è diverso dal precedente. Limiti: una vista o una funzione che legge altre tabelle non fa
ripartire la query (nomina le tabelle nella query o segui la vista con `subscribe`); `CREATE`/`ALTER`/`DROP` non la
fanno ripartire; i flussi contano nei 32 dello stesso server.

**Cosa non risolve.** Il tempo reale restringe la finestra dei conflitti, ma non la chiude. Due "elimina" premuti
nello stesso istante su due PC arrivano comunque entrambi al server. Il secondo `DELETE` trova 0 righe e non genera
eventi: il sito deve controllare le righe toccate (`affected_rows` / `rowCount()`) e mostrare "già eliminato"
invece di un errore. Altri limiti:
- la `ROLLBACK` (anche verso un `SAVEPOINT`) non manda nulla;
- `CREATE`/`ALTER`/`DROP`/`TRUNCATE` non mandano eventi;
- il servizio non è raggiungibile da un tunnel pubblico (*Condividi*): lì l'API risponde `403`;
- un server tiene aperti al massimo 32 flussi alla volta (oltre risponde `503`, e lo script riprova);
- ogni pagina può seguire al massimo 16 tabelle.

### Quale modalità scegliere

| Scenario | Come |
|---|---|
| Provare o sviluppare sul proprio computer | `segvault` → *API server* (pannello con il registro delle richieste) |
| Sito pubblico che legge dati, senza backend | endpoint salvati `public` |
| Sito statico + database, come con XAMPP | `segvault` → *API server* → *Web folder* (o `segvault-server --static cartella/`) |
| Sito PHP + database, come con XAMPP | `segvault-server --static www/ --php auto --mysql-port 3306` |
| Sito / web app che gira sulla stessa macchina | `segvault-server --static app/` (stessa origine) |
| Frontend su un'altra origine (sviluppo) | `segvault-server --cors http://localhost:5173` |
| Sito pubblico | browser → tuo backend → `segvault-server` su `127.0.0.1` |
| App desktop in C#, Java, Python, Electron | il server avviato insieme all'app (porta locale) |
| App desktop in C/C++ | `libsegvault.a`, nessun processo in più |
| Script o app in Python, Node, .NET | `libsegvault.so` + [`bindings/`](bindings/), nessun processo in più |
| Server in rete locale | `segvault-server -b 0.0.0.0 --token ...`, meglio dietro un proxy HTTPS |
| Container (Docker, Podman, Kubernetes) | il `Dockerfile` del repository, vedi sotto |

### Pacchetti

Ogni release allega, oltre agli archivi, i pacchetti per i gestori dei sistemi (`make packages`, script [tools/make_packages.sh](tools/make_packages.sh)):

| Sistema | File della release | Installazione |
|---|---|---|
| Debian, Ubuntu (glibc 2.38+) | `segvault-server_X.Y.Z_amd64.deb` (solo server), `segvault_X.Y.Z_amd64.deb` (app) | `sudo apt install ./segvault-server_*.deb` |
| Fedora, RHEL, openSUSE | `segvault-server-X.Y.Z-1.x86_64.rpm`, `segvault-X.Y.Z-1.x86_64.rpm` | `sudo dnf install ./segvault-server-*.rpm` |
| Arch | [packaging/aur/PKGBUILD](packaging/aur/PKGBUILD) (compila dal tag) | `makepkg -si` nella cartella |
| Windows | `segvault.scoop.json`, `winget-manifests.zip` | `scoop install segvault.scoop.json` |
| Container | `ghcr.io/supmatz/segvault:X.Y.Z` e `:latest` | `docker pull ghcr.io/supmatz/segvault` |

Il pacchetto del server installa `/usr/bin/segvault-server` e il servizio systemd ma non lo avvia: `sudo systemctl enable --now segvault`, poi `journalctl -u segvault` mostra il token del primo utente. Il servizio gira con un utente dinamico (`DynamicUser`), tiene i dati in `/var/lib/segvault` e ascolta solo su `127.0.0.1` (HTTP 8484, MySQL 3306); per cambiare le opzioni `sudo systemctl edit segvault`. Il pacchetto dell'app aggiunge `segvault`, la voce nel menu e l'icona, e dipende da quello del server. CI installa a ogni push il deb su Ubuntu (avvio con systemd e `/healthz`) e l'rpm su Fedora.

### Container: Docker, Podman, Kubernetes

Il `Dockerfile` alla radice costruisce un'immagine con il solo `segvault-server` (Debian slim, utente non root 10001, dati nel volume `/data`, MySQL su 3306 e HTTP su 8484). Podman usa lo stesso file.

```bash
docker build -t segvault .            # oppure: podman build -t segvault .
docker run -d --name segvault -p 3306:3306 -p 8484:8484 -v segvault:/data \
  -e SEGVAULT_ROOT_PASSWORD='una-password-lunga' segvault
mysql -h 127.0.0.1 -uroot -p           # oppure PDO / mysqli / Prisma con mysql://root:...@host:3306/db
```

- **Il secret.** `SEGVAULT_ROOT_PASSWORD` è la password di `root` (MySQL) e il Bearer dell'API HTTP; `SEGVAULT_TOKEN` un token dell'API. Le varianti `SEGVAULT_ROOT_PASSWORD_FILE` e `SEGVAULT_TOKEN_FILE` lo leggono da un file (Docker secrets, Secret di Kubernetes): l'a capo finale viene tolto, un file che manca o è vuoto ferma il server con il codice 2. Senza nessun secret l'immagine non parte: non ascolta mai in rete senza credenziali. Dall'esterno del container la password è sempre richiesta, anche all'API HTTP.
- **Le probe.** `GET /api/v1/healthz` (il processo risponde) e `GET /api/v1/readyz` (il motore accetta query, 503 se non è pronto o si sta fermando) non vogliono credenziali; l'immagine ha già un `HEALTHCHECK` su `/readyz`.
- **L'arresto.** `docker stop` e Kubernetes mandano SIGTERM: il server chiude le connessioni, scrive il checkpoint ed esce con 0.
- **Kubernetes.** [`docs/kubernetes/segvault.yaml`](docs/kubernetes/segvault.yaml) è un esempio con StatefulSet (una sola replica: i file dei dati hanno un solo scrittore), PersistentVolumeClaim, la password da un Secret montato come file e le probe. La CI costruisce l'immagine a ogni push e ne prova avvio, password, MySQL, arresto e riavvio con i dati.

---

## Architettura

```
┌──────────────────────────────────┐   ┌──────────────────────────────────────┐
│ App desktop (src/widgets)        │   │ Siti web e app (TS/JS, Python, C#,   │
│ editor SQL · explorer · risultati│   │ Java, ...) — clients/                │
│ scelta iniziale · pannello server│   └──────────────────┬───────────────────┘
│ platform.h: win32.c │ xlib.c     │                      │ HTTP/JSON
└───────────────┬──────────────────┘   ┌──────────────────▼───────────────────┐
                │                      │ Server API (src/server)              │
                │                      │ HTTP/1.1, thread per connessione,    │
                │                      │ parametri ?, token, CORS, timeout    │
                │                      └──────────────────┬───────────────────┘
                │  db_api.h — unico punto di contatto con il motore (anche per libsegvault.a)
┌───────────────▼─────────────────────────────────────────▼───────────────────┐
│ SQL: lexer e parser a discesa ricorsiva scritti a mano (src/query)          │
├──────────────────────────────────────────────────────────────────────────────┤
│ Executor: sorgenti → filtri anticipati → hash join → WHERE → GROUP BY/HAVING │
│ → finestre → DISTINCT → ORDER BY/LIMIT → colonne; vincoli e trigger:         │
│ modifiche calcolate, controllate, poi scritte; indici in memoria             │
├──────────────────────────────────────────────────────────────────────────────┤
│ Storage: heap file a pagine da 4 KB + free-space map, buffer pool CLOCK      │
├──────────────────────────────────────────────────────────────────────────────┤
│ Write-Ahead Log: BEGIN · COMMIT · ROLLBACK · SAVEPOINT · CHECKPOINT · redo/undo│
├──────────────────────────────────────────────────────────────────────────────┤
│ File I/O (pread / pwrite, fsync; equivalenti Win32 in platform_compat.h)     │
└──────────────────────────────────────────────────────────────────────────────┘
```

Il sistema grafico è astratto da [`platform.h`](src/platform/platform.h): i widget usano solo quell'interfaccia e non toccano mai `<windows.h>` o `<X11/Xlib.h>`. App desktop, server e libreria parlano con il motore solo tramite [`db_api.h`](src/bridge/db_api.h), che serializza le chiamate con un mutex.

### Widget

Ogni widget estende `Widget` mettendolo come **primo campo** della propria struct — il modo C di emulare l'ereditarietà:

| Widget | File | Descrizione |
|---|---|---|
| `Widget` | `widget.h` / `widget.c` | Struct base con vtable (`draw`, `handle_event`, `destroy`) |
| `Button` | `button.h` / `button.c` | Pulsante con icona, testo e scorciatoia; primario, secondario, ghost |
| `Label` | `label.h` / `label.c` | Testo non interattivo, allineamento L/C/R |
| `TextBox` | `textbox.h` / `textbox.c` | Editor SQL multilinea: highlighting, ricerca/sostituzione, autocompletamento, annulla/ripeti |
| `LineEdit` | `line_edit.h` / `line_edit.c` | Campo a riga singola (trova, vai alla riga, percorsi, porta del server) |
| `TableView` | `table_view.h` / `table_view.c` | Griglia dei risultati: ordinamento, filtro, copia, export |
| `TreeView` | `tree_view.h` / `tree_view.c` | Explorer degli oggetti del database |
| `Scrollbar` | `scrollbar.h` / `scrollbar.c` | Scrollbar verticale/orizzontale |
| `Panel` / `Splitter` | `panel.*`, `splitter.*` | Contenitore; divisore ridimensionabile |
| *(finestra)* | `window.h` / `window.c` | Layout dell'editor, menu, impostazioni, esecuzione in background |
| *(schermate)* | `server_view.h` / `server_view.c` | Scelta iniziale e pannello del server |
| *(utenti)* | `users_view.*`; `src/bridge/auth.*` | Pannello Users & permissions; utenti, password, `GRANT` e controllo dei permessi nel motore |
| *(immagini)* | `png_write.h` / `png_write.c` | Encoder PNG senza librerie (deflate con LZ77 e Huffman fisso) |
| *(import MySQL)* | `src/app/mysql_import.*` | Lettura in streaming degli script e dei dump di MySQL / MariaDB (`DELIMITER`, commenti versionati, `SET` di sessione) |
| *(import / dump)* | `src/app/sql_import.*`, `src/app/sql_dump.*` | Import di un file SQL di qualunque dimensione a blocchi da 1 MB; dump di un database scritto a blocchi (GUI e `segvault-server --import` / `--dump`) |
| *(strumenti)* | `db_tools.h` / `db_tools.c` | Ricerca in tutto il database e panoramica delle tabelle |
| *(designer)* | `table_design.*`, `table_designer.*` | Struttura di una tabella e SQL che la realizza (`CREATE` / `ALTER`); il modulo del designer |
| *(griglia)* | `grid_edit.h` / `grid_edit.c` | SQL per modificare i dati nella griglia dei risultati |
| *(tema)* | `theme.h` / `theme.c` | Temi e palette, testo con ellissi, icone vettoriali antialiasing |
| *(SQL)* | `sql_text.h` / `sql_text.c` | Divisione degli statement, statement sotto il cursore, parole per highlighting e completamento, formattatore |

---

## Affidabilità e test

```bash
make test          # tutti i test
make test-asan     # gli stessi con AddressSanitizer + UndefinedBehaviorSanitizer (anche i memory leak)
make test-offline  # le suite del server con la guardia di rete: nessuna connessione fuori dal loopback
```

| Suite | Controlli | Cosa verifica |
|---|---:|---|
| `test_btree` | 40 011 | B+Tree sotto stress contro un modello di riferimento: inserimenti, aggiornamenti, cancellazioni e scansioni ordinate, con un buffer pool piccolo che costringe a riscrivere e rileggere le pagine |
| `test_engine` | 131 | Motore: pagine, heap, catalogo, WAL e recovery, import CSV |
| `test_sql` | 3 673 | SQL dall'inizio alla fine: risultati attesi, errori, vincoli, trigger, procedure, eventi (con un orologio finto e il thread vero), viste, transazioni, crash e recovery, testi lunghi, JSON, full-text, 100 transazioni di fila |
| `test_mysql` | 177 | Compatibilità con MySQL: il dialetto delle applicazioni PHP (WordPress, Laravel, ...), funzioni di testo, date, JSON e `REGEXP`, `information_schema` per gli strumenti di amministrazione, funzioni con molti argomenti |
| `test_examples` | 209 | Ogni istruzione di `examples/` si comporta come scritto nei commenti (anche gli errori attesi) |
| `test_server` | 306 | Il server su socket reali, endpoint salvati compresi: JSON, parametri, transazioni, token, CORS, origini non ammesse, keep-alive e pipelining, timeout, concorrenza, file statici, utenti e permessi, audit, protocollo MySQL (login, permessi, errori, più istruzioni, transazioni, livello di isolamento), budget di connessioni separati |
| `test_web` | 72 | Server web come ambiente di sviluppo (anche la porta libera proposta quando una è occupata): siti per nome (virtual host automatici e `--site`), cruscotto, elenco dei file, reverse proxy verso un dev server (con WebSocket), file del formato SegVault mai serviti, `BACKUP TO` che non scrive nelle cartelle servite |
| `test_redis` | 33 | Redis compatibile su socket veri: tipi, scadenze, pipeline, `BLPOP` fra connessioni, `MULTI` / `WATCH`, pub/sub, `EVAL` rifiutato, tetto di memoria, solo 127.0.0.1 |
| `test_mail` | 70 | Cattura delle email: SMTP, archivio (con la conservazione per numero e per spazio), inoltro a un SMTP vero (in chiaro, STARTTLS, TLS, certificato non fidato), MIME, pagine e API web, client `sendmail` e `mail()` di un php-cgi vero (se installato), aggiornamenti in tempo reale (SSE) |
| `test_tls` | 37 | HTTPS e HTTP/2 con curl e la CA locale (saltato senza curl o OpenSSL) |
| `test_php` | 159 | PHP via FastCGI con un php-cgi finto (e quello vero se installato): più versioni di PHP per sito (`.php-version`, `.tool-versions`, `--site-php`, pool alla prima richiesta), Xdebug solo per le richieste col cookie o il parametro (pool gemello, trovato in `ext/` o con `php-cgi -m`), variabili CGI, `PATH_INFO`, `index.php`, URL belli, redirect e cookie, sorgente mai mostrato, processi riavviati dopo un crash o un timeout, richieste in parallelo, php-fpm esterno, prefisso dell'API spostato o spento, corpi *chunked* (anche malformati), sito statico (gzip verificato con `gzip`, `Range`, `304`, `/.well-known`, `404.html`, tipi MIME) |
| `test_grid_edit` | 27 | Modifica dei dati nella griglia: analisi dei risultati, `UPDATE` / `INSERT` / `DELETE` generati ed eseguiti, chiavi composte, join, apici e backslash, letterali di export e dump |
| `test_table_design` | 33 | Designer delle tabelle: SQL `CREATE` / `ALTER` generato, eseguito sul motore e ricaricato dal catalogo |
| `test_schema_model` | 57 | Diagramma dello schema: relazioni dal catalogo, SQL delle azioni eseguito sul motore, posizioni e layout, query builder |
| `test_db_tools` | 19 | Ricerca in tutto il database e panoramica delle tabelle |
| `test_png` | 12 | Encoder PNG: il flusso deflate si decomprime e ridà i dati, chunk e CRC corretti |
| `test_auth` | 134 | Utenti e permessi: istruzioni di gestione, controllo degli statement, eventi coi permessi di chi li crea, password, persistenza (anche GRANT su nomi con spazi dopo un riavvio) |
| `test_sessions` | 358 | Sessioni: stato separato (database, utente, transazione, savepoint, `LAST_INSERT_ID()`), un solo proprietario delle transazioni, lock con nome (`GET_LOCK`) fra sessioni e thread, DDL che aspettano solo chi ha usato le loro tabelle (anche deadlock incrociati), livelli di isolamento (REPEATABLE READ con fotografia), letture lunghe su più tabelle che cedono il motore, letture parallele dentro una transazione, recupero dopo un crash |
| `test_parallel` | 31 | Letture parallele: correttezza, scalabilità, lettori a freddo dopo un riavvio, sottoquery annidate con 512 KB di stack |
| `test_mysql_import` | 62 | Import di un dump di MySQL (anche `--events`): traduzione, lettura in streaming (a pezzi da 1 byte = tutto insieme), import da file con errori, `--force` e annullamento, dump e reimport |
| `test_overflow` | 58 | Righe grandi: pagine di overflow (fino a 64 MB per riga, 16 MB per testo), transazioni, riavvio, crash |
| `test_backup` | 39 | `BACKUP TO`, apertura della copia, ripristino sui dati in uso (con i dati precedenti conservati), righe grandi, viste, procedure e utenti |
| `test_export` | 9 | Export XLSX (zip con CRC giusti, parti XML complete, numeri, testo con caratteri speciali, NULL) e PDF (xref, pagine, testo WinAnsi) |
| `test_durability` | 557 | Guasti iniettati (`write`, `pwrite`, `fsync`, `pread` che falliscono o fermano il processo): `COMMIT` con fsync fallito, log pieno, arresto a ogni scrittura di un `ROLLBACK` e del recupero, recupero di un log grande con poca memoria, pagine danneggiate, catalogo e utenti troncati, `synchronous` |
| `test_h2` | 9 | HTTP/2 a livello di frame: intestazioni malformate, *rapid reset*, PING a raffica |
| `test_decimal` | 10 000 | 10 000 espressioni DECIMAL confrontate con il `decimal` di Python (regole di scala di MySQL): `+ - * /`, `%`, `MOD`, `DIV`, `ROUND`, `FLOOR`, `CEIL`, `ABS`, `CAST`, `SUM` |
| `test_platform` | 20 | Livello X11: metodo di input (XIM) e scala dell'interfaccia (si salta senza display) |
| `test_strbuf` | 13 | Buffer di testo comune: crescita, limite, errore "appiccicoso", overflow di `size_t` |

Ogni suite lavora in una cartella privata creata all'avvio (`mkdtemp` in `$TMPDIR` o `/tmp`) e cancellata alla
fine: due esecuzioni insieme non si disturbano e dopo `make test` non resta nulla (`SV_TEST_KEEP=1` la conserva per
guardarci dentro). L'infrastruttura comune è in `tests/harness.h`.

**Quando una conferma è su disco** (`SET GLOBAL synchronous = ...`, o `--synchronous` del server):

| Modalità | `COMMIT` esplicito | Statement in autocommit | Dopo un crash del processo | Dopo una caduta di corrente |
|---|---|---|---|---|
| `FULL` | fsync prima di rispondere | fsync prima di rispondere | niente perso | niente perso |
| `NORMAL` (predefinita) | fsync prima di rispondere | fsync entro 100 ms | niente perso | si possono perdere gli ultimi 100 ms di autocommit |
| `OFF` | nessun fsync | nessun fsync | niente perso | si perde quanto non ancora scritto da un checkpoint |

Un errore di disco (disco pieno, `fsync` fallito) non viene mai confermato: lo statement riceve l'errore e il motore
smette di accettare modifiche fino al riavvio, quando il recupero riporta l'ultimo stato confermato.

### Nessuna telemetria

SegVault non manda niente fuori dal computer: nessuna statistica d'uso, nessun controllo degli aggiornamenti, nessun
servizio esterno. Le uniche connessioni in uscita sono quelle che configuri tu (il reverse proxy di `--site
app=5173` verso il tuo dev server, un backend `--php-fcgi`, l'inoltro della posta catturata a `--mail-relay` quando
premi *release*) e, su Windows, `get-php.cmd` quando lo lanci per scaricare PHP. I programmi che fai partire tu
(il codice PHP dei siti, i processi di `--site-proc` e di `segvault.json`) fanno quello che fanno: sono tuoi, non di
SegVault. Con `--share` il sito scelto passa da Cloudflare finché il server gira; le richieste che arrivano da un tunnel
(intestazioni `Cf-Connecting-Ip` / `Cf-Ray`, o `X-Forwarded-For` con un indirizzo esterno) non sono mai trattate come
locali, anche se entrano da 127.0.0.1. Redis e la posta catturata ascoltano solo sul computer. È verificato, non solo dichiarato: `make test-offline` esegue le suite del server (HTTP, HTTPS e
HTTP/2, MySQL, SMTP, PHP, sessioni) con una guardia di rete ([`tests/netguard.c`](tests/netguard.c), in
`LD_PRELOAD`) che rifiuta e registra ogni `connect` / `sendto` / `sendmsg` verso un indirizzo che non sia loopback
o un socket Unix, anche dei processi figli (php-cgi), e fallisce se il registro non è vuoto. La CI lo esegue a ogni
modifica.

La CI ([`.github/workflows/ci.yml`](.github/workflows/ci.yml)) compila su Ubuntu con `-D_FORTIFY_SOURCE=2` e fallisce a qualunque warning, esegue `make test`, `make test-asan` e `make test-offline`, e compila per Windows con MinGW-w64. Durante lo sviluppo il motore è stato anche verificato con un fuzzer di SQL mutato e uno di richieste HTTP malformate (sotto ASan), con un confronto dei risultati contro SQLite su centinaia di migliaia di query e modifiche casuali, e con arresti forzati (`kill -9`) durante scritture concorrenti senza perdere nessuna scrittura confermata.

---

## Prestazioni

**Confronto con SQLite** (`make bench`: gli stessi scenari con lo stesso SQL, sullo stesso disco, la migliore
di 3 esecuzioni; valori più alti = meglio; MariaDB, sul protocollo MySQL, è nella tabella successiva). La tabella è
generata da `make bench-readme`; `make bench` la confronta con `bench/baseline.json` e segnala uno scenario
che peggiora di oltre il 15 % rispetto a SQLite misurato nella stessa esecuzione.

<!-- bench:start (generated by bench/compare.py: do not edit by hand) -->
SegVault 1.11.0 · SQLite 3.55.0 (in-process, WAL) · MariaDB: not run · 16 CPUs · scale 1

| Scenario | What is measured | Unit | SegVault | SQLite | SegVault / SQLite |
|---|---|---|---:|---:|---:|
| `bulk_load` | INSERT in blocks of 500 rows, one transaction | rows/s | 732 k | 1,268 k | 0.58× |
| `point_lookup` | SELECT by primary key, SQL text each time | queries/s | 252 k | 217 k | 1.16× |
| `point_lookup_prepared` | the same, prepared once (bound integer) | queries/s | 414 k | 366 k | 1.13× |
| `range_scan` | 1000-row ranges on the primary key | rows/s | 7,923 k | 9,612 k | 0.82× |
| `join_group` | JOIN of both tables + filter + GROUP BY | queries/s | 45.8 | 17.7 | 2.59× |
| `scan_aggregate` | full scan + GROUP BY | queries/s | 75.3 | 29.6 | 2.54× |
| `update_heavy` | UPDATE by primary key, 100 per transaction | updates/s | 67.1 k | 32.5 k | 2.06× |
| `commit_full` | single-row INSERT in autocommit, synchronous = FULL | commits/s | 1.2 k | 1.0 k | 1.19× |
| `commit_normal` | single-row INSERT in autocommit, synchronous = NORMAL | commits/s | 163 k | 32.4 k | 5.03× |
| `commit_off` | single-row INSERT in autocommit, synchronous = OFF | commits/s | 171 k | 46.6 k | 3.68× |
| `commit_full_8` | 8 sessions, single-row INSERT in autocommit each, synchronous = FULL | commits/s | 4.6 k | 1.0 k | 4.45× |
| `commit_full_8_shared` | 8 sessions, single-row INSERT in autocommit into one table, synchronous = FULL | commits/s | 4.4 k | 1.0 k | 4.23× |
| `rollback` | BEGIN; INSERT 10 rows; ROLLBACK on the loaded database | rollbacks/s | 44.1 k | 78.0 k | 0.56× |
| `readers_1` | 1 concurrent readers (point SELECT), own connection each | ops/s | 286 k | 227 k | 1.26× |
| `readers_4` | 4 concurrent readers (point SELECT), own connection each | ops/s | 1,105 k | 695 k | 1.59× |
| `readers_16` | 16 concurrent readers (point SELECT), own connection each | ops/s | 2,424 k | 2,602 k | 0.93× |
| `writers_1` | 1 concurrent writers (point UPDATE, autocommit), own connection each | ops/s | 130 k | 27.7 k | 4.70× |
| `writers_4` | 4 concurrent writers (point UPDATE, autocommit), own connection each | ops/s | 147 k | 19.2 k | 7.67× |
| `writers_4_tables` | 4 concurrent writers (point UPDATE, autocommit), own connection each, one table each | ops/s | 429 k | 30.6 k | 14.02× |
| `cold_start` | close and reopen the loaded database, first query | starts/s | 2.5 k | 2.4 k | 1.04× |
| `cold_lookup` | first primary-key lookup after reopening the database | lookups/s | 67.1 k | 89.7 k | 0.75× |
| `pdo_point_lookup` | PHP PDO over the MySQL protocol, prepared point lookups | queries/s | 33.5 k | n/a | — |
<!-- bench:end -->

**Confronto con MariaDB 10.11** (la versione di XAMPP; `make bench-wire` con `MARIADB_DIR` = un MariaDB estratto
dall'archivio binario): lo stesso client C sul protocollo MySQL, una connessione per thread, stessa durabilità
(`synchronous = FULL` / `innodb_flush_log_at_trx_commit = 1`), 2 dicembre 2026, 16 CPU, NVMe. 100 000 righe
(tutto in memoria, la migliore di 2 esecuzioni) e 5 milioni con 256 MB di cache a testa. Rapporto = SegVault /
MariaDB (latenze e memoria: MariaDB / SegVault).

| scenario | 100 000 righe: SegVault | MariaDB | rapporto | 5 milioni: SegVault | MariaDB | rapporto |
|---|---:|---:|---:|---:|---:|---:|
| caricamento (`INSERT` da 500 righe) | 574 544 righe/s | 234 249 | **×2,45** | 430 607 | 263 774 | **×1,63** |
| ricerca per chiave, 1 connessione | 29 593 q/s | 17 056 | **×1,74** | 26 832 | 8 155 | **×3,29** |
| ↳ latenza p99 | 0,044 ms | 0,073 ms | **×1,66** | 0,048 ms | 0,751 ms | **×15,6** |
| ricerca per chiave, 8 connessioni | 182 814 q/s | 113 669 | **×1,61** | 168 319 | 72 663 | **×2,32** |
| ricerca per chiave, 32 connessioni | 225 492 q/s | 184 928 | **×1,22** | 200 677 | 156 072 | **×1,29** |
| indice secondario `= v ORDER BY id LIMIT 5` | 151 471 q/s | 71 530 | **×2,12** | 118 715 | 66 309 | **×1,79** |
| scansione completa con filtro | 4 420 q/s | 980 | **×4,51** | 76,7 | 8,0 | **×9,59** |
| pagina "WordPress" (12 query, un `UPDATE`) | 1 144 pagine/s | 850 | **×1,35** | 69,3 | 8,0 | **×8,66** |
| ↳ latenza p99 della pagina | 9,3 ms | 16,3 ms | **×1,74** | 150 ms | 1 227 ms | **×8,20** |
| intervallo di 1 000 righe, 8 connessioni | 5,60 M righe/s | 5,43 M | ×1,03 | 5,28 M | 5,26 M | ×1,00 |
| `INSERT` in autocommit, 1 connessione | 803 commit/s | 827 | ×0,97 | 832 | 785 | **×1,06** |
| `INSERT` in autocommit, 8 connessioni | 3 186 commit/s | 3 158 | ×1,01 | 3 197 | 3 023 | **×1,06** |
| `UPDATE` di righe diverse, 8 connessioni | 3 284 /s | 3 230 | ×1,02 | 3 094 | 3 211 | ×0,96 |
| memoria del server (RSS) | 47 MB | 268 MB | **×5,7 meno** | 362 MB | 382 MB | ×1,05 meno |
| spazio su disco | 13 MB | 154 MB | **×11,4 meno** | 350 MB | 661 MB | **×1,9 meno** |

I commit con fsync sono limitati dal disco per entrambi: differenze di pochi punti sono rumore.

**Avvio, memoria e disco** (`python3 -I bench/footprint.py`, 19 dicembre 2026, mediana di 5 esecuzioni, 16 CPU, NVMe;
MariaDB 10.11 dall'archivio binario con le impostazioni predefinite, cioè il database che XAMPP, Laragon, FlyEnv ed
EnvKit installano). SegVault, nello stesso processo, serve anche web, PHP, posta e HTTPS.

| | SegVault (dopo la 2.0.0) | MariaDB 10.11 | rapporto |
|---|---:|---:|---:|
| prima messa in servizio (cartella dati vuota → pronto; MariaDB: `mariadb-install-db` + avvio) | 5,1 ms | 1 451 ms | **×284** |
| avvio con dati esistenti (→ handshake MySQL; SegVault anche HTTP) | 3,0 ms | 79,6 ms | **×26** |
| arresto (SIGTERM → uscita) | 114 ms | 264 ms | **×2,3** |
| memoria a riposo (RSS; OpenSSL si carica al primo client che chiede SSL) | 5,1 MB | 221 MB | **×43 meno** |
| cartella dati appena creata | < 0,1 MB | 113 MB | — |
| eseguibile (senza simboli di debug) | 2,4 MB | 292 MB (`mariadbd`), 1,1 GB l'archivio | **×122 meno** |

Con PHP (php-cgi 8.5, 4 processi): il server resta a 5,3 MB, i processi php-cgi occupano 108 MB (gli stessi di
php-fpm in uno stack nativo); la prima richiesta PHP risponde in 0,8 ms, la prima di un sito su un'altra versione di
PHP (processi avviati in quel momento) in 92,6 ms. Non misurati qui: le GUI Electron di FlyEnv ed EnvKit e i web
server nginx / Apache (non installati su questa macchina).

**Letture e scritture insieme** (sonda con 1 milione di righe, 2 lettori che scansionano la tabella di continuo e
uno scrittore a transazioni brevi; prima = la 1.8.0 senza le cessioni del motore): 19 197 scritture in 2 s con
attesa media 0,10 ms invece di 9 con attesa media 226 ms (**×2 133**), ogni lettura con lo stato di un commit; con
un `UPDATE` di 300 000 righe in corso la lettura per chiave peggiore aspetta 7,5 ms invece di tutto l'`UPDATE`
(~500 ms). Dettagli in [docs/release-notes-v1.8.0.md](docs/release-notes-v1.8.0.md).

**Query tipiche** (`make bench_sql && ./bench_sql 100000`): uno schema universitario con 10.000 studenti, 50 corsi e 100.000 esami (Linux, un core):

| Operazione | Tempo |
|---|---|
| 110.050 `INSERT` (blocchi da 500 righe) | 0,11 s |
| `COUNT(*)` su 100.000 righe | 11 ms |
| `SELECT *` di 100.000 righe (risultato completo) | 37 ms |
| `SELECT * ... ORDER BY` di 100.000 righe | 50 ms |
| `SELECT ... WHERE voto = 30` su 100.000 righe | 5 ms |
| `GROUP BY` + `AVG` su 100.000 righe | 6 ms |
| `ORDER BY ... LIMIT 10` su 100.000 righe | 6 ms |
| join di 2 tabelle (hash join) + filtro | 5 ms |
| join di 3 tabelle + `GROUP BY` | 16 ms |
| `NOT EXISTS` correlata, 10.000 × 100.000 righe | 9 ms |
| divisione relazionale (doppio `NOT EXISTS`) | 18 ms |
| ricerca per chiave primaria | 0,01 ms |
| intervallo sulla chiave primaria (`BETWEEN`, 500 righe) | 0,4 ms |
| funzione finestra con frame `ROWS BETWEEN 2 PRECEDING AND 2 FOLLOWING`, 10.000 righe | 8 ms |
| `UPDATE` / `DELETE` di 2.000 righe con filtro | 10 ms |

Da dove viene la velocità: free-space map dell'heap (un `INSERT` non legge tutta la tabella), buffer pool con tabella hash, log scritto una volta per statement, token e nodi del parser leggeri, scansioni senza allocare le righe scartate dai filtri e righe tenute in un'arena, numeri formattati come testo solo per il risultato, ogni riga del risultato in un solo blocco di memoria della dimensione dei suoi testi, `GROUP BY` e hash join con hash tipizzati, subquery correlate risolte con una ricerca per chiave sulle righe lette una volta sola, `ORDER BY` + `LIMIT` con un heap top-k che calcola le colonne solo delle righe tenute, intervalli trovati con una ricerca binaria sulle chiavi ordinate dell'indice e righe lette in ordine di pagina, frame delle funzioni finestra che scorrono in tempo lineare.

---

## Struttura dei sorgenti

```
SegVaultDB/
├── src/
│   ├── main.c                 # App desktop: avvio, --editor / --server, ciclo degli eventi
│   ├── platform_compat.h      # File I/O, tempo e sleep per Linux e Windows
│   ├── platform/              # Astrazione del sistema grafico
│   │   ├── platform.h         # Interfaccia unica (finestra, eventi, disegno, testo, appunti, thread, browser)
│   │   ├── win32.c            # Windows (Win32 / GDI)
│   │   └── xlib.c             # Linux (Xlib / Xft)
│   ├── widgets/               # Interfaccia (usa solo platform.h e db_api.h)
│   │   ├── window.h / .c      # Editor: layout, menu, impostazioni, esecuzione in background
│   │   ├── server_view.h / .c # Scelta iniziale e pannello del server API
│   │   ├── textbox, line_edit, button, label, table_view, tree_view, scrollbar, panel, splitter, widget
│   │   ├── theme.h / .c       # Temi, palette, icone
│   │   ├── settings.h / .c    # Impostazioni (settings.ini)
│   │   ├── sql_text.h / .c    # Divisione degli statement, highlighting, formattatore
│   │   ├── result_export.*    # Export CSV / TSV / JSON / Markdown / HTML / SQL
│   │   └── csv_import.*       # Import CSV
│   ├── bridge/
│   │   ├── db_api.h / .c      # Unico punto di contatto con il motore (app, server, libsegvault.a);
│   │   │                      # sessioni, lock per statement, letture MVCC
│   │   ├── embed.h / .c       # API C per libsegvault.so (risultati in JSON, per i binding)
│   │   ├── locks.h / .c       # Lock delle tabelle (S / X), attese, rilevamento dei deadlock
│   │   └── auth.h / .c        # Utenti, password, GRANT
│   ├── server/                # Server di sviluppo
│   │   ├── server.h / .c      # Socket, HTTP/1.1, API, siti, cruscotto, servizi, registro
│   │   ├── sql_json.h / .c    # Parametri ? e :nome, risultati in JSON (API e libsegvault.so)
│   │   ├── fastcgi.h / .c     # PHP (php-cgi / php-fpm), PHP senza configurazione
│   │   ├── proxy.h / .c       # Reverse proxy per i dev server (streaming, WebSocket)
│   │   ├── rewrite.h / .c     # .htaccess: mod_rewrite, Require, Options
│   │   ├── cgi.h / .c         # Programmi CGI (Perl, Python, Ruby)
│   │   ├── mail.h / .c        # Cattura delle email: SMTP, MIME, pagina e API, sendmail
│   │   ├── tls.h / .c         # HTTPS con OpenSSL caricato all'avvio, CA locale, certificati SNI
│   │   ├── h2.h / .c          # HTTP/2 (HPACK, controllo di flusso)
│   │   ├── mysql_wire.h / .c  # Protocollo di rete MySQL
│   │   ├── service.h / .c     # --install-service (systemd, launchd, Windows)
│   │   ├── json.h / .c        # Lettura e scrittura JSON
│   │   └── main.c             # segvault-server: opzioni da riga di comando
│   ├── query/                 # SQL: lexer → parser → executor
│   │   ├── lexer.h / .c
│   │   ├── parser.h / .c
│   │   ├── executor.h / .c    # Piani, valutazione, indici in memoria, vincoli, trigger
│   │   └── sqljson.h / .c     # Funzioni JSON: validazione, percorsi, tipo, lunghezza
│   ├── catalog/schema.h / .c  # Catalogo: database, tabelle, colonne, vincoli, viste, trigger
│   ├── storage/               # Pagine e buffer pool
│   ├── table/                 # Heap file e tuple
│   ├── index/btree.h / .c     # B+Tree su pagine
│   └── tx/                    # Transazioni e Write-Ahead Log
├── include/common.h           # Versione, costanti, codici di ritorno
├── clients/                   # Client dell'API: segvault.ts, segvault.js, segvault.py
├── docs/API.md                # Riferimento dell'API HTTP/JSON
├── examples/                  # Script per i corsi e web/ (web app d'esempio)
├── tests/                     # test_engine, test_sql, test_server, test_durability, … e fuzz/
├── bench/                     # suite.c + compare.py (confronto con SQLite, baseline), bench.c (query tipiche)
├── assets/fonts/              # JetBrains Mono e Fira Sans (licenza OFL), inclusi negli eseguibili
├── bin/README.md              # Dove scaricare gli eseguibili (allegati alle release, make dist → dist/)
├── .github/workflows/ci.yml   # CI
└── Makefile
```

### Costanti globali (`common.h`)

| Costante | Valore | Significato |
|---|---|---|
| `SV_VERSION_STR` | `"2.1.1"` | Versione |
| `SV_PAGE_SIZE` | `4096` | Dimensione di una pagina su disco |
| `SV_BUFFER_POOL_CAP` | `1024` | Pagine nel buffer pool se la RAM non si legge (di norma 1/8 della RAM, `--cache-size`) |
| `SV_MAX_DATABASES` | `100000` | Database (liste dinamiche dalla 1.4) |
| `SV_MAX_TABLES` | `1000000` | Tabelle per database |
| `SV_MAX_COLUMNS` | `1024` | Colonne per tabella (chiavi e vincoli sulle prime 256) |
| `SV_MAX_INDEXES` | `64` | Indici per tabella, come MySQL |
| `SV_MAX_NAME_LEN` | `64` | Lunghezza dei nomi |
| `SV_MAX_SQL_LEN` | `65536` | Testo nell'editor e definizione di una vista |
| `SV_DOCS_URL` | README su GitHub | Aperto da *Help › Online documentation* |

---

## Compilazione

```bash
make               # ./segvault (app desktop) e ./segvault-server
make server        # solo ./segvault-server (senza GUI e senza X11)
make lib           # libsegvault.a: il motore da incorporare in un'app C/C++ (header: src/bridge/db_api.h)
make so            # libsegvault.so per i binding in-process di bindings/ (make test-embed li prova)
make test-vscode   # estensione VS Code contro un segvault-server vero
make windows       # segvault.exe e segvault-server.exe (cross-compilazione con MinGW-w64)
make test          # test (vedi Affidabilità e test)
make test-asan     # test con AddressSanitizer + UndefinedBehaviorSanitizer
make bench         # benchmark confrontato con SQLite (tabella + controllo delle regressioni)
make clean
```

**Linux:** servono `gcc`, `make`, `pkg-config` e le librerie di sviluppo di X11 e Xft (`sudo apt install build-essential pkg-config libx11-dev libxft-dev libxrender-dev libfontconfig1-dev` su Debian/Ubuntu, `sudo pacman -S base-devel libx11 libxft` su Arch). Il server e la libreria non hanno bisogno di X11. I font JetBrains Mono e Fira Sans sono in `assets/fonts/` e vengono inclusi negli eseguibili (`src/platform/fonts_embed.c`): su Linux, se l'eseguibile è da solo, vengono copiati una volta in `~/.cache/segvault/fonts`.

**Windows (da Linux):** `sudo apt install mingw-w64` (o `pacman -S mingw-w64-gcc`), poi `make windows`. Gli eseguibili sono statici: basta copiarli insieme alla cartella `assets/`. `segvault.exe` è l'app desktop (scelta iniziale, editor e server), `segvault-server.exe` il server da console. La CI pubblica entrambi come artifact a ogni push.

---

## Documentazione e riferimenti

### 1 · GUI — Win32 (Windows)

Documentazione ufficiale: [learn.microsoft.com/en-us/windows/win32/](https://learn.microsoft.com/en-us/windows/win32/)

| Argomento | Link |
|---|---|
| Creare una finestra | [Window Management](https://learn.microsoft.com/en-us/windows/win32/winmsg/windows) |
| Gestione degli eventi (WndProc) | [Window Procedures](https://learn.microsoft.com/en-us/windows/win32/winmsg/window-procedures) |
| Disegno con GDI | [Windows GDI](https://learn.microsoft.com/en-us/windows/win32/gdi/windows-gdi) |
| Testo e font | [Fonts and Text](https://learn.microsoft.com/en-us/windows/win32/gdi/fonts-and-text) |
| Tastiera / mouse | [Keyboard Input](https://learn.microsoft.com/en-us/windows/win32/inputdev/keyboard-input) · [Mouse Input](https://learn.microsoft.com/en-us/windows/win32/inputdev/mouse-input) |
| Socket (server) | [Winsock](https://learn.microsoft.com/en-us/windows/win32/winsock/windows-sockets-start-page-2) |
| Aprire un indirizzo nel browser | [ShellExecute](https://learn.microsoft.com/en-us/windows/win32/api/shellapi/nf-shellapi-shellexecutea) |

### 2 · GUI — Xlib/X11 (Linux)

Documentazione: [tronche.com/gui/x/xlib/](https://tronche.com/gui/x/xlib/)

| Argomento | Link |
|---|---|
| Connessione al server X | [Opening a Display](https://tronche.com/gui/x/xlib/display/opening.html) |
| Creare una finestra | [XCreateWindow](https://tronche.com/gui/x/xlib/window/XCreateWindow.html) |
| Eventi | [XSelectInput](https://tronche.com/gui/x/xlib/event-handling/XSelectInput.html) · [Event Queue](https://tronche.com/gui/x/xlib/event-handling/manipulating-event-queue/) |
| Disegno | [XFillRectangle](https://tronche.com/gui/x/xlib/graphics/drawing/XFillRectangle.html) · [GC](https://tronche.com/gui/x/xlib/GC/) · [Pixmap](https://tronche.com/gui/x/xlib/pixmap-and-cursor/pixmap.html) |
| Testo antialiasing | [Xft](https://www.x.org/releases/current/doc/man/man3/Xft.3.xhtml) |
| Tastiera / KeySym | [Keyboard Utilities](https://tronche.com/gui/x/xlib/utilities/keyboard/) |
| Chiusura della finestra (WM_DELETE) | [ICCCM §4](https://tronche.com/gui/x/icccm/sec-4.html) |

### 3 · C e POSIX

| Argomento | Link |
|---|---|
| Libreria standard C | [en.cppreference.com/w/c](https://en.cppreference.com/w/c) |
| `pread` / `pwrite` / `fsync` (pagine a un offset preciso, durabilità) | [pread()](https://pubs.opengroup.org/onlinepubs/9699919799/functions/pread.html) · [pwrite()](https://pubs.opengroup.org/onlinepubs/9699919799/functions/pwrite.html) · [fsync()](https://pubs.opengroup.org/onlinepubs/9699919799/functions/fsync.html) |
| Socket e thread (server) | [socket()](https://pubs.opengroup.org/onlinepubs/9699919799/functions/socket.html) · [pthreads](https://pubs.opengroup.org/onlinepubs/9699919799/basedefs/pthread.h.html) |

### 4 · SQL, parser e ottimizzazione

SegVault implementa lexer e parser da zero, senza Flex né Bison.

| Risorsa | Link |
|---|---|
| Lexer scritto a mano | [craftinginterpreters.com — Scanning](https://craftinginterpreters.com/ch04-scanning.html) |
| Parser a discesa ricorsiva | [craftinginterpreters.com — Parsing](https://craftinginterpreters.com/ch06-parsing.html) |
| Grammatica SQL-92 | [SQL 1992 spec (CMU)](http://www.contrib.andrew.cmu.edu/~shadow/sql/sql1992.txt) |
| Dialetto SQLite | [sqlite.org/lang.html](https://www.sqlite.org/lang.html) |
| Selettività di System R | [Selinger et al., Access Path Selection (1979)](https://courses.cs.duke.edu/compsci516/cps216/spring03/papers/selinger-etal-1979.pdf) |
| Hash join | [Hash join](https://en.wikipedia.org/wiki/Hash_join) |

### 5 · Strutture dati e storage

| Struttura | Riferimento |
|---|---|
| **B+Tree** (`src/index/btree.c`) | [Wikipedia — B+Tree](https://en.wikipedia.org/wiki/B%2B_tree) |
| **Buffer pool / CLOCK** | [Page replacement — Clock](https://en.wikipedia.org/wiki/Page_replacement_algorithm#Clock) |
| **Tabelle hash** (indici, hash join, `GROUP BY`, `DISTINCT`) | [Hash table](https://en.wikipedia.org/wiki/Hash_table) |
| **Slotted pages** | [CMU 15-445 — Database Storage](https://15445.courses.cs.cmu.edu/fall2023/slides/03-storage1.pdf) |

### 6 · Write-Ahead Log e recovery

| Risorsa | Link |
|---|---|
| ARIES (1992) | [cs.stanford.edu — ARIES PDF](https://cs.stanford.edu/people/chrismre/cs345/rl/aries.pdf) |
| WAL di SQLite | [sqlite.org/wal.html](https://www.sqlite.org/wal.html) |
| WAL di PostgreSQL | [postgresql.org/docs/current/wal-internals.html](https://www.postgresql.org/docs/current/wal-internals.html) |

### 7 · HTTP e sicurezza (server API)

| Risorsa | Link |
|---|---|
| HTTP/1.1 | [RFC 9112](https://www.rfc-editor.org/rfc/rfc9112) |
| JSON | [RFC 8259](https://www.rfc-editor.org/rfc/rfc8259) |
| CORS | [MDN — CORS](https://developer.mozilla.org/en-US/docs/Web/HTTP/CORS) |
| SQL injection e query parametriche | [OWASP — Query Parameterization](https://cheatsheetseries.owasp.org/cheatsheets/Query_Parameterization_Cheat_Sheet.html) |
| DNS rebinding | [Wikipedia — DNS rebinding](https://en.wikipedia.org/wiki/DNS_rebinding) |

### 8 · Codice di riferimento

| Progetto | Perché è utile | Link |
|---|---|---|
| **SQLite amalgamation** | Un intero DBMS in un file `.c` commentato | [sqlite.org/amalgamation.html](https://www.sqlite.org/amalgamation.html) |
| **CMU 15-445 (BusTub)** | Progetto universitario guidato su storage, indici, esecuzione | [15445.courses.cs.cmu.edu](https://15445.courses.cs.cmu.edu/) |
| **MinGW-w64** | Compilare per Windows da Linux | [mingw-w64.org](https://www.mingw-w64.org/) |

---

## Roadmap

Fatto nella 1.1 (dettagli in [TODO.md](TODO.md)): server di sviluppo completo (PHP, siti per cartella,
proxy, HTTPS + HTTP/2, posta, `.htaccess`, CGI), transazioni concorrenti con MVCC, compatibilità MySQL
provata con WordPress, servizi indipendenti, area di notifica, pacchetti portabili.

Fatto nella 1.1.1: import dei dump classici di MySQL (classicmodels, Northwind, world, Sakila), database in
uso sempre uguale tra albero, Designer e indicatore, finestra *Sfoglia* del sistema per aprire e salvare i file.

Fatto nella 1.2: linguaggio completo delle stored procedure e delle funzioni (variabili, cicli, cursori,
handler, `OUT` / `INOUT`), `@variabili` e operatori di MySQL, `PREPARE` / `EXECUTE`, `LATERAL` / `APPLY`,
`JSON_TABLE` con `NESTED PATH`, `GENERATE_SERIES`, `ROLLUP` / `CUBE` / `GROUPING SETS`, query su più database,
frame `RANGE` per valore, `RETURNING`, `ON CONFLICT`, `MERGE`, colonne calcolate, sequenze, `ALTER TABLE` con
più operazioni, molte nuove funzioni (aggregati statistici, finestra, JSON, testo, date).

Fatto nella 1.3 (correzioni dell'audit del codice, dettagli in [TODO.md](TODO.md)): permessi controllati su
ogni tabella letta o scritta (CTE, subquery in `SET`, `RETURNING`, `JOIN` di `UPDATE` / `DELETE`, trigger,
viste, `information_schema`), endpoint salvati con i permessi di chi li ha salvati, `ROLLBACK` e recupero
che si possono interrompere senza perdere o duplicare righe, errori di disco riportati (mai un `COMMIT` "OK"
non salvato), pagine danneggiate e cataloghi illeggibili rifiutati invece di dare risultati parziali o un
database vuoto, letture parallele senza race, file dei dati del solo proprietario, PHP su socket privato,
HTTP/2 e richieste HTTP più robusti.

Fatto nella 1.4 (dettagli in [TODO.md](TODO.md)): log v2 con CRC e LSN, file dei dati con checksum di
pagina e immagini contro le scritture interrotte (un database della 1.3 si converte all'apertura), checkpoint
anche con transazioni aperte, `ROLLBACK` sulle pagine in memoria; catalogo senza limiti fissi (1 024 colonne,
tabelle e database a piacere) e DDL registrato nel log (1 000 `CREATE TABLE` in 0,3 s invece di 4,4 s);
`UPDATE` sul posto e spazio liberato subito, `VACUUM FULL`; lock con code FIFO e letture `READ COMMITTED`
senza deadlock lettura-poi-scrittura; `DECIMAL` esatti e `BIGINT UNSIGNED` completi; statistiche
(`ANALYZE`) e ordine dei join scelto dal costo; cache delle pagine divisa in partizioni; HTTP/2 con un pool di
thread; correzioni di sicurezza trovate dall'audit dei moduli del server (chiavi TLS, proxy, `.htaccess`,
`REGEXP`, `LIKE`, token del servizio).

Prossimi passi:

1. **SQL** — colonne calcolate `VIRTUAL` (oggi salvate come `STORED`), frame `RANGE` con `INTERVAL` di mesi e anni.
2. **Motore** — indici B+tree su disco (oggi in memoria, ricostruiti al primo uso); esecuzione in streaming
   senza copiare in memoria ogni riga letta; lock sulle righe; indice full-text.
3. **Sviluppo** — installazione di versioni ed estensioni di PHP dal pannello, Node.js e Python gestiti dal pannello, terminale integrato (piano in
   [docs/rfc-servizi-e-php.md](docs/rfc-servizi-e-php.md)).
4. **GUI** — costruttore visuale di query, editor di trigger e viste, interfaccia in italiano.
5. **Portata** — versione macOS nativa, interfaccia web, firma degli eseguibili Windows.

## Licenza

SegVaultDB è software libero con licenza **MIT** ([`LICENSE`](LICENSE)): puoi usarlo, studiarlo, modificarlo e
ridistribuirlo, anche in progetti commerciali, mantenendo l'avviso di copyright. `SELECT @@license` risponde `MIT`.
I componenti di terzi sono elencati in [`NOTICE`](NOTICE): i font in `assets/fonts/` (SIL Open Font License, file
`OFL-*.txt`), OpenSSL caricato a runtime se presente (Apache 2.0) e PHP scaricato da `get-php.cmd` (PHP License),
entrambi non inclusi nei pacchetti. I pacchetti di release contengono `LICENSE`, `NOTICE` e le licenze dei font.

---

<p align="center">
  Senza dipendenze, senza scorciatoie.
</p>
