# SegVaultDB — Engineering Roadmap

## Stato attuale — versione 1.11.0, aggiornato al 2026-12-18

**Revisione 2026-12-12** (architettura + confronto con XAMPP / UniServerZ / Laragon, revisione `0ea8561` + passo 3 di
P1.23 non ancora in commit). Voci nuove: **P0: 0 · P1: 1 · P2: 0 · P3: 4 · P4: 7** (P1.25; P3.17–P3.20;
P4.25–P4.31). Punti "Review 2026-12-12" aggiunti a P1.23, P4.5, P4.6. Matrice e piano in tre release in testa a P4.
2026-12-17: P3.17 chiusa (`db_session_rw.c`), `make check-sizes` di nuovo verde; P1.23 spuntata; stessa tabella: le corsie prendono IX + una striscia di mutex, `writers_4` 147 k op/s = 7,7× SQLite, 1,13× un writer.
2026-12-18: P1.25 chiusa, `writers_4` 300 k op/s = 2,2× un writer, 15× SQLite. P1.24 chiusa: gli alberi su disco sopravvivono a `kill -9`.

**1.11.0** (18 dicembre): note in `docs/release-notes-v1.11.0.md` (P4.26, P4.28, P4.29, P4.30, P4.31 chiuse; P3.19).
**1.10.0** (17 dicembre): note in `docs/release-notes-v1.10.0.md` (P1.14, P1.15, P1.23, P4.4 chiuse; P3.17).
**1.9.0** (11 dicembre): note in `docs/release-notes-v1.9.0.md`.

**1.8.1** (3 dicembre): letture su più tabelle e dentro le transazioni che non fermano né aspettano gli scrittori,
`REPEATABLE READ` con fotografia come InnoDB, una versione di PHP per sito (P4.7, prima parte), cruscotto rifatto,
correzioni della build (la 1.8.0 è uscita senza pacchetti: la build Windows della CI non compilava). Note:
`docs/release-notes-v1.8.1.md`.

## Ordine di lavoro deciso il 2026-12-05 (vale sul piano qui sotto)
1. ~~**P3.15** prove di scala: chiudere (prova lunga con SIGKILL, rapporto in `docs/`).~~ Fatto il 2026-12-06 per quanto si
   può qui (`docs/soak-report.md`, 30 minuti, 22 SIGKILL, 0 violazioni); la prova da 8 ore va su una macchina dedicata.
2. ~~**Sicurezza: origine separata per l'amministrazione**~~ fatto il 2026-12-06 (vedi "Sicurezza"); trovato e annotato
   lì il caso dell'API del database dalla stessa origine del sito alla radice di `localhost`.
3. ~~**Qualità del codice**~~ fatto il 2026-12-06: CR-M11 (logica in `src/app/`, funzioni tipizzate in `db_api.h`), CR-M6
   (nessun file oltre 3 000 righe, funzioni oltre 300 da 11 a 3, controllo nella CI), CR-M2 (tabella delle funzioni di
   MySQL), P3.11 (quattro tetti silenziosi nel codice nuovo), P3.9 (`regex.c`, `sqljson.c`: tre errori silenziosi e un
   crash su stack piccolo). Restano, spostati: CR-M5 va con P1.23 al punto 6 (serve a più scrittori insieme e a
   dividere `arm_exec` / `plan_load` / `lexer_tokenize`); il resto di P3.9 (parser, executor, widget riga per riga) si fa
   quando si tocca quel codice.
4. **Pannello web server nella GUI** (nuova area): creare e aprire un sito con un clic (procedura guidata: cartella o
   modello, nome `.localhost` / `.test`, versione di PHP, database con utente e `.env`, HTTPS), per ogni sito bottoni
   per aprire nel browser e nella cartella, log, PHP, database, condivisione; componenti UI/UX più ricchi. Assorbe le
   parti GUI di P4.7, P4.9 (Quick App), P4.14 (posta), P4.22 (porte).
   **Fatto (2026-12-06), parte offline:** scheda *SITES* e procedura *New site* (progetto in
   `docs/superpowers/specs/2026-12-06-gui-sites-panel-design.md`): modelli statico / PHP / cartella esistente / dev
   server, database con utente e `.env`, versione di PHP per sito (menu della GUI di P4.7), richieste per sito, PHP e
   MySQL accesi quando servono, driver MySQL del PHP di sistema caricati. Verificato a schermo (`SEGVAULT_UI_SCRIPT`) e
   con `curl`. Poi (stesso giorno, chiesti dall'utente) WordPress, Laravel, Symfony e Drupal (P4.9): WordPress verificato da capo a fondo
   (download reale, SHA-1, pagina d'installazione 200 collegata al database); Laravel, Symfony e Drupal con composer create-project. **Resta:** condivisione (P4.12)
   e posta per sito (P4.14) dalla scheda, scelta della cartella con una finestra (oggi il percorso si scrive),
   `.test` (serve il file hosts).
5. **Compatibilità MySQL**: ~~P4.3 (FULLTEXT con indice e ranking)~~ fatto il 2026-12-18, P4.5 (`information_schema`, `SHOW STATUS`), ~~P3.12
   (limiti)~~ fatto il 2026-12-11, CR-B10 (differenze), P3.13 (client in CI), ~~P4.2 (spaziale)~~ funzioni e indice R-tree fatti il 2026-12-11.
6. Poi: `REPEATABLE READ` predefinito, pipeline di firma (P4.18) e aggiornamenti (P4.19), resto del motore (P1.14,
   P1.15, CR-M5 → P1.23, P4.4), GUI in italiano e accessibilità, macOS.

## Piano per finire (scritto il 2026-12-03, da spuntare man mano)

Tre traguardi: **(A)** database pronto per la produzione con dati grandi e molti utenti, **(B)** prodotto migliore di
XAMPP / Laragon / FlyEnv / EnvKit / Herd, **(C)** pronto da distribuire. Ogni riga rimanda alla voce completa sotto
(dove, perché, cosa fare, quando è fatta). Ordine consigliato: prima la fase 0 (veloce e visibile), poi A e B in
parallelo, C alla fine.

### Fase 0 — veloci (1-2 sessioni)
- [x] **P4.8** Xdebug solo per le richieste che lo chiedono (cookie / parametro `XDEBUG_SESSION` → pool con Xdebug)
- [x] **P4.14** posta: pannello nella GUI, una casella per sito, inoltro a un SMTP vero, conservazione per dimensione, controlli HTML e link (fatto 2026-12-18)
- [x] **P4.22** porte occupate: proporre la prima libera e cambiarla dal pannello, .env e wp-config.php seguono la porta MySQL, chiudere il vecchio SegVault che la tiene
- [x] **P1.22** DDL con lock per tabella: oggi anche `CREATE TABLE` aspetta ogni transazione aperta (nuova)
- [x] **P3.13** client oltre PHP nella CI: `mysql`, `mysqldump`, Node `mysql2`, Python, JDBC, Adminer, phpMyAdmin
      (resta togliere `continue-on-error` dal job `compat` quando è verde su main)
- [x] **P3.16** manutenzione della CI e dei benchmark: baseline di `make bench` (è della 1.3.0), PR di Dependabot che
      fallisce, release 1.8.0 senza pacchetti (nuova)

### Fase A — motore per la produzione (i 6 punti)
- [x] **P1.18** lock di riga completi: chiavi primarie su più colonne, `FOR UPDATE` / `FOR SHARE` per righe, DELETE
      con UNIQUE oltre la chiave
- [x] **CR-M5** stato del motore in una struttura invece di ~100 globali (prerequisito di P1.23; Task 1, 2, 3 completati;
      2026-12-11 tolto il mutex da `engine_state_default()`, che dimezzava le letture concorrenti)
- [x] **P1.23** più scrittori insieme nel motore: corsie di scrittura per gli UPDATE in autocommit, 4 scrittori su tabelle diverse 3,2× uno (2026-12-12; casella spuntata il 2026-12-17 con P3.17 chiusa)
- [x] **P1.15** alberi degli indici aggiornati dalle scritture (2026-12-12: il checkpoint fonde l'overlay nell'albero
      copy-on-write, 17 pagine scritte invece di ricostruire; intervalli, `ORDER BY … LIMIT` e `MIN` / `MAX` usano
      l'albero anche dopo le scritture, anche su testi e date)
- [x] **P1.24** dopo un arresto non pulito gli alberi delle tabelle scritte dall'ultimo checkpoint restano: il recupero
      rifà l'overlay dal log, la prima ricerca dopo `kill -9` legge 2 pagine (2026-12-18)
- [x] **P1.14** esecuzione in streaming anche per join, ordinamenti e raggruppamenti grandi (join verso aggregati e
      LIMIT, `ORDER BY … LIMIT` senza indice fatti il 2026-12-05; `ORDER BY` senza LIMIT a ordinamento esterno il 2026-12-11,
      finestre e lettura condivisa del buffer pool il 2026-12-12; resta aperto solo il join su disco a partizioni)
- [x] **P2.16** connessioni: budget per servizio, una connessione inattiva costa ~64 KB invece di ~250 (il ciclo di
      eventi non serve: misurato il 2026-12-05), limite MySQL nelle Impostazioni della GUI
- [~] **P3.15** prove di scala: 100 milioni di righe, ore di carico misto, centinaia di connessioni, crash a caso (nuova;
      `bench/soak.c` fatto il 2026-12-05, ha trovato due blocchi scritture/letture, corretti)
- [x] **P4.4** binlog, replica, ripristino a un istante (chiusa il 2026-12-12)

### Fase B — prodotto
- [x] **P4.11** Redis compatibile nel processo (cache, sessioni e code di Laravel; object cache di WordPress)
- [x] **P4.10** processi del progetto avviati col sito (`npm run dev`, `queue:work`, `schedule:work`)
- [x] **P4.24** pool di PHP per configurazione (versione + estensioni + ini) e manifest `segvault.json` (nuova)
- [x] **P4.7** seconda metà: installazione verificata delle versioni di PHP, menu della versione per sito nella GUI,
      `get-php.cmd` con hash
- [x] **P4.9** Quick App: WordPress, Laravel, Symfony, Drupal con database e `.env` pronti
- [x] **P4.12** tunnel pubblico per webhook e telefono
- [x] **P4.13** migrazione da XAMPP / Laragon / UniServerZ (siti, php.ini e database)

### Fase C — distribuzione
- [ ] **P4.18** eseguibili firmati, SBOM, provenienza (serve un certificato: decisione)
- [ ] **P4.19** aggiornamenti automatici (motore, GUI, runtime PHP)
- [x] **P4.15** GUI in italiano (fatto il 2026-12-18: tutti i testi visibili, controllo `tests/i18n_lint.py` in `make test`), poi **P4.16** accessibilità (lettori di schermo)
- [x] **P4.23** zero telemetria dimostrata da un test (fatto il 2026-12-11: anche la GUI)
- [x] **P4.24** GUI senza terminale: pannello *Strumenti* (PHP, Composer, Node.js, Git, VS Code: trovati o no, versione, pagina di download, comando del gestore di pacchetti), PHP scaricato con un clic su Windows, avviso "PHP non installato", *Apri in VS Code* sulle schede, link a WordPress / Laragon / XAMPP (fatto il 2026-12-11)
- [ ] **P4.17** macOS (prima il server, poi la GUI)

### Dopo (nicchia o qualità del codice)
- Compatibilità SQL: ~~P4.1 (EVENT)~~ fatto il 2026-12-04, ~~P4.2 (spaziale)~~ fatto il 2026-12-11, ~~P4.3 (FULLTEXT con indice e ranking)~~ fatto il 2026-12-06, P4.5 (information_schema),
  P3.12 (limiti), ~~CR-B10 (differenze)~~ fatto il 2026-12-06.
- Codice: CR-M2 (funzioni cercate per nome a ogni riga), CR-M6 (`select.c`, `server.c`, `window.c` oltre le 3 000
  righe), CR-M11 (confine GUI / logica), P3.9 (audit dei moduli rimasti), P3.11 (limiti fissi che scartano dati).
- Prestazioni nel processo contro SQLite: caricamento ×0,61, ROLLBACK ×0,56, intervalli ×0,86, prima ricerca dopo la
  riapertura ×0,84 (`make bench`, 3 dicembre).

### Sicurezza (trovato il 2026-12-04, rivedendo il codice nuovo)
- [x] Cruscotto e posta catturata senza difesa dal DNS rebinding e serviti anche sugli host dei siti: una pagina con
      un dominio che punta a 127.0.0.1, o il codice di terzi di un sito, leggeva le email catturate (link di reset
      compresi), le cancellava e, con l'inoltro, le avrebbe mandate con le credenziali SMTP dell'utente. Ora
      `admin_request` (Host locale, non un sito); test in `tests/test_mail.c` e `tests/test_web.c`.
- [x] Xdebug attivabile da un client della rete locale: ora solo da questo computer.
- [x] Password dell'inoltro solo nella riga di comando: anche `SEGVAULT_MAIL_RELAY_PASSWORD`; mittente e destinatari
      con sintassi SMTP dentro rifiutati prima di collegarsi.
- [x] **Fatto il 2026-12-06 (era "Resta"):** pagine di amministrazione su `http://segvault.localhost:PORTA/.segvault/`
      (host riservato, mai un sito né file), cookie di sessione firmato con la chiave `DATA/admin-key` (solo il
      proprietario; HttpOnly, SameSite=Strict, solo-host, 30 giorni) da un link monouso di 10 minuti (GUI a ogni clic,
      stampato all'avvio, `POST /api/v1/admin-link` con il segreto come Bearer); 401 senza cookie anche in lettura;
      modifiche dal browser con Origin uguale + `Sec-Fetch-Site: same-origin` + `X-SegVault-Admin`; programmi con
      `Authorization: Bearer <password di root o token>`; X-Frame-Options / CSP frame-ancestors 'self', no-referrer,
      no-store; le vecchie URL su localhost rimandano senza dati. Test in `tests/test_mail.c` (link monouso, cookie falso,
      modifiche senza intestazione o da un altro sito di *.localhost, token), `tests/test_web.c`, `tests/test_tls.c`.
- [x] **Trovato e corretto il 2026-12-06 facendo la correzione sopra** (con la password di root, cioè le cartelle nuove:
      dal browser, cioè con `Origin` o `Sec-Fetch-Site` diverso da `none`, l'API vuole `Authorization: Bearer`; i
      programmi dello stesso utente restano "proprietario"; `--open` invariato; test in `tests/test_server.c`): l'API del database (`/api/v1/query`) dalla stessa origine
      del sito alla radice di `localhost` è aperta allo stesso utente del sistema (modello "proprietario"): il JavaScript
      di quel sito (un plugin, un pacchetto npm, un XSS) può leggere e scrivere ogni database con una fetch, che non
      manda credenziali. Prima idea: l'API risponde senza credenziali solo ai programmi (nessun `Origin`, o
      `Sec-Fetch-Site: none`); dal browser vuole il token o una sessione, come le pagine di amministrazione. Va decisa
      con la funzione documentata delle app in `--static` che chiamano l'API dalla stessa origine.
- [x] ~~**Resta:** il sito servito alla radice di `localhost` (la cartella web senza nome di sito, come htdocs di XAMPP)
      ha la stessa origine del cruscotto e della posta: il suo JavaScript può leggerli. Soluzione vera: un'origine
      solo per le pagine di amministrazione (per esempio `segvault.localhost`, o una porta a parte) e `localhost`
      lasciato al sito, con un reindirizzamento dalle vecchie URL. Cambia indirizzi documentati: da decidere.~~

### Concorrenza fra la GUI e le sessioni (trovato il 2026-12-04, sera)
- [x] La sessione predefinita (l'editor della GUI e chi usa l'API senza sessione) girava **dentro** la sessione attiva di
      un altro thread: l'endpoint SQL via HTTP entra con `db_session_enter` e lascia il motore libero fra un'istruzione e
      l'altra, e una query della GUI in quell'intervallo usava il database, l'utente e la transazione della richiesta
      (prova: 79 % delle query della "GUI" vedevano il database della richiesta). Lo stesso col pianificatore degli eventi
      (un import da GUI falliva a caso con "No database selected"). Ora `DB_LOCK_SAFE` (`db_lock_api`) aspetta che esca
      la sessione attiva di un altro thread (`g_thr_sess` per thread; le funzioni delle sessioni usano `DB_LOCK_RAW`), e
      il pianificatore tiene il motore per tutta la passata (`db_session_enter_hold`). Test: `tests/test_sessions.c`
      (`default_session_iso_test`), `tests/test_sql.c` (30 eventi al secondo contro un milione di query della GUI).

### Editor (segnalato il 2026-12-04)
- [x] Un dump di 15 000 righe si apriva troncato a 64 KB (circa 700 righe), Invio in fondo spostava il cursore senza
      scrivere la riga, e salvare troncava il file vero (il percorso restava collegato, anche nella sessione). Ora 16 MB
      (`TEXTBOX_MAX_LEN`), una modifica oltre il limite è rifiutata per intero con un messaggio, un file più grande non
      si apre (suggerisce *Run SQL file*), la sessione non ricollega un file che l'editor non può tenere o di cui ha solo
      l'inizio, l'annulla resta entro 64 MB, e le analisi di tutto il testo non si rifanno a ogni frame. Test senza
      finestra: `tests/test_textbox.c`. Misurato con 16 MB: un tasto più il disegno 33 ms.
- [ ] Oltre 16 MB l'editor diventa lento (indice delle righe e lessico rifatti per intero a ogni tasto): servirebbero un
      indice delle righe incrementale e punti di ripresa del lessico. Per ora i file più grandi vanno con *Run SQL file*.
- [ ] "Non si riesce più a chiudere" (dopo un dump grande, vecchia versione). Osservato il 2026-12-04 sull'istanza
      rimasta aperta: ciclo degli eventi vivo (attesa di 40 ms), server spento, la richiesta di chiusura del compositor
      (Hyprland, XWayland) ignorata; chiusa pulita con SIGTERM. Il codice traduce WM_DELETE_WINDOW in EVT_QUIT ed esce:
      forse la richiesta non arrivava. L'utente pensa al vecchio limite di 64 KB: da confermare con la versione nuova
      (da qui le finestre avviate non compaiono in Hyprland, non riproducibile).

### Decisioni da prendere (dell'utente)
- [x] Livello predefinito: **deciso il 2026-12-05 → `REPEATABLE READ`** come MySQL / MariaDB (l'utente ha lasciato la scelta;
      è quello su cui sono provati WordPress, Laravel, Symfony, e la fotografia MVCC non blocca più chi scrive).
      **Fatto il 2026-12-07:** `g_iso` / `g_iso_global` = 2, tabelle delle variabili aggiornate (executor e protocollo),
      prove in `tests/test_sessions.c` (fotografia di default, READ COMMITTED esplicito, RR, SERIALIZABLE, globali),
      `tests/test_server.c`, fuzzer e soak; nota in CHANGELOG e README / API / FORMATS.
- [x] Certificato per firmare gli eseguibili: **sì** (2026-12-05). L'acquisto è dell'utente; da fare la pipeline (P4.18), poi P4.19.
- [x] Origine separata per l'amministrazione (vedi "Sicurezza"): **decisa il 2026-12-05, la più sicura**: host dedicato
      `segvault.localhost` (non una porta a parte: i cookie sono condivisi fra le porte dello stesso host) per cruscotto,
      posta e ogni pagina /.segvault, più un segreto dell'installazione (cookie solo-host, HttpOnly, SameSite=Strict, da un
      link monouso aperto dalla GUI o stampato dal server), token CSRF e controllo Sec-Fetch-Site sulle modifiche, CSP
      frame-ancestors 'none'; le vecchie URL rimandano alla nuova origine e non servono dati.
- [ ] Quando rilasciare: per esempio 1.9.0 a fine fase 0 + parte di B, 2.0 a fine fase A.

### 1.8.0

Versione nel codice: **1.8.0** (`include/common.h`). Nella 1.8.0: **P1.17 fase 2** (passo A: una scrittura lunga
lascia passare le letture; passo B: una lettura lunga lascia passare le scritture, 19 197 scritture in 2 s invece di
9 con due scansioni continue), **P1.21** (memoria con dati più grandi della cache: 5 M righe 802 → 362 MB, MariaDB
382), **P4.6** (import / dump in streaming, `--import` / `--dump`), apertura e chiusura del database, filtri interi
sui byte delle righe, ROLLBACK dal log in memoria, alberi degli indici costruiti con memoria limitata, e la divisione
di `executor.c` (**CR-M6**, sette file). Confronto completo in `docs/release-notes-v1.8.0.md`: contro MariaDB 10.11
avanti in ogni scenario tranne i commit limitati dall'fsync, pari entro il rumore (×0,96-×1,06); contro SQLite nel
processo restano sotto caricamento (×0,61), ROLLBACK (×0,57), intervalli (×0,90), prima ricerca dopo la riapertura
(×0,81).

**Dove restiamo sotto i competitor (2026-12-03, dopo lettura multipla e REPEATABLE READ con MVCC):** contro SQLite nel
processo caricamento ×0,61, ROLLBACK ×0,57, intervalli ×0,90, prima ricerca dopo la riapertura ×0,81, 16 lettori
×0,98; contro MariaDB solo pari entro il rumore sui commit limitati dall'fsync. Funzioni che MySQL / MariaDB hanno e noi
no: una DDL (anche `CREATE TABLE` di una tabella nuova) aspetta ogni transazione aperta di ogni sessione (lock globale
S tenuto fino al COMMIT; MySQL usa metadata lock per tabella); lock di riga solo con chiave primaria di una colonna (niente chiavi composte, niente `FOR UPDATE`
per righe: la coda dei job di Laravel resta in fila); alberi degli indici non
mantenuti su disco (P1.15, chiusa il 2026-12-12; dopo un crash vedi P1.24).

(Al 2026-12-02. L'elenco aggiornato di ciò che resta è il **Piano per finire** qui sopra.)

## Audit del motore 2026-11-27 (v1.5.2 + Unreleased, `e29d95a`)

Audit in sola lettura: sonde su `libsegvault.a` (in `/tmp/sv_engine_audit/`), riavvii e arresti bruschi in tutte le
modalità `synchronous`, ASan/UBSan/TSan, fuzzer (4,9 M input SQL, 2,8 M esecuzioni, 236 k query confrontate con
SQLite: nessun errore). Hanno retto: B+tree su disco e indice pigro (riavvii, savepoint, ROLLBACK, UNIQUE `_ci`,
AUTO_INCREMENT, DROP COLUMN), catalogo v8 e coda delle catene, ordine del checkpoint, recupero dopo i DDL recenti,
isolamento fra sessioni (anche `COUNT(*)` veloce), taglio delle colonne lette, streaming MySQL, cascate delle chiavi
esterne, trigger. Tutte le voci sotto sono **riprodotte** con una sonda.

- [x] **AUD-1 · ALTA · Un cambio di tipo crea duplicati nella PRIMARY KEY e nelle UNIQUE** —
  `src/query/executor.c:575-612` (`rewrite_rows`), `:706-735` (cambio di tipo)
  - **Problema:** `MODIFY` / `CHANGE` / `ALTER COLUMN … TYPE` convertono ogni valore e lo validano solo con
    `check_value`; i vincoli PRIMARY KEY / UNIQUE non vengono ricontrollati sulle righe convertite.
  - **Prova:** PK `VARCHAR` con `'007'` e `'7'`, `ALTER TABLE k MODIFY id INT` → due righe con PK 7, `CHECK TABLE`:
    "1 duplicated values of the primary key". Stesso caso per UNIQUE `'01'` / `'1'`, `VARCHAR → DECIMAL`
    (`'1.0'` / `'1.00'`), `VARCHAR → CHAR` (`'a'` / `'a '`). MySQL rifiuta l'ALTER ("Duplicate entry").
  - **Correzione:** dopo `rewrite_rows`, per ogni PRIMARY / UNIQUE che contiene la colonna, chiavi delle righe nuove
    in uno `StrMap`: al primo doppione l'ALTER fallisce e la catena nuova si libera (come `ADD CONSTRAINT`).
  - **Corretto (2026-11-27):** `rewrite_rows` ricontrolla ogni PRIMARY / UNIQUE che contiene la colonna convertita (`keychecks_*` in `executor.c`, anche la chiave primaria solo come attributo): al primo doppione l'ALTER fallisce con "Duplicate entry '7' for primary key" e la tabella resta com'era; i NULL non contano. Test in `tests/test_sql.c` (PK, UNIQUE semplice e composta, VARCHAR → CHAR).

- [x] **AUD-2 · ALTA · `MODIFY` / `CHANGE` / `ALTER COLUMN TYPE` perdono tipo dichiarato, UNSIGNED e scala** —
  `src/query/executor.c:710-712` (`Column nc = *col; nc.type = …; nc.size = d->size;`)
  - **Problema:** del tipo nuovo si copiano solo `type` e `size`: restano `sqltype`, il flag `UNSIGNED` e
    `decimal_prec` della colonna vecchia.
  - **Prova:** `DECIMAL(10,2) → DECIMAL(10,4)` tiene la scala 2 (un INSERT di 1.2345 salva 1.23, senza errore);
    `MODIFY a TINYINT` con un 300 presente riesce e il tipo resta `int`; `MODIFY u INT UNSIGNED` con -5 diventa
    BIGINT con segno; colonna nata `INT(11)` + `MODIFY a BIGINT` + 5000000000: `SHOW CREATE TABLE`, il dump e
    `CREATE TABLE … LIKE` scrivono ancora `INT(11)` (il generatore della 1.5.2 usa `sqltype`) → la copia fallisce,
    il dump non si ripristina.
  - **Correzione:** copiare `sqltype`, il bit `UNSIGNED` e `decimal_prec` dal tipo nuovo; la validazione esistente
    (`check_value` sulla colonna nuova) rifiuta allora le righe fuori intervallo, come MySQL strict.
  - **Corretto (2026-11-27):** il cambio di tipo copia dal tipo nuovo anche `sqltype`, il bit UNSIGNED e la scala dei DECIMAL, come `CREATE TABLE`; la validazione esistente rifiuta allora le righe fuori intervallo (`TINYINT` con 300, `INT UNSIGNED` con -5). Test: DECIMAL(10,2) → (10,4) riscala, `INT(11)` → BIGINT esce BIGINT in `information_schema` e `CREATE TABLE … LIKE` copia 5000000000.

- [x] **AUD-3 · MEDIA · Funzioni numeriche calcolate con un double anche su interi a 64 bit e DECIMAL** —
  `src/query/executor.c:5199` (FLOOR / CEIL), `:4220` (DIV), `:4300` (CAST … AS DECIMAL), `:5220` (MOD), `:5193` (ABS)
  - **Prova:** `FLOOR(9007199254740993)` = …992; `9007199254740993 DIV 1` = …992; `CAST(2^53+1 AS DECIMAL(30,0))` =
    …992; `FLOOR(12345678901234567.8913)` = …568; `MOD(12345678901234567.8913, 10)` = 8 (l'operatore `%` dà 7.8913);
    `ABS(-12345678901234567.8913)` = `1.23456789012346e+16`; `CAST(99999999999999999999999999999999999.99 AS
    DECIMAL(65,2))` = `1e+35`. Esatti già oggi: ROUND, TRUNCATE, `+ - * %`, aggregati, confronti, indici.
  - **Correzione:** percorsi esatti per `is_int` (FLOOR / CEIL = il valore; DIV intera con il caso INT64_MIN / -1) e
    per i DECIMAL (`Dec`: arrotondamento verso −∞ / +∞, MOD come `%`, ABS senza double); CAST AS DECIMAL dal testo.
  - **Corretto (2026-11-27):** `FLOOR` / `CEIL` (un intero resta com'è, un DECIMAL passa da `dec_floor_ceil`), `DIV` (interi con il caso INT64_MIN DIV -1 → errore BIGINT come MySQL, DECIMAL con `dec_intdiv`), `MOD()` come l'operatore %, `ABS` di un DECIMAL senza double (ABS(INT64_MIN) → errore BIGINT), `CAST … AS DECIMAL` dal valore esatto. Trovato strada facendo: `dec_mod` (anche l'operatore %) sbagliava con un quoziente vicino a 1 (`99.99 % 100` = -0.01, `999999.0 % 1000000.0` = -1.0): il quoziente arrotondato a sc+1 cifre saliva all'intero successivo; corretto in `decimal.c` (`dec_trunc_quot`). `test_decimal` confronta ora con Python anche %, MOD, DIV, FLOOR, CEIL, ABS, CAST (20 000 espressioni, 1 400 casi di bordo 999…9 % 10^k); interi oltre 2^53 in `test_sql`.

- [x] **AUD-4 · MEDIA · Un parametro DECIMAL preparato perde precisione** — `src/bridge/db_api.c:2501-2507`
  (`prep_bind`), raggiunto da `src/server/mysql_wire.c:907-910`
  - **Prova:** `12345678901234567.8912` come parametro (binario NEWDECIMAL: JDBC `setBigDecimal` con prepared
    statement lato server, connettori .NET) salvato in `DECIMAL(30,4)` come `1.23456789012346e+16`; lo stesso
    statement come testo è esatto.
  - **Correzione:** per i numeri non interi senza esponente, il testo esatto in `col_name` (come il parser), così la
    valutazione usa il decimale esatto.
  - **Corretto (2026-11-27):** `prep_bind` mette in `col_name` il testo esatto dei numeri non interi senza esponente e degli interi oltre 64 bit (come il parser) e azzera `col_name` negli altri casi; la valutazione usa allora il decimale esatto. Test in `tests/test_server.c` (12345678901234567.8912 e 18446744073709551615 come parametri).

- [x] **AUD-5 · MEDIA · `CREATE [UNIQUE] INDEX` scarta in silenzio le colonne oltre l'ottava** —
  `src/query/parser.c:4951-4958` (`char cols[8][64]`, `if (ncols < 8)`)
  - **Prova:** `CREATE UNIQUE INDEX u ON w (c1, …, c10)` diventa UNIQUE su 8 colonne: una riga valida che differisce in
    c9 / c10 è rifiutata "Duplicate entry"; `SHOW INDEX` mostra 8 colonne. `CREATE TABLE … UNIQUE KEY` e `ALTER TABLE
    … ADD UNIQUE INDEX` con 10 colonne sono corretti.
  - **Correzione:** `SV_MAX_KEY_COLS` (16) colonne, errore oltre.
  - **Corretto (2026-11-27):** `CREATE [UNIQUE] INDEX` accetta fino a 16 colonne (`SV_MAX_KEY_COLS`) ed è un errore oltre; un indice non UNIQUE conserva ora tutte le colonne (`create_index.cols`, prima solo la prima: `SHOW CREATE TABLE` e il dump scrivevano `KEY ix (a)` per `(a, b)`); colonne inesistenti rifiutate. Test in `tests/test_sql.c`.

- [x] **AUD-6 · MEDIA · `LAST_INSERT_ID()`, `FOUND_ROWS()`, `ROW_COUNT()` legati al thread, non alla sessione** —
  `src/query/executor.c:1150`, `:3336`, `:3338` (`_Thread_local`); `src/bridge/db_api.c:2714-2740` (`session_save` /
  `session_load` non li salvano)
  - **Prova:** due sessioni sullo stesso thread: A legge l'id generato da B (100 invece di 1) e `FOUND_ROWS()` 0
    invece di 1; A ripresa da un altro thread: `LAST_INSERT_ID()` = 0. Colpisce le sessioni dell'API HTTP (richieste
    su thread diversi, HTTP/2 sul pool `inner_worker`); i client MySQL hanno un thread per connessione.
  - **Correzione:** salvarli e ripristinarli con la sessione (getter / setter nell'executor).
  - **Corretto (2026-11-27):** nuovo `ExecSessionState` (`executor_session_state` / `executor_set_session_state` in `executor.h`), salvato e ripristinato da `session_save` / `session_load` insieme a database, transazione e variabili @; una sessione nuova parte con `ROW_COUNT()` = -1. Test in `tests/test_sessions.c` (due sessioni sullo stesso thread e una ripresa da un altro thread).

- [x] **AUD-7 · MEDIA · `ALTER TABLE … DROP CHECK nome` toglie qualunque vincolo con quel nome** —
  `src/query/parser.c:4738` (introdotto in `174d518`, non pubblicato)
  - **Prova:** `DROP CHECK fk1` elimina una FOREIGN KEY e `DROP CHECK uq1` un UNIQUE; poi gli INSERT che li violano
    passano. MySQL dà errore se il vincolo non è un CHECK.
  - **Correzione:** nel nodo un flag "solo CHECK", controllato nell'executor.
  - **Corretto (2026-11-27):** nuovo campo `alter_table.drop_kind` (0 = qualunque, CONS_CHECK per `DROP CHECK`, CONS_FOREIGN per `DROP FOREIGN KEY`), controllato nell'executor: un vincolo di altro tipo dà un errore che indica la sintassi giusta. Lo stesso difetto c'era anche in `DROP FOREIGN KEY nome` (preesistente), che toglieva un UNIQUE o un CHECK con quel nome. Test in `tests/test_sql.c`.

- [x] **AUD-8 · MEDIA · Lock con nome finti** — `src/query/executor.c:4470-4471`
  - **Problema:** `GET_LOCK`, `RELEASE_LOCK`, `IS_FREE_LOCK` rispondono sempre 1 e `IS_USED_LOCK` NULL: nessuna mutua
    esclusione (un'app che li usa per le migrazioni o per i job crede di avere il lock anche se un'altra sessione lo
    tiene).
  - **Correzione:** tabella dei lock con nome per sessione (mutex + condvar, attesa con timeout e KILL), rilascio a
    fine sessione; `IS_USED_LOCK` restituisce l'id della connessione che lo tiene.
  - **Corretto (2026-11-27):** tabella dei lock con nome in `locks.c` (`lk_named_*`, stesso mutex e contatore di cambiamenti dei lock delle tabelle): per sessione, rientranti, nomi senza distinzione di maiuscole, rilasciati da `RELEASE_LOCK`, `RELEASE_ALL_LOCKS` o a fine sessione (non al COMMIT). `SELECT GET_LOCK(nome, secondi)` aspetta fuori dal motore e dalla sessione (`wait_outside_engine`, la stessa attesa dei lock delle tabelle, ora una funzione sola), con `KILL QUERY`; dentro query più grandi GET_LOCK prova senza aspettare. Esclusi dalle letture parallele. Test in `tests/test_sessions.c` (attesa che non blocca l'altra sessione, timeout, risveglio al rilascio, rientranza, fine sessione).

- [x] **AUD-9 · BASSA · Un `MODIFY` con più passi non è atomico** — `src/query/parser.c` (`parse_modify_attrs`: tipo,
  poi NOT NULL / DEFAULT come operazioni concatenate)
  - **Prova:** `MODIFY a BIGINT NOT NULL` con un NULL presente: il NOT NULL fallisce ma il cambio di tipo resta.
  - **Correzione:** controllare NOT NULL e DEFAULT prima di eseguire il primo passo (o applicarli nello stesso
    passo di riscrittura).
  - **Corretto (2026-11-27):** `NOT NULL` / `NULL` / `DEFAULT` dopo il tipo vanno nel nodo del cambio di tipo (`alter_table.modify_nn`, `modify_def`) e si applicano nella stessa riscrittura delle righe: una riga NULL con `NOT NULL` fa fallire tutto l'ALTER prima di qualunque modifica (`rewrite_rows`), un default che non entra nel tipo nuovo pure; `DEFAULT CURRENT_TIMESTAMP` ammesso. Test in `tests/test_sql.c`.

## P1 — Core Engine Performance & ACID Architecture

- [x] **P1.15 `[ENGINE]` On-disk B+tree maintained by writes (P1.6 step 2)** — [code] · **Size:** XL · **Deps:** P1.6
  - **2026-12-01:** un DDL butta gli indici in memoria, quindi dopo un import seguito da `CREATE INDEX` la chiusura
    non scriveva nessun albero e ogni riavvio ricostruiva ogni indice con una scansione: su 5 milioni di righe la
    prima ricerca per chiave costava 1,6 s e +900 MB. Ora la chiusura costruisce gli alberi mancanti (indice, albero,
    indice liberato): prima ricerca 0,1 ms, memoria a regime 270 MB invece di 1,1 GB. VACUUM FULL libera gli alberi
    tenuti in vita dagli indici pigri dopo aver ricostruito le tabelle (prima il file non si accorciava).
  - **2026-12-01, alberi più capaci:** chiavi intere in ordine numerico (16 cifre esadecimali col bit del segno
    invertito, `TREE_ORD` nel descrittore: un binario precedente ignora l'albero e ricostruisce l'indice), visita di un
    intervallo in tutte e due le direzioni con arresto anticipato (`bpt_range`, provata contro la forza bruta su 3 000
    intervalli), colonne con più di 600 righe per valore come una voce per riga (`TREE_DUPS`, chiave + `\x01` + pagina /
    slot; la ricerca è l'intervallo del prefisso). Dopo un riavvio, su 5 milioni di righe: intervallo di 1 000 righe
    sulla chiave primaria 340 → 0,3 ms, `ORDER BY colonna indicizzata [DESC] LIMIT 10` 870 → 0,0 ms (righe in ordine
    d'albero fino a OFFSET + LIMIT; ASC su colonna con NULL e alberi che finiscono prima: la lettura normale), un valore
    con 25 000 righe 630 ms / +256 MB → 84 ms / +103 MB. **Resta in questa voce:** scritture nell'albero (oggi la
    prima scrittura lo sostituisce con l'overlay in memoria fino alla chiusura), `MIN` / `MAX` dall'albero, chiavi
    composte. Su 5 M righe il `GROUP BY` materializza tutto (+858 MB: aggregati incrementali, P1.14).
  - **Where:** `src/index/bptree.c` (read-only trees), `src/query/executor.c` (`MemIndex`, `trees_on_write`).
  - **Why:** after the first write a table goes back to its in-memory index (built by a full scan, memory outside
    the buffer pool, lost on every rollback of a write to the table) until the next clean shutdown or
    `CHECKPOINT`; uniqueness checks of bulk loads still need the whole index in RAM; range scans and composite
    keys never use the disk.
  - **Do:** insert / delete in the tree inside the transaction; every changed page logged as a page image with
    the transaction id (`LOG_PAGE_IMAGE` exists; undo restores the before-image), splits and merges as one
    atomic group of images; range scans through leaf sibling links; composite keys with the same text
    encoding; `MemIndex` kept only as an optional cache.
  - **Done when:** a table written after a restart keeps answering point and range lookups with ≤ 4 page reads
    and no full scan; power cut at every write of a split; RSS of a 10 M-row table with two indexes does not
    grow with the index size.
  - **Progress 2026-11-24 — the remaining full scan is the free-space map, not the indexes.** Measured per
    statement after a restart (20 000 rows, ~1 600 pages): the first `INSERT` reads **1 608 pages**, everything
    after it 0–3. `heap_open` → `meta_build` walks the whole page chain to learn each page's free space and the
    tail (`src/table/heap.c`); for a big imported table that stalls the first insert for seconds. A persisted
    tail pointer is not safe as is: page headers carry no owner, so a stale tail (catalog older than the last
    append, page freed and reused) could not be detected and inserts would land in another table's chain. Options:
    (a) owner table id in the page header (data format 3) + tail in the catalog (v8), verified on use;
    (b) persist the FSM itself at checkpoint as a compact run-length list. Also done here: on the first write the
    table's on-disk trees are adopted as lazy in-memory indexes before being dropped (`trees_adopt`), so the other
    indexes of the table keep answering from the tree plus an in-memory overlay instead of being rebuilt by a
    scan. ~~`tests/test_durability.c:1325` still fails for the FSM reason above.~~
  - **Fixed the same day (narrow form of option (a), no page-format change):** the safety argument needs only
    the root, not an owner id. A heap chain is never shortened in the middle: it is freed whole, together with
    its root (`free_heap`: DROP, and TRUNCATE / ALTER rewrite / VACUUM FULL, which all give the table a new
    root). So "last known page + the root it belongs to" is always a page of that chain while the table still
    has that root, at worst not the last one (`heap_insert` already follows `next` to the real end). Catalog
    v8 stores `tail_page` / `tail_root` per table (`cat_save` takes them from the free-space map or the unused
    hint; deltas v3, v2 / v1 records still read); at startup `tails_from_catalog` registers only hints whose
    root is still the table's; `free_heap` forgets the hint and the map of a freed chain; the hinted page must
    still be a chained data page. `heap_open` then builds a **partial** map from the tail (`meta_from_tail`),
    and every `INSERT` visits 16 more pages from the head of the chain (`meta_walk`) until the map is
    complete, after which space freed by `DELETE`s is reused again. Result: first `INSERT` after a restart reads
    **22 pages instead of 1 608**; `tests/test_durability.c:1325` passes (30 pages for the whole sequence). New
    tests (`tests/test_durability.c`, "P1.15: coda della catena"): first insert after restart < 60 pages on a
    half-deleted table, deleted space reused (size within +25%), TRUNCATE + restart (stale root ignored),
    390 appends then exit without shutdown + recovery (stale tail followed), counts stable across restarts.
    Catalog v8 is not readable by builds with catalog v7 (unreleased 1.5 development builds and 1.4.x).
    Still open in P1.15: the tree itself maintained by writes (overlay is in memory), composite / range scans
    from the disk tree.
  - **2026-12-11, ordered reads after writes:** after the first write to a table its trees become lazy indexes
    (tree + in-memory overlay) and `mi_range` refused them, so ranges, `ORDER BY … LIMIT` and `MIN` / `MAX` fell
    back to a full scan until the next checkpoint (300 000 rows: range of 1 000 ids 0.11 → 13.85 ms, `ORDER BY id
    DESC LIMIT` 0.01 → 17.98 ms). `mi_tree_walk` (`memindex.c`) walks the on-disk tree with `bpt_range` and merges
    the overlay keys in order (asc or desc, one entry per row for duplicate-key trees, empty lists hide base keys);
    `range_rids` and the ORDER BY / MIN-MAX path in `select.c` use it. Now 0.08 / 0.01 ms after writes. Tests in
    `tests/test_durability.c` ("dopo le scritture intervalli"): new, deleted and moved keys, DESC, negative keys,
    duplicate-key tree, 8 pages for all the reads. Still open: the tree itself rewritten inside the transaction
    (overlay RSS), composite and text keys in order.
  - **2026-12-11, text keys in order:** a tree whose text keys all sort like `ORDER BY` gets the new flag
    `TREE_TXT` (0x20; builds before it ignore the tree because `tree_for` masks only ORD / DUPS). Text, `DATE` and
    `DATETIME` columns qualify when no key takes the long hashed form; on a case-insensitive column every folded
    key must be valid UTF-8 (`tkey_txt_ok`), so byte order equals `ci_cmp`. `ORDER BY … LIMIT`, `MIN` / `MAX` and
    ranges (`range_rids`: raw bounds, `TREE_DUPS_HI` after the upper one) read these trees, on disk or lazy with
    the overlay; text ranges are still re-filtered row by row. `BIGINT UNSIGNED` is excluded from integer order
    (`int_signed_order`): values from 2^63 are stored negative, so DESC / MAX / ranges were wrong. Tests:
    `tests/test_durability.c` `txk_checks` (DATE, DATETIME with NULL, binary and ci text with accents and `''`,
    unsigned above 2^63) compare every result with the plain sort / scan, after restart (~16 pages instead of
    ~130) and after writes. Still open: composite keys, the tree rewritten inside the transaction.
  - **Review 2026 Update (v1.5.0):** first write after a restart no longer scans (FSM tail, catalog v8). Still open: the in-memory overlay of a table written since the last checkpoint grows with the changed keys (RSS), and after an unclean shutdown the trees are not trusted, so the first query on a multi-GB table rebuilds its indexes by a full scan — the "first page is slow after a crash" effect on big imported databases.
  - **2026-12-12, chiusa: l'albero su disco segue le scritture.** Scelta diversa dal "Do" qui sopra, più semplice e
    con le stesse garanzie: invece di scrivere nell'albero dentro ogni transazione (immagini di pagina, undo, split
    atomici), le scritture restano nell'overlay in memoria e il checkpoint le fonde nell'albero **copy-on-write**
    (`bpt_apply` in `src/index/bptree.c`: operazioni ordinate, solo i cammini toccati vengono copiati, n == 0 toglie
    la chiave; `tree_apply_lazy` in `src/query/memindex.c`, anche per gli alberi con una voce per riga). Le pagine
    vecchie non cambiano mai: tornano libere solo dopo che il catalogo con le radici nuove è sul disco
    (`trees_free_garbage`, anche le pagine interne con `executor_trees_garbage_pages`; VACUUM le svuota), quindi una
    caduta in qualsiasi punto lascia l'albero vecchio o quello nuovo, mai uno a metà. Si ricostruisce per intero solo
    se le chiavi cambiate superano 1/16 delle righe. Il checkpoint automatico ogni 16 MB di log limita l'overlay
    (quindi la RSS cresce con le modifiche dall'ultimo checkpoint, non con la dimensione dell'indice). Misure e test
    (`tests/test_durability.c`, `tests/test_btree.c` `apply_check` contro la forza bruta): checkpoint dopo 4
    scritture su 60 000 righe = 17 pagine scritte; alberi giusti dopo il riavvio; **caduta di corrente a ogni
    scrittura di due checkpoint copy-on-write** (236 punti): dopo il recupero gli alberi danno le stesse righe della
    lettura completa, anche dopo un altro giro di scritture, checkpoint (che riusa le pagine liberate) e riapertura.
    **Resta fuori, in P1.24:** dopo un arresto non pulito le tabelle scritte dall'ultimo checkpoint ripartono senza
    alberi (risultati giusti, prima query con una lettura completa).

- [x] **P1.24 `[ENGINE]` Dopo un arresto non pulito gli alberi delle tabelle scritte dall'ultimo checkpoint si perdono** — `[code]` · **Size:** `L` · **Deps:** `P1.15`
  - **Dove:** `src/bridge/db_api.c` (`on_trees_dropped`: il delta del catalogo scritto alla prima scrittura toglie gli
    alberi della tabella), `src/tx/wal.c` (recupero), `src/query/memindex.c` (overlay).
  - **Perché:** al recupero si riapplica quel delta, quindi la tabella torna senza alberi e la prima query la legge per
    intero (su una tabella di qualche GB: secondi e memoria). I risultati sono giusti.
  - **Fare:** tenere gli alberi del checkpoint nel delta e rifare l'overlay dal log al recupero. I record del log sono a
    livello di pagina / slot e non dicono la tabella, e l'intestazione della pagina non ha un proprietario: serve la
    mappa pagina → tabella (catene delle tabelle al recupero, oppure l'id della tabella nei record LOG_INSERT /
    DELETE / UPDATE). Le immagini "prima" ci sono già per togliere le chiavi vecchie.
  - **Fatto quando:** dopo `kill -9` a metà di un carico misto, la prima ricerca per chiave su una tabella scritta legge
    ≤ 4 pagine; caduta di corrente a ogni scrittura del recupero.
  - **Fatto (2026-12-18):** la prima scrittura dopo un checkpoint su una tabella con alberi scrive un segno
    (`LOG_OWNER` pagina 0: radice della tabella + radici degli alberi) e, per ogni pagina toccata la prima volta, un
    annuncio (`LOG_OWNER` pagina); `LOG_LINK` porta anche la radice. Al recupero `wal.c` (`track` / `tk_finish`)
    raccoglie le righe toccate per tabella e tiene la tabella solo se il catalogo su disco ha ancora gli stessi alberi
    del segno (corrente saltata tra salvataggio del catalogo e accorciamento del log: si ricostruisce, come prima);
    `executor_trees_readopt` (`memindex.c`) riparte dagli alberi e riapplica le righe (immagine "prima" → via, riga
    attuale → dentro). Test in `tests/test_durability.c`: carico misto con rollback, DROP/CREATE e transazione aperta,
    `kill -9`, prima ricerca 2 pagine; stesso confronto con la lettura completa dopo un altro checkpoint e a ogni
    caduta di corrente del recupero (16 punti). `make test` verde, 1253/1253 durability.

- [x] **P1.14 `[PERF]` The executor materialises every row it reads; results are fully built before they are sent**
  - **2026-12-05, join in pipeline:** ogni combinazione passa subito al passo dopo e alla fine a un "pozzo" (`JoinSink`
    in `select.c`) quando il resto non ha bisogno di tutte: con `GROUP BY` / soli aggregati semplici (COUNT / SUM / AVG /
    MIN / MAX senza DISTINCT, gli accumulatori di `gagg_scan`) una combinazione e gli accumulatori per gruppo; con
    `LIMIT` senza ordinamento, o `EXISTS`, si ferma a OFFSET + LIMIT. Stesso ordine delle combinazioni di prima (anche
    RIGHT / FULL). 1 M righe × 200 000: `COUNT(*)` di un join da 200 milioni di combinazioni prima errore "over 10
    million", ora 10,6 s a memoria costante; `LIMIT 3` sullo stesso join 49 ms. Fuzzer differenziale con SQLite esteso ai
    join (INNER / LEFT / RIGHT / FULL, hash e cicli annidati, tre tabelle, LIMIT in una derivata): 237 000 query, 0
    diverse; due mutazioni dei pozzi trovate (3 908 e 1 272 differenze).
  - **2026-12-11, risposte binarie a blocchi:** anche le query preparate (COM_STMT_EXECUTE senza cursore: mysqli,
    PDO con emulazione spenta, Connector/J con `useServerPrepStmts`) passano per il pozzo delle righe: intestazione
    binaria, poi blocchi di 2 048 righe in formato binario, spediti o versati su file oltre 4 MB, come il protocollo
    testo. Vale anche per le letture parallele (`db_session_read_prepared`). Se il motore rifiuta la preparata e si
    ripiega sul testo, l'uscita già scritta si annulla (`mw_mark` / `mw_rewind`). Test: 131 071 righe da 1 KB lette
    in binario, conteggio e somma degli id controllati.
  - **2026-12-11, `ORDER BY` senza LIMIT in streaming (ordinamento esterno):** le SELECT su una tabella che prima
    erano escluse dallo streaming solo per l'ordinamento ora passano a blocchi da 2 048 righe con le chiavi di ORDER BY
    in coda come colonne nascoste (`sort_keys_out`, calcolate una volta come prima: alias di `RAND()` compresi). Nuovo
    `select_sort.c`: run in memoria fino a 32 MB, ordinato e versato su un file temporaneo già cancellato; alla fine
    fusione a heap (64 run per passata, più passate se servono), stabile come l'ordinamento in memoria. Con un run solo
    non si scrive nulla. 1 M righe: `SELECT * … ORDER BY v` 471 ms / +371 MB → 688 ms / +35 MB (in memoria 506 ms:
    il resto è il disco), `SELECT id … ORDER BY v` +202 → +36 MB. Test in `test_durability` (12): dieci query (DESC,
    NULLS FIRST/LAST, più chiavi, testo, espressioni, risultato vuoto) uguali al risultato normale con budget
    predefinito, 4 KB e 64 byte (8 192 run da una riga, tre passate).
  - **2026-12-05, `ORDER BY … LIMIT` senza indice su una tabella:** la lettura tiene un max-heap delle OFFSET + LIMIT
    righe migliori (`TopGate` in `select.c`): la chiave si calcola sulla vista della pagina e una riga che non batte la
    peggiore non viene copiata; le righe uscite dall'heap si tolgono ogni need + 32 768. Stesso spareggio di prima
    (ordine di lettura). Solo espressioni pure (`func_is_pure`: niente `RAND()`, funzioni dell'utente, variabili,
    sequenze, lock; gli alias seguiti) e fino a 1 M righe da tenere; vale anche quando la lettura nell'ordine dell'albero
    (`olim_col`) ripiega sulla scansione. 1 M righe: `ORDER BY v LIMIT 10` 131 ms / picco +210 MB → 43 ms / +0 (solo la
    cache delle pagine), `ORDER BY s LIMIT 5` 164 → 55 ms. EXPLAIN ANALYZE: la riga Filter conta le righe tenute. Fuzzer:
    confronto di SegVault con sé stesso (LIMIT k OFFSET o contro LIMIT enorme, pareggi compresi), 0 diverse; la mutazione
    "l'ultima vince i pareggi" trovata (462). Sui join lo stesso heap è un pozzo della pipeline (`TopSink`):
    `ORDER BY t.v DESC LIMIT 4` su un join da 200 milioni di combinazioni prima errore "over 10 million", ora 14,9 s a
    memoria costante; il fuzzer confronta anche i join con sé stessi (un errore vero trovato e corretto prima della commit:
    "riga scartata" restituiva 0, che per la pipeline vuol dire "fermati"). GROUP BY senza aggregati (WordPress: `GROUP BY wp_posts.ID` su un join) usa gli stessi
    percorsi (una riga / combinazione per gruppo): su una tabella da 1 M righe `GROUP BY g` resta alla sola cache, su un
    join da 200 milioni di combinazioni prima errore, ora 14,8 s. `SELECT DISTINCT` su un join: pozzo che tiene
    la prima combinazione per riga d'output (firma di `row_sig`, espressioni pure) e con `LIMIT` senza `ORDER BY` si ferma
    a OFFSET + LIMIT righe distinte (200 milioni di combinazioni: `DISTINCT … LIMIT 3` 128 ms, senza LIMIT 28 s; prima
    errore). `agg(DISTINCT …)` (anche `COUNT(DISTINCT a, b)`) e `GROUP_CONCAT` senza `ORDER BY` interno
    hanno ora un accumulatore (`agg_acc_row` in `eval.c`: insieme dei valori visti, testo concatenato fino a 1 MB) e
    vanno con la lettura che aggrega e con il pozzo dei join: 1 M righe, `COUNT(DISTINCT g)` 206 → 54 MB e 166 → 104 ms,
    `GROUP_CONCAT` per gruppo 206 → 63 MB (136 → 165 ms); `COUNT(DISTINCT)` per gruppo più lento (139 → 225 ms: mille
    insiemi vivi insieme) per un quarto della memoria. Fuzzer: SQLite più un confronto con la strada vecchia
    (`HAVING (SELECT 1) = 1` la impone), ordine dentro GROUP_CONCAT compreso. I join senza GROUP BY / DISTINCT / LIMIT
    vanno al client a blocchi di 2 048 righe della prima tabella (2026-12-11, `select_stream.c`; le altre tabelle
    caricate una volta, hash tenuti fra i blocchi, code di RIGHT / FULL alla fine), con `ORDER BY` nell'ordinamento su
    disco. `GROUP_CONCAT … ORDER BY` (2026-12-12) ha un mucchio limitato per gruppo (si scartano i pezzi che
    finirebbero oltre 1 MB) e va anche lui nel pozzo dei join: 20 M combinazioni, prima errore, ora 11,5 s / +583 MB;
    NULL per primi in ASC, pareggi nell'ordine di lettura; fuzzer con SQLite (ordine totale) e contro la strada
    vecchia. Le funzioni finestra (2026-12-12, `select_window.c`) passano per l'ordinamento su disco e scorrono le
    righe ordinate: ROW_NUMBER / RANK / DENSE_RANK non tengono nulla, gli aggregati senza cornice il gruppo di pari, le
    altre la partizione; 20 M combinazioni 2 418 → 1 197 MB (8,1 → 9,6 s). Tabelle derivate, viste e WITH a blocchi
    (`query_exec_all`); limite dei join in puntatori (2 GiB) e non più 10 M combinazioni. **Resta:** le tabelle dopo
    la prima caricate intere (niente hash join a partizioni su disco).
  - **Corretto (vecchio, non P1.14):** `SELECT id, RAND() AS r FROM t ORDER BY r LIMIT 2` mostrava r = 0,36 e 0,79 su
    un milione di righe: `RAND()` si valutava una volta per ordinare e un'altra per l'output. Ora con `ORDER BY` alias o
    posizione di una colonna non pura (`RAND()`, `UUID()`, funzioni dell'utente, subquery, aggregati) la chiave è il valore
    della colonna, calcolato una volta per riga come MySQL (con DISTINCT quello della riga già fatta). Test in
    `tests/test_sql.c` (4 forme, falliscono tutte sul codice vecchio).
  - **2026-12-01:** le letture per RID (indice, intervallo, albero) passano dalla vista della pagina come la scansione
    (`view_push` / `rids_rows`: filtri sulla vista, copiate solo le colonne di testo usate, pagina tenuta fissata fra
    righe vicine): intervalli di 1 000 righe 2,5 → 3,75 milioni di righe/s (SQLite ~8,6: resta la catena vista →
    arena → proiezione → risultato, cioè gli operatori a richiesta di questa voce). Misure su 5 milioni di righe dopo
    un riavvio: `ORDER BY id DESC LIMIT 10` 880 ms e `MAX(col indicizzata)` 600 ms (scansione intera: manca la lettura
    in ordine di indice), `GROUP BY` su 5 M 790 ms.
  - **2026-12-01, aggregati durante la scansione:** `GROUP BY` (o soli aggregati) su una tabella con COUNT / SUM / AVG
    / MIN / MAX senza DISTINCT: per gruppo la prima riga e un accumulatore per aggregato, riempiti dalla vista della
    pagina (`gagg_scan`), invece di tenere tutte le righe. `eval_aggregate` diviso in accumulatore / passo / finale e
    usato da tutti e due i modi (stessi risultati: somme DECIMAL esatte, overflow, collation di MIN / MAX). 5 M righe:
    824 ms / +858 MB → 563 ms / +113 MB (solo la cache delle pagine); fuzzer differenziale 1 050 000 query, 0 diverse.
    `ORDER BY … LIMIT` e `MIN` / `MAX` su colonne intere indicizzate dall'albero su disco (P1.15). **Resta:** join e
    `ORDER BY` senza indice materializzano ancora (GROUP_CONCAT / DISTINCT negli aggregati: fatti, vedi sopra).
  - **Intervalli interi esatti:** colonna intera, estremi interi e condizioni inclusive (`>=`, `<=`, `BETWEEN`): le due
    condizioni non si ricontrollano riga per riga (gli altri filtri sì; estremi decimali o di testo e condizioni
    esclusive sì): intervalli di 1 000 righe 4,0 → 5,1 milioni di righe/s. Gli interi del risultato senza `snprintf`;
    nei `VALUES` un letterale da solo si analizza direttamente (caricamento −6 %).
  - **Where:** `src/query/executor.c` `plan_load` (~`:7024-7070`): the scan path copies every row that passes the
    `WHERE` into the source's arena (`source_push`), all of them, before joins, aggregation or `LIMIT` run;
    `query_exec` → `QueryResult` with every cell as a string (`db_api.h`), then the MySQL / HTTP layers encode it.
  - **Why (measured 2026-11-16):** `SELECT COUNT(*), SUM(v) FROM big WHERE pad <> 'x'` over a 57 MB table copies
    ~57 MB per execution: a freshly started process spends half of the scan in page faults of that arena, 8
    parallel scans meet on the process memory map (≈ 3.8× instead of ~7× with the pages cached), memory grows
    with the table (a `SELECT` over a 2 GB table needs > 2 GB), `LIMIT 10` on a big table still reads and copies
    every row, and P2.8's "stream a 2 GB result with flat memory" cannot be done. `make bench` (2026-11-16):
    `scan_aggregate` is 15 % slower relative to SQLite than in 1.3 (39 vs 46 queries/s); the same number was
    measured at the start of the 1.4 audit session (`e9c4ee6`), so it comes from the earlier 1.4 work (page
    format 2, decimals, statistics) — cause not isolated yet; check it first with this item.
  - **Do:** pull-based operators (open / next / close) for scan, filter, project, nested-loop and hash join,
    aggregate, sort, limit; copy only the columns a later operator uses (column pruning); aggregates and
    `COUNT(*)` consume rows straight from the page view; `LIMIT` without `ORDER BY` stops the scan; a cursor
    API in `db_api.h` (`db_query_open` / `db_query_next` / `db_query_close`) used by the MySQL protocol, the
    HTTP API and the CSV / SQL export; keep `QueryResult` as a convenience wrapper over the cursor.
  - **Done when:** that `COUNT(*)` allocates O(1) memory; `SELECT * FROM t LIMIT 10` on a 1 GB table reads
    one page chain prefix; `SELECT *` on a 2 GB table streams through PDO with flat RSS; 8 readers ≥ 6× on
    the P1.10 test with a warm allocator.
  - **Partly done (2026-11-16):** (1) *column pruning* — the binder counts the references to every column of a
    source (`Source.needc`, also for `*` expansion, `USING` / `NATURAL`, correlated references from
    subqueries, index probe and range columns); the scan subtracts the references inside the read-time filters,
    which are already evaluated on the page view, and copies into the arena only the text columns still used
    later (the others become NULL in the copied row). (2) *early stop* — a single-table query with
    `LIMIT` and no `ORDER BY`, grouping, `DISTINCT`, window functions, `SQL_CALC_FOUND_ROWS`, post-read
    conditions or correlation stops reading at `OFFSET + LIMIT` rows. Measured on the 57 MB table:
    `SELECT COUNT(*) … WHERE pad <> 'x'` 47 → 20 ms, `SELECT * … LIMIT 10` 56 → 8 ms,
    `… WHERE v = 5 LIMIT 3` 11 → 0.02 ms; P1.10 scans: one reader 246 → 145 ms, 8 readers 316 → 250 ms for
    32 scans. Tests: a block in `tests/test_sql.c` (text columns used only in `WHERE`, in `ORDER BY`, `GROUP BY` /
    `HAVING`, correlated subqueries, `USING` / `NATURAL`, `*`, window partitions, `EXISTS`, `LIMIT` / `OFFSET`);
    differential fuzzing against SQLite (280 000 queries, 0 different).
  - **Streaming results (2026-11-16):** a top-level `SELECT` on one table without `ORDER BY`, grouping,
    `DISTINCT`, window functions, `LIMIT` or correlation runs in blocks of 2 048 rows read (`Source.bscan`
    keeps the heap scan open between blocks, `scan_rows` is the scan loop shared with the normal path); every
    block goes through the same pipeline and is handed to a sink (`db_execute_stream`, `DbRowSink`), then
    freed. The MySQL text protocol uses it: column definitions with the first block, one packet per row,
    packets beyond 4 MB moved to an unlinked temporary file (`mw_spill`, sent by `my_send` before the rest);
    an error after rows becomes an `ERR` packet (allowed by the protocol). Measured in a new process on a
    129 MB table: peak memory **+23 MB** streamed instead of +425 MB. Tests: `tests/test_durability.c` §11
    (fresh process, 64 MB table: streamed peak below 32 MB and below half of the materialised one),
    `tests/test_server.c` (131 072 rows of 1 KB through the MySQL protocol, all received).
    `SELECT COUNT(*) FROM t [WHERE …]` (one table, no grouping, no index probe) counts during the scan on the
    page view without copying rows: +17 MB peak on the 129 MB table (the page cache), test in §11.
    `scan_aggregate` is back within 15 % of the 1.3 ratio (`make bench`: 39.9 vs SQLite 29.3).
    **Still open:** queries with `ORDER BY` / `GROUP BY` / joins / other aggregates still materialise
    (pull-based operators and an external sort are needed); the prepared-statement (binary) protocol, cursors
    and the HTTP API do not stream yet.
  - **Chiuso il 2026-12-12 (criteri "Done when" verificati):** `COUNT(*)` conta sulla vista della pagina in memoria
    costante; `LIMIT 10` legge solo l'inizio di una catena di pagine; `SELECT *` di 2 GB passa a blocchi con RSS
    piatta; 8 lettori sulla tabella di P1.10 (130 000 righe da 400 byte, cache calda) **7,6×** con `pad <> 'x'` e
    **6,6×** con `SUM(v) … WHERE v > 3`. Ultimo ostacolo trovato col campionamento gdb: `bp_fetch` e `bp_unpin`
    prendevano il latch della partizione in scrittura anche per una pagina già in cache, e 8 `COUNT(*)` si
    mettevano in fila (1,07×). Ora il colpo in cache prende il latch in lettura, con pin e bit di riferimento
    atomici; sfratto, caricamento e cambi della tabella hash restano in scrittura. Il `COUNT(*)` puro resta poco
    scalabile (1,3×, 0,7 ms per esecuzione: i thread si contendono la parola del rwlock), irrilevante in assoluto.
    **Seguito, fuori dai criteri:** nei join le tabelle dopo la prima si caricano intere (hash join a partizioni su
    disco non fatto).
  - **Review 2026 Update (v1.5.0):** `make bench` 2026-11-24: `range_scan` 0.29–0.33× SQLite. A trial that skipped the per-row re-check of exact integer range bounds gained nothing; the cost is the RID-by-RID heap fetch and turning every cell into a string in `QueryResult`. The binary protocol (`COM_STMT_EXECUTE`, cursors) and the HTTP API still materialise. Schedule after P1.17: streaming per connection pays off once connections run concurrently.

- [~] **P1.17 `[ENGINE]` One statement at a time server-wide: every MySQL-protocol command, and even the login, waits for any other running statement** — `[reproduced]` · **Size:** `XL` · **Deps:** `P1.18` (only for concurrent writers on one table)
  - **Where:** `src/server/server.c:4427-4430` (`COM_QUERY`, `COM_STMT_PREPARE`, `COM_STMT_EXECUTE`, `COM_INIT_DB` all go through `my_enter`), `:3812-3822` (`my_enter` → `exec_begin`), `:758-764` (`exec_begin` locks `exec_mx`, declared at `:168` as "una richiesta alla volta sul motore"), `:4302-4304` (login takes `exec_mx` around `db_session_new`); `src/bridge/db_api.c:81-82` (`db_lock` = exclusive `g_db_rw` for every statement), `:2784-2795` (`db_session_enter`: one active session `g_active`, ~20 globals swapped by `session_save` / `session_load`). The only parallel read path, `db_execute_readonly` (`db_api.c:2907`), is used by the HTTP API alone (`server.c:961`).
  - **Why:** reproduced on a 16-core machine with PHP 8.5.13 `mysqli` against `segvault-server --mysql-port 13306` (probe `/tmp/sv_audit_probe/q.php`): four concurrent CPU-bound `SELECT`s of 303 ms each completed at 0.30 / 0.61 / 0.92 / 1.22 s — fully serialized, and their *connect* alone waited 303–611 ms; four concurrent `SELECT SLEEP(1)` took 4 s; a `SELECT 1` sent 0.3 s into a 0.92 s `INSERT … SELECT` waited 621 ms to log in. A PHP site served by an 8-worker php-cgi pool therefore gets single-core database throughput, and one slow report query stalls every other page, new logins and the desktop editor (same engine lock, `db_api.c:81-82`). MariaDB/MySQL serve each connection in its own thread with row-level locking ("InnoDB employs Row-Level Locking", mariadb.com/kb/en/innodb-lock-modes/). The README comparison row "Letture che non aspettano le scritture (MVCC) ✅" (`README.md:153`) does not hold over the MySQL protocol.
  - **Do:** (1) route read-only statements of a session with no open transaction — and, after P1.19, every consistent read — through the shared-lock path (`db_execute_readonly`, extended to prepared statements and cursors) without `exec_mx`; (2) replace the single swapped active session (`g_active` + `session_save/load`) with an explicit `DbSession*` carried in `ExecCtx`, so several sessions are inside the engine at once; (3) split `g_db_rw` into finer latches: catalog rwlock (DDL exclusive), per-table latch for heap / index structure changes, the existing buffer-pool partitions (P1.10), a WAL append mutex; (4) login never waits for the engine (`db_session_new` only allocates). Rejected: a process per connection (buffer pool and lock manager in shared memory, cross-process latches — much harder on Windows); one engine thread fed by a queue (still serial CPU).
  - **Fase 1 fatta (2026-12-01):** sul protocollo MySQL una `SELECT` fuori da una transazione (testo e
    `COM_STMT_EXECUTE`, che riusa l'albero già analizzato) non entra più nel motore in esclusiva: `db_session_read` /
    `db_session_read_prepared` la eseguono col lock in lettura, con lo stato della sessione (database, `LAST_INSERT_ID()`,
    `FOUND_ROWS()`) e le righe a blocchi; il resto (o una tabella in scrittura in una transazione aperta) torna alla
    via normale. Login, `COM_INIT_DB` e l'`USE` del login non prendono più `exec_mx` (`db_session_use`). Trovati per
    strada: `proc_begin` chiamava `db_current_database()`, che prende il motore **in esclusiva**, a ogni comando (così
    ogni comando aspettava le letture delle altre connessioni, e la lista dei processi mostrava il database della
    sessione attiva); un lettore che riprendeva il lock in lettura (flag delle colonne del risultato MySQL) poteva
    bloccarsi per sempre con uno scrittore in coda (lock non rientrante con precedenza agli scrittori: ora
    `db_rd_lock` conta per thread); `FOUND_ROWS()` dopo una SELECT mandata a blocchi era 0. Misura
    (`tests/test_server.c`, 16 CPU): 4 SELECT da 93 ms in parallelo in 96 ms (prima 377), login + `SELECT 1` durante
    le letture 0 ms (prima ~300). TSan pulito. **Resta:** una scrittura lunga ferma ancora tutte le letture (lock del
    motore esclusivo per ogni scrittura: latch più fini, punto (3)), e le sessioni sono ancora scambiate in globali
    (punto (2)).
  - **Fase 2, passo A fatto (2026-12-02): una scrittura lunga non ferma più le letture.** Uno statement DML al primo
    livello cede il motore alle letture in parallelo che aspettano, nei punti sicuri (`engine_yield`, chiamato da
    `g_yield_hook`: ogni 64 modifiche applicate o righe inserite, ogni 256 righe lette / valutate / preparate, nei
    controlli del ChangeSet): nessun altro lock interno tenuto, strutture coerenti. `g_writer_mx` (preso da ogni
    accesso esclusivo, lasciato anche in `engine_step_out`) impedisce a un altro scrittore di entrare durante la
    cessione. Uno statement senza transazione registra le sue modifiche sotto un id di statement (`stmt_tx`, contato
    come transazione corrente da `tx_now` e dalla protezione delle pagine), così i lettori ne leggono la versione
    confermata; tolte a fine statement. Versione confermata **incrementale** per la via parallela (`SnapInc`):
    posizioni RID -> origine, origini con l'immagine confermata, righe cancellate, mappe chiave -> origini per colonna
    costruite a richiesta, avanzata solo con le modifiche nuove e condivisa dai lettori della stessa finestra (prima
    ogni lettura ricostruiva tutto: con un UPDATE da 300 000 righe in corso l'UPDATE passava da 0,5 a 100 s).
    Misura (300 000 righe, `UPDATE … WHERE s LIKE …`, un lettore per chiave in parallelo): lettura peggiore **7,5 ms**
    (prima: ferma per tutto l'UPDATE), 10 500 letture servite durante l'UPDATE, UPDATE +26 % con le letture (+4 %
    senza lettori, per le immagini registrate). Test in `tests/test_sessions.c` (3 lettori durante un UPDATE di 60 000
    righe: mai una somma a metà, nessun rifiuto, cessioni avvenute).
  - **Passo B fatto (2026-12-02): una lettura lunga non ferma più le scritture.** Una SELECT su una tabella sola
    (via parallela; niente join, subquery, viste, UNION, CTE) che la legge per intero cede il motore fra una pagina e
    l'altra se uno scrittore aspetta (`reader_yield`, `heap_set_page_hook`), poi continua leggendo la versione del suo
    inizio: una `SnapInc` privata, costruita alla prima cessione dalle modifiche aperte e avanzata con tutte quelle
    arrivate dopo, di chiunque. Le modifiche finite restano in `g_chg` (marcate `ended`) finché c'è una lettura che può
    cedere (`g_ry_live`); un ROLLBACK aggiunge una voce di annullamento per ogni modifica annullata (`CHG_UNDO`) e la
    versione privata disfa esattamente quello che quella modifica aveva fatto (diario `SpJ`; i CLR rimettono le righe
    negli stessi slot). Le scansioni con versione confermata incrementale mettono le righe confermate cambiate al loro
    posto d'origine (`page_orgs`) invece che in fondo: le pagine già lette restano lette, nessuna riga spostata o
    cancellata dopo si perde o si ripete. Gli statement che cambiano altro che righe registrate (DDL, VACUUM, CALL,
    MERGE, utenti, funzioni dell'utente, tabelle con trigger, ROLLBACK di una DDL) prendono `g_stmt_rw` in esclusiva
    prima di cominciare, cioè aspettano la fine delle letture sospese (`stmt_gate`; le letture lo tengono in lettura per
    tutto lo statement); righe, COMMIT, ROLLBACK, SET, SHOW no. Anche i prepared statement registrano le modifiche
    sotto un id di statement (`exec_tracked`). Misura (1 milione di righe, 2 lettori che fanno scansioni con
    aggregato di continuo, uno scrittore con transazioni brevi): **19 000 scritture in 2 s, media 0,10 ms** (prima: 9,
    media 226 ms: ognuna aspettava la fine delle scansioni), ogni lettura con COUNT / SUM del suo inizio. Test in
    `tests/test_sessions.c` (scansioni durante spostamenti, DELETE + INSERT, ROLLBACK, `COUNT(*)`, e una DDL che
    aspetta). Limiti: le modifiche finite si accumulano in memoria finché la lettura più lunga non finisce; una
    lettura lunga cede pagina per pagina, quindi con scritture continue rallenta (le scritture hanno il motore per la
    maggior parte del tempo: un solo scrittore alla volta). Dopo: più scrittori insieme su tabelle diverse (latch per
    pagina) per il throughput; letture lunghe con join / indici che cedono.
  - **Lettura multipla fatta (2026-12-03): ogni SELECT della via parallela cede, non solo quelle su una tabella.**
    Fra una pagina e l'altra di una scansione della query principale o di una sorgente materializzata mentre la si
    prepara (vista, tabella derivata, WITH, rami di UNION: `SelectPlan.may_yield`, `heap_scan_allow_yield`; mai le
    subquery nelle espressioni o laterali, che girano dentro una riga), se uno scrittore aspetta. Dopo la prima
    cessione ogni tabella letta dallo statement, in qualunque punto (join, subquery, viste), ha una versione privata
    all'inizio S, costruita quando la si legge (`heap_set_snapshot_resolver` → `rv_resolve` / `rv_build`: modifiche
    aperte in S più tutte quelle dopo, con `TxChange.end_seq` = istante della fine). Le modifiche finite si liberano
    appena nessuna vista viva le può chiedere (`rv_register` / `rv_horizon`: orizzonte della vista più vecchia; prima
    restavano finché c'era una lettura sospesa qualunque, cioè per sempre con letture continue); `g_stmt_rw` e la
    registrazione si prendono solo alla prima cessione (niente costa a chi non cede). Trovato per strada:
    `chg_append_undo` leggeva la voce da annullare dopo aver riallocato `g_chg` (uso dopo free, ASan). Misura
    (`tests/test_sessions.c`, 2 × 20 000 righe, 2 lettori continui, 1 scrittore che sposta importi fra le tabelle,
    0,7 s per forma): JOIN 5 555 scritture, UNION 7 703, JOIN con vista 3 936, subquery scalare 4 782, UNION in tabella
    derivata 5 513 (prima 29: aspettava la fine di ogni lettura), WITH 5 463, LEFT JOIN derivato 5 323, GROUP BY su
    join 4 894, subquery correlata per riga 1 971; ogni lettura ha il totale di un commit (9 forme, 0 errori). TSan e
    ASan puliti. **Anche dentro una transazione** (stesso giorno): una SELECT semplice di una sessione con una
    transazione aperta va per la via parallela (`db_session_read` / `_prepared`, e il server MySQL la manda lì con lo
    stato "in transazione"): vista attiva da subito (`g_ry.view`, risolutore), con le modifiche della transazione come
    sono (`sinc_own`); READ COMMITTED vede l'inizio dello statement, REPEATABLE READ la vista della transazione, la
    stessa della via normale (campi `rr_*` della sessione). SERIALIZABLE, `FOR UPDATE` / `FOR SHARE`, funzioni
    dell'utente, information_schema: via normale. Una tabella senza righe diverse dalla vista si legge senza versione
    privata, quindi con gli indici (REPEATABLE READ: intervallo 5 µs, chiave 3 µs, come READ COMMITTED).
    **Resta:** dopo una cessione gli indici ordinati e gli alberi non si usano per le tabelle cambiate (intervalli →
    scansione).
  - **Resta (2026-12-03):** le letture sono a posto (parallele, anche su più tabelle e nelle transazioni, cedono e non
    aspettano); resta la parte delle scritture: più scrittori insieme (**P1.23**, dopo CR-M5) e le DDL che aspettano
    solo le loro tabelle (**P1.22**). Poi la voce si chiude.
  - **Done when:** the probe (4 parallel 300 ms `SELECT`s) finishes in < 0.45 s on ≥ 4 cores and `SELECT 1` during a long write answers in < 5 ms; a new `tests/test_server.c` case with 8 concurrent MySQL connections; `make bench` gains wire scenarios (P3.14) with `mysql_readers_8` ≥ 5× `mysql_readers_1`; `make test-tsan` clean.

- [x] **P1.18 `[ENGINE]` Write locks are per table: two transactions changing different rows of the same table serialize (1205 after the lock timeout)** — `[reproduced]` · **Size:** `XL` · **Deps:** `P1.17`
  - **Where:** `src/bridge/locks.c:65-70` (`LkEntry` keyed by database + table name), `:266` (`lk_acquire`), `src/bridge/db_api.c:1525-1536` (each statement acquires table locks, held to COMMIT); listed as a limit in `README.md:229-230`; P1.7 closed with "Longer term: row-level write locks".
  - **Why:** probe `/tmp/sv_audit_probe/eng.c` (two in-process sessions, `db_set_lock_wait_timeout(1000)`): A `BEGIN; UPDATE t SET v = 1 WHERE id = 1`, then B `UPDATE t SET v = 2 WHERE id = 2` waited 1 000 ms and failed with "Lock wait timeout exceeded … (a table is in use by another session's open transaction)". Web workloads write different rows of the same hot table from many requests (PHP sessions in the database, carts, WooCommerce orders, Laravel's `jobs` table polled by queue workers). InnoDB "locks only the index record found" for a unique search (dev.mysql.com/doc/refman/8.4/en/innodb-transaction-isolation-levels.html).
  - **Do:** row locks in the lock manager: table-level intention modes (IS / IX / S / X) plus a per-table hash of row locks keyed by primary-key value (by RID for tables without a key — `UPDATE` can move a row, `LOG_UPDATE_MOVE`); `UPDATE` / `DELETE` / `SELECT … FOR UPDATE` lock the rows they touch after the `WHERE` probe; escalate to a table X lock above ~5 000 row locks per statement; deadlock detection reuses the wait-for graph (`locks.c:215`). No gap locks under READ COMMITTED (as InnoDB); a unique check against an uncommitted insert waits on that row's lock. Rejected: page locks (every insert hits the tail page); commit-time write-write conflict detection only (PHP code does not retry transactions).
  - **Done when:** `tests/test_sessions.c`: A and B update different rows of one table, both commit, B waits < 10 ms; same row → B waits until A commits; crossed rows → 1213; a duplicate key against an uncommitted insert waits for its outcome; bench `writers_4` on one table ≥ 3× `writers_1` once P1.17 lands.
  - **Fatto, prima parte (2026-12-01):** lock per riga decisi prima di eseguire, come quelli delle tabelle
    (`row_lock_refine` in `db_api.c`): `UPDATE` / `DELETE … WHERE pk = v [OR / IN / AND …]` e `INSERT … VALUES` prendono
    sulla tabella un lock d'intenzione **IX** (compatibile con IX, non con S / X: `locks.c`, modi a bit) e un lock X per
    ogni chiave toccata (voce `tabella\x1f<hash>`; chiave intera esatta o testo piegato come la collation _ci, spazi
    finali tolti: due forme della stessa riga danno lo stesso lock, una collisione fa solo aspettare). Solo su tabelle
    senza trigger, senza chiavi esterne (né proprie né che la riferiscono), con chiave primaria di una colonna intera o
    di testo, senza colonne generate, e senza togliere valori UNIQUE (UPDATE di colonne UNIQUE e DELETE con UNIQUE oltre
    la chiave restano col lock X): una riga rimessa da un ROLLBACK non si scontra mai con una confermata nel frattempo.
    Più di 64 chiavi, scansioni, sottoquery, `INSERT … SELECT` / `IGNORE` / `ON DUPLICATE` / `RETURNING`: lock X della
    tabella come prima. Il resto per tenere insieme più transazioni sulla stessa tabella: la versione confermata per chi
    legge si costruisce dalle modifiche di **tutte** le transazioni aperte tranne la sua (`snapshot_build`); una pagina
    con modifiche aperte di un'altra transazione non riceve spazio nuovo (`heap_set_page_guard`, mappa pagina →
    transazioni ricostruita a fine transazione), così il ROLLBACK di ognuna trova sempre il posto per rimettere le sue
    righe; `lk_release_reads` rimette IX dopo una SELECT nella stessa transazione. Trovato per strada:
    `db_session_end` su una sessione rimasta attiva lasciava `g_active` su memoria liberata (con il group commit chi
    rientrava nel motore aspettava per sempre; il bench lo faceva). Test (`tests/test_sessions.c`, 159 verifiche):
    righe diverse senza attesa, stessa riga in attesa del COMMIT, righe incrociate → deadlock, chiave di un INSERT non
    confermato → attesa dell'esito, lettori con due scrittori, ROLLBACK con le stesse pagine riempite da un'altra
    transazione, crash con due transazioni intrecciate sulla stessa tabella (recupero), stress di 6 sessioni che
    trasferiscono importi fra 40 conti con 2 lettori che controllano la somma confermata (≈16 000 COMMIT, ≈5 300
    ROLLBACK, ≈10 000 letture: somma sempre giusta) e riavvio; ASan e TSan puliti. Bench `commit_full_8_shared`
    (8 sessioni, FULL, righe diverse di **una** tabella): 4 733 commit/s (1 sessione 1 353; SQLite 1 043).
  - **Fatto dopo (2026-12-01):** la versione confermata usa gli indici per le ricerche per chiave (righe dell'indice
    nella versione confermata + righe modificate o cancellate da altri, tutte dal filtro: 207 ricerche su 60 000 righe
    in 1 ms invece di una scansione per ricerca). Le letture in parallelo non prendono più lock S: controllano i
    titolari in conflitto (`lk_conflicts`) e, se nessuno scrive, nemmeno quello (contatore atomico dei titolari X / IX):
    `readers_16` 1,17 → 2,76 milioni di letture/s (SQLite 2,75). Fuzzer differenziale con indici secondari: 700 000
    query, 0 differenze.
  - **Fatto dopo, chiavi esterne:** un `INSERT … VALUES` in una tabella figlia prende IS sul padre (modo nuovo, in
    conflitto solo con X) e S sulla chiave riferita: figli in parallelo, un figlio aspetta un padre non confermato
    (entra dopo il COMMIT, errore di chiave esterna dopo il ROLLBACK) o un padre che si sta cancellando. UPDATE / DELETE
    su tabelle con chiavi esterne o riferite (anche da se stesse: prima una tabella autoreferenziale non aveva voci in
    più nella LockSet e un DELETE prendeva lock per riga mentre CASCADE / RESTRICT leggevano righe altrui) restano col
    lock della tabella. 189 verifiche, TSan pulito.
  - **Resta:** chiavi primarie di più colonne; UNIQUE secondari per DELETE; `SELECT … FOR UPDATE` per righe (oggi X
    sulla tabella: la coda dei job di Laravel resta in fila).
  - **2026-12-04:** chiavi primarie di più colonne (`row_where_keys_multi`, `row_key_combine`: hash dei testi canonici
    delle colonne nell'ordine della chiave; WHERE con tutte le colonne in AND, anche più gruppi in OR; INSERT con tutte
    le colonne; DELETE solo senza UNIQUE oltre la chiave, `table_has_unique_beyond_pk`), anche per `FOR UPDATE`.
    `NOWAIT` ora vale (errore 3572 invece di aspettare; prima ignorato). **Trovato e corretto:** `SELECT … FOR UPDATE`
    senza chiave nella condizione prendeva S sulla tabella come una lettura: due worker della coda di Laravel leggevano
    lo stesso job e all'UPDATE uno finiva in deadlock; ora X sulla tabella (attesa al SELECT, come MySQL). Test in
    `tests/test_sessions.c` (331). **Resta:** UNIQUE secondari per DELETE.
  - **2026-12-04, dopo:** `SKIP LOCKED` (`skip_locked_prepare`, `skip_locked_rows`): su una tabella con chiave di una
    colonna che il risultato riporta, IX sulla tabella, la query senza LIMIT / OFFSET, poi le righe prese con `lk_try`
    nell'ordine fino al LIMIT; le righe non confermate di altri hanno il loro lock X e restano fuori. Senza la chiave
    nel risultato o con join / GROUP BY: X sulla tabella (si aspetta, come prima). Tre worker della coda di Laravel
    prendono tre job diversi senza aspettarsi (`tests/test_sessions.c`, 340; ASan e TSan).
  - **2026-12-04, sera — chiusa:** `DELETE` per righe anche su tabelle con UNIQUE oltre la chiave. Dopo l'esecuzione,
    col motore ancora preso, X sui valori UNIQUE delle righe tolte (`uq_lock_deleted`: le immagini delle righe nelle
    voci delle modifiche; voce `tabella\x1fu<hash del gruppo di colonne e dei valori>`); un `INSERT` prende X sui
    valori UNIQUE che scrive (NULL nessuno; un valore calcolato, un DEFAULT non NULL o un AUTO_INCREMENT: la tabella
    intera, come prima). Chi reinserisce un valore tolto da una transazione aperta aspetta il suo esito, e due INSERT
    dello stesso valore si aspettano (prima il secondo falliva subito come duplicato anche se il primo veniva poi
    annullato). Scartato un lock unico "UNIQUE in movimento" per tabella: `DELETE …; INSERT …` di due transazioni
    (tabelle pivot) sarebbe finito in deadlock. Solo colonne intere e di testo (gli altri tipi: la tabella). **Trovato:**
    il ROLLBACK di un DELETE rimette la riga senza controllare i UNIQUE: senza questi lock uno stress di 6 sessioni
    lasciava 21 duplicati (ora 0); lo stato in sospeso è per thread (`_Thread_local`: mentre una sessione aspetta un lock
    le altre preparano i loro statement, una prima versione globale lasciava 8 duplicati). Test
    `tests/test_sessions.c` (358: attese verificate come "Lock wait timeout", non come duplicati; stress dei UNIQUE).

- [x] **P1.19 `[ENGINE]` Isolation level is misreported (`@@transaction_isolation` = SERIALIZABLE) and `SET … ISOLATION LEVEL` is silently ignored; transactions only get READ COMMITTED** — `[reproduced]` · **Size:** `L` · **Deps:** `P1.18` (locking reads)
  - **Where:** `src/query/executor.c:2779-2780` and `src/server/mysql_wire.c:379` (two hand-kept copies of the variable table, both `"transaction_isolation", "SERIALIZABLE"`); `src/query/parser.c:5014-5016` (every `SET` is accepted: "Si accettano tutte"); READ COMMITTED since P1.7 (plain `SELECT` releases its S locks at statement end; committed-version snapshot per statement).
  - **Why:** probe `eng.c`: `SET SESSION TRANSACTION ISOLATION LEVEL REPEATABLE READ` → OK; `SELECT @@transaction_isolation` → `SERIALIZABLE`; inside one transaction A reads `v = 0`, B commits `v = 9`, A's second read returns `9` (non-repeatable read). MySQL and MariaDB default to REPEATABLE READ ("The default isolation level for InnoDB is REPEATABLE READ", dev.mysql.com/doc/refman/8.4/en/innodb-transaction-isolation-levels.html; same on mariadb.com/kb/en/set-transaction/). Code written for MySQL (read-check-write in a transaction, reports reading several tables as one snapshot) silently gets weaker guarantees, and anything that inspects the variable is told the strongest level. The two variable tables already disagree (`innodb_version` exists only in `mysql_wire.c:383`; probe: `SELECT @@innodb_version` fails in-process).
  - **Do:** (1) now: one shared system-variable table; report `READ-COMMITTED`; `SET [SESSION | GLOBAL] TRANSACTION ISOLATION LEVEL` / `transaction_isolation = …` either takes effect or leaves a warning (`SHOW WARNINGS`); (2) REPEATABLE READ as snapshot isolation: take the committed-version snapshot at the transaction's first read and keep it to COMMIT (today `try_snapshot` is per statement); writes and `FOR UPDATE` read the latest committed row under row locks (InnoDB semantics); make it the default like MySQL once benchmarked. Rejected: true SERIALIZABLE with predicate / gap locks (cost; rarely used by MySQL applications).
  - **Done when:** the probe returns `0` twice under REPEATABLE READ and `0` then `9` under READ COMMITTED; `@@transaction_isolation` follows `SET`; cases in `tests/test_sessions.c` and, over the wire, `tests/test_mysql.c`.
  - **Fixed (2026-11-28):** per-session level in `db_api.c` (`g_iso`, saved with the session; `SET TRANSACTION` without `SESSION` = next transaction only, `GLOBAL` = new sessions, error inside an open transaction or for a bad value); `@@transaction_isolation` / `@@tx_isolation` / `SHOW VARIABLES` / `information_schema.SESSION_VARIABLES` report it (default `READ-COMMITTED`, both variable tables). REPEATABLE READ and SERIALIZABLE keep a transaction's S locks to COMMIT and skip committed-version reads (`reads_hold_locks`): the probe reads `0` twice while the writer waits; READ COMMITTED reads `0` then `9`. Not done: REPEATABLE READ as snapshot isolation (needs committed version history, not only the undo of open transactions) — the lock-based level is stronger, with less concurrency, documented in `docs/FORMATS.md`. Found on the way: the lexer dropped `global.` from `@@global.x`, so `SELECT @@global.v` read the session value and `SET @@global.v` set the session. Tests: `tests/test_sessions.c`, over the wire `tests/test_server.c`.
  - **REPEATABLE READ come InnoDB (2026-12-03):** le SELECT semplici di una transazione REPEATABLE READ leggono la vista
    presa alla prima di loro (`rr_install`, registrata come le viste delle letture che cedono: le modifiche finite dopo
    restano finché la transazione è aperta), con le modifiche della transazione stessa come sono (`sinc_own`: la
    posizione e l'origine che le davano una versione vecchia spariscono; una riga propria nello slot di una riga della
    vista cancellata da altri si legge insieme a quella, `HeapOrg.keep_cur`; `ROLLBACK TO` le rimette dal diario).
    Nessun lock S tenuto fino a COMMIT: chi scrive non aspetta più chi legge. UPDATE / DELETE / `FOR UPDATE` /
    `FOR SHARE` leggono l'ultima versione sotto lock, come InnoDB; SERIALIZABLE resta coi lock. Uno statement non sicuro
    eseguito durante la transazione (scrittura su tabelle con trigger, VACUUM, ...) rinnova la vista
    (`g_unsafe_epoch`, contato solo dopo l'esecuzione e solo con viste già vive); le DDL aspettano comunque la
    transazione aperta (lock globale). Test (`tests/test_sessions.c`, `rr_test`): somma e conteggio invariati mentre
    un'altra sessione aggiorna, cancella, inserisce e sposta righe, ricerche per chiave, join e subquery nella vista,
    UPDATE proprio sull'ultima versione, INSERT / DELETE propri, ROLLBACK TO, slot riusato, rinnovo. Il livello
    **Predefinito cambiato in REPEATABLE READ il 2026-12-07** (decisione dell'utente del 2026-12-05): le prove
    `rr_test` qui sopra sono quelle del livello predefinito; READ COMMITTED resta impostabile con `SET`.

- [x] **P1.20 `[PERF]` No group commit: a `synchronous = FULL` COMMIT fsyncs the log while holding the engine's exclusive lock** — `[code]` · **Size:** `M` · **Deps:** `P1.17`
  - **Where:** `src/bridge/db_api.c:2596-2600` (`db_commit` holds `db_lock`, exclusive `g_db_rw`), `:2066-2070` (COMMIT record + `wal_flush`), `src/tx/wal.c:162-174` (`wal_flush` → one `sv_fsync` per commit).
  - **Why:** each committing session holds the whole engine for one fsync (bench `commit_full`: 1.2 k commits/s on NVMe, `make bench` 2026-11-24); on a laptop HDD, network share or encrypted volume (5–10 ms per fsync) that is 100–200 commits/s for the *whole server*, with every reader stalled meanwhile. Group commit (several transactions' records flushed by one fsync) is the standard remedy [not-verified: no MariaDB group-commit page fetched in this review].
  - **Do:** after appending the COMMIT record, release the engine lock and wait on "flushed LSN ≥ my LSN"; the first waiter fsyncs once for everything appended so far and wakes the others (leader / follower). The transaction's locks are released only after its LSN is durable (strict 2PL kept). Rejected: weakening FULL (`synchronous = NORMAL` already offers that trade-off).
  - **Done when:** a new bench scenario `commit_full_8` (8 sessions, FULL) reaches ≥ 4× `commit_full`; the crash-point tests of `tests/test_durability.c` pass with the shared flush.
  - **Fatto (2026-12-01):** il record COMMIT si scrive nel file col motore in esclusiva, poi la sessione esce dal
    motore (e dal turno del server) e aspetta in `gc_wait` (`src/bridge/locks.c`): il primo che arriva fa un solo
    fsync per tutto ciò che è già scritto, gli altri lo aspettano; i lock della transazione si liberano dopo (2PL
    stretto). Vale per `COMMIT` e per le scritture in autocommit con `synchronous = FULL`; annidato (profondità > 1)
    resta l'fsync sul posto. Il checkpoint che riscrive il file del log ferma i leader (`gc_hold` / `gc_release`,
    nuova epoca: chi aspettava è già su disco); un fsync fallito è definitivo come prima, e il log si accorcia solo se
    il file è ancora quello. Contatori in `DbEngineStats` (`log_group_fsyncs`, `log_group_waits`). Bench nuovo
    `commit_full_8` (8 sessioni, FULL, una tabella ciascuna; `bench_suite --only commits,commits8`): **4 554
    commit/s contro 1 298 di una sessione (3,5×; SQLite 1 055 con 8 connessioni)**. `test_durability` (557) verde.
    Con 8 sessioni sulla **stessa** tabella non si raggruppa ancora: il lock X della tabella le mette in fila (P1.18).
  - **Altre misure contro SQLite (bench, 2026-12-01) e correzioni:** `rollback` 123 → 25 000/s dopo un caricamento
    grande (il ROLLBACK rileggeva tutta la zona di log portata da un checkpoint: ora solo se serve) e la mappa dello
    spazio libero non si butta più a ogni ROLLBACK (20 000 rollback 1 015 → 464 ms); resta ~0,3× SQLite (il log si
    rilegge dal file a ogni ROLLBACK). `bulk_load` 0,31× → 0,57× (il checkpoint durante un caricamento in una
    transazione scriveva un record per `write`; chiavi intere senza `snprintf`); resta il parser sugli INSERT lunghi.
    `cold_start` 95 → 178/s (chiusura a vuoto senza catalogo né fsync); SQLite 1 250/s, la prima query del bench è
    un `COUNT(*)` che scansiona.
  - **2026-12-02, `ROLLBACK` 26 k → 53 k/s (SQLite 91 k):** il profilo (campionatore SIGPROF, niente perf) diceva
    che quasi tutto il tempo era in chiamate di sistema: a ogni ROLLBACK il buffer del log veniva scritto, il file
    riaperto e riletto. Ora il WAL tiene in memoria la coda del file (fino a 4 MB, `WAL.tail`) e `wal_undo_tx_cache`
    legge i record da lì e dal buffer non ancora scritto (`read_log_ex`; se qualcosa non torna, dal file come prima);
    e a fine statement il log va nel file solo fuori da una transazione aperta. Resta: il parser sugli INSERT
    (11 µs per 10 righe) e l'apertura (`cold_start` 0,19×: il primo `COUNT(*)` legge e controlla ogni pagina; SQLite
    conta le celle delle pagine senza leggere le righe).
  - **2026-12-02, intervalli 6,1 → 7,0 M righe/s nel processo (SQLite 9,1 M):** un terzo del tempo era malloc / free
    di un testo per valore del risultato (`key_set` → `strdup`, poi `orows_free`). Le righe calcolate da `arm_exec`
    tengono i testi in un'arena del loro `ORows` (`sarena`, `orows_set`); `rows_append` copia i testi quando sposta
    righe fra insiemi con proprietari diversi. Resta: le celle di `QueryResult` (una malloc per riga, API), la copia
    nell'arena della sorgente (`view_push`) e l'ordinamento dei RID dell'intervallo (`mi_range_locked`).

- [x] **P1.21 `[PERF]` Memoria del server con dati più grandi della cache: 802 MB contro i 382 di MariaDB (5 milioni di righe, cache 256 MB)** — `[reproduced]` · **Size:** `M` · **Deps:** `none`
  - **Misura (2026-12-02, `make bench-wire` con `ROWS=5000000 CACHE_MB=256`, RSS campionato ogni 0,5 s):** 1,4 GB
    durante il caricamento, 545 MB dopo il COMMIT, 1,5 GB durante le `COUNT(*)` in parallelo, 800 MB alla fine.
    Una sonda nel processo con un contatore di `malloc` per punto di chiamata ha trovato tre cause.
  - **Fatto (2026-12-02):**
    - **una colonna senza indice diventava "ricerca per chiave"** (`find_probe`): con `WHERE anno = 2001` il piano
      sceglieva la colonna anche senza indice, poi leggeva comunque tutta la tabella, ma intanto saltava
      l'aggregazione durante la scansione e copiava le righe trovate (650 MB allocati da 24 `COUNT`, picchi nelle arene
      di glibc dei thread). E con `WHERE a = 1 AND b = 2`, `a` senza indice e `b` indicizzata, l'indice di `b` non
      si usava mai (scansione completa). Ora una costante sceglie solo colonne indicizzate; le correlate restano.
    - **pagine della cache fuori dall'heap** (`page_alloc` in `src/storage/page.c`): ogni pagina era una `malloc` da
      4 KB in mezzo alle allocazioni di indici e righe, quindi dopo un caricamento grande 190 MB di heap libero
      restavano residenti (`malloc_trim` non poteva renderli). Ora lastre da 1 MiB allineate (`mmap` /
      `VirtualAlloc`), le lastre vuote tornano al sistema (2 di scorta); con ASan le pagine restano `malloc`.
    - **indice in memoria più compatto**: il testo di ogni chiave stava due volte (mappa e `lkeys`, due `strdup` da
      32 byte) e ogni lista di un RID era un'altra `malloc` da 32 byte; ora il testo una volta sola in un'arena
      dell'indice (la mappa lo prende in prestito, `StrMap.borrowed`) e il primo RID nell'arena (`RidList.inl`).
      Picco del caricamento di 5 M righe in una transazione 1,67 → 1,20 GB di `malloc` vive.
    - Risultato sul protocollo, 5 M righe: **RSS a fine bench 800 → 435 MB** (MariaDB 382), 372 MB subito dopo il
      caricamento (545), picco del caricamento 1,4 → 1,1 GB; nessun picco durante le scansioni.
  - **2026-12-02, filtri veloci:** `WHERE intero <op> intero` sui byte della riga (`fast_preds` / `fast_pass` in
    `select.c`, usati da `scan_rows`, `gagg_scan`, `count_scan`): `COUNT(*) … WHERE anno = 2001` su 100 000 righe
    4,4 → 1,5 ms; sul protocollo la scansione filtrata 1 572 → 4 197 q/s (MariaDB 984) e la pagina mista da 12 query
    785 → 1 376 pagine/s (MariaDB 823: era l'ultimo scenario sotto MariaDB, 0,91×). Con 5 M righe: RSS 440 MB
    (MariaDB 382).
  - **Fatto dopo (2026-12-02), chiusura con memoria limitata:** costruttore degli alberi in streaming
    (`bpt_builder_*` in `bptree.c`, `bpt_build` ne è un involucro); gli alberi delle colonne indicizzate senza indice
    in memoria si costruiscono dalla tabella con un ordinamento esterno (`tree_from_table`: blocchi da 32 MB ordinati,
    file temporanei quando non basta, fusione; se una chiave supera `BPT_MAX_RIDS` si rifà la fusione con una voce per
    riga) e quelli degli indici pigri fondendo l'albero base con le modifiche in memoria (`tree_from_lazy`), invece di
    materializzare l'indice intero. Import di 741 MB / 1,8 M righe: picco 413 → 235 MB (chiusura 308 → 80 MB di
    `malloc`). Test: `test_sql` con blocco da 4 KB (decine di run, forma con una voce per riga, albero usato dopo il
    riavvio). Nota: `test_durability` conta 507 controlli invece di 613 dal commit del ROLLBACK in memoria: i punti
    di "power cut" sono le `write` del log, e dentro una transazione non se ne fanno più a ogni statement (61 → 25,
    51 → 15); ogni scrittura rimasta è verificata come prima.
  - **Fatto dopo, scorte della cache:** frame usati + buffer di scorta entro la capacità (`spare_put`): prima le pagine
    nuove di un caricamento si creavano da zero mentre le sfrattate restavano come scorte, fino a un'altra cache
    intera (340 MB di pagine con 256 MB di cache). 5 M righe sul protocollo: **RSS 440 → 354 MB (MariaDB 382)**.
  - **Resta:** durante un caricamento in una sola
    transazione gli indici e l'elenco delle modifiche (`g_chg`, 48 byte per riga, raddoppi con copia) crescono senza
    limite; la prima `WHERE citta = v ORDER BY id LIMIT n` dopo un caricamento costruisce l'indice leggendo tutta la
    tabella (gli indici secondari non si scrivono durante il caricamento); alberi `TREE_DUPS` in ordine di RID e non
    di chiave primaria (`ORDER BY pk LIMIT n` dopo un riavvio legge tutte le righe del valore).

---

- [x] **P1.22 `[ENGINE]` Una DDL aspetta ogni transazione aperta di ogni sessione, anche su tabelle che non tocca** — `[reproduced]` · **Size:** `M` · **Deps:** `none`
  - **Dove:** `src/bridge/db_api.c:2922` (`stmt_locks`: ogni statement prende una voce globale `"*"` in S, una DDL la
    prende in X), `src/bridge/locks.c:431` (`lk_release_reads` salta le voci con `db < 0`: la S globale resta fino al
    COMMIT).
  - **Perché:** trovato il 2026-12-03: con una sessione in transazione che ha letto una tabella, `CREATE TABLE z` di
    un'altra sessione va in timeout (1205). MySQL usa metadata lock per tabella: una DDL aspetta solo le transazioni che
    hanno usato *quella* tabella. Con un'app che tiene connessioni in transazione (pool, sessioni dimenticate aperte),
    una migrazione non parte.
  - **Fare:** modi d'intenzione sulla voce globale (gli statement IS / IX, compatibili fra loro e con le DDL su altre
    tabelle); una DDL prende X sulle tabelle che nomina (anche quelle delle chiavi esterne, il nome nuovo di RENAME) e
    solo IX sulla globale; X globale resta per quello che non sa dire le sue tabelle (CALL che cambia lo schema,
    DROP DATABASE: X su tutte le tabelle del database). Le viste di lettura (`g_unsafe_epoch`) non cambiano.
  - **Fatto quando:** `tests/test_sessions.c`: A in transazione legge `t`; B `CREATE TABLE z` e `ALTER TABLE u` passano
    subito; B `ALTER TABLE t` aspetta il COMMIT di A; deadlock incrociati riconosciuti; TSan pulito.
  - **Fatto il 2026-12-04:** `stmt_locks` in `src/bridge/db_api.c`: la voce globale `*` è IS per gli statement, IX per
    una DDL che dice le sue tabelle (`ddl_table_scoped`: CREATE / DROP / ALTER TABLE, INDEX, VIEW, TRIGGER, PROCEDURE,
    TRUNCATE), X per il resto (DATABASE, VACUUM, OPTIMIZE, BACKUP, SEQUENCE, MERGE, CALL che crea tabelle). Lock dei
    metadati `"\x1d<tabella>"` per ogni tabella dello statement (`ls_add_mdl`): IS fino a COMMIT / ROLLBACK anche per
    le letture (`lk_release_reads` lascia gli IS), X per la DDL; se non ci stanno, si torna a S globale. La DDL prende X
    anche sulle tabelle collegate (chiavi esterne, viste, procedure nominate): prudente, più di MySQL. Test in
    `tests/test_sessions.c` (306: altre tabelle subito, t aspetta, TRUNCATE / DROP aspettano, ROLLBACK e COMMIT di A
    dopo una DDL altrove, figlia di una chiave esterna, deadlock incrociato, DROP DATABASE aspetta tutti). **Effetto da
    sapere:** una DDL di un'altra sessione rinnova la fotografia di una transazione REPEATABLE READ aperta
    (`g_unsafe_epoch`, come gli statement non sicuri): prima la DDL aspettava. `CREATE DATABASE` aspetta ancora tutti.

- [x] **P1.23 `[ENGINE]` Nel motore scrive una transazione alla volta: più scrittori non vanno più veloci di uno** — `[measured]` · **Size:** `XL` · **Deps:** `CR-M5`, `P1.18`
  - **Dove:** `src/bridge/db_api.c` (`db_lock`: `g_writer_mx` + `g_db_rw` in esclusiva per ogni scrittura; sessioni
    scambiate in globali con `session_save` / `session_load`, `g_active`; `g_db.exec_ctx` unico).
  - **Perché:** `make bench` del 3 dicembre: `writers_4` 99 k scritture/s contro `writers_1` 113 k (4 connessioni vanno
    più piano di una). Le letture invece scalano (`readers_16` 2,7 M/s). Un sito con molte scritture insieme (code,
    sessioni nel database, ordini) usa un core solo per scrivere; MariaDB scrive in parallelo su righe diverse.
  - **Fare:** (1) CR-M5: lo stato di sessione e d'esecuzione in `DbSession` / `ExecCtx` invece che in globali;
    (2) latch più fini: catalogo (rwlock, DDL in esclusiva), un latch per tabella per heap e indici, le partizioni del
    buffer pool che ci sono già, l'append del log sotto un mutex (il group commit c'è già); (3) scrittori su tabelle
    diverse insieme, poi sulla stessa tabella su pagine diverse (latch di pagina, dopo P1.18).
  - **Fatto quando:** `writers_4` su tabelle diverse ≥ 3× `writers_1`; stress di `tests/test_sessions.c` (trasferimenti
    fra conti) con 8 scrittori sempre coerente; prove di crash di `tests/test_durability.c` verdi; TSan pulito.
  - **2026-12-07 — tentativo `707f131` annullato (`0c50dca`):** saltava `g_writer_mx` per gli statement con lock di
    tabella, ma `engine_step_out` lo rilascia e riprende sempre: l'attesa di `GET_LOCK` o di un lock di tabella
    sbloccava un lock mai preso e `test_sessions` restava fermo su futex (riprodotto). `writers_4` era comunque
    73 k contro 79 k di `writers_1`: con `g_db_rw` in esclusiva per ogni scrittura non c'è nessun parallelismo da
    guadagnare. Serve prima il punto (1) vero (ExecCtx / sessione per thread) e latch più fini; il commento in
    `db_api.c` ("le sessioni sono scambiate in globali") descrive ancora il limite.
  - **2026-12-11 — passo 1:** `db_execute` fa lexer e parser di INSERT / UPDATE / DELETE / SELECT / REPLACE fuori dal
    lock esclusivo (il parser non ha stato globale mutabile), poi esegue sotto lock come prima. `writers_1` 145 k →
    163 k, `writers_4` 123 k → 134 k: guadagno modesto, perché il parser è ~0,8 µs su ~5,4 µs di un UPDATE puntuale.
    Il resto (esecuzione, heap, indici, WAL) resta serializzato: per il 3× serve lo stato di sessione per thread
    (oggi una sola sessione attiva, `g_active`) e i latch per tabella e per l'append del log.
  - **2026-12-12 — passo 2, corsie di scrittura:** `db_session_write` esegue un UPDATE in autocommit con
    `g_writer_mx` in lettura, la fase D e il lock X della tabella (`lk_try`, rilascio mirato con `lk_release`); il log
    ha un doppio buffer con la write() fuori dal mutex e un'attesa breve delle altre corsie (`LANE_DELAY_SPINS`).
    Misure (UPDATE puntuali, tabelle diverse, btrfs): 1 thread ~145 k/s, 4 thread ~390 k/s = ~2,7× (su tmpfs 2,8×).
    Resta: la write() di btrfs è serializzata dall'inode (~69% del tempo con 4 corsie). Scartata la coda del log
    mappata in memoria: chi legge il file vivo usa la sua dimensione fisica e vedrebbe zeri, più SIGBUS su ENOSPC.
  - **2026-12-12 — passo 3, il 3× c'è (modifica nell'albero di lavoro, non ancora in una commit):** la diagnosi del
    passo 2 era sbagliata. Un campionatore SIGPROF dentro il processo mostra che con 4 corsie il 10–18% della CPU era
    nel sonno e nel risveglio via futex di due mutex tenuti per pochi nanosecondi (`wal->mx` e il mutex della tabella
    dei lock), non nella write() di btrfs: su tmpfs il rapporto era lo stesso. `sv_mx_lock` (`src/platform_lock.h`) e
    `mx_lock` (`src/bridge/locks.c`) ora provano `pthread_mutex_trylock` per 200 giri con `sv_cpu_relax()` prima di
    dormire, come fa già SRWLOCK su Windows. `make bench`, due giri: `writers_1` 136 907 / 140 404,
    `writers_4_tables` 439 794 / 451 252 = **3,2×**. Verifiche del «Fatto quando»: `test_sessions` 399/399,
    `test_durability` 1173/1173, `make test` 131 suite su 131, `make test-tsan` 6 suite su 6 con zero avvisi.
    Restano fuori: 4 scrittori sulla **stessa** tabella fanno 62–64 k/s contro 137–140 k di uno (0,45×, vedi P1.25);
    le corsie valgono solo per gli UPDATE in autocommit. 2026-12-17: P3.17 chiusa, `make check-sizes` di nuovo verde.
  - **2026-12-17 — chiusa in 1.10.0:** sulla stessa tabella la corsia prende IX (non X fino alla fsync) e una striscia
    di 64 mutex serializza solo `executor_run`: la fsync di una corsia si sovrappone allo statement della successiva.
    `writers_4` (stessa tabella) 147 k/s = 7,7× SQLite, 1,13× `writers_1`; il resto è P1.25 (lock di riga).

- [x] **P1.25 `[PERF]` Four writers on the same table barely beat one writer (1.13×)** — `[reproduced]` · **Size:** `L` · **Deps:** `P1.23`
  - **Where:** `src/bridge/db_api.c:2451-2459` (a write lane takes the table X lock with `lk_try`, without waiting: a second writer on the same table leaves the lane and falls back to the exclusive path), `src/bridge/db_api.c:2484-2603` (`db_session_write`), `bench/suite.c:396-416` (rows `writers_1`, `writers_4`, `writers_4_tables`; binary `bench_suite`).
  - **Update 2026-12-17 (1.10.0):** lanes now take the table in IX and serialize only `executor_run` on a striped mutex, so one lane's fsync overlaps the next statement: `writers_4` went from 0.45× to 1.13× `writers_1` (147 k op/s, 7.7× SQLite). Row locks below are still needed for the ≥ 2× target.
  - **Why:** measured on 2026-12-12 with the bench suite, two runs: `writers_1` 136 907 / 140 404 ops/s, `writers_4` (same table) 62 362 / 64 191 ops/s. Adding connections makes the same table slower, not faster. That is the normal shape of a web application (every request updates `sessions`, `orders`, a counter row), so the 3.2× of P1.23 on different tables does not reach it. MySQL / InnoDB in XAMPP and Laragon scales here with row locks `[not-verified: no MySQL run on this machine]`.
  - **Do:** let lanes share a table when their rows are different: take the table lock in IX and the row lock in X through the existing lock table (`src/bridge/locks.c`, row locks from P1.18), and protect the page with the buffer-pool page latch for the in-place update only; keep the fall-back to the exclusive path for anything that moves a row, touches an index tree on disk, or has triggers / foreign keys (the conditions `lane_table_ok` already checks). Then extend lanes from autocommit `UPDATE` to single-row `INSERT` and `DELETE`. Rejected: a per-table writer queue with batching (it raises throughput but keeps one writer at a time and adds latency to every statement); optimistic retry without row locks (wrong under `REPEATABLE READ`).
  - **Done when:** `bench_suite` reports `writers_4` (same table, different rows) ≥ 2× `writers_1` on two runs in a row; `make test-tsan` clean; a new case in `tests/test_sessions.c` has 4 threads updating disjoint rows of one table 100 000 times each and the final sums match.
  - **Done (2026-12-18):** the row-lock plan was not needed. Profiling showed 24.5 µs per op, ~14 µs of it after the statement: `g_lanes_busy` (the group-commit delay waits while it is > 0) was raised **before** taking the table's mutex stripe, so lanes queued on the same table counted as busy and every lane spun all 2000 pauses before its WAL write. Now only the lane holding the stripe counts (`src/bridge/db_session_rw.c`). `bench_suite --only concurrent`, two runs: `writers_1` 134 927 / 137 404, `writers_4` 299 262 / 300 813 = **2,2×** (SQLite 20 k / 18 k), `writers_4_tables` 430 k. `executor_run` stays serialized per table, so correctness is unchanged; row locks would only help once the statement itself, not the fsync, is the bottleneck. Test: `lane_test` in `tests/test_sessions.c`, 4 threads × 100 000 UPDATE on disjoint rows of `ln.same`, sums match (402/402). `make test` green, `make test-tsan` clean.

## P2 — Web Server, Protocol & Custom GUI Excellence

- [x] **P2.16 `[NET]` 64 connections in total for HTTP + MySQL + SMTP: 64 idle MySQL clients take every website down** — `[reproduced]` · **Size:** `M` · **Deps:** `none` (the event-loop part fits P1.17)
  - **Where:** `src/server/server.c:5049` (`max_clients` defaults to 64, 256 with HTTPS), `:5076` (one `conns[]` table for every listener), `:4489-4512` (one thread per connection, 8 MB stack reservation each), `src/server/mysql_wire.c:383` (`@@max_connections` = that same budget).
  - **Why:** probe `/tmp/sv_audit_probe/conns.php` against `segvault-server --mysql-port 13306`: the 65th MySQL connection fails with `1040 Too many connections`, and while 64 MySQL connections are open `GET /api/v1/health` answers `{"ok":false,"error":{"message":"too many connections"}}` — every site on the stack is down too. 64 is easy to reach locally: php-cgi pool + Laravel Horizon / queue workers + `PDO::ATTR_PERSISTENT` + an IDE with several tabs + browser keep-alive. MariaDB's default `max_connections` is 151 [not-verified: value read from a summarised page, mariadb.com/kb/en/server-system-variables/#max_connections].
  - **Do:** separate budgets per listener (HTTP, MySQL, SMTP), MySQL default 151 like MariaDB; when the HTTP table is full, close the least recently used idle keep-alive connection instead of refusing the new request; `--max-connections` and a Settings field; idle connections should cost a small struct, not a thread with an 8 MB reservation — an epoll / IOCP loop parks idle sockets and hands ready requests to a worker pool (same shape as the HTTP/2 inner workers, P2.5). Rejected: only raising the constant (thread stacks and Windows commit charge grow with it).
  - **Done when:** the probe opens 200 MySQL connections while HTTP still answers 200 OK; a `tests/test_server.c` case; limits documented in `docs/API.md`.
  - **Partly fixed (2026-11-28):** `conns[]` holds `max_clients` (HTTP + HTTPS, default 64 / 256) + `max_mysql` (default 151, `--max-connections`, `@@max_connections`) + `max_smtp` (16) slots and `take_slot` (`server.c`) checks the budget of the connection's kind; with the HTTP budget full the oldest idle keep-alive (`conn_idle[]`, set by `serve_one` while it waits for the next request, claimed with a compare-exchange so a request that just arrived is not cut) is shut down and its slot reused. Test in `tests/test_server.c` (4 MySQL slots full + 5th gets 1040, HTTP with its budget full still answers 200 by closing the oldest idle connection); limits in `docs/API.md`. **Still open:** the event loop (idle connections still cost a thread) and a Settings field in the GUI.
  - **Done (2026-12-05):** measured before writing the event loop. 500 idle MySQL connections (greeting only) took the
    server from 11 to 122 MB (~220 KB each), and 102 MB of it was touched thread stack. The cause was not the threads but
    205 KB of `_Thread_local` buffers (`chunk` 64 KB for spooled bodies, `buf` 64 KB in `my_send`, `ini_buf` 50 KB in
    `svc_php_start`, `target` 8 KB) that glibc zeroes for every new thread. Now heap or stack: TLS 15.5 KB, 500
    connections 28 MB (greeting only) or 43 MB with login + a query (~64 KB each); HTTP keeps answering. With that cost
    the event loop is **rejected**: it would mean taking the MySQL session (`DbSession`, thread-local engine state) off
    its thread for the sake of tens of KB per client; MariaDB too uses a thread per connection by default. GUI:
    *Settings > Server > MySQL connections at once* (`server_max_mysql`, 10–10 000, default 151). Test in
    `tests/test_server.c`: 200 logged-in idle connections cost < 160 KB each (fails at 235 KB on the old code; Linux,
    no sanitizers).

---

## P3 — Ecosystem, Testing, Benchmarks & Open-Source Polish

- [~] **P3.9 `[AUDIT]` Finish the code audit of the modules that were only spot-checked**
  - **Pass 2026-11-24 (P3.11 / P3.12 work, ASan):** found and fixed the `join_reorder` heap overflow, the stored
    identifier injection in the GUI, the login-throttle bypass, the `.htaccess` fail-open paths and the HTTP/2
    header drop (see P3.11, P1.16). Grep of every unbounded `strcpy` / `strcat` / `sprintf` in `src/`: all
    bounded by an earlier length check or an allocation sized from the inputs, except `service.c`
    (`build_args`: an option with a value adds two entries but the loop reserved one — with exactly
    `max - 2` entries the terminating NULL went one past the array; fixed). Still to read line by line: the
    rest of `parser.c` / `executor.c`, `regex.c`, `sqljson.c`, widgets.
  - **Where:** `src/query/parser.c` (5 122 lines) and `src/query/executor.c` (11 959 lines: constraint and
    foreign-key enforcement, `ALTER TABLE` rewrite, trigger / routine interpreter, `MemIndex` maintenance on
    write, `sequences.txt` persistence at `:2295-2297`); `src/server/tls.c`, `mail.c`, `rewrite.c`, `proxy.c`,
    `json.c`, `service.c`; `src/query/regex.c`, `sqljson.c`; `src/widgets/*` (20 k lines), `src/platform/win32.c`.
  - **Known so far from spot checks:** mail message ids are parsed with `strtol` and the HTML view is served
    with `Content-Security-Policy: sandbox` inside a sandboxed iframe (`mail.c:383,885-902`); the CA key is
    `chmod 0600` after writing (`tls.c:331-334`, leaving a short window with default permissions); the regex
    matcher has step and depth limits (`regex.c:275,335`); expression depth is bounded in the parser
    (`parser.c:475,612`).
  - **Do:** same method as this pass — read, write a probe or a sanitizer test for each suspicion, add items here
    with `file:line`. Priorities: (1) executor write paths against the crash harness (P3.1), (2) `tls.c`
    certificate and key handling, (3) `proxy.c` response parsing, (4) `rewrite.c` against hostile `.htaccess`.
  - **Done when:** the "Not read line by line" list at the top of this file is empty.
  - **Pass of 2026-12-06:** `src/query/regex.c` read in full. Parser fine (250 nested parentheses, `{m,n}` ≤ 1 000,
    ranges checked, failures free the tree); per-thread cache safe (every caller uses the regex before compiling
    another). **Fixed:** the recursion limit counted levels (4 000) but one level costs more than 256 bytes of stack:
    `(a|b)*c` with capture groups (the `RewriteRule` path) on 1 000 characters overflowed a 1 MB stack before the limit
    and killed the process. Now the limit is 768 KB of stack measured from the start of the search (same reach as
    before on the 8-16 MB threads); the Windows executables get a 16 MB main thread (`-Wl,--stack`), like the other
    threads (`segvault-server --import` and the first GUI queries run there). Test in `tests/test_sql.c` (1 MB thread;
    it crashed before the fix). Minor, left as is: `\n` inside `[ ]` is the letter n, `[:upper:]` ignores the case flag.
    `src/query/sqljson.c` read in full. Every function validates the document first (128 levels), so the recursive
    helpers cannot overflow (checked with 300 000-level documents on all 19 JSON functions). **Fixed, silent wrong
    results:** keys longer than 255 bytes were never found (`JSON_EXTRACT` gave NULL, `JSON_SET` an error); a path over
    1 024 bytes was truncated in `JSON_SET` / `INSERT` / `REPLACE` / `REMOVE`, so the change looked for another
    container and the document came back unchanged; `JSON_SEARCH` returned paths cut at 1 024 bytes. Buffers now as
    long as the path; tests in `tests/test_sql.c` (all four failed before). Minor, left for CR-B10: `JSON_EXTRACT` and
    `JSON_STORAGE_SIZE` on invalid JSON give NULL / a size where MySQL raises an error; `\u` escapes are not checked
    for hex digits. Fuzzer: `SV_FUZZ_LEAKCHECK=N` checks for leaks every N inputs and writes the window to
    `fuzz-leak.txt` (bisect it in a fresh process); it found `... GROUP BY a WITH ROLLUP UNION SELECT 1`: the UNION arm
    replaced the ROLLUP arms (total rows missing from the result, the arms leaked); fixed in `parse_query`, test in
    `tests/test_sql.c`. **Still to read line by line:** the rest of `parser.c` / `executor.c` (now split into smaller
    files, CR-M6) and the widgets.
  - **Pass of 2026-11-16 (written as found):**
    - `tls.c` (read in full): **fixed** — the CA private key (`certs/ca.key`, trusted by the browser after
      `--trust-ca`) and `sites.key` were created by OpenSSL with the default umask and narrowed with `chmod`
      only after the key was written, and got no ACL on Windows; now the file is created private first
      (`sv_fopen_private`: 0600 / owner-only ACL), then written; a `certs` folder created by the server is
      0700 / owner-only. Test: `tests/test_tls.c` checks both keys. **Open (P3.10):** the local CA has no
      X.509 name constraints, so whoever reads `ca.key` can mint a certificate for any domain that the
      machine's browsers accept; leaf certificates are minted for any SNI name a client sends (256-entry cache:
      with `--bind` on a network address a remote client can fill it and new site names fall back to the
      `localhost` certificate).
    - `proxy.c` (read in full): **fixed** — a heap buffer overflow: a backend status line shorter than 8 bytes
      (`HTTP/1.\r\n`) made the precision of `"%.*s"` negative, so `sprintf` copied the rest of the 64 KB header
      buffer, body bytes included, into `out` (`hlen + 128` bytes). Confirmed under ASan; the status line must now
      be `HTTP/1.x NNN` (else 502) and the copy uses `snprintf`. Test: `/short-status` in `tests/test_web.c`.
      Checked and fine: chunked parser (15 hex digits, states), 1xx skipping, hop-by-hop headers, header size
      limit, WebSocket bridging. Noted, not changed: a response with both `Content-Length` and
      `Transfer-Encoding: chunked` is forwarded with both headers (the proxy itself follows chunked).
    - `rewrite.c` (read in full): **fixed** — (1) an out-of-bounds read: the text of the last matching
      `RewriteCond` was copied into a 4 KB buffer but its `%N` captures were computed on the whole text, so a
      capture beyond byte 4096 (e.g. `%{HTTP_HOST}%{REQUEST_URI}` or a long query string) copied stack memory
      into the rewritten URL or the `Location` of a redirect; the copy is now dynamic. (2) a rewritten path
      containing `..` (from a capture) was used for the next rewrite passes: `.htaccess` files and `-f` / `-d`
      checks outside the site root were read and applied (a test shows a parent folder's rule redirecting the
      request); now such a path ends rewriting at once and is refused by the usual checks (404). Tests in
      `tests/test_php.c` (both fail without the fix). Checked and fine: `S=` bounds, `<Files>` glob, nested
      blocks, flag parsing, 414 on overlong results, `MAX_PASSES`. **Noted (low):** `%{ENV:NAME}` exposes any
      environment variable of the server process to whoever writes a `.htaccess` (on a shared classroom
      server: any student site) — limit it to variables set by the site (`E=` flag, not implemented) or a
      fixed allow-list.
    - `json.c` (read in full): no defect found (depth limit 64, surrogate pairs, output never longer than the
      input, numbers by the JSON grammar).
    - `service.c` (read in full): **fixed** — `--install-service --token T` wrote the token into the systemd
      `ExecStart` line (unit file 0644) / the plist arguments, so it was on the service's command line, which
      every local account can read in `/proc/PID/cmdline`; now the token goes into the service environment
      (`Environment="SEGVAULT_TOKEN=…"` / plist `EnvironmentVariables`) and the unit / plist is 0600 (also
      when it already existed); plist strings are XML-escaped (a path with `&` broke the file). Checked by hand
      with `SEGVAULT_SERVICE_DRYRUN=1` + `systemd-analyze verify`. **Not changed:** the Windows Run key keeps
      `--token` on the command line (per-user key; other users need administrator rights to read a process's
      command line); `mkdir -p` / `launchctl` go through `system()` with paths from `$HOME` /
      `$XDG_CONFIG_HOME` in single quotes (only the user's own environment can break them).
    - `mail.c` (read in full): no defect found (line and message size limits, attachments served without a
      file name in the header, message HTML in a sandboxed iframe with a CSP).
    - `regex.c` (read in full): **fixed** — the pattern parser recursed once per `(` with no limit: one statement
      `SELECT 'a' REGEXP '((((…a))))'` with 100 000 parentheses crashed the whole server (stack overflow; any SQL
      user, also `.htaccess` patterns); nesting is now limited to 250. Test in `tests/test_sql.c`. Matching was
      already bounded (2·10⁶ steps, depth 4 000).
    - `sqljson.c` (read in full): **fixed** — the `LIKE` matcher of `JSON_SEARCH` recursed once per character
      (stack overflow with a 90 000-character value and pattern) and was exponential with several `%`
      (`'%a%a…%b'` on a short string never returned); now iterative with backtracking to the last `%` only.
      Tests in `tests/test_sql.c`. Every other recursive helper receives documents already checked by
      `sj_valid` (depth ≤ 128).
    - `executor.c` `like_match_esc` (the SQL `LIKE`): **fixed** — same two problems as `JSON_SEARCH`: one
      recursion per `%` (stack overflow with 60 000 `%`) and exponential time (`'%a%a…%b'`); now iterative.
      Tests in `tests/test_sql.c` (escape, `_`, case, empty strings).
    - Depth probes (one forked process per case, stacks of 1, 2, 4 and 8 MB): the parser refuses expressions
      deeper than 128 levels and over-nested derived tables; procedures, functions and triggers stop with
      "nested too deeply"; recursive CTEs stop at 1 000 steps / 10⁶ rows; views at 16 levels; `REPEAT` / `LPAD`
      stop at 16 MB. All hold with a 2 MB stack, but **with 1 MB a chain of nested views crashed the process**.
      **Fixed:** the server's connection threads and the HTTP/2 worker pool get an explicit 8 MB stack
      reservation (`SV_THREAD_STACK`; Windows took the executable's default of 1-2 MB, Linux `ulimit -s`).
      **Noted (usability):** a flat `a + b + c + …` of more than 128 terms is refused as "too complex" (the
      AST is a left-deep tree evaluated recursively) — generated SQL summing many columns can hit it.
    - Executor write paths (probes with a 1 MB stack): an `ON DELETE / ON UPDATE CASCADE` chain of 20 000
      self-referencing rows is deleted in 24 ms without recursion problems; two triggers inserting into each
      other's table stop with "nested too deeply"; recursive CTEs, procedures and functions are bounded.
    - `win32.c` (process launching, clipboard and text conversion paths read; the rest of the file not yet):
      URLs and files are opened only for `https://` / local server addresses and existing regular files.
      **Fixed:** a window title over 255 UTF-16 units left the converted buffer without a terminator; the
      text-drawing buffer did not check `realloc`; a clipboard conversion returning 0 led to reading an
      uninitialised byte. Linux `xlib.c` launch paths (`xdg-open`, zenity / kdialog via `execv`, descriptors
      closed) are fine.
    - `executor.c` sequences (`sequences.txt`): **fixed** — the file was rewritten with `remove` + `rename` and no
      `fsync` (a power cut in between lost it: every sequence restarted from its start, giving values already
      used), write errors were ignored, and a name with a space (`` `my seq` ``) was not read back. Now: temporary
      file written, checked and synced, atomic replace; names %-encoded; `NEXTVAL` saves a reserve of 32 values
      ahead (one `fsync` per 32 calls, like PostgreSQL's sequence cache) so a value is never given twice after a
      crash, and fails with an error if the state cannot be saved; a clean shutdown saves the exact values.
      Tests in `tests/test_durability.c` §10b (100 `NEXTVAL` ≤ 8 `fsync`s, exact continuation after a clean
      shutdown, no repeat after a crash, name with a space).
    - `executor.c` long waits: **fixed** — `SLEEP(n)` slept up to 60 s per call without looking at `KILL QUERY` or
      `--timeout` (`SELECT SLEEP(60) FROM t` held the engine for hours); it now sleeps in 50 ms slices and stops
      (error "Query cancelled") when the statement is cancelled. Test: the `KILL QUERY` block of
      `tests/test_server.c` kills a `SLEEP(30)` within seconds. Infinite `WHILE` loops in procedures and
      functions were already cancellable (probed). **Noted:** `GET_LOCK` / `RELEASE_LOCK` / `IS_FREE_LOCK` are
      no-ops that always succeed (MySQL named locks are not implemented: applications that use them for
      mutual exclusion get none).
    - `src/widgets/csv_import.c` (read in full; it parses files that come from outside): no memory defect —
      numeric values are checked before being written unquoted, text values escape `'` and `\`. The column
      limit was still 64 ("the engine's limit"): raised to 1 024 like the engine (P1.11). New fuzz target
      `csv` (also in `.github/workflows/fuzz.yml`): 5.3 M inputs in 90 s, no sanitizer error.
      `sql_text.c` statement splitting falls back to the heap past 64 statements (fine).
    - The fuzz harness (`tests/fuzz/fuzz.c`) had stopped working after P1.11 (a static `TableSchema` with no
      column storage: every target died at start-up under UBSan); fixed with `schema_new`.
  - **Review 2026 Update (v1.5.0 spot audit):**
    - *GUI thread still takes the engine lock directly* — `[code]`: `update_session` runs after every statement and calls `update_completions` (`src/widgets/window.c:151-161`, `107-128`), which lists every database, table and column through `db_list_*` on the UI thread; so do `refresh_tree` (`:760-779`), the Designer sync in the draw path (`:5632` → `src/widgets/schema_view.c:233,253`, `sm_load`) and the users panel (`src/widgets/users_view.c:98,104`). Each call takes the exclusive `g_db_rw` (`src/bridge/db_api.c:2632-2671`). The work itself is cheap (probe `/tmp/sv_audit_probe/comp.c`: 2 000 tables / 20 000 columns rebuilt in 9.5 ms), but while the server runs a long statement (P1.17) the window freezes until it ends. Fix with P1.17: catalog reads under a shared catalog latch, or through `ui_exec` like the editor's queries.
    - *Recursion and size guards hold* — `[reproduced]`, probe `/tmp/sv_audit_probe/deep.c`: deleting the root of a 20 000-row self-referencing `ON DELETE CASCADE` chain (21 ms, no stack growth), a trigger inserting into its own table ("nested too deeply"), an unbounded `WITH RECURSIVE` (stops at 1 000 steps / 1 000 000 rows), 100 000 nested parentheses and 20 000 nested scalar subqueries ("more than 128 nested levels"), 5 000 nested derived tables, 200 000 nested JSON arrays — all refused cleanly, no crash. Note: MySQL caps cascades at 15 levels [not-verified]; SegVault is more permissive.
    - *Windows platform layer* — `[code]`: per-monitor DPI v2 with fallbacks and `WM_DPICHANGED` handling (`src/platform/win32.c:82-112`, `334`) — fine.
    - *Nightly fuzzing is failing* — `[reproduced in CI]`: the scheduled `fuzz` workflow of 2026-11-24 (run 45394474620, target `exec`, seed = run number 8) failed with LeakSanitizer "66 728 byte(s) leaked in 3 allocation(s)" from `parse_select_core` (an `ASTNode` of a nested `SELECT` arm, `src/query/parser.c` via `parse_query`, `db_execute_impl`). The saved `fuzz-crash.bin` (a mangled `MERGE` / upsert) is only the last input — it does not leak on the current tree (replayed under ASan: lexer error, no leak) — so the leaking input is one of the earlier ones in that run. A leak per malformed statement grows a long-running server's memory under hostile or buggy clients. Re-run of the same target and seed on the 1.5.0 tree: see the note below.

- [x] **P3.11 `[ARCH]` Hard-coded caps that silently drop data, rules or rows** — audit 2026-11-17 — all findings fixed 2026-11-24, plus two security findings (identifier injection, login throttle bypass)
  - **Root cause:** fixed-size arrays sized for "nobody will ever have more than N" with a `&& n < N` guard in the
    loop that fills them. The guard keeps memory safe but discards everything past N **without telling anyone**.
    Raising an engine limit (P1.11: 1024 columns, dynamic table / database lists) does not raise these copies,
    so every such cap is a latent bug that appears exactly when a real (migrated XAMPP) project is opened.
  - **Rule for new code:** a cap is either (a) dynamic, (b) equal to the engine limit it mirrors (use the
    `SV_MAX_*` constant, never a literal), or (c) enforced with a visible error / "N more" note. Never a silent
    `&& n < 64` in a filling loop.
  - **Findings** (each [code] unless marked):
    1. **`.htaccess` deny rules dropped — security, fail-open.** `src/server/rewrite.c:49` `deny_files[16]`,
       `:190` `if (deny && h->ndeny < 16)`. From the 17th `<Files>` / `<FilesMatch>` block with
       `Require all denied` / `Deny from all` on, the rule is ignored and the file is **served**. Big
       WordPress / plugin `.htaccess` files reach this. Do: dynamic list; on allocation failure deny the whole
       directory (fail closed). [reproduced] — **Fixed 2026-11-17:** `deny_files` grows (doubling from 8); if
       it cannot grow, the whole directory is denied. Test `tests/test_php.c`: 20 `<Files>` deny blocks, the
       20th file gets 403 (was 200), a file outside the blocks still 200.
       **Same file — fixed 2026-11-24:** `Cond pending[32]` dropped `RewriteCond` lines past 32, so the rule fired
       with fewer conditions than written. Now dynamic. Reading the file further found four more fail-open paths,
       all fixed: (a) a `RewriteCond` with a pattern our regex engine rejects was dropped and its rule fired
       **unconditionally** for that condition; (b) `malloc` failure for `r.conds` kept the rule with no conditions;
       (c) an `.htaccess` that exists but cannot be opened (`EACCES`, or `EMFILE` on a busy server) was treated
       as absent, so its `Require all denied` was ignored; (d) directories past `MAX_LEVELS` (32) were dropped.
       Now: a rule whose pattern or conditions cannot all be loaded stays in the list as a **disabled
       placeholder** (never fires, keeps its slot so `S=n` and `[C]` still count it); (c), (d) and an OOM while
       growing the rule list deny the directory (403, as Apache answers 403/500). Tests in `tests/test_php.c`:
       40 conditions with the 40th false (was 403, now 200) and true (403); broken condition (rule not fired);
       `S=1` over a disabled rule; `chmod 000 .htaccess` → 403.
    2. **Named sites deleted from `server.ini` — config loss.** `src/widgets/server_view.c:210`
       `site_name[32]`, `:306` reads at most 32 `site.NAME=` lines, `:322` `web_save` rewrites the file with only
       those, `:404` `SvSite sites[32]`. The CLI accepts 64 (`src/server/main.c:196,254`). Changing the web
       folder or PHP path in the GUI erases sites 33+. Do: one shared limit (or dynamic), and rewrite the file by
       replacing only the keys the panel owns, keeping unknown lines.
       **Fixed 2026-11-24:** the panel keeps every `site.NAME=` line (dynamic `SvSite*`, passed straight to the
       server, which validates names and copies them); `web_save` rewrites only `web_folder=` / `php_cgi=` and
       copies every other line verbatim, through tmp + `fsync` + rename (new `sv_fclose_replace` in
       `src/platform_compat.h`); a `server.ini` over 1 MB or unreadable is never rewritten.
       **Found while there, fixed:** the GUI wrote `server.token` (the HTTP API token) with plain `fopen`, i.e.
       0644 / inherited ACL — now `sv_fopen_private` + atomic replace. `settings.ini`, saved queries
       (`remove` + `rename` left a moment with no file), the session files, the ER positions and **the user's
       own `.sql` files saved from the editor** were truncated in place, so a crash or full disk mid-save left
       an empty / cut file; all now written to a sibling file and swapped in (editor save keeps the file mode
       and writes symlinks in place).
    3. **ER diagram: tables piled at (0,0)** — [reproduced]. `src/widgets/schema_model.c:236`
       `int order[512]; float key[512]` in `sm_auto_layout`: tables past 512 in one level are never placed.
       600 tables without foreign keys (typical MyISAM schema from XAMPP, WordPress multisite): 88 tables stay
       stacked at the origin, also after "Arrange". **Fixed 2026-11-17:** `order` / `key` allocated for
       `m->nt` tables. Test `tests/test_schema_model.c`: 600 tables, all placed (was 88 unplaced).
    4. **Users panel hides table grants.** `src/widgets/users_view.c:297,329,502` show and hit-test only the
       first 4 table-level grants, no "N more" line (the database list has one); the others cannot be seen or
       revoked from the GUI. Fetch is capped at `UV_MAX_TG` = 64 (`:14`) as well.
       **Fixed 2026-11-24:** users, databases and table grants are dynamic (`UV_MAX_USERS` 128 and `UV_MAX_DBS`
       64 were silent caps too, and the user list did not scroll: users past the panel height were invisible);
       the table-grant section scrolls with a "1-4 of N" header; the user list scrolls and follows the
       selection. **Security finding while there — stored identifier injection, fixed:** the panel built
       `GRANT … ON %s.* TO u` / `REVOKE ALL ON %s.%s` from database / table names **without quoting** and ran
       them with `exec_statements` (several statements, as the GUI administrator). The engine accepts
       ``CREATE DATABASE `x.* TO bob; DROP DATABASE victim; GRANT SELECT ON y` ``, so any user with `CREATE`
       (a web app's MySQL account) could make the admin's next click on that row run `DROP DATABASE`
       [reproduced: the name is stored and the generated text parses as three statements]. Same class
       elsewhere: `DROP DATABASE %s` (confirm dialog), the editor snippets `SELECT * FROM %s` / `SHOW CREATE
       TABLE %s` (run by the user's next Run-all), the GUI dump (`CREATE DATABASE %s; USE %s;` and
       `INSERT INTO %s` — a re-imported dump ran the name), `db_get_objects_sql` (views / triggers / routines in
       dumps), `SHOW GRANTS` output (replayed by user-copy scripts), CSV import and SQL export (also broke on
       keyword names such as `order`). And the backtick-quoted sites were not safe either: a **string literal is
       accepted as a name** (`CREATE DATABASE 'q`x'`, `CREATE INDEX 'i`j'`, CTAS aliases), so a name could hold
       a backtick and close the quotes; backtick names could hold newlines (breaking `-- comment` lines in
       dumps). Fix, two layers: (1) engine — `sv_name_ok` (`include/common.h`): a new database / table /
       column / index / constraint / view / sequence / trigger / routine name must be non-empty, without
       backtick or control characters, checked in the executor DDL paths (create, CTAS, ADD / RENAME COLUMN,
       RENAME TO, ADD CONSTRAINT) and again in `catalog_add_db/table/view/index` (`SV_BAD_NAME`); existing
       objects stay addressable. (2) GUI — every generated statement goes through `sql_ident`
       (`src/widgets/sql_quote.h`), which refuses names it cannot quote; dumps refuse to write a partial file
       (a table that cannot be read or an OOM used to produce a "successful" truncated dump). `SHOW GRANTS`
       quotes names like MySQL. The MySQL wire `USE` (handshake / `COM_CHANGE_USER` / `COM_INIT_DB`) used
       `%.63s`: a longer name was cut and the session landed in another database — now whole or rejected
       (`my_use_db`). The grid-edit `USE \`%.60s\`` had the same truncation, so an edit could hit the
       same-named table of another database; now it aborts if the `USE` fails. Tests: `tests/test_sql.c` (name
       rules on every DDL path; `x; DROP …` stays a legal quoted name), `tests/test_auth.c` (quoted `SHOW
       GRANTS`), `tests/test_engine.c` (CSV with `order,select,date` headers). Not unit-tested: the GUI call
       sites (no harness for `window.c` / `users_view.c`); reviewed line by line.
    5. **ER diagram database menu: first 64 databases only.** `src/widgets/schema_view.c:232`
       (`v->dbs[64]`); the engine allows 100 000. **Fixed 2026-11-24:** dynamic list; the menu shows as many
       rows as fit under the button, scrolls with the wheel ("1-20 of 300 · scroll"), opens on the current DB.
    6. **`SHOW PROCESSLIST` over the MySQL protocol: 256 rows max.** `src/server/server.c:3851`
       `Row rows[256]` (plus ~430 KB of `buf` on the stack); the HTTPS default for `max_clients` is 256
       (`server.c:5003`), so a busy server truncates the list an admin uses to find what to `KILL`.
       **Fixed 2026-11-24:** rows and text buffers on the heap, one per `max_clients`.
    7. **Recursive CTE: only the first 64 `UNION` arms.** `src/query/executor.c:5921` `ASTNode* arms[64]`;
       arms past 64 are ignored (rare, but a wrong result, not an error). **Fixed 2026-11-24:** arms counted and
       allocated; test in `tests/test_sql.c` (70 anchors + a recursive arm: 139 rows).
    8. **Mail catcher: 64 attachments per message.** `src/server/mail.c:308,374` — the rest disappear.
       **Fixed 2026-11-24:** dynamic list; `tests/test_mail.c` sends 70 and downloads the 70th.
    9. **Grid editing: read-only above 64 columns.** `src/widgets/grid_edit.h:31-34`, `window.h:216-221`,
       `window.c:1947,1980,2071` (`types[64]`, `vals[64]`). Not silent ("Read-only: too many columns"), and every
       access is guarded by `grid_edit_cell_ok`, but a 100-column table from XAMPP cannot be edited in the grid.
       The `window.c` stack arrays read past 64 if that guard is ever relaxed: make them `num_cols`-sized
       together with `GridEdit`. **Fixed 2026-11-24:** `GE_MAX_COLS` = `SV_MAX_COLUMNS` for `GridEdit`, the
       draft-row arrays and the `window.c` buffers (one constant, rule (b)); `result_set_row` refuses wider
       results; the window-teardown loop freed only 64 draft values (leak). Test: a 100-column table edited at
       column 100 in `tests/test_grid_edit.c`.
    10. **Login throttling bypass — security, found by the "done when" grep.** `src/server/server.c`
       `login_fail[64]`, LRU by (user, address): alternating password guesses for `root` with 64 invented user
       names evicted `root`'s entry, so its back-off never started (unlimited guesses at full speed)
       [reproduced: the new test logs in with 200 on the old code]. **Fixed 2026-11-24:** 1024 slots
       (`LOGIN_SLOTS`); a new entry never evicts one that is still making someone wait while a non-blocking one
       exists; a second counter per address alone (`LOGIN_FREE_FAILS_ADDR` = 20) for non-loopback clients
       (loopback is exempt: every local app shares 127.0.0.1 and one misconfigured app must not lock the others
       out); a successful login clears only its own pair. Test: `tests/test_server.c` (blocked user stays 429
       after 80 failures under other names).
  - **Already fixed (2026-11-17):** result grid, Designer and ER model were capped at 64 columns
    (`TABLE_VIEW_MAX_COLS`, `DESIGN_MAX_COLS`, `SM_MAX_COLS`) and showed only the first 64 of a wide table
    without a word; at the cap `design_add_column` did nothing, so naming the "new" column renamed column 64
    (`RENAME COLUMN c63 TO c100`, seen in the test). Now: grid widths allocated per result, ER columns
    allocated per table, Designer = `SV_MAX_COLUMNS`. Tests: 100-column tables in `tests/test_table_design.c`
    (load all, add the 101st) and `tests/test_schema_model.c`.
  - **Done when:** every finding above is dynamic or reports the cap; a grep for `&& [a-z_]+ < [0-9]+` in filling
    loops under `src/widgets`, `src/server`, `src/bridge` finds only bounded, documented cases.
  - **Grep 2026-11-24, remaining hits (all bounded on purpose):** chart series 64 / 400 sampled rows and export
    column-width sampling (1000 / 2000 rows: widths only, every row is written); primary-key columns 8
    (`db_tools.c`, `schema_model.c`: = `SV_MAX_KEY_COLS`, see P3.12); PHP pool refs 8, FastCGI argv 76,
    MIME nesting 12; settings rows 32 per section (UI);
    `EXECUTE … USING` 64 variables (P3.12 #5, loud). One more silent cap found by the grep and fixed: HTTP/2
    `hpack_decode` (`src/server/h2.c`) dropped every header after the 512th of a block (the request went on
    without them); now the block is refused (`GOAWAY`), like HTTP/1's 431, and a failed `strdup` no longer
    leaves a NULL value.
  - **Grep again 2026-12-06 (code added since: Redis, `segvault.json`, procs):** four more silent caps, all fixed with
    tests. (1) Redis `SCAN` (`src/server/resp.c`): the results of one call stopped at 1 024 inside a hash bucket, but
    the cursor moved to the next bucket, so the rest of that bucket was never returned; now a bucket is always read
    whole (dynamic array; COUNT stays a hint, ~1 000 per call). Test: 5 000 keys, every one returned once. (2)
    `segvault.json` (`src/server/server.c` `php_manifest`): extensions after the 40th, settings after 80 lines and
    values of 500 bytes or more were skipped; the request buffer for the settings was 2 KB; a file over 16 KB was read
    in half. Now dynamic, the buffer is 16 KB (the file limit) and a larger file is refused with a message. (3) PHP
    pools (`src/server/fastcgi.c`): `fcgi_pool_spawn` kept the first 36 `-d` settings, `argv` 76 entries, the Windows
    command line 4 400 bytes (truncated by `snprintf`); now all dynamic (Windows: CreateProcess reports an error past
    32 767 characters). Test: a `segvault.json` with 90 settings and a 600-byte value in `tests/test_php.c`. (4) The
    project folders watched for `procs` stopped at 64 (later projects never started their processes); now a growing
    list. Remaining hits are the bounded, documented ones above (FastCGI argv 76 is no longer one of them).

- [x] **P3.12 `[ARCH]` Engine limits still sized for the pre-1.5 world (loud, but below MySQL)** — audit 2026-11-17 (1 fixed 2026-11-24, all fixed 2026-12-11)
  - **Why it matters:** these fail with an error, so no data is lost, but they turn a working XAMPP project
    (dump import, ORM query, WordPress plugin) into "Too many …" on the first run. Several are the same
    literal 64 that P1.11 removed for columns.
  - **Findings** (limit here → MySQL / MariaDB):
    1. `UPDATE … SET` and `ON DUPLICATE KEY UPDATE` / `ON CONFLICT DO UPDATE`: **64 columns**
       (`SV_MAX_SETS`, `src/query/parser.h:227`; checks `parser.c:2393,2426,2668`) → no limit. A table can now
       have 1024 columns but cannot be fully updated or upserted in one statement (Laravel `upsert`, Doctrine
       full-entity `UPDATE`). **Fixed 2026-11-24:** `set_cols / set_exprs / set_tables / set_texts` and
       `dup_cols / dup_exprs` are heap lists grown by `upd_set_room` / `ins_dup_room` (the fixed arrays also made
       every `ASTNode` ~12 KB larger, since they sit in the node union); `SV_MAX_SETS` = 4 × `SV_MAX_COLUMNS`
       only stops absurd text and is named in the message. Executor: `exec_update` allocates the column-index
       array, the upsert's temporary UPDATE node borrows the insert's names, multi-table UPDATE gives each target
       a slice of one buffer. Tests (`tests/test_sql.c`): a 300-column table updated, upserted with `ON DUPLICATE
       KEY UPDATE` and `ON CONFLICT DO UPDATE`, and updated through a self-`JOIN`, each in one statement.
    2. `JOIN`s per `SELECT`: **8** (`parser.h:274` `joins[8]`, `parser.c:1901`) → 61. WordPress `meta_query`
       with several clauses self-joins `wp_postmeta` once per clause; Magento EAV queries exceed 8 joins.
       **Fixed 2026-11-24:** 61 tables as in MySQL (`SV_MAX_JOINS` 60). `joins` is a heap list; the plan's
       ~22 per-source arrays (`Source` alone is 1.3 KB) are carved from one block sized to the query's real
       table count (`plan_alloc_src`) instead of a fixed `MAX_SOURCES` in every plan — a 2-table query
       allocates less than before, not more; source masks widened to `uint64_t`. Tests: a 12-way self-join, a
       61-table `LEFT JOIN` chain, and the 62nd table refused with the limit in the message.
    3. Indexes per table: **16** (`SV_MAX_INDEXES`, `include/common.h:44`, `schema.c:1224`;
       `SV_MAX_KEY_DEFS` `parser.h:156`) → 64. Constraints per table: **16** (`SV_MAX_CONSTRAINTS`,
       `SV_MAX_CONS_DEFS`). Columns per key: **8** (`SV_MAX_KEY_COLS`, `src/catalog/schema.h:69`) → 16.
       Dumps of schemas with many indexes / foreign keys fail at `CREATE TABLE`. `SV_MAX_KEY_COLS` is part of
       the catalog format (`schema.c:539,589` write/read fixed 8 slots): raising it needs a catalog version.
       **Fixed 2026-11-24 (indexes and constraints):** 64 indexes and 64 constraints per table (formats v6/v7
       already store the counts, so no format change; the v4/v5 loaders use frozen `SV_V5_*` = 16 so old
       catalogs still migrate). Work tables (`schema_new`: derived tables, CTEs, `information_schema`, routine
       variables) no longer carry 16 + 16 index / constraint slots (~30 KB zeroed each time); only `CREATE
       TABLE` reserves constraint slots (`schema_new_aux`), `schema_dup` exactly the source's. The ENUM check
       constraint was silently skipped when the constraint list was full — now an error. `CREATE TABLE`
       constraint / key lists are heap (`ast_cons_add`, `ast_key_add`). Tests: a mysqldump-style table with 20
       `KEY`s and 20 `FOREIGN KEY`s (enforced, and kept across two restarts and a `CHECKPOINT`); 65 keys
       refused. **Key columns 8 → 16 done 2026-11-24:** `SV_MAX_KEY_COLS` 16 (`Index.cols`, `Constraint.cols/ref_cols`,
       parser key / FK lists, `KEY_BUF` 4096 so a 16-part key never falls back to "not indexed", `MemIndex.col`,
       FK info in `db_api.h`, GUI grid-edit / ER / db-tools buffers); catalog v8 writes only `ncols` key
       columns, v6 / v7 keep reading 8 fixed slots, v4 / v5 use frozen `IndexV5` / `ConstraintV5` (layout
       still checked by the `TableSchemaV5` static assert). Tests: 12-column PK, enforced 16-column UNIQUE,
       12-column FK, 17 refused. **To do:** a restart test for a 16-column key (v8 variable encoding).
    4. `ORDER BY`: **8** expressions (`SV_MAX_ORDER`, `parser.c:2242`); `GROUP BY` / `ROLLUP`: **16**
       (`SV_MAX_GROUP`, `parser.c:2059,2073`; `:2059` also tests the literal `16` twice) → no limit.
       **Fixed 2026-11-24:** heap lists (cap 4096, named in the message); `ROLLUP` / `CUBE` / `GROUPING SETS`
       keep 32-bit set masks and say "up to 32" instead of shifting past bit 31 (`WITH ROLLUP` over 64
       expressions would also have overrun the 64-entry set array). The compound-query `corder` is allocated
       per plan instead of a fixed array. Tests: 22-key `ORDER BY`, 41-expression `GROUP BY`, the ROLLUP error,
       10-key `ORDER BY` on a `UNION`.
    5. `MERGE`: 8 `WHEN` clauses, 32 columns / values in the `INSERT` branch (`parser.c:3407,3423,3448`)
       (**fixed 2026-11-24:** heap lists, 256 clauses / 1024 columns; the `INSERT` column list now uses its own
       count instead of the value count);
       stored routines: 32 parameters, `CALL` 32 arguments (`parser.c:3255,3526`); window functions per query 16
       (`executor.c:5707`); `EXECUTE … USING` 64 variables (`src/bridge/db_api.c:1608`).
    6. Misleading messages: table-function alias column list `alias(c1, …)` allows 8 names
       (`parser.c:1849`, `parser.h:193`) and the `MERGE` insert column list 32 (`parser.c:3441`), but both
       report "Expected a column name" instead of the limit.
    7. Silent optimisation cut-offs (correct results, slower plans): join reordering skips `SELECT *` that
       expands past 64 columns (`executor.c:6941`) and queries with 128+ conjuncts (`executor.c:6845`).
       **Fixed 2026-12-11:** the `SELECT *` list is heap-sized (up to `SV_MAX_COLUMNS`) and the conjunct lists of
       `join_reorder` (`select_plan.c`) are sized to the query; test with 150 conjuncts in `tests/test_sql.c`.
  - **Side effect worth more than the limits — `ASTNode` 66 KB → 3.3 KB (fixed 2026-11-24):** every parse
    node (each `SELECT`, subquery, expression statement, routine statement, prepared statement) is one union, and
    `create_view.definition` / `create_trigger.body` were inline `char[SV_MAX_SQL_LEN]` (64 KB), `create_table`
    held 16 `ConstraintDef` + 16 `TableKeyDef` (36 KB) and `merge` 8 × 2.3 KB. Every node was `calloc`ed and
    zeroed at 66 KB; a routine body of 100 statements held 6.6 MB of AST. All those are heap now (view / routine
    text sized to its length).
  - **Do:** make the parser lists dynamic (as P1.11 did for column lists), tie every remaining cap to one named
    constant with the MySQL value where cheap (JOIN 61, indexes 64, key columns 16 with a catalog bump), and
    put the limit in every "Too many" message. List the remaining limits in `docs/` next to the P3.7 limits.
  - **Done when:** a 300-column table can be updated / upserted in one statement, a 12-way self-join and a
    table with 20 indexes and 20 foreign keys import from a mysqldump, and `tests/test_sql.c` covers each new
    limit and its message.
  - **Review 2026 Update (v1.5.0):** items 1-5 done in 1.5.0 (61 tables, 64 indexes / constraints, 16 key columns, dynamic ORDER / GROUP / SET / MERGE lists). Remaining caps, all loud: `MATCH` 16 columns (`src/query/parser.c:1291`), `SELECT … INTO` 16 variables (`:1989`), table-function columns 16 (`:2384`), routine parameters / `CALL` arguments 32 (`:3361`, `:3666`), `CHECK / ANALYZE / OPTIMIZE TABLE` 16 tables (`:4801`), `DROP TABLE a, b, …` 16 tables (`:4984` — a multisite cleanup script dropping 20 tables fails), `JOIN … USING` 8 columns and trigger `UPDATE OF` 8 columns (`src/query/parser.h:204,513`); join reordering considers ≤ 16 tables and ≤ 128 conjuncts (`src/query/executor.c:6995,7017`).
  - **Corretto (2026-11-28):** (a) `INSERT … VALUES` accetta fino a 1024 valori per riga (`SV_MAX_COLUMNS`, era 64:
    il dump di una tabella da 70 colonne non si importava); (b) `DROP TABLE a, b, …` e `CHECK / ANALYZE / OPTIMIZE /
    REPAIR TABLE a, b, …` hanno liste dinamiche (`names_push` in `parser.c`, liberate in `free_node`; erano 16);
    (c) **falla di permessi confermata e chiusa:** `auth.c` controllava `DROP` solo sulla prima tabella, e
    `exec_drop_table` non ricontrolla: un utente con DROP su `bozza` eliminava `segreto` con `DROP TABLE bozza,
    segreto`. Ora ogni tabella della lista serve il permesso; nello stesso punto, dentro una routine solo la prima
    tabella era verificata come TEMPORARY della routine (`DROP TABLE tmp, vera` eliminava `vera`). Test in
    `tests/test_auth.c` e `tests/test_sql.c` (verificati: falliscono senza la correzione).
  - **Corretto (2026-12-01), (d):** parametri di routine e argomenti di `CALL` 32 → 1024 (`SV_MAX_ROUTINE_PARAMS`,
    liste heap; `RoutineDef` non ha più 32 `RoutineParam` fissi, `exec_call` alloca i valori per il numero reale di
    parametri); `SELECT … INTO` 16 → 1024 variabili; `JOIN … USING` e trigger `UPDATE OF` 8 → 1024 colonne (heap);
    `DELETE` multi-tabella 8 → 61 bersagli come le JOIN (`SV_MAX_DML_TABLES`, anche per l'`UPDATE` multi-tabella);
    nello stesso punto `from_aliases` leggeva solo 16 tabelle del FROM, e un bersaglio dopo la 16ª dava un falso
    "Unknown table" (ora 61; `DmlTarget` / alias su heap, erano 33 KB di stack); database per statement 8 → 64
    (`SV_MAX_STMT_DBS`; l'elenco nel nodo è heap, solo se lo statement nomina database). `MATCH` resta 16 colonne:
    è il limite di MySQL per un indice FULLTEXT. Test in `tests/test_sql.c` (blocco "P3.12 (d)").
  - **Corretto (2026-12-01), resto:** `PARTITION BY` / `ORDER BY` dentro `OVER` 8 → 4096 (`SV_MAX_ORDER`; liste heap
    `win_add`, anche per `WINDOW w AS (…)`, dove un clone fallito lasciava NULL nella lista); lista di colonne delle
    CTE `WITH x(c1, …)` 16 → 1024 (era questo il "16 colonne" delle funzioni tabella); `alias(c1, …)` di una funzione
    tabella 8 → 1024, con il messaggio giusto (era "Expected a column name"); `RETURNING` 64 → 1024 espressioni, e
    `RETURNING *, *` oltre 1024 colonne ora è rifiutato **prima** di scrivere (prima le colonne in più sparivano
    senza errore); `EXECUTE … USING` 64 → 65 535 variabili (heap). Le funzioni finestra per query erano già 64.
    Test di riavvio per le chiavi a 16 colonne fatto: `k16` / `f10` in `tests/test_sql.c` si ricontrollano dopo il
    riavvio (PK di 12 e FK di 12 applicate; UNIQUE di 16 e KEY di 10, nell'ordine giusto, in
    `information_schema.statistics`).
  - **Fatto il 2026-12-11:** nomi di 64 caratteri (`SV_MAX_NAME_LEN` 193 byte con il NUL, contati in caratteri) e alias
    di 256 (`SV_MAX_ALIAS_LEN`), formati v1-v5 su disco separati (`SV_V5_NAME_LEN`); test in `tests/test_mysql.c`.
  - **Fatto il 2026-12-11:** soglie dell'ottimizzatore (#7): il riordino dei join considera tutte le condizioni
    (prima si saltava oltre 128). P3.12 chiuso.
  - **Review 2026 Update (v1.5.0) — function calls take at most 32 arguments, which breaks WordPress `post__in` ordering** — **Fixed 2026-11-28:** call arguments and row values are growable lists (`args_room` in `parser.c`, up to 65 535, named in the message), the variadic functions accept 65 535, and `eval_mysql` keeps the argument values on the heap beyond 32 (`eval_mysql_vals`): before, even the 32-argument cap of the evaluator silently ignored later arguments (`FIELD(35, 1…40)` = 0). Tests in `tests/test_mysql.c`. Original finding — `[reproduced]`: `MAX_FUNC_ARGS 32` (`src/query/parser.c:705`, checked at `:725`; argument arrays allocated at that size at `:722,753,1065,1114,1210,1288,1379`). Probe `/tmp/sv_audit_probe/fargs.c`: `SELECT ID FROM wp_posts WHERE ID IN (…40 ids…) ORDER BY FIELD(wp_posts.ID, …40 ids…)` → "Too many function arguments"; also `JSON_OBJECT` with 20 key / value pairs, `COALESCE` with 41 arguments, `GREATEST` with 40. WordPress core builds that exact clause with one argument per requested post and no batching (`WP_Query::parse_orderby`: `"FIELD({$wpdb->posts}.ID," . implode( ',', array_map( 'absint', $this->query_vars['post__in'] ) ) . ')'`, same for `post_parent__in` / `post_name__in`; github.com/WordPress/wordpress-develop, `src/wp-includes/class-wp-query.php`), so any hand-picked list of more than 31 posts or products fails. **Do:** grow the argument array by doubling (as the other lists in 1.5.0) with a limit far above MySQL practice (e.g. 65 535, the prepared-statement placeholder limit), keep `FIELD` / `ELT` / `JSON_OBJECT` / `COALESCE` / `CONCAT` / `GREATEST` / `LEAST` working at that size; **Done when:** `tests/test_mysql.c` runs the WordPress clause with 500 ids and `JSON_OBJECT` with 100 pairs. Long `IN (…)` lists (10 000 values) and `OR` chains (1 000 terms) already work (probe `inlist.c`).
  - **Review 2026 Update (v1.5.0) — identifiers stop at 63 bytes (MySQL: 64 characters; aliases 256)** — **Fixed 2026-12-11** (64 characters, aliases 256; tests in `tests/test_mysql.c`). Original finding — `[reproduced]`: names live in `char[SV_MAX_NAME_LEN]` with `SV_MAX_NAME_LEN 64` counting the NUL (`include/common.h:61`), checked by `copy_text` (`src/query/parser.c:128`). Probe `/tmp/sv_audit_probe/ident64.c`: a 64-character table name and a 64-character column name → "Name or value too long (max 63 characters)"; a 100-character column alias (quoted or not) → same error. MySQL counts identifier length in characters (64) and allows 256-character column aliases, so dumps with maximal names (generated index / constraint names cut to exactly 64) and ORMs emitting long aliases fail here, and non-ASCII names (`città_…`) hit the byte limit even sooner. Long names are rejected, never truncated (no aliasing — checked). **Do:** decouple the on-disk legacy layouts (`SV_V5_*` style constant for v4 / v5 structs) and raise the in-memory name buffers to 64 characters × 4 bytes + NUL (catalog v8 already length-prefixes strings); column aliases in result metadata as heap strings up to 256 characters. **Done when:** `tests/test_mysql.c` creates 64-character ASCII and 64-character accented table / column / index names and selects a 256-character alias.

- [x] **P3.13 `[COMPAT]` Client compatibility is only tested with PHP: no `mysql` CLI / `mysqldump`, JDBC, Node `mysql2`, Python drivers, phpMyAdmin or Adminer in CI** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `tests/test_server.c:1384-1400` (PHP `mysqli`, the only third-party client in the suites) and the in-repo C client of `tests/test_server.c`; `.github/workflows/ci.yml` installs only `build-essential php-cgi`.
  - **Why:** `README.md:130` advertises the MySQL protocol for "PHP, Node, Python, Java, client mysql", but none of those is exercised; this review could not run them either (no `mysql`, `mysqldump`, `mariadb`, Java, Node `mysql2`, `pymysql` or `mysql.connector` on the review machine) [not-verified]. Each driver has its own handshake and protocol paths (RSA for `caching_sha2_password`, `CLIENT_DEPRECATE_EOF`, binary protocol, `COM_STMT_FETCH` cursors, `CLIENT_LOCAL_FILES`, which the server does not advertise: `src/server/mysql_wire.h:23-35`).
  - **Do:** a `compat` CI job: `mysql-client` (CLI + `mysqldump` → import round trip of the test database), Node 22 + `mysql2` (prepared + pooled), Python `PyMySQL`, `mysql-connector-python` and an SQLAlchemy ORM smoke test, Java single-file programs with MariaDB Connector/J and MySQL Connector/J, PHP `PDO_MYSQL` with emulated and native prepares, and a crawl of Adminer 4.8 and phpMyAdmin 5.2 pages that fails on any SQL error text. Rejected: one Docker image per tool (slow; no Windows story).
  - **Done when:** the job is green on every push and generates the driver matrix in `docs/API.md`.
  - **2026-12-04, prima parte:** `tests/compat/` (`run.sh`, Node `mysql2` con `package-lock.json`, PyMySQL,
    mysql-connector-python, SQLAlchemy, PHP PDO / mysqli, client `mysql` + `mysqldump`) e job `compat` (per ora
    `continue-on-error`). Trovato e corretto subito: TINYINT / SMALLINT / MEDIUMINT arrivavano come INT (BIGINT nel
    formato binario: mysql2 con `bigNumberStrings` dava stringhe) -> `narrow_type` in `src/server/mysql_wire.c`;
    `SHOW CREATE TABLE` in un formato che la riflessione di SQLAlchemy non leggeva -> formato di MySQL (con la
    collation sempre scritta: `DEFAULT CHARSET=utf8mb4` da solo si rilegge come `general_ci`). Tabella dei driver in
    `docs/API.md`. **Restano:** Java (Connector/J, MariaDB Connector/J), Adminer e phpMyAdmin, e togliere
    `continue-on-error` quando PHP e mysqldump sono verdi nella CI.
  - **2026-12-04, seconda parte:** PHP PDO / mysqli verdi nella CI. Per mysqldump 8.4: `SHOW TRIGGERS [FROM] [LIKE | WHERE]`
    e `SHOW CREATE TRIGGER` riscritti su `information_schema.TRIGGERS` (colonne di MySQL; `ACTION_STATEMENT` senza
    "FOR EACH ROW"), `information_schema.COLUMN_STATISTICS` (vuota: niente istogrammi), `SHOW CREATE TABLE` di una
    vista come MySQL, colonne di `information_schema.FILES`, `FLUSH ...` accettato (non `WITH READ LOCK`), `SHOW MASTER /
    BINARY LOG STATUS` vuoti con il binlog spento (dal 2026-12-12 c'è, P4.4). Provato con la sequenza di query di mysqldump contro il server.
  - **2026-12-06, Adminer 6.3.2** (a mano, con `--users`: con `--open` o con lo stesso utente del sistema Adminer vede
    che "il server accetta qualsiasi password" e rifiuta il login, giustamente): login, elenco, struttura, dati,
    inserimento / modifica / cancellazione di righe, comando SQL, creazione e modifica di tabelle, procedure e funzioni
    (modulo di modifica e salvataggio), viste, trigger, esportazione SQL e reimportazione in un altro database (dati,
    vista, procedura, funzione e trigger funzionanti dopo il giro). Trovato e corretto: `ROUTINES.DTD_IDENTIFIER` /
    `EXTERNAL_LANGUAGE` mancanti (pagina della routine: errore 500 di PHP), `ROUTINE_DEFINITION` con parametri e
    caratteristiche (ora solo il corpo, come MySQL; `IS_DETERMINISTIC`, `SQL_DATA_ACCESS`, `SECURITY_TYPE`,
    `ROUTINE_COMMENT` dalle caratteristiche; il testo intero in `SV_DEFINITION` per `SHOW CREATE`),
    `information_schema.PARAMETERS` vuota (ora i parametri, con la riga 0 del tipo restituito), colonne delle viste
    assenti da `COLUMNS` / `SHOW COLUMNS` (Adminer: "Not found"; ora dalla definizione eseguita con `LIMIT 1`, in cache
    finché lo schema non cambia), `MODIFY` / `CHANGE` che ignoravano `COMMENT` e `AFTER` / `FIRST`,
    `@@default_storage_engine` = "SegVault" (ora InnoDB, come `SHOW ENGINES`), messaggio "in the trigger" per il corpo
    di una procedura. Poi, stesso giorno: i nomi delle colonne calcolate del risultato sono il testo scritto, come in
    MySQL (`count(*)`, `upper('a')`, `1+1`; un letterale stringa dà il suo valore; prima `COUNT(*)`, `UPPER('a')`,
    `1 + 1`, `'abc'`: `$row['count(*)']` in PHP non li trovava): offset dei token nel lexer, alias automatico
    (`alias_auto`, che ORDER BY / GROUP BY / HAVING non usano per risolvere i nomi). Nel protocollo MySQL un nome si
    divide in tabella e colonna solo se è un "alias.colonna" di SegVault (`QueryResult.col_qualified`): prima
    `SELECT 2.50` arrivava come colonna "50" della tabella "2".
  - **2026-12-06, phpMyAdmin 5.2.3** (a mano, `--users`): login, tutte le pagine principali, SQL, inserimento, esportazione
    SQL e reimportazione in un altro database (AUTO_INCREMENT, procedure, funzioni, viste, trigger funzionanti). Corretto:
    pagina di stato (Bytes_received / Bytes_sent / Connections / Aborted_connects veri, Key_* e altre a 0),
    `USE information_schema` (anche COM_INIT_DB, per tutti gli utenti), `SHOW INDEXES` nel protocollo MySQL come
    `SHOW INDEX` (+ `FROM t FROM db`), `SHOW BINLOG / RELAYLOG EVENTS`, `BINARY / MASTER LOGS`, `REPLICA / SLAVE STATUS`,
    `REPLICAS` vuoti, `SHOW CREATE PROCEDURE db.nome` nel database indicato, colonne di una vista calcolate nel suo
    database anche nelle letture in parallelo, opzioni di tabella in `ALTER TABLE` (`AUTO_INCREMENT = n`, `COMMENT`
    applicate; ENGINE / ROW_FORMAT / ALGORITHM / LOCK accettate senza effetto) e
    `MODIFY ... AUTO_INCREMENT` (prima ogni dump di phpMyAdmin perdeva AUTO_INCREMENT).
  - **Fatto (2026-12-11):** collation dopo la creazione come MySQL: `MODIFY / CHANGE ... COLLATE / CHARACTER SET`
    (ridefinizione completa: senza COLLATE torna al default della tabella), `ALTER TABLE t [DEFAULT] COLLATE / CHARSET`
    (solo il default delle colonne nuove: le esistenti tengono il comportamento), `CONVERT TO CHARACTER SET x [COLLATE y]`
    (tutte le colonne di testo); i doppioni che la nuova collation creerebbe in una chiave PRIMARY / UNIQUE fermano
    l'ALTER. Set di caratteri coerente con la collation in SHOW CREATE TABLE e information_schema (una tabella latin1
    risultava utf8mb4); `SHOW DATABASES` elenca information_schema (per tutti gli utenti).
    **Resta:** test di phpMyAdmin e Adminer nella CI, Java.
  - **Fatto (2026-12-11):** Adminer 6.3.2 e phpMyAdmin 5.2.3 nella CI (`tests/compat/webapps.sh`, versioni e SHA-256
    fissati): il server parte con `--token` come password di root (con l'utente del sistema Adminer rifiuta il login),
    `webapps_seed.php` crea un database con tabella, vista, procedura, funzione e trigger, lo script visita le pagine
    principali dei due programmi (fallisce su errori SQL, avvisi PHP, 404 / 500 o una pagina di login), esporta con
    entrambi e reimporta il dump di phpMyAdmin controllando gli oggetti (`webapps_form.php` compila il modulo di
    esportazione come un browser). Trovato e corretto: `SHOW PRIVILEGES` mancante (avviso PHP nella pagina utente di
    Adminer) e `SHOW GRANTS [FOR root]` dell'amministratore ("User 'root' does not exist": pagina utente 404). Java era
    già nella CI. **Resta:** togliere `continue-on-error` dal job quando è verde su main.

- [~] **P3.14 `[PERF]` No benchmark against MariaDB over the wire: in-process numbers hide the protocol path (P1.17 is invisible to `make bench`)** — `[code]` · **Size:** `M` · **Deps:** `P3.13`
  - **Fatto (2026-12-01):** `bench/wire.c` + `bench/wire.sh` (`make bench-wire`, `MARIADB_DIR=` archivio binario
    estratto): stesso client C contro `segvault-server` e MariaDB 10.11.10, stessa durabilità. Risultati (16 CPU,
    NVMe, 100 000 righe, 3 s per scenario; SegVault / MariaDB):

    | scenario | SegVault | MariaDB | |
    |---|---|---|---|
    | caricamento (INSERT da 500 righe) | 511 k righe/s | 242 k | 2,1× |
    | ricerca per chiave, 1 / 8 / 32 connessioni | 27,5 k / 181 k / 228 k q/s | 16,3 k / 114 k / 186 k | 1,7× / 1,6× / 1,2× |
    | intervallo di 1 000 righe, 8 conn. | 5,2 M righe/s | 5,5 M | 0,95× |
    | INSERT in autocommit, 1 / 8 conn. | 1 122 / 4 511 commit/s | 1 162 / 4 263 | 0,97× / 1,06× |
    | UPDATE di righe diverse, 8 conn. | 4 273 /s | 4 254 | 1,0× |
    | indice secondario `= v ORDER BY id LIMIT 5` | 42 k q/s | 72 k | **0,59×** |
    | scansione completa con filtro | 1 590 q/s | 989 | 1,6× |
    | pagina da 12 query con un UPDATE | 680 pagine/s (p99 14 ms) | 819 (p99 16 ms) | **0,83×** |

    Il bench ha trovato due divari, già ridotti: la pagina mista (297 → 680: una scrittura MySQL entrava nel motore
    8-10 volte, ognuna aspettando le letture in corso) e l'indice secondario con ORDER BY LIMIT (36 → 42 k: InnoDB
    tiene la chiave primaria nell'indice secondario, qui si legge ogni riga della chiave).
  - **Resta:** l'import del dump da 100 MB, il cancello ±15 % e il job settimanale della CI, la tabella nel README;
    i due divari sopra (P1.17 fase 2: le scritture fermano ancora le letture per la loro durata).
  - **Where:** `bench/suite.c` (SegVault in-process vs SQLite; the only wire scenario `pdo_point_lookup` is absolute and not gated, `bench/compare.py`), `bench/baseline.json`.
  - **Why:** the product competes with XAMPP's MariaDB 10.11.19 and Laragon's MySQL, but no benchmark runs either; `readers_16` uses in-process sessions, so the server-wide serialization of P1.17 (4 × 300 ms queries → 1.2 s over the wire) never shows up.
  - **Do:** `make bench-wire`: start `segvault-server` and MariaDB 10.11 (same minor as XAMPP 8.5.13) from a pinned tarball; one C driver speaking the protocol directly (reuse the `tests/test_server.c` client) with N connections; scenarios: PK lookup at 1 / 8 / 32 connections, 1 000-row range, autocommit INSERT (SegVault `synchronous = FULL` vs `innodb_flush_log_at_trx_commit = 1`), 8 connections updating different rows of one table, a 12-query WordPress-like page, import of a 100 MB dump; p50 / p99 latency and throughput; the same ±15 % gate as `bench/compare.py`. Rejected: sysbench (needs libmysqlclient + Lua, Linux only).
  - **Done when:** `make bench-wire` writes the README table; a weekly CI job keeps a baseline.

---

- [~] **P3.15 `[TEST]` Nessuna prova di scala: mai provati 100 milioni di righe, ore di carico o centinaia di connessioni** — `[code]` · **Size:** `M` · **Deps:** `P3.14`
  - **2026-12-05, `bench/soak.c` (`make bench_soak`):** avvia il server (`synchronous = FULL`), carica una tabella grande,
    poi trasferimenti in transazione, inserimenti numerati per client, letture (join, top-N, intervalli, scansioni), una DDL
    ogni 20 s e ~160 connessioni quasi ferme; SIGKILL a caso, riavvio e controlli (somma dei saldi costante, anche letta
    durante il carico; inserimenti confermati tutti presenti e senza buchi; indice = scansione); CSV ogni 10 s (RSS,
    file, ops / errori / p50 / p99 per tipo). `--mix` e `--read-kind` per la diagnosi, `-` come server per usarne uno
    avviato sotto gdb. Prima prova (3 min, 7 SIGKILL): 0 violazioni, recupero medio 28 ms. **Trovati e corretti due
    blocchi:** (1) `db_set_user`, chiamata dal server prima di ogni statement non di sola lettura, entrava come "non
    sicura": aspettava tutte le letture sospese e intanto nessuna lettura poteva cedere; con 12 letture da 17 ms 124
    trasferimenti in 10 s invece di 147 000 → ora `DB_LOCK_SAFE`, 77 968 (test in `tests/test_server.c`: 100 UPDATE
    accanto a 4 scansioni, 4 822 ms → pochi ms); (2) una lettura parallela rifiutata perché la tabella era tenuta da uno
    statement in autocommit (un INSERT che aspetta l'fsync del COMMIT) passava alla via normale con motore in esclusiva e
    lock S, fermando gli INSERT seguenti (374 in 10 s) → ora aspetta fuori dal motore il cambio dei lock e riprova fino a
    200 ms (8 124). Miscuglio completo: scrittori da ~0 a ~26 000 ogni 10 s. **Resta:** le letture su una tabella con
    INSERT continui in autocommit aspettano qualche ms (join p50 20 ms): la soluzione vera è dare anche agli statement in
    autocommit modifiche registrate (come le transazioni) così il lettore usa la versione confermata; la prova di 8 ore e
    100 milioni di righe su una macchina dedicata.
  - **2026-12-06, prova di 30 minuti** (`docs/soak-report.md`): 2 M righe, 22 SIGKILL, 439 702 INSERT confermati
    verificati, **0 violazioni**, recupero medio 188 ms (max 597). Trovato: dopo ogni SIGKILL la memoria sale da ~250 a
    800-900 MB in un minuto e le scritture quasi si fermano nei primi secondi, perché gli indici si ricostruiscono in
    memoria leggendo le tabelle (gli alberi su disco dopo un crash non valgono: P1.15).
  - **Dove:** il dato più grande provato è 5 milioni di righe (`bench/wire.sh`, release notes 1.8.0); i test di durata
    più lunghi durano secondi (`tests/test_sessions.c`).
  - **Perché:** è uno dei 6 punti per la produzione: perdite di memoria lente, frammentazione del file, log che
    cresce, latenze che peggiorano col tempo si vedono solo dopo ore e con dati grandi.
  - **Fare:** `bench/soak.sh`: import di 100 M righe (~20 GB) in streaming, poi 8 ore di carico misto con 200 connessioni
    (pagine "WordPress" di `bench_wire`, scritture, letture lunghe, una DDL ogni tanto), `kill -9` a caso ogni N
    minuti con controllo dopo il recupero (conteggi e checksum contro un registro esterno), RSS / p99 / dimensione dei
    file campionati ogni minuto in un CSV e un grafico nel rapporto. Da far girare prima di ogni release grande, su
    una macchina dedicata.
  - **Fatto quando:** rapporto in `docs/` con 8 ore senza errori né dati persi, RSS e p99 stabili (pendenza ~0 dopo il
    riscaldamento), recuperi tutti corretti.

- [x] **P3.16 `[OPS]` Manutenzione della CI e dei benchmark** — `[code]` · **Size:** `S` · **Deps:** `none`
  - **Fare:** (1) `make bench-baseline` sulla 1.8.1: la baseline di `bench/baseline.json` è della 1.3.0, quindi il
    cancello del ±15 % confronta con numeri vecchi (il 3 dicembre ha segnalato `writers_1` per un'esecuzione veloce di
    SQLite, non per SegVault); (2) la PR di Dependabot `actions/upload-artifact` 4.6.2 → 7.0.2 fallisce la CI: capire
    perché (cambio di API della v5+?) e aggiornare; (3) la release 1.8.0 su GitHub non ha pacchetti: aggiungere al suo
    testo che si usa la 1.8.1; (4) avvisi "Node.js 20 is deprecated" delle azioni fissate (checkout v4); (5) un job
    che compila per Windows con la MinGW di Ubuntu anche nella CI normale, non solo nella release (la 1.8.0 si è
    rotta lì senza che la CI lo vedesse prima del tag).
  - **Fatto quando:** CI verde su `main`, Dependabot fuso, baseline nuova, la build Windows della CI uguale a quella
    della release.
  - **2026-12-04:** (1) `make bench-baseline` sulla 1.8.1 (`bench/baseline.json`, `baseline-quick.json`); (2) le due PR di
    Dependabot (checkout 7.0.1, upload-artifact 7.0.2) applicate su `main`: fallivano solo per i test rotti di allora
    (php-cgi 8.5 sul runner, blocco su macOS); (3) testo della release 1.8.0 con il rimando alla 1.8.1; (4) checkout v7
    gira su Node 24; (5) job `dist` in `ci.yml`: `make dist` su ubuntu-24.04 come la release, senza avvisi.

- [x] **P3.17 `[OPS]` `make check-sizes` fails at `0ea8561`: `src/bridge/db_api.c` is 3 203 lines, the blocking CI step would stop the build** — `[reproduced]` · **Size:** `S` · **Deps:** `none`
  - **Where:** `src/bridge/db_api.c` (3 203 lines; 2 998 at `8a9b9a7`, +205 with the write lanes of P1.23 step 2: lane helpers at `:2451-2482`, `db_session_write` at `:2484-2603`), `tools/check_sizes.sh:10` (`MAX=3000`), `.github/workflows/ci.yml:32-33` (step "No source file over 3 000 lines (CR-M6)" in the blocking `build` job), `.github/workflows/ci.yml:4-6` (CI runs only on pushes to `main` and on pull requests, so the push to `php-fastcgi` did not show it).
  - **Why:** reproduced on 2026-12-12: `make check-sizes` prints `src/bridge/db_api.c: 3203 lines (limit 3000): split it by responsibility (CR-M6)` and exits 2. The pull request of `php-fastcgi` into `main` goes red on its first run and no release can be cut from it (the project rule is "release only with every check green"). Next candidates: `src/query/parser.c` 2 984, `src/widgets/window.c` 2 934, `src/query/select.c` 2 872, `src/server/server.c` 2 842.
  - **Do:** move the session read / write paths (`db_statement_is_read` at `:2206` through `db_session_write` ending at `:2603`: `readonly_run`, `db_execute_readonly`, `db_session_read`, the lane helpers, ~400 lines) from `db_api.c` to a new `src/bridge/db_session_rw.c`, sharing state through `db_int.h` exactly like `db_mvcc.c`, `db_locks.c`, `db_maint.c` and `db_backup.c` already do; add the file to the source lists in the `Makefile`. Rejected: raising `MAX` (the limit is the point of CR-M6); an exception in `check_sizes.sh` (its header says "do not add more").
  - **Done when:** `make check-sizes` exits 0; `make test` and `make test-tsan` stay green; `wc -l src/bridge/db_api.c` < 2 800 so the next change does not hit the limit again.
  - **Done 2026-12-17:** `src/bridge/db_session_rw.c` (443 lines) holds the read paths, the write lanes and `db_session_read_prepared`; `db_api.c` is 2 767 lines; `make check-sizes` exits 0, `make test` and `make test-tsan` green.

- [x] **P3.18 `[OPS]` CI does not run on feature branches and four jobs cannot fail the run** — `[code]` · **Size:** `S` · **Deps:** `P3.17`
  - **Where:** `.github/workflows/ci.yml:4-6` (`push: branches: [main]` + `pull_request`), `:89` (`windows-native`), `:106` (`macos`), `:130` (`analyze`), `:163` (`compat`): all `continue-on-error: true`.
  - **Why:** `0ea8561` was pushed to `origin/php-fastcgi` with a check that fails (P3.17) and nothing reported it. The native Windows job, the macOS job, cppcheck and the real-client compatibility job (`tests/compat/run.sh`: Node `mysql2`, PyMySQL, SQLAlchemy, PDO, `mysqli`, JDBC, `mysqldump`, plus Adminer and phpMyAdmin in `tests/compat/webapps.sh`) are green in the pull-request summary even when they fail, so a regression in exactly the areas sold as parity (Windows, macOS, framework compatibility) reaches `main` unnoticed.
  - **Do:** widen the trigger to `push: branches: ['**']` and add a `concurrency` group per ref with `cancel-in-progress: true` (the workflow has none today), so a branch that also has a pull request does not pay twice; remove `continue-on-error` from `compat` first (its comment at `:160-161` already says "then remove it"), then from `windows-native` and `macos` once each has been green for 10 runs in a row; keep `analyze` informational until P3.20 trims its noise. Rejected: a required-status list in branch protection only (it does not help a solo maintainer pushing to a branch).
  - **Done when:** a push to a non-`main` branch starts the workflow; a deliberately failing `tests/compat/run.sh` turns the run red; `rg -c "continue-on-error" .github/workflows/ci.yml` prints at most 1.
  - **Done 2026-12-17:** `push: branches: ['**']` plus a `concurrency` group per branch (`github.head_ref || github.ref_name`, so the push and the pull request of one branch share it); `continue-on-error` removed from `compat`, `windows-native` and `macos` (the last 12 runs had no failure on either, only two cancellations); only `analyze` stays informational until P3.20.

- [x] **P3.19 `[SECURITY]` Six network- or file-facing parsers have no fuzz target** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `tests/fuzz/fuzz.c:692-705` (14 targets: `sql json login page catalog exec http h2 smtp htaccess regex sqljson csv diff`), `.github/workflows/fuzz.yml:24` (same list, 600 s each, nightly). Not reached by any target: the MySQL command phase after login (`src/server/mysql_server.c`: `COM_STMT_PREPARE` / `COM_STMT_EXECUTE` binary parameters, `COM_BINLOG_DUMP`), the Redis protocol reader (`src/server/resp.c`), FastCGI records coming back from `php-cgi` (`src/server/fastcgi.c`), WAL recovery of a damaged log (`src/tx/wal.c:1329` `wal_recovery`, `:962-1042` `replay_*`), binary-log event reading for `mysqlbinlog` / point-in-time recovery (`src/tx/binlog.c`), and the Apache vhost reader of the migration wizard (`src/app/migrate.c:190` `parse_vhosts`).
  - **Why:** these are the paths added since 1.5.0 (P4.4, P4.9, P4.10, P4.13) and each reads bytes written by another program. The MySQL port and the Redis port accept connections from any local process; a damaged `segvault.wal` is read at every start, before anything else. The existing targets found real defects (CR-B and P3.9 items), so the absence of a target is a real gap, not a formality.
  - **Do:** six `run_*` functions in `tests/fuzz/fuzz.c` on the existing table: `mycmd` (a logged-in session fed one command packet), `resp`, `fcgi` (the record reader with a memory transport, like `h2_send` at `:263`), `wal` (mutate a valid 3-transaction log, run `wal_recovery` on a copy), `binlog` (mutate a valid event file, run the reader), `vhosts`. Add the names to the matrix in `fuzz.yml`. Rejected: libFuzzer / AFL++ harnesses (the house fuzzer is deterministic by seed, needs no clang and already uploads `fuzz-crash.bin`).
  - **Done when:** `make fuzz FUZZ_TARGET=<each new name> FUZZ_SECS=600` ends clean under ASan + UBSan; the nightly matrix lists 20 targets; every crash found on the way has a regression case in the matching `tests/test_*.c`.
  - **Done 2026-12-18:** six new targets in `tests/fuzz/fuzz.c` — `mycmd`, `resp`, `fcgi`, `wal`, `binlog`, `vhosts` — and the nightly matrix in `fuzz.yml` lists all 20. Each new target ran 600 s under ASan + UBSan with no sanitizer error.

- [x] **P3.20 `[OPS]` ThreadSanitizer and static analysis skip the code where the threads are** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `Makefile:290-302` (`test-tsan` builds six suites: parallel, php, sessions, server, web, redis), `.github/workflows/ci.yml:136` (cppcheck `--enable=warning,portability` on `src/storage src/table src/tx src/bridge src/catalog` only), `.github/workflows/release.yml:37` (`make -j all && make test` is the only gate before the release assets are built).
  - **Why:** the suites that are not run under ThreadSanitizer are the ones with the newest shared state: `test_durability` (group commit, checkpoint, WAL archive), `test_binlog_rows` (binary log of P4.4, read by `COM_BINLOG_DUMP` in `src/server/mysql_server.c:1188` while writers append), `test_mysql` (per-connection threads on the wire), `test_mail`, `test_tls`, `test_h2`. P1.23 put several writers inside the engine at once, and the only race check on that path is `test_sessions`. cppcheck never reads `src/query` (parser and executor, the largest directory), `src/server` (every network parser) or `src/index`. A release tag builds and publishes after `make test` alone: a run that is red under ASan or TSan on `main` does not stop the tag workflow.
  - **Do:** add `test_durability`, `test_mysql`, `test_h2` and the binlog suite to `test-tsan` (same compile line, one binary each; split into `test-tsan` and `test-tsan-server` if the job passes 15 minutes); extend the cppcheck path list to `src/query src/server src/index` with a checked-in suppression file for the existing findings, so only new ones show; in `release.yml` run `make check-sizes test-asan test-tsan` before the build step. Rejected: `-fsanitize=thread` on the whole `make test` (37 suites, most of them single-threaded widget and parser tests: slow for no new coverage).
  - **Done when:** `make test-tsan` runs 10 suites with zero reports; the `analyze` job lists eight directories and is blocking; a tag pushed on a commit where `make test-asan` fails produces no release assets.
  - **Done 2026-12-18:** `test-tsan` now also builds and runs `test_mysql`, `test_h2`, `test_durability` (with fault injection) and `test_binlog_rows`: 10 suites, zero ThreadSanitizer reports. The only failure was the RSS limit of the 2 001-table restart, which is now skipped under any sanitizer as it already was under ASan. cppcheck reads `src/query src/server src/index` too, and `analyze` is blocking; the existing findings, each checked by hand as a false positive, are listed with their reason in `.cppcheck-suppressions`. `release.yml` runs `make check-sizes test-asan test-tsan` before it builds the assets.

## P4 — Product parity and beyond (XAMPP / UniServerZ / Laragon)

Review 2026-11-24 of **v1.5.0** (tree at the 1.5.0 version bump, `make clean all test dist`, `make test-asan` and the
Windows build all green on that tree). Competitor facts come from the vendors' pages read on 2026-11-24:
XAMPP 8.3.37 / 8.4.28 / 8.5.13 (apachefriends.org/blog/new_xampp_20261120.html, apachefriends.org/download.html,
apachefriends.org/faq_windows.html); Uniform Server ZeroXV 15.0.2 (sourceforge.net/projects/miniserver/ and its
ZeroXV Modules listing — uniformserver.com answered HTTP 403); Laragon 8.x (github.com/leokhoa/laragon/releases/tag/8.0.0,
laragon.org/, laragon.org/docs/quick-app, /multi-version, /mailpit, /auto-ssl, /quick-share, laragon.org/pricing).
Probes live in `/tmp/sv_audit_probe/` (outside the repository).

### Competitive matrix — SegVaultDB v1.9.0 vs. XAMPP vs. UniServerZ vs. Laragon (2026-12-12)

Competitor re-check 2026-12-12 (web search, pages cited):
- **XAMPP** 8.3.37 / 8.4.28 / 8.5.13, Apache 2.4.71, MariaDB 10.11.19, about 193 MB on Windows, 175 MB on Linux and 167 MB on macOS (apachefriends.org/blog/new_xampp_20261120.html).
- **Laragon** 8.9.0, released 19 Nov 2026, with an 8.10.0 tag also published; the "Full" download is 229 MB (github.com/leokhoa/laragon/releases, laragon.org/download).
  - Licensing: v6 is free, v7 and later are paid (laragon.org/docs/faq, github.com/leokhoa/laragon/discussions/960).
  - Prices: commercial $49 or $69 a year, or $149 or $199 lifetime; team $149 a year for 5 seats or $399 for 15 seats (laragon.org/pricing).
- **UniServerZ** 15.0.2 ZeroXV (25 Nov 2023), 52.7 MB, ships Apache 2.4.58, MySQL 8.2.0 and PHP 8.3.0 (sourceforge.net/projects/miniserver/files/Uniform Server ZeroXV/15_0_2_ZeroXV/). No 2024–2026 release was found, and uniformserver.com was not read `[not-verified]`.

FlyEnv, EnvKit e Laravel Herd: confronto in `docs/rfc-servizi-e-php.md` (sezione 1).

Cells: `✓` = yes, `Partial`, `✗` = no; "n/d" = not documented on the vendor pages read (treat as `✗` / unknown, `[not-verified]`).

| Capability | **SegVaultDB v1.9.0 (+ unreleased)** | XAMPP 8.3.37 / 8.4.28 / 8.5.13 | UniServerZ 15.0.2 | Laragon 8.9 |
|---|---|---|---|---|
| **DB — engine** | ✓ own C engine, MySQL dialect + wire protocol + binlog | ✓ MariaDB 10.11.19 | ✓ MySQL 8.2.0 (other modules `[not-verified]`) | ✓ MySQL (Quick-add 8.4 / 9.x), PostgreSQL optional |
| DB — concurrent reads | ✓ parallel, also inside transactions (P1.17) | ✓ thread per connection | ✓ | ✓ |
| DB — concurrent writers | Partial: 4 writers on different tables reach 3,2× one writer (P1.23); on the same table 2,2× (P1.25) | ✓ InnoDB | ✓ InnoDB | ✓ InnoDB |
| DB — row-level locking | ✓ row locks for writes (P1.18) | ✓ InnoDB | ✓ InnoDB | ✓ InnoDB |
| DB — isolation | ✓ REPEATABLE READ by snapshot, plus READ COMMITTED and SERIALIZABLE (P1.19) | ✓ | ✓ | ✓ |
| DB — MySQL dialect coverage | Partial: a few functions (`COMPRESS`, `WEIGHT_STRING`, `JSON_SCHEMA_VALID`) are refused | ✓ | ✓ | ✓ |
| DB — FULLTEXT | ✓ ranked like InnoDB, in-memory inverted index (P4.3) | ✓ ranked, boolean mode | ✓ | ✓ |
| DB — spatial | Partial: `ST_*` functions and an in-memory R-tree; `ST_Buffer` is missing (P4.2) | ✓ | ✓ | ✓ |
| DB — events / binlog / point-in-time restore | ✓ EVENT (P4.1), ROW binlog + replica protocol, `RESTORE … UNTIL` (P4.4) | ✓ | ✓ | ✓ |
| DB — accounts and privileges | Partial: users and table grants with all 18 MySQL privilege words; account lock, password expiry, `REQUIRE SSL`, `RENAME USER`, column and routine grants, resource limits, roles (P4.29) | ✓ | ✓ | ✓ |
| DB — admin schemas (`mysql`, `performance_schema`, `sys`) | ✓ read-only views (P4.5, 2026-12-18) | ✓ | ✓ | ✓ |
| DB — connection budget | ✓ 151 MySQL connections, separate from HTTP and SMTP (P2.16) | ✓ 151 `[not-verified]` | ✓ 151 `[not-verified]` | ✓ 151 `[not-verified]` |
| DB — admin UI | ✓ native editor, designer, ER, charts, users | ✓ phpMyAdmin 5.2.3 | ✓ phpMyAdmin / Adminer | ✗ n/d on pages read |
| DB — backup and dump import | ✓ `BACKUP TO`, streaming `--import` / `--dump`; `--force` lists every failed statement (P4.6) | Partial: server tools only | ✓ MySQLAutoBackup | ✓ automatic MySQL backup |
| **Web — PHP versions** | ✓ side by side, one version per site (P4.7) | Partial: one per installer | Partial: global switch | Partial: global switch |
| Web — Xdebug toggle | ✓ (P4.8) | ✗ n/d | ✗ n/d | ✗ n/d |
| Web — automatic virtual hosts / trusted HTTPS | ✓ `*.localhost`, `*.test`, local CA with one-click trust | ✗ manual vhosts | ✗ n/d | Partial: `*.test`, self-signed, trusted by hand |
| Web — HTTP/2, reverse proxy for Vite and WebSocket | ✓ | ✗ manual | ✗ | ✗ n/d |
| Web — Node, Python and Go workers | ✓ process manager (P4.10) | ✗ | ✗ | ✓ multi-version |
| Web — Redis-compatible cache | ✓ RESP server (P4.11) | ✗ | ✗ | ✗ n/d |
| Web — mail catcher | ✓ SMTP, web UI, GUI pane, mailbox per site (P4.14) | Partial: Mercury (Windows) | ✗ n/d | ✓ Mailpit |
| Web — public sharing tunnel | ✓ (P4.12) | ✗ | ✗ | ✓ ngrok "Quick share" |
| **DX — footprint** | ✓ single executable with PHP separate; Linux dev build is 10.9 MB server / 15.5 MB GUI unstripped (release size `[not-verified]`) | ✗ about 193 MB (Windows) | ✓ 52.7 MB | ✗ 229 MB Full |
| DX — one-click apps | ✓ WordPress, Laravel and others (P4.9) | ✗ | ✗ | ✓ |
| DX — migration from another stack | ✓ sites, php.ini and databases (P4.13) | — | — | — |
| DX — updates | ✗ (P4.19) | ✗ n/d | ✗ n/d | Partial: paid tiers |
| DX — GUI language | English and Italian, every visible text (P4.15) | ✗ n/d | ✗ n/d | ✗ n/d |
| DX — accessibility / HiDPI | ✗ screen readers (P4.16); ✓ per-monitor DPI | ✗ n/d | ✗ n/d | Partial: "full High DPI" |
| **Security — network exposure** | ✓ 127.0.0.1 only; LAN needs a token; DNS rebinding and Origin checks | ✗ n/d | ✗ n/d | ✗ n/d |
| Security — DB login by default | ✓ root password on new data dirs (P4.21) | ✗ empty root, security console | ✗ n/d | ✗ empty root password |
| Security — signed binaries / SBOM | ✗ (P4.18) | ✗ n/d | ✗ SHA1 sums | ✓ code-signed since 8.0 |
| Security — fuzzing and sanitizers in CI | Partial: 20 fuzz targets; TSan skips the threaded code (P3.20) | n/a | n/a | n/a |
| **Ops — crash / power-loss safety** | ✓ WAL, page CRC, double write, fault injection | ✓ InnoDB | ✓ InnoDB | ✓ InnoDB |
| Ops — CI gate | Yes: every branch is built and every job but `analyze` can fail the run (P3.17, P3.18 closed 2026-12-17) | n/a | n/a | n/a |
| Ops — platforms | Partial: Windows and Linux; macOS only in a CI job that cannot fail (P4.17) | ✓ Windows, Linux, macOS | Partial: Windows | Partial: Windows |
| Ops — licence / price | ✓ licence file (P4.20) | ✓ free | ✓ free | Partial: v7+ paid, $49 or $69 a year commercial |

### Execution roadmap — v1.9.1 → v1.10.0 → v2.0.0 (2026-12-12)

**2026-12-17 decision (owner):** 1.10.0 shipped as soon as P3.17 closed, with P1.14, P1.15, P1.23 and P4.4. Every remaining item below (the rest of "v1.9.1" and all of "v1.10.0") now goes into **2.0.0**, released when they are all done.

**v1.9.1 — Stability & core engine fixes.**
- ~~**P3.17** splits `db_api.c` so CI turns green again.~~ Done 2026-12-17.
- ~~**P1.23** step 3 gets committed.~~ Done.
- ~~**P3.18** makes CI run on feature branches, and makes the Windows and compat jobs able to fail the run.~~ Done 2026-12-17.
- ~~**P3.20** runs TSan and static analysis on the write lanes.~~ Done 2026-12-18.
- ~~**P1.25** fixes writers on the same table.~~ Done 2026-12-18 (2,2×).
- ~~**P3.19** adds fuzz targets for the six parsers.~~ Done 2026-12-18.
- ~~**P4.6** gets its review fixes: every import error is printed, and the `-d` trap is closed.~~ Done 2026-12-18.

*Why this order:* no release can go out while CI is red (rule: release only on green checks), and P3.17 is red at HEAD. The write lanes are new concurrent code, so TSan must cover them (P3.20) before P1.25 adds more locking. Fuzzing runs on parsers the v1.10 items will change.

**v1.10.0 — Ecosystem & framework parity.**
- ~~**P4.25** partitioned dumps.~~ Done.
- ~~**P4.27** parenthesised query expressions.~~ Done.
- ~~**P4.26** migration DDL.~~ Done 2026-12-18.
- ~~**P4.28** transactions and dynamic SQL in procedures.~~ Done 2026-12-18.
- ~~**P4.30** missing functions.~~ Done 2026-12-18.
- ~~**P4.31** remaining statements (needs P4.27 for `VALUES ROW`).~~ Done 2026-12-18.
- **P4.29** accounts, roles and grants, then the **P4.5** `mysql` schema views on top of P4.29.
- ~~P4.3 (FULLTEXT index)~~ and ~~P4.2~~ and ~~P4.14~~ done 2026-12-18.

*Why this order:* importing a dump is the first thing a user moving off XAMPP does, so P4.25 comes first. Query builders and migrations come next. Accounts are last because the `mysql.user` views and phpMyAdmin's account pages both need the P4.29 model.

**v2.0.0 — Commercial polish & scale.**
- **P4.18** signed binaries and SBOM, then **P4.19** auto-update.
- **P4.17** macOS: server first, then the GUI.
- **P4.16** accessibility, after the P4.15 string table is complete.
- Remaining parts of P3.14 and P3.15: the over-the-wire MariaDB benchmark, and the 8-hour soak test on a dedicated machine.

*Why this order:* auto-update must only install signed builds. Screen-reader labels come from the same string table as the translations. The scale proofs are what a commercial 2.0 claim rests on.

### Items

- [x] **P4.1 `[COMPAT]` No EVENT scheduler (`CREATE EVENT`, `SHOW EVENTS`, `@@event_scheduler`)** — `[reproduced]` · **Size:** `M` · **Deps:** `P1.17`
  - **Where:** missing — `src/query/parser.c:5100` (`SHOW` rejects `EVENTS`), the `CREATE` dispatch in `parser.c` has no `EVENT` branch; `information_schema.EVENTS` exists only as an empty 3-column stub (`src/query/executor.c:6374`); planned in `README.md:817,1671`.
  - **Why:** probe `eng.c`: `CREATE EVENT e1 ON SCHEDULE EVERY 1 MINUTE DO …` → "Unexpected token: e1"; `SHOW EVENTS` → parse error; `SELECT @@event_scheduler` → unknown variable. MariaDB and MySQL schedule SQL with `CREATE EVENT` and the `event_scheduler` variable (mariadb.com/kb/en/events/); dumps made with `mysqldump --events` and apps that purge old rows with events (WordPress plugins, Matomo [not-verified]) fail on import or silently stop cleaning up.
  - **Do:** catalog object (name, `AT` / `EVERY` + `STARTS` / `ENDS`, `ON COMPLETION [NOT] PRESERVE`, `ENABLE` / `DISABLE`, definer, body stored like a routine); one scheduler thread in the engine sleeping until the next due time, running each body as its definer in its own session (needs P1.17 to not block clients); `event_scheduler` ON / OFF; `ALTER` / `DROP EVENT`, `SHOW EVENTS`, `SHOW CREATE EVENT`, full `information_schema.EVENTS`; dump / import (`/*!50106 CREATE EVENT … */`). Rejected: delegating to OS cron / Task Scheduler (not portable, no SQL semantics, breaks the single-binary model).
  - **Done when:** `tests/test_sql.c` with an injectable clock: an `EVERY 1 SECOND` event inserts rows, `AT` + `ON COMPLETION NOT PRESERVE` drops itself, events survive a restart; a mysqldump with `--events` imports (`tests/test_mysql_import.c`).
  - **Fatto il 2026-12-04.** Catalogo v9 (`EventSchema` dopo i trigger, log del catalogo `CD_VERSION` 4): nome, definer,
    corpo, `AT` o `EVERY` (anche `'1:30' HOUR_MINUTE`, mesi con l'ultimo giorno del mese come MySQL) + `STARTS` / `ENDS`,
    `ON COMPLETION [NOT] PRESERVE`, `ENABLE` / `DISABLE` / `DISABLE ON SLAVE`, `COMMENT`. `ALTER EVENT` (anche
    `RENAME TO`, `DO`), `DROP EVENT [IF EXISTS]`, `SHOW EVENTS`, `SHOW CREATE EVENT`, `information_schema.EVENTS`
    completa, `@@event_scheduler` / `SET GLOBAL event_scheduler` (solo amministratori). Un thread del motore
    (`bg_thread_start` in `locks.c`, parte solo se esiste almeno un evento) dorme fino alla prossima esecuzione e
    esegue ogni corpo come CALL interna in una sessione sua, coi permessi di chi l'ha creato (la clausola `DEFINER =`
    del testo è ignorata: darsi il definer di un altro sarebbe un modo di prendere i suoi permessi). Le esecuzioni
    perse a motore spento non si recuperano (come MySQL). Dump di SegVault con gli eventi; import di
    `mysqldump --events` (`/*!50106 ... */`, `/*!50117 DEFINER ... */`). Test: `tests/test_sql.c` (ora finta con
    `db_events_run(now)` e il thread vero con `EVERY 1 SECOND`), `tests/test_auth.c` (permessi del definer),
    `tests/test_mysql_import.c` (dump e reimport), `tests/test_win.c` (thread su Windows, wine).
    **Trovato e corretto lungo la strada:** `word_is` riconosceva il token di fine testo (porta il testo dell'ultima
    parola: `ALTER EVENT e DISABLE` girava all'infinito); `CREATE PROCEDURE p() INSERT INTO b.t ...` creava `p` nel
    database `b` invece che in quello corrente, e un trigger con un corpo così era rifiutato (ora `qual_save` /
    `qual_restore` nel parser: i nomi qualificati del corpo non decidono dove si crea l'oggetto); l'import dei dump
    scartava ogni `ALTER x y DISABLE`, non solo `ALTER TABLE ... DISABLE KEYS`.
    **Fatto dopo (sera):** `INSERT` / `UPDATE` / `DELETE` su `altro.t` dentro un corpo (procedura, trigger, evento):
    ogni istruzione del corpo ricorda i suoi nomi qualificati (`stmt_take_quals`, le stesse regole delle istruzioni
    normali) e `rt_exec` la esegue in quel database (`catalog_set_thread_db`), permessi compresi (un utente senza
    permessi su `altro` non ci scrive con una CALL: `tests/test_auth.c`). Prima: "Table not found".
    **Resta:** il testo del corpo è ricostruito dai token (`evlog (what)` torna `evlog(what)`), come per procedure e
    trigger; destinazione qualificata con sorgenti non qualificate (`INSERT INTO altro.t SELECT … FROM qui`) dà lo stesso
    errore "different databases" delle istruzioni normali.

- [x] **P4.2 `[COMPAT]` Spatial types are accepted but have no functions or indexes (`POINT` column OK, `ST_*` unknown, `SPATIAL KEY` dropped)** — `[reproduced]` · **Size:** `L` · **Deps:** `none`
  - **Where:** `src/query/parser.c:4270` (`SPATIAL` keys discarded: "SPATIAL: ignorato"); no geometry type or `ST_*` function in `src/query/executor.c`.
  - **Why:** probe `eng.c`: `CREATE TABLE g (id INT PRIMARY KEY, p POINT NOT NULL, SPATIAL KEY (p))` → OK, then `SELECT ST_AsText(ST_GeomFromText('POINT(1 2)'))` → "Unknown function 'ST_ASTEXT'", `ST_Distance_Sphere(POINT(…), POINT(…))` → unknown function. MariaDB provides geometry types and constructors such as `POINT`, `ST_BUFFER`, `ST_AsGeoJSON` (mariadb.com/docs/server/reference/sql-statements/geometry-constructors/geometry-constructors.md); `ST_Distance_Sphere` and SPATIAL indexes on MariaDB [not-verified: page not fetched]. Store-locator / delivery-zone plugins and Laravel spatial packages need at least points, WKT / WKB I/O, distance and bounding-box search.
  - **Do:** a `GEOMETRY` family stored as MySQL internal WKB (4-byte SRID + WKB) so the wire protocol returns the same bytes as MySQL; functions in two steps: (a) `ST_GeomFromText` / `ST_AsText` / `ST_AsGeoJSON` / `ST_X` / `ST_Y` / `ST_SRID` / `ST_Distance` / `ST_Distance_Sphere` / `MBRContains` / `ST_Within` for points and polygons; (b) an R-tree (or quadtree over the existing B+tree code) for `SPATIAL` indexes. Rejected: linking GEOS (C++ runtime, breaks the zero-dependency single binary).
  - **Done when:** `tests/test_sql.c` covers WKT round trips, `ST_Distance_Sphere` against known city distances (±0.1 %), and a 100 000-point bounding-box query that reads < 1 % of the rows with an `EXPLAIN` showing the spatial index.
  - **Fatto, passo (a) (2026-12-11):** `src/query/eval_geo.c`, valori nel formato interno di MySQL (SRID 4 byte LE + WKB)
    come BLOB, stessi byte di MySQL sul protocollo. Lettura WKT (tutti i 7 tipi, EMPTY, SRID, `axis-order`), WKB,
    `POINT(x,y)`; scrittura `ST_AsText`/`ST_AsWKT`/`ST_AsBinary`/`ST_AsGeoJSON` (decimali massimi); `ST_X`/`ST_Y`/
    `ST_Latitude`/`ST_Longitude`/`ST_SRID` (anche a 2 argomenti)/`ST_GeometryType`; `ST_Distance` (piana, Vincenty
    su WGS84 per due punti in SRID 4326), `ST_Distance_Sphere` (raggio 6370986 come MySQL), le 9 `MBR*`,
    `ST_Contains`/`ST_Within`/`ST_Intersects`/`ST_Disjoint`/`ST_Equals`, `ST_Area`, `ST_Length`; SRID 4326 in ordine
    lat lon come MySQL 8 con il controllo degli intervalli; errori con i testi di MySQL ("Invalid GIS data provided to
    function …", SRID diversi). Colonne `GEOMETRY ... SRID n` accettate. Test in `tests/test_sql.c` (Roma-Milano
    476884 m come MySQL). **Limiti:** `ST_Contains` & co. sono un'approssimazione (vertici e punti medi dei lati,
    esatta per punti in poligoni); i metadati della colonna dicono BLOB e non GEOMETRY; mancano `ST_Buffer`,
    `ST_Union` e le altre operazioni insiemistiche. **Passo (b) fatto (0e80676):** R-tree in memoria per `SPATIAL KEY`,
    usato dal pianificatore per le relazioni con una geometria costante.

- [x] **P4.3 `[COMPAT]` `FULLTEXT` is a per-row filter: full table scan and a relevance that is always 1** — `[reproduced]` · **Size:** `L` · **Deps:** `P1.15` (index persistence)
  - **Where:** `src/query/executor.c:4779-4800` (`MATCH_AGAINST` evaluated per row), `:3211` (`ft_score`: term matching without document frequencies); `FULLTEXT KEY` parsed but builds no inverted index.
  - **Why:** probe `eng.c` on 3 documents: `MATCH(body) AGAINST('database')` returned score `1` for both matching rows (no ranking), `EXPLAIN` shows "Table scan" + "Filter WHERE MATCH_AGAINST(…)"; boolean mode (`+database -embedded`) works. MariaDB "calculates a relevance for each result" in natural-language and boolean modes (mariadb.com/kb/en/full-text-index-overview/). WordPress search plugins and Laravel Scout's database engine sort by relevance; on a 100 000-post table every search is a full scan of the text.
  - **Do:** an inverted index per `FULLTEXT KEY` (token → posting list of RIDs with term frequency) maintained by `mi_on_insert` / `mi_on_delete` like the other in-memory indexes and written at checkpoint like the B+trees; BM25-style scoring with MySQL's stopword list and `ft_min_word_len` semantics; `IN BOOLEAN MODE` operators over postings; planner uses the index when `MATCH` is in `WHERE`. Rejected: n-gram trigram LIKE acceleration (does not give MySQL's relevance order).
  - **Done when:** relevance order on a fixed corpus matches MariaDB's order for the top 10 of 20 test queries (corpus + expected lists in `tests/fixtures/`); a 100 000-row search reads < 2 % of the pages (`EXPLAIN ANALYZE`).
  - **Fatto, prima parte (2026-12-06): la pertinenza.** Come InnoDB: TF x IDF^2 con IDF = log10(righe / righe con la
    parola), log10(1.0001) per una parola presente in tutte le righe (le righe restano, come in MariaDB), le 36 parole vuote
    predefinite di InnoDB, parole di 3-84 caratteri; prefissi e frasi di BOOLEAN MODE con la stessa formula. N e le righe
    per parola vengono da una lettura della tabella, una volta per statement (`ft_stats` in `src/query/eval.c`).
    Confronto con MariaDB 10.11 InnoDB su 300 documenti e 15 ricerche (naturali e booleane): stesse righe e stessi
    punteggi (a 2e-6) in 15 su 15; test in `tests/test_sql.c` con i valori di MariaDB.
  - **Fatto, seconda parte (2026-12-18): l'indice invertito.** `src/query/fulltext_index.c`: per ogni `FULLTEXT KEY`
    parola → righe, in memoria come l'R-tree di P4.2 (costruito alla prima ricerca, seguito dalle scritture, buttato
    su ROLLBACK/ALTER/TRUNCATE). Il pianificatore legge solo le righe candidate (unione delle parole cercate, o
    intersezione delle parole `+`) e ricontrolla la condizione; N e righe per parola del punteggio vengono dall'indice
    invece che da una lettura della tabella. EXPLAIN: "Full-text index scan". Test: 14 ricerche confrontate con una
    tabella senza indice dopo scritture e ROLLBACK. Limiti: indice non scritto su disco (si ricostruisce dopo il
    riavvio), `MATCH(...) > 0` non usa l'indice.

- [x] **P4.4 `[COMPAT]` No binary log: no replication source, no point-in-time recovery, `@@log_bin` / `SHOW MASTER STATUS` fail** — `[reproduced]` · **Size:** `XL` · **Deps:** `P1.17`
  - **Fase 1 fatta (2026-12-07):** le variabili del binlog rispondono come un MySQL 8 con `log_bin = OFF`
    (`log_bin` 0, `server_id` 1, `binlog_format` ROW, `log_bin_basename` / `log_bin_index` vuote,
    `log_bin_trust_function_creators` 0, `binlog_expire_logs_seconds`, `max_binlog_size`, `sync_binlog`,
    `binlog_checksum` CRC32, `log_replica_updates` ON), sia in-process sia sul protocollo MySQL (le due tabelle
    aggiornate insieme); `SHOW MASTER STATUS` / `SHOW BINARY LOG STATUS` e `SHOW BINARY LOGS` restano insiemi
    vuoti con le colonne di MySQL, come con il binlog spento. Test in `tests/test_sql.c`, `tests/test_mysql.c` e
    `tests/test_server.c`. **Restano le fasi 2 e 3** (WAL archiviato + ripristino a un istante, flusso di righe).
  - **Fase 2 fatta (2026-12-11), lato motore:** `SET GLOBAL wal_archive = ON | OFF` (persistente: la cartella
    `<dati>/wal-archive` con il file `max_mb`, 1 GB predefinito, i segmenti più vecchi si scartano oltre il limite).
    Con l'archivio acceso il log non si butta a checkpoint, troncamento, ripristino dopo un crash e chiusura pulita:
    si copia in `wal-archive/<lsn>.wal`. I `COMMIT` portano l'istante (µs), e un record `LOG_TIME` chiude ogni
    statement in autocommit e ogni DDL (i loro record non hanno un COMMIT). `BACKUP TO` scrive `wal-start.lsn`;
    `db_restore_at(cartella, 'AAAA-MM-GG HH:MM:SS')` ripristina il backup, ricostruisce un log dai segmenti fino
    all'ultimo istante ≤ quello chiesto e lo fa rigiocare al ripristino dopo un crash (le transazioni non chiuse si
    annullano); gli alberi degli indici su disco si ricostruiscono (non sono nel log). I dati di prima vanno in
    `before-restore`. Test in `tests/test_backup.c` (istante tra due gruppi di scritture, errori: istante non
    valido, prima del backup, archivio di un altro backup, backup senza `wal-start.lsn`).
  - **Fase 2 completata (2026-12-11):** `RESTORE [DATABASE] FROM '…' [UNTIL | TO '…']` da SQL (solo amministratori,
    lock globale, rifiutato dentro una transazione; dopo il ripristino la sessione ritrova utente e database per
    nome), `SET GLOBAL wal_archive_max_mb = N` (1..16777216) e `@@wal_archive` / `@@wal_archive_max_mb` anche sul
    protocollo MySQL, GUI *Ripristina backup* con `cartella @ istante`. Test in `tests/test_backup.c` e
    `tests/test_sessions.c`. **Resta la fase 3** (`COM_BINLOG_DUMP`, flusso di righe).
  - **Fase 3 fatta (2026-12-12), P4.4 chiusa:** `src/tx/binlog.c`, log binario nel formato di MySQL 8 (v4, ROW, CRC32)
    in `<dati>/binlog/` (`binlog.000001` …, `binlog.index`), acceso con `SET GLOBAL log_bin = ON` (marcatore `ON`,
    persistente). Le righe di una transazione si accumulano per sessione e si scrivono al COMMIT (BEGIN, TABLE_MAP,
    WRITE/UPDATE/DELETE_ROWS v2, XID); ROLLBACK le scarta, ROLLBACK TO SAVEPOINT le tronca; DDL come QUERY;
    rotazione a 1 GB. `SHOW BINARY LOGS`, `SHOW MASTER STATUS` / `BINARY LOG STATUS`, `SHOW BINLOG EVENTS` dai file;
    `@@server_uuid` in `<dati>/auto.cnf`, `@@log_bin` vero anche in `information_schema`. Sul protocollo MySQL
    `COM_REGISTER_SLAVE` e `COM_BINLOG_DUMP` (ROTATE artificiale, Format_desc con log_pos 0 oltre la posizione 4,
    eventi dal file:pos, attesa dei nuovi con heartbeat ogni 15 s, EOF con `NON_BLOCK`; `Binlog Dump` nei processi,
    `KILL` lo chiude; solo amministratori, 1227; file sconosciuto 1236). Test in `tests/test_binlog_rows.c` e
    `tests/test_server.c`. **Fuori:** commit a due fasi col WAL (una caduta fra i due perde la transazione dal
    binlog), `PURGE` / `FLUSH BINARY LOGS`, `sql_log_bin = 0`, GTID, righe delle tabelle temporanee filtrate,
    `CREATE TABLE … SELECT` solo come QUERY, UPDATE senza immagine precedente completa, TIME2 con fsp 1–4,
    heartbeat non configurabile (`@master_heartbeat_period`).
  - **Where:** missing — `src/query/parser.c:5100` rejects `SHOW BINARY LOGS` / `SHOW MASTER STATUS`; `@@log_bin`, `@@server_id`, `@@binlog_format` unknown (`executor.c:2772-2790`); the WAL (`src/tx/wal.c`) is physical (page / row images by RID), not a logical change stream.
  - **Why:** probe `eng.c`: all three statements error. MariaDB's binary log "contains a record of all changes to the databases" and is used "for replication and point-in-time recovery" (mariadb.com/kb/en/binary-log/). For a local stack the realistic needs are (a) point-in-time restore after a bad migration ("undo the last 10 minutes"), (b) CDC feeds for local dev of Debezium-style consumers, (c) tools that probe `@@log_bin` before dumping [not-verified which ones abort].
  - **Do:** phase 1 — answer the variables (`log_bin = OFF`, `server_id = 1`) and `SHOW MASTER STATUS` empty, so tools proceed; phase 2 — keep archived WAL segments after checkpoints (opt-in, size-capped) + `RESTORE … TO '2026-11-24 10:00'` replaying from the last `BACKUP TO`; phase 3 — a logical row-event stream (ROW format) over the MySQL replication protocol (`COM_BINLOG_DUMP`). Rejected: statement-based binlog (non-deterministic functions, diverges).
  - **Done when:** phase 1: the probe statements answer like a MySQL with `log_bin=OFF`; phase 2: `tests/test_backup.c` restores to a timestamp between two transactions exactly.

- [~] **P4.5 `[COMPAT]` Admin tools see gaps: `information_schema` does not list itself, 9 of its tables are missing, `SHOW STATUS LIKE` fails, `@@sql_mode` is empty** — `[reproduced]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `src/query/executor.c:6340-6380` (virtual `information_schema` tables), `:2772-2790` (system variables), `src/query/parser.c:5100` (`SHOW` forms).
  - **Why:** probe `eng.c`: `SELECT table_name FROM information_schema.tables WHERE table_schema = 'information_schema'` → 0 rows (DBeaver / HeidiSQL / Workbench browse that schema [not-verified: tools not installed here]); missing `COLLATION_CHARACTER_SET_APPLICABILITY`, `SCHEMA_PRIVILEGES`, `TABLE_PRIVILEGES`, `COLUMN_PRIVILEGES`, `GLOBAL_STATUS`, `FILES`, `INNODB_TRX`, `KEYWORDS`, `ST_GEOMETRY_COLUMNS`; `SHOW STATUS LIKE 'Threads_connected'` → "Unexpected token: LIKE"; `@@sql_mode` = '' (MySQL 8 default is strict, so apps tested on SegVault can break on MySQL with strict-mode errors and vice versa); `@@max_connections` = 64. phpMyAdmin / Adminer were not run in this review (no PHP copy of them available offline) [not-verified].
  - **Do:** generate `information_schema` rows for its own tables; add the missing tables (privileges from `src/bridge/auth.c`, `GLOBAL_STATUS` from `db_engine_stats`, `KEYWORDS` from the lexer table); `SHOW [GLOBAL | SESSION] STATUS [LIKE …]`; an honest `sql_mode` (e.g. `STRICT_TRANS_TABLES,NO_ZERO_DATE,…` matching the actual checks) and per-session `SET sql_mode` that toggles the strict / lenient behaviours already implemented; a CI job that runs Adminer and phpMyAdmin's own test pages against `segvault-server` (P3.13).
  - **Done when:** `tests/test_mysql.c` asserts each listed statement; Adminer 4.8 and phpMyAdmin 5.2 open every page of a sample database without a SQL error (scripted with PHP's built-in client in CI).
  - **Partly fixed (2026-11-28):** `information_schema` lists itself in `SCHEMATA`, `TABLES` (`SYSTEM VIEW`) and `COLUMNS`; new tables `GLOBAL_STATUS` / `SESSION_STATUS` (buffer pool, log, lock waits, deadlocks with MySQL names), `KEYWORDS` (the lexer's reserved words, `lexer_keyword_at`), `SCHEMA_PRIVILEGES` / `TABLE_PRIVILEGES` and the until-now empty `USER_PRIVILEGES` from the grants of `auth.c` (own rows, all for an administrator), `COLUMN_PRIVILEGES` (empty: no column grants), `COLLATION_CHARACTER_SET_APPLICABILITY`, `ST_GEOMETRY_COLUMNS` (spatial columns), `FILES` and `INNODB_TRX` (empty); `SHOW [GLOBAL | SESSION] STATUS [LIKE | WHERE]` (plain `SHOW STATUS` stays SegVault's summary); `@@sql_mode` = `STRICT_TRANS_TABLES,NO_ZERO_IN_DATE` (plus `PIPES_AS_CONCAT` outside the MySQL protocol), the checks the engine really makes (probed: out-of-range / too long / invalid dates rejected, `'0000-00-00'` accepted, `1/0` = NULL, loose `GROUP BY`). `@@max_connections` = the MySQL budget (P2.16). Tests in `tests/test_mysql.c`. **2026-12-06:** `SET [SESSION] sql_mode = espr | DEFAULT` (also `@@session.`, expressions such
    as WordPress' and Laravel's `REPLACE(@@sql_mode, ...)`) sets the session's value, normalized like MySQL (upper case, no
    empty items), kept per session (`ExecSessionState`). Without `STRICT_TRANS_TABLES` / `STRICT_ALL_TABLES` /
    `TRADITIONAL`, INSERT and UPDATE store what MySQL stores instead of failing: text cut to the column's characters,
    leading number of a text (0 if none), numbers clamped to the type (TINYINT ... BIGINT, UNSIGNED, DECIMAL(p,s)), invalid
    dates as zero dates (`coerce_value`, and clamping in `row_fits`). Tests in `tests/test_mysql.c` and
    `tests/test_sessions.c`. **Fatto (2026-12-08):** avvisi per i valori corretti (`SHOW WARNINGS` / `SHOW ERRORS`,
    `SHOW COUNT(*) WARNINGS`, `@@warning_count`, `information_schema.SESSION_VARIABLES` e il campo *warnings* dell'OK
    packet; codici 1264 / 1265 / 1292 / 1366), `SET sql_mode` applicato anche via protocollo MySQL. **Resta:** la CI
    con Adminer / phpMyAdmin (P3.13).
  - **Review 2026-12-12:** `[reproduced]` engine probe (`/tmp/sv_audit_probe/sql2/t.sql`, scratch data dir): `USE mysql`, `SELECT … FROM performance_schema.global_status`, `SELECT … FROM sys.schema_unused_indexes` → "Unknown database" (`src/query/select_plan.c:450`); `SELECT @@gtid_executed` → "Unknown system variable" (`src/query/eval.c:337`). phpMyAdmin reads `mysql.user` for "User accounts" and Workbench's dashboard reads `performance_schema` / `sys` `[not-verified: tools not run]`. **Do:** expose a read-only `mysql` schema with `user` / `db` / `tables_priv` views over the accounts store (P4.29), an empty-but-present `performance_schema` with `global_status` / `global_variables` / `session_variables` mapped onto `SHOW STATUS` / `SHOW VARIABLES`, and `@@gtid_executed` / `@@gtid_mode` = `''` / `OFF`. **Done when:** the three SELECTs above return rows (or an empty set), not errors, in `tests/test_infoschema.c`.
    **Fatto (2026-12-18):** schemi virtuali di sola lettura `mysql` (`user`, `db`, `tables_priv` dai permessi di
    `auth.c`: colonne `*_priv` Y/N, `account_locked` = Y per i ruoli, privilegi di tabella in `Table_priv`),
    `performance_schema` (`global_status`, `session_status`, `global_variables`, `session_variables`, le stesse
    righe di `information_schema`) e `sys` (`schema_unused_indexes`, vuota); qualificati (`mysql.user`) o dopo
    `USE mysql`, con `DATABASE()` e `SHOW TABLES`; un database vero con lo stesso nome vince; scritture → "... is
    read-only"; `mysql.*` chiede SELECT su mysql (USE di `sys` / `performance_schema` libero come
    `information_schema`); `@@gtid_executed` / `@@gtid_purged` = ''. `src/query/infoschema.c` (`sysschema_open`),
    `catalog_sys_schema` in `src/catalog/schema.c`. Test in `tests/test_mysql.c` e `tests/test_auth.c`.
    shortcut: i tre schemi non compaiono in `SHOW DATABASES` / `SCHEMATA`. **Resta:** la CI con Adminer /
    phpMyAdmin (P3.13).

- [~] **P4.6 `[UX]` SQL dump import and export are whole-file in memory: import capped at 256 MB with ≥ 2× the file in RAM, export holds the entire dump; no CLI / `SOURCE` / `LOAD DATA`** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `src/widgets/window.c:4291-4303` (`read_whole_file`: grows a buffer to the whole file and gives up at 256 MB), `:4355-4379` (`run_file`: whole text → `mysql_translate` makes a second full copy → `run_text`); export: `dump_database` (`:4383`) appends every table's `CREATE` and every row as `INSERT` text to one in-memory `SBuf` (`:4391`, rows read with `SELECT * FROM t` materialised per table, `:4410`) and writes the file only at the end; `src/server/main.c` has no import option; the parser has no `LOAD DATA` (grep `LOAD DATA` in `src/query/parser.c`, `src/bridge/db_api.c`: none) and the wire does not advertise `CLIENT_LOCAL_FILES` (`src/server/mysql_wire.h:23-35`).
  - **Why:** WordPress / WooCommerce / Magento dumps of 0.5–5 GB are routine when moving a site to a local stack; above 256 MB the GUI reports "Cannot read … : <strerror(errno)>" with an unrelated errno, below it peak memory is file × 2 plus results. XAMPP users import with `mysql < dump.sql` or phpMyAdmin (streaming on the server side) — SegVault has neither a client nor `LOAD DATA`.
  - **Do:** a streaming importer: 1 MB reads, a statement splitter state machine (strings, comments, `/*! */`, `DELIMITER`) shared with `mysql_translate` per statement; worker thread with progress (bytes / total, statements, rows / s), cancel, stop-or-skip on error, resume from byte offset; `.sql.gz` via a small inflate (no zlib dependency) ; `segvault-server --import FILE [--database DB]`; `LOAD DATA [LOCAL] INFILE` with `CLIENT_LOCAL_FILES` on the wire. Rejected: memory-mapping the file (still 2× after translation; 32-bit address limits irrelevant but Windows mapping of > 4 GB files on FAT/USB sticks fails).
  - **Done when:** a generated 2 GB dump imports with RSS < 150 MB and a progress bar, and the GUI dump of a 2 GB database writes the file with RSS < 150 MB (rows streamed per block, P1.14 single-table streaming already exists); `tests/test_mysql_import.c` checks that the streaming splitter fed one byte at a time yields the same statements as the whole-file splitter.

  - **Fatto (2026-12-02):** lettura in streaming (`SqlStream` in `src/app/mysql_import.c`: righe complete → DELIMITER
    e commenti versionati → `sql_split` a ogni ';' → traduzione dei dump per statement; `mysql_translate` è lo stesso
    codice sul testo intero, provato identico al vecchio su tutti i dump dei test, gli esempi e un corpus sintetico a
    pezzi da 1 / 3 / 7 / 4096 byte / 1 MB), import da file `src/app/sql_import.c` (blocchi da 1 MB, transazioni da
    1 000 statement / 16 MB quando il file non ne ha, errore con numero dello statement e posizione, `--force`,
    annullamento, database creato se manca), dump `src/app/sql_dump.c` spostato da `window.c` (file temporaneo +
    rinomina, righe a blocchi con `db_execute_stream`, INSERT estesi da ~1 MB), GUI (file > 16 MB in streaming con
    MB nel riquadro d'attesa, Esc annulla), `segvault-server --import FILE [-d DB] [--force]` / `--dump DB FILE`.
    Misure: 741 MB (1,8 M righe) importati in 10,8 s con RSS < 270 MB (cache 64 MB); dump 724 MB con 71 MB. Test in
    `tests/test_mysql_import.c` (59). **Fatto (2026-12-11):** `LOAD DATA [LOCAL] INFILE` nel motore (`FIELDS` /
    `LINES` / `IGNORE n LINES` / colonne / `SET` / `REPLACE` / `IGNORE`, errori con la riga del file, avvisi) e sul
    protocollo MySQL (`CLIENT_LOCAL_FILES`, richiesta `0xFB` + nome, file temporaneo, `LOCAL` senza privilegio
    `FILE`); test in `tests/test_mysql.c` e `tests/test_server.c`.
  - **Fatto (2026-12-11):** `.sql.gz` con un decompressore interno (`src/app/gunzip.c`, niente zlib: blocchi
    stored/fissi/dinamici, più membri, CRC-32 e ISIZE controllati, file troncati o corrotti segnalati); ripresa con
    `--import FILE --from-statement N` (rifà solo `USE`/`SET` prima di N), suggerita dal messaggio d'errore
    (`resume_at`: l'istruzione fallita, o il `BEGIN` della transazione del file rimasta aperta, annullata). GUI: i
    `.gz` vanno sempre a flusso, filtro `*.gz`. Test in `tests/test_mysql_import.c` (76), ASan/UBSan, fuzz di 6000
    file corrotti. **Resta:** la GUI non vista a schermo (solo compilata), e il picco di memoria alla chiusura dopo
    un import grande (alberi degli indici costruiti in memoria, P1.21).
  - **Review 2026-12-12:** `[code]` `segvault-server --import FILE --force` prints only the **last** error (`src/server/main.c:149`, `if (p.error[0]) fprintf(stderr, "import: %s\n", p.error);`) plus a count (`:150-151`); a dump with 40 refused statements (e.g. partitioned tables, P4.25) tells the user "40 errors" and shows one. Also a CLI trap seen during this audit: `-d` is the default **database name**, not the data directory (usage at `main.c:160-200`), so `segvault-server -d /some/dir --import x.sql` imports into the default `./data`. **Do:** print every error with its statement number and the first 80 characters of the statement (cap at 100 lines, then "… N more"), and refuse a `-d` value containing `/` or `\` with "did you mean the data directory? pass it as the last argument". **Done when:** a test imports a file with three bad statements under `--force` and stderr lists all three; `-d /tmp/x` exits non-zero with the hint.
  - **Fatto (2026-12-18):** `SqlImportOptions.on_error` riceve ogni statement fallito ("statement N (near byte B):
    errore -- primi 80 caratteri"); la CLI ne stampa fino a 100 e poi "... N more errors", `p->error` resta il primo
    (GUI invariata). `-d` con `/` o `\` esce con 2 e il suggerimento. Test: tre errori sotto `--force` in
    `tests/test_mysql_import.c` (79), `-d /tmp/x` nel target `make test`.
- [x] **P4.7 `[PHP]` One PHP for every site: no side-by-side versions, no per-site version, and `get-php.cmd` installs an unverified "latest"** — `[code]` · **Size:** `L` · **Deps:** `P2.16`
  - **Where:** `src/server/server.h:48-49` (one `php_cgi` or one `php_fcgi` per server), `:17-23` (`SvSite` = name + target only), `src/server/fastcgi.c:452` (silent cap of 36 `-d` overrides per pool), `:714-716` (auto-detection knows `C:\xampp\php` and `C:\UniServerZ\core\php83`, not Laragon), `packaging/windows/get-php.cmd:10-13` (first of 8.5 / 8.4 / 8.3 that downloads, `…-latest.zip`, no SHA-256 check); documented limit `README.md:229-230`.
  - **Why:** XAMPP ships one PHP per installer (8.3.37, 8.4.28, 8.5.13 are separate downloads, apachefriends.org/download.html); UniServerZ switches 7.0–8.3 globally (SourceForge feature list); Laragon switches globally from "Menu > PHP > Version" and auto-adds the newest PHP (laragon.org/docs/multi-version; release 8.0.0). None documents a per-project version — real projects need it (a legacy WordPress on 8.2/8.3 next to a Laravel 12 app on 8.5; PHP 8.2 security support ends 31 Dec 2026 [not-verified: third-party guide forgekit.tools]).
  - **Do:** `php/<version>/` directories; one FastCGI pool per installed version, started lazily by the first request that needs it; per-site choice (`site.NAME.php = 8.3` in `server.ini`, a `.php-version` file in the site folder, a dropdown in the GUI); a runtime manager that downloads official builds (windows.php.net zips verified against the SHA-256 in `releases.json`; on Linux, distro `php-cgi` binaries found on `PATH` per version) and refuses unverified files; per-version `php.ini` generated with the usual extensions. Rejected: a single global switch (restart, breaks parallel projects).
  - **Done when:** two sites on different PHP versions answer concurrently (`tests/test_php.c` with two fake php-cgi binaries reporting their version); a tampered download is rejected.
  - **Fatto, prima parte (2026-12-03):** versioni trovate da sole (`fcgi_find_php_versions`: sottocartelle di
    `php/` accanto all'eseguibile o di `$SEGVAULT_PHP_DIR`, su Linux `php-cgi8.3` / `php-cgi83` / `php83-cgi` del
    `PATH`), o date con `--php-version V=PATH`; scelta per sito con `--site-php NOME=V` (`SvSite.php`), il file
    `.php-version` o la riga `php` di `.tool-versions` nella cartella del sito o sopra `public/`; un pool per
    versione avviato dalla prima richiesta (`php_acquire`, ~20 ms) con le impostazioni della predefinita
    (`php_ini_build`), fermato con PHP. Versione non installata: la predefinita e una riga nel log; versione che non
    parte: 502 col motivo. Anche la GUI passa le versioni trovate. Test (`tests/test_php.c`, 18 controlli): versione
    dal percorso, ricerca, sei siti su tre versioni, due siti lenti su versioni diverse insieme, PHP spento e
    riacceso, versione che non parte. **Resta:** download verificato delle versioni (Windows `releases.json`),
    `php.ini` per versione in `DATA/`, menu della versione per sito nella GUI, `get-php.cmd` con hash. Piano in
    `docs/rfc-servizi-e-php.md`.
  - **Fatto, seconda metà (2026-12-11):** menu della versione per sito nella GUI (1.9.0); download verificato
    (`devtools_get_php`): legge `releases.json` di windows.php.net, sceglie lo zip `nts-*-x64` (nome controllato:
    `php-*.zip`, niente `..`), lo scarica, ne calcola lo SHA-256 (`devtools_file_sha256`) e lo confronta con quello
    pubblicato; se non coincide lo cancella e si ferma ("tampered"). Pannello Strumenti: pulsanti "+ PHP 8.5/8.4/8.3"
    per le versioni mancanti, estratte in `php\<versione>` e subito nel menu dei siti. `get-php.cmd [versione]` fa lo
    stesso controllo con `Get-FileHash`. Ogni versione usa le impostazioni della predefinita (`php_ini_build`), quindi
    un `php.ini` per versione non serve. Test (`tests/test_devtools.c`): scelta per versione e compilatore, nomi e
    hash non validi rifiutati, SHA-256 noto, file manomesso rifiutato e cancellato.

- [x] **P4.8 `[PHP]` No Xdebug integration: no toggle, no IDE configuration** — `[code]` · **Size:** `S` · **Deps:** `P4.7`
  - **Where:** missing (no `xdebug` anywhere in `src/`); pools already pass `-d` options (`src/server/fastcgi.c:452-463`).
  - **Why:** step debugging is the most requested PHP dev feature; XAMPP, UniServerZ and Laragon document no one-click toggle on the pages read (manual `php.ini` editing) [competitor: not documented].
  - **Do:** detect the extension next to each PHP version (`php_xdebug*.dll` / `xdebug.so`), per-site toggle that restarts only that site's pool with `-d zend_extension=xdebug -d xdebug.mode=debug -d xdebug.start_with_request=trigger -d xdebug.client_port=9003`; "Copy VS Code launch.json / PhpStorm path mapping" for the site; optional download of the matching DLL (PHP version / NTS / x64) with hash check. Rejected: Xdebug always on (2–3× slower requests [not-verified]).
  - **Done when:** turning it on for one site leaves other sites' pools untouched (fake php-cgi records its `-d` flags in `tests/test_php.c`); documented in `docs/API.md`.
  - **Deciso il 2026-12-03 (RFC, sezione 2.2):** invece dell'interruttore che riavvia il pool del sito, un secondo pool
    "gemello" con Xdebug (`xdebug.start_with_request=trigger`) che riceve **solo** le richieste col cookie o il
    parametro `XDEBUG_SESSION` / `XDEBUG_TRIGGER` (la "Xdebug detection" di Herd Pro): le altre restano sul pool veloce.
    Avviato alla prima richiesta che lo vuole, come le altre versioni (P4.7).
  - **Fatto il 2026-12-04:** `php_xdebug_trigger` (cookie `XDEBUG_SESSION` / `XDEBUG_TRIGGER`, parametri anche
    `XDEBUG_SESSION_START`) e `php_xd_swap` in `src/server/server.c` (un gemello `PhpXd` per la predefinita e per ogni
    versione, fermato con PHP); `fcgi_xdebug_find` in `src/server/fastcgi.c` (file in `ext/`, poi `php-cgi -m` senza
    e con `zend_extension=xdebug`). Documentato nel README (sezione PHP), non in `docs/API.md` (lì non c'è PHP).
    `test_php` 159: trigger, falsi amici, versione senza Xdebug, riavvio di PHP; provato col php-cgi 8.5 vero senza
    Xdebug (la richiesta risponde, una riga nel log). Restano: la copia del `launch.json` di VS Code / del path
    mapping di PhpStorm e il download della DLL giusta (con P4.7 seconda metà), il campo in un POST.

- [x] **P4.9 `[UX]` No "Quick App": WordPress / Laravel / Symfony / Drupal must be installed by hand** — `[competitor: laragon.org/docs/quick-app]` · **Size:** `M` · **Deps:** `P4.7`, `P4.21`
  - **Where:** missing (no scaffolding code in `src/widgets/` or `src/server/`).
  - **Why:** Laragon's Quick app creates WordPress, Laravel (composer and zip), Symfony, Drupal or a blank project, the database and a pretty URL in one click, with user-defined recipes in `usr/sites.conf` (laragon.org/docs/quick-app); XAMPP and UniServerZ document nothing comparable. SegVault already has the pieces (folder sites on `NAME.localhost`, HTTPS, PHP pools, SQL engine) but not the workflow.
  - **Do:** recipes in a JSON file (download URL + checksum source, post-steps): WordPress (`latest.tar.gz` + checksum from the official API, `wp-config.php` with a dedicated DB user and random salts), Laravel / Symfony (`composer create-project` when Composer is present, else a verified `composer.phar`), Drupal, blank; create database + user (strong random password), write `.env`, open `https://NAME.localhost`; progress and log in the GUI. Rejected: bundling the applications (package size, stale versions).
  - **Done when:** a scripted run creates a WordPress site whose install page answers 200 and whose `wp-config.php` connects; the Laravel recipe reaches the welcome page when Composer is available.

- [x] **P4.10 `[OPS]` Dev servers and workers are not managed: `--site app=5173` proxies to a process the user must start** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `src/server/server.c` named sites with a proxy target (`Site.phost` / `pport`, set up around `:5046-5070`); `README.md:133` (`--site app=5173` → Vite / Next.js); no process supervision besides php-cgi (`src/server/fastcgi.c`).
  - **Why:** Laravel + Vite projects need `npm run dev`, `php artisan queue:work`, `schedule:work` running next to the site; Laragon manages Node.js, Python, Ruby and Go versions (laragon.org/docs/multi-version). Today SegVault users keep extra terminals open and the proxy shows 502 when they forget.
  - **Do:** per-site `procs` (command, cwd, env, restart policy, expected port) started / stopped with the site, logs into the existing per-service log view, crash-restart with backoff, children killed with SegVault (Windows Job Objects, POSIX process groups); port auto-assignment + proxy registration. Rejected: bundling Node / Python runtimes (size; users already have nvm / pyenv).
  - **Done when:** a test supervises a fake dev server: proxy routes to it, a crash is restarted, stop kills the whole process tree (Linux and wine).
  - **Fatto il 2026-12-04:** `src/server/procs.c` (gruppo di processi su POSIX con `PR_SET_PDEATHSIG`, Job Object con
    KILL_ON_JOB_CLOSE su Windows; uscita nel registro come servizio `proc`; riavvio con attese 1, 2, 4 ... 30 s, di nuovo
    1 s dopo 30 s di vita; stop: SIGTERM al gruppo, 2 s, SIGKILL). `--site-proc NOME=CMD` (parte con il server, PORT =
    la porta del proxy) e `"procs"` di `segvault.json` (alla prima richiesta, solo con `--allow-procs`). Test in
    `tests/test_web.c`: proxy verso il dev server finto, riavvio dopo un crash, stop che ferma anche un figlio in
    background, procs del progetto con e senza il permesso. **Restano:** wine (il ramo Windows è solo compilato),
    pannello della GUI (elenco, avvio / arresto a mano, interruttore per `--allow-procs`), porta assegnata da sola.

- [x] **P4.11 `[COMPAT]` No Redis-compatible cache / queue** — `[code]` · **Size:** `L` · **Deps:** `none`
  - **Where:** missing (no RESP server in `src/server/`).
  - **Why:** Laravel projects commonly configure Redis for cache, sessions and queues (Horizon requires it), WordPress uses Redis object-cache plugins; XAMPP and UniServerZ ship no Redis; Laragon's Redis is not mentioned on the pages read [not-verified].
  - **Do:** a built-in RESP2 server on 127.0.0.1:6379 (strings with `EX` / `PX`, hashes, lists with `BLPOP` / `BRPOP`, sets, sorted sets basics, `EXPIRE` / `TTL`, `SELECT`, `FLUSHDB`, pub/sub, `INFO`, `MULTI` / `EXEC`), in memory with optional snapshot at shutdown, shown as a service in the panel. Rejected: bundling Redis / Valkey binaries (no official Windows builds; licence changes of recent Redis releases [not-verified]).
  - **Done when:** phpredis and Predis smoke tests plus Laravel cache / queue tests pass against it in CI.
  - **Fatto il 2026-12-04:** `src/server/resp.c` (RESP2, 16 database, stringhe con EX / PX / NX / XX / GET, contatori,
    hash, liste con BLPOP / BRPOP / LMOVE, insiemi, insiemi ordinati con BYSCORE / LIMIT / WITHSCORES, KEYS / SCAN,
    MULTI / EXEC / WATCH, pub/sub anche con modelli, HELLO 2, INFO, tetto di memoria con OOM), `--redis-port`,
    sempre e solo su 127.0.0.1. Provato con il client Python `redis` (23 controlli) e `tests/test_redis.c` (33, anche
    ASan e TSan). **Restano:** Lua (`EVAL`: le code di Laravel su Redis lo usano, quindi non vanno: si usa il driver
    database), salvataggio alla chiusura, phpredis / Predis nel job compat, interruttore nel pannello della GUI.

- [x] **P4.12 `[NET]` No public sharing (tunnel) for webhooks and phone testing** — `[competitor: laragon.org/docs/quick-share]` · **Size:** `S` · **Deps:** `P4.10`
  - **Where:** missing.
  - **Why:** Laragon's Quick share exposes a project through ngrok ("Menu > www > Share", own authtoken, region choice, QR code; laragon.org/docs/quick-share). Payment / OAuth webhooks and mobile testing need a public URL.
  - **Do:** manage `cloudflared` quick tunnels (no account) or ngrok (authtoken) as supervised processes (P4.10), rewrite the `Host` header to `NAME.localhost`, force a token on the API while shared, optional basic auth, a visible "shared" banner and one-click stop. Rejected: running our own relay service (infrastructure and abuse handling).
  - **Done when:** "Share site" yields a public URL that serves the site while `/api/v1/*` answers 401 without the token.
  - **Fatto il 2026-12-04:** `--share NOME`: cloudflared (PATH o `SEGVAULT_CLOUDFLARED`) come processo del supervisore
    (P4.10), `--url http://127.0.0.1:PORTA --http-host-header NOME.localhost`, indirizzo letto dall'uscita
    (`sv_server_share_url`). **Sicurezza:** una richiesta con `Cf-Connecting-Ip` / `Cf-Ray` o `X-Forwarded-For` con un
    indirizzo esterno è `tunneled`: `client_is_local` falso (niente cruscotto, posta, Xdebug) e `route()` risponde 403
    all'API e a `/.segvault` (403, non 401 col token: da un tunnel l'API non passa mai). Test in `tests/test_web.c` con
    un cloudflared finto; senza il riconoscimento API e cruscotto passavano. **Restano:** ngrok (authtoken), pulsante
    "Share site" e codice QR nel pannello, autenticazione base facoltativa sul sito condiviso.

- [x] **P4.13 `[UX]` No migration from XAMPP / Laragon / UniServerZ (sites, virtual hosts, PHP settings, databases)** — `[code]` · **Size:** `L` · **Deps:** `P4.6`, `P3.13`
  - **Where:** missing; only PHP auto-detection looks at `C:\xampp\php` and `C:\UniServerZ\core\php83` (`src/server/fastcgi.c:714`).
  - **Why:** the target users already have projects in `htdocs` / `www`, virtual hosts in `httpd-vhosts.conf`, tuned `php.ini`, and data in InnoDB files that SegVault cannot read.
  - **Do:** detect installations; import site folders (reference, not copy), virtual hosts → `site.NAME` entries, key `php.ini` settings, and databases by starting their `mysqld` / `mariadbd` if needed and pulling a logical dump over the MySQL protocol with a built-in client (reuse the `tests/test_server.c` client code) streamed into the importer of P4.6; a report of unsupported objects (events, spatial columns, full-text indexes, `VIRTUAL` columns). Rejected: reading InnoDB files directly.
  - **Done when:** against a MariaDB 10.11 with sakila and a WordPress database, the wizard migrates both with equal row counts and the WordPress site loads.
  - **Partly fixed (2026-12-11):** `src/app/migrate.c` finds the installation (`migrate_find`: `C:\xampp`, `C:\laragon`,
    `C:\UniServerZ` on C: and D:, `/opt/lampp`, macOS XAMPP), reads Apache's virtual hosts (XAMPP `httpd-vhosts.conf`,
    Laragon `sites-enabled/*.conf` with its `define ROOT/SITE`, UniServerZ `${US_ROOTF_WWW}`) and the folders of
    `htdocs` / `www`, remaps paths of a moved installation, and says why a site is skipped (bad name, missing folder,
    already a virtual host, already in SegVault). Sites go into `server.ini` by reference; `migrate_apply_php_ini` brings
    the key settings (limits, errors, time zone...) and the `extension=` lines whose DLL / `.so` exists into SegVault's
    php.ini. The Sites tab shows *Import from XAMPP* when one is found and writes the full report next to `server.ini`
    (`server.ini.import.txt`); the same click writes the php.ini settings into the php.ini of the php-cgi in use (created
    from `php.ini-development` if missing) and restarts. Test: `tests/test_migrate.c`. **Fixed (2026-12-18):**
    `src/app/migrate_db.c` pulls the databases over the MySQL protocol (built-in client, `mysql_native_password`),
    starting the installation's `mysqld` / `mariadbd` on a free port if nothing answers on 3306 and stopping it after:
    tables without generated columns in the INSERTs, views, routines, triggers (after the rows) and events, into
    `server.ini.databases.sql`, then imported with `--force`; system databases and those already in SegVault are skipped
    and listed in the report, users and grants are not copied. `tests/test_migrate.c` pulls from a `segvault-server`;
    the CI job `migrate` pulls `tests/fixtures/migrate_mariadb.sql` (WordPress-like and sakila-like) from a real
    MariaDB 10.11 and checks equal row counts with no import errors.

- [x] **P4.14 `[UX]` Mail catcher below Mailpit: no live updates, no release to a real SMTP server, no checks** — `[code]` · **Size:** `S` · **Deps:** `none`
  - **Where:** `src/server/mail.c` (SMTP capture, web page with search at `:701`, JSON API); no SSE / WebSocket, relay or retention code in the file (grep).
  - **Why:** Laragon bundles Mailpit, wired into PHP and the dashboard (laragon.org/docs/mailpit; release 8.0.0); XAMPP ships Mercury (a real MTA, Windows only, apachefriends.org/download.html).
  - **Do:** a Server-Sent Events stream for new messages (the server already streams SSE for PHP); "release" of a message to a configured SMTP relay (STARTTLS); HTML and link checks done locally; retention by count / size with pruning; raw / headers / HTML / text tabs. Rejected: embedding Mailpit (Go binary, second UI).
  - **Done when:** `tests/test_mail.c`: an SSE event arrives within 100 ms of the end of `DATA`; release delivers to a local sink.
  - **Partly fixed (2026-11-28):** `GET /.segvault/mail/api/events` is a Server-Sent Events stream (`mail_events` in `server.c`, `mail_seq` in `mail.c`: one event per message stored or deleted, a ping every 15 s, at most 8 streams because each holds a connection thread or an HTTP/2 worker); the mail page uses `EventSource` and polls only every 15 s (1.5 s again if the stream is refused). Test in `tests/test_mail.c`: the event arrives < 100 ms after the end of `DATA`. Retention by count (2 000) and the HTML / Text / Source tabs already existed. **Still open:** release to a real SMTP relay, local HTML / link checks, retention by size. Aggiunto il 2026-12-03 (RFC,
    sezione 3.2): pannello della posta nella GUI (legge `MailStore` nello stesso processo, aggiornato da `mail_seq`);
    una casella per sito (`sendmail_path` di ogni pool con `--site NOME`, intestazione `X-SegVault-Site`, filtro nella
    pagina, nella GUI e nell'API), come Herd Pro.
  - **2026-12-04:** conservazione per spazio fatta (`mail_set_limits`, `--mail-max-mb`, 512 MB; il più recente resta
    sempre; test in `tests/test_mail.c`). **Casella per sito: il piano del RFC non funziona così com'è.** I pool sono
    per versione, non per sito, e provato con php-cgi 8.5 vero: il parametro FastCGI `PHP_VALUE` viene ignorato (vale
    solo in php-fpm) e le variabili della richiesta non arrivano ai processi che PHP avvia (`sendmail`). Strada che
    funziona su Linux: ogni php-cgi serve una richiesta alla volta, quindi il sito si ricava dal processo che manda:
    per `mail()` il genitore (o il nonno, se c'è `sh -c`) del `--sendmail`, per Laravel / Symfony via SMTP il
    proprietario della connessione (`/proc/net/tcp` → inode → `/proc/PID/fd` dei soli worker). Serve che
    `fcgi_request` annoti il sito sul worker durante la richiesta. Windows: `GetExtendedTcpTable` per la connessione
    SMTP. Oppure arriva da sé con i pool per sito (P4.24).
  - **2026-12-04:** inoltro fatto: `--mail-relay smtp://|smtps://|smtp+plain://`, `--mail-relay-ca`, `POST
    .../ID/release?to=`, link *release* nella pagina; `tls_connect` in `src/server/tls.c` (TLS da client con verifica
    del nome e delle CA, su Windows `org.openssl.winstore:` da OpenSSL 3.2), `relay_message` in `src/server/mail.c`
    (AUTH PLAIN / LOGIN solo dopo STARTTLS, "." raddoppiato, Return-Path / X-SegVault-Rcpt tolti). Test con un SMTP
    finto in `tests/test_mail.c` (70). **Restano:** pannello nella GUI, casella per sito (sopra), controlli HTML e link.
  - **2026-12-11:** controlli HTML e link fatti, tutti locali (niente rete, quindi anche sotto `make test-offline`):
    `GET .../api/messages/ID/check` (`mail_check` in `src/server/mail.c`) e la scheda *Checks* della pagina.
    Intestazioni mancanti (From errore; Subject, Date avviso; Message-ID info), solo HTML senza testo, dimensione
    (10 / 25 MB), HTML oltre 102 KB (Gmail lo taglia), `<img>` senza `alt`, indirizzi relativi, vuoti, `#`,
    `javascript:`, verso la macchina di sviluppo (localhost, 127.x, reti private, `.test` / `.localhost` / `.local`…,
    anche nel testo semplice), `http:` in chiaro, `<script>`, `<form>`. Test in `tests/test_mail.c` (messaggio pieno di
    errori, messaggio pulito senza segnalazioni, 404, 405). **Restano:** pannello nella GUI, casella per sito (sopra).
  - **2026-12-18: chiuso.** Casella per sito senza leggere `/proc`: il nome utente di SMTP AUTH è la casella (come
    Herd: Laravel / Symfony mettono `MAIL_USERNAME=blog`), e per `mail()` il `--sendmail` scrive la propria cartella di
    lavoro (php-cgi entra in quella dello script) in una prima riga `X-SegVault-Dir` che il server usa e toglie:
    `site_of_dir` in `src/server/web.c` (sito configurato con il prefisso più lungo, se no il sito automatico sotto
    la cartella web). Salvata come `X-SegVault-Site`, campo `site` e filtro `?site=` nell'API, menu dei siti nella
    pagina. Pannello Server della GUI: ultimi 5 messaggi con `[sito]` e oggetto, un clic apre il messaggio
    (`/.segvault/mail/?id=N` col link d'amministrazione). Limite: su Windows `mail()` parla SMTP diretto, quindi senza
    AUTH non c'è casella. Test in `tests/test_mail.c` (AUTH PLAIN / LOGIN, `mail()` del PHP vero da `shop.localhost`,
    `sv_server_mail_recent`).

- [x] **P4.15 `[UX]` The desktop app is English-only (no Italian), while docs and release notes are Italian** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Where:** user-visible strings are literals in `src/widgets/*.c` (e.g. `src/widgets/server_view.c` "Start server", "Copy address", "Open SQL editor"); no language setting in `src/widgets/settings.c` (grep `language` / `locale`: none).
  - **Why:** the README and every release note are Italian and the users include Italian schools, but menus, dialogs and errors are English. Laragon, XAMPP and UniServerZ localisation was not verified [not-verified].
  - **Do:** a string table with IDs (`tr(S_SERVER_START)`), Italian and English catalogs compiled in (no gettext dependency, single binary), language from the OS locale with an override in Settings; CI check that draw / status calls receive `tr()` results, plus a pseudo-localised build (+40 % length) to catch truncation in the hand-made layouts.
  - **Done when:** every visible string comes from the table; the Italian build passes a screenshot walk-through of all panels without truncation.
  - **Status (2026-12-11):** done — `src/app/i18n.c` + `i18n_it.inc` (≈515 entries, keyed by the English text so an untranslated string shows in English instead of an ID), FNV hash lookup, language from the OS (`GetUserDefaultUILanguage` / `LC_ALL`·`LC_MESSAGES`·`LANG`) with a **Language** choice in Settings › Appearance; `tr()` at the choke points (button, label, bar buttons, menu bar, context menu, settings panel, status meta, server and sites panels); `SEGVAULT_PSEUDO_L10N=1` gives the +40 % pseudo-locale; `test_i18n` checks no duplicates and that every Italian entry keeps the English printf specs in order. Italian screenshots of the start screen, editor and server panel checked (section headings, tabs, stats line and footer translated; the "Required (forced)" segment shortened to fit). Open: the long help paragraphs in the server panel, a pseudo-locale walk-through, the remaining literals in the grid / designer / users / schema views, and a CI grep for untranslated draw literals.
  - **Status (2026-12-18):** done — every visible text of the widgets and `main.c` goes through `tr()` (helpers such as `button()`, `field()`, `stat_tile()`, `set_msg()` and the line-edit placeholder translate inside); visible `snprintf` formats too, with `tr` declared `format_arg(1)` so `-Wformat` still checks them against the English literal. The catalog has 841 entries. `tests/i18n_lint.py` (run by `make test`) fails when a draw / status literal or a `tr("…")` key has no Italian entry. Left in English on purpose: the UI-script commands, units (KB, ms), product names and engine error matching. A full pseudo-locale walk-through of every panel was not repeated [not-verified].

- [ ] **P4.16 `[UX]` No accessibility layer: screen readers see an empty window** — `[code]` · **Size:** `L` · **Deps:** `P4.15`
  - **Where:** custom-drawn widgets (`src/widgets/*`, `src/platform/xlib.c`, `src/platform/win32.c`); no UI Automation / MSAA / AT-SPI code (grep `UIAutomation`, `IAccessible`, `at-spi`: none).
  - **Why:** schools and public bodies must buy accessible software (EU accessibility rules for public procurement [not-verified]); a blind student cannot use the SQL editor or read result grids. Native-control UIs (XAMPP's control panel) get basic accessibility from the OS [not-verified].
  - **Do:** a Windows UI Automation provider in the platform layer for the main widgets (editor as TextPattern, result grid as GridPattern / TablePattern, buttons as Invoke, tree as ExpandCollapse); AT-SPI2 on Linux later; a keyboard-only audit (focus order, visible focus ring) and a high-contrast theme. Labels come from the P4.15 string table.
  - **Done when:** NVDA reads editor text, grid cells and buttons; a keyboard-only walk-through script of every panel passes.

- [ ] **P4.17 `[PLATFORM]` No macOS build (XAMPP ships macOS arm64)** — `[code]` · **Size:** `XL` · **Deps:** `P4.18`
  - **Where:** the GUI platform layer exists only for X11 and Win32 (`Makefile:9-12`, `src/platform/{xlib,win32}.c`); the server code already has `__APPLE__` branches (`src/server/service.c:170,249`, `src/server/tls.c:231,834`) and the Makefile a Darwin linker branch (`Makefile:25-27`), never built in CI (`.github/workflows/ci.yml` uses Ubuntu only); `README.md:229-231` "Nessuna versione nativa per macOS".
  - **Why:** XAMPP 8.x supports macOS on Apple silicon (apachefriends.org/download.html); a large share of web developers use Macs; UniServerZ and Laragon are Windows-only.
  - **Do:** phase 1: build and run the engine / server suites on a `macos-14` runner (arm64), ship `segvault-server` for macOS; phase 2: a Cocoa platform layer (NSWindow, CoreText, CGContext) implementing `src/platform/platform.h`, app bundle, notarization (P4.18), `launchd` service. Rejected: requiring XQuartz.
  - **Done when:** macOS CI green for the engine / server suites; the GUI app runs on arm64 and passes `tests/test_platform.c` equivalents.

- [ ] **P4.18 `[OPS]` Release binaries are unsigned (SmartScreen / antivirus warnings), no SBOM or provenance** — `[code]` · **Size:** `S` · **Deps:** `none`
  - **Where:** `.github/workflows/release.yml:36-48` (build, `make dist`, upload; no signing step); `dist/SHA256SUMS` only.
  - **Why:** an unsigned `segvault.exe` downloaded from GitHub triggers "Windows protected your PC" and antivirus heuristics; Laragon 8 binaries and installer are code-signed (github.com/leokhoa/laragon/releases/tag/8.0.0); XAMPP's FAQ deals with antivirus false positives instead (apachefriends.org/faq_windows.html).
  - **Do:** Authenticode (OV certificate or Azure Trusted Signing) with `osslsigncode` in the Linux release job (MinGW build) and an RFC 3161 timestamp; GitHub artifact attestations (SLSA provenance) and an SPDX SBOM; macOS signing / notarization with P4.17. Rejected: self-signed certificates (no SmartScreen reputation).
  - **Done when:** `osslsigncode verify` passes on every `.exe` in the release job and the attestation verifies with `gh attestation verify`.

- [ ] **P4.19 `[OPS]` No update mechanism (engine, GUI or PHP runtimes)** — `[code]` · **Size:** `M` · **Deps:** `P4.18`, `P4.7`
  - **Where:** missing; the binaries contain no outbound URL at all (grep of `src/` finds only XML namespace URIs), which also backs the zero-telemetry claim.
  - **Why:** local stacks stay on old PHP / OpenSSL for years; Laragon offers auto update to licensed users only (laragon.org/pricing: free tier "No auto update"); XAMPP and UniServerZ document none.
  - **Do:** opt-in check at start (one GET of an Ed25519-signed manifest, public key in the binary, no identifiers sent), download + verify + atomic swap at next start with automatic rollback if the new binary fails its self-test; same channel for PHP security releases (P4.7); portable mode off by default. Rejected: silent background updates; an updater service running as admin.
  - **Done when:** tests against a local manifest server: valid update applies, tampered manifest / binary rejected, failed self-test rolls back.

- [x] **P4.20 `[DOCS]` No licence file: the README says "educational project" while the engine reports `@@license = MIT`** — `[code]` · **Size:** `S` · **Deps:** `none`
  - **Where:** no `LICENSE` / `COPYING` in the repository root; `README.md:1680-1682` ("Progetto a scopo didattico: puoi studiarlo, farne un fork ed estenderlo"); `@@license = MIT` in `src/query/executor.c:2784` and `src/server/mysql_wire.c:380`; fonts under OFL (`assets/fonts/OFL-*.txt`); PHP downloaded by `packaging/windows/get-php.cmd` (PHP License).
  - **Why:** without a licence nobody has the legal right to redistribute or use the software commercially; package managers (winget, Chocolatey) and schools' procurement require one; the contradictory signals are worse than either choice.
  - **Do:** pick the model (permissive MIT / Apache-2.0, or AGPL-3.0 + commercial licence for a paid edition), add `LICENSE` and a `NOTICE` (fonts OFL, OpenSSL Apache-2.0 when bundled, PHP License for downloaded runtimes), make `@@license` and the About box match; CLA or DCO if dual licensing.
  - **Done when:** `LICENSE` + `NOTICE` exist, `SELECT @@license` and the README agree.
  - **Fixed (2026-11-28):** MIT, matching what the engine already reported: `LICENSE` and `NOTICE` (OFL fonts embedded in the executables, OpenSSL loaded at run time and PHP downloaded by `get-php.cmd`, both not bundled) in the root; `make dist` copies `LICENSE`, `NOTICE` and the `OFL-*.txt` into both packages; README "Licenza", `README.en.md`, `packaging/README.txt`, `CONTRIBUTING.md` (inbound = outbound, no CLA) and the app's Help ("Licence") agree with `SELECT @@license`.

- [x] **P4.21 `[SECURITY]` Open by default: any local process or OS user logs in as root (MySQL protocol and HTTP API) without a password** — `[code]` · **Size:** `M` · **Deps:** `none`
  - **Fatto (2026-12-01):** una cartella dei dati nuova riceve al primo avvio (server e GUI) una password di root di
    80 bit in `DATA_DIR/root-password` (0600 / ACL del proprietario su Windows, mai sovrascritta), stampata all'avvio
    e copiabile dal pannello Server. Lo stesso utente del sistema entra senza password: socket Unix (`SO_PEERCRED`,
    `getpeereid`) e su Linux anche TCP locale (proprietario della connessione in `/proc/net/tcp`), così `root` / `''`
    resta valido per chi lavora sulla sua macchina. Un altro utente: password (native e caching_sha2, anche sul
    socket), e per l'API `Authorization: Bearer <password>`; dove l'utente non si riconosce (Windows) l'API resta
    com'era e il protocollo MySQL vuole la password. Cartelle di prima senza il file e `--open`: modalità aperta.
    18 verifiche in `tests/test_server.c` (l'altro utente simulato con `SEGVAULT_TEST_OWNER_UID`), TSan pulito.
  - **Resta:** su Windows il riconoscimento dell'utente per TCP (`GetExtendedTcpTable` + token del processo);
    password nelle configurazioni di Quick App (P4.9).
  - **Where:** `src/server/server.c:3692` (`open_mode`: no token and no `--users` → "qualunque nome entra come root", comment above); `src/widgets/server_view.c` (`token_required`: only LAN / CORS / explicit option turn the token on).
  - **Why:** on shared machines (school labs, terminal servers, multi-user Linux) every OS user can read and change every database and call the API; competitors are similar — Laragon's default root password is empty (laragon.org docs), XAMPP points users to a security console (apachefriends.org/faq_windows.html) — so a secure default is a differentiator, not just parity.
  - **Do:** generate a strong root password at first start (0600 file in the data folder, shown and copyable in the GUI, injected into Quick App configs, P4.9); keep open mode as an explicit choice; on Linux accept the owning OS user without a password over the Unix socket via peer credentials (`SO_PEERCRED`); per-OS-user default data folder.
  - **Done when:** a fresh data folder refuses anonymous root logins from another OS user; peer authentication covered in `tests/test_server.c`.

- [x] **P4.22 `[UX]` Port conflicts are diagnosed but not resolved** — `[code]` · **Size:** `S` · **Deps:** `none`
  - **Where:** busy-port diagnosis (`README.md:156`: "Porta occupata: chi la usa"); `--port 0` = any free port (`src/server/main.c:130`); no automatic fallback in the GUI (`src/widgets/server_view.c`).
  - **Why:** port 80 / 443 / 3306 / 8080 taken by IIS, Skype, another MySQL service or Docker is the classic first-run failure of local stacks [not-verified as the #1 cause].
  - **Do:** on bind failure offer "use the next free port" (8485…, 3307…, 1026…), persist it, update dashboard and site URLs and the generated app configs; if the holder is an older SegVault, offer to stop it.
  - **Done when:** a test holds 8484 and 3306; the GUI flow picks 8485 / 3307, persists them, and sites answer.
  - **2026-12-04:** `sv_busy_port` (la porta di un errore di avvio) e `sv_next_free_port` (la prima su cui si può
    ascoltare dopo quella) in `src/server/server.c`; nel pannello, sotto l'errore, *Use port N instead*: cambia
    l'impostazione giusta (web, MySQL, posta, HTTPS), la salva, riaccende il servizio se era quello appena acceso e
    riavvia (`port_fix_prepare` in `src/widgets/server_view.c`). Test in `tests/test_web.c` (porte occupate prese a caso,
    non 8484 / 3306 che sul computer di sviluppo o in CI possono essere già usate). **Non visto sullo schermo** (niente
    Xvfb qui). 2026-12-11: indirizzi delle app generate fatti: all'avvio, se la porta MySQL è cambiata
    dall'ultima volta (`apps_mysql_port=` in server.ini), `sites_update_mysql_port` riscrive `DB_PORT` dei `.env` con
    `DB_HOST` locale e `'127.0.0.1:PORTA'` dei `wp-config.php` (test in `tests/test_sites.c`). 2026-12-11: se la porta
    la tiene un altro SegVault (`sv_busy_segvault_pid` legge il pid dall'errore), il pannello offre *Stop the other
    SegVault*: `sv_stop_segvault` controlla che il processo sia davvero SegVault (`/proc/PID/comm` su Linux, nome
    dell'eseguibile su Windows), lo chiude in modo ordinato (SIGTERM su Linux, WM_CLOSE alle sue finestre su Windows),
    aspetta fino a 10 s e riavvia il servizio sulla stessa porta. Test in `tests/test_web.c`: un processo che non è
    SegVault viene lasciato stare, un finto `segvault-dummy` viene chiuso con SIGTERM. **Non visto sullo schermo**;
    il ramo Windows è solo compilato.

- [x] **P4.23 `[SECURITY]` Zero telemetry is true but not verifiable: no test or published statement proves it** — `[code]` · **Size:** `S` · **Deps:** `P4.19` (the update check must stay opt-in)
  - **Where:** `src/` contains no outbound URL except XML namespace URIs (`src/widgets/export_bin.c:143-149`, `src/server/service.c:181`); the only outbound connections are user-configured proxy targets (`src/server/proxy.c`) and `get-php.cmd` (`packaging/windows/get-php.cmd:12`); no privacy statement in `README.md`.
  - **Why:** "no telemetry" is a selling point for schools and companies (GDPR, data-protection officers) only if it can be checked; competitors publish no such guarantee on the pages read [competitor: not documented].
  - **Do:** a CI job that runs `segvault-server` and the GUI (Xvfb) through the test suites under `strace -f -e trace=connect,sendto` (Linux) and fails on any non-loopback address that the test did not configure; a short privacy statement (what is never sent; what the opt-in update check of P4.19 sends: nothing but the GET); `--offline` switch that disables every outbound feature at once.
  - **Done when:** the CI job is green and the README states the guarantee with a link to the job.
  - **Partly fixed (2026-11-28):** no `strace` needed: `tests/netguard.c` is an `LD_PRELOAD` shim that refuses and logs every `connect` / `sendto` / `sendmsg` to a non-loopback, non-Unix address (child processes such as php-cgi inherit it); `make test-offline` (`tests/check_offline.sh`) runs test_server, test_web, test_mail, test_tls, test_h2, test_php, test_sessions and test_mysql under it and fails on any entry; green locally, checked to catch a connect to 192.0.2.1; added to `.github/workflows/ci.yml`. README "Nessuna telemetria" states the guarantee. **Still open:** the GUI under Xvfb in the same job, `--offline` (nothing to switch off yet: the only outbound features are user-configured proxy / FastCGI targets and `get-php.cmd`).
  - **Fixed (2026-12-11):** the GUI runs in the same job (`xvfb-run` in CI, the current display locally): server, editor (a query) and start screens through `SEGVAULT_UI_SCRIPT`, under the shim; the job fails if the script does not finish. The shim now lets a UDP `connect` to a remote address through (it sends nothing: `sv_local_ip` uses it to learn the LAN address) but marks the socket and refuses and logs any `send` / `write` / `writev` / `sendto` / `sendmsg` from it. `--offline` is left for P4.19: it is the first outbound feature SegVault would start on its own.

---

- [x] **P4.24 `[PHP]` Il pool di PHP si sceglie solo per versione: niente estensioni o ini diversi per sito, niente manifest del progetto** — `[code]` · **Size:** `M` · **Deps:** `P4.7`
  - **Dove:** `src/server/server.c` (`php_acquire`: un pool per versione, `php_ini_build` uguale per tutti).
  - **Perché:** un progetto vuole Xdebug, un altro `memory_limit = 1G`, un terzo l'estensione redis; oggi si cambia il
    php.ini globale e cambia per tutti. FlyEnv ed EnvKit lo fanno per progetto. Piano in `docs/rfc-servizi-e-php.md`
    (sezione 2.2).
  - **Fare:** chiave del pool = (versione, insieme di estensioni, impostazioni ini); un pool per chiave, avviato alla
    prima richiesta e fermato dopo N minuti senza richieste; manifest facoltativo `segvault.json` nella cartella del
    progetto (o `extra.segvault` di `composer.json`): `php`, `extensions`, `ini`, `procs` (per P4.10); `php.ini` per
    versione generato in `DATA/php/<versione>/`.
  - **Fatto quando:** `tests/test_php.c`: due siti sulla stessa versione con ini diversi ricevono `-d` diversi (il finto
    php-cgi li riporta); un pool fermo si chiude dopo il tempo e riparte alla richiesta seguente.
  - **Fatto il 2026-12-04:** `php_manifest` (lettura e validazione di `segvault.json`, anche sopra `public/`; chiavi e
    nomi `[A-Za-z0-9_.]`, valori senza a capo, `opcache` / `xdebug` come `zend_extension`), `php_cfg_swap` (un pool per
    chiave = php-cgi + righe -d ordinate, al più 16, avviato alla prima richiesta), `php_cfg_reap` nel ciclo del server
    (fermo dopo `php_idle_ms`, 10 minuti). Versione: `--site-php` > `segvault.json` > `.php-version`. Test in
    `tests/test_php.c` (167). **Restano:** `extra.segvault` di `composer.json`, `procs` (con P4.10), `php.ini` per
    versione in `DATA/php/<versione>/`, Xdebug sui pool dei progetti (oggi solo sui pool di versione).

- [x] **P4.25 `[COMPAT]` A mysqldump of any partitioned table does not import: `PARTITION BY` is refused even inside `/*!50100 … */`** — `[reproduced]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `src/query/parse_ddl.c:602` (`if (!strcasecmp(opt, "PARTITION")) { parse_fail(ps, "PARTITION BY is not supported", o); return; }`), table-option loop around it (`:610` already accepts and ignores `ENGINE`, `ROW_FORMAT`, `STATS_*`, `KEY_BLOCK_SIZE`).
  - **Why:** engine probe 2026-12-12 (`/tmp/sv_audit_probe/sql2/t3.sql`, scratch data dir): `CREATE TABLE pp (id INT PRIMARY KEY) /*!50100 PARTITION BY HASH (id) PARTITIONS 4 */` → `PARTITION BY is not supported near 'PARTITION'`; same for a plain `PARTITION BY RANGE (YEAR(d)) (PARTITION p0 VALUES LESS THAN (2025), PARTITION p1 VALUES LESS THAN MAXVALUE)`. mysqldump writes exactly that version comment for every partitioned table, so one partitioned log/audit table aborts the whole import (or is silently skipped with `--force`), while XAMPP's MariaDB and UniServerZ's MySQL load it unchanged. The import is the first thing a user moving off XAMPP does (P4.6).
  - **Do:** parse the full partition clause (`BY HASH|KEY|RANGE|LIST [COLUMNS] (…) [PARTITIONS n] [SUBPARTITION …] [(PARTITION name VALUES … [ENGINE=x] [COMMENT 'x'], …)]`) with balanced-parenthesis skipping, keep its text in the table's catalog entry so `SHOW CREATE TABLE` returns it inside `/*!50100 … */`, store rows in one heap, and raise warning 1287-style "partitioning ignored: table stored unpartitioned" (visible in `SHOW WARNINGS`). `ALTER TABLE … ADD|DROP|TRUNCATE|EXCHANGE PARTITION` keeps failing with a clear message. Rejected: real partition pruning (XL, no demand from the target users, and RANGE pruning gains little over an index on the partition key); rejecting only the plain form while accepting the comment (two code paths, dumps from Workbench write the plain form).
  - **Done when:** `tests/test_import.c` (or `test_mysql.c`) imports a mysqldump 8.x fixture with HASH, RANGE and LIST partitioned tables without error; `SHOW CREATE TABLE` round-trips the clause; `SHOW WARNINGS` shows the warning; `ALTER TABLE … DROP PARTITION p0` fails with a message naming the limit.
  - **Done 2026-12-18:** the table-option loop skips the whole clause with balanced parentheses (`/*!50100 … */` or plain, HASH/KEY/RANGE/LIST [COLUMNS], SUBPARTITION, partition list) and `CREATE TABLE` raises warning 1478 "Partitioning is ignored: table 'x' is stored unpartitioned"; `ALTER TABLE … DROP PARTITION` stays an error. Not done, on purpose: the `SHOW CREATE TABLE` round-trip — it would need a catalog format change and would show a partitioning the engine does not apply; `SHOW CREATE TABLE` stays truthful. Tests in `tests/test_mysql.c`.

- [x] **P4.26 `[COMPAT]` Index and table DDL used by migrations is refused: functional / multi-valued indexes, `RENAME INDEX`, `ALTER INDEX … [IN]VISIBLE`, several `ALTER TABLE` options without commas** — `[reproduced]` · **Size:** `L` · **Deps:** `none`
  - **Where:** key parts are bare identifiers only in `src/query/parse_ddl.c:56-63` (`parse_name_list`, inline `KEY`) and `src/query/parser.c:1928-1935` (`CREATE INDEX`); `ALTER TABLE … RENAME` handles only `COLUMN` at `parse_ddl.c:1195-1199` (`RENAME INDEX` falls through to "Expected TO"); `ALTER … ALTER INDEX` reaches the column branch (`parse_ddl.c:1316`); table options `parse_alter_table_option` `parse_ddl.c:1094-1112` consume one option per action, so a second option without a comma is "Unexpected token".
  - **Why:** engine probe 2026-12-12 (`t.sql`, `t2.sql`, `t3.sql`): `KEY k ((CAST(j->>'$.a' AS UNSIGNED)))`, `KEY k ((a + 1))`, `KEY k ((CAST(j->'$.tags' AS CHAR(10) ARRAY)))`, `CREATE INDEX fx ON t2 ((aa + 1))` → "Expected a column name"; `ALTER TABLE t2 RENAME INDEX ix TO iy` → "Expected TO near 'INDEX'"; `ALTER TABLE t2 ALTER INDEX iy INVISIBLE` → "Expected the column name"; `ALTER TABLE t2 ADD INDEX ix_inv (a) INVISIBLE` → "Unexpected token: INVISIBLE"; `ALTER TABLE t2 ENGINE=InnoDB ROW_FORMAT=DYNAMIC` → "Unexpected token: ROW_FORMAT" and `ALTER TABLE t2 ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci` → "Unexpected token: DEFAULT" (each single option passes, so does `CREATE TABLE … ENGINE=InnoDB ROW_FORMAT=DYNAMIC DEFAULT CHARSET=utf8mb4`). Laravel's `renameIndex()` emits `ALTER TABLE … RENAME INDEX` on MySQL ≥ 5.7 and JSON-column apps index generated expressions `[not-verified: framework sources not read in this audit]`; XAMPP's MariaDB 10.11 supports `RENAME INDEX` and `IGNORED` indexes but not functional key parts, MySQL 8 (UniServerZ) supports all of them.
  - **Do:** (1) `ALTER TABLE` table options: loop `parse_alter_table_option` while the next token is another option name, before requiring `,`; (2) `RENAME INDEX|KEY a TO b` as a catalog rename (no rebuild); (3) `ALTER INDEX x VISIBLE|INVISIBLE` and the `INVISIBLE` attribute stored in the index definition and honoured by the planner (skip invisible indexes unless `use_invisible_indexes=on`); (4) functional key parts as hidden virtual generated columns (`!hidden!k!0`) indexed like any column — the generated-column machinery already exists (`ALTER TABLE … ADD COLUMN g INT GENERATED ALWAYS AS (a * 2) STORED` passes). Multi-valued (`ARRAY`) indexes: refuse with a precise message in this item, separate item if asked. Rejected: indexing the expression text directly in the B-tree layer (duplicates generated-column evaluation and breaks `SHOW CREATE TABLE`).
  - **Done when:** new cases in `tests/test_alter.c` (or the existing DDL test file): each statement above succeeds, `EXPLAIN SELECT … WHERE a + 1 = 5` uses `fx`, an invisible index is not used, `SHOW CREATE TABLE` round-trips all of them; `make test` green.
  - **Partly done 2026-12-18 (1)–(3):** `parse_alter_op` reads table options one after another without commas; `RENAME INDEX|KEY a TO b` and `ALTER INDEX x VISIBLE|INVISIBLE` are catalog changes (`alter_index` in `alter.c`), followed by `mi_invalidate_table`. `INVISIBLE` / `VISIBLE` / `COMMENT` / `KEY_BLOCK_SIZE` / `USING` are read after the key columns of inline `KEY`, `ADD INDEX` and `CREATE INDEX` (`parse_index_opts`). The flag is saved in bit 0x80 of the fulltext byte (catalog v10). `col_is_indexed` and `sp_col` skip invisible indexes, so `EXPLAIN` goes back to a table scan. `SHOW CREATE TABLE` prints `/*!80000 INVISIBLE */`, and `information_schema.STATISTICS.IS_VISIBLE` is `NO`. Limits: PRIMARY and UNIQUE indexes cannot be made invisible (a UNIQUE constraint is enforced through its index), and there is no `optimizer_switch` `use_invisible_indexes`. There are 23 new cases in `tests/test_mysql.c`, including a restart.
  - **Done 2026-12-18 (4):** a key part `(expr)` in inline `KEY`, `CREATE INDEX` and `ALTER TABLE … ADD INDEX` is stored as `\x02` + the expression text (`parse_key_list`). `func_index_columns` (`src/query/funcindex.c`) adds one hidden generated column `!hidden!<index>!<n>` per part (flag `COLF_HIDDEN`, expression in the column comment) and the index is built on it; `DROP INDEX` drops the hidden columns. Hidden columns are left out of `SELECT *`, `NATURAL JOIN`, `RETURNING *`, positional `INSERT`, `LOAD DATA`, `DESCRIBE`, `information_schema.COLUMNS` and `SHOW CREATE TABLE`, which prints `KEY k ((expr))`. `func_index_rewrite` replaces a WHERE subexpression equal to an indexed expression with the hidden column, so `EXPLAIN SELECT … WHERE a + 1 = 5` is an index lookup. Unnamed functional keys are called `functional_index`. Multi-valued (`ARRAY`) parts and functional parts in UNIQUE indexes are refused. Limits: the rewrite covers WHERE only (not ORDER BY, GROUP BY or ON) and at most 16 expressions; the column type is inferred by static rules; `EXPLAIN` and `STATISTICS` show the hidden column name; functional indexes cannot be created inside a transaction (same rule as ADD COLUMN). There are 21 new cases in `tests/test_mysql.c`, including a restart.

- [x] **P4.27 `[COMPAT]` Parenthesised query expressions are refused: `(SELECT …)` alone and `(SELECT …) UNION (SELECT …)`** — `[reproduced]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `src/query/parser.c:1317` (explicit refusal after UNION / INTERSECT / EXCEPT: "Write the SELECT of a UNION / INTERSECT / EXCEPT without parentheses"); a statement that starts with `(` is rejected by the top-level dispatcher with the generic "Unexpected token: (" (`parser.c:2511`).
  - **Why:** engine probe 2026-12-12 (`t2.sql`): `(SELECT 1)` → "Unexpected token: ("; `(SELECT a FROM t2 ORDER BY a LIMIT 1) UNION (SELECT a FROM t2 ORDER BY a DESC LIMIT 1)` → same. This is the only standard way to give each UNION arm its own `ORDER BY … LIMIT`, it is what MySQL Workbench and phpMyAdmin's "SQL" tab users paste, and query builders that wrap union arms in parentheses (Laravel's `MySqlGrammar::wrapUnion` `[not-verified: framework source not read]`) fail on every `->union()` call. MySQL 8 / MariaDB 10.11 (UniServerZ / XAMPP) accept all forms.
  - **Do:** make the query-expression grammar recursive: `query_primary := SELECT … | TABLE t | VALUES … | '(' query_expr ')'`, with an optional `ORDER BY / LIMIT` that applies to the parenthesised arm and another for the whole set operation; the existing set-operation executor already takes one plan per arm, so the change is in the parser plus passing the per-arm sort/limit into each arm's plan. Rejected: stripping the parentheses textually (wrong result as soon as an arm has its own `LIMIT`).
  - **Done when:** new cases in the parser/set-operation test file: `(SELECT 1)`, `((SELECT 1))`, `(SELECT … LIMIT 1) UNION ALL (SELECT … LIMIT 1) ORDER BY 1 LIMIT 1`, `SELECT … UNION (SELECT …)`, a parenthesised arm inside `INSERT … SELECT` and inside a derived table return the MySQL results; `make test` green.
  - **Done 2026-12-18:** `parse_query_primary` (`parser.c`) reads `core | '(' query ')'` for the head and every arm. Parentheses around a plain SELECT are dropped. A parenthesised query that has its own `ORDER BY`, `LIMIT`, `WITH` or set operation becomes `SELECT * FROM (query) subquery`, so its sort and limit stay its own and the executor is unchanged. The statement start, `INSERT … [(]SELECT`, `CREATE TABLE … AS`, `CREATE VIEW`, `EXPLAIN` and derived tables skip leading `(` with `query_starts_p`; expression subqueries keep the old check, so `((SELECT 1) + 1)` is still an expression. There are 13 new cases in `tests/test_sql.c`.

- [x] **P4.28 `[COMPAT]` Stored procedures cannot run transaction control, `PREPARE`/`EXECUTE` or `GET DIAGNOSTICS`** — `[reproduced]` · **Size:** `L` · **Deps:** `none`
  - **Where:** `src/query/parse_routine.c:425-437` (routine body dispatcher: only INSERT / UPDATE / DELETE / REPLACE / query / CALL / temporary DDL / TRUNCATE plus the control-flow statements parsed earlier; everything else fails at `:436`).
  - **Why:** engine probe 2026-12-12 (`t2.sql`): procedures containing `START TRANSACTION; … COMMIT;`, `DECLARE EXIT HANDLER FOR SQLEXCEPTION BEGIN ROLLBACK; RESIGNAL; END`, `PREPARE s FROM @q; EXECUTE s; DEALLOCATE PREPARE s;` or `GET DIAGNOSTICS CONDITION 1 @m = MESSAGE_TEXT` all fail at `CREATE PROCEDURE`. The "exit handler that rolls back and re-signals" is the textbook pattern for any money-moving procedure, and dynamic SQL via `PREPARE` is how procedures build pivot / dynamic-column queries; a dump containing one such routine aborts the import. `RESIGNAL` alone works (probe passed), so only the statements above are missing. MySQL 8 / MariaDB support all of them.
  - **Do:** (1) allow `START TRANSACTION | BEGIN WORK | COMMIT | ROLLBACK | SAVEPOINT | RELEASE SAVEPOINT` in routine bodies and route them through the session's existing transaction calls (refuse them only inside stored functions and triggers, with MySQL error 1422 text); (2) `PREPARE / EXECUTE [USING @v…] / DEALLOCATE` by reusing the session prepared-statement table the SQL-level `PREPARE` already uses; (3) `GET [CURRENT|STACKED] DIAGNOSTICS` reading the diagnostics area the handler machinery already fills for `RESIGNAL`. Rejected: compiling dynamic SQL ahead of time (impossible by definition).
  - **Done when:** `tests/test_routines.c` (or the existing procedure test) gains: an exit handler that rolls back a half-done transfer and re-signals, leaving balances unchanged; a procedure that builds and executes a query from a string; `GET DIAGNOSTICS` returning the message and `MYSQL_ERRNO`; `COMMIT` inside a stored function is refused; `make test` green.
  - **Done 2026-12-18:** routine bodies accept `START TRANSACTION`, `COMMIT`, `ROLLBACK [TO SAVEPOINT]`, `SAVEPOINT`, `RELEASE SAVEPOINT` (`BEGIN WORK` is refused with a hint: inside a routine `BEGIN` opens a block); they run through the session transaction (`routine_tx`, `db_mvcc.c`), and the CALL wrapper (`exec_atomic`) steps aside when the routine manages its own transaction. In a function or trigger they fail with MySQL error 1422. `PREPARE / EXECUTE [USING] / DEALLOCATE` reuse the session prepared-statement table (`routine_dyn`, `db_api.c`); only SELECT / INSERT / UPDATE / DELETE / CALL are allowed as dynamic text. `GET [CURRENT|STACKED] DIAGNOSTICS` reads `NUMBER`, `ROW_COUNT`, `CONDITION 1 MESSAGE_TEXT / MYSQL_ERRNO / RETURNED_SQLSTATE`; the errno map moved from `mysql_server.c` to `sv_errcode` (`routine.c`) so wire and routine agree. 12 cases in `tests/test_mysql.c`. Limits, for the new TODO: `COMMIT` in a function is refused at run time, not at `CREATE`; dynamic text up to 4096 bytes and no dynamic DDL; one diagnostics condition; `ROW_COUNT` counts the whole routine; `SIGNAL` reports 1105/HY000 instead of 1644 and its SQLSTATE.

- [x] **P4.29 `[SECURITY]` Account management stops at user + table privileges: no roles, `RENAME USER`, column / routine grants, account locking or limits** — `[reproduced]` · **Size:** `L` · **Deps:** `none`
  - **Where:** `src/bridge/auth.c:745-749` and `:865-867` (privilege words: ALL / SELECT / INSERT / UPDATE / DELETE / CREATE / DROP / ALTER only), `:834` / `:845` (`ALTER USER` requires `IDENTIFIED BY`), `:849` ("Unexpected text after the password"), `src/query/parser.c:2586` (`RENAME` handled only as `RENAME TABLE`).
  - **Why:** engine probe 2026-12-12 (`t.sql`, `t2.sql`, `t3.sql`): `CREATE ROLE app_ro`, `RENAME USER u1 TO u2`, `GRANT SELECT (a) ON db.t TO u`, `GRANT EXECUTE ON PROCEDURE db.p TO u`, `REVOKE ALL PRIVILEGES, GRANT OPTION FROM u`, `ALTER USER u ACCOUNT LOCK`, `ALTER USER u PASSWORD EXPIRE`, `CREATE USER u … REQUIRE SSL`, `… WITH MAX_QUERIES_PER_HOUR 10` all fail (`SET DEFAULT ROLE ALL TO u` is accepted and does nothing). Consequences: a least-privilege app user cannot be limited to `EXECUTE` on its procedures or to some columns; a leaked account cannot be locked without dropping it; `REQUIRE SSL` from a dump of `mysql.user`-style grants aborts the import; phpMyAdmin's "User accounts" tab issues several of these forms. MariaDB 10.11 (XAMPP) and MySQL 8 (UniServerZ) support all of them. The wire path was not exercised `[not-verified]`, but the parser is shared.
  - **Do:** extend the grant model in `auth.c` with (1) privilege words `EXECUTE, ALTER ROUTINE, CREATE ROUTINE, CREATE VIEW, SHOW VIEW, TRIGGER, INDEX, REFERENCES, EVENT, LOCK TABLES, CREATE TEMPORARY TABLES, GRANT OPTION` and object kinds `PROCEDURE|FUNCTION`; (2) column lists per table grant, checked in the planner's column resolution; (3) account attributes `locked`, `password_expired`, `require_tls`, `max_user_connections`, `max_queries_per_hour` stored in the accounts file and enforced at login / per query (TLS check uses the connection's TLS flag already used by the server); (4) `RENAME USER`; (5) roles as accounts with a `role` flag plus a grantee→role edge list, activated by `SET ROLE` / `DEFAULT ROLE`. Rejected: accepting and ignoring the clauses (silently weaker security than the user asked for — worse than refusing).
  - **Done when:** `tests/test_auth.c` (or `test_grants`) covers each statement above with an allow and a deny case: column grant denies the other column, locked account login fails with MySQL error 3118, `REQUIRE SSL` refuses a plaintext login, `MAX_USER_CONNECTIONS 1` refuses the second session, role grants apply after `SET ROLE`; `make test` green; no regression in `test_sessions`.
  - **Parte 1 fatta 2026-12-18:** `ALTER USER … ACCOUNT LOCK|UNLOCK`, `PASSWORD EXPIRE [DEFAULT|NEVER]`, `REQUIRE NONE|SSL` (anche in `CREATE USER`), `ALTER USER USER()`/`CURRENT_USER()`, `SET PASSWORD [FOR u] = '…'`. Flag salvati come ultimo campo di `users.dat` (le righe vecchie si leggono ancora). Account bloccato: login rifiutato con 1045, come una password sbagliata (scelta voluta: non dice se l'account esiste; MySQL dà 3118). Password scaduta: tutto dà 1820 tranne `SET` e il cambio della propria password. `REQUIRE SSL`: rifiutato il login MySQL senza TLS (anche su socket Unix) e il login HTTP Basic senza HTTPS (403). Rifiutati, non ignorati: `REQUIRE X509|ISSUER|SUBJECT|CIPHER`, `PASSWORD EXPIRE INTERVAL`, `WITH MAX_…`. Test in `tests/test_auth.c` (180/180) e `tests/test_server.c` (370/370). `RENAME USER a TO b [, c TO d]` tutto o niente (fatto lo stesso giorno). **Parte 3 fatta 2026-12-18:** le 18 parole di privilegio di MySQL (`EXECUTE`, `CREATE ROUTINE`, `ALTER ROUTINE`, `CREATE VIEW`, `SHOW VIEW`, `TRIGGER`, `INDEX`, `REFERENCES`, `EVENT`, `LOCK TABLES`, `CREATE TEMPORARY TABLES`, più `GRANT OPTION` nella lista), controllate in `auth_check`; `users.dat` scrive righe `privs` e le righe `grantx`/`grant` vecchie si espandono (`auth_expand_legacy`) così chi aveva CREATE può ancora creare procedure e viste; la GUI resta a 7 colonne, ognuna un gruppo; `USER_PRIVILEGES`/`SCHEMA_PRIVILEGES` mostrano 18 righe. Il corpo di un evento chiede EVENT, non EXECUTE. Test in `tests/test_auth.c` (209/209). **Fatto 2026-12-18:** `GRANT|REVOKE EXECUTE, ALTER ROUTINE ON PROCEDURE|FUNCTION db.nome` (anche `SELECT f()` chiede EXECUTE sulla funzione; le grant su routine stanno in `users.dat` con un byte di tag davanti al nome, la GUI e `TABLE_PRIVILEGES` non le mostrano). Non fatto: grant automatica a chi crea la routine (`automatic_sp_privileges`), pulizia delle grant con `DROP PROCEDURE`, `ON PROCEDURE db.*`. **Fatto 2026-12-18:** limiti di risorse `WITH MAX_QUERIES_PER_HOUR|MAX_UPDATES_PER_HOUR|MAX_CONNECTIONS_PER_HOUR|MAX_USER_CONNECTIONS n` in `CREATE`/`ALTER USER` (solo l'amministratore li cambia; errori 1226 e 1203; limiti salvati in `users.dat`, contatori solo in memoria e azzerati quando si cambia un limite). Non fatto: limiti di connessione sul login HTTP, `FLUSH USER_RESOURCES`, limiti in `SHOW GRANTS`. Test in `tests/test_auth.c` (234/234). **Fatto 2026-12-18:** grant per colonna `GRANT SELECT|INSERT|UPDATE|REFERENCES (a, b) ON db.t` (righe `colpriv` in `users.dat`; `SELECT` controllato a piano pronto sulle colonne usate, sottoquery comprese, quindi `SELECT *` e `WHERE b` sono negati; `INSERT` sulle colonne elencate, tutte se non c'è lista; `UPDATE` e `ON DUPLICATE KEY UPDATE` sulle colonne in `SET`; `REVOKE` su tabella toglie anche le colonne; `SHOW GRANTS` le mostra). Non fatto: SELECT sulle colonne del `WHERE` di un `UPDATE`, UPDATE/DELETE su più tabelle e `LOAD DATA` solo a livello di tabella, `REFERENCES` per colonna non applicato, codice d'errore 1143, `COLUMN_PRIVILEGES` in information_schema, salvataggio non atomico se la parte su tabella fallisce dopo quella su colonne. Test in `tests/test_auth.c` (246/246). **Fatto 2026-12-18:** ruoli (`CREATE`/`DROP ROLE`, `GRANT r TO u`, `REVOKE r FROM u`; un ruolo è un utente con il flag 8 in `users.dat`, che i binari vecchi leggono come account bloccato, più righe `role utente ruolo` che i binari vecchi saltano; privilegi uniti ricorsivamente fino a 4 livelli, cicli rifiutati; sempre tutti attivi, `SET ROLE ALL|DEFAULT` e `SET DEFAULT ROLE ALL TO u` accettati senza effetto). Non fatto: `WITH ADMIN OPTION`, `CURRENT_ROLE()`, `mandatory_roles`, `mysql.role_edges`, ruoli nella GUI. Test in `tests/test_auth.c` (267/267). Corretto 2026-12-18: `CREATE`/`DROP PROCEDURE|FUNCTION db.p` e `CALL db.p` girano in `db` (prima `db.` era scartato e `DROP PROCEDURE hr.p` da `shop` cancellava `shop.p`).

- [x] **P4.30 `[COMPAT]` About thirty common MySQL built-in functions are unknown** — `[reproduced]` · **Size:** `M` · **Deps:** `none`
  - **Where:** `src/query/executor.c:1010` ("Unknown function"), function table in the executor / eval sources.
  - **Why:** engine probes 2026-12-12 (`t.sql`, `t2.sql`, `t3.sql`) — unknown: `AES_ENCRYPT`, `AES_DECRYPT`, `COMPRESS`, `UNCOMPRESS`, `RANDOM_BYTES`, `UUID_TO_BIN`, `BIN_TO_UUID`, `IS_UUID`, `INET6_ATON`, `INET6_NTOA`, `IS_IPV4`, `IS_IPV6`, `JSON_SCHEMA_VALID`, `JSON_OVERLAPS`, `JSON_VALUE`, `WEIGHT_STRING`, `BENCHMARK`, `PASSWORD`, `FORMAT_BYTES`, `FORMAT_PICO_TIME`, `NAME_CONST`, `BIT_COUNT`, `PERIOD_DIFF`, `GET_FORMAT`, `VALIDATE_PASSWORD_STRENGTH`, `LOAD_FILE`, `UPDATEXML`, `EXTRACTVALUE`, `COERCIBILITY`, and MariaDB's bare `NEXTVAL(seq)` (`NEXT VALUE FOR seq` and `NEXTVAL('seq')` work). `UUID_TO_BIN/BIN_TO_UUID` are what Laravel/Symfony apps with `BINARY(16)` UUID keys call; `INET6_ATON` is used by every IP-logging table; `JSON_VALUE`/`JSON_OVERLAPS` are MySQL 8.0.21+/8.0.17+ JSON idioms; `NAME_CONST` appears in binlog-derived dumps. Many common ones already work (SHA2, CRC32, TO_BASE64, JSON_ARRAYAGG, GET_LOCK, SOUNDEX, `ST_Distance_Sphere`, JSON_TABLE), so this is a long tail, not a hole.
  - **Do:** add the pure functions as table entries next to their siblings (nothing is linked: OpenSSL is only `dlopen`ed for TLS, `src/server/tls*.c:57`, so `AES_ENCRYPT/AES_DECRYPT` need a small in-tree AES-128-ECB + PKCS7 (~200 lines, test vectors from FIPS-197) rather than a hard libcrypto dependency; `COMPRESS` = 4-byte length + zlib stream, reusing the in-tree deflate behind `gzip_compress` `src/app/png_write.h:25`, `UNCOMPRESS` the in-tree inflate in `src/app/gunzip.c`); `LOAD_FILE` gated by a `secure_file_priv` directory that defaults to empty (= disabled); `BENCHMARK` capped by `max_execution_time`; `PASSWORD()` returns the `*`+SHA1(SHA1) form with a deprecation warning. `NEXTVAL(seq)` with an identifier argument resolves the sequence by name. Skip `UPDATEXML`/`EXTRACTVALUE` (XML, rare) unless asked. Rejected: a generic "unknown function returns NULL" fallback (silent wrong results).
  - **Done when:** a table-driven test (`tests/test_functions.c` or the existing builtin test) checks each added function against the MySQL 8.0 documented result for 2-3 inputs, including NULL; `AES_DECRYPT(AES_ENCRYPT(x,k),k) = x`; `LOAD_FILE` returns NULL when `secure_file_priv` is unset; `make test` green.
  - **Fatto 2026-12-18:** 24 funzioni in `src/query/eval_mysql.c` (blocco P4.30): `UUID_TO_BIN`/`BIN_TO_UUID` (con swap), `IS_UUID`, `INET6_ATON`/`INET6_NTOA`, `IS_IPV4`/`IS_IPV6`, `AES_ENCRYPT`/`AES_DECRYPT` (AES-128-ECB + PKCS7 in-tree, vettore FIPS-197), `BIT_COUNT`, `PERIOD_ADD`/`PERIOD_DIFF`, `FORMAT_BYTES`, `FORMAT_PICO_TIME`, `GET_FORMAT`, `NAME_CONST`, `COERCIBILITY`, `VALIDATE_PASSWORD_STRENGTH`, `PASSWORD`, `LOAD_FILE` (sempre NULL: `secure_file_priv` vuoto), `JSON_VALUE`, `JSON_OVERLAPS`, `RANDOM_BYTES`, `BENCHMARK` (interrompibile con KILL). Test in `tests/test_mysql.c` (445/445, anche ASan). Restano, rimandati al nuovo TODO: `COMPRESS`/`UNCOMPRESS` (deflate/inflate sono in `src/app`, fuori dal motore), `WEIGHT_STRING`, `JSON_SCHEMA_VALID`, `UPDATEXML`/`EXTRACTVALUE`, `NEXTVAL(seq)` senza virgolette (forma MariaDB).

- [x] **P4.31 `[COMPAT]` Long tail of MySQL statements and operators refused on the engine path** — `[reproduced]` · **Size:** `L` · **Deps:** `P4.27`
  - **Where:** `src/query/parser.c:1061` (`STRAIGHT_JOIN` only as a SELECT modifier), `:1502` ("Expected '(' before the values" for `VALUES ROW(…)`), `:1671` ("Expected SET" — `ANALYZE TABLE … UPDATE HISTOGRAM`), `:2371` (SHOW kinds list), `:2511` (generic "Unexpected token"); `src/query/parse_expr.c:1112` (row values only with `=`, `<>`, `IN`).
  - **Why:** engine probes 2026-12-12 (`t.sql`, `t2.sql`) — refused: `SELECT … FROM a STRAIGHT_JOIN b ON …`, `VALUES ROW(1,2), ROW(3,4)`, `INSERT … VALUES ROW(1,2)`, `(a,b) = (SELECT …)`, `ROW(a,b) < ROW(1,2)`, `x MEMBER OF (j)`, `a SOUNDS LIKE b`, `DO expr`, `COMMIT AND CHAIN`, `CHECKSUM TABLE t`, `HANDLER t OPEN/READ/CLOSE`, `XA START/END/PREPARE/COMMIT`, `PURGE BINARY LOGS TO …`, `RESET MASTER`, `SHOW ENGINE INNODB STATUS`, `SHOW OPEN TABLES`, `SHOW PROFILES`, `ANALYZE TABLE t UPDATE HISTOGRAM ON a`, `TABLESAMPLE`. Impact per statement is small, but monitoring tools (`SHOW ENGINE INNODB STATUS`, `SHOW OPEN TABLES` — phpMyAdmin "Status" and Adminer `[not-verified: tools not run]`), backup scripts (`PURGE BINARY LOGS`, `RESET MASTER` now that P4.4 ships a binlog), `CHECKSUM TABLE` (pt-table-checksum style verification) and Doctrine's `DO` keep-alive `[not-verified]` hit them. Only the engine path (HTTP API / GUI / `--import`) was probed; the wire layer does not special-case any of them (`rg` on `src/server/mysql_*.c`), so the same refusals are expected there `[not-verified]`.
  - **Do:** in one pass, by cost: (1) trivial accept: `DO expr[, …]` (evaluate and discard), `COMMIT|ROLLBACK AND [NO] CHAIN` / `[NO] RELEASE`, `SOUNDS LIKE` (= `SOUNDEX(a)=SOUNDEX(b)`, SOUNDEX exists), `STRAIGHT_JOIN` as `INNER JOIN` with the join order fixed; (2) small: `CHECKSUM TABLE` (CRC32 over the canonical row encoding, `NULL` for missing tables like MySQL), `PURGE BINARY LOGS TO|BEFORE` and `RESET MASTER` over the P4.4 binlog files, `SHOW OPEN TABLES` from the catalog, `SHOW ENGINE INNODB STATUS` returning one row with the buffer-pool / lock-table / WAL counters already exposed in `SHOW STATUS`, `MEMBER OF` via the JSON array search used by `JSON_CONTAINS`, `VALUES ROW(…)` as a table value constructor (after P4.27 makes query primaries recursive), full row comparison `<, <=, >, >=` lexicographic and `= (subquery)`; (3) refuse with a precise message: `HANDLER`, `XA`, histograms, `TABLESAMPLE` (accepting them silently would lie). Rejected: implementing XA (needs a durable prepared state in the WAL, no demand from local-dev users).
  - **Done when:** each statement in group 1-2 has a case in the matching test file returning MySQL's result shape; group 3 returns a message naming the feature; the probe file `t.sql`/`t2.sql` re-run shows only group-3 failures; `make test` green.
  - **Fatto 2026-12-18:** gruppo 1: `DO`, `COMMIT|ROLLBACK [WORK] AND [NO] CHAIN` / `NO RELEASE` (`RELEASE` rifiutato), `SOUNDS LIKE`, `STRAIGHT_JOIN` come join interno. Gruppo 2: `CHECKSUM TABLE` (CRC32 per riga, somma indipendente dall'ordine; `NULL` per una tabella che non c'è), `PURGE BINARY|MASTER LOGS TO|BEFORE` e `RESET MASTER` sui file di P4.4 (`src/tx/binlog.c`), `SHOW OPEN TABLES`, `SHOW ENGINE INNODB STATUS|MUTEX`, `SHOW PROFILES` (vuoto), `MEMBER OF`, `VALUES ROW(…)` come istruzione e in `INSERT`, confronto fra righe `<`, `<=`, `>`, `>=` lessicografico (anche `ROW(…)`), `(a, b) = | IN | NOT IN (SELECT …)` con la logica a tre valori dei NULL. Gruppo 3 con un messaggio che nomina la funzione: `HANDLER`, `XA`, `TABLESAMPLE`, istogrammi. Test in `tests/test_mysql.c`, `tests/test_sql.c` e `tests/test_binlog_rows.c`. Limiti, rimandati al nuovo TODO: `PURGE … BEFORE` usa la data di modifica del file; il valore di `CHECKSUM TABLE` non coincide con quello di MySQL; `(a, b) IN (SELECT …)` scorre le righe senza tabella hash.

## Code review 2026-11-26 — voci ancora aperte

Le voci corrette della revisione (CR-C1, CR-A1…A6, CR-M1, M3, M4, M7, M8, M10, M12…M15, CR-B1…B9) sono state tolte
il 2026-11-27: il loro testo è in `git show e29d95a:TODO.md`. Restano i refactoring strutturali e la parte aperta
di CR-B10.

### Medio

- [x] **CR-M2 · Le funzioni SQL vengono cercate per nome a ogni riga: catene di 230 `strcmp`** —
  `src/query/executor.c:4766-4776` (`eval_func` → `eval_internal` `:2812` → `eval_sequence` → `eval_more` `:4424`
  → `eval_mysql` `:3644`)
  - **Problema:** l'AST tiene il nome della funzione come testo (`ASTExpr.func[32]`, `parser.h:106`); il binder lo
    cerca una volta in `find_func` (`:2513`) per controllare l'arità, ma la valutazione rifà la ricerca a ogni
    chiamata e per ogni riga, scorrendo funzioni di centinaia di righe fatte di `if (!strcmp(f, "…"))`:
    91 confronti in `eval_more`, 146 in `eval_mysql`, 223 nel file. Una funzione che sta in fondo alla catena
    (o una funzione definita dall'utente che non c'è) costa centinaia di `strcmp` per riga. Le stesse catene
    sono anche il punto più difficile da mantenere del file (`eval_mysql` = 688 righe, la funzione più lunga del
    progetto).
  - **Perché è un problema:** costo per riga nel percorso caldo di ogni SELECT con espressioni, e una struttura
    in cui aggiungere una funzione vuol dire indovinare in quale delle quattro catene metterla.
  - **Correzione:** risolvere la funzione una volta sola nel binder e salvare nell'AST un identificatore
    (`e->fid`, enum generato dalla tabella `FuncDef`) o direttamente un puntatore a funzione; valutare con uno
    `switch (e->fid)` oppure con `fd->eval(e, c, out)`. Le catene diventano una tabella:
    ```c
    typedef void (*FuncEval)(ASTExpr*, EvalCtx*, EvalVal*);
    typedef struct { const char* name; int min_args, max_args; FuncEval eval; } FuncDef;
    static const FuncDef FUNCS[] = { {"UPPER", 1, 1, fn_upper}, {"CONCAT", 1, -1, fn_concat}, … };
    // bind:  e->fdef = find_func(e->func);      eval:  e->fdef->eval(e, c, out);
    ```
  - **In parte (2026-11-26):** `FIS("NOME")` al posto di `!strcmp(f, "NOME")` in `eval_internal` / `eval_sequence` / `eval_more` / `eval_mysql` / `eval_func` / `eval_agg_extra` (266 confronti: prima la lunghezza costante e il primo carattere, poi `memcmp`) e l'appartenenza all'elenco `MINE` di `eval_mysql` memorizzata nel nodo (`ASTExpr.fmine`: prima 115 `strcmp` per riga per ogni funzione fuori elenco). Misura su 200 000 righe: `ABS(n)` 101 → 20 ms, `UPPER(s)` 99 → 25 ms, `JSON_VALID` 99 → 16 ms, `COALESCE` 85 → 18 ms. La regex non si ricompila più a ogni riga (CR-B9).
  - **Fatto (2026-12-06):** la catena più lunga (`eval_mysql_vals`, 708 righe) è diventata una tabella: 54 funzioni C in
    `src/query/eval_mysql.c` (70 nomi SQL), `g_my_funcs` = { nome, funzione } consultata una volta per nodo
    (`ASTExpr.fmine` = indice nella tabella). Estratte con uno script solo i blocchi che finiscono sempre con `return` e il
    cui nome non compare in un blocco precedente (stesso ordine di prima); restano nella catena le parti di una data
    (`MyDT t` comune), `REGEXP_*` e le funzioni matematiche a tabella. Verifica: 4 463 chiamate (ogni funzione con 50
    argomenti diversi, NULL, arità sbagliate) danno lo stesso risultato prima e dopo, anche sotto ASan; tempi uguali o
    meglio (HOUR −7 %, HEX −10 % su 200 000 righe). `eval_more` / `eval_func` restano catene con `FIS` (forme diverse:
    prefissi JSON_, `return false` per passare alla catena seguente).

- [ ] **CR-M5 · Il motore è un singleton di processo: circa 100 variabili globali, nessun handle nell'API** —
  `src/bridge/db_api.c:59-107` (`g_db_rw`, `g_db`, sessioni, `g_open_tx` …: 37 globali `g_*`, 6 thread-local),
  `src/query/executor.c` (43 globali, 27 `_Thread_local`: `g_uvars` `:2665`, `g_cap`, `g_ij*` `:1855-1861`,
  `g_mem_indexes`, `g_describe`, `g_infoschema`…), `src/table/heap.c:41-49`, `src/tx/wal.c`, `src/bridge/auth.c`,
  `src/bridge/locks.c:80-88`; API: `db_init(const char* dir)` / `db_execute(const char* sql)` in `db_api.h`
  - **Problema:** tutto lo stato del motore vive in variabili statiche di file; l'API pubblica non ha un oggetto
    `Db*`. Le regole di concorrenza sono scritte solo nei commenti ("Protezione: … sotto db_lock", "chiamata con
    g_mi_lock in scrittura") e ogni modulo le applica a mano: CR-A1 nasce proprio da una lista globale
    (`g_heaps`) che nessun lock possedeva, toccata da un percorso (le letture parallele) arrivato dopo. Le 27
    variabili `_Thread_local` dell'executor sono parametri impliciti passati tra funzioni (`g_describe`,
    `g_see_db`, `g_cap`…), quindi il comportamento di una funzione dipende da chi l'ha chiamata prima sullo
    stesso thread.
  - **Perché è un problema:** `libsegvault.a` ("come SQLite") non può aprire due database nello stesso processo;
    i test devono girare in processi separati e con cartelle fisse in `/tmp` (`test_parallel.c:125`); ogni
    nuova funzione concorrente richiede di ricontrollare a mano l'intero insieme di globali.
  - **Correzione (graduale):** (1) raccogliere lo stato in strutture esplicite (`SvEngine { Catalog*, BufferPool*,
    WAL*, HeapCache, MemIndexCache, LockTable … }`) con il lock che protegge ogni campo scritto accanto;
    (2) un `SvEngine*` passato all'executor dentro `ExecCtx` invece dei `_Thread_local`; (3) API con handle
    (`SvDb* sv_open(path)`, `sv_exec(SvDb*, sql)`), lasciando `db_*` come wrapper sul database predefinito;
    (4) annotazioni di thread-safety (`__attribute__((capability))` con clang `-Wthread-safety`) sui wrapper di
    mutex di `platform_lock.h`, così il compilatore segnala un campo letto senza il suo lock.

- [x] **CR-M6 · File e funzioni "god object": un sesto del codice in `executor.c`, la finestra in un'unica struttura
  da 116 campi** — `src/query/executor.c` (13 660 righe, 685 KB), `src/widgets/window.c` (6 255 righe) +
  `window.h:83-243` (`AppWindow`), `src/server/server.c` (5 490 righe), `src/query/parser.c` (5 464),
  `src/bridge/db_api.c` (3 462)
  - **Problema:** `executor.c` contiene valutazione delle espressioni, binder, planner e riordino dei join,
    DML, DDL, `ALTER TABLE`, trigger, interprete delle routine, `information_schema`, `SHOW`, JSON, sequenze e
    il diario degli indici; `server.c` contiene HTTP/1.1, API JSON, login e throttling, sessioni, dashboard,
    metriche, siti PHP e tutto il server MySQL; `window.c` gestisce editor, risultati, albero, transazioni,
    impostazioni, import/export, cronologia, ricerca e sostituzione, sincronizzazione del Designer. 17 funzioni
    superano le 200 righe (e le righe sono dense, spesso con più istruzioni ciascuna): `eval_mysql` 688
    (`executor.c:3644`), `parse_statement` 508 (`parser.c:4740`), `eval_more` 341, `backup_thread` 337
    (`server/main.c:102`), `arm_exec` 320, `ctx_run` 313 (`window.c:3518`), `parse_special_form` 303,
    `lexer_tokenize` 299, `schema_view_event` 296, `app_window_handle_event` 272, `infoschema_open` 265 (annidamento
    8). I 23 `-Wredundant-decls` (prototipi ripetuti a metà file, per esempio `executor.c:12906-12907`,
    `:13328`) sono il sintomo: il file è troppo lungo per essere ordinato.
  - **Perché è un problema:** revisione e test mirati impossibili (P3.9 è aperto da due settimane proprio perché
    questi file "non sono stati letti riga per riga"); ogni modifica ricompila 685 KB; conflitti di merge
    garantiti; nessun confine che impedisca, per esempio, a un pezzo dell'interprete delle routine di usare lo
    stato del planner.
  - **Correzione:** dividere per responsabilità, mantenendo `static` dentro ogni nuovo modulo: `query/eval*.c`
    (funzioni per famiglia, vedi CR-M2), `query/plan.c`, `query/join.c`, `query/dml.c`, `query/ddl.c`,
    `query/routine.c`, `query/infoschema.c`; `server/http.c`, `server/api.c`, `server/mysql_server.c`,
    `server/sessions.c`, `server/login_throttle.c`; per la GUI un "controller" per pannello (editor, risultati,
    albero, impostazioni) e un `AppState` senza widget dentro. Obiettivo misurabile: nessun file sopra le 3 000
    righe, nessuna funzione sopra le 150 (un controllo in CI con lo script che ha prodotto questi numeri).
  - **Fatto, primo passo (2026-12-02):** la valutazione delle espressioni è uscita da `executor.c` (15 300 → 11 800
    righe) in `src/query/eval.c` (3 100: variabili dell'utente e di sistema, sequenze, full-text, date, funzioni di
    MySQL, aggregati, `eval_expr`); i tipi condivisi (`EvalVal`, `Source`, `EvalCtx`, `BindCtx`, `StrMap`, `Arena`,
    accumulatori degli aggregati) e le ~40 funzioni usate da entrambi i file stanno in `src/query/exec_int.h`, privato
    del motore delle query; gli aiutanti piccoli e caldi (`ev_*`) sono `static inline` lì, quindi nessuna perdita
    (bench A/B: punto, intervallo, join, aggregati identici entro il rumore). Poi, nello stesso modo:
    `src/query/routine.c` (trigger, procedure e funzioni dell'utente, 930 righe), `src/query/show.c` (testo DDL,
    SHOW, DESCRIBE, 450), `src/query/memindex.c` (indici in memoria, indici pigri, diario degli indici, alberi ai
    checkpoint, 1 100), `src/query/infoschema.c` (560), `src/query/select.c` (4 500: piano, join, aggregati, finestre, UNION, EXPLAIN). `executor.c` 15 300 → 4 000 righe (DML, DDL, ALTER, vincoli, dispatch). Controllo fatto a ogni taglio: nessuna variabile `static`
    rimasta dichiarata in due file (sarebbero diventate due variabili diverse senza errori: `nm` sugli oggetti).
    **Resta:** `select.c` ancora sopra le 3 000 righe (piano / esecuzione si possono separare), DML e vincoli
    (`dml.c`), i `-Wredundant-decls` rimasti, e `server.c` / `window.c` / `parser.c`.
  - **Fatto, `server.c` (2026-12-06):** 7 089 → 2 991 righe. `mysql_server.c` (protocollo MySQL, 1 070), `api.c` (API
    JSON: parametri, risultati, `/query` con sessioni e cursori, endpoint salvati, catalogo, 1 008), `web.c` (file
    statici, PHP, siti, elenco delle cartelle, cruscotto, 1 303), `admin.c` (origine delle pagine di amministrazione,
    cookie, link monouso), `login.c` (Basic e freno ai tentativi); tipi comuni e funzioni condivise in
    `src/server/server_int.h`. Controllo a ogni taglio con `nm`: nessun simbolo `static` definito in due oggetti.
    **Resta:** `window.c` (6 386), `db_api.c` (6 142), `parser.c` (6 032), `select.c` (5 320), `executor.c` (4 079).
  - **Fatto, `window.c` (2026-12-06):** 6 386 → 2 775 righe. `window_grid.c` (griglia: cella, modifica dei dati,
    visualizzatore, filtro), `window_exec.c` (esecuzione in background), `window_files.c` (script, finestra Sfoglia,
    import / export), `window_panels.c` (impostazioni, About, SQL supportato, scorciatoie), `window_find.c` (barra
    comandi), `window_draw.c` (disegno, grafico, temi), `window_history.c` (cronologia, query salvate); tipi e funzioni
    condivisi in `src/widgets/window_int.h`. **Resta:** `db_api.c`, `parser.c`, `select.c`, `executor.c`.
  - **Fatto, `select.c` (2026-12-06):** 5 320 → 2 893 righe. `select_plan.c` (vettori di espressioni, WITH RECURSIVE,
    analisi delle condizioni, ordine dei join, 1 407), `select_window.c` (funzioni finestra), `explain.c` (EXPLAIN),
    `select_lateral.c` (LATERAL, JSON_TABLE, GENERATE_SERIES); `Combos`, `ArmState` e i limiti in `exec_int.h`. Fuzzer
    differenziale dopo il taglio: 100 377 query, 0 diverse. **Resta:** `db_api.c` (6 142), `parser.c` (6 032),
    `executor.c` (4 079).
  - **Fatto, `executor.c` (2026-12-06):** 4 079 → ~2 550 righe. `alter.c` (ALTER TABLE ... COLUMN), `dml.c` (INSERT,
    UPDATE, DELETE anche su più tabelle, colonne generate, INSERT di MySQL, SELECT INTO); l'ultimo conflitto di chiave
    di un INSERT ha ora un tipo (`DupConflict`, `g_dup` in `exec_int.h`). Fuzzer: differenziale 74 825 query, 0 diverse;
    `exec` 3,1 milioni di input senza errori del sanitizer. **Resta:** `db_api.c` (6 142), `parser.c` (6 032).
  - **Fatto, `parser.c` (2026-12-06):** 6 032 → ~2 830 righe. `parse_expr.c` (espressioni, 1 268), `parse_routine.c`
    (trigger, procedure, funzioni, eventi), `parse_ddl.c` (vincoli, tipi, colonne, CREATE TABLE, viste, SHOW, ALTER);
    `ParserState`, `QualSave` e `peek` / `consume` / `match` (static inline: per ogni token) in `parser_int.h`. Fuzzer
    `sql` 5,8 milioni di input senza errori, differenziale 0 diverse, import di 1,2 M righe invariato (1,9 s).
    **Resta:** `db_api.c` (6 142).
  - **Fatto, `db_api.c` (2026-12-06):** 6 142 → 2 869 righe. `db_maint.c` (VACUUM, CHECK / ANALYZE / OPTIMIZE /
    REPAIR), `db_mvcc.c` (isolamento, versioni confermate, viste di lettura, cessione delle letture, REPEATABLE READ),
    `db_locks.c` (lock di tabella e di riga, chiavi composte, UNIQUE), `db_backup.c` (BACKUP / ripristino); tipi, macro
    e stato condiviso in `src/bridge/db_int.h` (lo stato globale ha ora dei tipi con nome: `DbEngine`, `ReaderYield`,
    `RrView`). Trovate e tolte due dichiarazioni provvisorie doppie (`g_num_savepoints`, `g_tx_err`) che separate
    sarebbero diventate due variabili. Poi `eval.c` (3 257, cresciuto con gli accumulatori di P1.14):
    date e ore, hash e codifiche in `eval_date.c` (eval.c 2 784). **Nessun file di `src/` sopra le 3 000 righe** (il più
    grande: `server.c` 2 991). Controllo nella CI: `make check-sizes` (`tools/check_sizes.sh`) fallisce
    se un file di `src/` supera le 3 000 righe.
  - **Fatto, funzioni lunghe (2026-12-06):** le 11 funzioni oltre 300 righe sono scese a 3. `resp.c` `run` 834 → ~60
    (comandi in una tabella ordinata, gruppi per tipo), `eval_mysql_vals` 708 → tabella (CR-M2), `parse_statement`
    611 → ~145 (case e blocchi in `pst_*` / `ps_*`), `infoschema_open` 459 → ~30, `main` del server 381 → ~50
    (`MainOpts` e fasi), `eval_more` 352 → ~90, `ctx_run` 319 → 7, `parse_special_form` 305 → ~70. Spostamenti fatti
    con script (`case` e cicli dentro `do { } while (0)` così `break` / `continue` restano gli stessi, condizioni al
    loro posto e nello stesso ordine) e controllati con confronti prima / dopo: stesse risposte su ~7 700 comandi Redis,
    2 918 statement dei test, 4 463 + 1 365 chiamate di funzioni SQL, tutte le tabelle di `information_schema`; per il
    menu della GUI, testo dei 112 `case` identico. `make check-sizes` ora fallisce anche se una funzione supera le 300
    righe e conta quelle sopra 150 (40). **Resta:** `arm_exec` (447), `plan_load` (411), `lexer_tokenize` (311), eccezioni
    scritte nello script: percorsi caldi con molto stato fra le fasi, da dividere con la struttura di contesto di CR-M5;
    poi le 40 funzioni fra 150 e 300 righe, quando si tocca il loro codice.

- [x] **CR-M11 · Confine GUI ↔ logica: un terzo di `src/widgets/` non è interfaccia, e GUI e motore parlano solo
  costruendo testo SQL** — `src/widgets/{csv_import,mysql_import,result_export,export_bin,png_write,sql_text,
  table_design,db_tools,grid_edit}.c` (circa 2 700 righe senza alcun riferimento a `platform.h` / `widget.h`),
  `Makefile:63` e `:101` (`segvault-server` compila `src/widgets/png_write.c` e `src/widgets/sql_text.c`),
  `src/widgets/window.c:4383-…` (`dump_database`: generazione del dump dentro la finestra), `src/widgets/sql_quote.h`
  (nuovo, non tracciato: quoting degli identificatori lato GUI)
  - **Problema:** import CSV e MySQL, export, generazione di DDL (`table_design.c`) e di `UPDATE`
    (`grid_edit.c`), suddivisione degli script (`sql_text.c`) sono logica applicativa senza interfaccia, ma stanno
    nella cartella dei widget; il server li compila da lì. Il dump del database (ordine di tabelle, dati, chiavi
    esterne, viste, trigger) è scritto in `window.c` e quindi non è disponibile né all'API né alla CLI. Inoltre
    la GUI comanda il motore componendo testo SQL (`USE …`, `GRANT …`, `ALTER TABLE …`): ogni nome passa da
    `sql_ident`, e la injection di identificatori corretta il 2026-11-24 (P3.11) è nata esattamente da questo
    accoppiamento a stringhe.
  - **Perché è un problema:** la struttura delle cartelle non dice più chi dipende da chi; la logica utile al
    server resta legata alla GUI; il codice testabile senza display è mescolato a quello che non lo è (CR-M9).
  - **Correzione:** spostare questi moduli in `src/app/` (o `src/services/`) senza dipendenze da `platform` /
    `widgets`, con test propri; portare `dump_database` lì come `sv_dump_database(db, writer)` riusato da GUI, API
    (`GET /api/v1/databases/x/dump`) e CLI; per le operazioni amministrative più usate dalla GUI (USE, GRANT,
    REVOKE, DROP) aggiungere funzioni tipizzate in `db_api.h` (`db_use(const char* db)`, `db_grant(...)`) invece di costruire
    testo SQL (la vecchia `db_use` inutilizzata è stata rimossa con CR-B1).
  - **Fatto, primo passo (2026-12-06):** `csv_import`, `export_bin`, `grid_edit`, `png_write`, `sql_text`, `table_design`,
    `schema_model`, `db_tools` e `sql_quote.h` spostati in `src/app/` (`git mv`: la storia resta), nessuno include più
    header di `platform` / `widgets`; il server e i test li prendono da lì. Poi (stesso giorno) anche `result_export` in
    `src/app/`: `export_rows(QueryResult*, ordine, n, ...)` / `export_rows_bin` senza la `TableView`; la griglia passa
    l'ordine visibile (filtro e ordinamento) da `src/widgets/view_export.h`; test senza finestra in `tests/test_export.c`.
    `dump_database` della GUI usava già `sql_dump_database` di `src/app` (P4.6), che usa anche la CLI (`segvault-server
    --dump`). **Fatto (2026-12-06):** funzioni tipizzate in `db_api.h` (`src/bridge/db_admin.c`): `db_use`,
    `db_drop_database`, `db_user_create`, `db_user_set_password`, `db_user_drop`, `db_grant`, `db_revoke` (nomi e bit
    `DB_PRIV_*`, mai testo SQL da chi chiama). Utenti e permessi vanno a `auth_user_set` / `auth_user_drop` / `auth_grant`
    di `auth.c`, le stesse che usano le istruzioni SQL (controlli scritti una volta). La GUI (pannello utenti, cambio di
    database, eliminazione di un database) le chiama in un thread con `ui_call`; il pannello mostra l'SQL equivalente
    senza eseguirlo; ora si possono revocare anche permessi su nomi vecchi con backtick. Test in `tests/test_auth.c`.
    Il dump via HTTP (`GET /api/v1/databases/x/dump`, solo amministratori) passa al pannello web (pulsante "Scarica
    dump"); oggi basta `mysqldump` sul protocollo MySQL.

### Basso

- [~] **CR-B10 · Differenze da MySQL trovate con le prove del 2026-11-27 (parte aperta)** — le correzioni fatte sono
  nel CHANGELOG (1.5.0–1.5.2 e Unreleased); restano:
  - ~~l'aritmetica non tiene il tipo unsigned: `CAST(2 AS UNSIGNED) - 3` dà `-1`, MySQL l'errore "BIGINT UNSIGNED value
    is out of range"~~ — **corretto 2026-12-06:** `EvalVal.is_unsigned` (impostato da `CAST(... AS UNSIGNED)`, dalle
    colonne UNSIGNED e da `ev_unsigned`) rende UNSIGNED il risultato di `+`, `-`, `*`, `DIV` e `MOD`; un valore
    negativo o oltre 2^64-1 dà l'errore 1690, mentre un DECIMAL o un testo restano con segno come MySQL. Il tipo
    attraversa risultati, subquery e `OVal` (`SortKey.is_unsigned`); test in `tests/test_mysql.c`;
  - ~~`ADD COLUMN … AFTER x` / `FIRST` sono accettati ma la colonna va in fondo~~ — **corretto 2026-12-06:** `ADD COLUMN`
    riscriveva già la tabella, ora con la colonna al suo posto (mappa delle righe e colonne dei vincoli spostate di uno);
    resta dopo un riavvio e dopo un crash; test in `tests/test_mysql.c`. Anche `MODIFY / CHANGE ... AFTER|FIRST`
    spostano la colonna esistente (stessi test);
  - ~~un `DOUBLE` che trabocca dà NULL; `-(-9223372036854775808)` un double~~ — **corretto 2026-11-28:** `+ - * /`,
    `EXP`, `POW` con risultato infinito danno "DOUBLE value is out of range in '…'" (`ev_num_range`), `-(-2^63)`
    l'errore BIGINT (`ABS` era già a posto da AUD-3); test in `tests/test_sql.c`;
  - ~~confronto fra testi contro un'espressione calcolata (`t = CURDATE()` su un `DATETIME`)~~ — **corretto
    2026-11-28:** il binder avvolge l'altro operando in `__TNORM(espr, tipo)` (`temporal_operand`), che a ogni
    valutazione porta una data nella forma della colonna; vale anche fra una colonna DATE e una DATETIME (`d = t`); la
    ricerca con l'indice resta. Resta fra testi una colonna VARCHAR che contiene date confrontata con un DATETIME;
  - le viste non sono aggiornabili (`UPDATE` / `INSERT` su una vista semplice: MySQL li permette).

### Falsi positivi degli strumenti e sospetti scartati (controllati, nessuna azione)

Elencati perché chi riprende il lavoro non li ricontrolli da capo.

- **`gcc -fanalyzer` (37 segnalazioni), tutte false:** `src/table/tuple.c:126-156` (overflow dell'heap:
  `tuple_create(s->num_columns)` alloca proprio quei valori); `src/bridge/db_api.c:2398`, `:3259`;
  `src/server/mysql_wire.c:834-838` (il buffer resta in `b->p`); `src/server/server.c:5178` (il socket lo chiude
  `sv_server_free`); `src/tx/wal.c:245` (finestra già letta); `src/widgets/line_edit.c:75`,
  `result_export.c:22`, `table_view.c:796`, `textbox.c:192`, `csv_import.c:102`; `src/query/lexer.c:64`;
  `src/platform/fonts_embed.c:26-29` (differenza tra simboli del linker: l'idioma dei dati incorporati);
  `src/widgets/schema_view.c:995`. Nel motore i "NULL dopo l'allocazione" non sono raggiungibili: la politica
  dichiarata in `include/sv_alloc.h` è terminare il processo se manca la memoria.
- **Warning estesi:** `server.c:2370`, `:2425` (`-Wformat-overflow`: i buffer sono dimensionati dalla lunghezza);
  `h2.c:43`, `tls.c:643` (`-Wlogical-op`: `EAGAIN == EWOULDBLOCK` su Linux, idioma portabile); `server.c:4336`
  (`-Wjump-misses-init`: `max` non è usato dopo `done:`); i 146 `-Wformat-truncation` sono `snprintf` che troncano
  di proposito (dove conta, il valore di ritorno è controllato).
- **Sospetti scartati con una prova:** SIGPIPE nel processo della GUI con HTTPS (TLS usa BIO in memoria e
  `send(…, MSG_NOSIGNAL)`: 6 disconnessioni con RST durante un download da 40 MB, processo vivo); overflow
  aritmetici a 64 bit (errore "out of range", nessuna trap con `INT64_MIN DIV -1`); atomicità degli statement con
  violazioni di PRIMARY KEY / UNIQUE / FOREIGN KEY (corretta; UNIQUE controllato a fine statement come da standard
  SQL); il leak del parser segnalato dal fuzzing notturno (3 × 50 s del target `exec` con semi 8, 9, 10: nessun
  errore); altre race nelle letture parallele (8 tipi di query dopo un riavvio sotto TSan: solo CR-A1);
  `DROP DATABASE` mentre altre transazioni tengono lock con l'indice del database (impossibile: il lock globale `*`
  in modo X aspetta tutte le transazioni); lock di procedure, trigger, viste e chiavi esterne (espansi in modo
  conservativo da `ls_name`, `db_api.c`); `PREPARE` / `EXECUTE` (rientrano in `db_execute_impl`, quindi nel
  percorso normale dei lock); login MySQL e sessioni HTTP (token casuali da 16 byte, confronto a tempo
  costante, controllo del proprietario della sessione); hash delle password (PBKDF2-HMAC-SHA256 con confronto a
  tempo costante).
- **Limiti di questa revisione:** il codice solo Windows (`win32.c`, ACL, percorsi `C:\`) è stato letto ma non
  eseguito; la GUI non è stata aperta a schermo; `parser.c` ed `executor.c` sono stati campionati con strumenti e
  prove, non letti riga per riga (P3.9 resta aperto).
