# SegVault 1.8.0

**Letture e scritture non si fermano più a vicenda**: una scrittura lunga lascia passare le letture, una lettura
lunga lascia passare le scritture. Poi meno memoria con dati grandi, import ed export di file SQL di qualunque
dimensione, apertura del database e query più veloci, codice del motore riorganizzato. Niente cambia su disco: una
cartella dei dati della 1.7 si apre così com'è.

## Confronto con i competitor

Misure del 2 dicembre 2026 su una macchina con 16 CPU e disco NVMe, una dopo l'altra, con la stessa durabilità per
tutti (SegVault `synchronous = FULL`, MariaDB `innodb_flush_log_at_trx_commit = 1`). **Rapporto** = SegVault diviso
competitor (per le latenze e la memoria: competitor diviso SegVault): **×2,45** = 2,45 volte meglio, sotto ×1,00 =
peggio. Si rifanno con `make bench-wire` (MariaDB) e `make bench` (SQLite).

### Server MySQL: SegVault contro MariaDB 10.11 (la versione di XAMPP)

Lo stesso client C sul protocollo MySQL, una connessione per thread, 3 s per scenario. Due misure: 100 000 righe
(tutto in memoria, la migliore di 2 esecuzioni per ognuno) e 5 milioni di righe con 256 MB di cache delle pagine a
testa (i dati non ci stanno).

| scenario | 100 000 righe: SegVault | MariaDB | rapporto | 5 milioni: SegVault | MariaDB | rapporto |
|---|---:|---:|---:|---:|---:|---:|
| caricamento (`INSERT` da 500 righe) | 574 544 righe/s | 234 249 | **×2,45** | 430 607 | 263 774 | **×1,63** |
| ricerca per chiave, 1 connessione | 29 593 q/s | 17 056 | **×1,74** | 26 832 | 8 155 | **×3,29** |
| ↳ latenza p99 | 0,044 ms | 0,073 ms | **×1,66** | 0,048 ms | 0,751 ms | **×15,6** |
| ricerca per chiave, 8 connessioni | 182 814 q/s | 113 669 | **×1,61** | 168 319 | 72 663 | **×2,32** |
| ricerca per chiave, 32 connessioni | 225 492 q/s | 184 928 | **×1,22** | 200 677 | 156 072 | **×1,29** |
| indice secondario `= v ORDER BY id LIMIT 5` | 151 471 q/s | 71 530 | **×2,12** | 118 715 | 66 309 | **×1,79** |
| scansione completa con filtro | 4 420 q/s | 980 | **×4,51** | 76,7 | 8,0 | **×9,59** |
| pagina "WordPress" (12 query, un `UPDATE`) | 1 144 pagine/s | 850 | **×1,35** | 69,3 | 8,0 | **×8,66** |
| ↳ latenza p99 della pagina | 9,3 ms | 16,3 ms | **×1,74** | 150 ms | 1 227 ms | **×8,20** |
| intervallo di 1 000 righe, 8 connessioni | 5,60 M righe/s | 5,43 M | ×1,03 | 5,28 M | 5,26 M | ×1,00 |
| `INSERT` in autocommit, 1 connessione | 803 commit/s | 827 | ×0,97 | 832 | 785 | **×1,06** |
| `INSERT` in autocommit, 8 connessioni | 3 186 commit/s | 3 158 | ×1,01 | 3 197 | 3 023 | **×1,06** |
| `UPDATE` di righe diverse, 8 connessioni | 3 284 /s | 3 230 | ×1,02 | 3 094 | 3 211 | ×0,96 |
| memoria del server (RSS) | 47 MB | 268 MB | **×5,7 meno** | 362 MB | 382 MB | ×1,05 meno |
| spazio su disco | 13 MB | 154 MB | **×11,4 meno** | 350 MB | 661 MB | **×1,9 meno** |

I commit con fsync (`INSERT` / `UPDATE` in autocommit) sono limitati dal disco per entrambi: le differenze di pochi
punti sono rumore (con 100 000 righe l'`INSERT` da una connessione ha vinto una esecuzione ciascuno: 773 contro 827,
poi 803 contro 775). Nella 1.7 la memoria con 5 milioni di righe era ×0,48 (802 MB contro 382) e la pagina mista
×0,91.

### Avvio, memoria e disco: SegVault contro MariaDB 10.11

Misure del 3 dicembre (`python3 -I bench/footprint.py`, 3 dicembre 2026, mediana di 5 esecuzioni, 16 CPU, NVMe;
MariaDB 10.11 dall'archivio binario con le impostazioni predefinite, cioè il database che XAMPP, Laragon, FlyEnv ed
EnvKit installano). SegVault, nello stesso processo, serve anche web, PHP, posta e HTTPS.

| | SegVault 1.8.0 | MariaDB 10.11 | rapporto |
|---|---:|---:|---:|
| prima messa in servizio (cartella dati vuota → pronto; MariaDB: `mariadb-install-db` + avvio) | 10,9 ms | 1 791 ms | **×164** |
| avvio con dati esistenti (→ handshake MySQL; SegVault anche HTTP) | 9,4 ms | 74,3 ms | **×7,9** |
| arresto (SIGTERM → uscita) | 114 ms | 264 ms | **×2,3** |
| memoria a riposo (RSS) | 11,7 MB | 221 MB | **×18,9 meno** |
| cartella dati appena creata | < 0,1 MB | 113 MB | — |
| eseguibile (senza simboli di debug) | 1,7 MB | 292 MB (`mariadbd`), 1,1 GB l'archivio | **×170 meno** |

Con PHP (php-cgi 8.5, 4 processi): il server resta a 11,8 MB, i processi php-cgi occupano 106 MB (gli stessi di
php-fpm in uno stack nativo); la prima richiesta PHP risponde in 0,8 ms, la prima di un sito su un'altra versione di
PHP (processi avviati in quel momento) in 21,9 ms. Non misurati qui: le GUI Electron di FlyEnv ed EnvKit e i web
server nginx / Apache (non installati su questa macchina).

### Motore incorporato: SegVault contro SQLite 3.54

Gli stessi scenari con lo stesso SQL nello stesso processo (SQLite in modalità WAL), mediana di 3 esecuzioni.

| scenario | SegVault | SQLite | rapporto |
|---|---:|---:|---:|
| commit con `synchronous = NORMAL` | 176 k/s | 29,9 k | **×5,87** |
| 8 sessioni che confermano insieme (`FULL`) | 3,7 k/s | 771 | **×4,84** |
| 8 sessioni sulla stessa tabella (`FULL`) | 3,6 k/s | 770 | **×4,66** |
| commit con `synchronous = OFF` | 190 k/s | 44,6 k | **×4,26** |
| scrittori concorrenti, 1 | 115 k/s | 27,0 k | **×4,24** |
| scrittori concorrenti, 4 | 99,7 k/s | 25,7 k | **×3,89** |
| scansione completa + `GROUP BY` | 79,2 q/s | 29,3 | **×2,70** |
| `JOIN` + filtro + `GROUP BY` | 45,0 q/s | 17,6 | **×2,56** |
| lettori concorrenti, 4 | 1,22 M/s | 696 k | **×1,75** |
| `UPDATE` per chiave, 100 per transazione | 53,9 k/s | 31,2 k | **×1,73** |
| lettori, 1 | 330 k/s | 224 k | **×1,47** |
| ricerca per chiave preparata | 498 k/s | 367 k | **×1,36** |
| ricerca per chiave (testo SQL) | 286 k/s | 217 k | **×1,32** |
| apertura del database + prima query | 2,7 k/s | 2,5 k | **×1,05** |
| commit con `synchronous = FULL` | 926 /s | 891 | ×1,04 |
| lettori concorrenti, 16 | 2,55 M/s | 2,60 M | ×0,98 |
| intervallo di 1 000 righe | 8,62 M righe/s | 9,61 M | ×0,90 |
| prima ricerca dopo la riapertura | 74,5 k/s | 91,4 k | ×0,81 |
| caricamento (`INSERT` da 500 righe) | 800 k righe/s | 1 302 k | ×0,61 |
| `ROLLBACK` di 10 righe | 48,3 k/s | 84,3 k | ×0,57 |

**Dove siamo ancora indietro:** solo contro SQLite incorporato nel processo, su caricamento, `ROLLBACK`, intervalli e
prima ricerca dopo la riapertura: ogni riga scritta passa da indice in memoria, versioni per le letture concorrenti
e record del log, che SQLite non ha. Sul protocollo MySQL, contro il database di XAMPP, il caricamento è ×1,6-×2,5.
(`UPDATE` per chiave a transazioni da 100 e `commit = FULL` dipendono dall'fsync del disco: nella misura di stamattina
erano ×2,03 e ×1,14.)

### Letture e scritture insieme (novità della 1.8.0)

Stessa macchina, SegVault 1.8.0 contro la 1.8.0 senza questa parte (stesso codice fino al giorno prima):

| scenario | prima | 1.8.0 | rapporto |
|---|---:|---:|---:|
| 1 milione di righe, 2 lettori che scansionano di continuo, 1 scrittore a transazioni brevi: scritture in 2 s | 9 | 19 197 | **×2 133** |
| ↳ attesa media di una scrittura | 226 ms | 0,10 ms | **×2 260** |
| ↳ attesa peggiore di una scrittura | 311 ms | 0,6 ms | **×518** |
| `UPDATE` di 300 000 righe con un lettore per chiave: lettura peggiore durante l'`UPDATE` | ~500 ms (ferma per tutto l'`UPDATE`) | 7,5 ms | **×67** |
| ↳ letture servite durante l'`UPDATE` | 0 | 10 542 | — |

Ogni lettura vede lo stato di un commit (nel test: `COUNT` e `SUM` invariati per transazione, mai uno stato a metà).
Le letture lunghe rallentano quando le scritture sono continue: le scritture hanno il motore per la maggior parte del
tempo, perché scrive una transazione alla volta.

## Novità

- **Una scrittura lunga non ferma più le letture** (P1.17 fase 2, passo A): un `INSERT` / `UPDATE` / `DELETE` lascia
  il motore alle letture in attesa fra una riga e l'altra (ogni 64 modifiche, ogni 256 righe lette o preparate) e
  nessun altro scrittore entra intanto. Le letture vedono la versione confermata, costruita in modo incrementale e
  condivisa (prima la ricostruiva ogni lettura: con un `UPDATE` da 300 000 righe in corso l'`UPDATE` passava da 0,5 a
  100 s).
- **Una lettura lunga non ferma più le scritture** (passo B): una `SELECT` su una tabella che la legge per intero
  lascia il motore a uno scrittore fra una pagina e l'altra, poi continua leggendo la versione del suo inizio (le
  modifiche fatte intanto, anche confermate o annullate, si seguono esattamente). DDL, `VACUUM`, `CALL` e simili
  aspettano invece che queste letture finiscano.
- **Correzione:** una ricerca per chiave in parallelo, su una tabella con righe cancellate (o solo inserite) dalla
  transazione aperta di un'altra sessione, mandava in crash il server; e perdeva le righe a cui quella transazione
  aveva cambiato la chiave.
- **Memoria con dati più grandi della cache:** 5 milioni di righe con 256 MB di cache, da 802 a 362 MB (meno di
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
- **Query più veloci:** filtri interi controllati direttamente sui byte della riga (scansione con filtro ×4,5 contro
  MariaDB), risultati in un solo blocco di memoria, parser più rapido: ricerca per chiave nel processo da 226 k a
  286 k al secondo.
- **ROLLBACK** legge il log dalla memoria invece di riaprire il file: da 26 k a 48 k al secondo.
- **Chiusura dopo un import grande:** gli alberi degli indici su disco si costruiscono con memoria limitata
  (ordinamento esterno) invece di caricare in RAM l'indice intero.
- **Correzione:** con `WHERE a = 1 AND b = 2`, `a` senza indice e `b` indicizzata, l'indice di `b` non si usava mai.
- **Struttura del codice:** `executor.c` (15 300 righe) diviso in sette file (valutazione, SELECT, routine, SHOW,
  indici, information_schema); la logica senza interfaccia comincia a uscire dalla cartella dei widget (`src/app/`).

## Cosa manca per la produzione con molti utenti

Dei sei punti aperti per usare SegVault come database di un sito con dati grandi e molti utenti, la 1.8.0 chiude il
primo (letture e scritture lunghe che si fermano a vicenda). Restano: lock di riga in tutti i casi e `REPEATABLE READ`
con snapshot (P1.18), alberi degli indici mantenuti su disco dalle scritture (P1.15), binlog / replica / ripristino a
un istante (P4.4), prove di scala (100 milioni di righe, ore di carico, centinaia di connessioni) e compatibilità
provata con altri client oltre a PHP (P3.13). Lo stato è in [TODO.md](../TODO.md).

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
