# SegVaultDB — Piano: chiudere i divari con SQLite, prove sulla GUI, peso (dal 2026-12-23)

Riscritto il 2026-12-23 a piano precedente chiuso. I piani vecchi sono nella storia di git: `git show 9ba7f91:TODO.md`,
`git show bdb99ce:TODO.md`, `git show 7cd8b1a:TODO.md`, `git show 9cd3229:TODO.md`. Ciò che è fatto sta in `CHANGELOG.md`.

Niente funzioni nuove: si misura, si accelera, si prova di più e si toglie peso. Le voci sono in ordine: si parte dalla
prima aperta.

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
| 4 scrittori sulla stessa tabella | 275 k op/s (2026-12-23) | ≥ 2× uno | `make bench` (`writers_4`) |
| Copertura delle righe (suite intera) | 88,8 % (54416/61273 righe, 2026-12-23) | ≥ 86,4 % totale, nessun file giù di 5 punti | `make coverage` |

## 1. Prestazioni contro SQLite (`make bench`, rapporto SegVault/SQLite, > 1 = più veloce)

Misura del 2026-12-23. Sopra 1: point_lookup 1,24×, preparata 1,20×, join 2,79×, aggregati 3,44×, update 2,05×, commit
1,13–5,52×, readers_1 1,34×, readers_4 1,62×, writers_4 13,9×. Sotto 1: **bulk_load 0,71×, rollback 0,76×, range_scan
0,85×**, cold_lookup 0,96×, cold_start 0,97×, readers_16 0,98×. Obiettivo: i primi tre ≥ 1,0× senza peggiorare gli altri.

Per confrontare due versioni si alternano i due binari (vecchio, nuovo, vecchio, nuovo…) e si guardano le mediane e se
gli intervalli si sovrappongono: due misure prese in momenti diversi non bastano, la macchina varia di oltre il 5 %.

- [ ] **C1. Ricerca preparata, −3,8 % dalla 1.8.1** (461 → 444 K/s in 5 giri alternati, intervalli che non si
      sovrappongono; la ricerca non preparata è pari): trovare il commit con `git bisect` e riprendere la differenza.
- [ ] **C2. range_scan ≥ 1,0×**: nella SELECT di sole colonne su una tabella (senza ORDER BY, DISTINCT, GROUP BY) la
      riga letta va scritta direttamente nel risultato, senza Tuple nell'arena né ORows.
- [ ] **C3. bulk_load ≥ 0,85×**: `tuple_key` ancora ricalcolata dal controllo di unicità (`executor.c`), poi lexer
      (~10 %) e `bpt_apply`, `mi_lookup`, `sm_slot` (~8 % ciascuno).
- [ ] **C4. rollback ≥ 0,9×**: malloc delle Tuple in `exec_insert`, malloc dei record in `wal_undo_tx_cache`,
      azzeramento dei nodi (3352 byte a comando).
- [ ] **C5. Cessione del motore, le parti che mancano**: `qsort` finale, funzioni finestra, ordinamento di una UNION,
      lavoro dentro una pagina di un join che scorre la tabella a blocchi. Prova: lo scrittore più lento, come in T7.
- [ ] **C6. `make bench-baseline`** rifatto a C1–C4 chiuse: `bench/baseline.json` è ancora della 1.8.1.

## 2. Test

- [ ] **G1. `table_view.c` (36,6 %)**, poi `schema_view.c` (54,6 %) e `textbox.c` (52,1 %): la griglia dei risultati e
      l'editor sono ciò che si usa di più e sono i meno provati. Prove con il backend finto, come `test_dock`.
- [ ] **G2. `result_export.c` (60,7 %) e `migrate_db.c` (61,6 %)**: scrivono i dati dell'utente fuori da SegVault; provare
      gli errori (disco pieno, file non scrivibile) e i valori difficili (NULL, virgolette, a capo, binari).
- [ ] **G3. Pannelli agganciabili**: modalità iniziale (START_ASK), cursore sul bordo, scritte centrate alle scale 1,25,
      1,5 e 2: non ancora visti.
- [ ] **G4. `test_binlog` e `packaging/include/`** presenti solo sul PC dell'utente, fuori da git: decide l'utente.

## 3. Peso

- [ ] **W1. File vicini al limite di 3000 righe**: `select.c` 2996, `db_api.c` 2944, `window.c` 2927, `server.c` 2924,
      `parser.c` 2904. Dividere quello che si tocca quando si tocca, senza cambiare il comportamento.

## 4. Come riprendere da un altro PC

`git pull`, poi `make -j8 test` e `make full` (la GUI). Tutto il lavoro è su `main`; la voce da cui ripartire è la prima
aperta qui sopra. Per C1–C4 servono sqlite3 di sviluppo e una macchina scarica.

## 5. Bloccate o rimandate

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
