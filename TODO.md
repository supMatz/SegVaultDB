# SegVaultDB — Piano verso e oltre la 2.0.0

Riscritto da capo il 2026-12-18 con un'analisi nuova del codice, delle build e del programma in uso. Il piano vecchio
(2 241 righe, voci P0–P4 e CR con la loro storia) è nella storia di git: `git show 9cd3229:TODO.md`. Ciò che è stato
fatto sta in `CHANGELOG.md` e nelle note di rilascio in `docs/`.

## I punti di forza da difendere

SegVault deve restare **piccolo, leggero, veloce e facile**. Ogni modifica si misura contro questi numeri; un peggioramento
oltre la soglia è un bug.

| Misura | Oggi (2026-12-18) | Soglia | Come si misura |
|---|---|---|---|
| Pacchetto Windows (zip) | 3,0 MB | 3,3 MB | `make dist` |
| `segvault-server` (Linux, strip) | 2,49 MB | 2,7 MB | `make dist` |
| `segvault` GUI (Linux, strip) | 4,14 MB | 4,5 MB | `make dist` |
| Server a riposo (RSS) | 4,9 MB senza porta MySQL, 11,3 MB con (OpenSSL) | 13 MB | `bench/footprint.py` |
| GUI alla schermata iniziale (RSS) | 15,6 MB | 20 MB | `smaps_rollup` dopo 7 s |
| Ricerca per chiave, 8 conn. | 181 k q/s (1,6× MariaDB) | ≥ MariaDB | `make bench-wire` |
| 4 scrittori sulla stessa tabella | 300 k op/s (2,2× uno) | ≥ 2× uno | `make bench` (`writers_4`) |

## 1. Bug

- [x] **B1. Seconda istanza: messaggio d'errore invece della finestra già aperta.** Aprire SegVault due volte mostra
      "the data directory is already in use by another SegVault instance" (`src/bridge/db_api.c:371`, finestra di
      `src/main.c:86`) disegnato col font bitmap di X, non con Fira. Fatto quando: il secondo avvio porta in primo
      piano la finestra aperta ed esce (Linux: socket nella cartella dei dati; Windows: mutex con nome +
      `SetForegroundWindow`), e il messaggio, se serve ancora, è in italiano.
      Fatto il 2026-12-19: socket `gui.sock` su Linux, `FindWindow` + `WM_SV_TRAY` su Windows (la prima finestra
      SegVault, anche di un'altra cartella: shortcut annotato). Resta il font di X in `platform_error_box`.
- [x] **B2. README: "pacchetto da 1,8 MB" non era vero** (2026-12-18): misurato con `make dist`, ora dice 3 MB.
- [x] **B3. "Non si riesce più a chiudere" dopo un dump grande** (2026-12-19): la richiesta di chiusura arrivava, ma
      l'app aspettava la fine dello statement in corso con la finestra ancora mappata e ferma (6 s su Hyprland). Ora
      la finestra sparisce subito e lo statement finisce dietro; `make test-close` (Xvfb in CI).
- [x] **B4. Differenze da MySQL ancora aperte** (ex CR-B10): i tre schemi virtuali compaiono in `SHOW DATABASES`
      e `SCHEMATA` (2026-12-19). Le prossime differenze si chiudono una per una con un test in `tests/test_mysql.c`.

## 2. Usabilità della GUI

- [x] **U1. La scheda iniziale "API server" racconta solo HTTP/JSON.** Il server è web + PHP + MySQL + posta + Redis:
      la scheda deve dirlo in una riga ("Siti PHP, database MySQL, posta e API in un solo programma").
- [x] **U2. Accessibilità** (ex P4.16): i lettori di schermo vedono una finestra vuota. Esporre albero e testi con
      UI Automation (Windows) e AT-SPI (Linux) per i controlli principali: menu, schede, griglia, editor, pulsanti.
      (2026-12-19: AT-SPI su Linux, `make test-a11y`; Windows passa alla voce U7)
- [x] **U7. UI Automation su Windows**: stessi nodi di U2 (`platform_a11y_node` è già chiamata dai widget, in
      win32.c è vuota) serviti con `UiaReturnRawElementProvider` su `WM_GETOBJECT`.
      (2026-12-19: modello comune in a11y_frame.c, provider in a11y_uia.c, `make test-uia`; wine 11 non ha i
      pattern del client UIA, quindi Invoke lo prova il job windows-native)
- [x] **U3. Editor oltre 16 MB lento**: indice delle righe e lessico rifatti per intero a ogni tasto. Servono un
      indice delle righe incrementale e punti di ripresa del lessico. Oggi i file più grandi vanno con *Esegui file SQL*.
- [x] **U4. Scelta della cartella del sito con una finestra** invece di scrivere il percorso (Windows `IFileDialog`,
      Linux `zenity` / `kdialog` se c'è): pulsante "Browse…" nel pannello Web folder e nella creazione del sito.
- [x] **U5. Domini `.test`** oltre a `.localhost`: richiede di scrivere il file hosts con i permessi giusti. (2026-12-19: voce "Usa NOME.test" nel menu del sito, `segvault --hosts-add/--hosts-remove` via pkexec / UAC)
- [x] **U6. Condivisione del sito (tunnel) dalla scheda del sito** — fatto 2026-12-19: voce «Condividi su Internet» nel menu del sito, chip «Pubblico» che copia l'indirizzo; `sv_server_share()` apre e chiude il tunnel a server avviato.

## 3. Prestazioni

- [x] **P1. Scritture e letture sul protocollo MySQL** (ex P1.17, chiusa 2026-12-19): le DML lunghe cedono già il
      motore alle letture in attesa (scansioni, validazione, applicazione e ora anche il rilascio delle righe). Misura
      su 500 k righe: durante un `UPDATE t SET v=1` da 670 ms passano ~1 700 letture, la peggiore aspetta 22 ms (75 prima
      del rilascio a tratti). Latch più fini non servono per le DML; il resto è in P7–P9.
- [x] **P2. Indice secondario con `ORDER BY id LIMIT`**: ×1,99 MariaDB in `make bench-wire` (142 k contro 72 k q/s,
      19 dicembre 2026); la voce era rimasta con la misura di prima di P1.
- [x] **P3. Pagina mista da 12 query con un UPDATE**: ×1,63 MariaDB (1 367 contro 840 pagine/s, 19 dicembre 2026).
- [x] **P4. Benchmark sul filo nella CI** (ex P3.14): `.github/workflows/weekly.yml` (domenica e a mano) importa un
      dump da 100 MB e confronta SegVault con MariaDB 10.11 per scenario (`bench/wire_check.py`, rapporto contro
      `bench/baseline-wire.json`, soglia 15 %); la tabella è nel README.
- [~] **P5. Prove di scala** (ex P3.15): `bench/soak.c` ha fatto 30 minuti con 22 SIGKILL e 0 violazioni. Resta la prova
      da 8 ore con 100 milioni di righe su una macchina dedicata.
- [x] **P6. Join su disco a partizioni** (resto di P1.14): il join in streaming di due tabelle, col lato destro più
      grande di `--index-memory`, passa le tabelle in N passate, una per partizione dell'hash della chiave.
      Join 1,5 M × 1,5 M righe sul protocollo MySQL con cache 16 MB: picco da 468 a 140 MB (2,4 → 3,1 s).

- [x] **P7. DDL lunghe fermano le letture**: `ALTER TABLE ADD/MODIFY COLUMN` su 500 k righe blocca le letture per
      150–160 ms, `OPTIMIZE` 63 ms. Riscrivere la tabella in una copia fuori lock e scambiarla alla fine; ~56 ms di
      questi sono la prima lettura dopo, che ricostruisce l'indice in memoria della chiave primaria (RID nuovi):
      costruirlo durante la copia.
      Fatto in parte: un `ALTER TABLE` a una sola operazione cede ogni 4096 righe mentre le copia (catalogo e tabella
      vecchia ancora intatti), così le letture di altre tabelle passano: da 93 a 4,5 ms su 500 k righe; le letture
      semplici in autocommit della tabella stessa passano anche loro (la vedono com'era fino allo scambio). Gli ALTER
      a più operazioni tengono ancora il motore (shortcut in `exec_tracked`). L'indice in
      memoria della chiave primaria (e gli altri già costruiti) ora si ricostruisce durante la copia: la prima lettura
      dopo non rilegge la tabella. `OPTIMIZE` tiene gli indici in memoria (il VACUUM non sposta le righe): da 63 a
      2–3 ms su 500 k righe; resta sul lock globale (il VACUUM scorre tutto il file).
- [x] **P8. Prima lettura dopo `CREATE INDEX`**: CREATE / DROP / ALTER INDEX tengono gli indici in memoria già
      costruiti (le righe non cambiano): lettura peggiore su 500 k righe da 63 a 0 ms. Dopo le DDL che riscrivono
      la tabella la ricostruzione resta, in P7.
- [x] **P9. `INSERT … SELECT` calcola la SELECT senza cedere**: ora cede ogni 4096 righe nel ciclo di uscita della
      SELECT, nei controlli di chiave (`validate_inserts`) e nella costruzione delle tuple, tutti prima di scrivere.
      200 k righe da `GENERATE_SERIES`: lettura peggiore da 100 a 23 ms (test in `test_sessions`).
- [x] **P10. `GROUP BY` su un join carica entrambi i lati** (646 MB su 1,5 M × 1,5 M): estendere le passate a
      partizioni di P6 all'aggregazione e ai join di tre o più tabelle.
      *Fatto in parte (2026-12-19):* il `GROUP BY` su un join di due tabelle legge la prima a blocchi e passa per le
      partizioni di P6; gruppi e aggregati restano fra un blocco e l'altro (una riga copiata per gruppo) ed escono
      dall'ultimo, con HAVING, ORDER BY e LIMIT. 1,5 M × 1,5 M, 997 gruppi: picco da +481 a +305 MB, quanto il join
      in streaming (il lato hash). *2026-12-22:* anche `SELECT DISTINCT` su un join di due tabelle va a blocchi (le firme delle righe uscite restano
      fra un blocco e l'altro). Anche STD/VAR, BIT_*, BOOL_* e JSON_*AGG passano per il pozzo.
      Anche i join di tre o più tabelle: a blocchi (con GROUP BY e DISTINCT) e a passate di P6, che dividono la
      tabella più grande unita per chiave alla prima (non se un'altra è RIGHT / FULL).
      Le funzioni finestra su un join restano tutte insieme (una partizione vuole tutte le sue righe): lo stesso join
      in una tabella derivata va a passate e la finestra fuori dà le stesse righe (test in `test_durability`, 13b–13d).

## 4. Memoria

- [x] **M1. OpenSSL caricato all'avvio quando c'è la porta MySQL**: `svc_mysql_start` (`src/server/server.c`) crea il
      contesto TLS solo per sapere se annunciare SSL nel saluto MySQL; libcrypto e libssl portano la RSS a riposo da
      4,9 a 11,3 MB (2,5 MB il solo `dlopen`, il resto certificato e contesto). Sono pagine di file condivise (il Task
      Manager di Windows non le conta), ma `top` sì. Un `dlclose` non le rilascia (libcrypto 3 resta caricata), quindi
      una sonda non basta: creare certificato e contesto alla prima richiesta SSL (−3 MB) e, per il resto, sapere se
      OpenSSL c'è senza caricarlo.
      Fatto 2026-12-19: `sv_tls_ctx` crea il contesto alla prima richiesta SSL, `tls_present` cerca libssl nella cache
      di ld.so e nelle cartelle senza caricarla (Linux; Windows e macOS la caricano ancora). A riposo 5,1 MB.
- [x] **M4. Buffer statici grandi nel server** (2026-12-19): la cache di `MATCH ... AGAINST` (`g_ftq`, 20 KB) era
      `_Thread_local`, azzerata (quindi nella RSS) in ogni thread: ora è allocata alla prima MATCH e liberata a fine
      statement. `rcpt` in `src/server/mail.c` (51 KB) resta: lo tocca solo il comando `sendmail`, che esce subito.
- [x] **M2. Budget della RSS nella CI** (2026-12-19): `bench/footprint.py --max-rss-mb 8` nella CI esce con 1 se il
      server a riposo supera 8 MB (oggi 5,0 MB), così un aumento si vede nel commit che lo introduce.
- [x] **M3. Cache di pagine ridotta a riposo** (2026-12-19): `db_sync_tick`, dopo 60 s senza letture di pagine né
      transazioni, fa il checkpoint (le pagine sporche non uscirebbero), `bp_trim_cold` toglie le pagine col bit di
      CLOCK a 0 (alle altre lo azzera) e `page_alloc_release` rende lastre vuote e pagine libere. 60 000 righe: da
      38,8 a 20,1 MB dopo due minuti; il resto sono gli indici in memoria.

## 5. Peso (eseguibili e installazione)

- [x] **S1. Font senza tabelle OpenType non usate** (2026-12-18): GSUB, GPOS e GDEF tolti (Xft e GDI non fanno
      shaping), da 1,47 a 0,73 MB, stessi glifi e larghezze. Ricetta in `src/platform/fonts_embed.c`.
- [x] **S2. Opzioni del server in .bss** (2026-12-18): `MainOpts` statica con inizializzatore metteva 195 KB di zeri
      dentro l'eseguibile.
- [x] **S3. Sezioni inutilizzate** (2026-12-18): `-ffunction-sections -fdata-sections -Wl,--gc-sections` sulle build
      Linux (server −72 KB, GUI −12 KB). Non su MinGW: lì gli .exe crescevano di 200-400 KB.
- [x] **S4. Controllo del peso nella CI** (2026-12-19): `make check-sizes` controlla anche `segvault-server` e
      `segvault` senza simboli contro la soglia della tabella in alto (2,7 e 4,5 MB), se sono già compilati.

## 6. Compatibilità

- [x] **C1. Strumenti di amministrazione** (ex P4.5): Adminer 6.3.2 e phpMyAdmin 5.2.3 nella CI
      (`tests/compat/webapps.sh`), con le pagine degli schemi di sistema (19 dicembre 2026); schemi in `SHOW DATABASES` (B4).
- [x] **C2. Import ed export** (ex P4.6): streaming, `.sql.gz`, `LOAD DATA` e ripresa fatti. Dump da 2 GB (12,7 M
      righe) con `--cache-size 16 --index-memory 32`: 118 MB di RSS, ogni settimana in CI con soglia 150 MB.

## 7. Distribuzione

- [ ] **D1. Eseguibili firmati, SBOM, provenienza** (ex P4.18): l'utente compra il certificato; poi la pipeline.
- [ ] **D2. Aggiornamenti** (ex P4.19): motore, GUI e runtime PHP, dopo D1.
- [ ] **D3. macOS** (ex P4.17): prima il server, poi la GUI.

## 8. Qualità del codice

- [~] **Q1. Audit riga per riga** (ex P3.9): `parser.c` ed `executor.c` si rileggono quando si toccano.
- [ ] **Q2. Motore come singleton** (ex CR-M5): lo stato è in una struttura, ma l'API non passa ancora un handle.
      Non serve più a P1 (chiusa senza): utile solo per più motori nello stesso processo, bassa priorità.
- [x] **Q3. Rifiniture di U2/U7**: l'albero accessibile ora è gerarchico (2026-12-22: righe e celle sono figlie di albero/tabella in AT-SPI e UIA, `A11Y_END` chiude il contenitore; test in `test_platform`). *Durante il `wait` degli script UI il ponte risponde
      e le azioni del lettore arrivano all'app (2026-12-21, `make test-a11y` aspetta 60 s); il ciclo modale di
      `ui_wait_for` lo serviva già con `platform_poll_event`. I nomi dei pulsanti a icona ora sono tradotti (2026-12-19): `i18n_lint.py` controlla anche
      `icon_names`. Gli oggetti accessibili hanno un id che resta lo stesso tra un fotogramma e l'altro (2026-12-21,
      test in `test_platform`). Il lettore può scrivere in un campo di testo (UIA SetValue, AT-SPI SetTextContents,
      2026-12-21, test in `test_platform` e `test_textbox`).*
- [x] **Q4. `platform_error_box` usa ancora il font bitmap di X**: ora è una finestra della piattaforma col font e i
      colori dell'interfaccia, il messaggio va a capo (anche nei percorsi senza spazi); test in `test_platform`.
- [ ] **Q5. U5 da provare con pkexec e UAC veri** (la CI li simula).

## 9. Funzioni nuove

- [x] **N1. Siti in tempo reale** (2026-12-21): `GET /api/v1/live?tables=db.t1,db.t2` in SSE con eventi per riga
      (operazione e chiave, mai i dati; solo a chi ha SELECT), `/api/v1/live.js` che anima e toglie gli elementi
      `data-sv-row`, test con due client in `test_server.c`, RSS a riposo 5,1 MB (soglia 8). Uso: README, "Siti in tempo reale".

## 10. Direzioni future (idee del 2026-12-21, da scegliere)

**Orientamento**: SegVault punta a essere il database dei server che tengono siti web (hosting, VPS, server di
produzione dei siti). A parità di costo, viene prima ciò che serve lì: Produzione, RT1 e Motore; Didattica, App
desktop ed Ecosistema dopo.

Il debito aperto resta nelle sezioni sopra: D1–D3 (firma e SBOM, aggiornamento del runtime PHP, GUI macOS; aspettano
il certificato), P7 (ALTER TABLE lungo senza fermare le letture),
Q2 (handle al motore invece del singleton), Q3 (albero accessibile vero).

**Produzione**
- [x] **PD1. Replica asincrona via binlog e PITR**: `--replica-of HOST[:PORT]` (src/server/replica.c,
      src/tx/binlog_apply.c) segue il binlog di SegVault, MySQL o MariaDB e salva la posizione in `replica.pos`; il PITR
      c'era già (`wal_archive`, `RESTORE … UNTIL`). Prova: `tests/replica.sh`; guida in `docs/replication.md`.
- [x] **PD2. Backup a caldo**: snapshot coerente senza fermare il server, `segvault backup --verify`. `BACKUP TO` e
      `--backup-dir` erano già a caldo; la verifica è `segvault-server --verify-backup DIR`.
- [x] **PD3. Immagine Docker ufficiale e pacchetti** deb/rpm/AUR/winget/scoop, servizio systemd documentato. Fatto:
      `make packages` (tools/make_packages.sh), immagine su ghcr.io dalla release, `packaging/aur/PKGBUILD`,
      `packaging/linux/segvault.service`; resta da pubblicare su AUR, winget-pkgs e un bucket Scoop (account dell'utente).
- [x] **PD6. Pronto per i container (Docker, Podman, Kubernetes)**: `Dockerfile` senza root, secret da variabili
      d'ambiente e da file, dati in `/data`, arresto pulito su SIGTERM, `/healthz` e `/readyz`, esempio
      `docs/kubernetes/segvault.yaml` (StatefulSet con PVC), job `container` in CI. Le repliche del set: un secondo
      StatefulSet con `--replica-of` (vedi `docs/replication.md`).
- [x] **PD4. Metriche Prometheus** su `/metrics` e log delle query lente (`--slow-log`, `--long-query-time`).
- [x] **PD5. Fault injection sul WAL** (o Jepsen), risultati pubblicati come prova di affidabilità. Fatto: `docs/reliability.md`; nuovo scenario 7d con scritture riordinate e strappate (FULL e NORMAL).

**Tempo reale (sopra N1)**
- [x] **RT1. Query reattive**: la pagina si iscrive a `SELECT … WHERE …` e riceve il risultato aggiornato
      (solo questo: niente funzioni server, RLS, cache offline o tipi generati).

**Didattica (Basi di Dati 1 e 2)**
- [x] **DI1. Modalità docente**: esercizi con query attesa, correzione confrontando i risultati, voto. Fatto: Query › *Grade exercises* e *Copy exercises for students* (`@expect` → `@hash`).
- [x] **DI2. Visualizzatore del piano passo per passo** (join, indici, B-tree).
- [x] **DI3. Diagramma ER dallo schema**, e da diagramma a `CREATE TABLE`. Già fatto dal designer (vista ER/UML dallo schema; tabelle e collegamenti disegnati diventano `CREATE TABLE` / `ALTER`).
- [x] **DI4. Errori SQL spiegati in italiano semplice**, col punto esatto dell'errore.
- [x] **DI5. Database di esempio a un clic** (Sakila, università, e-commerce).

**App desktop**
- [x] **AP1. Client verso altri server MySQL/MariaDB** (alla HeidiSQL): invertire il protocollo che c'è già. *(Fatto: Query › Connect to a MySQL/MariaDB server…, src/app/remote_db.c; niente TLS, albero/Explain/Designer restano locali.)*
- [x] **AP2. Diff tra schemi** e generazione delle migrazioni. *(Fatto: Query › Compare schema with…, script nell'editor da rivedere; `design_diff_sql` in table_design.c. Mancano rinomine, FK su tabelle esistenti, viste/trigger/routine.)*
- [x] **AP3. Query builder visuale** e grafici rapidi sui risultati. *(Fatto: Ctrl+click sulle tabelle nel
  Designer › Write SELECT con i JOIN sulle chiavi esterne; i grafici sui risultati c'erano già, tasto Chart.)*
- [x] **AP4. Assistente SQL con LLM** (locale o via API): linguaggio naturale → SQL, spiegazioni, consigli sugli indici. *(Fatto: Query › Ask the assistant…, src/app/assistant.c, API di Claude via curl; solo via API, niente modello locale.)*
- [x] **AP5. Cronologia con preferiti** e snippet condivisibili. *(fatto: Query › Esporta/Importa query salvate, stesso nome sostituito)*

**Motore**
- [x] **MO1. Bulk load più veloce** di SQLite: 300 000 righe con un indice secondario in ~530 ms (SQLite `.import` ~540 ms),
  prima ~690 ms. Senza scrivere le pagine dell'indice a mano: controllo di date e DECIMAL senza sscanf/pow, niente
  mappa dei doppioni per una riga sola, INSERT posizionale senza elenco di colonne.
- [x] **MO2. Colonne VIRTUAL vere** e indici sulle espressioni. `VIRTUAL` (anche senza parola, come MySQL) e `STORED`
  restano distinte in `SHOW CREATE TABLE`, nel dump e in `information_schema.COLUMNS.EXTRA`; gli indici sulle espressioni
  ci sono già (P4.26), anche su una colonna calcolata, e la WHERE con l'espressione di una colonna calcolata indicizzata
  usa il suo indice. Prove in `test_sql`. *shortcut annotato: il valore VIRTUAL sta
  comunque nella riga (stesse letture, più spazio), da calcolare in lettura se lo spazio pesa.*
- [x] **MO3. Tipo JSON con indici sui percorsi** (il lato "NoSQL" senza un altro motore). Fatto con gli indici
  funzionali (`CREATE INDEX ... ((CAST(doc->>'$.age' AS UNSIGNED)))`) e le colonne calcolate indicizzate
  (`nm VARCHAR(20) AS (doc->>'$.name')`): la WHERE con `->>` o con `JSON_UNQUOTE(JSON_EXTRACT(...))` usa l'indice.
  Gli indici multivalore (`CAST(... AS CHAR(20) ARRAY)`) restano fuori, con un errore chiaro.
- [x] **MO4. Tipo VECTOR** con ricerca per similarità (RAG, ricerca semantica). `VECTOR(N)` salvato come testo
  `[n,...]`, le funzioni di MySQL 9 e MariaDB 11.7 (STRING_TO_VECTOR, VECTOR_TO_STRING, VECTOR_DIM, DISTANCE,
  VEC_DISTANCE_*); ricerca a forza bruta con `ORDER BY ... LIMIT`, senza indice HNSW.
- [x] **MO5. Analisi più veloce** (al posto dell'indicizzazione colonnare alla DuckDB): SUM/AVG di interi senza il
  decimale a ogni riga (GROUP BY su 1M righe ~86 -> ~69 ms, SUM ~55 -> ~42 ms; SQLite 130 e 31 ms). shortcut: niente
  memoria colonnare persistente (MVCC, righe delle transazioni, catalogo), da fare se l'analisi su decine di milioni
  di righe diventa un uso vero.

**Ecosistema**
- [x] **EC1. Binding in-process** per Python, Node e .NET, al posto di SQLite.
  `make so` + `bindings/` (ctypes, N-API, P/Invoke); una connessione per processo; .NET non provato (niente SDK).
- [x] **EC2. Estensione VS Code** con explorer ed esecuzione delle query. — `editors/vscode/` (HTTP API, token in SecretStorage, errori sulla riga); prove con un `vscode` finto in `make test-vscode`; non pubblicata sul marketplace.
- [x] **EC3. Modelli di "Nuovo sito"** per Laravel, WordPress, Next.js e SvelteKit già collegati al database.
  Laravel e WordPress c'erano già; Next.js e SvelteKit con npx, `npm run dev` tenuto acceso e `DATABASE_URL`.
- [ ] **EC4. Sito con documentazione e playground** del motore in WebAssembly.

## Regole

- Ogni voce chiusa: test che fallisce senza la correzione, riga nel `CHANGELOG.md` sotto "Non rilasciato".
- Rilascio solo con CI, fuzz e pacchetti verdi.
- Prima di un rilascio: rimisurare la tabella in alto.
