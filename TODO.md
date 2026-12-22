# SegVaultDB — Piano: prestazioni, test e ottimizzazione

Riscritto il 2026-12-22, a piano precedente chiuso (tutte le voci fatte o bloccate fuori dal codice). Il piano vecchio
è nella storia di git: `git show 7cd8b1a:TODO.md` (quello ancora prima: `git show 9cd3229:TODO.md`). Ciò che è stato
fatto sta in `CHANGELOG.md`.

Niente funzioni nuove in questo piano: si misura, si toglie peso, si accelera e si prova di più ciò che c'è.

## I punti di forza da difendere

SegVault deve restare **piccolo, leggero, veloce e facile**. Un peggioramento oltre la soglia è un bug.

| Misura | Ultima misura | Soglia | Come si misura |
|---|---|---|---|
| Pacchetto Windows (zip) | 3,50 MB (2026-12-22) | 3,6 MB | `make windows dist check-sizes` |
| `segvault-server` (Linux, strip) | 2,61 MB (2026-12-22) | 2,7 MB | `make check-sizes` |
| `segvault` GUI (Linux, strip) | 4,45 MB (2026-12-22, era 4,54) | 4,5 MB | `make check-sizes` |
| Server a riposo (RSS) | 5,2 MB (2026-12-22) | 8 MB (CI) | `bench/footprint.py` |
| Avvio del server fino a `/readyz` | 5 ms a freddo, 3 ms a caldo (2026-12-22) | 500 ms (CI) | `bench/footprint.py --max-start-ms` |
| GUI fino al primo fotogramma | 320 ms a freddo, 220 ms a caldo (2026-12-22) | 1 s | `bench/footprint.py` (con un display) |
| GUI alla schermata iniziale (RSS) | 17,0 MB (2026-12-22) | 20 MB | `bench/footprint.py` (VmRSS dopo 7 s) |
| Ricerca per chiave, 8 conn. | 178 k q/s (2026-12-22; 1,6× MariaDB il 2026-12-18) | ≥ MariaDB | `make bench-wire` |
| 4 scrittori sulla stessa tabella | 266 k op/s, 2,1× uno (2026-12-22) | ≥ 2× uno | `make bench` (`writers_4`) |
| Copertura delle righe (suite intera) | 86,9 % (51211/58923 righe, 2026-12-22) | ≥ 86,4 % totale, nessun file giù di 5 punti | `make coverage` (T1) |

## 1. Ottimizzazione del peso

- [x] **O1. Icona dell'app in due copie** (2026-12-22, 7cd8b1a): `app_icon.h` era `static` e inclusa da `theme.c` e
      `xlib.c`; ora la definisce solo `fonts_embed.c`. GUI Linux da 4,54 a 4,45 MB.
- [x] **O2. Pacchetto Windows** (2026-12-22): l'ICO conteneva bitmap non compresse (372 KB, collegata in entrambi
      gli `.exe`); ora ogni misura è un PNG (112 KB, Vista e successivi), −260 KB per `.exe` e −90 KB nello zip.
      Lo zip resta 3,50 MB perché AP1, AP4 e Q3 hanno aggiunto codice; la soglia passa a 3,6 MB ed è in
      `make check-sizes` (con gli `.exe` Windows strip). Provato `-ffunction-sections` con `--gc-sections`: peggio
      (la .bss del server diventa .data, 2,58 → 3,26 MB), scartato.
- [x] **O3. Font incorporati (728 KB)** (2026-12-22, deciso di no): ogni glifo è raggiungibile da cmap o da un
      composto, quindi non c'è nulla da togliere senza perdere caratteri. Un sottoinsieme solo latino toglierebbe circa
      380 KB di `glyf` (200 KB nello zip), ma né Xft (`FcConfigAppFontAddDir`) né GDI (`AddFontMemResourceEx`) passano
      a un altro font per un glifo mancante: dati in greco o cirillico nella griglia diventerebbero quadratini. I
      blocchi rari (alfanumerici matematici in JetBrains Mono 8 KB, ebraico in Fira 6 KB) valgono meno di 10 KB
      compressi, non uno strumento nuovo. Le istruzioni di hinting (258 KB) servono al rendering GDI.
- [x] **O4. Memoria statica** (2026-12-22, nessun cambio): `g_ring` del binlog (270 KB in .bss) si scrive solo
      in `lv_publish`, cioè solo se c'è almeno un ascoltatore SSE (`g_live_n > 0`), e solo le pagine degli slot
      usati. Senza query reattive aperte le pagine restano vergini e non contano nella RSS.

## 2. Test

- [x] **T1. `make coverage` sulla suite intera** (2026-12-22): build `-O0 --coverage -DSV_COVERAGE` in `build-cov/`,
      tutti i test di `make test` (~9 min), gcov JSON fuso da `tools/coverage.py`; baseline per file in
      `tools/coverage_baseline.json` (`make coverage-baseline`), `--check` fallisce sotto il totale − 0,5 punti e
      segnala i file giù di 5; `--missed src/x.c` elenca le righe mai eseguite.
- [x] **T2. Buchi di copertura** (2026-12-22, suite intera 86,9 -> 88,0 %): `server/main.c` 60 -> 78 %, `cgi.c` 77 -> 88 %,
      `resp.c` 79 -> 96 %, `procs.c` 80 -> 91 %, `eval_mysql.c` 82 -> 95 %, `tls.c` 83 -> 85 %, `fastcgi.c` 84 -> 87 %,
      `eval_date.c` 86 -> 99,7 %, `infoschema.c` 88 -> 98,6 %; trovato e corretto DATE_ADD con frazioni/MICROSECOND.
      Il resto di `main.c` e `fastcgi.c` gira nei figli dopo `fork()`, che gcov non conta (la GUI si prova a mano).
- [x] **T3. Tempo della suite** (2026-12-22, -O2): `test_parallel` 47 -> 1,2 s (era un bug: un join a tre con limite
      di 150 ms si fermava dopo ~46 s, il controllo di annullamento contava le chiamate e non le righe provate; ora
      la prova misura anche il tempo), `test_durability` 61 -> 39 s (figlio senza core dump, i controlli dopo il
      taglio di corrente in una query per tabella), `test_web` 42 -> 26 s (le due prove slowloris in thread, in
      parallelo al resto). `test_sessions` 23 s resta: sono finestre di stress e attese di lock volute (1,5 s e
      300 ms). `test_sql` 14 s: 11 s sono i join da 10,58 milioni di combinazioni di P1.14, voluti; il RIGHT/FULL
      JOIN su `jx1.id + 4000` (842 ms per 4600 x 4600 righe, ciclo annidato) passa a R2.
- [x] **T4. Controlli di tempo fragili**: il controllo "4 letture in parallelo" di `test_server` confrontava già con
      una lettura sola nello stesso processo; fallisce solo con `--coverage` (4384 ms contro 302 ms, peggio che in serie)
      perché i contatori gcov, condivisi e non atomici, rimbalzano fra i core. `make coverage` compila con
      `-DSV_COVERAGE` e lì il controllo si salta (così anche "8 lettori" di `test_parallel`; `test_textbox` a -O0
      allarga la soglia per tasto da 40 a 400 ms); TSan e ASan passano (CI).
- [x] **T5. Sanitizer su più test** (2026-12-22): `make test-asan` (CI a ogni push) passava già 30 test, fra cui
      web, sessions, durability con `-DSV_FAULT_INJECTION`, php, redis, tls e h2; mancava solo `test_binlog_rows`,
      ora aggiunto. Tutti puliti sotto ASan + UBSan in locale.
- [x] **T6. Fuzz**: chiusa senza cambi: nessun bersaglio parte da zero. Ogni bersaglio di `tests/fuzz/fuzz.c` ha
      i suoi seed validi nel codice (liste di testo per sql, json, http, …; un input binario costruito dal motore per
      page, catalog, wal, binlog, login, h2, fcgi, mycmd), quindi una cartella `corpus/` ripeterebbe gli stessi input.

## 3. Prestazioni

- [x] **R1. Rimisurare la tabella in alto** (2026-12-22, SegVault 2.1.1 contro SQLite 3.55.0): `make bench` tutto
      entro la soglia di `bench/baseline.json`; `make bench-wire` point_32 232k q/s; tabella aggiornata. Da sapere:
      con `BENCH_DIR` su tmpfs fsync non costa nulla e SQLite guadagna molto più di SegVault (9 scenari "lenti"
      falsi): il confronto con la baseline va fatto su disco, nella cartella predefinita `build-bench/`.
      Sotto SQLite restano: `rollback` 0,50×, `bulk_load` 0,57×, `cold_lookup` 0,76×, `range_scan` 0,84×,
      `readers_16` 0,92× (vedi R4-R7).
- [x] **R2. Profilo dei benchmark**: build con `-pg` (perf e valgrind non ci sono), le tre funzioni più care di
      `bench_suite` e del filo; correggere ciò che si può senza cambiare il formato su disco.
      Fatto: hash join su "colonna = espressione" (842 -> <1 ms), `one_line` fuori da `conn_mx` (point_32
      206k -> 237k q/s). Resta per il prossimo piano: `bulk_load` spalmato tra parser e AST (`ast_expr_free`
      9,9%, `bind_expr` 7,6%: serve un'arena per l'AST), `readers_16` frenato dal lock sulle letture
      (architettura), `lexer_tokenize` e `sv_strlcpy` (26M chiamate da `ident_is`/`match`). Il 10% di
      `topg_compact` nel filo era gprof che attribuiva male la scansione di `COUNT(*)`.
- [x] **R3. Tempo di avvio** (2026-12-22): `bench/footprint.py` aspetta `/api/v1/readyz` 200 (non solo la porta
      MySQL) e misura la GUI fino al primo fotogramma (comando `shot` di `SEGVAULT_UI_SCRIPT`), a freddo e a caldo,
      più la RSS a riposo senza script. `--max-start-ms 500` in CI fa fallire se il server ci mette di più; soglie
      nella tabella.

Richiesta dell'utente (2026-12-22): migliorare gli scenari di `make bench` dove SegVault è sotto SQLite.

- [x] **R4. `rollback`** (41,8k contro 82,9k rollback/s, 0,50×): BEGIN, 10 INSERT, ROLLBACK sul database caricato.
      Fatto: dopo ROLLBACK `tx_id` è già 0 e `exec_one_in` lo trattava come una scrittura in autocommit (una
      write del log per ROLLBACK); ora i CLR e l'ABORT restano nel buffer (dopo un crash il recupero annulla comunque
      la transazione). L'annullamento legge il buffer in prestito invece di copiarlo tutto in `tail` (con il buffer
      che cresceva verso 1 MiB la copia costava più della write). 41,8k -> 63,3k rollback/s (0,71× contro 89,8k);
      il resto è sparso (parser 15%, `mi_on_insert` 13%, lock di riga 7%): il parser si accorcia con R5.
- [x] **R5. `bulk_load`** (698k contro 1,23M righe/s, 0,57×): INSERT a blocchi di 500 righe in una transazione;
      dal profilo di R2 il tempo va in parser e AST (`ast_expr_free`, `bind_expr`, `lexer_tokenize`).
      Fatto: i letterali di VALUES vengono da blocchi del nodo INSERT (una calloc per blocco invece che per valore,
      liberati insieme al nodo); la mappa dei duplicati del lotto in `validate_inserts` nasce già della misura giusta
      con le chiavi in un'arena; `narrow_int_bounds` esce subito per `INT`. 711k -> 830k righe/s (0,66× contro
      1,25M, A/B sulla stessa macchina). Restano: il memset di 784 byte per letterale (~4%), `tuple_key` calcolata
      tre volte per riga (`validate_inserts`, `mi_add_tuple`, `ij_note`, ~6%), il lexer (per token, non si toglie)
      e il checkpoint dentro la transazione (I/O).
- [x] **R6. `readers_16`** (2,35M contro 2,54M op/s, 0,92×): 16 lettori per chiave, ognuno con la sua connessione.
      Fatto: ogni lettura allocava 179 KB (buffer di testo da 4-16 KB, blocchi d'arena da 64 KB, il nodo da 3 KB
      azzerato per ogni SELECT): ora i buffer partono da 1 KB e raddoppiano, l'arena da 1 KB fino a 64 KB, il SELECT
      salta il nodo. 40 KB per lettura; A/B: `readers_16` 2,51M -> 2,70M (0,94× -> 1,02×), `point_lookup`
      240k -> 257k. Resta la LockSet da 22 KB allocata per lettura (un `_Thread_local` dava solo +1-2%).
- [x] **R7. `cold_lookup`** (67k contro 88k/s, 0,76×): prima ricerca per chiave dopo aver riaperto il database.
      Il bench ne faceva 5: la prima del processo (codice mai eseguito, page fault) costava 20-33 µs contro 12 µs
      a regime e il dato oscillava del 10%, ora sono 200. A regime il divario è 12,3 contro 11,1 µs, sparso fra
      molte funzioni (`plan_load` e `tree_probe` le più grandi). Fatto: `tkey_enc` costruisce la chiave dell'albero
      senza `snprintf`. A/B su 200 riaperture: 86k -> 90k (0,89× -> 0,93×). Restano: caricare la radice della PK
      all'apertura della tabella; scartati il prefetch di tutto l'albero, un riscaldamento sincrono e il salvataggio
      del buffer pool.

## 4. Designer dello schema (`src/widgets/schema_view.c`, `sm_auto_layout`)

Richiesta dell'utente (2026-12-22): con schemi più grandi di qualche tabella i diagrammi non si leggono più.

- [x] **DS1. UML: relazioni più chiare.** Oggi una linea dritta tra i centri, una freccia aperta e `*` / `1` /
      `0..1` agli estremi. Serve:
      - la cardinalità completa da tutte e due le parti (`1`, `0..1`, `1..*`, `0..*`), sempre leggibile e mai sopra
        un'altra linea o una classe;
      - il nome del vincolo (o della colonna FK) a metà linea;
      - la freccia che parte dalla colonna FK e arriva alla PK riferita;
      - un aspetto diverso per le relazioni identificanti (la FK fa parte della PK) e per l'1:1.
      Fatto: tratti ortogonali dalla riga della colonna FK alla riga della colonna riferita (a Z nel corridoio,
      a C a destra se le classi sono una sopra l'altra, con isteresi), `0..*` / `0..1` / `1`, nome del vincolo
      sul tratto verticale, rombo pieno se la FK sta tutta nella PK della figlia; prove in `test_schema_view`.
- [x] **DS2. ER: percorsi che non si incrociano.** Oggi i percorsi ortogonali a Z o a C non vedono le altre entità
      né le altre relazioni: le linee passano sopra i blocchi e si sovrappongono. Serve un instradamento su griglia
      (A* a costo di curve e incroci) che giri attorno alle entità, ai loro attributi e ai rombi. Le linee parallele
      devono stare in corsie separate, e un salto (ponte) deve segnare dove due linee si incrociano. Il calcolo va
      rifatto quando si sposta una tabella, ma solo per le relazioni toccate.
      Fatto: `src/widgets/er_route.c`, A* su una griglia irregolare (curva 40, incrocio 60, sovrapposizione 150)
      che gira attorno a entità, attributi e rombi, con corsie a 8 px dai percorsi già fatti; il percorso si stira
      con le tabelle finché resta valido, si rifà solo per le relazioni toccate, con 10 ms a fotogramma (il resto
      arriva nei fotogrammi dopo); ponti a mezzo cerchio sui tratti orizzontali. Se il router non trova una strada
      resta la Z/C. Nel layout di prova da 302 tabelle trova il 58% dei percorsi: il resto va con DS3.
- [x] **DS3. Disposizione automatica senza sovrapposizioni.** `Arrange` e le nuove tabelle non devono mai mettere
      un blocco sopra un altro: va contato tutto il riquadro, cioè entità, attributi, rombi ed etichette. La
      disposizione va fatta a strati (Sugiyama: genitori sopra, figli sotto, ordine che riduce gli incroci), con le
      componenti separate affiancate. Se si trascina una tabella sopra un'altra, la tabella sotto deve spostarsi.
      Fatto: `sm_auto_layout` divide lo schema in componenti connesse (union-find), le affianca dalla più grande
      e mette le tabelle isolate in colonne in fondo; dentro una componente gli strati restano per livello con
      ordine baricentrico. Gli strati vanno da sinistra a destra (genitori a sinistra), non dall'alto in basso:
      il router aggancia le linee ai lati sinistro e destro delle entità. `sm_resolve_overlaps` spinge in basso
      ogni riquadro intero che ne tocca un altro, dopo un trascinamento (la tabella trascinata resta ferma) e
      a ogni cambio di misure (ER/UML, colonne nuove). Prove in test_schema_model e, sullo schema da 302
      tabelle, in test_schema_view: 0 sovrapposizioni e genitori a sinistra dopo Arrange in ER e in UML.
      shortcut: un solo giro di baricentri, più giri se DS4 mostra troppi incroci.
- [x] **DS4. Schemi grandi.** Ci vuole una prova con 30–60 tabelle (WordPress, Magento, uno schema finto a stella e
      uno a catena). Il test deve contare le sovrapposizioni tra blocchi e gli incroci linea/blocco, e controllare
      che restino a 0 dopo `Arrange` in ER e in UML, senza far peggiorare i tempi di disegno. Se servono, si
      aggiungono un filtro "evidenzia le relazioni della tabella selezionata" e una mini-mappa.
      Fatto: test_schema_view prova WordPress (12 tabelle), Magento (45), stella (41) e catena (50) in ER e
      UML dopo `Arrange`: 0 sovrapposizioni, 0 linee sopra una tabella, tutte le relazioni dal router,
      0,13–0,68 ms a fotogramma. In UML le linee ora passano dal router (porte alla riga della colonna, ponti
      sugli incroci) invece della Z che ignorava le tabelle; in ER un rombo sopra l'uscita di una porta non fa
      più da ostacolo, e se il router fallisce si riprova senza rombi. ER_ROUTE_MAX da 16 a 32 punti.
      Costo: l'instradamento a freddo delle 601 relazioni del test da 302 tabelle sale da ~2,7 s a ~4,1 s
      (ripetizioni sui fallimenti; resta spalmato a 10 ms per fotogramma). Filtro e mini-mappa non servivano.

## 5. Pagina "Impara" per gli esercizi (`src/app/db_tools.c`, `dbt_grade`, `dbt_seal`)

Richiesta dell'utente (2026-12-22): rivedere la correzione degli esercizi, in un fork o in una pagina dell'app
fatta per imparare. Scelta: una pagina nell'app, non un fork. Un fork copia motore e GUI, e ogni correzione del
motore o di sicurezza andrebbe portata due volte, con due rilasci. La parte didattica è qualche centinaio di
righe sopra lo stesso motore; un'impostazione la nasconde a chi usa SegVault come server. Se un giorno serve un
nome a parte, basta un secondo eseguibile dallo stesso repository (`segvault-learn`), senza fork.

Prima di IM1: *Grade exercises* e *Copy exercises for students* sono voci del menu Query che lavorano sullo script
nell'editor (`-- @exercise`, `-- @expect`, `-- @hash`). Si corregge solo un SELECT per esercizio, confrontando
l'impronta del risultato. L'esito dice solo quante righe o colonne non tornano. Un compito sigillato funziona solo
sugli stessi dati. Non c'è avanzamento salvato, e gli esempi in `examples/` non usano i marcatori.

- [x] **IM1. La pagina.** Una nuova pagina accanto a Server e Database. A sinistra gli esercizi del corso (fatto,
      sbagliato, da fare). A destra il testo, l'editor della risposta e *Verifica*, con il proprio risultato
      accanto a quello atteso. *Spiega passo passo* (`dbt_plan_steps`) e *Chiedi all'assistente* stanno sulla
      risposta. L'avanzamento si salva per corso nella cartella dei dati.
      Fatto: la pagina (terza scheda dell'editor), il menu Learn (Alt+L), Check, Explain e Ask sulla risposta, la
      risposta che torna nell'editor (`textbox_sync_typed`), l'avanzamento in `learn_<corso>.txt` nella cartella
      dei dati (`dbt_progress_save`/`dbt_progress_load`, torna solo se la risposta è la stessa). Limite: la chiave
      del corso sono i titoli, aggiungere un esercizio fa ripartire il corso; una chiave stabile servirà se i corsi cambiano mentre li si fa.
- [x] **IM2. Correzione che spiega.** Invece della sola impronta, si confrontano i risultati e si mostrano le
      righe mancanti e quelle in più (le prime 20). Si dicono anche le colonne mancanti o con il nome diverso, e
      l'ordine sbagliato solo se l'atteso ha `ORDER BY`. Un suggerimento (`-- @hint`) compare dopo il secondo
      tentativo sbagliato.
- [x] **IM3. Esercizi su INSERT, UPDATE, DELETE e DDL.** Ogni tentativo gira su una copia del database che poi si
      butta, e si corregge con una query sullo stato finale (`-- @check SELECT …`).
- [x] **IM4. Compiti sigillati più robusti.** Il sigillo salva anche un'impronta dei dati di partenza: se i dati
      dello studente sono diversi, l'esito dice "dati diversi da quelli del compito" e non "sbagliato".
- [x] **IM5. Primo corso.** Si portano i 36 esercizi di `examples/02_query_bd1.sql` ai marcatori, poi quelli su
      vincoli (`03_vincoli.sql`) e transazioni (`05_bd2_transazioni_trigger.sql`). Il formato resta lo script di
      oggi, senza un formato nuovo.
- [x] **IM6. Test.** `test_db_tools` copre le righe mancanti e in più, i suggerimenti, la copia che si butta, il
      sigillo con dati diversi e l'avanzamento salvato. Un test della pagina è fatto come quelli dei widget.

## 5b. Assistente collegabile

- [x] **AS1. Assistente scelto nelle Impostazioni.** Una sezione "Assistant" con il fornitore (Claude oppure
      "OpenAI-compatible", cioè `/v1/chat/completions`: Ollama, LM Studio, llama.cpp, vLLM, colibri con Qwen4 35B
      se espone quell'indirizzo), l'indirizzo, il modello e la chiave. Claude funziona con la chiave o con il login
      `ant auth login`; per un modello locale la chiave non serve. La chiave sta in un file 0600 a parte, mai in
      `settings.ini` né nella riga di comando. "Test connection" manda una domanda minima e dice com'è andata.
      Test con un curl finto, nessuna chiamata vera.

      Fatto: Impostazioni > Assistant con fornitore (Non collegato, Claude con chiave API, Claude con
      `ant auth login`, Locale / compatibile OpenAI), modello, indirizzo e chiave; nessun modello prestabilito:
      "Ask the assistant" senza fornitore apre le Impostazioni. Le righe di testo si scrivono nella barra in basso
      (la chiave nascosta). La chiave sta in `assistant.key` (0600) accanto a `settings.ini`, tolta quando si
      svuota. Le risposte OpenAI saltano i blocchi `<think>`. Prove in test_devtools (curl finto, niente
      ripiego sull'ambiente) e nel nuovo test_settings. Rimandato: il bottone "Test connection".

- [x] **AS2. Chat laterale dell'assistente.** Un pannello a destra, apribile dal menu e con una scorciatoia,
  dove si chiede di tutto in una conversazione a più turni (la cronologia resta finché non si svuota). A ogni
  domanda l'assistente riceve il contesto della finestra: la query nell'editor e la selezione, lo schema e le
  tabelle aperte nel designer (ER/UML), l'esercizio della pagina Learn con l'ultimo esito, e lo stato del
  server (servizi accesi, porte, ultimi errori del log). Le risposte con SQL hanno "Inserisci nell'editor".
  Usa il fornitore di AS1. Prove con il curl finto: contesto presente nel corpo, più turni, nessuna chiave
  nei file temporanei.
  Fatto: `src/widgets/window_chat.c`, pannello a destra (Ctrl+Shift+A, menu Query e Learn), fino a 40 turni
  (oltre si scartano i più vecchi), Svuota; contesto con editor e selezione, tabella e schema del designer,
  `learn_view_context` (mai la query attesa) e `server_panel_context` (porte, ultimo errore, richieste fallite;
  mai token, password o link admin); "Inserisci nell'editor" sul primo blocco SQL, mai eseguito. Senza
  fornitore manda a Impostazioni > Assistant. Prove in test_devtools e test_learn_view.

## 6. Bloccate o rimandate (dal piano precedente)

- [~] **P5. Prova di scala da 8 ore con 100 milioni di righe**: serve una macchina dedicata (30 minuti con 22 SIGKILL
      e 0 violazioni già fatti con `bench/soak.c`).
- [ ] **D1. Eseguibili firmati, SBOM, provenienza**: l'utente compra il certificato; poi la pipeline.
- [ ] **D2. Aggiornamenti di motore, GUI e runtime PHP**: dopo D1.
- [ ] **D3. macOS**: prima il server, poi la GUI.
- [~] **Q1. Audit riga per riga**: `parser.c` ed `executor.c` si rileggono quando si toccano.
- [ ] **Q2. Handle al motore invece del singleton**: serve solo per più motori nello stesso processo.
- [ ] **Q5. U5 provato con pkexec e UAC veri** (la CI li simula).
- [ ] **EC4. Sito con documentazione e playground in WebAssembly**: serve emsdk, da scaricare col permesso dell'utente.
- Pubblicazione su AUR, winget-pkgs e Scoop: con gli account dell'utente.

## Regole

- Ogni voce chiusa: misura o test che mostra la differenza, riga nel `CHANGELOG.md` sotto "Non rilasciato".
- Rilascio solo con CI, fuzz e pacchetti verdi.
- Prima di un rilascio: rimisurare la tabella in alto.
