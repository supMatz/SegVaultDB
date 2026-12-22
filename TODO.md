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
| Server a riposo (RSS) | 5,1 MB (2026-12-19) | 8 MB (CI) | `bench/footprint.py` |
| GUI alla schermata iniziale (RSS) | 15,6 MB (2026-12-18) | 20 MB | `smaps_rollup` dopo 7 s |
| Ricerca per chiave, 8 conn. | 181 k q/s, 1,6× MariaDB (2026-12-18) | ≥ MariaDB | `make bench-wire` |
| 4 scrittori sulla stessa tabella | 300 k op/s, 2,2× uno (2026-12-18) | ≥ 2× uno | `make bench` (`writers_4`) |
| Copertura delle righe (suite intera) | 75 % su 10 test su 37 (2026-12-22) | da fissare in T1 | `make coverage` (T1) |

## 1. Ottimizzazione del peso

- [x] **O1. Icona dell'app in due copie** (2026-12-22, 7cd8b1a): `app_icon.h` era `static` e inclusa da `theme.c` e
      `xlib.c`; ora la definisce solo `fonts_embed.c`. GUI Linux da 4,54 a 4,45 MB.
- [x] **O2. Pacchetto Windows** (2026-12-22): l'ICO conteneva bitmap non compresse (372 KB, collegata in entrambi
      gli `.exe`); ora ogni misura è un PNG (112 KB, Vista e successivi), −260 KB per `.exe` e −90 KB nello zip.
      Lo zip resta 3,50 MB perché AP1, AP4 e Q3 hanno aggiunto codice; la soglia passa a 3,6 MB ed è in
      `make check-sizes` (con gli `.exe` Windows strip). Provato `-ffunction-sections` con `--gc-sections`: peggio
      (la .bss del server diventa .data, 2,58 → 3,26 MB), scartato.
- [ ] **O3. Font incorporati (728 KB)**: quattro TTF da 173–203 KB. Togliere i glifi che l'interfaccia non può
      mostrare (fuori da Latin, Latin-1, Latin Extended-A, punteggiatura, frecce, box drawing) con uno strumento nostro,
      senza fontTools; stesse larghezze e test di rendering.
- [x] **O4. Memoria statica** (2026-12-22, nessun cambio): `g_ring` del binlog (270 KB in .bss) si scrive solo
      in `lv_publish`, cioè solo se c'è almeno un ascoltatore SSE (`g_live_n > 0`), e solo le pagine degli slot
      usati. Senza query reattive aperte le pagine restano vergini e non contano nella RSS.

## 2. Test

- [ ] **T1. `make coverage` sulla suite intera**: build `-O0 --coverage` in una cartella a parte, tutti i test di
      `make test`, rapporto per file (gcov JSON fuso da uno script nostro; gcovr e lcov non ci sono). Fissare la
      soglia nella tabella in alto e la copertura per file in un baseline, come per i benchmark.
- [ ] **T2. Buchi di copertura** (misura parziale del 2026-12-22, da rifare con T1): `eval_mysql.c` 22 %,
      `eval_date.c` 41 %, `parse_load.c` 61 %, `infoschema.c` 66 %, `auth.c` 57 %, `rewrite.c` 14 %, `tls.c` 17 %,
      `mail.c` 22 %, `binlog.c` 65 %. Test per le funzioni più usate dai siti (date, stringhe, `information_schema`).
- [ ] **T3. Tempo della suite**: misurare ogni test; i più lenti (`test_durability` 112 s, `test_sql` 37 s a -O0) si
      dividono o si accorciano senza perdere casi.
- [ ] **T4. Controlli di tempo fragili**: il controllo "4 letture in parallelo" di `test_server` fallisce nelle build
      lente (coverage, sanitizer). Confrontare con una misura fatta nello stesso processo invece che con un tempo fisso.
- [ ] **T5. Sanitizer su più test**: `make test-asan` copre engine, btree, sql ed examples; aggiungere server, web,
      sessions, durability e binlog, almeno nella CI settimanale.
- [ ] **T6. Fuzz**: corpus iniziali salvati nel repository per i bersagli senza (`tests/fuzz/corpus/`), così la CI
      parte da input validi invece che da zero.

## 3. Prestazioni

- [ ] **R1. Rimisurare la tabella in alto** con `make bench`, `make bench-wire`, `bench/footprint.py` e la RSS della
      GUI; confrontare con `bench/baseline*.json` (`bench/compare.py`).
- [ ] **R2. Profilo dei benchmark**: build con `-pg` (perf e valgrind non ci sono), le tre funzioni più care di
      `bench_suite` e del filo; correggere ciò che si può senza cambiare il formato su disco.
- [ ] **R3. Tempo di avvio**: server fino a `/readyz` e GUI fino alla prima finestra, a freddo e a caldo; soglia
      nella tabella.

## 4. Bloccate o rimandate (dal piano precedente)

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
