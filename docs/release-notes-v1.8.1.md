# SegVault 1.8.1

**Letture e scritture non si aspettano più neanche con più tabelle e dentro le transazioni**, `REPEATABLE READ`
legge una fotografia come InnoDB, ogni sito può usare la sua versione di PHP, e il cruscotto si legge. Contiene anche
i pacchetti che mancavano alla 1.8.0 (la build Windows della CI non compilava). Niente cambia su disco: una cartella
dei dati della 1.8.0 si apre così com'è.

## Novità

- **Letture su più tabelle che lasciano passare le scritture.** Nella 1.8.0 solo una `SELECT` su una tabella sola
  cedeva il motore a uno scrittore in attesa. Ora lo fa qualunque `SELECT`: join, subquery, viste, tabelle derivate,
  `UNION`, `WITH`. Ogni tabella letta dopo la prima cessione si legge com'era all'inizio della query, e le modifiche
  confermate intanto si liberano appena nessuna lettura in corso ne ha bisogno (prima restavano finché c'era una
  lettura sospesa qualunque).
- **`SELECT` dentro una transazione in parallelo.** Una lettura di una connessione con una transazione aperta non
  prende più il motore in esclusiva: gira accanto alle altre, vedendo le modifiche della sua transazione.
- **`REPEATABLE READ` come InnoDB.** Le `SELECT` della transazione leggono la fotografia presa alla prima di loro, più
  le proprie modifiche (anche dopo `ROLLBACK TO`), senza tenere lock di lettura: chi scrive non aspetta più che la
  transazione finisca. `UPDATE`, `DELETE` e le letture con lock lavorano sull'ultima versione, come in InnoDB;
  `SERIALIZABLE` resta coi lock. Il livello predefinito resta `READ COMMITTED`.
- **Una versione di PHP per sito.** Le versioni installate si trovano da sole (`php/8.3/` accanto a SegVault, lo zip
  di windows.php.net estratto così com'è, `php-cgi8.3` sul `PATH` di Linux) o si danno con `--php-version 8.3=PERCORSO`.
  Un sito usa la versione del suo file `.php-version` (o della riga `php` di `.tool-versions`, anche sopra la
  `public/` di Laravel), di `--site-php NOME=8.3` o di `site_php.NOME=8.3` in `server.ini`. Ogni versione ha i suoi
  processi, avviati dalla prima richiesta che la chiede (circa 22 ms).
- **Cruscotto rifatto.** Schede dei servizi con lo stato chiaro, l'indirizzo e un comando pronto da copiare; tabella
  dei siti con la versione di PHP di ognuno (una versione mancante è segnalata) e i percorsi accorciati; tema scuro
  automatico; leggibile anche dal telefono. Lo stile è quello di Bootstrap 5, incorporato: la pagina non scarica
  niente dalla rete. L'API HTTP non è più un link (dal browser rispondeva solo con l'errore di autenticazione): la sua
  scheda mostra un esempio `curl` che funziona.
- **Un nome di sito che non esiste non apre più il cruscotto:** `nome.localhost` senza un sito con quel nome risponde
  404 col motivo (crea la cartella, o scegli una cartella web).

## Correzioni

- Nell'app, accendere PHP senza una cartella web (o senza php-cgi) spegneva tutto il server: web, MySQL, posta e
  HTTPS. Ora l'interruttore torna su Off col motivo in vista, e un avvio con PHP inutilizzabile fa partire il resto.
- Il cruscotto dava HTTPS acceso su `https://localhost:0` quando solo il protocollo MySQL usava TLS, e la scheda della
  posta non vedeva il servizio spento.
- Un `ROLLBACK` mentre c'erano letture lunghe sospese leggeva memoria già liberata (trovato con ASan).
- Build: la CI di rilascio della 1.8.0 si fermava alla build Windows (`timespec_get` assente nella MinGW di Ubuntu),
  quindi la 1.8.0 non ha pacchetti scaricabili; anche un avviso di GCC 13 e un controllo della memoria che sotto ASan
  non può valere facevano fallire la CI. `bench_suite` lanciato a mano non lascia più database temporanei nella
  cartella del progetto.

## Misure

Stessa macchina della 1.8.0 (16 CPU, NVMe), 3 dicembre 2026.

### Letture su più tabelle mentre si scrive

Due tabelle da 20 000 righe, 2 lettori continui, uno scrittore che sposta importi da una tabella all'altra
(transazioni, righe che cambiano pagina, cancellazioni e reinserimenti, `ROLLBACK`); 0,7 s per forma di query.
Ogni lettura ha visto il totale di un commit, in tutte le forme (`tests/test_sessions.c`).

| forma della lettura | scritture in 0,7 s |
|---|---:|
| `JOIN` di due tabelle | 5 555 |
| `UNION ALL` di due aggregati | 7 703 |
| `JOIN` con una vista | 3 936 |
| aggregato + subquery scalare | 4 782 |
| `UNION` dentro una tabella derivata | 5 513 (1.8.0: 29, aspettava ogni lettura) |
| `WITH` + `JOIN` | 5 463 |
| `LEFT JOIN` in una tabella derivata | 5 323 |
| `GROUP BY` su un `JOIN` | 4 894 |
| subquery correlata per riga | 1 971 |

`REPEATABLE READ` costa come `READ COMMITTED` sulle tabelle che nessuno ha toccato: intervallo per indice 5 µs,
ricerca per chiave primaria 3 µs (200 000 righe).

### Avvio, memoria e disco: SegVault contro MariaDB 10.11

`python3 -I bench/footprint.py`, mediana di 5 esecuzioni; MariaDB 10.11 dall'archivio binario con le impostazioni
predefinite, cioè il database che XAMPP, Laragon, FlyEnv ed EnvKit installano. SegVault, nello stesso processo,
serve anche web, PHP, posta e HTTPS.

| | SegVault 1.8.1 | MariaDB 10.11 | rapporto |
|---|---:|---:|---:|
| prima messa in servizio (cartella dati vuota → pronto) | 10,9 ms | 1 791 ms | **×164** |
| avvio con dati esistenti | 9,4 ms | 74,3 ms | **×7,9** |
| arresto | 114 ms | 264 ms | **×2,3** |
| memoria a riposo (RSS) | 11,7 MB | 221 MB | **×18,9 meno** |
| eseguibile (senza simboli di debug) | 1,7 MB | 292 MB | **×170 meno** |

Con PHP (php-cgi 8.5, 4 processi) il server resta a 11,8 MB; la prima richiesta PHP risponde in 0,8 ms, la prima di
un sito su un'altra versione di PHP in 21,9 ms. Le prestazioni del database contro MariaDB e SQLite sono quelle della
1.8.0 ([note della 1.8.0](release-notes-v1.8.0.md)).

## Cosa manca ancora

Lock di riga in tutti i casi (chiavi composte, `FOR UPDATE` per righe), una DDL che aspetta solo le transazioni
sulle sue tabelle (oggi aspetta ogni transazione aperta), alberi degli indici mantenuti su disco, binlog e replica,
prove di scala, client oltre a PHP; per PHP l'installazione di versioni ed estensioni dal pannello. Il piano per
servizi e PHP è in [docs/rfc-servizi-e-php.md](rfc-servizi-e-php.md), lo stato in [TODO.md](../TODO.md).
