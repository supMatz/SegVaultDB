# Replica e ripristino a un istante

## Il sorgente

Un SegVault scrive il binlog con `SET GLOBAL log_bin = ON` (file `binlog.000001`, `binlog.000002`, … nella cartella
dei dati, un file nuovo a ogni avvio). Il formato è quello di MySQL 8, a righe e con CRC32: lo leggono anche una
replica MySQL o MariaDB, Debezium e `mysqlbinlog --read-from-remote-server`. Il server deve ascoltare il protocollo
MySQL (`--mysql-port`).

Il sorgente può anche essere un MySQL 8 o un MariaDB, con `binlog_format = ROW`.

## La replica

```sh
SEGVAULT_REPLICA_PASSWORD=segreto segvault-server --mysql-port 3307 \
    --replica-of db1.example.com:3306 --replica-user repl /var/lib/segvault-replica
```

- La replica si collega al sorgente, chiede il binlog e applica le righe: un INSERT diventa `REPLACE INTO`, UPDATE e
  DELETE cercano la riga per chiave primaria (senza chiave, per uguaglianza di tutte le colonne, una riga alla volta).
  DDL e `CREATE TRIGGER` / `PROCEDURE` arrivano come testo e si eseguono così.
- I trigger e le cascate delle chiavi esterne non girano sulla replica: le righe che hanno prodotto sul sorgente sono
  già nel binlog.
- La posizione si salva in `DATA_DIR/replica.pos` (`file` e `posizione`, una riga ciascuno) a ogni transazione
  confermata, dopo aver scritto la transazione su disco. Al riavvio la replica riparte da lì.
- Se la connessione cade, la replica riprova dopo 1 s, 2 s, 4 s, … fino a 60 s. Un errore nell'applicare un evento
  la ferma (`replica stopped` nel registro): il server resta acceso, si corregge la causa e lo si riavvia.
- La password è in `SEGVAULT_REPLICA_PASSWORD` o nel file indicato da `SEGVAULT_REPLICA_PASSWORD_FILE`. L'utente
  predefinito è `root`. Su MySQL l'utente della replica deve usare `mysql_native_password` (oppure
  `caching_sha2_password` con la password già in cache sul sorgente) e avere `REPLICATION SLAVE`.

### Partire da dati che esistono

Senza `replica.pos` e senza `--replica-from` la replica legge dal primo file del binlog. Se il sorgente ha già dati:

1. sul sorgente `SHOW MASTER STATUS` (file e posizione), poi un dump o un backup degli stessi dati;
2. caricarli nella cartella della replica (`segvault-server DIR --import FILE`, o il backup copiato);
3. avviare la replica con `--replica-from binlog.000003:1534` (i valori del punto 1).

`--replica-from` vale solo finché non c'è `replica.pos`; per ripartire da capo si cancella `replica.pos`.

### Limiti

- Le colonne `ENUM`, `SET`, `BIT`, `JSON` e `GEOMETRY` di un sorgente MySQL o MariaDB fermano la replica con
  `column type N is not supported by the replica`.
- Il binlog `STATEMENT` o `MIXED` ferma la replica: serve `ROW`.
- Applicazione *almeno una volta*: dopo una caduta fra l'applicazione di una transazione e il salvataggio di
  `replica.pos` la transazione si riapplica. Con le chiavi non cambia nulla (`REPLACE`, UPDATE e DELETE per chiave);
  in una tabella senza chiave primaria un INSERT ripetuto duplica la riga, e un DDL ripetuto (`CREATE TABLE` già
  fatto) ferma la replica.
- La replica non è in sola lettura: chi ci scrive direttamente la allontana dal sorgente. Niente replica circolare né
  GTID.

## Ripristino a un istante

Con `SET GLOBAL wal_archive = ON` il log delle scritture si archivia invece di cancellarsi. Dopo un errore (una
`DELETE` sbagliata):

```sql
RESTORE FROM '/backup/segvault-20261221-100000' UNTIL '2026-12-21 10:42:00';
```

riparte da quel backup, riapplica il log archiviato fino all'istante chiesto e si ferma lì; i dati di prima restano in
`before-restore`.
