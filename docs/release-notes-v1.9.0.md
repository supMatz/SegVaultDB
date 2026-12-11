# SegVault 1.9.0

**Più compatibilità con MySQL.** Arrivano le funzioni spaziali, `LOAD DATA INFILE`, gli avvisi di MySQL per i valori
corretti, l'aritmetica `UNSIGNED`, nomi lunghi fino a 64 caratteri e la collation modificabile dopo la creazione. In
più c'è un pannello dei siti nella GUI, e `REPEATABLE READ` diventa il livello predefinito, come in MySQL.

**Dati:** una cartella dei dati della 1.8.x si apre così com'è e il catalogo passa al formato v9 (eventi, nomi
lunghi). Dopo l'aggiornamento la 1.8.x non la apre più: fate un backup prima di passare.

## Novità

- **Funzioni spaziali (P4.2, primo passo).**
  - Valori nel formato interno di MySQL (SRID + WKB): i client ricevono gli stessi byte.
  - Lettura e scrittura WKT, WKB e GeoJSON.
  - `ST_X` / `ST_Y` / `ST_Latitude` / `ST_Longitude`, `ST_SRID`.
  - `ST_Distance` (Vincenty su WGS84) e `ST_Distance_Sphere`.
  - Le funzioni `MBR*`, `ST_Contains` / `ST_Within` / `ST_Intersects`, `ST_Area`, `ST_Length`.
  - L'indice `SPATIAL` arriverà più avanti.
- **`LOAD DATA [LOCAL] INFILE` (P4.6).** Importa CSV e TSV come MySQL, anche da file grandi.
- **Import dei dump compressi (P4.6).**
  - Si importano i file `.sql.gz`.
  - Dopo un errore l'import riprende con `--from-statement`.
- **Avvisi come MySQL (P4.5).**
  - Senza modalità strict, ogni valore corretto registra un avviso con il codice di MySQL.
  - `SHOW WARNINGS` mostra gli avvisi.
  - Il conteggio arriva in `@@warning_count` e nell'OK packet.
- **Aritmetica `UNSIGNED` come MySQL (CR-B10).**
  - I risultati con un operando `UNSIGNED` restano senza segno.
  - Un risultato fuori intervallo dà l'errore di MySQL.
- **Nomi fino a 64 caratteri, anche accentati, e alias fino a 256 (P3.12).**
- **Join riordinati anche con 128 o più condizioni (P3.12).**
- **Collation modificabile dopo la creazione (P3.13).**
  - Si cambia con `MODIFY` / `CHANGE ... COLLATE`, `ALTER TABLE ... COLLATE` e `CONVERT TO CHARACTER SET`.
  - `SHOW DATABASES` elenca anche `information_schema`.
- **`REPEATABLE READ` predefinito (P1.19).** Come in MySQL e MariaDB, ogni transazione legge una fotografia dei dati.
- **Variabili del binlog (P4.4, fase 1).** Rispondono come un MySQL con `log_bin = OFF`, così gli strumenti di backup
  e di migrazione non si fermano.
- **Pannello dei siti nella GUI.**
  - Una scheda per ogni sito.
  - Procedura *New site* in tre passi, con database e `.env` facoltativi.
- **Motore.**
  - Lo stato globale è stato raccolto in `EngineState`, il primo passo verso più scrittori in parallelo.
  - Le letture concorrenti tornano alla velocità della 1.8.1.

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
