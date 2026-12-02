# SegVault 1.8.0

Meno memoria con dati grandi, import ed export di file SQL di qualunque dimensione, apertura del database e query più
veloci, codice del motore riorganizzato. Niente cambia su disco: una cartella dei dati della 1.7 si apre così com'è.

## Confronto con i competitor

Misure del 2 dicembre 2026 su una macchina con 16 CPU e disco NVMe, una dopo l'altra, con la stessa durabilità per
tutti (SegVault `synchronous = FULL`, MariaDB `innodb_flush_log_at_trx_commit = 1`). **Rapporto** = SegVault diviso
competitor: **×2,41** = 2,41 volte meglio. Si rifanno con `make bench-wire` (MariaDB) e `make bench` (SQLite).

### Server MySQL: SegVault contro MariaDB 10.11 (la versione di XAMPP)

Lo stesso client C sul protocollo MySQL, una connessione per thread. Due misure: 100 000 righe (tutto in memoria) e
5 milioni di righe con 256 MB di cache delle pagine a testa (i dati non ci stanno).

| scenario | 100 000 righe: SegVault | MariaDB | rapporto | 5 milioni: SegVault | MariaDB | rapporto |
|---|---:|---:|---:|---:|---:|---:|
| caricamento (`INSERT` da 500 righe) | 606 749 righe/s | 251 779 | **×2,41** | 443 241 | 279 347 | **×1,59** |
| ricerca per chiave, 1 connessione | 29 707 q/s | 16 952 | **×1,75** | 27 337 | 8 869 | **×3,08** |
| ↳ latenza p99 | 0,043 ms | 0,072 ms | **×1,67** | 0,046 ms | 0,432 ms | **×9,39** |
| ricerca per chiave, 8 connessioni | 183 759 q/s | 114 054 | **×1,61** | 171 909 | 79 387 | **×2,17** |
| ricerca per chiave, 32 connessioni | 223 405 q/s | 185 372 | **×1,21** | 210 957 | 155 987 | **×1,35** |
| indice secondario `= v ORDER BY id LIMIT 5` | 153 691 q/s | 71 289 | **×2,16** | 128 894 | 68 744 | **×1,88** |
| scansione completa con filtro | 4 572 q/s | 984 | **×4,65** | 82,7 | 8,0 | **×10,3** |
| pagina "WordPress" (12 query, un `UPDATE`) | 1 381 pagine/s | 846 | **×1,63** | 80 | 8 | **×10,0** |
| ↳ latenza p99 della pagina | 7,8 ms | 16,3 ms | **×2,09** | 111 ms | 1 226 ms | **×11,1** |
| intervallo di 1 000 righe, 8 connessioni | 5,63 M righe/s | 5,44 M | ×1,03 | 5,49 M | 5,24 M | ×1,05 |
| `INSERT` in autocommit, 1 connessione | 1 106 commit/s | 1 111 | ×1,00 | 1 167 | 1 089 | **×1,07** |
| `INSERT` in autocommit, 8 connessioni | 4 373 commit/s | 4 219 | ×1,04 | 4 533 | 4 254 | **×1,07** |
| `UPDATE` di righe diverse, 8 connessioni | 4 623 /s | 4 278 | **×1,08** | 4 328 | 4 438 | ×0,98 |
| memoria del server (RSS) | 49 MB | 261 MB | **×5,4 meno** | 365 MB | 382 MB | ×1,05 meno |
| spazio su disco | 14 MB | 154 MB | **×10,7 meno** | 351 MB | 661 MB | **×1,9 meno** |

I commit con fsync (`INSERT` / `UPDATE` in autocommit) sono limitati dal disco per entrambi: le differenze di pochi
punti sono rumore. Nella 1.7 la memoria con 5 milioni di righe era ×0,48 (802 MB contro 382) e la pagina mista ×0,91.

### Motore incorporato: SegVault contro SQLite 3.54

Gli stessi scenari con lo stesso SQL nello stesso processo (SQLite in modalità WAL), mediana di 3 esecuzioni.

| scenario | SegVault | SQLite | rapporto |
|---|---:|---:|---:|
| commit con `synchronous = NORMAL` | 185 k/s | 32,1 k | **×5,76** |
| commit con `synchronous = OFF` | 196 k/s | 44,0 k | **×4,46** |
| 8 sessioni sulla stessa tabella (`FULL`) | 4,6 k/s | 1,0 k | **×4,46** |
| 8 sessioni che confermano insieme (`FULL`) | 4,6 k/s | 1,1 k | **×4,39** |
| scrittori concorrenti, 1 / 4 | 117 k / 99,4 k | 27,8 k / 24,6 k | **×4,21 / ×4,05** |
| scansione completa + `GROUP BY` | 80,6 q/s | 29,3 | **×2,75** |
| `JOIN` + filtro + `GROUP BY` | 45,5 q/s | 17,7 | **×2,57** |
| `UPDATE` per chiave, 100 per transazione | 66,1 k/s | 32,5 k | **×2,03** |
| lettori concorrenti, 4 | 1,24 M/s | 703 k | **×1,77** |
| lettori, 1 | 336 k/s | 227 k | **×1,48** |
| ricerca per chiave (testo SQL) | 296 k/s | 217 k | **×1,37** |
| ricerca per chiave preparata | 505 k/s | 370 k | **×1,37** |
| commit con `synchronous = FULL` | 1,2 k/s | 1,1 k | **×1,14** |
| apertura del database + prima query | 2,7 k/s | 2,6 k | **×1,07** |
| lettori concorrenti, 16 | 2,66 M/s | 2,61 M | ×1,02 |
| intervallo di 1 000 righe | 8,58 M righe/s | 9,57 M | ×0,90 |
| prima ricerca dopo la riapertura | 75,3 k/s | 92,2 k | ×0,82 |
| caricamento (`INSERT` da 500 righe) | 815 k righe/s | 1 321 k | ×0,62 |
| `ROLLBACK` di 10 righe | 48,5 k/s | 83,5 k | ×0,58 |

**Dove siamo ancora indietro:** solo contro SQLite incorporato nel processo, su caricamento e `ROLLBACK`: ogni riga
scritta passa da indice in memoria, versioni per le letture concorrenti (MVCC) e record del log, che SQLite non ha.
Sul protocollo MySQL, contro il database di XAMPP, il caricamento è ×1,6-×2,4.

## Novità

- **Memoria con dati più grandi della cache:** 5 milioni di righe con 256 MB di cache, da 802 a 365 MB (meno di
  MariaDB). La cache poteva tenere fino al doppio della sua dimensione, le pagine stavano in mezzo alle altre
  allocazioni e la memoria liberata non tornava al sistema; gli indici in memoria tengono ogni chiave una volta sola.
- **Import ed export di file SQL di qualunque dimensione:** i dump di MySQL / MariaDB / phpMyAdmin e gli script si
  leggono a blocchi da 1 MB e ogni statement parte appena è completo (prima: tutto il file in memoria due volte, e
  oltre i 256 MB un errore). Nella GUI i file sopra i 16 MB mostrano l'avanzamento in MB ed Esc annulla. Nuovi
  comandi `segvault-server --import FILE -d DB [--force]` e `--dump DB FILE`. 1,8 milioni di righe (741 MB)
  importate in 10,4 s con meno di 240 MB di memoria; il dump con 71 MB.
- **Apertura e chiusura del database:** la chiusura non chiama più fsync se non c'è niente da scrivere, le scansioni a
  freddo leggono 32 pagine per chiamata, i checksum delle pagine sono 3 volte più veloci, `COUNT(*)` senza filtri
  conta le righe pagina per pagina. Chiudi + riapri + prima query: da 470 a 2 700 al secondo.
- **Query più veloci:** filtri interi controllati direttamente sui byte della riga (scansione con filtro ×4,6 contro
  MariaDB), risultati in un solo blocco di memoria, parser più rapido: ricerca per chiave nel processo da 226 k a
  296 k al secondo.
- **ROLLBACK** legge il log dalla memoria invece di riaprire il file: da 26 k a 48 k al secondo.
- **Chiusura dopo un import grande:** gli alberi degli indici su disco si costruiscono con memoria limitata
  (ordinamento esterno) invece di caricare in RAM l'indice intero.
- **Correzione:** con `WHERE a = 1 AND b = 2`, `a` senza indice e `b` indicizzata, l'indice di `b` non si usava mai.
- **Struttura del codice:** `executor.c` (15 300 righe) diviso in sette file (valutazione, SELECT, routine, SHOW,
  indici, information_schema); la logica senza interfaccia comincia a uscire dalla cartella dei widget (`src/app/`).

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
