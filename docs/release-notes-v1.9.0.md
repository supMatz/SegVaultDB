# SegVault 1.9.0

**Più compatibilità con MySQL.** Arrivano le funzioni spaziali con l'indice `SPATIAL`, `LOAD DATA INFILE`, gli avvisi
di MySQL per i valori corretti, l'aritmetica `UNSIGNED`, nomi lunghi fino a 64 caratteri e la collation modificabile
dopo la creazione. `REPEATABLE READ` diventa il livello predefinito, come in MySQL.

**Più facile da adottare.** L'interfaccia parla italiano. Un pannello dei siti nella GUI importa siti e impostazioni
PHP da XAMPP, Laragon e UniServerZ. La posta catturata ha i suoi controlli.

**Dati:** una cartella dei dati della 1.8.x si apre così com'è e il catalogo passa al formato v9 (eventi, nomi
lunghi). Dopo l'aggiornamento la 1.8.x non la apre più: fate un backup prima di passare.

## Novità

- **Interfaccia in italiano (P4.15).**
  - Nuova voce *Impostazioni › Aspetto › Lingua*: Automatica, English o Italiano. In automatico segue la lingua del
    sistema.
  - Sono tradotti i menu, il menu contestuale, le impostazioni, la barra di stato e i pannelli Server e Siti.
  - Le stringhe non ancora tradotte restano in inglese.
- **Passaggio da XAMPP, Laragon e UniServerZ (P4.13).**
  - Quando SegVault trova un'installazione, la scheda *Siti* mostra *Importa da XAMPP* (o da Laragon, o da UniServerZ).
  - I virtual host di Apache e le cartelle di `htdocs` / `www` diventano siti di SegVault per riferimento, senza copiare
    file.
  - Nel `php.ini` del PHP in uso arrivano i limiti, la gestione degli errori, il fuso orario e le estensioni presenti.
  - Il riepilogo, con il motivo di ogni sito saltato, va in `server.ini.import.txt`.
  - I database per ora si spostano con mysqldump e *Importa SQL*.
- **Funzioni spaziali (P4.2, primo passo).**
  - Valori nel formato interno di MySQL (SRID + WKB): i client ricevono gli stessi byte.
  - Lettura e scrittura WKT, WKB e GeoJSON.
  - `ST_X` / `ST_Y` / `ST_Latitude` / `ST_Longitude`, `ST_SRID`.
  - `ST_Distance` (Vincenty su WGS84) e `ST_Distance_Sphere`.
  - Le funzioni `MBR*`, `ST_Contains` / `ST_Within` / `ST_Intersects`, `ST_Area`, `ST_Length`.
- **Indice `SPATIAL` (P4.2, secondo passo).**
  - `SPATIAL KEY` / `SPATIAL INDEX` e `CREATE SPATIAL INDEX` creano un R-tree in memoria.
  - Il planner usa l'indice con le funzioni `MBR*` e con `ST_Contains`, `ST_Within`, `ST_Intersects` e `ST_Equals`
    applicate a una geometria costante.
  - Il risultato è identico a quello della scansione completa. `EXPLAIN` mostra "Spatial index scan".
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
- **Controlli della posta catturata (P4.14).**
  - Si trovano nella scheda *Checks* della casella e in `GET /.segvault/mail/api/messages/ID/check`.
  - Senza collegarsi a nulla, segnalano:
    - i link e le immagini che puntano al computer di sviluppo;
    - le immagini senza `alt`;
    - l'HTML senza alternativa di testo;
    - l'HTML oltre i 102 KB, che Gmail taglia;
    - le intestazioni mancanti.
- **Le app seguono la porta MySQL (P4.22).** Se la porta MySQL cambia, all'avvio successivo SegVault aggiorna:
  - `DB_PORT` nei `.env` dei siti;
  - l'host nei `wp-config.php` di WordPress.
- **Chiudere il vecchio SegVault che tiene la porta (P4.22).** Se la porta è occupata da un altro SegVault aperto, il
  pannello offre *Chiudi l'altro SegVault*: lo chiude in modo ordinato e riavvia il servizio sulla stessa porta.
- **Editor SQL con la scala dell'interfaccia.** Con una scala diversa da 100% parentesi e virgole non si sovrappongono
  più alle lettere precedenti.
- **Nessuna telemetria, verificata anche per la GUI (P4.23).** Il test della rete ora avvia anche la GUI e fallisce se
  la GUI apre una connessione verso l'esterno.
- **Tutto dalla finestra, senza terminale (P4.24).** La vista Siti ha un pannello *Strumenti*: per PHP, Composer,
  Node.js, Git e VS Code mostra se ci sono e in che versione, apre la pagina di download giusta per il sistema e,
  su Linux, copia il comando di installazione del gestore di pacchetti (apt, dnf, pacman, zypper). Su Windows
  *Scarica PHP ora* mette PHP accanto a SegVault e lo usa subito. Se PHP manca, la vista Siti lo dice e offre di
  prenderlo. Le schede hanno *Apri in VS Code*. I modelli che richiedono Composer aprono getcomposer.org, e se
  WordPress non si scarica c'è il link per farlo a mano. Ci sono anche i link a WordPress, Laragon e XAMPP.
- **Siti pronti in pochi clic.**
  - Ogni sito ha la sua scheda: apri, HTTPS, cartella, richieste del sito, versione di PHP (con un menu per
    sceglierla), copia dell'indirizzo e della password del database, rimozione dall'elenco.
  - La procedura *New site* crea pagine statiche, app PHP, siti da una cartella esistente o un dev server, con
    database, utente e `.env` facoltativi.
  - Modelli pronti: **WordPress** (scaricato da wordpress.org con controllo dell'impronta, `wp-config.php` già
    compilato con database e chiavi), **Laravel**, **Symfony** e **Drupal** (con Composer).
  - Il registro delle richieste mostra il sito di ogni richiesta.
- **phpMyAdmin e Adminer funzionano per intero.**
  - phpMyAdmin: navigazione, modifica, pagina di stato, esportazione e reimportazione senza perdere
    `AUTO_INCREMENT`.
  - Adminer: procedure e funzioni (modifica e salvataggio), viste, esportazione e reimportazione.
  - `information_schema` dà i parametri delle routine, le colonne delle viste e `ROUTINE_DEFINITION` come MySQL.
- **Pagine di amministrazione più facili da aprire.** Pulsante *Admin pages* nella scheda Server; la pagina *Sign in*
  spiega dove cliccare e accetta la password di root.
- **WordPress e le app con `sql_mode` non strict.** `SET sql_mode` vale per la sessione: senza modalità strict INSERT e
  UPDATE salvano il valore che salverebbe MySQL (testo troncato, numeri nei limiti, date non valide a zero) invece di
  fallire.
- **Ricerca `FULLTEXT` come InnoDB (P4.3).** `MATCH ... AGAINST` calcola la pertinenza come InnoDB (TF × IDF², parole
  vuote, parole da 3 caratteri), verificata contro MariaDB.
- **Altre compatibilità con MySQL.**
  - `ALTER TABLE ... ADD COLUMN ... AFTER x` / `FIRST` mettono la colonna nella posizione chiesta; `MODIFY` / `CHANGE`
    applicano anche `COMMENT`, `AFTER` e `FIRST`.
  - I nomi delle colonne del risultato sono il testo scritto (`count(*)`, `a+b`), come in MySQL.
  - L'indirizzo base dell'API (`/api/v1`) elenca gli endpoint.
  - Un PHP di sistema con `mysqli` / `pdo_mysql` spenti nel `php.ini` li carica comunque.
- **Correzioni.**
  - `GROUP BY ... WITH ROLLUP` seguito da `UNION` perdeva le righe dei totali.
  - Nel protocollo MySQL `SELECT 2.50` arrivava come colonna "50" della tabella "2".
  - Redis: `SCAN` poteva saltare chiavi.
  - Impostazioni di `segvault.json` perse oltre certi limiti, percorsi JSON lunghi, espressioni regolari su stack
    piccoli e con ASan.
- **Motore.**
  - Lo stato globale è stato raccolto in `EngineState`, il primo passo verso più scrittori in parallelo.
  - Le letture concorrenti tornano alla velocità della 1.8.1.

L'elenco completo è in [CHANGELOG.md](../CHANGELOG.md).
