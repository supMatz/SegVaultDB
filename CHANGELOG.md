# Changelog

## Non rilasciato

- Nuovo sito: le descrizioni dei tipi di sito restano dentro le schede (prima l'ultima riga usciva dal bordo), ora su due colonne; nelle finestre basse le schede non coprono più Indietro e Avanti. In italiano sono tradotti anche i titoli dei tipi, i nomi dei passi e le descrizioni di Laravel e Drupal.
- `make bench` (C6): il riferimento è rifatto sul codice attuale, era quello della 1.8.1.
- Transazioni annullate più veloci (C4): dopo una transazione grande la tabella delle pagine con modifiche aperte si libera invece di essere azzerata per intero a ogni fine di transazione, e i record di annullamento piccoli non chiedono memoria; BEGIN, INSERT di 10 righe e ROLLBACK circa +10 %, da 0,82× a 0,93× SQLite.
- INSERT di molte righe ancora più veloce (C3, seconda parte): ogni riga è un blocco di memoria solo invece di due e i valori letterali saltano i passaggi che servono solo alle espressioni; bulk_load circa +5 %, 0,86× SQLite.
- INSERT di molte righe più veloce (C3, prima parte): il lexer copia ogni parola una volta sola, le chiavi intere crescenti oltre il massimo dell'indice non si cercano una per una tra i duplicati, i nomi si confrontano dalla prima lettera; bulk_load circa +12 % (da 0,73× a 0,81× SQLite).
- SELECT su intervalli più veloci (C2): in una SELECT di sole colonne su una tabella le righe lette vanno direttamente nel risultato; 1000 righe per chiave da circa 121 a 53 µs (1.8.1: 117 µs), range_scan 1,83× SQLite (era 0,85×).
- Ricerca preparata più veloce (C1): i nomi si confrontano prima sulla prima lettera e l'orologio di ogni SELECT si legge solo per EXPLAIN ANALYZE; una ricerca per chiave da circa 2170 a 1980 ns, sotto la 1.8.1 (2050 ns).
- Pannelli: Explorer e l'assistente si spostano trascinandone l'intestazione (o la linguetta) su uno dei quattro lati; durante il trascinamento si vedono le zone e lo spazio che il pannello occuperà, Esc annulla. Due pannelli sullo stesso lato diventano linguette, ogni lato si ridimensiona dal suo bordo interno. Le stesse scelte stanno in Impostazioni → Layout; View → Reset layout rimette tutto com'era.
- Impostazioni → Disposizione: le misure dei lati cambiano di 10 px per clic, non più di 1; la descrizione di Explorer non dice più «a sinistra», visto che il pannello può stare su ogni lato.
- Barra: le scritte Server e Database sono centrate in verticale nel selettore.
- Barra: icona della chat all'estrema destra della toolbar, apre e chiude l'assistente (Ctrl+Shift+A).
- Learn: non è più una linguetta accanto a SQL | Designer; si accende e spegne dal menu Learn → Learn mode.
- Editor: minimappa a destra attivabile da Impostazioni → Editor → Minimap; clic o trascinamento per spostarsi.
- Editor: barre di scorrimento piene, verticale e orizzontale, che compaiono solo quando il testo esce dalla vista; la barra verticale non copre più il testo.
- Pannello server: il «+» della scheda «New site» è centrato nel cerchio (prima stava un po' più in alto); il suggerimento di «Admin pages» si apre sotto il pulsante invece di finire sotto la barra dei menu; il selettore Server | Database è un po' più alto (24 px, come i menu); il pallino delle modifiche non salvate accanto al nome del file si vede (prima compariva un quadratino).
- Barra degli strumenti: con la finestra stretta il selettore del tema lascia spazio tra il pallino e la freccetta, che prima si toccavano.
- Barra degli strumenti: con la finestra stretta (sotto i 915 px circa) il selettore del tema e la pillola del database coprivano gli ultimi pulsanti («Fmt» e rollback); ora alla larghezza minima la barra parte subito dopo il nome e il badge della versione si nasconde.
- Chat: più spazio sotto «Invio per mandare», che prima toccava quasi il bordo in fondo.
- Eseguibili Linux più piccoli (O1): senza tabelle di unwind, che il codice non usa; GUI da 4,33 a 4,08 MiB, segvault-server da 2,49 a 2,31 MiB.
- Chat: la larghezza scelta trascinando il bordo resta dopo il riavvio (`side_right` in settings.ini).
- Test: il markdown della chat (`chat_md`) ha un file e un test propri (`test_chat_md`): altezza misurata uguale a quella disegnata, codice lungo a capo senza spezzare i caratteri UTF-8, titoli, elenchi, blocchi non chiusi.
- Transazioni annullate più veloci (B7): BEGIN, COMMIT e ROLLBACK scritti da soli si analizzano una volta sola, e il diario degli indici e i lock di riga non chiedono memoria a ogni riga; BEGIN, INSERT di 10 righe e ROLLBACK circa +8 %.
- ROLLBACK: il conteggio delle righe dopo l'annullamento cerca ogni tabella nel catalogo una volta sola, non a ogni riga (rollback circa +2%).
- SELECT su intervalli più veloci (B8): in una SELECT semplice su una sola tabella i testi delle colonne non si copiano una seconda volta; range_scan da circa 7,1–7,9 a 8,1 milioni di righe/s.
- Prima ricerca dopo l'avvio più veloce (B6): all'apertura entra in cache la radice di ogni indice su disco (al massimo 64); cold_lookup da circa 90,6 K a 95–99 K ricerche/s (SQLite 89–95 K), cold_start invariato.
- Letture (B5): la struttura dei lock di uno statement (22 KB) viene da uno slot del thread invece di un malloc a ogni statement; readers_16 invariato entro il rumore (circa 2,5 milioni di letture/s).
- Caricamenti in blocco (B3): la chiave di ogni indice si calcola una volta per riga inserita o aggiornata invece di due; bulk_load circa +1%.
- Caricamenti in blocco un po' più veloci (B2): i valori di un INSERT non azzerano più circa 700 byte di nomi inutilizzati per ogni valore (le stringhe di ASTExpr sono in fondo alla struttura); bulk_load da circa 845 a 860 mila righe/s.
- Test: `multi read` non dipende più dai tempi della macchina (T6); le prime cessioni mancate delle letture si contano per motivo (`db_reader_skips`).
- Letture lunghe (T7): anche dopo la scansione (join, raggruppamenti, subquery correlate, DISTINCT, chiavi di ordinamento) una SELECT lascia passare gli scrittori e si ferma al tempo massimo; prima una lettura di 0,3 s li bloccava per tutta la durata, ora 2–3 ms.
- `bench/footprint.py` misura la memoria della GUI con la chat aperta (17,4 MB); la CI fallisce sopra 20 MB (`--max-chat-rss-mb`, O2).
- Test: la chat dell'assistente si prova a schermo leggendo i pixel (`make test-chat`, T2); in CI un job a parte fa 10 minuti di carico misto con SIGKILL (T5).
- `--install-service`: una ventina di opzioni (`--synchronous`, `--max-connections`, `--cache-size`, `--replica-of`, `--site-proc`, `--share`, la posta, la cache Redis…) facevano prendere il loro valore per la cartella dati; ora il servizio parte con le stesse opzioni e la stessa cartella. Un test confronta l'elenco con le opzioni del server.
- `--install-service`: il servizio riceve anche le password e i percorsi che il server legge dall'ambiente (`SEGVAULT_ROOT_PASSWORD`, `SEGVAULT_REPLICA_PASSWORD`, `SEGVAULT_MAIL_RELAY_PASSWORD`, i relativi `_FILE`, `SEGVAULT_PHP_DIR`…); un `$` negli argomenti resta com'è; `--import` e `--dump` sono rifiutati, perché si ripeterebbero a ogni accesso.
- `--install-service` su macOS: il percorso del programma si trova (prima si cercava in `/proc`, che lì non c'è).
- Editor, formattazione dell'SQL: non rompe più virgolette raddoppiate, commenti `#`, `'utente'@'host'`, `x'41'`, `1e-5`, `->`, `->>`, `::`, `:=`, etichette, `!` e `~`, né `LEFT(`, `RIGHT(` e `VALUES(`.
- Campi di testo: un incollato più lungo del campo non si taglia più a metà di un carattere accentato.

## 2.2.0 — 2026-12-22

- Chat dell'assistente più pulita: il pannello si allarga o si stringe trascinando il bordo sinistro (fino al
  70% della finestra), le risposte occupano tutta la larghezza senza fumetto, le domande stanno in un fumetto a
  destra; parole lunghe e righe di codice vanno a capo invece di uscire dal bordo (anche in tutto il resto
  dell'interfaccia che usa `ui_text_wrap`); i puntini di attesa ondeggiano in modo fluido (~25 fotogrammi al
  secondo).
- Chat dell'assistente: risposte più leggibili (blocchi di codice scuri con l'SQL colorato e l'etichetta del
  linguaggio, titoli, elenchi puntati, nomi "Tu"/"Assistente" sopra i fumetti). La risposta arriva in un thread:
  l'app resta usabile, al posto dell'attesa "un'altra sessione potrebbe tenere un lock" compaiono tre puntini
  animati. "Ask the assistant" e "Spiega la query" di Learn rispondono nella chat laterale (l'SQL entra nell'editor
  con "Inserisci nell'editor", mai eseguito).

- Assistente: un server compatibile OpenAI indicato solo come host:porta (es. `http://127.0.0.1:8000`) riceve
  le richieste su `/v1`. Se il modello non esiste, l'errore elenca i modelli che il server offre.
- Chat dell'assistente (AS2): pannello a destra con Ctrl+Shift+A o dai menu Query e Learn, conversazione a più
  turni finché non si svuota. A ogni domanda il modello riceve la query e la selezione dell'editor, lo schema del
  designer, l'esercizio di Learn con l'ultimo esito e lo stato del server (mai token, password o soluzioni).
  Le risposte con SQL hanno "Inserisci nell'editor". Senza un modello collegato rimanda alle Impostazioni.
- Assistente (AS1): in Impostazioni > Assistant si collega un modello locale o compatibile OpenAI (Ollama,
  LM Studio, llama.cpp, vLLM, colibri), oppure Claude con una chiave API o con `ant auth login`. Nessun modello è
  prestabilito. La chiave resta in `assistant.key`, leggibile solo dal proprietario, mai in `settings.ini`.
- Designer (DS4): in UML le relazioni girano attorno alle tabelle come in ER, con i ponti sugli incroci;
  in ER le tabelle molto referenziate non restano più murate dai rombi. Provato su schemi da 12 a 50 tabelle
  (WordPress, Magento, stella, catena): nessun blocco sovrapposto e nessuna linea sopra una tabella.
- Designer (DS3): Arrange affianca le parti scollegate dello schema dalla più grande, con le tabelle isolate
  in fondo, e nessun blocco ne copre un altro: lasciando una tabella sopra un'altra, quella sotto scende, e
  lo stesso accade quando il passaggio ER/UML cambia le misure dei blocchi.
- Designer ER (DS2): le linee delle relazioni girano attorno alle entità, ai loro attributi e ai rombi
  (A* su griglia, a costo di curve e incroci), le linee parallele stanno in corsie separate e un salto a mezzo
  cerchio segna dove due linee si incrociano. Spostando una tabella si rifanno solo le relazioni toccate, e
  un fotogramma ne rifà al più per 10 ms. Dove non c'è strada resta il percorso a Z o a C di prima.
- Test della pagina Learn (IM6): `test_learn_view` scrive una risposta nella casella e la ritrova nello
  script e nell'editor, la corregge sbagliata (righe in più e mancanti, suggerimento solo dal secondo errore)
  e giusta con il bottone Verifica, e ritrova gli esiti salvati in una pagina nuova con lo stesso corso.
- Primi corsi nella pagina Learn (IM5): `examples/02_query_bd1.sql` (36 esercizi di query),
  `03_vincoli.sql` (6 esercizi su vincoli, azioni referenziali e `DEFAULT`, corretti su una copia) e
  `05_bd2_transazioni_trigger.sql` (3 esercizi su transazioni, `SAVEPOINT` e trigger) sono nel formato a
  marcatori; `test_examples` sigilla ogni corso e corregge ogni soluzione.
- Compiti sigillati più robusti (IM4): il sigillo scrive prima del primo esercizio una riga
  `-- @data <impronta> <tabella>` per ogni tabella del database (tutte: un elenco parziale suggerirebbe la
  soluzione; risigillare le rimpiazza). Se la risposta è sbagliata e una tabella è cambiata o manca (una
  tabella in più non conta), l'esito è "dati diversi" con il nome della tabella, neutro nella pagina
  Learn; nel voto non è corretto, così cambiare i dati non alza il voto. Con la risposta giusta o un
  errore i dati non si rileggono.
- Esercizi su INSERT, UPDATE, DELETE e DDL (IM3): `-- @check SELECT …` sotto gli `-- @expect` (anche più
  righe, una istruzione per riga) corregge sullo stato finale. L'atteso e la risposta girano ciascuno su
  una copia del database (`_svlearn_tmp`, scritta in una cartella temporanea privata) che poi si butta: i
  dati veri non cambiano, nemmeno con un DDL che altrimenti confermerebbe la transazione. Nella risposta
  sono rifiutati gli altri database, `CREATE`/`DROP DATABASE` e utenti (anche dentro una procedura),
  `GRANT` e `SET @@…`; con una transazione aperta l'esercizio non si corregge e lo dice. La copia sigillata
  per gli studenti tiene il `@check`.
- Correzione che spiega (IM2): una risposta sbagliata non dice più solo "valori diversi", ma le colonne
  mancanti o con il nome diverso, quante righe mancano e quante sono in più, e l'ordine sbagliato solo se la
  query attesa ha `ORDER BY` (vale anche per *Grade exercises*). Nella pagina Learn la tabella di destra
  diventa *Differences*: le prime 20 righe mancanti e in più, ognuna segnata. Un `-- @hint testo` sotto
  `@exercise` compare dal secondo tentativo sbagliato e resta nella copia per gli studenti.
- Pagina Learn (IM1): una terza scheda dell'editor accanto a SQL editor e Designer, e un menu Learn
  (Alt+L) con *Explain step by step* (il piano dell'istruzione sotto il cursore), *Ask the assistant*, *Open the
  Learn page*, *Grade exercises*, *Copy exercises for students* e i corsi di esempio. La pagina mostra a sinistra
  gli esercizi dello script (`-- @exercise`) con l'esito (fatto, sbagliato, da fare); a destra la consegna, la
  risposta, *Check*, *Explain step by step* e *Ask the assistant*, con il proprio risultato accanto a quello
  atteso. La risposta è la stessa dello script: ogni modifica torna nell'editor come una scrittura a mano, con un
  solo passo da annullare per le scritture vicine. Gli esiti si salvano per corso nella cartella dei dati
  (`learn_<impronta dei titoli>.txt`, una riga per esercizio corretto) e tornano alla riapertura finché la
  risposta è la stessa; cambiare un titolo o aggiungere un esercizio fa ripartire il corso.
- Pagine admin: l'accesso da browser funziona anche su HTTPS. Il modulo "Sign in" rispondeva sempre "Sign in from
  the SegVault page" perché le pagine mandavano `Referrer-Policy: no-referrer` e il browser inviava il modulo con
  `Origin: null`; ora la regola è `same-origin`. Il link HTTPS della dashboard http (`/.segvault/https`) fa entrare
  direttamente nelle pagine HTTPS con un link monouso: il cookie http là non vale, perché per il browser http e https
  sono siti diversi. Dopo quel salto l'accesso risponde con una pagina che si ricarica da sé invece del 303, così
  Chrome manda il cookie `SameSite=Strict` appena impostato.

- Pagina Server: "Admin pages" non è più spento a server fermo. Il clic avvia il server e poi apre nel browser il
  link di accesso monouso; se il server non parte, il motivo resta nella colonna a sinistra. Lo stesso vale per
  Server > Admin dashboard e per i link della colonna. "Copy address" resta spento finché il server non è avviato,
  perché porta e prefisso si conoscono solo dopo l'avvio; passandoci sopra col mouse lo spiega un suggerimento.
- La prima ricerca per chiave dopo aver riaperto il database non passa più da `snprintf` per costruire la chiave
  dell'albero su disco: da 86k a 90k ricerche al secondo (0,89× -> 0,93× SQLite, 200 riaperture). Il bench
  `cold_start` / `cold_lookup` ora fa 200 riaperture invece di 5: con 5 la prima del processo, col codice mai
  eseguito, pesava un quinto del totale e il dato oscillava del 10%.
- Le letture allocano molta meno memoria: i buffer dei risultati e le arene partono piccoli e raddoppiano invece di
  nascere da 16-64 KB, e un SELECT non crea più il nodo del comando da 3 KB. Da 179 KB a 40 KB per lettura; 16
  lettori in parallelo: da 2,51M a 2,70M letture al secondo, una lettura per chiave da 240k a 257k al secondo.
- INSERT con molte righe in VALUES: i letterali vengono allocati a blocchi insieme al comando invece che uno per
  volta, e il controllo dei duplicati nel lotto non ricostruisce più la sua tabella mentre cresce. Blocchi di 500
  righe in una transazione: da 711k a 830k righe al secondo.
- ROLLBACK non scrive più il log: i suoi record di annullamento restano nel buffer, perché dopo un crash il recupero
  annulla comunque la transazione; l'annullamento legge il buffer senza copiarlo. BEGIN, INSERT di 10 righe e
  ROLLBACK: da 41,8k a 63,3k cicli al secondo.
- `bench/footprint.py` misura l'avvio del server fino a `/api/v1/readyz` (non solo la porta MySQL) e, se c'è un
  display, la GUI fino al primo fotogramma a freddo e a caldo e la sua RSS a riposo. Con `--max-start-ms N`
  esce con errore se l'avvio supera N ms: la CI lo usa con 500 (oggi 5 ms a freddo, 3 ms a caldo).
- Designer UML: le relazioni partono dalla riga della colonna FK e arrivano alla riga della colonna riferita
  con tratti orizzontali e verticali, invece di una linea dritta tra i centri delle classi. Il nome del vincolo
  sta a metà linea, la molteplicità del lato figlia è `0..*` (o `0..1` per l'1:1) e una relazione
  identificante (la FK fa parte della PK della figlia) finisce con un rombo pieno al posto della freccia.
- Prestazioni: un join su "colonna intera = espressione delle tabelle precedenti" (`ON b.id = a.id + 4000`) usa
  la tabella hash invece di provare tutte le righe. Con 4600 righe per lato un RIGHT o FULL JOIN passa da ~840 ms
  a meno di 1 ms. Se l'espressione è NULL non trova righe; se non è intera (`a.id / 2`) prova tutte le righe come
  prima. EXPLAIN lo mostra come "Hash join".
- Prestazioni: il testo della query per SHOW PROCESSLIST e per il registro delle richieste si prepara fuori dal
  mutex delle connessioni, che è uno solo per tutto il server. Con 32 client in lettura per chiave: +15% (da
  ~207k a ~237k query/s).
- Corretto: il limite di tempo di una lettura (`max_execution_time`, `--query-timeout`) non fermava un join a
  tre tabelle senza condizioni proprie sull'ultimo passo: con 150 ms si fermava dopo ~46 s. Il controllo di
  annullamento si faceva una volta ogni 4096 chiamate, ora ogni 1024 righe provate.
- Test: la suite è più corta senza perdere casi: `test_parallel` 47 -> 1,2 s, `test_durability` 61 -> 39 s,
  `test_web` 42 -> 26 s (le prove slowloris girano in parallelo al resto).
- Test: `make coverage` misura la copertura delle righe di `src/` sull'intera suite (build `-O0 --coverage` in
  `build-cov/`, senza gcovr né lcov: `tools/coverage.py`) e fallisce se il totale scende di oltre mezzo punto
  da `tools/coverage_baseline.json`; `--missed src/x.c` elenca le righe mai eseguite. I controlli di velocità di
  server, textbox e letture parallele si saltano o si allargano sotto `--coverage` (i contatori gcov condivisi
  fra i thread rendono 4 letture parallele più lente di 4 in serie).
- Test: `make test-asan` passa anche il binlog a righe sotto AddressSanitizer + UBSan.
- Corretto: `DATE_ADD(... INTERVAL 1.5 SECOND)` sommava 1 secondo e `INTERVAL n MICROSECOND` niente: la parte in
  microsecondi si leggeva e poi si perdeva. Ora si somma, col riporto sui secondi, come in MySQL.
- Test: nuove prove per le parti meno coperte del server: opzioni della riga di comando (`tests/server_args.sh`),
  CGI (script per estensione e `.cgi` senza interprete), molti comandi Redis/RESP, la ricerca di `php-cgiX.Y` sul
  PATH e la creazione del `php.ini`, `--trust-ca` con apici nel percorso e una cartella dei certificati non
  scrivibile. Tolte tre funzioni mai usate di `procs.c`.
- Peso: l'icona di Windows è fatta di PNG invece che di bitmap (372 -> 112 KB), 260 KB in meno in ciascun
  eseguibile e 90 KB in meno nello zip; `make check-sizes` controlla anche gli `.exe` e lo zip (al più 3,6 MB).
- Peso: l'icona dell'app era copiata due volte nell'eseguibile grafico (theme.c e xlib.c); ora una sola
  copia, 86 KB in meno (GUI Linux strip 4,54 -> 4,45 MB).
- Accessibilità: l'albero degli oggetti non è più piatto. Righe e celle di alberi e tabelle sono figlie del
  loro contenitore per i lettori di schermo (AT-SPI su Linux, UI Automation su Windows); menu e dialoghi disegnati
  sopra restano figli della finestra.
- Nuovo: **assistente SQL**. Menu Query › *Ask the assistant…*: una domanda a parole diventa SQL scritto
  nell'editor (spiegazione nei commenti), mai eseguito. Usa l'API di Claude (`claude-opus-5-5`, fallback lato
  server attivi) via `curl`; accesso con `ant auth login` o `ANTHROPIC_API_KEY`. Manda schema, istruzione sotto
  il cursore e domanda, non i dati; la chiave non finisce mai sulla riga di comando (file temporaneo privato,
  svuotato e cancellato).
- Nuovo: **client verso altri server MySQL/MariaDB**. Menu Query › *Connect to a MySQL/MariaDB server…* con
  `utente:password@host:porta/database`: l'editor esegue le istruzioni su quel server e la griglia ne mostra i
  risultati; *Disconnect from the server* torna al motore locale. Si ricollega da solo se la connessione cade.
  Niente TLS; al più 100 000 righe per risultato; albero, Explain e Designer restano locali. Il client MySQL
  ora disattiva Nagle (`TCP_NODELAY`): ogni domanda costava ~41 ms di attesa, ora ~0,04 ms in locale; vale anche
  per la replica e la migrazione da MySQL. Prove in test_server.
- Nuovo: **query builder visuale** nel Designer. `Ctrl` + click sulle tabelle da aggiungere, poi tasto
  destro › *Write SELECT*: l'editor riceve la `SELECT` delle loro colonne unite con `JOIN` sulle chiavi
  esterne, anche attraverso le tabelle che stanno in mezzo (il percorso più corto). La query non viene
  eseguita da sola. Lo script di prova della GUI accetta `click X Y ctrl`. Prove in test_schema_model.
- Nuovo: menu Query › *Explain step by step* mostra il piano della `SELECT` sotto il cursore passo per
  passo, con una frase semplice per ogni operazione (scansione, indice, B+tree, filtro, join, ordinamento)
  e le righe stimate accanto a quelle contate eseguendola. Solo letture: le modifiche non vengono eseguite.
- Nuovo: **modalità docente**. Menu Query › *Grade exercises* corregge un compito scritto nell'editor
  (`-- @database`, poi per ogni esercizio `-- @exercise`, `-- @expect` con la query giusta e la risposta):
  confronta i risultati delle due query (in sola lettura, righe in qualunque ordine salvo `ORDER BY`),
  dice per ogni esercizio se è giusto, sbagliato e perché, in errore o mancante, e dà il voto in trentesimi.
  *Copy exercises for students* sostituisce le query attese con la loro impronta (`-- @hash`), così il
  compito si consegna senza soluzioni. Gli esercizi senza query attesa restano com'erano e non contano.
  Prove in test_db_tools.
- Nuovo: **diff tra schemi**. Tasto destro su un database (o menu Query) › *Confronta lo schema con…*,
  poi il nome di un altro database: l'editor riceve lo script di migrazione che porta il secondo uguale al
  primo (tabelle nuove con il loro `CREATE TABLE`, colonne aggiunte e tolte, tipi, `NOT NULL`, `DEFAULT`,
  `UNIQUE`, indici, tabelle in più da eliminare in fondo e commentate). Lo script non viene eseguito da solo.
  Non confronta rinomine, chiavi esterne nuove su tabelle già presenti, viste, trigger e routine. Prove in
  test_table_design: dopo lo script il confronto non trova più differenze e i dati restano.
- Nuovo: **query salvate da condividere**. Query › *Esporta query salvate…* scrive tutte le query salvate in
  un file `.sql` (righe `-- @saved nome` prima di ogni query) da mandare a chi si vuole; *Importa query
  salvate…* le aggiunge alle proprie, e una query con lo stesso nome viene sostituita invece che duplicata.
- Nuovo: **database di esempio a un clic**. Il menu Aiuto ha tre voci (università, negozio online, noleggio
  di film) che creano e riempiono il database e mostrano qualche query; i due nuovi script sono
  `examples/06_negozio.sql` e `examples/07_noleggio.sql` (dati inventati) e vengono provati da `make test`.
- Corretto: le funzioni che danno errore (per esempio quelle dei vettori) non lasciano più un risultato
  indefinito; la CI con UBSan lo segnalava.
- Nuovo: **errori SQL col punto esatto e una spiegazione semplice**. Gli errori di sintassi hanno riga e
  colonna giuste anche nel secondo o terzo statement di uno script (prima la colonna contava solo gli spazi);
  l'editor porta il cursore lì e la barra dei risultati scrive "Riga 3, colonna 21: ...". Sotto il messaggio
  del motore il pannello spiega in poche parole cosa non va e cosa fare (colonna o tabella inesistente,
  chiave duplicata, vincolo violato, valore troppo lungo, ...), in italiano se l'app è in italiano. L'API HTTP
  e il motore in-process restituiscono la stessa riga e colonna. Prove in test_i18n, test_server e test_sql.

- Nuovo: **estensione VS Code** in `editors/vscode/`: explorer di database, tabelle, viste e colonne;
  `Ctrl+Enter` esegue la selezione (o il file) e mostra i risultati in una tabella accanto all'editor, con
  l'errore segnato sulla riga del file; *Select top 100* e *New query* dal menu dell'explorer. Il token sta nel
  portachiavi di VS Code. Non ancora sul marketplace. Prove in `make test-vscode` (anche nella CI).

- Corretto: `` `` `` dentro un nome tra backtick ora vale un backtick, come in MySQL (prima il nome finiva al
  primo backtick e l'errore era un incomprensibile "Expected '('"); i nomi di tabelle e colonne con un backtick
  restano rifiutati con un messaggio chiaro. `CREATE VIEW db.vista` e `DROP VIEW db.vista` accettano il nome
  col database, come le tabelle.

- Nuovo: **motore in-process** per Python, Node e .NET, al posto di SQLite. `make so` produce `libsegvault.so`
  (solo sei simboli `svdb_*` esportati); in `bindings/` ci sono `segvault_local.py` (ctypes, senza dipendenze),
  un addon N-API per Node e `SegVaultLocal.cs` per .NET. Parametri `?` e `:nome`, più statement per chiamata,
  errori con statement e riga, interi oltre 2^53 come stringhe. Una connessione per processo; la cartella è
  bloccata per gli altri processi. Prove in `make test-embed` (anche nella CI); il binding .NET non è provato.

- Nuovo: modelli **Next.js** e **SvelteKit** in *New site*. Con Node.js e npm installati, creano il progetto con
  `npx create-next-app` o `npx sv create`, tengono acceso `npm run dev` sulla porta scelta (servito a
  `nome.localhost`) e, a richiesta, creano database e utente con `DATABASE_URL` (password codificata per l'URL) e le
  righe `DB_*` in `.env.local` (Next.js) o `.env` (SvelteKit). Senza npm la tessera porta a nodejs.org.
- Prestazioni: `SUM` e `AVG` di interi non fanno più la somma decimale a ogni riga: un GROUP BY con SUM/AVG su un
  milione di righe passa da ~86 a ~69 ms, una SUM da ~55 a ~42 ms.
- Correzione: `SUM` e `AVG` di BIGINT che superano 2^63 restituiscono il valore esatto (DECIMAL), come MySQL; prima
  diventavano un numero in virgola mobile approssimato.
- Nuovo: il tipo `VECTOR(N)` per gli embedding (RAG, ricerca semantica), come in MySQL 9 e MariaDB 11.7. Il valore è
  il testo `[1,2.5,-3]` con al più N numeri; `STRING_TO_VECTOR`, `VECTOR_TO_STRING`, `VECTOR_DIM`,
  `DISTANCE(a, b, 'COSINE'|'EUCLIDEAN'|'DOT')`, `VEC_DISTANCE_EUCLIDEAN` e `VEC_DISTANCE_COSINE`. I vicini si trovano
  con `ORDER BY VEC_DISTANCE_COSINE(v, '[...]') LIMIT k`, leggendo tutta la tabella: non c'è un indice vettoriale.
- Correzione: un errore in un'espressione di `ORDER BY ... LIMIT` (per esempio `EXP` fuori scala) si mostrava come
  "Out of memory while reading"; ora si vede l'errore vero.
- Prestazioni: `LOAD DATA` più veloce di circa il 23% (300 000 righe con un indice: da ~690 a ~530 ms, alla pari
  con l'import CSV di SQLite). Il controllo di DATE, DATETIME e DECIMAL non usa più sscanf e pow.
- Correzione: `->` e `->>` si salvavano staccati (`doc - >> '$.name'`) nel testo di indici funzionali, colonne
  calcolate, viste e trigger, e il testo non si riparsava: `CREATE INDEX ((doc->>'$.name'))` falliva. Ora restano
  attaccati.
- Prestazioni: indici sui percorsi JSON, con un indice funzionale o una colonna calcolata indicizzata su `doc->>'$.x'`;
  la WHERE con `->>` o `JSON_UNQUOTE(JSON_EXTRACT(...))` li usa. Gli indici multivalore (`... ARRAY`) non ci sono.
- Compatibilità: le colonne calcolate `VIRTUAL` (anche senza parola, il predefinito di MySQL) restano `VIRTUAL` in
  `SHOW CREATE TABLE`, nel dump e in `information_schema.COLUMNS.EXTRA` (`VIRTUAL GENERATED`); prima diventavano tutte
  `STORED`. Il valore si tiene comunque nella riga. `PERSISTENT` di MariaDB vale `STORED`.
- Prestazioni: una WHERE che ripete l'espressione di una colonna calcolata con un indice (`WHERE a + 1 = 8` con
  `v INT AS (a + 1)` e un indice su `v`) usa quell'indice, come in MySQL. Solo per valori interi o di testo.
- Memoria: il join a passate per partizione (P6) vale anche con tre o più tabelle. Si divide per chiave la tabella più
  grande unita alla prima; le altre si leggono una volta sola. Non si usa se un'altra tabella è in `RIGHT` o `FULL JOIN`.
  Prima le passate valevano solo con due tabelle, e con tre si caricava tutto il lato hash.
- Memoria: `STDDEV`/`VARIANCE` e le varianti `_POP`/`_SAMP`, `BIT_AND`/`BIT_OR`/`BIT_XOR` e `BOOL_AND`/`BOOL_OR`/`EVERY`,
  `JSON_ARRAYAGG` e `JSON_OBJECTAGG`
  si calcolano riga per riga anche nel `GROUP BY` su un join a blocchi (P10) e nell'aggregazione in streaming di una
  tabella; prima facevano caricare tutto il join. Il `DISTINCT` dentro questi aggregati confronta i testi secondo la
  collazione, come gli altri.

## 2.1.1 — 2026-12-22

- Memoria: `SELECT DISTINCT` su un join di due tabelle legge la prima a blocchi come il `GROUP BY` (P10): le righe
  già uscite si ricordano per firma fra un blocco e l'altro, la prima tabella non si carica più tutta in memoria.

- Correzione (dati): dopo un `ALTER TABLE` o un `TRUNCATE` seguiti da un `VACUUM` (anche quello automatico), una
  tabella nuova nata su una pagina liberata poteva scrivere le righe nella catena di un'altra tabella: la prima
  risultava vuota, l'altra con righe in più. Il `VACUUM` ora dimentica anche la coda nota della catena abbandonata.
  Prova in `test_sessions`. Corretto anche un avviso di cppcheck in `memindex.c`.
- Replica (PD1): `segvault-server --replica-of HOST[:PORT]` segue il binlog a righe di un SegVault, un MySQL 8 o un
  MariaDB e ne applica le modifiche (righe, DDL, trigger e procedure come testo; trigger e cascate non rigirano).
  Password in `SEGVAULT_REPLICA_PASSWORD(_FILE)`, `--replica-user`, `--replica-from FILE:POS`; la posizione resta in
  `replica.pos` dopo ogni transazione, la connessione riprova da 1 a 60 s. Il sorgente SegVault manda un Rotate quando
  cambia file del binlog (prima, dopo un riavvio, una replica restava sul file vecchio). Guida e limiti in
  `docs/replication.md`; prova in `tests/replica.sh`.
- Query reattive (RT1): `POST /api/v1/live` con il corpo di `/query` (solo letture) manda `event: result` con la
  risposta subito e di nuovo quando il risultato cambia, dopo un `COMMIT` su una tabella nominata nella query (al più
  ogni 100 ms). In `live.js`, `SegVaultLive.query(sql, {params, rows, onResult})`. README, "Siti in tempo reale".
- `ALTER TABLE` che riscrive le righe (ADD / DROP / MODIFY COLUMN) costruisce gli indici in memoria della tabella
  mentre le copia: la prima lettura dopo non rilegge più la tabella tenendo il lock (P7).
- `OPTIMIZE TABLE` non butta più gli indici in memoria (il VACUUM non sposta le righe): la prima lettura dopo
  passa da 60 a 0 ms su 500 k righe. `REPAIR TABLE` li ricostruisce ancora al primo uso.
- Durante un `ALTER TABLE` a una sola operazione le letture semplici in autocommit della tabella stessa passano
  (vedono la tabella com'era fino allo scambio) invece di aspettarne la fine (P7).

- Pacchetti (PD3): `make packages` fa i deb (`segvault-server`, solo server e servizio systemd; `segvault`, l'app con la
  voce di menu e l'icona), gli rpm, il manifest di Scoop e quelli di winget; la release li allega e pubblica l'immagine
  `ghcr.io/supmatz/segvault`. `packaging/aur/PKGBUILD` per Arch. Il servizio systemd ora è
  `packaging/linux/segvault.service` (utente dinamico, dati in `/var/lib/segvault`, MySQL su 3306). La CI installa il
  deb su Ubuntu e l'rpm su Fedora.
- Affidabilità (PD5): `docs/reliability.md` raccoglie i guasti iniettati nel log e nei dati, con i risultati. Nuova prova
  in `test_durability`: caduta di corrente con scritture non confermate riordinate e strappate (settori da 512 byte),
  con `synchronous` FULL e NORMAL; 528 giri, 0 errori. `SV_DUR_SEEDS` aumenta i semi.
- Dump: `segvault-server DIR --dump DB FILE` (e il dump dall'app) di un database che non esiste diceva "out of memory";
  ora "unknown database".
- Backup: `segvault-server --verify-backup DIR` controlla un backup su una copia temporanea (il backup non cambia):
  apre i dati come all'avvio e fa CHECK TABLE di ogni tabella; esce con 0 integro, 1 problemi, 2 non si apre.
- Server: `/api/v1/healthz` (come `/health`) e `/api/v1/readyz` per le probe di Kubernetes e dei container; `/readyz`
  risponde 503 se il motore è chiuso, se il listener MySQL richiesto non è su o se il server si sta fermando, senza token.
- Registro delle query lente: `--slow-log FILE` scrive nel formato del slow log di MySQL (lo leggono `mysqldumpslow` e
  `pt-query-digest`) le query MySQL e REST che durano almeno `--long-query-time SEC` (predefinito 1, 0 = tutte);
  `SHOW STATUS LIKE 'Slow_queries'`, `COM_STATISTICS` e `/metrics` (`segvault_slow_queries_total`) le contano.
- Container: `Dockerfile` (Debian slim, utente 10001, volume `/data`, `HEALTHCHECK` su `/readyz`) per Docker e Podman,
  esempio per Kubernetes in `docs/kubernetes/segvault.yaml`; `SEGVAULT_ROOT_PASSWORD` imposta la password di root e
  permette di ascoltare in rete, `SEGVAULT_ROOT_PASSWORD_FILE` e `SEGVAULT_TOKEN_FILE` leggono i secret da un file
  (uno che manca ferma il server con il codice 2).
- Sicurezza: con la sola password di root (senza `--token`) l'API HTTP la chiede sempre a un client non locale; con
  `--no-auth` su un indirizzo di rete un altro computer usava l'API senza credenziali.

## 2.1.0 — 2026-12-21

- 11 temi nuovi, 16 in tutto: Midnight (nero OLED), Ocean, Peony, Ember, Mocha, Nightfall, High contrast,
  Paper, Mint, Lavender, High contrast light; il menu dei temi ha due colonne, scuri a sinistra e chiari a destra (frecce ←/→ per passare dall'una all'altra).
  Tutti rispettano il contrasto WCAG per il testo (7:1) e il testo secondario (4,5:1).
- I nomi dei temi (Sky, Violet, Graphite, Forest, Daylight, chiaro/scuro) si traducono con la lingua dell'app.
- L'icona dei database (Designer e albero) e il logo di SegVault prendono il colore d'accento del tema.
- Un solo selettore *● Server | Database* nella barra dei menu, nelle due schermate, passa dal server
  all'editor e viceversa: sostituisce il bottone *Open SQL editor* e la pillola *● Server :8484*.

- Narrator e UI Automation su Windows leggono quale scheda è selezionata: le schede offrono il pattern SelectionItem
  (prima `IsSelected` risultava sempre falso e il controllo UIA della CI falliva).
- `live.c`: array dei filtri inizializzato, l'analisi statica (cppcheck) non segnala più una variabile non inizializzata.
- Aggiornamento dall'app: all'avvio SegVault controlla l'ultima release su GitHub e avvisa nella barra di stato se
  ce n'è una nuova; *Aiuto > Aggiorna SegVault* scarica gli eseguibili della release (app e, se c'è accanto, server),
  verifica lo SHA-256 e li sostituisce; il nuovo vale al riavvio. `SEGVAULT_NO_UPDATE_CHECK=1` spegne il controllo.
- Nuova icona di SegVault (`assets/images/segvaultDB-icon.png`): negli eseguibili Windows (Esplora risorse e barra delle
  applicazioni), nella finestra su Linux, al posto del vecchio logo disegnato nella schermata iniziale, nella barra
  degli strumenti e nei pannelli, e come favicon e logo delle pagine web. `tools/app_icon.sh` rigenera i file.

Release notes: [docs/release-notes-v2.1.0.md](docs/release-notes-v2.1.0.md).

- Siti in tempo reale: `GET /api/v1/live?tables=db.t1,db.t2` manda in SSE gli eventi per riga (operazione e chiave
  primaria) quando un altro client conferma una modifica, solo a chi ha SELECT sulla tabella; `/api/v1/live.js` toglie
  con una dissolvenza gli elementi `data-sv-row` delle righe eliminate. Guida nel README, "Siti in tempo reale".
- I menu a tendina si allargano fino alla voce più lunga: "Usa prova.test (password di amministratore)" nel menu
  del sito non esce più dal riquadro; i menu contestuali e della barra fanno lo stesso (restando dentro la finestra).
- Script UI (`SEGVAULT_UI_SCRIPT`): durante un `wait` il lettore di schermo riceve risposta e le sue azioni arrivano
  all'app; prima l'albero accessibile restava vuoto fino alla fine dell'attesa.
- Griglia dei risultati: dopo aver selezionato una cella, un click nell'editor gli passa davvero il fuoco; prima i
  tasti premuti continuavano ad aprire la modifica della cella.
- Lettori di schermo (Linux e Windows): il lettore può scrivere in un campo di testo (dettatura, "imposta valore"):
  il testo sostituisce tutto il contenuto così com'è, senza parentesi o virgolette chiuse da sole né popup di completamento.
- Lettori di schermo (Linux e Windows): un pulsante o campo tiene lo stesso oggetto accessibile da un fotogramma
  all'altro anche quando un'etichetta compare o sparisce prima di lui, invece di diventare il nodo vicino; il fuoco
  non viene più annunciato di nuovo solo perché un nodo si è spostato.
- I lettori di schermo leggono in italiano anche i pulsanti a icona «Conferma» e «Aggiorna» (prima in inglese);
  `tests/i18n_lint.py` controlla anche l'elenco dei nomi delle icone.
- `GROUP BY` su un join di due tabelle legge a blocchi e a passate come il join semplice, verso il client e nelle
  tabelle derivate: con 1,5 M × 1,5 M righe il picco di memoria scende da +481 a +305 MB.
- `ALTER TABLE` con una sola operazione lascia passare le letture di altre tabelle mentre copia le righe: con
  500 k righe la lettura peggiore di un'altra tabella scende da 93 a 4,5 ms.
- `CREATE INDEX`, `DROP INDEX` e `ALTER TABLE … ALTER/RENAME INDEX` tengono gli indici in memoria già costruiti della
  tabella: prima la prima lettura dopo rileggeva tutta la tabella tenendo il lock (63 ms su 500 k righe, ora 0).
- Linux: la finestra «SegVault cannot start» usa il font e i colori dell'interfaccia e manda a capo i messaggi
  lunghi, invece del font bitmap di X su una riga sola che usciva dalla finestra.
- Anche `INSERT … SELECT` lascia passare le letture in attesa mentre calcola la SELECT e prepara le righe: con
  200 k righe la lettura peggiore scende da 100 a 23 ms.
- Un UPDATE o DELETE lungo lascia passare le letture in attesa anche mentre libera le righe che ha scritto: su 500 k
  righe la lettura peggiore durante `UPDATE t SET v = 1` scende da 75 a 22 ms.
- Accessibilità su Linux: i lettori di schermo (Orca e gli altri client AT-SPI) vedono la finestra di SegVault con
  pulsanti, schede, campi di testo, griglia e albero, ciascuno col suo nome, e possono premere pulsanti e schede.
  Il ponte carica libdbus solo se c'è; `SEGVAULT_A11Y=0` lo spegne.
- Accessibilità su Windows: Narrator e gli altri client UI Automation vedono gli stessi nodi (pulsanti, schede,
  campi di testo, griglia, albero) con nome, tipo di controllo, posizione e focus, e premono pulsanti e schede con
  Invoke. Il modello dei nodi è lo stesso di Linux; `SEGVAULT_A11Y=0` lo spegne anche qui.
- Join di due tabelle più grandi della memoria per gli indici (`--index-memory`), inviato a blocchi al client: le
  due tabelle si leggono in più passate, ognuna con la sola partizione dell'hash della chiave del join, invece di
  tenere tutto il lato destro in memoria. Join 1,5 M × 1,5 M righe con `--cache-size 16`: picco da 468 a 140 MB.
  Vale per JOIN, LEFT, RIGHT e FULL su una condizione di uguaglianza; con tre o più tabelle resta il caso di prima.
- Import di un dump da 2 GB (12,7 M righe) con `--cache-size 16 --index-memory 32`: picco di memoria da 182 a 118 MB.
  La costruzione degli alberi su disco teneva 248 byte per pagina foglia anche per chiavi di pochi byte (32 MB su
  quell'indice), ora solo la lunghezza vera; il blocco di ordinamento degli alberi (32 MB) segue `--index-memory`
  (metà, almeno 1 MB). `bench/import.sh SERVER MB [RSS_MAX]` genera il dump e controlla righe e memoria (C2).
- CI settimanale (`weekly.yml`): import da 100 MB e da 2 GB (RSS < 150 MB) e SegVault contro MariaDB 10.11 sul
  protocollo MySQL, con un rapporto per scenario confrontato con `bench/baseline-wire.json` (soglia 15 %) (P4).
- CI: Adminer e phpMyAdmin aprono anche le pagine degli schemi `mysql`, `performance_schema`, `sys` e
  `information_schema` senza errori (`tests/compat/webapps.sh`, 85 controlli; chiude C1).
- Condivisione: se cloudflared esce dopo essersi collegato, l'indirizzo morto sparisce subito dalla scheda del sito
  ("Apertura del tunnel…"); al riavvio automatico arriva e si copia quello nuovo.
- MySQL: `SHOW DATABASES` e `information_schema.SCHEMATA` elencano anche `mysql`, `performance_schema` e `sys`, come
  MySQL; un utente senza permessi vede solo `information_schema` e `performance_schema` (B4).
- Siti: il menu ⋯ di un sito ha "Usa NOME.test": chiede la password di amministratore (pkexec su Linux, UAC su
  Windows) e aggiunge al file hosts la riga `127.0.0.1 NOME.test # SegVault`; la stessa voce poi la toglie. Il
  server serviva già `NOME.test`, mancava solo il nome. Il nome è validato nel processo che gira come
  amministratore e le altre righe del file restano com'erano (U5).
- Chiudere la finestra mentre gira uno statement lungo (un dump grande con F5) la toglie subito dallo schermo; lo
  statement finisce dietro e poi l'app esce. Prima la finestra restava ferma e sembrava non chiudersi finché lo
  statement non finiva (B3, riprodotto su Hyprland: 6 s ferma, ora 11 ms). La finestra dichiara anche il suo processo
  (`_NET_WM_PID`). Test: `make test-close`.
- Editor SQL veloce anche con dump grandi: a ogni tasto l'indice delle righe si aggiorna solo nel tratto cambiato, il
  lessico riparte dal punto di ripresa più vicino (uno ogni ~64 KB) e lo statement evidenziato si cerca da poco prima
  del cursore. Su un dump di 13 MB e 200 000 righe un tasto in mezzo passa da ~90 ms a ~4 ms, Invio da ~76 ms a ~6 ms.
- Condividere un sito su Internet è più semplice: se cloudflared manca, «Condividi» lo scarica da solo la prima volta
  (ultima release ufficiale di GitHub, verificata con lo SHA-256 pubblicato, in `~/.local/share/segvault` o
  `%LOCALAPPDATA%\SegVault`, senza diritti di amministratore) e apre il tunnel; l'indirizzo pubblico va subito negli
  appunti. Su macOS resta `brew install cloudflared`.
- Condivisione: l'indirizzo pubblico appare e va negli appunti solo quando il tunnel è davvero collegato a Cloudflare
  (prima si apriva l'errore 1033); se la porta 7844 in uscita è bloccata (UDP e TCP, per esempio da una VPN come Mullvad o da un firewall) la condivisione si chiude
  e la scheda dice perché, invece di restare su "Apertura del tunnel…".
- Il download di cloudflared avviene in sottofondo: la finestra resta usabile e ridimensionabile, e "Annulla il
  download" nel menu del sito lo ferma subito. In generale, Annulla ferma all'istante i programmi esterni in attesa
  (curl, composer, npm...), e il riquadro di attesa si allarga al testo invece di coprirlo con il pulsante.
- Procedura «Nuovo sito»: ogni modello ha la sua icona (pagina, `</>`, cartella, terminale, matita, livelli, graffe,
  moduli), disegnata dal tema e accesa sul modello scelto.
- Il bordo della barra laterale del pannello Server si afferra senza mirare al pixel: la fascia è di 12 px (quasi tutta
  sul margine del registro, per non coprire la barra di scorrimento), si illumina al passaggio e durante il
  trascinamento; la larghezza resta nei limiti anche in `session.ini` e i clic nella procedura dei siti non la cambiano.
- Barra laterale del pannello Server più comoda: più larga (340 px), ridimensionabile trascinandone il bordo e divisa
  in cinque gruppi richiudibili (Connessione, Accesso, API e database, Siti web, Generale); larghezza e gruppi chiusi
  restano in `session.ini`. Corretto il campo porta che, scorrendo, si disegnava sopra l'intestazione «SERVER».
- Condivisione di un sito su Internet dalla sua scheda (U6): nel menu «…» del sito «Condividi su Internet» apre un
  tunnel cloudflared (lo stesso di `--share`) a server avviato, senza riavviarlo; la scheda mostra «Apertura del
  tunnel…» e poi il chip «Pubblico», che copia l'indirizzo trycloudflare.com con un clic. «Smetti di condividere»
  chiude il tunnel; fermare il server lo chiude comunque. Nuova `sv_server_share()` e `procs_stop()`.
- Il server fermo restituisce la memoria della cache delle pagine (M3): dopo un minuto senza letture né transazioni
  aperte fa un checkpoint, toglie le pagine non toccate dall'ultima passata e rende al sistema le lastre libere
  (`madvise` su Linux, `MEM_RESET` su Windows); una passata al minuto finché resta fermo. 60 000 righe caricate:
  da 38,8 a 20,1 MB dopo due minuti. Le pagine tolte si rileggono dal disco alla prima query.
- Pulsante "Browse…" per scegliere la cartella del sito invece di scriverla, nel pannello Web folder e nella creazione
  di un sito (U4): Windows usa la finestra cartelle di Esplora risorse, Linux `zenity` o `kdialog`. Senza nessuno dei
  due il pannello dice di scrivere il percorso.
- Aprire SegVault una seconda volta sulla stessa cartella dei dati porta in primo piano la finestra già aperta (anche
  se nascosta nell'area di notifica) invece di mostrare "the data directory is already in use" (B1). Linux: socket
  `gui.sock` nella cartella dei dati; Windows: il messaggio del clic sull'icona alla finestra SegVault. Quando la
  cartella è di `segvault-server` il messaggio resta, ora tradotto.
- Ogni thread del server ha 20 KB in meno di memoria: la cache di `MATCH ... AGAINST` è allocata alla prima ricerca
  e liberata a fine statement invece di stare in ogni thread (M4).
- La CI controlla la memoria a riposo del server: oltre 8 MB il controllo fallisce (`bench/footprint.py --max-rss-mb`, M2).
- `make check-sizes` (anche nella CI) fallisce se `segvault-server` o `segvault` senza simboli superano 2,7 o 4,5 MB (S4).
- La scheda iniziale del server dice cosa fa: siti PHP, database MySQL, posta e API in un solo programma (U1).
- Con la porta MySQL accesa il server a riposo usa 5,1 MB invece di 11,3 (M1): OpenSSL, la CA e il certificato si
  caricano al primo client che chiede SSL (o all'avvio di HTTPS). Su Linux, per annunciare SSL nel saluto, basta
  sapere che libssl c'è (cache di ld.so, `LD_LIBRARY_PATH`, cartelle di sistema) senza caricarla.

## 2.0.0 — 2026-12-19

Release notes: [docs/release-notes-v2.0.0.md](docs/release-notes-v2.0.0.md). Comprende la 1.11.0, mai pubblicata
da sola.

- Eseguibili più leggeri (circa 0,9 MB in meno nel pacchetto): i font incorporati perdono le tabelle OpenType
  (GSUB, GPOS, GDEF) che Xft e GDI non usano, con gli stessi glifi e le stesse larghezze, e le opzioni del server
  non sono più scritte nell'eseguibile (195 KB).
  Su Linux il linker scarta anche le funzioni mai chiamate (altri 84 KB).
- Posta per sito (P4.14): il nome utente di SMTP AUTH (`MAIL_USERNAME` di Laravel / Symfony) sceglie la casella, e
  `mail()` di PHP finisce nella casella del sito che l'ha chiamata. La pagina della posta ha il menu dei siti, l'API il
  campo `site` e il filtro `?site=`. Il pannello Server della GUI mostra gli ultimi 5 messaggi: un clic apre quello.
  Su Windows `mail()` senza AUTH resta senza casella.
- Le ricerche `MATCH ... AGAINST` su una colonna con `FULLTEXT KEY` usano un indice invertito in memoria: leggono solo
  le righe che contengono le parole cercate invece dell'intera tabella, e il punteggio non rilegge più la tabella.
  EXPLAIN mostra "Full-text index scan" (P4.3).
- Porta Redis: `SET … EX`, `SETEX` ed `EXPIRE` con un tempo enorme (es. `9223372036854775807`) rispondono
  `ERR invalid expire time` come Redis, invece di andare in overflow e far scadere subito la chiave (trovato dal fuzz).
- Le viste di MariaDB si importano: `FROM ((a JOIN b ON ...) JOIN c ON ...)`, con i join tra parentesi come li
  scrive SHOW CREATE VIEW, si legge (prima "Expected a table name after FROM").
- Importazione da XAMPP: le colonne `BIT` del vecchio MySQL arrivano come numero (prima come stringa binaria, rifiutata
  dalla colonna).
- I letterali di bit di MySQL (`b'0101'`, `0b101`) si leggono: l'importazione da MariaDB non si fermava più su
  `BIT(4) DEFAULT b'101'` di SHOW CREATE TABLE.
- La GUI è tutta in italiano: griglia, designer delle tabelle, utenti, schema ER, siti, pannello server, cronologia,
  ricerca, file ed esecuzione SQL (prima solo menu, impostazioni e pannello server). `make test` ora fallisce se un
  testo visibile non ha la traduzione (P4.15).
- Il tooltip del pannello Server mostrava `Â·` al posto di `·`.

- Dopo un arresto non pulito (`kill -9`, corrente) le tabelle scritte dall'ultimo checkpoint tengono gli indici su
  disco: il recupero rifà dal log le righe cambiate, la prima ricerca per chiave legge 2 pagine invece di tutta la
  tabella (P1.24).
- Più scrittori sulla stessa tabella (UPDATE di una riga in autocommit) scalano: 4 connessioni fanno 300 k op/s,
  2,2× una sola (prima 1,13×). Il ritardo del commit di gruppo contava anche le corsie in fila sulla tabella e così
  ognuna aspettava sempre tutto il ritardo (P1.25).
- `segvault-server --import FILE --force` stampa ogni statement fallito (numero, posizione, errore, primi 80
  caratteri), fino a 100 righe e poi "... N more errors"; prima si vedeva solo il primo con il conteggio (P4.6).
- `-d` con una `/` o una `\` viene rifiutato: è il nome del database, non la cartella dei dati, che va come
  ultimo argomento (prima `-d /cartella --import x.sql` importava in `./data`).
- Schemi virtuali di sola lettura `mysql` (`user`, `db`, `tables_priv` dai permessi e dai ruoli),
  `performance_schema` (`global_status`, `session_status`, `global_variables`, `session_variables`) e `sys`
  (`schema_unused_indexes`), anche con `USE`; `@@gtid_executed` e `@@gtid_purged` vuoti (P4.5). Gli strumenti
  come phpMyAdmin e Workbench non trovano più "Unknown database".
- *Importa da XAMPP* copia anche i database: il client MySQL integrato legge quelli del vecchio MySQL / MariaDB
  (avviato da solo su una porta libera se non risponde sulla 3306) con tabelle, viste, routine, trigger ed eventi,
  li scrive in `server.ini.databases.sql` e li importa. Salta i database di sistema e quelli già presenti; utenti e
  permessi non vengono copiati (P4.13). Un job di CI li copia da un MariaDB 10.11 vero.

## 1.11.0 — 2026-12-18 (mai pubblicata, inclusa nella 2.0.0)

Release notes: [docs/release-notes-v1.11.0.md](docs/release-notes-v1.11.0.md). Account come in MySQL (ruoli, permessi
per colonna e per routine, limiti di risorse, blocco, password scaduta, `REQUIRE SSL`), transazioni e SQL dinamico
nelle procedure, indici funzionali e invisibili, 24 funzioni e le istruzioni MySQL che mancavano. Catalogo v10: una
cartella della 1.10.x si apre e viene aggiornata, ma la 1.10.0 non la riapre più.

- **Ruoli** (P4.29, ultima parte): `CREATE ROLE [IF NOT EXISTS] r`, `DROP ROLE [IF EXISTS] r`,
  `GRANT r TO u`, `REVOKE r FROM u`. Un ruolo riceve privilegi come un utente ma non entra mai; chi ha il ruolo
  ne usa i privilegi, anche attraverso ruoli dentro ruoli (fino a 4 livelli; i cicli sono rifiutati). I ruoli sono
  sempre tutti attivi: `SET ROLE ALL|DEFAULT` e `SET DEFAULT ROLE ALL TO u` sono accettati e non cambiano niente,
  le altre forme danno errore. `SHOW GRANTS` mostra ``GRANT `r` TO u``, `SHOW USERS` ha la colonna "Role",
  `RENAME USER` e `DROP ROLE` aggiornano chi aveva il ruolo. Con solo ruoli e nessun utente resta la modalità aperta.
  Non c'è `WITH ADMIN OPTION`: i ruoli li dà solo l'amministratore.
- **Login MySQL di nuovo immediato durante le letture lunghe**: il controllo dei limiti di connessione, di
  `REQUIRE SSL` e del plugin nativo prendeva il lock esclusivo del motore, e un login aspettava la fine delle
  SELECT in corso (CI rossa su ada9ef8). Ora usa il lock in lettura.
- **Permessi per colonna** (P4.29): `GRANT SELECT (a, b), INSERT (a), UPDATE (a) ON db.t TO u`. Un utente con
  SELECT solo su alcune colonne può leggere quelle (anche `COUNT(*)`), ma `SELECT *` o un `WHERE` su un'altra colonna
  vengono negati; `INSERT` e `UPDATE` valgono per le colonne elencate. `SHOW GRANTS` mostra le colonne, `REVOKE` le toglie.
- **Limiti di risorse per utente** (P4.29): `CREATE USER` e `ALTER USER` accettano `WITH MAX_QUERIES_PER_HOUR`,
  `MAX_UPDATES_PER_HOUR`, `MAX_CONNECTIONS_PER_HOUR`, `MAX_USER_CONNECTIONS n` (0 = nessun limite). Oltre il limite
  lo statement o il login MySQL viene rifiutato con l'errore 1226 o 1203, come in MySQL. Prima queste opzioni erano rifiutate.
- **`GRANT EXECUTE | ALTER ROUTINE ON PROCEDURE | FUNCTION db.nome`** (P4.29): un utente può eseguire o cancellare
  una sola routine senza avere i permessi su tutto il database. Vale anche per le funzioni chiamate in una `SELECT`.
  `SHOW GRANTS` mostra le righe `ON PROCEDURE`; `REVOKE` le toglie.
- **Correzione: routine con nome qualificato.** `DROP PROCEDURE hr.p` lanciato da `shop` cancellava `shop.p`, perché il
  `hr.` veniva scartato; anche `CREATE PROCEDURE hr.p` creava in `shop`. Ora `CREATE`/`DROP PROCEDURE|FUNCTION db.p` e
  `CALL db.p` girano nel database indicato, con i permessi di quel database.
- **Le 18 parole di privilegio di MySQL** (P4.29, terza parte): `GRANT EXECUTE`, `CREATE ROUTINE`, `ALTER ROUTINE`,
  `CREATE VIEW`, `SHOW VIEW`, `TRIGGER`, `INDEX`, `REFERENCES`, `EVENT`, `LOCK TABLES`, `CREATE TEMPORARY TABLES` e
  `GRANT OPTION` nella lista. Ogni comando chiede la sua parola, come in MySQL (`CALL` vuole `EXECUTE`, un trigger
  vuole `TRIGGER`). I grant già salvati continuano a valere: chi aveva `CREATE` può ancora creare viste e procedure.
- **Blocco account, password scaduta e REQUIRE SSL** (P4.29, prima parte): `ALTER USER … ACCOUNT LOCK|UNLOCK`,
  `PASSWORD EXPIRE`, `REQUIRE SSL|NONE` (anche in `CREATE USER`), `ALTER USER CURRENT_USER()`, `SET PASSWORD` e `RENAME USER`
  (tutto o niente: se una coppia non va, nessun nome cambia).
  Un account bloccato non entra; con la password scaduta ogni comando dà l'errore 1820 finché non la si cambia;
  con `REQUIRE SSL` il login senza TLS (MySQL) o senza HTTPS (API) è rifiutato. Le clausole non supportate
  (`REQUIRE X509`, `WITH MAX_…`) danno errore invece di essere ignorate.
- **Transazioni, SQL dinamico e GET DIAGNOSTICS nelle procedure** (P4.28): `START TRANSACTION`, `COMMIT`,
  `ROLLBACK`, `SAVEPOINT` e `RELEASE SAVEPOINT` dentro le procedure (rifiutati in funzioni e trigger con l'errore
  1422), `PREPARE`/`EXECUTE`/`DEALLOCATE PREPARE`, e `GET DIAGNOSTICS` con `MESSAGE_TEXT`, `MYSQL_ERRNO` e
  `RETURNED_SQLSTATE`. Il classico gestore che annulla un trasferimento a metà e rilancia l'errore ora funziona.
- **Sei target di fuzz in più** (P3.19): `mycmd`, `resp`, `fcgi`, `wal`, `binlog` e `vhosts`. La matrice notturna
  ora ne ha 20, ognuno per 600 s sotto ASan + UBSan.

- **Indici funzionali** (P4.26, seconda parte): `KEY k ((LOWER(s)))`, `CREATE INDEX k ON t ((a + 1))` e
  `ALTER TABLE t ADD INDEX ((a * 3))`. Ogni parte è una colonna generata nascosta che non compare in `SELECT *`,
  `DESCRIBE`, `INSERT` posizionale e `SHOW CREATE TABLE`; una WHERE con la stessa espressione usa l'indice. Gli indici
  `ARRAY` e le parti funzionali negli indici UNIQUE sono rifiutati.

- **DDL delle migrazioni** (P4.26, prima parte): `ALTER TABLE … RENAME INDEX|KEY a TO b`,
  `ALTER TABLE … ALTER INDEX x VISIBLE|INVISIBLE`, `INVISIBLE` dopo le colonne di `KEY`, `ADD INDEX` e `CREATE INDEX`, e
  più opzioni di tabella senza virgola (`ENGINE=InnoDB ROW_FORMAT=DYNAMIC DEFAULT CHARSET=utf8mb4`). Il planner ignora
  gli indici invisibili; `SHOW CREATE TABLE` li scrive come `/*!80000 INVISIBLE */` e `STATISTICS.IS_VISIBLE` vale `NO`.
  Gli indici PRIMARY e UNIQUE restano sempre visibili.

- **Le istruzioni MySQL che mancavano** (P4.31): `DO expr`, `COMMIT|ROLLBACK AND [NO] CHAIN`, `SOUNDS LIKE`,
  `STRAIGHT_JOIN`, `MEMBER OF`, `CHECKSUM TABLE`, `PURGE BINARY LOGS TO|BEFORE` e `RESET MASTER` sul binlog,
  `SHOW OPEN TABLES`, `SHOW ENGINE INNODB STATUS`, `SHOW PROFILES`, `VALUES ROW(…)` (anche in `INSERT`), confronto
  fra righe con `<`, `<=`, `>`, `>=` e `(a, b) = | IN | NOT IN (SELECT …)`. `HANDLER`, `XA`, `TABLESAMPLE` e gli
  istogrammi danno un errore che dice cosa usare al loro posto.
- **24 funzioni MySQL in più** (P4.30): `UUID_TO_BIN`/`BIN_TO_UUID`/`IS_UUID` (chiavi `BINARY(16)` di Laravel e
  Symfony), `INET6_ATON`/`INET6_NTOA`/`IS_IPV4`/`IS_IPV6`, `AES_ENCRYPT`/`AES_DECRYPT` (AES-128-ECB, senza OpenSSL),
  `JSON_VALUE`, `JSON_OVERLAPS`, `RANDOM_BYTES`, `BENCHMARK`, `PASSWORD`, `VALIDATE_PASSWORD_STRENGTH`, `BIT_COUNT`,
  `PERIOD_ADD`/`PERIOD_DIFF`, `FORMAT_BYTES`, `FORMAT_PICO_TIME`, `GET_FORMAT`, `NAME_CONST`, `COERCIBILITY`,
  `LOAD_FILE` (restituisce NULL: lettura di file dal server disabilitata).
- **Redis, `ZRANGEBYSCORE … LIMIT`**: un offset negativo o enorme restituisce una lista vuota come Redis, invece di
  far traboccare il calcolo degli indici; `ZRANK`/`ZPOPMIN` con troppi pochi argomenti non perdono più memoria.

## 1.10.0 — 2026-12-18

Release notes: [docs/release-notes-v1.10.0.md](docs/release-notes-v1.10.0.md). Corsie di scrittura (4 scrittori su
tabelle diverse 3,2× uno), letture parallele che scalano, indici su disco aggiornati dal checkpoint, binlog e replica
MySQL, ripristino a un istante, `ORDER BY` / funzioni finestra / JOIN a memoria costante. Formati su disco invariati:
una cartella della 1.9.x si apre così com'è.

- **Dump con tabelle partizionate** (P4.25): `CREATE TABLE … PARTITION BY HASH|KEY|RANGE|LIST …`, anche dentro
  `/*!50100 … */` come lo scrive mysqldump, ora si importa. Le righe stanno in un'unica tabella e `SHOW WARNINGS` riporta
  l'avviso 1478 "Partitioning is ignored". `ALTER TABLE … ADD|DROP PARTITION` resta un errore.

- **Query tra parentesi** (P4.27): `(SELECT …)`, `((SELECT …))` e `(SELECT … ORDER BY … LIMIT n) UNION (SELECT …)`
  sono accettate come in MySQL. Valgono come istruzione, come ramo di UNION / INTERSECT / EXCEPT, in `INSERT … SELECT`,
  `CREATE TABLE … AS`, `CREATE VIEW`, `EXPLAIN`, nei WITH e nelle tabelle derivate. L'`ORDER BY` / `LIMIT` di un ramo
  tra parentesi vale solo per quel ramo; quello scritto dopo l'ultimo ramo vale per il risultato intero (stile di
  `->union()` in Laravel).
- **ThreadSanitizer e analisi statica dove girano i thread** (P3.20): `make test-tsan` passa da 6 a 10 suite (si
  aggiungono MySQL wire, HTTP/2, durabilità con iniezione di guasti, binlog), senza segnalazioni. cppcheck legge
  anche `src/query`, `src/server` e `src/index`, e il job `analyze` ora blocca la CI; i falsi positivi verificati sono
  elencati in `.cppcheck-suppressions` con il motivo. Il workflow di release esegue `make check-sizes test-asan
  test-tsan` prima di costruire gli asset.

- **`db_api.c` diviso** (P3.17): le vie di lettura delle sessioni, le corsie di scrittura e le prepared in lettura
  passano in `src/bridge/db_session_rw.c`; `db_api.c` scende da 3 203 a 2 767 righe e `make check-sizes` (passo
  bloccante della CI) torna verde. Nessun cambiamento di comportamento.
- **La CI gira su ogni ramo** (P3.18): non più solo su `main`; un gruppo `concurrency` per ramo annulla le esecuzioni
  superate. I job `compat` (client MySQL veri), `windows-native` e `macos` ora possono far fallire l'esecuzione;
  resta informativo solo `analyze`.
- **`HAVING` come MySQL**: un alias della SELECT vale prima di una colonna omonima, e senza `GROUP BY` né aggregati
  `HAVING` filtra riga per riga (prima teneva al più una riga). Sistema `DatabaseMetaData.getTables` di
  MySQL Connector/J, che non trovava nessuna tabella.
- Correzioni emerse dalla CI: `KILL` su una connessione in dump del binlog senza corsa dati (TSan), `qsort` con
  puntatore nullo nell'indice in memoria (UBSan), avviso `-Wmaybe-uninitialized` nel parser con GCC della dist.

- **Corsie di scrittura** (P1.23, passi 2 e 3): un UPDATE in autocommit su una tabella senza chiavi esterne, trigger,
  colonne generate o alberi su disco non prende più il motore in esclusiva. Gira accanto agli UPDATE delle altre
  connessioni su altre tabelle, separato dagli scrittori esclusivi da un lock in lettura, dalle letture parallele dalla
  fase D, dagli statement della via normale e dai lettori dal lock IX della tabella; due corsie sulla stessa tabella
  eseguono in fila su una striscia di mutex, solo durante lo statement. Se manca una condizione lo statement passa dalla via normale
  prima di aver scritto qualcosa. Il log ha un doppio buffer: la write() avviene fuori dal mutex e una sola write()
  porta le voci di tutte le corsie in attesa, con una breve attesa come `commit_delay` di PostgreSQL. `synchronous`
  FULL e NORMAL restano invariati (fsync di gruppo). Il rilascio dei lock della corsia è mirato, senza scorrere tutta
  la tabella dei lock. Il mutex del log e quello della tabella dei lock girano qualche centinaio di volte su un
  trylock prima di addormentarsi sul futex (passo 3: le sospensioni costavano il 10-18% della CPU delle corsie). Su
  btrfs 4 scrittori su tabelle diverse fanno ~3,2× uno solo (prima 2,7×, poi 2,2×, all'inizio meno di uno). Sulla
  stessa tabella la corsia teneva il lock X fino all'fsync e la seconda ripiegava sulla via esclusiva perdendo il
  commit di gruppo (`writers_4` -22% rispetto a SQLite, fermato da `make bench`): con IX e la striscia l'fsync di
  una corsia si sovrappone allo statement della successiva, `writers_4` 147 k op/s, 7,7× SQLite e 1,13× uno solo.

- **Gli indici su disco seguono le scritture** (P1.15 chiusa): dopo la prima scrittura una tabella usava l'indice su
  disco più un elenco in memoria delle modifiche, e al checkpoint ogni albero toccato veniva riscritto da capo. Ora il
  checkpoint fonde le modifiche nell'albero esistente copiando solo i cammini toccati: dopo 4 scritture su una tabella
  di 60 000 righe scrive 17 pagine invece di tutto l'indice. Le pagine vecchie non vengono mai sovrascritte e tornano
  libere solo dopo che il catalogo nuovo è salvato. Così una caduta di corrente in qualsiasi punto del checkpoint lascia
  l'albero vecchio o quello nuovo, mai uno a metà: il test la prova a ogni scrittura (236 punti). L'albero si
  ricostruisce da capo solo se è cambiata più di una chiave su 16. Limite: dopo un arresto non pulito le tabelle
  scritte dall'ultimo checkpoint ripartono senza indice su disco, e la prima query le legge per intero (P1.24).
- **Log binario e replica MySQL** (P4.4, fase 3: P4.4 chiusa): `SET GLOBAL log_bin = ON` (resta acceso anche dopo il
  riavvio) scrive un binlog nel formato di MySQL 8 in `<dati>/binlog/binlog.000001`, con `binlog.index`, eventi a
  righe (ROW) e CRC32. Ogni transazione finisce nel file solo al COMMIT: BEGIN, TABLE_MAP e WRITE/UPDATE/DELETE_ROWS
  v2, poi XID. ROLLBACK la scarta, ROLLBACK TO SAVEPOINT la accorcia, le DDL sono un QUERY a sé, e oltre 1 GB
  (`max_binlog_size`) si passa al file successivo. `SHOW BINARY LOGS`, `SHOW MASTER STATUS` / `BINARY LOG STATUS` e
  `SHOW BINLOG EVENTS [IN '…'] [FROM n] [LIMIT …]` leggono i file veri. `@@server_uuid` resta fisso in
  `<dati>/auto.cnf`. Sul protocollo MySQL una replica MySQL/MariaDB, o uno strumento come Debezium o
  `mysqlbinlog --read-from-remote-server`, può registrarsi (`COM_REGISTER_SLAVE`) e chiedere il flusso
  (`COM_BINLOG_DUMP`). Riceve un ROTATE iniziale, il Format_desc, gli eventi dalla posizione chiesta, poi i nuovi
  eventi man mano e un heartbeat ogni 15 s quando non succede niente. Con `NON_BLOCK` il flusso finisce con un EOF.
  La connessione del dump compare in `SHOW PROCESSLIST` come `Binlog Dump` e `KILL` la chiude. Servono i privilegi
  di amministratore: senza, l'errore è 1227, e un file sconosciuto dà 1236 come in MySQL. Limiti: il binlog non fa
  un commit a due fasi con il WAL, quindi una caduta fra i due perde la transazione dal binlog ma non dal database.
  Mancano ancora `PURGE BINARY LOGS`, `FLUSH BINARY LOGS`, `sql_log_bin = 0` e i GTID. Test in
  `tests/test_binlog_rows.c` e `tests/test_server.c`.
- **Letture parallele davvero parallele** (P1.14 chiusa): ogni lettura di una pagina già in memoria prendeva il blocco
  della sua partizione in modo esclusivo, così più query sulla stessa tabella si mettevano in fila. Ora una pagina in
  cache si legge in modo condiviso, e solo il caricamento e lo sfratto restano esclusivi. Con 8 query di lettura in
  parallelo sulla stessa tabella il lavoro scala di 7,6 volte rispetto a una sola query (era 7,4) e di 6,6 volte con
  un filtro numerico (era 6,3). Con 8 `COUNT(*)` passa da 1,07 a 1,3 volte.
- **Designer veloce anche con centinaia di tabelle**: con molte tabelle lo schema ER/UML scendeva a pochi fotogrammi
  al secondo e teneva la CPU al massimo. Il problema di prima, cioè 16 campioni per ogni pixel dei poligoni, non era
  tornato. La causa era un'altra: linee diagonali, gomiti e rombi erano rasterizzati a mano, una richiesta al server
  grafico per ogni pezzo di riga coperto, cioè circa 238 000 richieste per fotogramma con 300 tabelle. In più la
  finestra si ridisegnava a ogni movimento del mouse. Ora le tabelle e le linee fuori dalla vista non si disegnano, i
  rombi e le frecce sono un solo poligono con antialiasing di XRender (su Linux) e la finestra si ridisegna al massimo
  circa 120 volte al secondo. Con 300 tabelle un fotogramma passa da 35 ms a 0,15 ms.
- **Linee ER pulite**: nella modalità ER le relazioni facevano percorsi strani e saltavano mentre si spostavano le
  tabelle. Ora sono solo segmenti orizzontali e verticali e partono dal lato sinistro o destro dell'entità: a Z se c'è
  spazio fra le tabelle, a C altrimenti. Il tipo di percorso cambia con un margine, così non oscilla quando una tabella
  è vicina alla soglia, e con lo spostamento di un pixel la linea si sposta di pochi pixel e non salta. Il nuovo
  `test_schema_view` verifica la forma delle linee, la continuità durante il trascinamento e il numero di operazioni di
  disegno.
- **Scritture più veloci con molte sessioni e nelle transazioni grandi**: il cambio di sessione copiava ogni volta
  tutto l'elenco dei savepoint (64 posti, ~5 KB) anche quando era vuoto; ora copia solo quelli aperti. La tabella dei
  lock cercava le voci scorrendole tutte, quindi una transazione con migliaia di righe bloccate (per esempio 10 000
  `INSERT` fra `BEGIN` e `COMMIT`) rallentava in modo quadratico; ora ha un indice hash. Con UPDATE in autocommit si
  passa da circa 163 000 a 178 000 operazioni al secondo con una connessione, e da 143 000 a 156 000 con quattro.
- **Funzioni finestra anche sui join grandi** (P1.14): `ROW_NUMBER`, `RANK`, `SUM(…) OVER`, `LAG` e le altre
  ordinavano in memoria tutte le righe con le loro chiavi. Ora le righe passano per l'ordinamento su disco e si
  calcolano scorrendole in ordine: `ROW_NUMBER` / `RANK` / `DENSE_RANK` non tengono nulla, gli aggregati senza
  cornice tengono solo le righe pari, le altre funzioni una partizione alla volta. Su un join di 20 milioni di
  combinazioni la memoria scende da 2 418 a 1 197 MB (8,1 → 9,6 s). Anche le tabelle derivate, le viste e le `WITH`
  con JOIN si costruiscono a blocchi, e il limite dei join materializzati non è più fisso a 10 milioni di
  combinazioni ma dipende dal numero di tabelle (circa 134 milioni con due); il messaggio d'errore dice il limite.
- **`GROUP_CONCAT … ORDER BY` anche sui join grandi** (P1.14): con un `ORDER BY` dentro `GROUP_CONCAT` la query
  raccoglieva tutte le combinazioni del join prima di aggregare e oltre 10 milioni si fermava con un errore. Ora ogni
  gruppo tiene i pezzi in un mucchio limitato (si scartano subito quelli che finirebbero oltre il limite di 1 MB) e
  la query aggrega durante la lettura: 20 milioni di combinazioni in 11,5 s con 583 MB. I `NULL` nelle chiavi vanno
  per primi in ordine crescente e per ultimi in ordine decrescente (come MySQL), e a parità di chiave resta l'ordine
  di lettura.
- **I risultati dei JOIN arrivano al client a blocchi** (P1.14): un `SELECT` con JOIN (INNER, LEFT, RIGHT, FULL, CROSS,
  anche fra più tabelle e con condizioni non di uguaglianza) senza `GROUP BY` / `DISTINCT` / `LIMIT` legge la prima
  tabella 2 048 righe alla volta e manda ogni blocco appena unito, invece di costruire tutto il risultato in memoria;
  le tabelle di hash delle altre si costruiscono una volta sola. Con `ORDER BY` i blocchi vanno all'ordinamento su
  disco. L'ordine delle righe e le righe senza corrispondenza di RIGHT / FULL JOIN sono gli stessi di prima.
- **Ripristino a un istante** (P4.4, fase 2): con `SET GLOBAL wal_archive = ON` il log delle scritture non si
  cancella più ai checkpoint ma si archivia in `wal-archive` (fino a 1 GB, poi si scartano i pezzi più vecchi).
  Partendo dall'ultimo `BACKUP TO` si può tornare a un istante preciso (`'2026-12-11 10:00:00'`), per esempio
  subito prima di una migrazione sbagliata: le transazioni confermate fino a quell'istante restano, le successive
  spariscono, e i dati di prima finiscono in `before-restore`. Da SQL: `RESTORE [DATABASE] FROM 'cartella'
  [UNTIL | TO 'istante']` (solo amministratori, non dentro una transazione; dopo il ripristino la sessione resta
  sullo stesso utente e database). Il limite dell'archivio si cambia con `SET GLOBAL wal_archive_max_mb = N` e si
  legge con `@@wal_archive` / `@@wal_archive_max_mb`. Nella GUI, *Ripristina backup* accetta `cartella @ istante`.
- **Database corrente di una sessione per nome**: se un'altra connessione cancellava il database corrente e ne
  creava un altro, la sessione poteva ritrovarsi sul database nuovo. Ora, come in MySQL, resta sul nome: le query
  falliscono finché non si fa `USE` o il database non torna.
- **Pagine da liberare dopo un riavvio del motore**: le pagine in attesa di essere liberate sopravvivevano a uno
  spegnimento e riaccensione nello stesso processo (ripristino da backup) e potevano finire in un file nuovo.
- **Ordine dall'indice anche per testi e date** (P1.15): `ORDER BY … LIMIT`, `MIN` / `MAX` e gli intervalli
  (`BETWEEN`, `>=`, `<`) su colonne `VARCHAR`, `CHAR`, `TEXT`, `DATE` e `DATETIME` indicizzate leggono l'albero
  su disco invece di tutta la tabella, anche dopo le scritture (prima solo le colonne intere). Sulle colonne senza
  distinzione di maiuscole l'ordine è quello di sempre, accenti compresi.
- **`BIGINT UNSIGNED` oltre 2^63**: `ORDER BY … LIMIT`, `MIN` / `MAX` e gli intervalli su una colonna indicizzata
  potevano mettere i valori da 9 223 372 036 854 775 808 in su prima dei piccoli. Ora quelle colonne si leggono
  senza l'ordine dell'albero e il risultato è giusto.
- **Intervalli e `ORDER BY … LIMIT` veloci anche dopo le scritture** (P1.15): dopo la prima scrittura su una
  tabella, gli intervalli (`BETWEEN`, `>`, `<`), `ORDER BY … LIMIT` e `MIN` / `MAX` sulle colonne intere
  indicizzate leggevano tutta la tabella fino al checkpoint successivo. Ora uniscono in ordine l'albero su disco e le
  modifiche in memoria: su 300 000 righe un intervallo di 1 000 id passa da 13,9 ms a 0,08 ms, `ORDER BY id DESC
  LIMIT` da 18 ms a 0,01 ms.
- **Trigger con `SET NEW.c = NEW.c`**: assegnare a una colonna il suo stesso valore in un trigger `BEFORE` leggeva
  memoria già liberata (trovato dal fuzz notturno). Ora il testo vecchio si libera solo dopo la copia.
- **Scritture concorrenti un po' più veloci** (P1.23, primo passo): lexer e parser di `INSERT`, `UPDATE`,
  `DELETE`, `SELECT` e `REPLACE` lavorano fuori dal lock esclusivo del motore, così più connessioni analizzano le
  query insieme. Con un solo scrittore 145 k → 163 k scritture/s, con quattro 123 k → 134 k.
- **`ORDER BY` senza `LIMIT` a memoria costante** (P1.14): un `SELECT … ORDER BY` su una tabella grande non
  costruisce più tutto il risultato in memoria. Le righe si ordinano a pezzi da 32 MB versati in file temporanei e
  fusi alla fine, poi partono al client a blocchi. Su un milione di righe il picco di memoria scende da +371 MB a
  +35 MB; l'ordine è identico a prima, pareggi compresi.
- **Query preparate a blocchi** (P1.14): i risultati delle query preparate (mysqli, PDO senza emulazione,
  Connector/J) non vengono più costruiti interi in memoria prima dell'invio: partono a blocchi di 2 048 righe come
  quelli delle query testuali, quindi un `SELECT` grande via `prepare()` non fa più crescere la memoria del server.
- **Adminer e phpMyAdmin nella CI** (P3.13): `tests/compat/webapps.sh` avvia `segvault-server`, crea un database di
  prova e visita le pagine principali di Adminer 6.3.2 e phpMyAdmin 5.2.3, poi esporta e reimporta il dump. Trovati e
  corretti `SHOW PRIVILEGES` (mancava) e `SHOW GRANTS` / `SHOW GRANTS FOR root` per l'amministratore, che ora
  restituisce `GRANT ALL PRIVILEGES ON *.* TO 'root'@'%' WITH GRANT OPTION` invece di un errore.
- **Java (Connector/J) nella CI**: le variabili di sistema che il driver MySQL legge alla connessione
  (`@@init_connect`, `@@net_buffer_length`, `@@query_cache_type`, `@@tx_read_only` e altre) ora esistono anche
  per il motore. MariaDB Connector/J 4 rifiuta la CA locale del server: con lui serve `sslMode=trust` (o
  `sslMode=disable`) nell'URL, spiegato in `docs/API.md`.
- **CI di nuovo verde**: corretti due avvisi di GCC 13 nel pacchetto di rilascio e divisi i file troppo
  lunghi per `make check-sizes` (`port_owner.c` da `server.c`, `parse_load.c` con LOAD DATA e MERGE da
  `parser.c`).
- **Il server non parte più da solo aprendo la sua pagina**: entrare nel pannello Server (dal menu, dalla scelta
  iniziale o da *At startup open*) lo lascia spento finché non si preme *Start server*, così un clic per
  sbaglio non espone porte. Lo accendono solo i comandi espliciti: pulsante o menu *Server*, `--server`,
  `--tray` (avvio con il computer) e l'icona nell'area di notifica.
- **Barra dei menu anche nel pannello Server**: File, Server, Vista, Siti, Strumenti, Impostazioni e Aiuto (anche
  con Alt+lettera). Avvio/arresto e riavvio, copia di indirizzo, indirizzo LAN, MySQL, token API e password di
  root; apertura del sito (HTTP/HTTPS), del pannello di amministrazione, della posta, delle cartelle web e dati,
  di `server.ini` e `php.ini`; schede e filtri del registro richieste; nuovo sito, importazione, strumenti per
  sviluppatori con i link di download di PHP, Composer, Node.js, Git e VS Code. Le voci non disponibili sono
  disattivate.
- **Editor: selezione per parole e righe intere**: dopo un doppio clic, trascinando con il tasto premuto si
  selezionano parole intere; dopo un triplo clic (o un clic sul margine dei numeri di riga) righe intere, in
  entrambe le direzioni. Test in `tests/test_textbox.c`.
- **Versioni di PHP scaricate e verificate (P4.7, fine)**: su Windows il pannello Strumenti aggiunge PHP 8.5, 8.4 o
  8.3 con un clic (`php\<versione>`, subito nel menu PHP dei siti); lo zip viene da `releases.json` di
  windows.php.net e viene confrontato con lo SHA-256 pubblicato: se non coincide è cancellato e non usato.
  `get-php.cmd` fa lo stesso controllo e accetta una versione (`get-php.cmd 8.3`).

## 1.9.0 — 2026-12-11

Release notes: [docs/release-notes-v1.9.0.md](docs/release-notes-v1.9.0.md). Interfaccia in italiano, funzioni
spaziali con indice `SPATIAL`, `LOAD DATA INFILE`, avvisi e aritmetica `UNSIGNED` come MySQL, nomi di 64 caratteri,
collation modificabile, pannello dei siti con import da XAMPP / Laragon / UniServerZ, controlli della posta catturata e
`REPEATABLE READ` predefinito. Il catalogo passa al formato v9: una cartella della 1.8.x si apre e viene aggiornata.

- Editor SQL: con la scala dell'interfaccia diversa da 100% (Impostazioni) parentesi e virgole non si sovrappongono
  più alle lettere precedenti; ogni carattere viene disegnato nella sua colonna.
- Porte occupate (P4.22): se la porta la tiene un altro SegVault aperto, il pannello offre *Chiudi l'altro SegVault*
  e riavvia il servizio sulla stessa porta.
- GUI senza terminale (P4.24): pannello *Strumenti* nella vista Siti. Per PHP, Composer, Node.js, Git e VS Code mostra
  se ci sono e in che versione, la pagina di download e il comando del gestore di pacchetti da copiare. Su Windows
  *Scarica PHP ora* mette PHP accanto all'eseguibile. Se PHP manca compare un avviso; le schede hanno *Apri in VS Code*;
  i modelli che richiedono Composer aprono getcomposer.org. Ci sono anche i link a WordPress, Laragon e XAMPP.

- **Passaggio da XAMPP, Laragon e UniServerZ (P4.13, prima parte):** se SegVault trova un'installazione nelle
  cartelle consuete, la scheda *Siti* mostra *Importa da XAMPP* (o Laragon, UniServerZ): i virtual host di Apache e le
  cartelle di `htdocs` / `www` diventano siti di SegVault per riferimento, senza copiare file. Il riepilogo, con i
  motivi dei siti saltati e le impostazioni di `php.ini` trovate, va in `server.ini.import.txt`. Lo stesso clic porta
  nel `php.ini` del PHP in uso i limiti, la gestione degli errori, il fuso orario e le estensioni che esistono anche qui.
  I database per ora si spostano con mysqldump e *Importa SQL*.
- **Interfaccia in italiano (P4.15):** nuova voce *Impostazioni › Aspetto › Lingua* (Automatica, English,
  Italiano); in automatico segue la lingua del sistema. Tradotti menu, menu contestuale, impostazioni, barra di stato,
  pannelli Server e Siti. Le stringhe non ancora tradotte restano in inglese. `SEGVAULT_PSEUDO_L10N=1` allunga i testi
  del 40 % per trovare i tagli nell'impaginazione.
- **Indice `SPATIAL` (P4.2, secondo passo):** `SPATIAL KEY` / `SPATIAL INDEX` in `CREATE TABLE` e
  `CREATE SPATIAL INDEX` sono un R-tree in memoria, costruito al primo uso e aggiornato a ogni INSERT/UPDATE/DELETE
  (anche dentro le transazioni, ROLLBACK compreso). Il planner lo usa per `MBRContains`/`MBRWithin`/`MBRIntersects`/
  `MBRCovers`/`MBRCoveredBy`/`MBREquals`/`MBROverlaps`/`MBRTouches` e `ST_Contains`/`ST_Within`/`ST_Intersects`/
  `ST_Equals` tra la colonna e una geometria costante: l'indice dà i candidati, il predicato si ricontrolla riga per
  riga, quindi il risultato è identico alla scansione. `EXPLAIN` mostra "Spatial index scan". SRID diversi danno
  l'errore di MySQL. Test in `tests/test_sql.c` (indice contro scansione dopo scritture e ROLLBACK).

- **Nessuna telemetria, anche per la GUI (P4.23)**: `make test-offline` (e la CI, con Xvfb) avvia anche la GUI sotto il
  controllo di rete e le fa aprire server, editor (con una query) e avvio; ogni connessione o invio fuori dalla macchina
  fa fallire il test. Il controllo ora distingue la `connect` UDP che serve solo a leggere l'indirizzo di rete (nessun
  pacchetto) da un invio vero.

- **Controlli della posta catturata (P4.14)**: la scheda *Checks* della casella (`/.segvault/mail/`) e
  `GET /.segvault/mail/api/messages/ID/check` segnalano, senza collegarsi a nulla, i link e le immagini che puntano al
  computer di sviluppo (localhost, 127.0.0.1, reti private, domini `.test` / `.localhost`), gli indirizzi relativi,
  vuoti o `javascript:`, le immagini senza `alt`, `<script>` e `<form>`, l'HTML senza alternativa di testo, l'HTML
  oltre 102 KB che Gmail taglia, i messaggi troppo grandi e le intestazioni mancanti (From, Subject, Date).

- **Le app seguono la porta MySQL (P4.22)**: se la porta MySQL cambia (nelle impostazioni o con *Use port N
  instead*), all'avvio successivo il pannello aggiorna `DB_PORT` nei `.env` dei siti che puntano a 127.0.0.1 /
  localhost e l'host `'127.0.0.1:PORTA'` dei `wp-config.php` di WordPress, e lo dice nella scheda dei siti. Un
  `DB_HOST` remoto o una porta diversa restano come sono.

- **Funzioni spaziali (P4.2, primo passo):** `ST_GeomFromText`, `ST_GeomFromWKB`, `POINT()`, `ST_AsText`,
  `ST_AsBinary`, `ST_AsGeoJSON`, `ST_X`/`ST_Y`/`ST_Latitude`/`ST_Longitude`, `ST_SRID`, `ST_GeometryType`,
  `ST_Distance` (Vincenty per SRID 4326), `ST_Distance_Sphere`, le funzioni `MBR*`, `ST_Contains`/`ST_Within`/
  `ST_Intersects`/`ST_Disjoint`/`ST_Equals`, `ST_Area`, `ST_Length`, con i nomi MySQL 5.7 (`AsText`, `GeomFromText`…).
  I valori hanno il formato interno di MySQL (SRID + WKB), quindi i client ricevono gli stessi byte; SRID 4326 usa
  l'ordine lat lon di MySQL 8. Le colonne accettano `SRID n`. Manca ancora l'indice `SPATIAL`.
- **Riordino dei join anche con molte condizioni (P3.12 #7):** con 128 o più condizioni in AND (WHERE + ON) il
  riordino dei join interni si saltava in silenzio: risultato giusto ma piano peggiore. Ora le liste sono grandi
  quanto la query.
- **Nomi fino a 64 caratteri e alias fino a 256, come MySQL (P3.12):** tabelle, colonne, indici, vincoli, database,
  viste, routine, trigger ed eventi accettano 64 caratteri anche accentati (fino a 192 byte UTF-8; prima 63 byte, cioè
  31 lettere accentate) e gli alias delle colonne del risultato 256 caratteri. Il 65° carattere è rifiutato con
  l'errore di MySQL, mai troncato. I formati su disco dei cataloghi v1-v5 restano a 64 byte e si leggono come prima;
  chiavi dei lock, permessi e file degli utenti, statistiche e nomi dell'API HTTP portano i nomi lunghi (un GRANT su
  una tabella di 64 caratteri resta dopo il riavvio). Le liste di nomi dell'AST sono sul heap. Il costo delle strutture
  più grandi è stato recuperato in parte: lo stato del parser azzera solo la parte usata, i lock delle righe si
  ricostruiscono sul posto, le liste SET partono da 4 nomi e i nomi degli indici in memoria stanno in fondo alla
  struttura; letture alla pari, scritture in-process circa -10%, `make bench` entro il gate. Test in
  `tests/test_mysql.c`.

- **Collation modificabile dopo la creazione (P3.13):** `ALTER TABLE ... MODIFY / CHANGE` con `COLLATE` o
  `CHARACTER SET` cambia davvero il confronto della colonna (prima era ignorato, anche su una colonna UNIQUE con 'x' e
  'X'); come in MySQL una ridefinizione senza COLLATE torna al default della tabella. `ALTER TABLE t COLLATE x` cambia
  solo il default delle colonne nuove, `CONVERT TO CHARACTER SET x [COLLATE y]` tutte le colonne di testo. Se la nuova
  collation rende uguali due valori di una chiave PRIMARY o UNIQUE, l'ALTER si ferma con l'errore di chiave doppia.
  SHOW CREATE TABLE, SHOW FULL COLUMNS e information_schema riportano il set di caratteri della tabella (una tabella
  `DEFAULT CHARSET=latin1` risultava utf8mb4) e `SHOW DATABASES` elenca anche information_schema, per ogni utente.

- **Import di `.sql.gz` e ripresa dopo un errore (P4.6):** `--import` e la finestra file leggono i dump compressi
  con gzip senza zlib: un decompressore interno (blocchi stored, Huffman fisso e dinamico, più membri concatenati,
  controllo di CRC-32 e lunghezza) che segnala file troncati o corrotti invece di importare dati sbagliati. Se
  l'import si ferma, il messaggio dice il numero dell'istruzione e come riprendere:
  `--import FILE --from-statement N` salta le istruzioni già salvate (rieseguendo solo `USE` e `SET`). Se il file
  aveva una sua transazione aperta al momento dell'errore, la transazione viene annullata e la ripresa parte dal
  suo `BEGIN`. Nella GUI i `.gz` passano sempre dall'import a flusso e il filtro del dialogo li mostra. Test in
  `tests/test_mysql_import.c` (76 controlli, anche con `gzip` di sistema), ASan/UBSan puliti, 6000 file corrotti a
  caso tutti rifiutati senza crash.

- **Letture concorrenti di nuovo veloci (regressione di CR-M5):** `engine_state_default()` prendeva un mutex globale a
  ogni chiamata, e il percorso di lettura la chiama più volte per query: con 16 lettori `readers_16` era sceso da
  2,6 M a 0,8 M op/s (trovato con bisezione su e21bcc2). Ora lo stato si crea una volta sola e si legge con un
  caricamento atomico senza lock; `readers_16` torna a 2,4 M op/s, `make bench` senza regressioni.
- **`LOAD DATA [LOCAL] INFILE` (P4.6):** import di CSV/TSV riga per riga come MySQL, anche da file grandi:
  `FIELDS TERMINATED BY` / `[OPTIONALLY] ENCLOSED BY` / `ESCAPED BY`, `LINES STARTING BY` / `TERMINATED BY`,
  `IGNORE n LINES`, elenco delle colonne, `SET colonna = espressione`, `REPLACE` / `IGNORE`, `CHARACTER SET`
  (i byte si leggono come sono). Gli errori dicono la riga del file (`Error at row N`), con `IGNORE` restano come
  avvisi; i valori corretti senza strict riportano la riga giusta in `SHOW WARNINGS`. Sul protocollo MySQL il server
  annuncia `CLIENT_LOCAL_FILES`, per `LOCAL` chiede il file al client (`0xFB` + nome), lo riceve in pacchetti in un
  file temporaneo e lo elimina a fine statement; `LOAD DATA LOCAL` non richiede il privilegio `FILE` (il file è del
  client) e le prepared statement lo rifiutano come MySQL. Test in `tests/test_mysql.c` e `tests/test_server.c`.
- **Avvisi come MySQL per i valori corretti senza strict (P4.5):** `INSERT` / `UPDATE` senza `STRICT_TRANS_TABLES`
  registrano un avviso per ogni valore corretto (fuori intervallo 1264, troncato 1265, data non valida 1292, intero non
  valido 1366), `SHOW WARNINGS` / `SHOW ERRORS` / `SHOW COUNT(*) WARNINGS` li mostrano, `@@warning_count` e
  `information_schema.SESSION_VARIABLES` danno il numero, il campo *warnings* dell'OK packet del protocollo MySQL lo
  riporta (così i driver possono chiedere `SHOW WARNINGS` senza eseguirlo a vuoto) e `SET` di una variabile sconosciuta
  continua a produrre il suo avviso 1193. `SET sql_mode` via protocollo ora arriva davvero al motore. Test in
  `tests/test_mysql.c` e `tests/test_server.c`. Prove: fuzzer SQL 5.635.386 input senza errori, soak di 2 minuti con
  4 `SIGKILL` e 0 anomalie (59.805 insert confermati), benchmark invariati o migliori (`writers_4` 99,7k op/s contro
  91,8k prima, prepared point lookup 399,8k contro 331,4k).
- **REPEATABLE READ è il livello predefinito, come MySQL / MariaDB (P1.19):** le `SELECT` di una transazione leggono
  la fotografia presa alla prima di loro (più le proprie modifiche), senza tenere lock di lettura: chi scrive non
  aspetta. `SET [SESSION] TRANSACTION ISOLATION LEVEL READ COMMITTED` riporta al comportamento di prima; `SERIALIZABLE`
  resta con i lock fino al `COMMIT`. Deciso il 2026-12-05; prove in `test_sessions` (fotografia di default, RC
  esplicito, RR, SERIALIZABLE, livelli globali), `test_server` (protocollo), fuzzer e soak; nessun cambiamento su
  disco.
- **P4.4, fase 1:** le variabili del binlog ci sono e rispondono come un MySQL con `log_bin = OFF` (`log_bin`,
  `server_id` 1, `binlog_format` ROW, `log_bin_basename` / `log_bin_index`, `log_bin_trust_function_creators`,
  `binlog_expire_logs_seconds`, `max_binlog_size`, `sync_binlog`, `binlog_checksum`, `log_replica_updates`), anche
  sul protocollo MySQL; `SHOW MASTER STATUS` / `SHOW BINARY LOGS` restano vuoti come con il binlog spento. Così
  mysqldump, i driver e gli strumenti di replica partono invece di fermarsi su "unknown system variable".
- **CR-M5 (Engine State Refactoring):** introdotta la struttura `EngineState` (`src/storage/engine_state.h`) per incapsulare lo stato globale del motore come prerequisito per il supporto a scrittori multipli (P1.23).
- **Pannello dei siti nella GUI:** scheda *SITES* con una scheda per sito (apri, HTTPS, cartella, richieste del sito,
  versione di PHP, copia indirizzo / password del database, rimozione dall'elenco) e procedura *New site* in tre passi
  (pagina statica, app PHP, cartella esistente, dev server; database con utente e `.env` facoltativo). Modello senza
  grafica in `src/app/sites.c` con i suoi test (`tests/test_sites.c`).
- Modelli **WordPress** (scaricato da wordpress.org con SHA-1 controllato, `wp-config.php` con database e chiavi), **Laravel**, **Symfony** e **Drupal** (`composer create-project`, se Composer c'è) nella procedura *New site*.
- Il registro delle richieste sa il sito di ogni richiesta (`SvLogEntry.site`).
- `MATCH ... AGAINST`: pertinenza come InnoDB (TF x IDF², parole vuote, parole da 3 caratteri), verificata contro MariaDB.
- Corretto: `GROUP BY ... WITH ROLLUP` seguito da `UNION` perdeva le righe dei totali.
- `ALTER TABLE ... ADD COLUMN ... AFTER x` / `FIRST` mettono la colonna in quella posizione (prima in fondo);
  `MODIFY` / `CHANGE` applicano anche `COMMENT` e `AFTER` / `FIRST`.
- **Aritmetica `UNSIGNED` come MySQL (CR-B10):** con un intero `UNSIGNED` (una colonna o `CAST(... AS UNSIGNED)`) il
  risultato di `+`, `-`, `*`, `DIV` e `MOD` resta `UNSIGNED`; un risultato negativo o oltre 2^64-1 dà l'errore
  "BIGINT UNSIGNED value is out of range" invece di un valore con segno (prima `CAST(2 AS UNSIGNED) - 3` dava `-1`).
  Un `DECIMAL` o un testo restano con segno, come MySQL; il tipo attraversa risultati e subquery e `VALUES()` in
  `ON DUPLICATE KEY UPDATE` restituisce il valore senza segno. Test in `tests/test_mysql.c`.
- phpMyAdmin funziona per intero, compresi esportazione e reimportazione: i dump di phpMyAdmin non perdono più
  AUTO_INCREMENT (`ALTER TABLE ... MODIFY ... AUTO_INCREMENT, AUTO_INCREMENT = n`). Nuovi: `USE information_schema`,
  opzioni di tabella in `ALTER TABLE`, `SHOW BINLOG EVENTS` / `REPLICA STATUS` e simili (vuoti), variabili di stato
  per la pagina di stato.
- Pagine di amministrazione più facili da aprire: pulsante **Admin pages** nella scheda Server (prima solo il link "All
  sites", visibile solo con una cartella web), e la pagina "Sign in" dice dove cliccare e permette di entrare con la
  password di root.
- I nomi delle colonne del risultato sono il testo scritto, come in MySQL (`count(*)`, `a+b`; un letterale stringa dà
  il suo valore). Corretto: nel protocollo MySQL `SELECT 2.50` arrivava come colonna "50" della tabella "2".
- Corretto: `make test-asan` cadeva in uno stack overflow nelle espressioni regolari (la misura dello stack non valeva
  con ASan).
- Adminer funziona per intero: procedure e funzioni (modifica e salvataggio), viste (prima "Not found"), esportazione e
  reimportazione. `information_schema`: parametri delle routine, colonne delle viste, `ROUTINE_DEFINITION` come MySQL.
- `SET sql_mode` vale per la sessione: senza le modalità strict (come fa WordPress) INSERT e UPDATE salvano il valore che
  salverebbe MySQL (testo troncato, numeri entro i limiti, date non valide a zero) invece di fallire.
- PHP di sistema con `mysqli` / `pdo_mysql` spenti nel `php.ini`: il server li carica.
- L'indirizzo base dell'API (`/api/v1`) risponde con l'elenco degli endpoint invece di "unknown endpoint".
- Qualità del codice (CR-M6, CR-M11, CR-M2, P3.11, P3.9): file e funzioni più piccoli, funzioni tipizzate per utenti e
  permessi, tabella delle funzioni di MySQL; corretti SCAN di Redis che saltava chiavi, impostazioni di `segvault.json`
  perse oltre certi limiti, percorsi JSON lunghi, regex su stack piccoli.

## 1.8.1 — 2026-12-03

Release notes: [docs/release-notes-v1.8.1.md](docs/release-notes-v1.8.1.md). Reads over several tables and inside transactions
no longer block or wait for writers, `REPEATABLE READ` reads a snapshot like InnoDB, every site can run its own PHP
version, and the dashboard is readable. Same data format as 1.8.0.

- **REPEATABLE READ is a snapshot, as in InnoDB (P1.19):** the plain SELECTs of a `REPEATABLE READ` transaction read the snapshot taken by the first of them plus the transaction's own changes (also after `ROLLBACK TO`), without keeping read locks: writers no longer wait for the reader until `COMMIT`. `UPDATE`, `DELETE` and locking reads work on the latest version under locks; `SERIALIZABLE` keeps the lock-based behaviour. A statement not tracked row by row executed meanwhile (a write to a table with triggers, `VACUUM`) renews the snapshot. The default level stays `READ COMMITTED`.
- **SELECTs inside a transaction run in parallel too (P1.17):** a plain SELECT of a session with an open transaction no longer takes the engine exclusively: it reads next to the other connections, seeing the transaction's own changes (READ COMMITTED: the start of the statement; REPEATABLE READ: the transaction's snapshot, shared with the normal path). SERIALIZABLE and locking reads keep the normal path. Tables with no row different from the snapshot are read without a private version, so with their indexes.
- **Long reads over several tables yield too (P1.17, multi-table reads):** any SELECT on the parallel path (joins, subqueries, views, derived tables, `UNION`, `WITH`) lends the engine to waiting writers between pages of a scan of the main query or of a source materialized while it is planned; after the first yield every table the statement reads gets a private version as of its start, built when it is first read (changes open at the start plus every later one, with the instant each transaction ended). Finished changes are freed as soon as no live read view can ask for them (oldest live view), instead of only when no yielding read is in progress. Two 20 000-row tables, two readers, one writer moving amounts between the tables: 2 000-7 700 writes in 0.7 s depending on the query shape (a `UNION` inside a derived table: 29 before); every read sees one committed total. Fixed on the way: a use-after-free when a `ROLLBACK` added undo entries while long reads were suspended.
- **One PHP version per site (P4.7, first part):** other installed versions are found by themselves (`php/8.3/` or an extracted `php-8.2.x-…` zip next to SegVault, `php-cgi8.3` / `php-cgi83` on the Linux `PATH`) or given with `--php-version 8.3=PATH`; a site runs the version of its `.php-version` file (or the `php` line of `.tool-versions`, also above Laravel's `public/`) or of `--site-php NAME=8.3`. Each version has its own php-cgi pool, started by the first request that needs it (~20 ms) with the same settings as the default one; a version that is asked for but missing falls back to the default with a log line, one that fails to start answers 502 with the reason. Plan for runtime / extension installs and services: [docs/rfc-servizi-e-php.md](docs/rfc-servizi-e-php.md).
- **Dashboard redesigned:** service cards with a clear on / off badge, address, usage hint and a ready-to-copy command, a sites table with the PHP version of each site (a missing one is flagged) and long paths shortened (full path on hover), automatic dark mode, readable on phones; Bootstrap 5 style without loading anything from the network. The HTTP API is no longer linked as if it were a page (from a browser it only answered with the authentication error): its card shows a working `curl` example. Fixed: HTTPS showed as running on port 0 when only the MySQL protocol used TLS, and the mail card ignored a stopped mail service.
- **Turning PHP on in the app no longer stops the server:** without a web folder (or without php-cgi) the server used to refuse to start, so the PHP switch took web, MySQL, mail and HTTPS down with it. Now the switch goes back to Off with the reason shown, and a start with an unusable PHP runs everything else.
- **A site name that does not exist no longer opens the dashboard:** `NAME.localhost` with no site of that name answers 404 with the reason (create the folder, or choose a web folder) where the dashboard used to appear; other paths still fall back to the web folder as before (an `.htaccess` redirecting `www.example.test`).
- **Builds:** 1.8.0 was published without downloadable packages: the release job stopped at the Windows build, because the MinGW of the release CI lacks `timespec_get` (used by the streaming import); a GCC 13 warning (`args` "may be used after realloc") and a memory check that cannot hold under ASan's quarantine made CI fail. `bench_suite` started by hand no longer leaves its temporary databases in the project folder.

## 1.8.0 — 2026-12-02

Release notes with the comparison against MariaDB 10.11 and SQLite 3.54: [docs/release-notes-v1.8.0.md](docs/release-notes-v1.8.0.md).
Reads and writes no longer stop each other: a long write lends the engine to waiting reads, a long read lends it to
waiting writers (two readers scanning a million rows and one writer: 19 197 writes in 2 s instead of 9). Over the
MySQL protocol SegVault is ahead of MariaDB in every scenario except a few fsync-bound commit cases that are level
within noise (×0.96-×1.06), with 5 million rows on 256 MB of cache too (memory 362 vs 382 MB); in-process it beats
SQLite in 15 of 20 scenarios, level with 16 readers (×0.98), behind on bulk load (×0.61), `ROLLBACK` (×0.57), ranges
(×0.90) and the first lookup after reopening (×0.81).

- **A long write no longer blocks reads (P1.17 phase 2, step A):** a DML statement lends the engine to waiting parallel reads at safe points (every 64 applied changes, every 256 rows read or prepared, during the checks before writing); another writer cannot enter meanwhile. Statements without a transaction record their changes under a statement id so readers see the committed version, and the committed version used by parallel reads is now incremental and shared (RID map, original row images, key maps per column) instead of being rebuilt from every recorded change on each read. A 300 000-row `UPDATE` with a reader in parallel: worst read 7.5 ms instead of waiting for the whole `UPDATE`; the `UPDATE` itself +4 % without readers.
- **A long read no longer blocks writes (P1.17 phase 2, step B):** a single-table SELECT that scans the whole table lends the engine to a waiting writer between pages and then keeps reading the version of its start (a private incremental committed version, advanced with every change made since, kept while such a read is in progress; ROLLBACK leaves undo entries the read follows exactly). Scans of the committed version now return changed committed rows at their original place instead of at the end, so a read that yields never loses or repeats a moved or deleted row. Statements that change more than recorded rows (DDL, VACUUM, CALL, MERGE, account statements, user functions, tables with triggers) wait for those reads first. One million rows, two readers scanning continuously, one writer with short transactions: 19 000 writes in 2 s averaging 0.10 ms, instead of 9 averaging 226 ms.
- **Fixes:** a parallel read looking up a key through an in-memory index on a table with rows deleted, or only inserted, by another session's open transaction crashed, and missed rows whose key the open transaction had changed.

- Opening, closing and the first query of a database: closing no longer calls fsync on the data file when nothing was written since the last one (0.76 → 0.04 ms), cold scans read 32 pages per system call directly into the cache, page checksums run on three parallel CRC streams, and `COUNT(*)` without a filter counts the live slots of each page. Close + reopen + first `COUNT(*)` of a 50 000-row database: 470 → 2 800 per second (SQLite 3.54: 2 450); first primary-key lookup after reopening 14 → 10.6 µs.
- SELECT results keep all their rows in two allocations (the GUI converts them with `db_result_own_rows` before editing a row), ranges whose rows are already in page order skip the sort, identifiers skip the special-form keyword chain, and 298 `snprintf("%s")` copies became an inline copy: in-process 1 000-row ranges 6.5 → 8.6 million rows/s, 16 parallel readers 2.38 → 2.67 million/s (SQLite: 2.53).
- An `INSERT` serializes each row once for the page and the log record.
- Streamed result blocks (MySQL protocol, dumps) keep all their rows in two allocations instead of one per row, and the lexer sizes its token arrays from the statement length: 1 000-row ranges over the MySQL protocol 5.28 → 5.42 million rows/s (MariaDB 10.11: 5.36), tokenizing a 500-row INSERT 113 → 81 µs.
- The page cache could hold up to twice its size: pages evicted during a load were kept as spare buffers while new pages were created from scratch (5 million rows with a 256 MB cache held 340 MB of pages). Used frames plus spares now stay within the cache size: 5 million rows over the MySQL protocol, 440 → 354 MB resident (MariaDB 10.11 with the same buffer pool: 382 MB).
- Shutdown after a large import no longer builds whole indexes in memory to write their on-disk trees: missing trees are built from the table with an external sort (32 MB sorted blocks, merged) and trees of partly-changed indexes by merging the old tree with the changes. Importing 741 MB / 1.8 million rows: peak memory 413 → 235 MB.
- **Import and dump of SQL files of any size (P4.6):** scripts and MySQL / MariaDB / phpMyAdmin dumps are read in 1 MB blocks and each statement runs as soon as it is complete (before: the whole file in memory twice, and files above 256 MB refused with an unrelated error). The GUI streams files above 16 MB with progress in MB and Esc to cancel; `INSERT`s outside the file's own transactions are committed in batches of 1 000 statements / 16 MB. New `segvault-server --import FILE [-d DB] [--force]` and `--dump DB FILE`. The database dump is written to the file block by block with extended `INSERT`s (before: the whole dump in memory and every table read at once); a failed dump never replaces the previous file. 1.8 million rows: 741 MB imported in 10.8 s under 270 MB of memory, dumped with 71 MB.
- Code structure: non-GUI logic starts moving out of `src/widgets/` into `src/app/` (`mysql_import`, new `sql_import`, `sql_dump`, which was inside `window.c`).
- Opening and closing a database no longer walks every frame of the page cache (sized from RAM: 131 072 frames at 512 MB) to look for dirty pages, nor zeroes the cache arrays at every open: frames are used in order and only those used are visited, and the arrays come from the OS already zeroed. Close + reopen + first query of a 50 000-row database: ~390 → ~440 per second.
- Scans with simple integer filters (`WHERE anno = 2001`, `a < 0 AND b <= 10`: an INT / BIGINT column against an integer) test the row bytes directly instead of decoding the whole row and evaluating the expression: a filtered `COUNT(*)` on 100 000 rows 4.4 → 1.5 ms. Over the MySQL protocol (8 connections, 100 000 rows): filtered scans 1 572 → 4 197 queries/s (MariaDB 10.11: 984), the 12-query page with an `UPDATE` 785 → 1 376 pages/s (MariaDB: 823).
- Result rows of a `SELECT` keep their texts in one arena per result instead of one allocation per value: 1 000-row primary-key ranges 6.1 → 7.0 million rows/s in-process.
- Test builds with GCC 16: UBSan reported a null pointer when a thread-local structure was used from another file (a false positive, reproduced in 10 lines); the statement text arena is now reached through a function.
- `ROLLBACK` of a small transaction reads its log records from an in-memory copy of the end of the log instead of reopening and re-reading the file, and statements inside an open transaction no longer write the log to the file at their end (the write-ahead rule is enforced before any page is written, and an uncommitted transaction does not need to survive a crash): `BEGIN; INSERT 10 rows; ROLLBACK` 26 k → 53 k/s on NVMe (SQLite 3.54: 91 k).
- Code structure: `src/query/executor.c` (15 300 lines) split into `executor.c`, `eval.c` (expression evaluation and SQL functions), `routine.c` (triggers and stored routines), `show.c` (DDL text, SHOW, DESCRIBE) and `memindex.c` (in-memory and on-disk indexes), `infoschema.c` and `select.c` (planner and SELECT execution), sharing the private header `exec_int.h`; `executor.c` is down to 4 000 lines.
- Memory with data larger than the cache (5 million rows, 256 MB cache, MySQL protocol): 800 → 435 MB resident at the end of `make bench-wire` (MariaDB 10.11: 382 MB), 372 MB right after the load instead of 545, and no more peaks of 1.5 GB during parallel scans. Cache pages now live in 1 MiB blocks outside the heap (freed memory goes back to the system instead of staying trapped between cache pages), in-memory indexes keep each key once and the single row of a unique key without a separate allocation (loading 5 million rows in one transaction: 1.67 → 1.20 GB at the peak).
- The planner treated `column = constant` on a column without an index as a key lookup: it read the whole table anyway, but skipped the streaming aggregation (`SELECT COUNT(*) … WHERE anno = 2001` copied every matching row) and, in `WHERE a = 1 AND b = 2` with only `b` indexed, never used the index of `b`.

## 1.7.0 — 2026-12-02

Release notes with the full comparison against MariaDB 10.11 and SQLite 3.54 (measured 2026-12-02):
[docs/release-notes-v1.7.0.md](docs/release-notes-v1.7.0.md). Highlights, SegVault / competitor: MySQL-protocol point
lookups ×1.2-×2.8 vs MariaDB (p99 ×7.2 lower on 5 million rows), loading ×1.3-×2.2, full scans ×1.6-×4.0, secondary
index + `ORDER BY id LIMIT` ×1.9-×2.1, concurrent commits ×4.2-×4.5 vs SQLite; behind on memory with data larger than
the cache (×0.48 vs MariaDB) and, in-process vs SQLite, on `ROLLBACK`, open time, ranges and bulk load.

- In-memory indexes above half the page cache (at least 64 MB; `--index-memory MB`) go to disk as trees at the next checkpoint without open transactions and keep only later changes in memory; the change records of a huge transaction are freed at its end. 5 million rows over the MySQL protocol: 1.7 GB → 800 MB resident.
- Index lists remember when they are in primary-key order (AUTO_INCREMENT tables): `WHERE indexed = v ORDER BY id [DESC] LIMIT n` reads n rows instead of every row of the key (43 k → 150 k queries/s, MariaDB 72 k); `UPDATE` leaves alone the indexes whose key did not change.
- Concurrency over the MySQL protocol: a `SELECT` outside a transaction (plain or prepared, `COM_STMT_EXECUTE`) no longer takes the whole engine; reads from different connections run in parallel (4 reads of 93 ms finished in 96 ms instead of 377 ms), and login, `USE` and `COM_INIT_DB` no longer wait for running statements. Each command also took the engine exclusively just to show its database in `SHOW PROCESSLIST` (and showed another session's database).
- Group commit: with `synchronous = FULL`, and for every `COMMIT`, the log is flushed outside the engine and one fsync covers all the transactions that committed meanwhile; other sessions keep working during the fsync. 8 sessions committing together: 4 554 commits/s instead of 1 298.
- `FOUND_ROWS()` after a `SELECT` whose rows were streamed to a MySQL client returned 0.
- Large databases: after an import followed by `CREATE INDEX`, every restart rebuilt each index with a full scan (on 5 million rows the first lookup took 1.6 s and 900 MB of memory); the shutdown now writes the on-disk index of every indexed column (first lookup 0.1 ms, 270 MB resident instead of 1.1 GB). `VACUUM FULL` shrinks the file again after a restart.
- `GROUP BY` and aggregate queries on one table use constant memory per group instead of keeping every row (5 million rows: 858 MB → 0 MB extra, 30 % faster); `MIN` / `MAX` of an indexed integer column answer from the index.
- On-disk indexes serve ranges and `ORDER BY … LIMIT` after a restart (integer keys now in numeric order; 5 million rows: a 1 000-row range 340 → 0.3 ms, `ORDER BY id DESC LIMIT 10` 870 → 0 ms), and columns with many rows per value (status, city) get an on-disk index too (first lookup after a restart 630 → 84 ms). Older versions ignore the new indexes and rebuild them.
- Faster reads: index, range and tree reads use the page view like table scans (1000-row ranges +50%); parallel reads no longer touch the lock manager when nothing is being written (16 readers: 2.76 million reads/s, from 1.17); key lookups on a table with open transactions of other sessions use the index for the committed version (before: a full scan per lookup).
- `ROLLBACK` after a large load re-read a whole region of the transaction log every time (120 rollbacks/s; now 25 000) and threw away the table's free-space map; bulk loads in one transaction no longer write the log one record per system call during checkpoints (+75%); closing an unchanged database no longer rewrites the catalog or calls fsync.
- **Security (P4.21):** a new data directory gets a random root password on first start (`DATA_DIR/root-password`, readable only by the owner; printed at startup and copyable in the Server panel). Your own OS user still logs in without it over the Unix socket and, on Linux, local TCP; other users of the computer need it (MySQL login, or `Authorization: Bearer` for the HTTP API). Existing data directories and `--open` keep the open mode.
- MySQL write queries take the engine once instead of 8-10 times, and parallel reads of tables written by open transactions read the committed version without the exclusive path: a 12-query page with an UPDATE under 8 connections went from 297 to 680 pages/s (MariaDB 10.11: 819).
- `WHERE indexed = v ORDER BY int LIMIT n` reads only the sort column of the key's rows before fetching whole rows (75 → 45 µs on 500 rows per key).
- `bench/wire` (`make bench-wire`): the same MySQL-protocol benchmark against segvault-server and MariaDB.
- Inserts into child tables of foreign keys use row locks too (the referenced parent key is locked for reading); `UPDATE` / `DELETE` on tables with foreign keys keep the table lock (a self-referencing table could take row locks while `ON DELETE CASCADE` read other transactions' rows).
- Row-level locking: `UPDATE` / `DELETE` by primary key and `INSERT … VALUES` lock only the rows they touch (plus an intention lock on the table), so transactions writing different rows of the same table no longer wait for each other (before, the second one waited for the first COMMIT and failed with 1205 after the timeout). The same row still waits; crossed rows give a deadlock (1213). Readers see the committed version of a table written by several transactions at once, and each transaction sees its own rows. Statements that scan, use subqueries, triggers or foreign keys keep the table lock. 8 sessions writing one table with `synchronous = FULL`: 4 733 commits/s.

- Engine limits raised to MySQL size (each was an error, never silent): stored routines take up to 1024 parameters and `CALL` 1024 arguments (32 before); `SELECT … INTO` up to 1024 variables (16); `JOIN … USING` and trigger `UPDATE OF` up to 1024 columns (8); multi-table `DELETE` / `UPDATE` up to 61 target tables, like the tables of a join (8); 64 different databases in one statement (8); `PARTITION BY` / `ORDER BY` inside `OVER` up to 4096 expressions (8); a CTE column list `WITH x(c1, …)` up to 1024 columns (16); a table function alias `jt(c1, …)` up to 1024 names (8, and the error said "Expected a column name"); `RETURNING` up to 1024 expressions (64); `EXECUTE … USING` up to 65 535 variables (64).
- Multi-table `DELETE` / `UPDATE` read only the first 16 tables of the `FROM`: a target table listed after the 16th was reported as "Unknown table".
- `RETURNING *, *` on a wide table dropped the result columns after the 1024th without an error; it is now refused before anything is written.

## 1.6.0 — 2026-11-28

MIT licence, real transaction isolation levels and named locks, separate connection budgets per protocol, a fluid schema designer on large databases, and security fixes (`DROP TABLE` lists, grants). Nothing changes on disk: a 1.5.x data directory opens as it is.

- Licence: SegVaultDB is released under the MIT License (`LICENSE`, third-party notices in `NOTICE`, both in the release packages); before there was no licence file while `@@license` said MIT.
- "No telemetry" is now checked: `make test-offline` (also in CI) runs the server suites with a network guard that refuses and reports any connection leaving the machine; the README states the guarantee.
- Function calls with more than 32 arguments failed ("Too many function arguments"): WordPress `post__in` queries (`ORDER BY FIELD(ID, …)`), `JSON_OBJECT` with many pairs, long `COALESCE` / `GREATEST` / `CONCAT`. Up to 65 535 arguments are accepted, and row values `(a, b, …)` too.
- Mail catcher: the page updates as soon as a message arrives (Server-Sent Events at `/.segvault/mail/api/events`) instead of polling every 1.5 s.
- A DOUBLE result that overflows (`1e308 * 10`, `EXP(1000)`, `POW(10, 400)`) is the error "DOUBLE value is out of range", as in MySQL (it was a silent NULL); `-(-9223372036854775808)` is the BIGINT out-of-range error (it was a double).
- `DATE` / `DATETIME` columns compared with a computed value now compare as dates: `created = CURDATE()` finds midnight on a DATETIME, `day = DATE_SUB(…)` and `datecol = datetimecol` work (they were compared as plain text, so `= CURDATE()` never matched a DATETIME).
- `information_schema` for admin tools: it lists itself (`TABLES`, `COLUMNS`, `SCHEMATA`), and has `GLOBAL_STATUS` / `SESSION_STATUS`, `KEYWORDS`, `SCHEMA_PRIVILEGES` / `TABLE_PRIVILEGES` / `COLUMN_PRIVILEGES` (and `USER_PRIVILEGES` is no longer empty), `COLLATION_CHARACTER_SET_APPLICABILITY`, `ST_GEOMETRY_COLUMNS`, `FILES`, `INNODB_TRX`. `SHOW [GLOBAL | SESSION] STATUS LIKE …` works (it was a syntax error). `@@sql_mode` describes the checks the engine makes (`STRICT_TRANS_TABLES,NO_ZERO_IN_DATE`) instead of an empty string.
- Connections: HTTP, MySQL and SMTP shared one table of 64 places, so 64 idle MySQL clients (php-cgi pool, queue workers, persistent PDO, an IDE) took every website down (`too many connections`). They now have separate budgets: HTTP 64 (256 with HTTPS, `--max-http-connections`), MySQL 151 like MariaDB (`--max-connections`, reported by `@@max_connections`), SMTP 16. When the HTTP budget is full the oldest idle keep-alive connection is closed instead of refusing the new request.
- Transaction isolation: `@@transaction_isolation` reported `SERIALIZABLE` while transactions got READ COMMITTED, and `SET … TRANSACTION ISOLATION LEVEL` was silently ignored. The level is now `READ-COMMITTED` by default and `SET [GLOBAL | SESSION] TRANSACTION ISOLATION LEVEL …` / `transaction_isolation = '…'` take effect (per session; without `SESSION` for the next transaction only; `GLOBAL` for new sessions). Under `REPEATABLE READ` and `SERIALIZABLE` a transaction keeps its read locks until `COMMIT`, so a second read returns the same data. `@@global.x` now reads the global value.
- `ALTER TABLE … MODIFY` / `CHANGE` with `NOT NULL` or `DEFAULT` is one step: when it fails (a NULL row, a default that does not fit), the column type no longer changes anyway.
- `GET_LOCK` / `RELEASE_LOCK` / `IS_FREE_LOCK` / `IS_USED_LOCK` / `RELEASE_ALL_LOCKS` are real named locks (they always answered 1 / NULL, so they excluded nothing): per session, re-entrant, released by `RELEASE_LOCK` or when the session ends. `SELECT GET_LOCK(name, seconds)` waits outside the engine, so other sessions keep working and the holder can release it.
- `ALTER TABLE … DROP CHECK name` and `DROP FOREIGN KEY name` dropped any constraint with that name (a FOREIGN KEY, a UNIQUE): they now drop only a constraint of that kind and otherwise fail with a message naming the right syntax.
- `LAST_INSERT_ID()`, `FOUND_ROWS()` and `ROW_COUNT()` belonged to the thread, not to the session: an HTTP API session could read the id generated by another session (or 0 when resumed on another thread). They now follow the session, as they follow the connection in MySQL.
- `CREATE [UNIQUE] INDEX` silently dropped the columns after the eighth: a UNIQUE index on 10 columns rejected valid rows that differed only in the last ones. Up to 16 columns are accepted (an error beyond), and a non-unique `CREATE INDEX` keeps all its columns (`SHOW CREATE TABLE` and the dump wrote only the first).
- Prepared statements (MySQL binary protocol, e.g. JDBC `setBigDecimal`): a DECIMAL parameter with more than 15 significant digits went through a double and was stored as `1.23456789012346e+16`; it now keeps its exact value, as in a text query.
- Exact `FLOOR` / `CEIL` / `DIV` / `MOD()` / `ABS` / `CAST … AS DECIMAL` for 64-bit integers and long DECIMALs (they went through a double: `FLOOR(9007199254740993)` = …992, `9007199254740993 DIV 1` = …992, `CAST(…35 digits… AS DECIMAL(65,2))` = 1e+35). The decimal `%` operator returned wrong remainders when the quotient was just below 1 (`99.99 % 100` = -0.01). `INT64_MIN DIV -1` and `ABS(INT64_MIN)` are the BIGINT out-of-range error, as in MySQL.
- `MODIFY` / `CHANGE` / `ALTER COLUMN … TYPE` kept the old declared type, UNSIGNED and DECIMAL scale: `DECIMAL(10,2)` → `(10,4)` kept 2 decimals (later inserts were rounded), TINYINT stayed an unlimited INT, and a column born `INT(11)` changed to BIGINT was dumped as `INT(11)` (the dump could not be restored). Existing rows are now checked against the new type.
- `ALTER TABLE … MODIFY` / `CHANGE` / `ALTER COLUMN … TYPE` could create duplicate PRIMARY KEY / UNIQUE values when the conversion made different values equal (`'007'` and `'7'` to INT): the ALTER now fails with "Duplicate entry".
- `ALTER TABLE … MODIFY` / `CHANGE` ignored everything after the type: `MODIFY a INT NOT NULL` left the column
  nullable and `DEFAULT` was lost. `NOT NULL`, `NULL` and `DEFAULT` are now applied.
- `ADD COLUMN … NOT NULL DEFAULT CURRENT_TIMESTAMP` on a table with rows fills them with the current time (it was
  an error). `DROP CHECK name` works.
- Security: `DROP TABLE a, b, …` checked the DROP privilege only on the first table, so a user allowed to drop one table could drop any other table of the database by listing it second. Every table is now checked. Inside a stored routine only the first table of the list had to be a TEMPORARY table of the routine.
- `INSERT … VALUES` accepts up to 1024 values per row (it stopped at 64, so the dump of a table with 70 columns did not import); `DROP TABLE` and `CHECK / ANALYZE / OPTIMIZE / REPAIR TABLE` accept any number of tables (16 before).
- CI: the `bench` job was always red because it compared GitHub's shared runners with a baseline recorded on a development PC; between two runner executions the fsync, multi-thread and cold-start scenarios vary up to 4×. `make bench-ci` now fails only on the five stable CPU-bound scenarios (more than 25 % slower than `bench/baseline-ci.json`, recorded on those runners) and writes the full table to the job summary. The macOS job hung until the 6-hour limit in `test_durability`: it now has a 45-minute limit, prints every thread stack of a suite still running after 10 minutes, and the power-loss simulation finds file paths with `F_GETPATH` (there is no `/proc` on macOS, so it restored nothing).
- Schema designer: a database with a few tables far apart (an imported dump) dropped to 1–2 frames per second and could not be used. Each relationship line was antialiased by testing 16 samples on every pixel of the rectangle around it (~60 ms for a 1000 px diagonal); lines are now filled row by row from their edges (same pixels, ~300× faster) and cut to the visible canvas, and the dot grid gets sparser when zoomed out.

## 1.5.2 — 2026-11-27

Fixes found by comparing with MySQL after 1.5.1 (CR-B10 in TODO.md):

- `GROUP BY 1` grouped by the constant 1 (one row for the whole table); like MySQL it now means the first
  expression of the `SELECT` list, also with `ROLLUP` and in prepared statements.
- `DATE` / `DATETIME` columns compared with strings as MySQL does: `created = '2024-02-01'` now finds midnight,
  `day = '2024-01-15 00:00:00'` finds the date, and `created > '2024-02-01'` no longer includes midnight (they were
  compared as plain text). Also with indexes, `IN` and `BETWEEN`.
- `SHOW CREATE TABLE`, the app's dump and `CREATE TABLE … LIKE`: names are quoted with backticks (a column named
  `order`, `key` or `my col` made the dump impossible to restore), and secondary indexes, column and table
  comments, `ON UPDATE CURRENT_TIMESTAMP` and defaults containing a quote are kept (they were lost or broke the text).
- `INSERT … VALUES (DEFAULT, …)` and `UPDATE … SET col = DEFAULT` work (they were "Unknown column 'DEFAULT'").
- `CHAR(n)` drops trailing spaces as MySQL does (`'ab  '` was stored and compared with its spaces). Values stored
  by older builds keep their spaces until they are written again.
- Decimal literals are shown as MySQL shows them: `SELECT .5` = `0.5`, `SELECT 5.` = `5`.

## 1.5.1 — 2026-11-27

- Windows: the 1.5.0 packages could not be built (the per-thread `REGEXP` cache used POSIX thread keys, which the
  Windows build does not link); it now uses Fiber Local Storage there. No other change: use 1.5.1 instead of
  1.5.0, whose release has no packages. `test_win` exercises the cache under wine.

## 1.5.0 — 2026-11-27

**Security and fixes (code review 2026-11-26, see `CR-*` in TODO.md)**
- Permissions on names with spaces survived a restart wrongly: `GRANT SELECT ON shop.\`t 127\`` came back as
  `ALL PRIVILEGES ON shop.t`, and grants on such names were lost. `users.dat` now writes encoded names
  (`grantx` lines); ambiguous old lines are skipped, never reinterpreted. Builds before 1.5.0 do not read the new
  lines: going back to an older build, users lose their grants (accounts and passwords stay).
- The admin API (`/api/v1/query`, …) no longer trusts pages of hosted sites (`*.localhost`, `*.test`, configured
  sites): on a site's address it needs `--token` or `--users`. The server address (localhost, `--static`) is
  unchanged. SegVault data files (`segvault.*`, `users.dat`) are never served by the web server.
- SQL `BACKUP TO` refuses folders inside the data folder (also written as `data/.` or through symlinks) and,
  while the web server runs, inside its `www` folder or a site's folder. Backups from the app are unchanged.
- `LIMIT 7, 18446744073709551615` (MySQL's "to the end" idiom) returned no rows; values above 2³¹ in
  `LIMIT` / `OFFSET` / `FETCH` were truncated to 32 bits. `VARCHAR(4294967297)` is now an error.
- Two data races found with ThreadSanitizer: parallel readers right after a restart built table maps without a
  lock, and `db_current_database()` returned a pointer into the catalog after releasing the engine lock.
- HTTP API sessions with an idle transaction are now closed after 30 s even when no other API request arrives
  (their locks blocked MySQL clients and DDL until then).
- MySQL protocol: data sent with `COM_STMT_SEND_LONG_DATA` is capped at `max_body` per statement (error 1153).
- Windows: `php-cgi`, CGI interpreters and OpenSSL found in shared places (`C:\php`, `C:\xampp`, `PATH`) are used
  only if no other user owns the file or its folders; OpenSSL is loaded by full path only.
- Desktop app: backup, restore, reading and translating import files run off the window thread; a read error
  no longer imports a truncated file. Editor undo no longer crashes when memory runs out.
- Engine stack: nested queries need 512 KB of thread stack instead of more than 1 MB.
- Dead code removed and `-Wunused-function` enabled; CI actions pinned to commit SHAs.
- A `REGEXP` with exponential backtracking (`'(a*)*b'`) took 20 ms per row with the engine locked (38 s on 2 000
  rows) and then answered "no match"; it now fails the statement at the first row ("Regular expression too
  expensive"), like MySQL's `ER_REGEXP_TIME_OUT`, and honours `KILL QUERY`.
- `UPPER` / `LOWER`, `LIKE` and `_ci` collations handle accented, Greek and Cyrillic letters (`UPPER('città')` =
  `CITTÀ`, `'CITTÀ' = 'città'` in a `_ci` table); `_` in `LIKE` matches one character, not one byte. On-disk
  indexes of `_ci` columns written by older builds are rebuilt. `information_schema` reports `utf8mb4_bin` for
  tables without a collation (their comparisons were already case-sensitive).
- `LAST_INSERT_ID()` after a multi-row `INSERT` returns the first generated id, as MySQL (it returned the last).
- Integer division and `AVG` of integers return a DECIMAL with 4 decimals, as MySQL (`7 / 2` = `3.5000`).
- `SELECT … FROM DUAL` is accepted.
- `ROUND(-0.5)` returned `1` (sign lost below one); `FORMAT` rounded like `printf` (`FORMAT(2.5, 0)` = `2`), now
  half away from zero like MySQL. `_ci` comparisons also ignore accents (`'Èra' = 'era'`), and `COUNT(DISTINCT)`
  on a `_ci` column counts `'a'` and `'A'` once.
- SQL functions evaluate 4–6× faster per row (name dispatch no longer runs hundreds of string comparisons).
- A `REGEXP` with a constant pattern is compiled once instead of on every row (about 2× faster on 200 000 rows).
- New MySQL functions: text `INSERT(str, pos, len, new)`, `JSON_ARRAY_INSERT`, `JSON_MERGE_PRESERVE` / `JSON_MERGE`.
- A correlated scalar subquery with no rows returned an empty string instead of NULL (wrong `COALESCE` / `IS NULL`).
- `BINARY x` and `x COLLATE name` work in expressions (`ORDER BY name COLLATE utf8mb4_bin`, `LIKE BINARY`), and a
  column's own `COLLATE` is honoured (it was ignored: only the table's counted).
- `SHOW CREATE TABLE`, `CREATE TABLE … LIKE` and the app's dump keep `TINYINT` / `SMALLINT` / `MEDIUMINT`,
  `UNSIGNED` and collations (they became `INT` / `BIGINT`, so a dump and restore lost the limits).
- `INSERT … VALUES` enforces the `TINYINT` / `SMALLINT` / `MEDIUMINT` ranges and `INT UNSIGNED`'s 2³² − 1 (it skipped
  them; `UPDATE` and `INSERT … SELECT` already checked).
- DDL inside a transaction commits it first, as in MySQL: `BEGIN; INSERT …; CREATE TABLE …; ROLLBACK` kept the new
  table but undid the `INSERT`. `BEGIN` inside a transaction commits it and opens a new one (it was an error).
- `CAST(-1 AS UNSIGNED)` = `18446744073709551615` as in MySQL (it returned 0); `COUNT(DISTINCT a, b)` is accepted.
- JSON results use MySQL's normalized text (`{"a": 1, "b": [1, 2]}`) for `JSON_SET` / `INSERT` / `REPLACE` /
  `REMOVE` / `ARRAY_APPEND`, `JSON_EXTRACT` / `->`, `JSON_MERGE_PATCH` and `CAST(… AS JSON)`, which now rejects
  text that is not JSON.
- Code quality: one growable text buffer (`include/sv_strbuf.h`) replaces 13 hand-written copies (two of them
  had bugs: one kept appending after a failed allocation, the SQL formatter started from an unchecked `malloc`);
  test suites share `tests/harness.h` and each runs in a private `mkdtemp` folder (no fixed `/tmp` paths, nothing
  left behind); new suite `test_strbuf`, a small-stack test for nested subqueries, fuzz dictionary extended.

**Storage engine**
- Indexes on disk: at clean shutdown and on `CHECKPOINT`, the in-memory index of each indexed column becomes a
  read-only B+tree in the data file (catalog format v7). After a restart a primary-key or unique lookup reads
  2-3 pages instead of scanning the whole table to rebuild the index (20 000-row table: 3 pages instead of
  ~1 600). The first write to a table drops its trees (logged before the row, so a crash never uses a stale
  tree); `ALTER` / `TRUNCATE` / `VACUUM FULL` make them unusable; damaged index pages fall back to the table.
  `EXPLAIN` shows "B+tree on disk". Databases opened by this version (catalog format v7) cannot be opened by
  1.4.2 or older.

- The first write to a table after a restart no longer reads the whole table: the last page of each table's
  chain is kept in the catalog (format v8) and the free-space map is completed a few pages per `INSERT`
  (20 000-row table: 22 pages instead of 1 608). On that first write the other on-disk indexes of the table
  keep serving lookups (tree + in-memory changes) instead of being rebuilt by a scan. Databases opened by this
  version (catalog format v8) cannot be opened by older builds.

**Performance**
- `ROLLBACK` keeps the in-memory indexes: the keys a transaction changed are undone from a journal instead of
  rebuilding every index of the touched tables by reading them (`BEGIN; INSERT 10 rows; ROLLBACK` on a loaded
  table: 1 300 → 48 000 per second). Also for `ROLLBACK TO SAVEPOINT` and statements that fail half way.
- Parse trees are 20× smaller (66 KB → 3.3 KB per node: view / routine text and `CREATE TABLE` / `MERGE` lists
  moved out of the node): point lookups +42%, concurrent readers +37–40% against the 1.4 baseline.
- Large results stream: a `SELECT` on one table without `ORDER BY` / `GROUP BY` / `DISTINCT` / `LIMIT` is
  computed in blocks of 2 048 rows and sent to MySQL clients as it goes (beyond 4 MB the packets wait in a
  temporary file instead of memory): `SELECT *` of a 129 MB table needs +23 MB instead of +425 MB.
- Table scans copy only the text columns the query still uses after its read-time filters, and a
  single-table `LIMIT` without `ORDER BY` / grouping stops reading at `OFFSET + LIMIT` rows
  (`SELECT * … LIMIT 10` on a 57 MB table: 56 → 8 ms; a filtered `COUNT(*)`: 47 → 20 ms).

**Limits (closer to MySQL)**
- 61 tables per `SELECT` (was 9), 64 indexes and 64 constraints per table (was 16 + 16: mysqldump schemas with
  many keys failed at `CREATE TABLE`), `UPDATE … SET` / `ON DUPLICATE KEY UPDATE` / `ON CONFLICT` over any number
  of columns (was 64), `ORDER BY` / `GROUP BY` without the 8 / 16 cap, `MERGE` with up to 256 `WHEN` clauses and
  1 024 columns, 64 window functions per query. Every remaining cap names its limit in the error.

**Security**
- Names of new databases, tables, columns, indexes, constraints, views, routines, triggers and sequences can no
  longer contain a backtick or a control character (`CREATE DATABASE 'x`; DROP …'` was accepted). The GUI quotes
  every name in the SQL it generates (user permissions, drop / truncate, dumps, editor snippets, CSV import,
  SQL export) — before, a user with `CREATE` could name a database so that the administrator's next click in the
  Users panel ran `DROP DATABASE`. `SHOW GRANTS` quotes names like MySQL.
- Login throttling could be bypassed by alternating guesses with 64 invented user names (the blocked entry left
  the 64-slot table): 1 024 slots, blocking entries are never evicted first, and a per-address counter for
  remote clients.
- `.htaccess`: an unreadable file (permissions, out of file handles), very deep folders or an out-of-memory
  while loading now deny the folder instead of ignoring its rules; a rule whose `RewriteCond` cannot be loaded
  (pattern our engine rejects, more than 32 conditions) is disabled instead of running with fewer conditions.
- The GUI writes `server.token` readable only by the owner. Settings, saved queries, `server.ini`, ER layouts and
  the user's own `.sql` files saved from the editor are written atomically (a crash or full disk no longer
  leaves an empty file); the GUI no longer erases named sites past the 32nd from `server.ini`.
- A heap overflow in join reordering (`SELECT *` over joined tables with more than 8 columns, found with ASan)
  is fixed; HTTP/2 requests with more than 512 headers are refused instead of losing the extra headers.

- Keys (primary, unique, foreign, indexes) can have up to 16 columns, as in MySQL (was 8).
- GUI: the "Copy address" and "Open SQL editor" buttons of the server panel follow the theme (they stayed black
  in the light theme).

**Fixed limits that silently dropped data**
- Users panel (users, databases and table grants beyond the first 128 / 64 / 4), ER database menu (64), MySQL
  `SHOW PROCESSLIST` (256 rows), `WITH RECURSIVE` (64 parts), mail catcher (64 attachments), grid editing
  (read-only above 64 columns), SQL export header (columns dropped on wide results), dumps (a table that could
  not be read produced a "successful" partial dump).

**Security**
- The local certificate authority carries critical X.509 name constraints: it can only sign `localhost`,
  `*.localhost`, `*.test`, `127.0.0.0/8` and `::1`. Certificates are minted only for local site names; the
  256-entry leaf cache replaces its oldest entry instead of refusing new names. A CA made before is
  recognised at start (one-line warning) and `--renew-ca` replaces it (the old one is kept as `ca.crt.old`).

## 1.4.2 — 2026-11-16

- Windows: the 1.4.1 fix was not enough — with `_FORTIFY_SOURCE` the MinGW of Ubuntu still routes `snprintf`
  to the `msvcrt` implementation. `%zu` is gone from the code (sizes are printed as `%llu`), so
  `CONTENT_LENGTH` for PHP is right whatever C runtime the executable uses.

## 1.4.1 — 2026-11-16

- Windows: the executables built by the release workflow (MinGW of Ubuntu, `msvcrt` printf) did not
  understand `%zu`: the `CONTENT_LENGTH` given to PHP could be wrong, so POST bodies to PHP scripts were lost.
  Windows builds now use MinGW's C99 printf (`__USE_MINGW_ANSI_STDIO`).
- macOS: the server builds again (`prctl` is Linux-only).
- CI: Windows ACL test accepts the built-in administrator account of the runners; no compiler warnings left.

## 1.4.0 — 2026-11-16

Second round of the code audit (details and tests for each item in `TODO.md`).

**Storage engine**
- Transaction log v2: every record has a CRC-32C and an LSN; a torn or damaged log is recognised, never
  replayed. Checkpoints also run with transactions open (the log no longer grows without bound).
- Data file format 2: every page carries its LSN and a CRC-32C; before a page is overwritten its image goes
  to the log, so a torn page write is repaired. A 1.3 database is converted when it is opened (a copy is
  kept until the conversion ends).
- `ROLLBACK` / `ROLLBACK TO` work on the pages in memory (no flush, no `fsync`).
- `UPDATE` rewrites a row in place when it fits; space of replaced large rows and dropped tables is reused at
  once; `VACUUM FULL` compacts tables and shortens the file.
- Catalog without fixed limits (format v6, explicit encoding): up to 1 024 columns per table, any number of
  tables and databases; indexes and constraints allocated on demand (448 bytes per table instead of 30 KB).
- Schema changes are records in the log instead of a full catalog rewrite with two `fsync`s: 1 000
  `CREATE TABLE` in 0.3 s (4.4 s before on an NVMe disk). `TRUNCATE` gives the table a new empty page chain
  (before, its deletions were not logged and came back after a crash).
- Page cache split into partitions with disk reads outside the latch; evicted page buffers are reused.

**Concurrency**
- Lock waits are FIFO queues with condition variables (no polling, no writer starvation); deadlock detection
  over the whole wait-for graph. A plain `SELECT` inside a transaction releases its table locks at the end of
  the statement (READ COMMITTED): `BEGIN; SELECT …; UPDATE …` in two sessions no longer deadlocks.

**Security fixes**
- Local CA and site keys are private from the moment they are created (they were world-readable until the
  key had been written); the `certs` folder is created private.
- Reverse proxy: a malformed status line from the backend caused a heap buffer overflow.
- `.htaccess`: `%N` captures beyond 4 KB of condition text read stack memory into URLs; rewritten paths with
  `..` made rules outside the site root apply.
- `REGEXP` with deeply nested parentheses, `LIKE` and `JSON_SEARCH` with many `%`, could crash the server or
  never return: now bounded / linear.
- `--install-service --token`: the token is passed in the service environment, not on its command line.
- Server threads get an explicit 8 MB stack (deeply nested views could overflow a 1 MB Windows stack).

**GUI**
- Engine calls run on a worker thread (the window stays responsive during long statements; lock waits can be
  cancelled); input methods (XIM) and per-monitor UI scale on Linux.

**Authentication**
- Passwords: PBKDF2-HMAC-SHA256 with the iteration count stored in the hash (100 000); older hashes are
  redone on the next successful login.
- MySQL protocol: `caching_sha2_password` (MySQL 8 / 9 clients), with full authentication over TLS, the Unix
  socket or the server's RSA key; `mysql_native_password` only for users created `IDENTIFIED WITH
  mysql_native_password`.
- Wrong passwords: after 5 in a row for one user from one address, each new attempt waits 1, 2, 4 … s
  (up to 5 minutes).
- Windows: data folder and engine files get an owner-only ACL.

**Performance**
- MySQL prepared statements are parsed once: each `COM_STMT_EXECUTE` writes the values into the parsed tree
  (point lookups 2× faster in the engine); the tree is redone after a schema change.

**Exact numbers**
- `DECIMAL` values, literals with a decimal point and integers beyond 64 bits are exact decimals (up to 81
  digits) with MySQL's scale rules: `0.10 + 0.20 = 0.30`, `SUM` / `AVG` of `DECIMAL(20,2)` without loss or
  exponent, `ROUND` / `TRUNCATE` exact; results are typed `DECIMAL` (MySQL `NEWDECIMAL`).
- `BIGINT UNSIGNED` up to 18446744073709551615.

**Optimizer**
- `ANALYZE TABLE` collects column statistics (distinct values, NULL fraction, 16-bucket histogram), kept in
  `segvault.stats`; estimates use them. Inner joins of 3+ tables run in the cheapest order whatever the
  written order; an index lookup on a value that covers over a quarter of the table becomes a scan;
  `num_rows` stays exact after `ROLLBACK`; `EXPLAIN FORMAT=JSON`.

**HTTP API**
- `max_rows` + cursor pagination on `/query`; `big_ints: "string"`; `GET /api/v1/metrics` (Prometheus);
  engine counters (buffer pool, log, lock waits, deadlocks, open transactions) also in MySQL `SHOW STATUS`.

**Web server**
- Request bodies over 1 MB are written to an unlinked temporary file as they arrive (server memory stays
  flat during large uploads); `--max-body` (default 128 MB) also sets PHP's `post_max_size` /
  `upload_max_filesize`; bodies slower than 1 KB/s are cut; at most 32 connections per remote address
  (`--max-per-address`); `--max-header-size`.

## 1.3.0 — 2026-11-15

Fixes from the code audit of 1.2.0 (details and tests for each item in `TODO.md`).

**Security**
- Privileges are checked on every table a statement reads or writes (CTEs, subqueries in `SET` / `RETURNING`
  / window clauses / `ON DUPLICATE KEY UPDATE`, multi-table `UPDATE` / `DELETE`, `MERGE`, `LATERAL`, trigger
  bodies); `DESCRIBE`, `SHOW CREATE`, `SHOW TABLES`, `information_schema` hide tables without privileges.
- Saved endpoints run with the rights of the user who saved them (`api_endpoints.definer`); `public` only for
  administrators.
- Engine files `0600`, data directory `0700`; PHP workers on private Unix sockets; passwords hashed outside the
  engine lock and logins re-checked after `ALTER USER`; passwords and control bytes removed from logs.
- Windows path aliases (`a.php.`, `A~1.PHP`) and `.phtml` / `.inc` sources are never served.
- HTTP/2: malformed header blocks refused, rapid-reset and PING floods answered with `GOAWAY`.

**Durability and data integrity**
- Write and `fsync` errors are reported (never a false "OK"); the engine stops writing until restarted.
- `ROLLBACK` and crash recovery are restartable at any point (compensation records); rows return to their
  own slot, so rolling back large deletes on full pages no longer loses rows.
- Recovery streams the log (memory bounded by open transactions) and refuses to start on any error.
- Damaged pages, catalogs and users files are refused instead of yielding fewer rows or an empty database.
- Binary values keep every byte, `0x00` included (`X'…'`, `\0`, MySQL and JSON parameters, results, exports).
- `SET synchronous = FULL | NORMAL | OFF`; autocommit writes are synced within 100 ms by default.
- Shutdown with transactions open in other sessions keeps the log; nothing uncommitted becomes permanent.
- Windows: 64-bit file offsets (data files over 2 GiB) and atomic file replacement.

**Performance**
- `ROLLBACK` costs what the transaction changed, not the size of the database; savepoints need no `fsync`.
- Page cache sized from the RAM (`--cache-size`, `SET GLOBAL cache_size`); committed-version reads with many
  pending changes are linear; parallel `SELECT`s are free of data races.
- Space of dropped tables and replaced large rows is reclaimed by an automatic `VACUUM`.

**Protocols**
- MySQL: `PREPARE` no longer executes the statement (no side effects, no double run), `SET @var`, `FOREIGN_KEY_CHECKS` restored after dumps, packets over 16 MB, `SHOW PROCESSLIST`, `KILL`,
  `COM_CHANGE_USER`, `COM_STATISTICS`, `COM_SET_OPTION`, idle-transaction timeout, Unix socket.
- HTTP: IPv6 (`[::1]`), 8 KB request targets (414 / 431 instead of silent truncation), slow-header deadline,
  64-bit `last_insert_id`.

## 1.2.0 — 2026-11-14
Full stored-routine language, session variables and MySQL operators, `PREPARE` / `EXECUTE`, `LATERAL` / `APPLY`,
`JSON_TABLE`, `GENERATE_SERIES`, `ROLLUP` / `CUBE` / `GROUPING SETS`, cross-database queries, `RETURNING`,
`ON CONFLICT`, `MERGE`, generated columns, sequences, multi-operation `ALTER TABLE`, many new functions.

## 1.1.1 — 2026-11-14
Classic MySQL dumps (classicmodels, Northwind, world, Sakila) import; the current database is the same in the
tree, the Designer and the status bar; native *Browse* dialog for opening and saving files.

## 1.1.0 — 2026-11-13
Development stack: PHP (FastCGI), per-folder sites, reverse proxy, HTTPS + HTTP/2 with a local CA, mail
catcher, `.htaccess`, CGI, concurrent transactions with committed-version reads, MySQL compatibility tested
with WordPress, independent services, tray icon, portable packages.

## 1.0.2 – 1.0.4 — 2026-11-05 … 2026-11-12
First public releases: SQL engine with WAL and recovery, GUI SQL editor, HTTP JSON API, MySQL protocol.
