# SegVaultDB — Piano: chiudere i divari con SQLite, prove sulla GUI, peso (dal 2026-12-23)

Riscritto il 2026-12-23 a piano precedente chiuso. I piani vecchi sono nella storia di git: `git show 9ba7f91:TODO.md`,
`git show bdb99ce:TODO.md`, `git show 7cd8b1a:TODO.md`, `git show 9cd3229:TODO.md`. Ciò che è fatto sta in `CHANGELOG.md`.

Niente funzioni nuove, tranne S1 (chiesta dall'utente): si misura, si accelera, si prova di più e si toglie peso. Le
voci sono in ordine: si parte dalla prima aperta.

## I punti di forza da difendere

SegVault deve restare **piccolo, leggero, veloce e facile**. Un peggioramento oltre la soglia è un bug.

| Misura | Ultima misura | Soglia | Come si misura |
|---|---|---|---|
| Pacchetto Windows (zip) | 3,50 MB (2026-12-22) | 3,6 MB | `make windows dist check-sizes` |
| `segvault-server` (Linux, strip) | 2,43 MB (2026-12-23) | 2,7 MB | `make check-sizes` |
| `segvault` GUI (Linux, strip) | 4,08 MiB (2026-12-23) | 4,5 MiB | `make check-sizes` |
| Server a riposo (RSS) | 5,2 MB (2026-12-22) | 8 MB (CI) | `bench/footprint.py` |
| Avvio del server fino a `/readyz` | 5 ms a freddo, 3 ms a caldo (2026-12-22) | 500 ms (CI) | `bench/footprint.py --max-start-ms` |
| GUI fino al primo fotogramma | 320 ms a freddo, 220 ms a caldo (2026-12-22) | 1 s | `bench/footprint.py` (con un display) |
| GUI alla schermata iniziale (RSS) | 17,0 MB (2026-12-22) | 20 MB | `bench/footprint.py` (VmRSS dopo 7 s) |
| GUI con la chat aperta (RSS) | 17,4 MB (2026-12-23) | 20 MB (CI) | `bench/footprint.py --max-chat-rss-mb` |
| Ricerca per chiave, 8 conn. | 178 k q/s (2026-12-22; 1,6× MariaDB il 2026-12-18) | ≥ MariaDB | `make bench-wire` |
| 4 scrittori sulla stessa tabella | 278 k op/s (2026-12-23) | ≥ 2× uno | `make bench` (`writers_4`) |
| Copertura delle righe (suite intera) | 88,8 % (54416/61273 righe, 2026-12-23) | ≥ 86,4 % totale, nessun file giù di 5 punti | `make coverage` |

## 1. Prestazioni contro SQLite (`make bench`, rapporto SegVault/SQLite, > 1 = più veloce)

Misura del 2026-12-23, dopo C4: è il riferimento di `make bench-baseline` (per ogni motore il valore migliore di tre
giri). Sopra 1: point_lookup 1,34×, preparata 1,43×, range_scan 1,81×, join 2,78×, aggregati 3,49×, update 2,02×, commit
1,16–5,80×, readers_1 1,64×, readers_4 2,03×, readers_16 1,15×, writers_1 3,96×, writers_4 14,5×, writers_4_tables 17,1×,
cold_lookup 1,01×. Sotto 1: bulk_load 0,86× (obiettivo 0,85× raggiunto di misura: attenzione a non perderlo), rollback
0,87× nel riferimento e 0,93× di mediana su cinque giri alternati (obiettivo 0,9×: raggiunto di poco), cold_start 0,98×.

Per confrontare due versioni si alternano i due binari (vecchio, nuovo, vecchio, nuovo…) e si guardano le mediane e se
gli intervalli si sovrappongono: due misure prese in momenti diversi non bastano, la macchina varia di oltre il 5 %.

- [ ] **C5. Cessione del motore, le parti che mancano**: `qsort` finale, funzioni finestra, ordinamento di una UNION,
      lavoro dentro una pagina di un join che scorre la tabella a blocchi. Prova: lo scrittore più lento, come in T7.

Se il rollback torna sotto 0,9×, punti già trovati e non toccati: `lf_read_pos` in `wal.c` (malloc e copia di ogni
record; il CRC va comunque verificato), `row_lock_refine` in `db_locks.c` (ricerca dei doppioni quadratica),
`executor_index_undo` in `memindex.c`, azzeramenti a ogni comando (`parser.c`, `executor.c`, `db_api.c`, `tuple.c`).
cold_start è il 6 % sotto il riferimento della 1.8.1: non indagato, può essere rumore.

## 2. Test

- [ ] **G1. `table_view.c` (36,6 %)**, poi `schema_view.c` (54,6 %) e `textbox.c` (52,1 %): la griglia dei risultati e
      l'editor sono ciò che si usa di più e sono i meno provati. Prove con il backend finto, come `test_dock`.
- [ ] **G2. `result_export.c` (60,7 %) e `migrate_db.c` (61,6 %)**: scrivono i dati dell'utente fuori da SegVault; provare
      gli errori (disco pieno, file non scrivibile) e i valori difficili (NULL, virgolette, a capo, binari).
- [ ] **G3. Pannelli agganciabili**: modalità iniziale (START_ASK), cursore sul bordo, scritte centrate alle scale 1,25,
      1,5 e 2: non ancora visti.
- [ ] **G4. `test_binlog` e `packaging/include/`** presenti solo sul PC dell'utente, fuori da git: decide l'utente.
      La cartella è una copia vecchia degli header (1.10.0); il test include `src/bridge/binlog.h`, che non esiste.

## 3. Peso

- [ ] **W1. File vicini al limite di 3000 righe**: `select.c` 2996, `db_api.c` 2944, `window.c` 2927, `server.c` 2924,
      `parser.c` 2904. Dividere quello che si tocca quando si tocca, senza cambiare il comportamento.

## 4. Siti

- [ ] **S1. Aggiornamenti dei siti in un posto solo** (chiesta dall'utente il 2026-12-23; i dettagli sono una proposta):
      una pagina del pannello Server che per ogni sito mostra la versione del linguaggio (PHP, Node), quella del
      framework (WordPress, Laravel, Symfony, Drupal, Next.js, SvelteKit) e i pacchetti vecchi o con falle note
      (`composer outdated` e `composer audit`, `npm outdated` e `npm audit`), e li aggiorna uno alla volta o tutti.
      Prima di ogni aggiornamento copia la cartella e il database; dopo prova il sito via HTTP e, se non risponde più,
      torna indietro da solo. Le versioni maggiori si confermano a mano.
      Passi, ognuno utile da solo: 1) sola lettura; 2) pacchetti; 3) framework; 4) versione del linguaggio.
      Da riusare: `sites_list`, `site_set_php` e `sites_run_wait` (`src/app/sites.c`), `devtools_version_cmp` e
      `devtools_get_php` (`src/app/devtools.c`), il menu PHP per sito di `sites_view.c`. Diversa da D2, che aggiorna
      SegVault stesso.

## 5. Come riprendere da un altro PC

`git pull`, poi `make -j8 test` e `make full` (la GUI). Tutto il lavoro è su `main`; la voce da cui ripartire è la prima
aperta qui sopra. Per le misure contro SQLite (`make bench`) servono la libreria di sviluppo di sqlite3 e una macchina
scarica.

## 6. Bloccate o rimandate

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

## 7. Prima del prossimo rilascio stabile (numero proposto: 2.3.0, decide l'utente)

1. CI tutta verde sull'ultimo commit di `main`, compresi `analyze` e `macos` (al 2026-12-23 l'ultima tutta verde è su
   `f3d90e4`, prima di C1–C4), e `fuzz.yml` verde sullo stesso codice (parte ogni notte, o a mano).
2. G3 e G2 chiuse: consigliate, sono i pannelli nuovi e i file dell'utente. C5, G1, W1 e S1 possono venire dopo.
3. Tabella in alto rimisurata.
4. Versione e note: `include/common.h`, `editors/vscode/package.json`, `packaging/aur/PKGBUILD` e `.SRCINFO`,
   `docs/API.md`, `README.md`, `README.en.md`, `CHANGELOG.md`, `docs/release-notes-vX.Y.Z.md`; poi `make bench-readme`
   (la tabella dei README è ancora della 1.11.0).
5. Tag `vX.Y.Z`: parte `release.yml`; tutti i pacchetti verdi prima di annunciarlo.
6. `docs/soak-report.md` chiede la prova da 8 ore prima di ogni rilascio: è P5, bloccata. Senza, va scritto nelle note.

## Regole

- Ogni voce chiusa: misura o test che mostra la differenza, riga nel `CHANGELOG.md` sotto "Non rilasciato".
- Rilascio solo con CI, fuzz e pacchetti verdi.
- Prima di un rilascio: l'elenco della sezione 7.
- cppcheck come lo fa la CI (job `analyze`): un solo processo, senza cartella di build. In parallelo o con la cartella
  non vede gli errori che passano da un file all'altro.
