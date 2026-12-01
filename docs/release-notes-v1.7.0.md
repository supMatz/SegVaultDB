# SegVault 1.7.0 (bozza, non pubblicata)

Motore più veloce e più concorrente, pronto per moli di dati grandi: letture in parallelo sul protocollo MySQL,
group commit, lock per riga, indici su disco che non riempiono la memoria, password di root sulle installazioni
nuove. Niente cambia su disco: una cartella dei dati della 1.6 si apre così com'è (le versioni precedenti ignorano
i nuovi indici su disco e li ricostruiscono).

## Confronto con i competitor

Misure del 2 dicembre 2026 su una macchina con 16 CPU e disco NVMe, una dopo l'altra, con la stessa durabilità per
tutti (SegVault `synchronous = FULL`, MariaDB `innodb_flush_log_at_trx_commit = 1`). **Rapporto** = SegVault diviso
competitor: **×2,17** = 2,17 volte meglio, ×0,91 = al 91 %. In grassetto dove SegVault è avanti di almeno il 5 %.
Si rifanno con `make bench-wire` (MariaDB) e `make bench` (SQLite).

### Server MySQL: SegVault contro MariaDB 10.11 (la versione di XAMPP)

Lo stesso client C sul protocollo MySQL, una connessione per thread. Due misure: 100 000 righe (tutto in memoria) e
5 milioni di righe con 256 MB di cache delle pagine a testa (i dati non ci stanno).

| scenario | 100 000 righe: SegVault | MariaDB | rapporto | 5 milioni: SegVault | MariaDB | rapporto |
|---|---:|---:|---:|---:|---:|---:|
| caricamento (`INSERT` da 500 righe) | 532 105 righe/s | 245 492 | **×2,17** | 374 186 | 282 751 | **×1,32** |
| ricerca per chiave, 1 connessione | 27 807 q/s | 16 416 | **×1,69** | 25 488 | 9 132 | **×2,79** |
| ↳ latenza p99 | 0,048 ms | 0,086 ms | **×1,79** | 0,061 ms | 0,441 ms | **×7,23** |
| ricerca per chiave, 8 connessioni | 179 881 q/s | 114 355 | **×1,57** | 169 610 | 85 602 | **×1,98** |
| ricerca per chiave, 32 connessioni | 224 902 q/s | 187 897 | **×1,20** | 219 139 | 175 132 | **×1,25** |
| indice secondario `= v ORDER BY id LIMIT 5` | 150 376 q/s | 72 008 | **×2,09** | 134 770 | 70 141 | **×1,92** |
| scansione completa con filtro | 1 572 q/s | 984 | **×1,60** | 32 | 8 | **×4,00** |
| pagina "WordPress" (12 query, un `UPDATE`) | 747 pagine/s | 823 | ×0,91 | 32 | 8 | **×4,00** |
| ↳ latenza p99 della pagina | 13,3 ms | 16,0 ms | **×1,20** | 285 ms | 1 193 ms | **×4,19** |
| intervallo di 1 000 righe, 8 connessioni | 5,20 M righe/s | 5,46 M | ×0,95 | 5,20 M | 5,33 M | ×0,98 |
| `INSERT` in autocommit, 1 connessione | 1 147 commit/s | 1 108 | ×1,03 | 1 097 | 1 083 | ×1,01 |
| `INSERT` in autocommit, 8 connessioni | 4 511 commit/s | 4 167 | **×1,08** | 4 400 | 4 300 | ×1,02 |
| `UPDATE` di righe diverse, 8 connessioni | 4 321 /s | 4 214 | ×1,03 | 4 443 | 4 361 | ×1,02 |
| memoria del server (RSS) | 54 MB | 268 MB | **×4,9 meno** | 802 MB | 382 MB | ×0,48 |
| spazio su disco | 14 MB | 154 MB | **×10,8 meno** | 352 MB | 661 MB | **×1,9 meno** |

### Motore incorporato: SegVault contro SQLite 3.54

Gli stessi scenari con lo stesso SQL nello stesso processo (SQLite in modalità WAL), mediana di 3 esecuzioni.

| scenario | SegVault | SQLite | rapporto |
|---|---:|---:|---:|
| commit con `synchronous = NORMAL` | 155 k/s | 31,3 k | **×4,97** |
| 8 sessioni che confermano insieme (`FULL`) | 4,8 k/s | 1,1 k | **×4,52** |
| 8 sessioni sulla stessa tabella (`FULL`) | 4,5 k/s | 1,1 k | **×4,25** |
| scrittori concorrenti, 1 / 4 | 102 k / 88,3 k | 26,9 k / 24,6 k | **×3,81 / ×3,59** |
| commit con `synchronous = OFF` | 161 k/s | 43,1 k | **×3,73** |
| scansione completa + `GROUP BY` | 76,1 q/s | 29,0 | **×2,62** |
| lettori concorrenti, 4 | 1,19 M/s | 673 k | **×1,77** |
| `JOIN` + filtro + `GROUP BY` | 29,3 q/s | 17,2 | **×1,70** |
| `UPDATE` per chiave, 100 per transazione | 51,9 k/s | 31,9 k | **×1,62** |
| lettori, 1 | 305 k/s | 220 k | **×1,38** |
| commit con `synchronous = FULL` | 1,2 k/s | 1,1 k | **×1,11** |
| lettori concorrenti, 16 | 2,56 M/s | 2,60 M | ×0,99 |
| ricerca per chiave (testo SQL) | 210 k/s | 212 k | ×0,99 |
| ricerca per chiave preparata | 321 k/s | 364 k | ×0,88 |
| prima ricerca dopo la riapertura | 61,7 k/s | 92,8 k | ×0,67 |
| caricamento (`INSERT` da 500 righe) | 750 k righe/s | 1 299 k | ×0,58 |
| intervallo di 1 000 righe | 5,18 M righe/s | 9,09 M | ×0,57 |
| `ROLLBACK` di 10 righe | 26,2 k/s | 83,2 k | ×0,31 |
| apertura del database + prima query | 464 /s | 2,5 k | ×0,19 |

**Dove siamo ancora indietro, e su cosa stiamo lavorando:**
- memoria con dati più grandi della cache: ×0,48 contro MariaDB, era ×0,22 prima di questa versione;
- pagina mista con 100 000 righe: ×0,91, perché uno statement di scrittura ferma ancora le letture per la sua durata;
- contro SQLite nel processo: `ROLLBACK`, apertura del database, intervalli e caricamento.

## Novità

- **Letture in parallelo sul protocollo MySQL:** le `SELECT` di connessioni diverse, testuali o preparate, non
  prendono più tutto il motore. Login, `USE` e `COM_INIT_DB` non aspettano gli statement in corso. Una query di
  scrittura entra nel motore una volta sola invece di 8-10.
- **Group commit:** un solo fsync per tutti i `COMMIT` arrivati insieme, fatto fuori dal motore. Con 8 sessioni si
  passa da 1 298 a 4 554 commit/s.
- **Lock per riga:** valgono per `UPDATE` / `DELETE` per chiave primaria, `INSERT … VALUES` (anche nelle tabelle
  figlie di chiavi esterne) e `SELECT … FOR UPDATE` / `FOR SHARE` per chiave. Le transazioni che scrivono righe
  diverse della stessa tabella non si aspettano più.
- **Le letture non aspettano le transazioni aperte:** leggono la versione confermata, anche con gli indici e anche
  nella via in parallelo.
- **Grandi moli di dati:**
  - gli indici su disco servono ricerche, intervalli, `ORDER BY … LIMIT`, `MIN` / `MAX` e colonne con molti doppioni
    dopo un riavvio (5 milioni di righe: la prima ricerca passa da 1,6 s a 0,1 ms);
  - oltre metà della cache gli indici in memoria vanno su disco a ogni checkpoint (opzione `--index-memory MB`);
  - `GROUP BY` usa memoria costante per gruppo (da +858 MB a 0 MB su 5 milioni di righe).
- **Indice secondario con `ORDER BY` per chiave primaria:** `WHERE indice = v ORDER BY id LIMIT n` legge n righe
  invece di tutte quelle della chiave. Un `UPDATE` non tocca più gli indici la cui chiave non cambia.
- **Sicurezza:** una cartella dei dati nuova riceve una password di root generata a caso (`DATI/root-password`,
  leggibile solo dal proprietario, copiabile dal pannello Server). Il tuo utente del sistema entra ancora senza
  password: sul socket Unix sempre, su Linux anche via TCP locale. Gli altri utenti del computer devono darla. Le
  cartelle delle versioni precedenti e `--open` restano in modalità aperta.
- **Benchmark:** `make bench-wire` esegue lo stesso bench sul protocollo MySQL contro MariaDB.
- **Limiti alzati alla misura di MySQL:** fino a 1024 parametri delle procedure, 1024 variabili di `SELECT … INTO`,
  61 tabelle nei `DELETE` / `UPDATE` su più tabelle, e altri ancora.

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
