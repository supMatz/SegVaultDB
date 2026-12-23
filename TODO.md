# SegVaultDB — Piano: prestazioni, test e ottimizzazione (dopo la 2.2.0)

Riscritto il 2026-12-22 dopo la release 2.2.0, a piano precedente chiuso. I piani vecchi sono nella storia di git:
`git show bdb99ce:TODO.md`, `git show 7cd8b1a:TODO.md`, `git show 9cd3229:TODO.md`. Ciò che è fatto sta in
`CHANGELOG.md`.

Niente funzioni nuove: si misura, si accelera, si prova di più e si toglie peso.

## I punti di forza da difendere

SegVault deve restare **piccolo, leggero, veloce e facile**. Un peggioramento oltre la soglia è un bug.

| Misura | Ultima misura | Soglia | Come si misura |
|---|---|---|---|
| Pacchetto Windows (zip) | 3,50 MB (2026-12-22) | 3,6 MB | `make windows dist check-sizes` |
| `segvault-server` (Linux, strip) | 2,61 MB (2026-12-22) | 2,7 MB | `make check-sizes` |
| `segvault` GUI (Linux, strip) | 4,33 MiB (2026-12-22, dopo la chat AS2) | 4,5 MiB | `make check-sizes` |
| Server a riposo (RSS) | 5,2 MB (2026-12-22) | 8 MB (CI) | `bench/footprint.py` |
| Avvio del server fino a `/readyz` | 5 ms a freddo, 3 ms a caldo (2026-12-22) | 500 ms (CI) | `bench/footprint.py --max-start-ms` |
| GUI fino al primo fotogramma | 320 ms a freddo, 220 ms a caldo (2026-12-22) | 1 s | `bench/footprint.py` (con un display) |
| GUI alla schermata iniziale (RSS) | 17,0 MB (2026-12-22) | 20 MB | `bench/footprint.py` (VmRSS dopo 7 s) |
| GUI con la chat aperta (RSS) | 17,4 MB (2026-12-23) | 20 MB (CI) | `bench/footprint.py --max-chat-rss-mb` |
| Ricerca per chiave, 8 conn. | 178 k q/s (2026-12-22; 1,6× MariaDB il 2026-12-18) | ≥ MariaDB | `make bench-wire` |
| 4 scrittori sulla stessa tabella | 266 k op/s, 2,1× uno (2026-12-22) | ≥ 2× uno | `make bench` (`writers_4`) |
| Copertura delle righe (suite intera) | 86,9 % (51211/58923 righe, 2026-12-22) | ≥ 86,4 % totale, nessun file giù di 5 punti | `make coverage` (T1) |

## 1. Prestazioni contro SQLite (`make bench`, rapporto SegVault/SQLite, > 1 = più veloce)

Ultima misura: rollback 0,71×, bulk_load 0,66×, cold_lookup 0,93×, range_scan 0,84×, readers_16 1,02×.
Obiettivo: ognuno ≥ 1,0× senza peggiorare gli altri; ogni voce chiusa con la misura prima e dopo.

- [x] **B1. bulk_load: arena per l'AST.** `ast_expr_free` 9,9 % e `bind_expr` 7,6 % del tempo: i nodi di un INSERT
      vengono da un'arena del comando e si liberano tutti insieme.
      Coperto da B2 (2026-12-22): i nodi dei letterali vengono già da blocchi; con gprof (--scale 8) `ast_expr_free` non è più tra le prime 20 voci e `bind_expr` è all'1,5 %. Ora in cima: `lexer_tokenize` 10 %, `bpt_apply`, `mi_lookup` e `sm_slot` circa 8 % ciascuno.
- [x] **B2. bulk_load: niente memset da 784 byte per letterale** (~4 %): azzerare solo i campi usati.
      Fatto (12b38af): bulk_load 826–845 → 853–860 K righe/s.
- [x] **B3. bulk_load: `tuple_key` una volta per riga** invece di tre (~6 %).
      Fatto in parte (9b73a2e): 855–867 K righe/s; il controllo di unicità (`executor.c:1826`) la ricalcola ancora.
- [x] **B4. bulk_load: nessun checkpoint dentro la transazione**; il checkpoint aspetta il COMMIT.
      Non serve (2026-12-22): contato con un contatore provvisorio in do_checkpoint, nel bench bulk_load non parte nessun checkpoint; toglierlo dentro le transazioni non cambia niente (864–876 K righe/s in tutti e due i casi).
- [x] **B5. readers_16: niente LockSet da 22 KB per lettura**: una lettura senza lock di riga non lo alloca,
      oppure il LockSet resta per connessione.
      Fatto (40f70c3): slot per thread; readers_16 2,49 → 2,51 M/s, nel rumore (SQLite 2,52–2,59 M).
- [x] **B6. cold_lookup: radice della PK caricata all'apertura della tabella.**
      Fatto (97eafaf): cold_lookup 90,6 → 95–99 K/s (SQLite 89–95 K). Resta ~0,8 µs del primo comando e la
      pagina interna (~1,5 µs) se l'albero ha tre livelli.
- [x] **B7. rollback: parser 15 %, `mi_on_insert` 13 %, lock di riga 7 %**: cache dei comandi preparati per il
      testo ripetuto, indice in memoria aggiornato solo al COMMIT, lock di riga più leggeri.
  Profilato (2026-12-22): ~14 µs a giro (BEGIN, INSERT di 10 righe, ROLLBACK), contro ~11 µs di SQLite (0,76×). INSERT 41%, ROLLBACK 22% (`wal_undo_tx_cache` 11%, `invalidate_after_cache_undo` 7%), lexer 10%, parser 7,5%, `stmt_locks` 7,7%; circa metà del tempo è in libc (115 allocazioni e 45 KB a giro). Fatto: una sola ricerca nel catalogo per tabella in `rows_after_undo` (+2%, 70,6–71,6 K/s). Per arrivare a 1,0 servono passi grandi: diario degli indici senza malloc per chiave, BEGIN/ROLLBACK senza lexer e parser, meno azzeramenti dei nodi.
  Fatto (2026-12-23): chiavi corte del diario degli indici dentro la voce, vettori dei titolari dei lock riusati, BEGIN/COMMIT/ROLLBACK analizzati una volta sola: da 78,1–79,3 a 85,3–85,6 K giri/s in una prova a parte (+8–9 %), ~11,7 µs a giro. In `bench_suite --only rollbacks` 66–74 K/s contro 78–90 K di SQLite: ancora circa 0,8×. Il profilo ora è piatto (INSERT ~8,4 µs): restano come idee i malloc delle Tuple in `exec_insert` e dei record in `wal_undo_tx_cache`, e l'azzeramento dei nodi (3352 byte a statement).
- [x] **B8. range_scan**: profilare (`gprof` o `-pg`, perf non c'è) e scrivere qui le prime tre voci.
  Profilato (2026-12-22): con il binario attuale 7,1–7,9 M righe/s contro 8,6–9,2 M di SQLite (il 4,5 M di prima era un binario vecchio). Per 1000 righe ~120 µs: scansione ~51 µs (COUNT(*)), il resto a costruire l'uscita. Prime voci di gprof: `view_push` 18% (copia la riga nell'arena), `rows_result_ex` 18% (terza copia dei testi), `orows_set` 14% + `eval_expr` 11% (seconda copia). Ogni passo è già snello: per guadagnare serve scrivere la riga vista direttamente nel risultato quando la SELECT è solo colonne, senza ORDER BY, DISTINCT e GROUP BY (niente Tuple in arena e niente ORows).
  Fatto (2026-12-22): nella SELECT semplice su una tabella i testi delle colonne restano quelli delle righe lette (vivono fino a plan_free), senza la seconda copia: 8,07–8,12 M righe/s (SQLite 8,9–9,2 M). La scrittura diretta resta un'idea.

## 2. Test

- [x] **T1. `chat_md` provato da solo**: titoli, elenchi, blocchi di codice lunghi a capo, UTF-8, testo vuoto,
      altezza uguale fra conteggio e disegno.
      Fatto: `chat_md` sta in `src/widgets/chat_md.c`; `tests/test_chat_md.c` (124 controlli, falliscono se si toglie
      il controllo UTF-8 o se misura e disegno divergono).
- [x] **T2. Chat dell'assistente vista a schermo**: trascinamento del bordo, puntini, fumetti; servono Xvfb o una
      prova con il backend finto che legge i pixel.
      Fatto: `make test-chat` (`tests/check_chat.py`, in CI sotto xvfb) contro un finto modello locale: bolla, tre puntini
      che si muovono, blocco SQL, bordo trascinato di 80 px e larghezza salvata; fallisce se i puntini mancano o stanno fermi.
- [x] **T3. Larghezza della chat salvata** in `settings.ini` e ripresa all'avvio, con un test.
  Fatto: `chat_width` (Assistente, 280–4000, predefinita 400) si salva al rilascio del bordo; `test_settings` ne prova il giro salva/carica.
- [x] **T4. Copertura ≥ 87 %**: i file più scoperti di `make coverage` prima, con prove vere e non di facciata.
      Fatto: 88,8 % (54416/61273 righe). `test_sql_text`, `test_line_edit` e `test_service`: le prime prove hanno trovato
      difetti veri (vedi CHANGELOG): formattatore SQL, incolla che spezzava un carattere, opzioni perse da `--install-service`.
- [x] **T5. Prove di carico più lunghe in CI** (soak di 10 minuti con SIGKILL) senza superare il tempo del job.
      Fatto: job `soak` a parte nella CI (limite 20 minuti), in parallelo agli altri: carico misto, SIGKILL ogni 20–60 s,
      esce con errore se una scrittura confermata si perde.

## 3. Peso e memoria

- [x] **O1. GUI sotto 4,3 MiB**: cercare con `nm --size-sort` i simboli più grossi aggiunti da AS1/AS2 e Learn.
  Fatto: niente tabelle di unwind negli eseguibili Linux (`-fno-asynchronous-unwind-tables -fno-unwind-tables`; il C qui non le usa). GUI strippata da 4 544 896 a 4 274 560 byte (4,08 MiB), segvault-server da 2 611 936 a 2 419 424. I simboli più grossi sono i 4 font (~730 KB): restano.
- [x] **T6. `multi read` sotto TSan a volte non cede**: nella release 2.2.0 (CI) la lettura 6 (LEFT JOIN in una tabella derivata) ha ceduto una volta in 14 s, 1 scrittura invece di > 20; in locale cede ~23 000 volte. Le uscite silenziose di `ry_first` (`rv_build` fallito, `g_stmt_rw` occupato) non si contano: aggiungere un contatore, capire quale scatta e rendere il test non dipendente dai tempi.
  Fatto (2026-12-23): `db_reader_skips` conta le tre uscite e il test le stampa; in locale scatta solo «statement non sicuro in attesa», e mai durante `multi read`. Su 2 CPU con TSan lo stesso sintomo si riproduce sulle letture 7 e 8: lo scrittore aspetta una lettura che ha finito la scansione e lavora sulle righe caricate (subquery correlate), dove non si cede. Che sia anche la causa della lettura 6 in CI è probabile, non provato: se ricapita, il log ora lo dice. Il test continua (al massimo 30 s) finché ha visto oltre 20 scritture e una cessione.
- [x] **T7. Cedere il motore anche dopo la scansione**: join, raggruppamenti, subquery correlate e ordinamento sulle righe già caricate tengono il motore fino alla fine; una lettura lunga in quella fase ferma gli scrittori.
  Fatto (2026-12-23): join, gruppi, subquery correlate, DISTINCT, HAVING e chiavi di ordinamento cedono dopo almeno
  0,5 ms di lavoro; prima lo scrittore aspettava tutta la lettura (204–378 ms), ora la transazione più lenta è 2–3 ms.
  Anche il tempo massimo ferma la lettura lì. Non cedono ancora: il `qsort` finale, le funzioni finestra,
  l'ordinamento di una UNION e il lavoro dentro una pagina di un join che scorre la tabella a blocchi.
- [x] **O2. RSS della GUI con la chat aperta** misurato in `bench/footprint.py`, soglia 20 MB.
  Fatto (2026-12-23): 17,4 MB (chat vuota), 0,6 più della schermata iniziale; `--max-chat-rss-mb 20` in CI.

## 4. Bloccate o rimandate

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
