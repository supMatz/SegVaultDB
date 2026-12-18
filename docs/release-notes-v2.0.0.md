# SegVault 2.0.0

La 2.0.0 comprende la 1.11.0, che non è mai stata pubblicata da sola: le sue note restano in
[release-notes-v1.11.0.md](release-notes-v1.11.0.md).

**Account come in MySQL.** Ruoli, permessi per colonna e per routine, limiti di risorse, blocco dell'account,
password scaduta e `REQUIRE SSL`. Transazioni e SQL dinamico dentro le procedure, indici funzionali e invisibili,
24 funzioni e le istruzioni MySQL che mancavano.

**Si passa da XAMPP con un clic.** *Importa da XAMPP* copia anche i database del vecchio MySQL / MariaDB (tabelle,
viste, routine, trigger, eventi), avviandolo da solo se serve. La posta di sviluppo ha una casella per sito.

**Più veloce e più leggero.** Ricerche `MATCH ... AGAINST` con un indice invertito, più scrittori sulla stessa
tabella che scalano (4 connessioni: 300 k op/s, 2,2× una sola), indici tenuti su disco dopo un arresto non pulito.
Il pacchetto Windows pesa 3,0 MB; il server a riposo usa 5 MB di memoria (11 MB con la porta MySQL), contro i 220 MB
di MariaDB.

**Dati:** il catalogo passa alla versione 10. Una cartella della 1.10.x si apre e viene aggiornata al primo avvio;
da quel momento la 1.10.0 rifiuta di aprirla, con un messaggio, senza toccarla. Fate un backup prima di aggiornare.

## Novità

- **Account MySQL (P4.29).** `CREATE ROLE`, `GRANT r TO u`, permessi `SELECT (a, b)` per colonna,
  `GRANT EXECUTE ON PROCEDURE`, `MAX_QUERIES_PER_HOUR` e gli altri limiti, `ACCOUNT LOCK`, `PASSWORD EXPIRE`,
  `REQUIRE SSL`. Le 18 parole di privilegio di MySQL contano davvero.
- **Procedure (P4.28).** `START TRANSACTION`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`, `PREPARE`/`EXECUTE`,
  `GET DIAGNOSTICS`.
- **Importa da XAMPP con i database (P4.13).** Utenti e permessi non vengono copiati.
- **Posta per sito (P4.14).** Il nome utente SMTP AUTH sceglie la casella; `mail()` di PHP va nella casella del sito.
  Il pannello Server mostra gli ultimi 5 messaggi.
- **Schemi `mysql`, `performance_schema`, `sys` di sola lettura (P4.5)**: phpMyAdmin e Workbench non trovano più
  "Unknown database".
- **Indice full-text (P4.3).** EXPLAIN mostra "Full-text index scan".
- **GUI tutta in italiano (P4.15)**; `make test` fallisce se un testo visibile non ha la traduzione.
- **`--import FILE --force`** elenca ogni statement fallito (fino a 100).

## Correzioni

- Le colonne `BIT` e i letterali `b'0101'` di MySQL si importano.
- `DROP PROCEDURE hr.p` da un altro database cancellava la procedura omonima del database corrente.
- Un login MySQL aspettava la fine delle SELECT lunghe.
- `-d /cartella` viene rifiutato: `-d` è il nome del database.

## Limiti noti

- Niente `WITH ADMIN OPTION` né `CURRENT_ROLE()`; la GUI non mostra ancora i ruoli nell'elenco utenti.
- Su Windows `mail()` senza AUTH resta senza casella.
- Il lavoro che resta è in [TODO.md](../TODO.md).

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
