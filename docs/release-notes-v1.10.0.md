# SegVault 1.10.0

**Un motore per più connessioni.** Le letture di più connessioni sulla stessa tabella ora scalano davvero (7,6× con 8
query). Gli UPDATE in autocommit su tabelle diverse girano in parallelo: 4 scrittori fanno 3,2× uno solo. Gli indici
su disco seguono le scritture invece di essere ricostruiti a ogni checkpoint. `ORDER BY`, funzioni finestra,
`GROUP_CONCAT` e i risultati dei JOIN usano poca memoria anche su tabelle grandi.

**Replica e ripristino come MySQL.** SegVault scrive un binlog nel formato di MySQL 8, e una replica MySQL/MariaDB o
Debezium può leggerlo dal vivo. Con l'archivio del log si torna a un istante preciso, per esempio subito prima di una
migrazione sbagliata.

**Dati:** i formati su disco non cambiano (catalogo v9, log v2). Una cartella dei dati della 1.9.x si apre così
com'è. Come sempre, fate un backup prima di aggiornare.

## Novità

- **Dump di MySQL con tabelle partizionate (P4.25).** `PARTITION BY HASH|KEY|RANGE|LIST`, anche dentro
  `/*!50100 … */`, si importa: le righe stanno in un'unica tabella e `SHOW WARNINGS` riporta l'avviso 1478.
- **Query tra parentesi (P4.27).** `(SELECT …)` e `(SELECT … ORDER BY … LIMIT n) UNION (SELECT …)` come in MySQL,
  anche in `INSERT … SELECT`, `CREATE VIEW`, WITH e tabelle derivate (lo stile di `->union()` in Laravel).
- **ThreadSanitizer su 10 suite e cppcheck bloccante (P3.20).** La release costruisce gli asset solo dopo ASan, TSan e
  i limiti di dimensione.
- **Corsie di scrittura (P1.23).**
  - Un UPDATE in autocommit su una tabella senza chiavi esterne, trigger, colonne generate o alberi su disco non
    blocca più tutto il motore: gira accanto agli UPDATE delle altre connessioni sulle altre tabelle.
  - Il log scrive le voci di tutte le corsie in attesa con una sola `write()`. `synchronous` FULL e NORMAL restano
    invariati.
  - 4 scrittori su tabelle diverse: ~3,2× uno solo. Sulla stessa tabella 4 scrittori
    non sono più lenti di uno (147 k aggiornamenti al secondo, 7,7× SQLite); il guadagno vero arriva con i lock di riga
    (P1.25).
  - Lexer e parser di `INSERT`, `UPDATE`, `DELETE`, `SELECT` e `REPLACE` lavorano fuori dal lock esclusivo.
- **Letture parallele davvero parallele (P1.14).** Una pagina già in memoria si legge in modo condiviso: 8 query
  sulla stessa tabella scalano di 7,6 volte.
- **Gli indici su disco seguono le scritture (P1.15).**
  - Il checkpoint copia solo i cammini dell'albero toccati: dopo 4 scritture su 60 000 righe scrive 17 pagine invece
    di tutto l'indice.
  - Una caduta di corrente in qualsiasi punto del checkpoint lascia l'albero vecchio o quello nuovo, mai uno a metà.
  - Intervalli, `ORDER BY … LIMIT` e `MIN` / `MAX` usano l'albero anche dopo le scritture e anche su testi e date:
    un intervallo di 1 000 id su 300 000 righe passa da 13,9 ms a 0,08 ms.
- **Log binario e replica MySQL (P4.4).**
  - `SET GLOBAL log_bin = ON` scrive `binlog.000001` nel formato di MySQL 8, a righe (ROW) e con CRC32.
  - `SHOW BINARY LOGS`, `SHOW MASTER STATUS` / `BINARY LOG STATUS` e `SHOW BINLOG EVENTS` leggono i file veri.
  - Una replica MySQL/MariaDB, Debezium o `mysqlbinlog --read-from-remote-server` si registrano e ricevono il flusso
    degli eventi, con un heartbeat ogni 15 s.
  - Mancano ancora `PURGE BINARY LOGS`, `FLUSH BINARY LOGS`, `sql_log_bin = 0` e i GTID.
- **Ripristino a un istante (P4.4).** Con `SET GLOBAL wal_archive = ON` il log si archivia invece di cancellarsi.
  `RESTORE FROM 'cartella' UNTIL '2026-12-11 10:00:00'` riparte dall'ultimo backup e si ferma all'istante chiesto; i
  dati di prima restano in `before-restore`.
- **Query grandi a memoria costante (P1.14).**
  - `ORDER BY` senza `LIMIT` ordina a pezzi su disco: su un milione di righe il picco scende da +371 MB a +35 MB.
  - I risultati dei JOIN e delle query preparate partono al client a blocchi.
  - Funzioni finestra e `GROUP_CONCAT … ORDER BY` funzionano anche sui join grandi: su 20 milioni di combinazioni la
    memoria scende da 2 418 a 1 197 MB.
- **Scritture più veloci con molte sessioni.** Il cambio di sessione non copia più i savepoint vuoti e la tabella dei
  lock ha un indice hash, quindi le transazioni con migliaia di righe bloccate non rallentano più.
- **Designer veloce anche con centinaia di tabelle.** Con 300 tabelle un fotogramma passa da 35 ms a 0,15 ms. Le linee
  ER sono solo orizzontali e verticali e non saltano mentre si sposta una tabella.
- **Pannello Server.**
  - Il server non parte più da solo aprendo il pannello: serve *Start server*, così un clic per sbaglio non apre
    porte.
  - Il pannello ha la sua barra dei menu: File, Server, Vista, Siti, Strumenti, Impostazioni e Aiuto.
- **Versioni di PHP scaricate e verificate (P4.7).** Su Windows il pannello Strumenti aggiunge PHP 8.5, 8.4 o 8.3 con
  un clic e controlla lo SHA-256 pubblicato su windows.php.net. `get-php.cmd 8.3` fa lo stesso.
- **Editor.** Dopo un doppio o triplo clic, trascinando si selezionano parole o righe intere.
- **Compatibilità.**
  - Adminer e phpMyAdmin sono provati nella CI, con esportazione e reimportazione. `SHOW PRIVILEGES` e `SHOW GRANTS`
    per l'amministratore rispondono come MySQL.
  - Connector/J (Java) trova tutte le variabili che legge alla connessione, e `DatabaseMetaData.getTables` elenca le
    tabelle: in `HAVING` un alias della SELECT vale prima di una colonna omonima e, senza `GROUP BY` né aggregati,
    `HAVING` filtra riga per riga come in MySQL.
- **Correzioni.**
  - `BIGINT UNSIGNED` oltre 2^63 con `ORDER BY … LIMIT`, `MIN` / `MAX` e intervalli su una colonna indicizzata.
  - Un trigger `BEFORE` con `SET NEW.c = NEW.c` leggeva memoria già liberata (trovato dal fuzz notturno).
  - Se un'altra connessione cancellava il database corrente di una sessione e ne creava un altro, la sessione poteva
    finire sul database nuovo; ora resta sul nome, come in MySQL.
  - Le pagine in attesa di essere liberate sopravvivevano a un ripristino da backup nello stesso processo.
- **Codice.** `db_api.c` è diviso in `db_session_rw.c` (P3.17) e `make check-sizes` torna verde.

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
