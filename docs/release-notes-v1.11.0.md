# SegVault 1.11.0

**Account come in MySQL.** Ruoli, permessi per colonna e per singola routine, limiti di risorse per utente, blocco
dell'account, password scaduta e `REQUIRE SSL`. Le 18 parole di privilegio di MySQL ora contano davvero: `CALL` vuole
`EXECUTE`, un trigger vuole `TRIGGER`. Gli script di provisioning scritti per MySQL girano senza modifiche.

**Procedure più complete.** Transazioni, `PREPARE`/`EXECUTE` e `GET DIAGNOSTICS` dentro le procedure: il classico
gestore che annulla un trasferimento a metà e rilancia l'errore funziona.

**Dati:** il catalogo passa alla versione 10 (indici invisibili). Una cartella della 1.10.x si apre e viene aggiornata
al primo avvio; da quel momento la 1.10.0 rifiuta di aprirla, con un messaggio, senza toccarla. Il file degli utenti
resta leggibile dalla 1.10.0: lì un ruolo appare come un account bloccato. Fate un backup prima di aggiornare.

## Novità

- **Ruoli (P4.29).** `CREATE ROLE`, `DROP ROLE`, `GRANT r TO u`, `REVOKE r FROM u`. Un ruolo riceve privilegi come un
  utente ma non entra mai. I ruoli possono contenere altri ruoli fino a 4 livelli; i cicli sono rifiutati. Sono
  sempre tutti attivi: `SET ROLE ALL|DEFAULT` e `SET DEFAULT ROLE ALL TO u` sono accettati e non cambiano niente.
  `SHOW GRANTS` li mostra, `RENAME USER` e `DROP ROLE` aggiornano chi li aveva. Solo l'amministratore assegna ruoli
  (non c'è `WITH ADMIN OPTION`).
- **Permessi per colonna (P4.29).** `GRANT SELECT (a, b), INSERT (a), UPDATE (a) ON db.t TO u`: `SELECT *` o un
  `WHERE` su un'altra colonna vengono negati, `COUNT(*)` è permesso.
- **Permessi per routine (P4.29).** `GRANT EXECUTE | ALTER ROUTINE ON PROCEDURE | FUNCTION db.nome`.
- **Limiti di risorse (P4.29).** `WITH MAX_QUERIES_PER_HOUR`, `MAX_UPDATES_PER_HOUR`, `MAX_CONNECTIONS_PER_HOUR`,
  `MAX_USER_CONNECTIONS`, con gli errori 1226 e 1203 di MySQL.
- **Blocco, scadenza, SSL (P4.29).** `ACCOUNT LOCK|UNLOCK`, `PASSWORD EXPIRE` (errore 1820 finché non si cambia),
  `REQUIRE SSL`, `SET PASSWORD`, `RENAME USER` tutto o niente.
- **Le 18 parole di privilegio di MySQL (P4.29).** I grant già salvati continuano a valere.
- **Transazioni e SQL dinamico nelle procedure (P4.28).** `START TRANSACTION`, `COMMIT`, `ROLLBACK`, `SAVEPOINT`,
  `PREPARE`/`EXECUTE`/`DEALLOCATE PREPARE`, `GET DIAGNOSTICS`.
- **Indici funzionali e invisibili (P4.26).** `KEY k ((LOWER(s)))`, `ALTER TABLE … RENAME INDEX`,
  `ALTER INDEX … INVISIBLE`, più opzioni di tabella senza virgola come nei dump di MySQL.
- **Le istruzioni che mancavano (P4.31).** `DO`, `COMMIT AND CHAIN`, `SOUNDS LIKE`, `STRAIGHT_JOIN`, `MEMBER OF`,
  `CHECKSUM TABLE`, `PURGE BINARY LOGS`, `RESET MASTER`, `VALUES ROW(…)`, confronto fra righe.
- **24 funzioni in più (P4.30).** `UUID_TO_BIN`/`BIN_TO_UUID`, `INET6_ATON`/`INET6_NTOA`, `AES_ENCRYPT`/`AES_DECRYPT`,
  `JSON_VALUE`, `JSON_OVERLAPS` e altre.
- **Sei target di fuzz in più (P3.19).** 20 target nella matrice notturna, ognuno 600 s sotto ASan + UBSan.

## Correzioni

- `DROP PROCEDURE hr.p` lanciato da un altro database cancellava la procedura con lo stesso nome nel database
  corrente. Ora i nomi qualificati vanno nel database indicato, con i suoi permessi.
- Un login MySQL aspettava la fine delle SELECT lunghe in corso: il controllo degli account ora usa il lock in lettura.
- Redis: `ZRANGEBYSCORE … LIMIT` con offset negativo o enorme non fa più traboccare il calcolo; `ZRANK`/`ZPOPMIN`
  con troppi pochi argomenti non perdono memoria.

## Limiti noti

- Niente `WITH ADMIN OPTION`, `CURRENT_ROLE()`, `mandatory_roles` né tabella `mysql.role_edges`.
- La GUI non mostra ancora i ruoli nell'elenco utenti.

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
